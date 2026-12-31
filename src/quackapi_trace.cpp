#include "quackapi_trace.hpp"

#include "duckdb/common/random_engine.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/hash.hpp"
#include "quackapi_util.hpp"

#include <cmath>

namespace duckdb {

string QuackapiTraceUrl(const string &endpoint) {
	static constexpr const char *PATH = "/v1/traces";
	auto lower = StringUtil::Lower(endpoint);
	const idx_t host = StringUtil::StartsWith(lower, "http://") ? 7 : 8;
	if (host == 8 && !StringUtil::StartsWith(lower, "https://")) {
		throw InvalidInputException("otlp_endpoint must start with http:// or https://");
	}
	const auto host_end = MinValue<idx_t>(endpoint.find('/', host), endpoint.size());
	if (host_end == host || endpoint.find_first_of("?#", host) != string::npos ||
	    endpoint.substr(host, host_end - host).find('@') != string::npos) {
		throw InvalidInputException("otlp_endpoint must be a plain URL such as http://localhost:4318. Credentials go "
		                            "in otlp_headers");
	}
	auto url = endpoint;
	while (url.back() == '/') {
		url.pop_back();
	}
	return StringUtil::EndsWith(url, PATH) ? url : url + PATH;
}

static string Hex(uint64_t value) {
	static constexpr const char *DIGITS = "0123456789abcdef";
	string result(16, '0');
	for (idx_t i = 0; i < 16; i++) {
		result[15 - i] = DIGITS[(value >> (4 * i)) & 0xF];
	}
	return result;
}

static uint64_t RandomBits() {
	static thread_local RandomEngine engine;
	const auto bits = engine.NextRandomInteger64();
	// All zero means "no ID".
	return bits == 0 ? 1 : bits;
}

string QuackapiNewTraceId() {
	return Hex(RandomBits()) + Hex(RandomBits());
}

string QuackapiNewSpanId() {
	return Hex(RandomBits());
}

//! Reads `length` lowercase hexadecimal digits, as the W3C header requires.
static bool ReadHex(const string &text, idx_t start, idx_t length, string &result) {
	result = text.substr(start, length);
	return result.size() == length && result.find_first_not_of("0123456789abcdef") == string::npos;
}

QuackapiTraceContext QuackapiStartTrace(const string &traceparent, double sample_rate) {
	QuackapiTraceContext context;
	context.span_id = QuackapiNewSpanId();
	// version "-" trace-id "-" parent-id "-" flags. A later version may append fields after another "-".
	string version, trace_id, parent_id, flags;
	if (traceparent.size() >= 55 && traceparent[2] == '-' && traceparent[35] == '-' && traceparent[52] == '-' &&
	    ReadHex(traceparent, 0, 2, version) && ReadHex(traceparent, 3, 32, trace_id) &&
	    ReadHex(traceparent, 36, 16, parent_id) && ReadHex(traceparent, 53, 2, flags) && version != "ff" &&
	    (traceparent.size() == 55 || (version != "00" && traceparent[55] == '-')) &&
	    trace_id.find_first_not_of('0') != string::npos && parent_id.find_first_not_of('0') != string::npos) {
		context.trace_id = std::move(trace_id);
		context.parent_span_id = std::move(parent_id);
		context.sampled = (std::stoul(flags, nullptr, 16) & 1U) != 0;
		return context;
	}
	const auto low = RandomBits();
	context.trace_id = Hex(RandomBits()) + Hex(low);
	context.sampled = sample_rate >= 1 || static_cast<double>(low) < std::ldexp(sample_rate, 64);
	return context;
}

vector<QuackapiSpan> QuackapiRequestSpans(const QuackapiRequestRecord &record) {
	vector<QuackapiSpan> spans;
	const auto start_ns = record.received_at_micros * 1000;
	auto nanos = [](double ms) {
		return static_cast<int64_t>(ms * 1e6);
	};

	QuackapiSpan request;
	request.trace_id = record.trace_id;
	request.span_id = record.span_id;
	request.parent_span_id = record.parent_span_id;
	request.is_request = true;
	request.name = record.route_path.empty() ? record.method : record.method + " " + record.route_path;
	request.start_ns = start_ns;
	request.end_ns = start_ns + nanos(record.duration_ms);
	request.failed = record.status >= 500;
	request.attributes.emplace_back("http.request.method", Value(record.method));
	request.attributes.emplace_back("http.response.status_code", Value::BIGINT(record.status));
	if (!record.route_path.empty()) {
		request.attributes.emplace_back("http.route", Value(record.route_path));
	}
	if (request.failed) {
		request.attributes.emplace_back("error.type", Value(std::to_string(record.status)));
	}
	request.attributes.emplace_back("quackapi.request_id", Value(record.request_id));
	if (!record.route_name.empty()) {
		request.attributes.emplace_back("quackapi.route_name", Value(record.route_name));
	}
	auto path = QuackapiExecutionPathName(record.execution_path);
	if (path) {
		request.attributes.emplace_back("quackapi.execution_path", Value(path));
	}
	spans.push_back(std::move(request));

	double elapsed_ms = 0;
	for (idx_t i = 0; i < QUACKAPI_STAGES; i++) {
		const auto ms = record.stages.ms[i];
		if (ms < 0) {
			continue;
		}
		const auto stage = static_cast<QuackapiStage>(i);
		QuackapiSpan span;
		span.trace_id = record.trace_id;
		// Derived, so that every listing and export of one request names its spans the same.
		span.span_id = Hex(CombineHash(Hash(record.span_id.c_str(), record.span_id.size()), Hash<uint64_t>(i + 1)));
		span.parent_span_id = record.span_id;
		span.name = QuackapiStageName(stage);
		span.start_ns = start_ns + nanos(elapsed_ms);
		elapsed_ms += ms;
		span.end_ns = start_ns + nanos(elapsed_ms);
		if (stage == QuackapiStage::EXECUTE) {
			span.attributes.emplace_back("db.system.name", Value("duckdb"));
			if (record.rows_out >= 0) {
				span.attributes.emplace_back("db.response.returned_rows", Value::BIGINT(record.rows_out));
			}
		}
		spans.push_back(std::move(span));
	}
	return spans;
}

static string AttributeJson(const string &key, const Value &value) {
	// OTLP writes 64-bit integers as strings.
	const char *type = value.type().id() == LogicalTypeId::BIGINT ? "intValue" : "stringValue";
	return "{\"key\":\"" + key + "\",\"value\":{\"" + type + "\":\"" + QuackapiJsonEscape(value.ToString()) + "\"}}";
}

static string SpanJson(const QuackapiSpan &span) {
	static constexpr int KIND_INTERNAL = 1, KIND_SERVER = 2, STATUS_ERROR = 2;
	string json = "{\"traceId\":\"" + span.trace_id + "\",\"spanId\":\"" + span.span_id + "\"";
	if (!span.parent_span_id.empty()) {
		json += ",\"parentSpanId\":\"" + span.parent_span_id + "\"";
	}
	json += ",\"name\":\"" + QuackapiJsonEscape(span.name) + "\"";
	json += ",\"kind\":" + std::to_string(span.is_request ? KIND_SERVER : KIND_INTERNAL);
	json += ",\"startTimeUnixNano\":\"" + std::to_string(span.start_ns) + "\"";
	json += ",\"endTimeUnixNano\":\"" + std::to_string(span.end_ns) + "\"";
	vector<string> attributes;
	for (auto &attribute : span.attributes) {
		attributes.push_back(AttributeJson(attribute.first, attribute.second));
	}
	json += ",\"attributes\":[" + StringUtil::Join(attributes, ",") + "]";
	if (span.failed) {
		json += ",\"status\":{\"code\":" + std::to_string(STATUS_ERROR) + "}";
	}
	return json + "}";
}

string QuackapiTracesJson(const vector<QuackapiRequestRecord> &records, const string &service_name,
                          const string &service_version) {
	string json = "{\"resourceSpans\":[{\"resource\":{\"attributes\":[" +
	              AttributeJson("service.name", Value(service_name)) +
	              (service_version.empty() ? "" : "," + AttributeJson("service.version", Value(service_version))) +
	              "]},\"scopeSpans\":[{\"scope\":{\"name\":\"quackapi\"},\"spans\":[";
	bool first = true;
	for (auto &record : records) {
		for (auto &span : QuackapiRequestSpans(record)) {
			if (!first) {
				json += ",";
			}
			first = false;
			json += SpanJson(span);
		}
	}
	return json + "]}]}]}";
}

} // namespace duckdb
