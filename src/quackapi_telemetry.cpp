#include "quackapi_telemetry.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/appender.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "quackapi_http_fetch.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_state.hpp"
#include "quackapi_trace.hpp"
#include "quackapi_util.hpp"

#include <algorithm>
#include <condition_variable>
#include <thread>

namespace duckdb {

const char *QuackapiStageName(QuackapiStage stage) {
	static constexpr const char *NAMES[QUACKAPI_STAGES] = {"route", "auth",    "setup",  "params", "prepare",
	                                                       "bind",  "execute", "encode", "finish"};
	return NAMES[static_cast<idx_t>(stage)];
}

const char *QuackapiExecutionPathName(QuackapiExecutionPath path) {
	switch (path) {
	case QuackapiExecutionPath::DIRECT:
		return "direct";
	case QuackapiExecutionPath::INDEX_LOOKUP:
		return "index_lookup";
	case QuackapiExecutionPath::POSTGRES:
		return "postgres";
	case QuackapiExecutionPath::PLANNED:
		return "planned";
	case QuackapiExecutionPath::REPLANNED:
		return "replanned";
	case QuackapiExecutionPath::REQUEST_SQL:
		return "request_sql";
	default:
		return nullptr;
	}
}

//===--------------------------------------------------------------------===//
// Columns
//===--------------------------------------------------------------------===//

template <QuackapiStage STAGE>
static Value StageValue(const QuackapiRequestRecord &record) {
	const auto ms = record.stages[STAGE];
	return ms < 0 ? Value() : Value::DOUBLE(ms);
}

static Value HeadersValue(const QuackapiRequestRecord &record) {
	if (!record.headers_logged) {
		return Value();
	}
	vector<Value> keys;
	vector<Value> values;
	for (auto &header : record.headers) {
		keys.emplace_back(header.first);
		values.emplace_back(header.second);
	}
	return Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(keys), std::move(values));
}

static Value PathValue(const QuackapiRequestRecord &record) {
	auto name = QuackapiExecutionPathName(record.execution_path);
	return name ? Value(name) : Value();
}

const vector<QuackapiRequestColumn> &QuackapiRequestColumns() {
	using Record = QuackapiRequestRecord;
	static const vector<QuackapiRequestColumn> COLUMNS = {
	    {"request_id", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return Value(record.request_id);
	     }},
	    {"received_at", LogicalType::TIMESTAMP,
	     [](const Record &record) {
		     return Value::TIMESTAMP(timestamp_t(record.received_at_micros));
	     }},
	    {"method", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return Value(record.method);
	     }},
	    {"path", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return Value(record.path);
	     }},
	    {"route_name", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return QuackapiTextOrNull(record.route_name);
	     }},
	    {"route_path", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return QuackapiTextOrNull(record.route_path);
	     }},
	    {"status", LogicalType::INTEGER,
	     [](const Record &record) {
		     return Value::INTEGER(record.status);
	     }},
	    {"duration_ms", LogicalType::DOUBLE,
	     [](const Record &record) {
		     return Value::DOUBLE(record.duration_ms);
	     }},
	    {"sql_prepare_ms", LogicalType::DOUBLE, StageValue<QuackapiStage::PREPARE>},
	    {"sql_execute_ms", LogicalType::DOUBLE, StageValue<QuackapiStage::EXECUTE>},
	    {"rows_out", LogicalType::BIGINT,
	     [](const Record &record) {
		     return record.rows_out < 0 ? Value() : Value::BIGINT(record.rows_out);
	     }},
	    {"bytes_in", LogicalType::BIGINT,
	     [](const Record &record) {
		     return Value::BIGINT(record.bytes_in);
	     }},
	    {"bytes_out", LogicalType::BIGINT,
	     [](const Record &record) {
		     return Value::BIGINT(record.bytes_out);
	     }},
	    {"client_ip", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return Value(record.client_ip);
	     }},
	    {"user_agent", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return Value(record.user_agent);
	     }},
	    {"http_version", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return QuackapiTextOrNull(record.http_version);
	     }},
	    {"error_type", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return QuackapiTextOrNull(record.error_type);
	     }},
	    {"error_message", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return QuackapiTextOrNull(record.error_message);
	     }},
	    {"trace_id", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return QuackapiTextOrNull(record.trace_id);
	     }},
	    {"span_id", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return QuackapiTextOrNull(record.span_id);
	     }},
	    {"parent_span_id", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return QuackapiTextOrNull(record.parent_span_id);
	     }},
	    {"sampled", LogicalType::BOOLEAN,
	     [](const Record &record) {
		     return Value::BOOLEAN(record.sampled);
	     }},
	    {"headers", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR), HeadersValue},
	    {"query", LogicalType::VARCHAR,
	     [](const Record &record) {
		     return record.query_logged ? Value(record.query) : Value();
	     }},
	    {"seq", LogicalType::BIGINT,
	     [](const Record &record) {
		     return record.seq == 0 ? Value() : Value::BIGINT(record.seq);
	     }},
	    {"execution_path", LogicalType::VARCHAR, PathValue},
	    {"route_ms", LogicalType::DOUBLE, StageValue<QuackapiStage::ROUTE>},
	    {"auth_ms", LogicalType::DOUBLE, StageValue<QuackapiStage::AUTH>},
	    {"setup_ms", LogicalType::DOUBLE, StageValue<QuackapiStage::SETUP>},
	    {"params_ms", LogicalType::DOUBLE, StageValue<QuackapiStage::PARAMS>},
	    {"bind_ms", LogicalType::DOUBLE, StageValue<QuackapiStage::BIND>},
	    {"encode_ms", LogicalType::DOUBLE, StageValue<QuackapiStage::ENCODE>},
	    {"finish_ms", LogicalType::DOUBLE, StageValue<QuackapiStage::FINISH>}};
	return COLUMNS;
}

