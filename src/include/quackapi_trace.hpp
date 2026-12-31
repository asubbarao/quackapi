#pragma once

#include "quackapi_server.hpp"

namespace duckdb {

//! Where one request stands in a trace that may span several services.
struct QuackapiTraceContext {
	string trace_id;
	string span_id;
	//! The caller's span. Empty when the trace starts here.
	string parent_span_id;
	//! Whether to export it.
	bool sampled = true;
};

//! The URL traces are sent to, from a collector's base URL or its trace URL. Throws when it is not http(s), or holds
//! credentials, which would show up in quackapi_telemetry_status().
string QuackapiTraceUrl(const string &endpoint);

//! 32 and 16 random hexadecimal digits.
string QuackapiNewTraceId();
string QuackapiNewSpanId();

//! Continues the trace of a W3C traceparent header, or starts one, of which `sample_rate` (0 to 1) are sampled.
QuackapiTraceContext QuackapiStartTrace(const string &traceparent, double sample_rate);

//! A timed part of a trace: the request, or one of its stages.
struct QuackapiSpan {
	string trace_id;
	string span_id;
	string parent_span_id;
	string name;
	bool is_request = false;
	int64_t start_ns = 0;
	int64_t end_ns = 0;
	bool failed = false;
	//! OpenTelemetry's names. Never the URL, the query, the client or the SQL, which can hold personal data.
	vector<std::pair<string, Value>> attributes;
};

//! The request's span, then one per stage it reached.
vector<QuackapiSpan> QuackapiRequestSpans(const QuackapiRequestRecord &record);

//! An OTLP ExportTraceServiceRequest for these requests, in its JSON form.
string QuackapiTracesJson(const vector<QuackapiRequestRecord> &records, const string &service_name,
                          const string &service_version);

} // namespace duckdb
