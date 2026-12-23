//! What the running servers are doing: quackapi_servers(), quackapi_active_requests(),
//! quackapi_route_stats() and quackapi_cancel_request().

#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "quackapi_live.hpp"
#include "quackapi_state.hpp"

namespace duckdb {

//! Rows are collected at init, so one scan is one moment.
struct LiveRowsState : public GlobalTableFunctionState {
	vector<vector<Value>> rows;
	idx_t offset = 0;
};

static void LiveRowsExec(ClientContext &, TableFunctionInput &data_p, DataChunk &output) {
	auto &state = data_p.global_state->Cast<LiveRowsState>();
	idx_t count = 0;
	while (state.offset < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = state.rows[state.offset++];
		for (idx_t col = 0; col < row.size(); col++) {
			output.SetValue(col, count, row[col]);
		}
		count++;
	}
	output.SetChildCardinality(count);
}

static Value TextOrNull(const string &text) {
	return text.empty() ? Value(LogicalType::VARCHAR) : Value(text);
}

static Value CountOrNull(int64_t count) {
	return count < 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(count);
}

static unique_ptr<FunctionData> ServersBind(ClientContext &, TableFunctionBindInput &,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"host",
	         "port",
	         "listen_url",
	         "http_client",
	         "http_client_reason",
	         "worker_threads",
	         "busy_workers",
	         "open_connections",
	         "waiting_requests",
	         "rejected_connections",
	         "streaming_sessions"};
	return_types = {LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT,
	                LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT};
	return nullptr;
}

static unique_ptr<GlobalTableFunctionState> ServersInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<LiveRowsState>();
	for (auto &load : QuackapiState::Get(*context.db).ListServers()) {
		state->rows.push_back({Value(load.host), Value::INTEGER(load.port),
		                       Value(StringUtil::Format("http://%s:%d", load.host, load.port)), Value(load.http_client),
		                       Value(load.http_client_reason), Value::BIGINT(load.workers),
		                       Value::BIGINT(load.busy_workers), CountOrNull(load.open_connections),
		                       CountOrNull(load.waiting_requests), CountOrNull(load.rejected_connections),
		                       Value::BIGINT(load.streaming_sessions)});
	}
	return std::move(state);
}

static unique_ptr<FunctionData> ActiveBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                           vector<Identifier> &names) {
	names = {"port",      "request_id", "method", "path",     "route_name", "route_path",
	         "client_ip", "stage",      "age_ms", "stage_ms", "sql",        "cancelled"};
	return_types = {LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::BOOLEAN};
	return nullptr;
}

static unique_ptr<GlobalTableFunctionState> ActiveInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<LiveRowsState>();
	auto &quackapi = QuackapiState::Get(*context.db);
	unordered_map<string, string> sql;
	for (auto &route : *quackapi.LiveRoutes()) {
		sql[route.name] = route.handler_sql;
	}
	for (auto &stream : *quackapi.LiveStreams()) {
		sql[stream.name] = stream.handler_sql;
	}
	quackapi.ForEachServer([&](QuackapiHttpServer &server) {
		for (auto &request : server.Live().ActiveRequests()) {
			state->rows.push_back({Value::INTEGER(server.Port()), TextOrNull(request.request_id),
			                       TextOrNull(request.method), TextOrNull(request.path), TextOrNull(request.route_name),
			                       TextOrNull(request.route_path), TextOrNull(request.client_ip),
			                       Value(QuackapiRequestStageName(request.stage)), Value::DOUBLE(request.age_ms),
			                       Value::DOUBLE(request.stage_ms), TextOrNull(sql[request.route_name]),
			                       Value::BOOLEAN(request.cancelled)});
		}
	});
	return std::move(state);
}

static unique_ptr<FunctionData> RouteStatsBind(ClientContext &, TableFunctionBindInput &,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"port",
	         "route_name",
	         "route_path",
	         "window_sec",
	         "requests",
	         "requests_per_sec",
	         "client_errors",
	         "server_errors",
	         "error_rate",
	         "p50_ms",
	         "p90_ms",
	         "p99_ms",
	         "max_ms",
	         "requests_total",
	         "client_errors_total",
	         "server_errors_total"};
	return_types = {LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::DOUBLE,
	                LogicalType::BIGINT,  LogicalType::DOUBLE,  LogicalType::BIGINT,  LogicalType::BIGINT,
	                LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	                LogicalType::DOUBLE,  LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::BIGINT};
	return nullptr;
}

static unique_ptr<GlobalTableFunctionState> RouteStatsInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<LiveRowsState>();
	QuackapiState::Get(*context.db).ForEachServer([&](QuackapiHttpServer &server) {
		for (auto &route : server.Live().RouteStats()) {
			const auto requests = static_cast<double>(route.requests);
			// No request in the window: no rate of errors and no latency to report, rather than zero.
			auto measured = [&](double value) {
				return route.requests == 0 ? Value(LogicalType::DOUBLE) : Value::DOUBLE(value);
			};
			state->rows.push_back({Value::INTEGER(server.Port()), TextOrNull(route.route_name),
			                       TextOrNull(route.route_path), Value::DOUBLE(route.window_sec),
			                       Value::BIGINT(NumericCast<int64_t>(route.requests)),
			                       Value::DOUBLE(route.window_sec > 0 ? requests / route.window_sec : 0),
			                       Value::BIGINT(NumericCast<int64_t>(route.client_errors)),
			                       Value::BIGINT(NumericCast<int64_t>(route.server_errors)),
			                       measured(static_cast<double>(route.server_errors) / requests),
			                       measured(route.p50_ms), measured(route.p90_ms), measured(route.p99_ms),
			                       measured(route.max_ms), Value::BIGINT(NumericCast<int64_t>(route.requests_total)),
			                       Value::BIGINT(NumericCast<int64_t>(route.client_errors_total)),
			                       Value::BIGINT(NumericCast<int64_t>(route.server_errors_total))});
		}
	});
	return std::move(state);
}

static void CancelRequestExec(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &quackapi = QuackapiState::Get(*state.GetContext().db);
	UnaryExecutor::Execute<string_t, bool>(args.data[0], result, args.size(), [&](string_t request_id) {
		bool cancelled = false;
		quackapi.ForEachServer(
		    [&](QuackapiHttpServer &server) { cancelled = server.Live().Cancel(request_id.GetString()) || cancelled; });
		return cancelled;
	});
}

void RegisterQuackapiLiveFunctions(ExtensionLoader &loader) {
	loader.RegisterFunction(TableFunction("quackapi_servers", {}, LiveRowsExec, ServersBind, ServersInit));
	loader.RegisterFunction(TableFunction("quackapi_active_requests", {}, LiveRowsExec, ActiveBind, ActiveInit));
	loader.RegisterFunction(TableFunction("quackapi_route_stats", {}, LiveRowsExec, RouteStatsBind, RouteStatsInit));
	ScalarFunction cancel("quackapi_cancel_request", {LogicalType::VARCHAR}, LogicalType::BOOLEAN, CancelRequestExec);
	cancel.SetVolatile();
	loader.RegisterFunction(cancel);
}

} // namespace duckdb