//===--------------------------------------------------------------------===//
// stderr
//===--------------------------------------------------------------------===//

static void WriteToStderr(const QuackapiRequestRecord &entry) {
	fprintf(stderr,
	        "{\"type\":\"access\",\"method\":\"%s\",\"path\":\"%s\",\"status\":%d,"
	        "\"latency_ms\":%.3f,\"request_id\":\"%s\",\"bytes\":%llu,\"client_ip\":\"%s\","
	        "\"user_agent\":\"%s\",\"route_path\":\"%s\",\"trace_id\":\"%s\"}\n",
	        QuackapiJsonEscape(entry.method).c_str(), QuackapiJsonEscape(entry.path).c_str(), entry.status,
	        entry.duration_ms, QuackapiJsonEscape(entry.request_id).c_str(), (unsigned long long)entry.bytes_out,
	        QuackapiJsonEscape(entry.client_ip).c_str(), QuackapiJsonEscape(entry.user_agent).c_str(),
	        QuackapiJsonEscape(entry.route_path).c_str(), QuackapiJsonEscape(entry.trace_id).c_str());
}

static int64_t MillisSince(std::chrono::steady_clock::time_point moment) {
	auto age = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - moment);
	return MaxValue<int64_t>(0, age.count());
}

namespace {

class StderrSink final : public QuackapiTelemetrySink {
public:
	void Enqueue(const QuackapiRequestRecord &entry) override {
		// Keep the existing line writer synchronous so stderr retains its current ordering.
		WriteToStderr(entry);
		// Atomics, not a mutex: this runs on every request and must not serialize workers.
		exported_total.fetch_add(1, std::memory_order_relaxed);
		last_export_ticks.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
	}

	std::function<void()> PendingFlush() override {
		return nullptr;
	}

	void Flush() override {
	}

	QuackapiTelemetryStatus Status() const override {
		QuackapiTelemetryStatus result;
		result.sink = "stderr";
		result.exported_total = exported_total.load(std::memory_order_relaxed);
		auto ticks = last_export_ticks.load(std::memory_order_relaxed);
		if (ticks != NO_EXPORT) {
			result.last_export_age_ms =
			    MillisSince(std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(ticks)));
		}
		return result;
	}

private:
	static constexpr int64_t NO_EXPORT = NumericLimits<int64_t>::Minimum();
	std::atomic<idx_t> exported_total {0};
	std::atomic<int64_t> last_export_ticks {NO_EXPORT};
};

//===--------------------------------------------------------------------===//
// Batches on a thread of their own
//===--------------------------------------------------------------------===//

//! Where batches of requests go.
class BatchTarget {
public:
	virtual ~BatchTarget() = default;
	//! "access_log table \"x\"", for messages.
	virtual string Description() const = 0;
	virtual void Describe(QuackapiTelemetryStatus &status) const = 0;
	virtual bool Wants(const QuackapiRequestRecord &) const {
		return true;
	}
	//! Throws when the batch did not arrive.
	virtual void Export(const vector<QuackapiRequestRecord> &batch) = 0;
	//! What becomes of a request that was not exported. True: it is lost.
	virtual bool Discard(const QuackapiRequestRecord &entry) = 0;
	//! The end of a message about failing: what happens meanwhile.
	virtual const char *Meanwhile() const = 0;
};

