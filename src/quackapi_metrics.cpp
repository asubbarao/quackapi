//! The running servers' counters in Prometheus's terms: quackapi_metrics() as rows, and
//! quackapi_metrics_text() as the text a scraper reads.

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector_operations/generic_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_live.hpp"
#include "quackapi_mount.hpp"
#include "quackapi_state.hpp"

#include <cmath>

namespace duckdb {

namespace {

using Labels = vector<std::pair<const char *, string>>;

struct Family {
	const char *name;
	const char *type;
	const char *help;
};

struct Sample {
	Family family;
	//! What a histogram's samples add to its name: _bucket, _sum or _count.
	const char *suffix;
	Labels labels;
	double value;

	string Name() const {
		return string(family.name) + suffix;
	}
};

//! Samples grouped by metric, as the text format requires, whichever order they are added in.
class Samples {
public:
	void Add(const Family &family, Labels labels, double value, const char *suffix = "") {
		for (auto &group : groups) {
			if (StringUtil::Equals(group.front().family.name, family.name)) {
				group.push_back({family, suffix, std::move(labels), value});
				return;
			}
		}
		groups.push_back({{family, suffix, std::move(labels), value}});
	}
	vector<Sample> Take() {
		vector<Sample> result;
		for (auto &group : groups) {
			for (auto &sample : group) {
				result.push_back(std::move(sample));
			}
		}
		return result;
	}

private:
	vector<vector<Sample>> groups;
};

//! The shortest decimal that reads back as `value`.
string Number(double value) {
	if (std::isinf(value)) {
		return value > 0 ? "+Inf" : "-Inf";
	}
	return Value::DOUBLE(value).ToString();
}

constexpr Family REQUESTS {"quackapi_requests_total", "counter", "Finished requests, by route and result."};
constexpr Family DURATION {"quackapi_request_duration_seconds", "histogram",
                           "Time from a worker taking a request to its response being ready."};
constexpr Family STAGES {"quackapi_request_stage_seconds_total", "counter", "Time spent in each stage of requests."};
constexpr Family WORKERS {"quackapi_workers", "gauge", "Requests this server answers at the same time."};
constexpr Family BUSY {"quackapi_workers_busy", "gauge", "Workers serving a request now."};
constexpr Family CONNECTIONS {"quackapi_connections_open", "gauge", "Open client connections."};
constexpr Family WAITING {"quackapi_requests_waiting", "gauge", "Requests waiting for a worker."};
constexpr Family REJECTED {"quackapi_connections_rejected_total", "counter",
                           "Connections refused because too many were open."};
constexpr Family STREAMS {"quackapi_streams_open", "gauge", "Open event streams, WebSockets and streamed answers."};
constexpr Family START {"quackapi_start_time_seconds", "gauge", "When the server started, in seconds since 1970."};
constexpr Family EXPORTED {"quackapi_telemetry_exported_total", "counter",
                           "Requests written to a log or sent to a trace collector."};
constexpr Family LOST {"quackapi_telemetry_dropped_total", "counter",
                       "Requests a log or trace collector did not take."};
constexpr Family TARGET_UP {"quackapi_mount_target_up", "gauge", "1 when requests are sent to this target of a mount."};
constexpr Family TARGET_OPEN {"quackapi_mount_target_open_requests", "gauge", "Requests a target is answering now."};
constexpr Family TARGET_REQUESTS {"quackapi_mount_target_requests_total", "counter", "Requests sent to a target."};
constexpr Family TARGET_FAILURES {"quackapi_mount_target_failures_total", "counter",
                                  "Requests a target did not take or did not answer to the end."};
constexpr Family MEMORY {"quackapi_duckdb_memory_bytes", "gauge", "Memory DuckDB's buffer manager holds."};
constexpr Family MEMORY_LIMIT {"quackapi_duckdb_memory_limit_bytes", "gauge", "DuckDB's memory_limit."};

//! Bucket i of QuackapiRouteStats::latency_total ends at 2^(i+1) microseconds. Listed: 128 microseconds to 34 seconds.
constexpr idx_t FIRST_BUCKET = 6;
constexpr idx_t LAST_BUCKET = 24;

void AddRoute(Samples &samples, const string &port, const QuackapiRouteStats &route) {
	// The pattern, never the path a client asked for: that would make a series per client request.
	const Labels labels {{"port", port}, {"route", route.route_name}, {"path", route.route_path}};
	auto with = [&](const char *name, const string &value) {
		auto result = labels;
		result.emplace_back(name, value);
		return result;
	};
	const auto errors = route.client_errors_total + route.server_errors_total;
	samples.Add(REQUESTS, with("result", "ok"), static_cast<double>(route.requests_total - errors));
	samples.Add(REQUESTS, with("result", "client_error"), static_cast<double>(route.client_errors_total));
	samples.Add(REQUESTS, with("result", "server_error"), static_cast<double>(route.server_errors_total));
	idx_t seen = 0;
	for (idx_t i = 0; i <= LAST_BUCKET; i++) {
		seen += route.latency_total[i];
		if (i >= FIRST_BUCKET) {
			samples.Add(DURATION, with("le", Number(static_cast<double>(idx_t(2) << i) / 1e6)),
			            static_cast<double>(seen), "_bucket");
		}
	}
	samples.Add(DURATION, with("le", "+Inf"), static_cast<double>(route.requests_total), "_bucket");
	samples.Add(DURATION, labels, route.duration_total_ms / 1000, "_sum");
	samples.Add(DURATION, labels, static_cast<double>(route.requests_total), "_count");
	for (idx_t i = 0; i < QUACKAPI_STAGES; i++) {
		samples.Add(STAGES, with("stage", QuackapiStageName(static_cast<QuackapiStage>(i))),
		            route.stage_total_ms[i] / 1000);
	}
}

vector<Sample> Collect(ClientContext &context) {
	Samples samples;
	QuackapiState::Get(*context.db).ForEachServer([&](QuackapiHttpServer &server) {
		const auto port = std::to_string(server.Port());
		for (auto &route : server.Live().RouteStats()) {
			AddRoute(samples, port, route);
		}
		const auto load = server.Load();
		// -1: this platform's connection handling cannot tell.
		auto add = [&](const Family &family, int64_t value) {
			if (value >= 0) {
				samples.Add(family, {{"port", port}}, static_cast<double>(value));
			}
		};
		add(WORKERS, load.workers);
		add(BUSY, load.busy_workers);
		add(CONNECTIONS, load.open_connections);
		add(WAITING, load.waiting_requests);
		add(REJECTED, load.rejected_connections);
		add(STREAMS, load.streaming_sessions);
		samples.Add(START, {{"port", port}}, static_cast<double>(load.started_at_micros) / 1e6);
		for (auto &sink : server.SnapshotTelemetryStatus()) {
			samples.Add(EXPORTED, {{"port", port}, {"sink", sink.sink}}, static_cast<double>(sink.exported_total));
			samples.Add(LOST, {{"port", port}, {"sink", sink.sink}}, static_cast<double>(sink.dropped_total));
		}
	});
	for (auto &target : QuackapiListMountTargets(*context.db)) {
		const Labels labels {{"mount", target.mount}, {"target", target.address}};
		samples.Add(TARGET_UP, labels, target.up ? 1 : 0);
		samples.Add(TARGET_OPEN, labels, static_cast<double>(target.open_requests));
		samples.Add(TARGET_REQUESTS, labels, static_cast<double>(target.requests));
		samples.Add(TARGET_FAILURES, labels, static_cast<double>(target.failures));
	}
	auto &buffers = BufferManager::GetBufferManager(context);
	samples.Add(MEMORY, {}, static_cast<double>(buffers.GetUsedMemory()));
	samples.Add(MEMORY_LIMIT, {}, static_cast<double>(buffers.GetMaxMemory()));
	return samples.Take();
}

//! Prometheus's text exposition format, version 0.0.4.
string Text(const vector<Sample> &samples) {
	string text;
	const char *family = "";
	for (auto &sample : samples) {
		if (!StringUtil::Equals(family, sample.family.name)) {
			family = sample.family.name;
			text += string("# HELP ") + family + " " + sample.family.help + "\n";
			text += string("# TYPE ") + family + " " + sample.family.type + "\n";
		}
		text += sample.Name();
		for (idx_t i = 0; i < sample.labels.size(); i++) {
			auto value = StringUtil::Replace(sample.labels[i].second, "\\", "\\\\");
			value = StringUtil::Replace(StringUtil::Replace(value, "\"", "\\\""), "\n", "\\n");
			text += string(i == 0 ? "{" : ",") + sample.labels[i].first + "=\"" + value + "\"";
		}
		text += sample.labels.empty() ? " " : "} ";
		text += Number(sample.value) + "\n";
	}
	return text;
}

void TextExec(DataChunk &args, ExpressionState &state, Vector &result) {
	result.Reference(Value(Text(Collect(state.GetContext()))), count_t(args.size()));
}

} // namespace

void RegisterQuackapiMetricsFunctions(ExtensionLoader &loader) {
	QuackapiRegister(loader, QuackapiListing<Sample>::Function(
	                             "quackapi_metrics", {},
	                             {{"name", LogicalType::VARCHAR},
	                              {"type", LogicalType::VARCHAR},
	                              {"help", LogicalType::VARCHAR},
	                              {"labels", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR)},
	                              {"value", LogicalType::DOUBLE}},
	                             [](ClientContext &context, const vector<Value> &) { return Collect(context); },
	                             [](const Sample &sample) -> vector<Value> {
		                             vector<Value> keys, values;
		                             for (auto &label : sample.labels) {
			                             keys.emplace_back(label.first);
			                             values.emplace_back(label.second);
		                             }
		                             return {Value(sample.Name()), Value(sample.family.type), Value(sample.family.help),
		                                     Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(keys),
		                                                std::move(values)),
		                                     Value::DOUBLE(sample.value)};
	                             }));
	ScalarFunction text("quackapi_metrics_text", {}, LogicalType::VARCHAR, TextExec);
	text.SetVolatile();
	QuackapiRegister(loader, text);
}

} // namespace duckdb
