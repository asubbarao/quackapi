//! Finished requests and where they are sent: quackapi_requests(), quackapi_spans(),
//! quackapi_telemetry_status() and quackapi_telemetry_flush().

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_state.hpp"
#include "quackapi_telemetry.hpp"
#include "quackapi_trace.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

//! The optional port argument of an inspection function. 0 means the only running server.
static int32_t OptionalPort(const vector<Value> &arguments, const char *function) {
	if (arguments.empty() || arguments[0].IsNull()) {
		return 0;
	}
	auto port = arguments[0].GetValue<int32_t>();
	if (port < 1 || port > 65535) {
		throw InvalidInputException("%s: port must be between 1 and 65535", function);
	}
	return port;
}

//! Registers a function that takes a port with and without it.
static void RegisterWithOptionalPort(ExtensionLoader &loader, const TableFunction &function) {
	TableFunctionSet set(function.GetName());
	set.AddFunction(function);
	set.AddFunction(WithoutPositionalArguments(function));
	QuackapiRegister(loader, set);
}

//! The recent requests a call asks for: of one server, and with `after`, only those with a later seq.
static vector<QuackapiRequestRecord> RecentRequests(ClientContext &context, const QuackapiListingCall &call,
                                                    const char *function) {
	auto after = call.named.find("after");
	return QuackapiState::Get(*context.db)
	    .SnapshotRequests(OptionalPort(call.arguments, function),
	                      after == call.named.end() || after->second.IsNull() ? 0 : after->second.GetValue<int64_t>());
}

static TableFunction RequestsFunction() {
	vector<QuackapiColumn> columns;
	for (auto &column : QuackapiRequestColumns()) {
		columns.push_back({column.name, column.type});
	}
	auto function = QuackapiListing<QuackapiRequestRecord, QuackapiListingCall>::Function(
	    "quackapi_requests", {LogicalType::INTEGER}, std::move(columns),
	    [](ClientContext &context, const QuackapiListingCall &call) {
		    return RecentRequests(context, call, "quackapi_requests");
	    },
	    [](const QuackapiRequestRecord &record) {
		    vector<Value> row;
		    for (auto &column : QuackapiRequestColumns()) {
			    row.push_back(column.value(record));
		    }
		    return row;
	    });
	AddNamedParameter(function, "after", LogicalType::BIGINT);
	return function;
}

struct ListedSpan {
	QuackapiSpan span;
	int64_t seq;
};

static TableFunction SpansFunction() {
	auto function = QuackapiListing<ListedSpan, QuackapiListingCall>::Function(
	    "quackapi_spans", {LogicalType::INTEGER},
	    {{"trace_id", LogicalType::VARCHAR},
	     {"span_id", LogicalType::VARCHAR},
	     {"parent_span_id", LogicalType::VARCHAR},
	     {"name", LogicalType::VARCHAR},
	     {"kind", LogicalType::VARCHAR},
	     {"start_time", LogicalType::TIMESTAMP_NS},
	     {"duration_ms", LogicalType::DOUBLE},
	     {"failed", LogicalType::BOOLEAN},
	     {"attributes", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR)},
	     {"seq", LogicalType::BIGINT}},
	    [](ClientContext &context, const QuackapiListingCall &call) {
		    vector<ListedSpan> spans;
		    for (auto &record : RecentRequests(context, call, "quackapi_spans")) {
			    for (auto &span : QuackapiRequestSpans(record)) {
				    spans.push_back({std::move(span), record.seq});
			    }
		    }
		    return spans;
	    },
	    [](const ListedSpan &entry) -> vector<Value> {
		    auto &span = entry.span;
		    vector<Value> keys, values;
		    for (auto &attribute : span.attributes) {
			    keys.emplace_back(attribute.first);
			    values.emplace_back(attribute.second.ToString());
		    }
		    return {Value(span.trace_id),
		            Value(span.span_id),
		            span.parent_span_id.empty() ? Value() : Value(span.parent_span_id),
		            Value(span.name),
		            Value(span.is_request ? "server" : "internal"),
		            Value::TIMESTAMPNS(timestamp_ns_t(span.start_ns)),
		            Value::DOUBLE(static_cast<double>(span.end_ns - span.start_ns) / 1e6),
		            Value::BOOLEAN(span.failed),
		            Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(keys), std::move(values)),
		            Value::BIGINT(entry.seq)};
	    });
	AddNamedParameter(function, "after", LogicalType::BIGINT);
	return function;
}

static TableFunction TelemetryStatusFunction() {
	return QuackapiListing<QuackapiTelemetryStatus>::Function(
	    "quackapi_telemetry_status", {LogicalType::INTEGER},
	    {{"sink", LogicalType::VARCHAR},
	     {"target", LogicalType::VARCHAR},
	     {"queued", LogicalType::BIGINT},
	     {"exported_total", LogicalType::BIGINT},
	     {"dropped_total", LogicalType::BIGINT},
	     {"last_error", LogicalType::VARCHAR},
	     {"last_export_age_ms", LogicalType::BIGINT}},
	    [](ClientContext &context, const vector<Value> &arguments) {
		    return QuackapiState::Get(*context.db)
		        .SnapshotTelemetryStatus(OptionalPort(arguments, "quackapi_telemetry_status"));
	    },
	    [](const QuackapiTelemetryStatus &status) -> vector<Value> {
		    return {Value(status.sink),
		            Value(status.target),
		            Value::BIGINT(static_cast<int64_t>(status.queued)),
		            Value::BIGINT(static_cast<int64_t>(status.exported_total)),
		            Value::BIGINT(static_cast<int64_t>(status.dropped_total)),
		            Value(status.last_error),
		            Value::BIGINT(status.last_export_age_ms)};
	    });
}

struct TelemetryFlushBindData : public TableFunctionData {
	int32_t port = 0;
	bool finished = false;
};

static unique_ptr<FunctionData> TelemetryFlushBind(ClientContext &, TableFunctionBindInput &input,
                                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind_data = make_uniq<TelemetryFlushBindData>();
	bind_data->port = OptionalPort(input.inputs, "quackapi_telemetry_flush");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("status");
	return std::move(bind_data);
}

static void TelemetryFlushExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<TelemetryFlushBindData>();
	if (bind_data.finished) {
		return;
	}
	if (!QuackapiState::Get(*context.db).FlushTelemetry(bind_data.port)) {
		output.SetValue(0, 0, Value("No quackapi server to flush"));
	} else if (bind_data.port == 0) {
		output.SetValue(0, 0, Value("Flushed telemetry for all quackapi servers"));
	} else {
		output.SetValue(0, 0,
		                Value(StringUtil::Format("Flushed telemetry for quackapi server on port %d", bind_data.port)));
	}
	output.SetChildCardinality(1);
	bind_data.finished = true;
}

void RegisterQuackapiTelemetryFunctions(ExtensionLoader &loader) {
	RegisterWithOptionalPort(loader, RequestsFunction());
	RegisterWithOptionalPort(loader, SpansFunction());
	RegisterWithOptionalPort(loader, TelemetryStatusFunction());
	RegisterWithOptionalPort(loader, TableFunction("quackapi_telemetry_flush", {LogicalType::INTEGER},
	                                               TelemetryFlushExec, TelemetryFlushBind));
}

} // namespace duckdb