//! The queue between the request threads and the exporting thread. That thread shares it: exporting borrows the
//! database, and when it holds the last reference it closes the database, and with it the server and its sinks.
struct BatchQueue {
	static constexpr idx_t CAPACITY = 10000;
	static constexpr idx_t BATCH = 100;

	explicit BatchQueue(unique_ptr<BatchTarget> target_p) : target(std::move(target_p)) {
	}

	void Enqueue(const QuackapiRequestRecord &entry) {
		bool warn_overflow = false;
		idx_t dropped_snapshot = 0;
		{
			std::lock_guard<std::mutex> lock(mutex);
			const bool paused = failed && std::chrono::steady_clock::now() < retry_at;
			if (!paused && pending.size() < CAPACITY) {
				pending.push_back(entry);
				accepted++;
				if (pending.size() >= BATCH) {
					condition.notify_one();
				}
				return;
			}
			if (!paused) {
				dropped_snapshot = ++dropped;
				warn_overflow = !overflow_warned;
				overflow_warned = true;
			}
		}
		if (warn_overflow) {
			fprintf(stderr, "quackapi: %s queue full; %s (overflow_count=%llu)\n", target->Description().c_str(),
			        target->Meanwhile(), (unsigned long long)dropped_snapshot);
		}
		// A request that overflowed is counted above.
		if (target->Discard(entry) && dropped_snapshot == 0) {
			std::lock_guard<std::mutex> lock(mutex);
			dropped++;
		}
	}

	void FlushPending() {
		std::unique_lock<std::mutex> lock(mutex);
		// Only what is here now: under load the queue may never be empty.
		const auto last = accepted;
		if (stopping || handled >= last) {
			return;
		}
		flush_until = std::max(flush_until, last);
		condition.notify_all();
		condition.wait(lock, [&] { return handled >= last; });
	}

	void Stop() {
		{
			std::lock_guard<std::mutex> lock(mutex);
			stopping = true;
		}
		condition.notify_all();
	}

	QuackapiTelemetryStatus Status() const {
		QuackapiTelemetryStatus result;
		target->Describe(result);
		std::lock_guard<std::mutex> lock(mutex);
		result.queued = pending.size();
		result.exported_total = exported;
		result.dropped_total = dropped;
		result.last_error = last_error;
		result.last_export_age_ms = has_export ? MillisSince(last_export) : -1;
		return result;
	}

	void Run() {
		for (;;) {
			vector<QuackapiRequestRecord> batch;
			bool paused;
			{
				std::unique_lock<std::mutex> lock(mutex);
				condition.wait_for(lock, std::chrono::seconds(1),
				                   [&] { return stopping || flush_until > handled || pending.size() >= BATCH; });
				batch.swap(pending);
				if (batch.empty()) {
					if (stopping) {
						return;
					}
					continue;
				}
				paused = failed && std::chrono::steady_clock::now() < retry_at;
			}
			if (paused || !TryExport(batch)) {
				idx_t lost = 0;
				for (auto &entry : batch) {
					lost += target->Discard(entry);
				}
				std::lock_guard<std::mutex> lock(mutex);
				dropped += lost;
			}
			std::lock_guard<std::mutex> lock(mutex);
			handled += batch.size();
			condition.notify_all();
		}
	}

	const unique_ptr<BatchTarget> target;

private:
	bool TryExport(const vector<QuackapiRequestRecord> &batch) {
		string error;
		try {
			target->Export(batch);
		} catch (std::exception &ex) {
			error = ErrorData(ex).RawMessage();
		} catch (...) {
			error = "unknown error";
		}
		std::lock_guard<std::mutex> lock(mutex);
		if (error.empty()) {
			exported += batch.size();
			last_export = std::chrono::steady_clock::now();
			has_export = true;
			if (failed) {
				failed = false;
				retry_delay_seconds = 1;
				fprintf(stderr, "quackapi: %s recovered\n", target->Description().c_str());
			}
			return true;
		}
		last_error = error;
		if (!failed) {
			failed = true;
			fprintf(stderr, "quackapi: %s failed; %s (overflow_count=%llu): %s\n", target->Description().c_str(),
			        target->Meanwhile(), (unsigned long long)dropped, error.c_str());
		}
		retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(retry_delay_seconds);
		retry_delay_seconds = std::min<int64_t>(retry_delay_seconds * 2, 60);
		return false;
	}

