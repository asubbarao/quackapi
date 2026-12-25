//! What the running servers are doing: quackapi_servers(), quackapi_active_requests(),
//! quackapi_route_stats() and quackapi_cancel_request().

#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "quackapi_jobs.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_live.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

//! Rows are built when the scan starts, so one scan is one moment.
using LiveRow = vector<Value>;

static TableFunction LiveListing(const char *name, vector<QuackapiColumn> columns,
                                 QuackapiListing<LiveRow>::snapshot_t rows) {
	return QuackapiListing<LiveRow>::Function(name, {}, std::move(columns), rows,
	                                          [](const LiveRow &row) -> vector<Value> { return row; });
}

static Value CountOrNull(int64_t count) {
	return count < 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(count);
}

static vector<LiveRow> ServersRows(ClientContext &context, const vector<Value> &) {
	vector<LiveRow> rows;
	for (auto &load : QuackapiState::Get(*context.db).ListServers()) {
		rows.push_back({Value(load.host), Value::INTEGER(load.port),
		                Value(StringUtil::Format("http://%s:%d", load.host, load.port)), Value(load.http_client),
		                Value(load.http_client_reason), Value::BIGINT(load.workers), Value::BIGINT(load.busy_workers),
		                CountOrNull(load.open_connections), CountOrNull(load.waiting_requests),
		                CountOrNull(load.rejected_connections), Value::BIGINT(load.streaming_sessions)});
	}
	return rows;
}

static vector<LiveRow> ActiveRows(ClientContext &context, const vector<Value> &) {
	vector<LiveRow> rows;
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
			rows.push_back({Value::INTEGER(server.Port()), QuackapiTextOrNull(request.request_id),
			                QuackapiTextOrNull(request.method), QuackapiTextOrNull(request.path),
			                QuackapiTextOrNull(request.route_name), QuackapiTextOrNull(request.route_path),
			                QuackapiTextOrNull(request.client_ip), Value(QuackapiRequestStageName(request.stage)),
			                Value::DOUBLE(request.age_ms), Value::DOUBLE(request.stage_ms),
			                QuackapiTextOrNull(sql[request.route_name]), Value::BOOLEAN(request.cancelled)});
		}
	});
	return rows;
}

static vector<LiveRow> RouteStatsRows(ClientContext &context, const vector<Value> &) {
	vector<LiveRow> rows;
	QuackapiState::Get(*context.db).ForEachServer([&](QuackapiHttpServer &server) {
		for (auto &route : server.Live().RouteStats()) {
			const auto requests = static_cast<double>(route.requests);
			// No request in the window: no rate of errors and no latency to report, rather than zero.
			auto measured = [&](double value) {
				return route.requests == 0 ? Value(LogicalType::DOUBLE) : Value::DOUBLE(value);
			};
			rows.push_back({Value::INTEGER(server.Port()), QuackapiTextOrNull(route.route_name),
			                QuackapiTextOrNull(route.route_path), Value::DOUBLE(route.window_sec),
			                Value::BIGINT(NumericCast<int64_t>(route.requests)),
			                Value::DOUBLE(route.window_sec > 0 ? requests / route.window_sec : 0),
			                Value::BIGINT(NumericCast<int64_t>(route.client_errors)),
			                Value::BIGINT(NumericCast<int64_t>(route.server_errors)),
			                measured(static_cast<double>(route.server_errors) / requests), measured(route.p50_ms),
			                measured(route.p90_ms), measured(route.p99_ms), measured(route.max_ms),
			                Value::BIGINT(NumericCast<int64_t>(route.requests_total)),
			                Value::BIGINT(NumericCast<int64_t>(route.client_errors_total)),
			                Value::BIGINT(NumericCast<int64_t>(route.server_errors_total))});
		}
	});
	return rows;
}

static void CancelRequestExec(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &quackapi = QuackapiState::Get(*state.GetContext().db);
	UnaryExecutor::Execute<string_t, bool>(args.data[0], result, args.size(), [&](string_t request_id) {
		if (QuackapiIsJobId(request_id.GetString())) {
			// Also when it is waiting, and then no server knows of it.
			return QuackapiCancelAsyncJob(*state.GetContext().db, request_id.GetString());
		}
		bool cancelled = false;
		quackapi.ForEachServer(
		    [&](QuackapiHttpServer &server) { cancelled = server.Live().Cancel(request_id.GetString()) || cancelled; });
		return cancelled;
	});
}

void RegisterQuackapiLiveFunctions(ExtensionLoader &loader) {
	QuackapiRegister(loader, LiveListing("quackapi_servers",
	                                     {{"host", LogicalType::VARCHAR},
	                                      {"port", LogicalType::INTEGER},
	                                      {"listen_url", LogicalType::VARCHAR},
	                                      {"http_client", LogicalType::VARCHAR},
	                                      {"http_client_reason", LogicalType::VARCHAR},
	                                      {"worker_threads", LogicalType::BIGINT},
	                                      {"busy_workers", LogicalType::BIGINT},
	                                      {"open_connections", LogicalType::BIGINT},
	                                      {"waiting_requests", LogicalType::BIGINT},
	                                      {"rejected_connections", LogicalType::BIGINT},
	                                      {"streaming_sessions", LogicalType::BIGINT}},
	                                     ServersRows));
	QuackapiRegister(loader, LiveListing("quackapi_active_requests",
	                                     {{"port", LogicalType::INTEGER},
	                                      {"request_id", LogicalType::VARCHAR},
	                                      {"method", LogicalType::VARCHAR},
	                                      {"path", LogicalType::VARCHAR},
	                                      {"route_name", LogicalType::VARCHAR},
	                                      {"route_path", LogicalType::VARCHAR},
	                                      {"client_ip", LogicalType::VARCHAR},
	                                      {"stage", LogicalType::VARCHAR},
	                                      {"age_ms", LogicalType::DOUBLE},
	                                      {"stage_ms", LogicalType::DOUBLE},
	                                      {"sql", LogicalType::VARCHAR},
	                                      {"cancelled", LogicalType::BOOLEAN}},
	                                     ActiveRows));
	QuackapiRegister(loader, LiveListing("quackapi_route_stats",
	                                     {{"port", LogicalType::INTEGER},
	                                      {"route_name", LogicalType::VARCHAR},
	                                      {"route_path", LogicalType::VARCHAR},
	                                      {"window_sec", LogicalType::DOUBLE},
	                                      {"requests", LogicalType::BIGINT},
	                                      {"requests_per_sec", LogicalType::DOUBLE},
	                                      {"client_errors", LogicalType::BIGINT},
	                                      {"server_errors", LogicalType::BIGINT},
	                                      {"error_rate", LogicalType::DOUBLE},
	                                      {"p50_ms", LogicalType::DOUBLE},
	                                      {"p90_ms", LogicalType::DOUBLE},
	                                      {"p99_ms", LogicalType::DOUBLE},
	                                      {"max_ms", LogicalType::DOUBLE},
	                                      {"requests_total", LogicalType::BIGINT},
	                                      {"client_errors_total", LogicalType::BIGINT},
	                                      {"server_errors_total", LogicalType::BIGINT}},
	                                     RouteStatsRows));
	ScalarFunction cancel("quackapi_cancel_request", {LogicalType::VARCHAR}, LogicalType::BOOLEAN, CancelRequestExec);
	cancel.SetVolatile();
	QuackapiRegister(loader, cancel);
}

} // namespace duckdb
