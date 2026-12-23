#pragma once

#include "duckdb/common/types/value.hpp"
#include "quackapi_server.hpp"

namespace duckdb {

//! One column of a finished request, in quackapi_requests() and in an access-log table.
struct QuackapiRequestColumn {
	const char *name;
	LogicalType type;
	Value (*value)(const QuackapiRequestRecord &record);
};

const vector<QuackapiRequestColumn> &QuackapiRequestColumns();

unique_ptr<QuackapiTelemetrySink> MakeQuackapiStderrSink();
//! Appends to an existing table, matching its columns by name. Falls back to stderr while the table fails.
unique_ptr<QuackapiTelemetrySink> MakeQuackapiTableSink(DatabaseInstance &db, const string &table);
//! Sends traces to an OpenTelemetry collector, as OTLP over HTTP in JSON.
unique_ptr<QuackapiTelemetrySink> MakeQuackapiTraceSink(DatabaseInstance &db, const QuackapiTraceOptions &options);

} // namespace duckdb