	mutable std::mutex mutex;
	std::condition_variable condition;
	vector<QuackapiRequestRecord> pending;
	bool stopping = false;
	//! Counted from the start: requests put in the queue, taken out and dealt with, and wanted by a flush.
	idx_t accepted = 0;
	idx_t handled = 0;
	idx_t flush_until = 0;
	bool failed = false;
	std::chrono::steady_clock::time_point retry_at;
	int64_t retry_delay_seconds = 1;
	idx_t dropped = 0;
	idx_t exported = 0;
	string last_error;
	std::chrono::steady_clock::time_point last_export;
	bool has_export = false;
	bool overflow_warned = false;
};

class BatchSink final : public QuackapiTelemetrySink {
public:
	explicit BatchSink(unique_ptr<BatchTarget> target) : queue(std::make_shared<BatchQueue>(std::move(target))) {
		worker = std::thread([shared = queue] { shared->Run(); });
	}

	~BatchSink() override {
		Flush();
	}

	void Enqueue(const QuackapiRequestRecord &entry) override {
		if (queue->target->Wants(entry)) {
			queue->Enqueue(entry);
		}
	}

	std::function<void()> PendingFlush() override {
		auto shared = queue;
		return [shared]() {
			shared->FlushPending();
		};
	}

	void Flush() override {
		if (!worker.joinable()) {
			return;
		}
		queue->Stop();
		if (worker.get_id() == std::this_thread::get_id()) {
			worker.detach();
		} else {
			worker.join();
		}
	}

	QuackapiTelemetryStatus Status() const override {
		return queue->Status();
	}

private:
	std::shared_ptr<BatchQueue> queue;
	std::thread worker;
};

//===--------------------------------------------------------------------===//
// A DuckDB table
//===--------------------------------------------------------------------===//

vector<string> SplitTableName(const string &table) {
	vector<string> parts = StringUtil::Split(table, '.');
	for (auto &part : parts) {
		StringUtil::Trim(part);
	}
	if (parts.empty() || parts.size() > 3) {
		throw InvalidInputException("access_log table must be a table, schema.table, or database.schema.table");
	}
	for (auto &part : parts) {
		if (part.empty()) {
			throw InvalidInputException("access_log table name contains an empty identifier");
		}
	}
	return parts;
}

unique_ptr<TableDescription> TableInfo(Connection &con, const vector<string> &parts) {
	if (parts.size() == 1) {
		return con.TableInfo(Identifier(parts[0]));
	}
	if (parts.size() == 2) {
		return con.TableInfo(Identifier(parts[0]), Identifier(parts[1]));
	}
	return con.TableInfo(Identifier(parts[0]), Identifier(parts[1]), Identifier(parts[2]));
}

unique_ptr<Appender> TableAppender(Connection &con, const vector<string> &parts) {
	if (parts.size() == 1) {
		return make_uniq<Appender>(con, Identifier(parts[0]));
	}
	if (parts.size() == 2) {
		return make_uniq<Appender>(con, Identifier(parts[0]), Identifier(parts[1]));
	}
	return make_uniq<Appender>(con, Identifier(parts[0]), Identifier(parts[1]), Identifier(parts[2]));
}

class TableTarget final : public BatchTarget {
public:
	TableTarget(DatabaseInstance &db, string table_p) : db_ptr(db.shared_from_this()), table(std::move(table_p)) {
	}

	string Description() const override {
		return "access_log table \"" + table + "\"";
	}
	const char *Meanwhile() const override {
		return "falling back to stderr";
	}
	void Describe(QuackapiTelemetryStatus &status) const override {
		status.sink = "table";
		status.target = table;
	}
	bool Discard(const QuackapiRequestRecord &entry) override {
		WriteToStderr(entry);
		return false;
	}

	void Export(const vector<QuackapiRequestRecord> &batch) override {
		static std::mutex write_mutex;
		const auto parts = SplitTableName(table);
		std::lock_guard<std::mutex> write_lock(write_mutex);
		auto db = db_ptr.lock();
		if (!db) {
			throw InvalidInputException("database is shutting down");
		}
		Connection con(*db);
		auto info = TableInfo(con, parts);
		if (!info) {
			throw CatalogException("access_log table \"%s\" does not exist", table);
		}
		// Log rows must not make every cached answer from the same database stale.
		QuackapiState::Get(*db).ResponseCache().WatchOneTable(con, info->qualified_name);
		auto appender = TableAppender(con, parts);
		appender->ClearColumns();
		vector<reference<const QuackapiRequestColumn>> selected;
		for (auto &candidate : QuackapiRequestColumns()) {
			for (auto &column : info->columns) {
				if (!column.Generated() && StringUtil::CIEquals(column.Name().GetIdentifierName(), candidate.name)) {
					appender->AddColumn(column.Name());
					selected.push_back(candidate);
					break;
				}
			}
		}
		if (selected.empty()) {
			throw InvalidInputException("access_log table has no recognized request columns");
		}
		for (auto &entry : batch) {
			appender->BeginRow();
			for (auto &column : selected) {
				appender->Append(column.get().value(entry));
			}
			appender->EndRow();
		}
		appender->Flush();
	}

private:
	const weak_ptr<DatabaseInstance> db_ptr;
	const string table;
};

//===--------------------------------------------------------------------===//
// An OpenTelemetry collector
//===--------------------------------------------------------------------===//

class TraceTarget final : public BatchTarget {
public:
	TraceTarget(DatabaseInstance &db, const QuackapiTraceOptions &options)
	    : db_ptr(db.shared_from_this()), url(options.endpoint), service_name(options.service_name),
	      service_version(options.service_version), headers(options.headers) {
		// Without this a collector that is itself a quackapi route would trace every export, forever.
		headers["traceparent"] = "00-" + QuackapiNewTraceId() + "-" + QuackapiNewSpanId() + "-00";
	}

	string Description() const override {
		return "trace export to " + url;
	}
	const char *Meanwhile() const override {
		return "dropping traces";
	}
	void Describe(QuackapiTelemetryStatus &status) const override {
		status.sink = "otlp";
		status.target = url;
	}
	bool Wants(const QuackapiRequestRecord &entry) const override {
		return entry.sampled;
	}
	bool Discard(const QuackapiRequestRecord &) override {
		return true;
	}

	void Export(const vector<QuackapiRequestRecord> &batch) override {
		const auto body = QuackapiTracesJson(batch, service_name, service_version);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(EXPORT_TIMEOUT_SECONDS);
		auto result = Post(body, deadline);
		if (!result.request_error.empty()) {
			// A kept-alive connection that the collector closed meanwhile costs one more try.
			result = Post(body, deadline);
		}
		if (!result.request_error.empty()) {
			throw IOException(result.request_error);
		}
		const auto status = static_cast<int>(result.status);
		if (status < 200 || status >= 300) {
			throw IOException("the collector answered %d", status);
		}
	}

private:
	//! Also how long stopping a server can wait for a collector that does not answer.
	static constexpr int64_t EXPORT_TIMEOUT_SECONDS = 5;

	QuackapiHttpFetchResult Post(const string &body, std::chrono::steady_clock::time_point deadline) const {
		QuackapiHttpRequest request;
		request.method = "POST";
		request.url = url;
		request.body = body;
		request.content_type = "application/json";
		request.headers = headers;
		if (StringUtil::StartsWith(url, "http://")) {
			return QuackapiHttpFetch::SendPlain(request, deadline);
		}
		auto db = db_ptr.lock();
		if (!db) {
			throw InvalidInputException("database is shutting down");
		}
		return QuackapiHttpFetch::Send(*db, request, deadline);
	}

	const weak_ptr<DatabaseInstance> db_ptr;
	const string url;
	const string service_name;
	const string service_version;
	unordered_map<string, string> headers;
};

} // namespace

unique_ptr<QuackapiTelemetrySink> MakeQuackapiStderrSink() {
	return make_uniq<StderrSink>();
}

unique_ptr<QuackapiTelemetrySink> MakeQuackapiTableSink(DatabaseInstance &db, const string &table) {
	return make_uniq<BatchSink>(make_uniq<TableTarget>(db, table));
}

unique_ptr<QuackapiTelemetrySink> MakeQuackapiTraceSink(DatabaseInstance &db, const QuackapiTraceOptions &options) {
	return make_uniq<BatchSink>(make_uniq<TraceTarget>(db, options));
}

} // namespace duckdb
