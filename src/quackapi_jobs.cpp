#include "quackapi_jobs.hpp"
#include "quackapi_answer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_idempotency.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_live.hpp"
#include "quackapi_server.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_webhook.hpp"
#include "quackapi_yyjson.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {

//===--------------------------------------------------------------------===//
// Shared helpers
//===--------------------------------------------------------------------===//

namespace {

constexpr const char *JOB_ID_PREFIX = "job_";
constexpr idx_t JOB_ID_RANDOM_BYTES = 16;
//! Sending waits on the network, not on this machine, so these threads cost next to nothing.
constexpr idx_t WEBHOOK_THREADS = 4;
//! How often a worker looks for retries that have become due, and for jobs that SQL inserted.
constexpr auto POLL_INTERVAL = std::chrono::seconds(1);
constexpr auto PURGE_INTERVAL = std::chrono::minutes(1);
constexpr auto TEND_INTERVAL = std::chrono::seconds(2);
//! How long a worker tries to write down that a job has ended.
constexpr auto CONCLUDE_TIME = std::chrono::seconds(30);
constexpr auto RENEWAL_RETRY = std::chrono::seconds(1);

unique_ptr<QueryResult> Checked(unique_ptr<QueryResult> result) {
	if (result->HasError()) {
		result->ThrowError();
	}
	return result;
}

LogicalType HeadersType() {
	return LogicalType::LIST(LogicalType::STRUCT({{"name", LogicalType::VARCHAR}, {"value", LogicalType::VARCHAR}}));
}

} // namespace

string QuackapiHex(const string &raw) {
	static const char *const DIGITS = "0123456789abcdef";
	string result;
	result.reserve(raw.size() * 2);
	for (unsigned char c : raw) {
		result += DIGITS[c >> 4];
		result += DIGITS[c & 15];
	}
	return result;
}

string QuackapiSecureRandomHex(idx_t bytes) {
	std::random_device device;
	string raw;
	while (raw.size() < bytes) {
		raw += static_cast<char>(device() & 0xff);
	}
	return QuackapiHex(raw);
}

string QuackapiHashParts(const vector<string> &parts) {
	string text;
	for (auto &part : parts) {
		text += std::to_string(part.size()) + ":" + part;
	}
	return QuackapiHex(QuackapiSha256(text));
}

string QuackapiCallerId(DatabaseInstance &db, const string &scheme, const QuackapiAuthResult &auth_result,
                        const case_insensitive_map_t<string> &headers, const QuackapiQueryLookup &query) {
	if (scheme.empty() || auth_result.anonymous) {
		return string();
	}
	auto claim = [&](const char *name) {
		auto entry = auth_result.claims.find(name);
		return entry == auth_result.claims.end() ? string() : entry->second;
	};
	const auto subject = claim("sub");
	if (!subject.empty()) {
		vector<string> caller {scheme, "subject", claim("iss"), subject, auth_result.tenant_database};
		// Set by CREATE LOGIN: two providers can give two people the same sub.
		if (!claim("login").empty()) {
			caller.push_back(claim("login"));
		}
		return QuackapiHashParts(caller);
	}
	// Nothing names the caller, so only the same credential counts as the same caller.
	QuackapiAuth auth;
	QuackapiState::Get(db).GetAuth(scheme, auth);
	return QuackapiHashParts(
	    {scheme, "credential", ExtractAuthString(auth, headers, query), auth_result.tenant_database});
}

Value QuackapiKeptAnswer::HeadersValue() const {
	vector<Value> entries;
	for (auto &header : headers) {
		// Header bytes are not always UTF-8, which a VARCHAR must be.
		if (Value::StringIsValid(header.first) && Value::StringIsValid(header.second)) {
			entries.push_back(Value::STRUCT({{"name", Value(header.first)}, {"value", Value(header.second)}}));
		}
	}
	return Value::LIST(ListType::GetChildType(HeadersType()), std::move(entries));
}

void QuackapiKeptAnswer::ReadHeaders(const Value &value) {
	headers.clear();
	if (value.IsNull()) {
		return;
	}
	for (auto &entry : ListValue::GetChildren(value)) {
		auto &fields = StructValue::GetChildren(entry);
		headers.emplace_back(StringValue::Get(fields[0]), StringValue::Get(fields[1]));
	}
}

//===--------------------------------------------------------------------===//
// Storing ASYNC jobs
//===--------------------------------------------------------------------===//

namespace {

//! What the handler needs, in DuckDB's own format, which keeps every type exact.
Value PackRequest(const QuackapiAsyncJob &job) {
	child_list_t<Value> arguments;
	for (auto &argument : job.arguments) {
		arguments.emplace_back(Identifier(argument.first), argument.second);
	}
	vector<Value> claim_names, claim_values;
	for (auto &claim : job.claims) {
		claim_names.emplace_back(claim.first);
		claim_values.emplace_back(claim.second);
	}
	child_list_t<Value> request;
	request.emplace_back("arguments", arguments.empty() ? Value() : Value::STRUCT(std::move(arguments)));
	request.emplace_back("claim_names", Value::LIST(LogicalType::VARCHAR, std::move(claim_names)));
	request.emplace_back("claim_values", Value::LIST(LogicalType::VARCHAR, std::move(claim_values)));
	MemoryStream stream;
	BinarySerializer::Serialize(Value::STRUCT(std::move(request)), stream);
	return Value::BLOB(stream.GetData(), stream.GetPosition());
}

void UnpackRequest(const Value &packed, QuackapiAsyncJob &job) {
	auto data = StringValue::Get(packed);
	MemoryStream stream(data_ptr_cast(&data[0]), data.size());
	BinaryDeserializer deserializer(stream);
	deserializer.Begin();
	auto request = Value::Deserialize(deserializer);
	deserializer.End();
	auto &parts = StructValue::GetChildren(request);
	if (!parts[0].IsNull()) {
		auto &values = StructValue::GetChildren(parts[0]);
		for (idx_t i = 0; i < values.size(); i++) {
			job.arguments.emplace_back(StructType::GetChildName(parts[0].type(), i).GetIdentifierName(), values[i]);
		}
	}
	auto &names = ListValue::GetChildren(parts[1]);
	auto &values = ListValue::GetChildren(parts[2]);
	for (idx_t i = 0; i < names.size(); i++) {
		job.claims[StringValue::Get(names[i])] = StringValue::Get(values[i]);
	}
}

void EnsureAsyncJobsTable(Connection &con) {
	Checked(con.Query("CREATE TABLE IF NOT EXISTS quackapi_async_jobs ("
	                  "id VARCHAR PRIMARY KEY, "
	                  "job_id BIGINT NOT NULL, "
	                  "route VARCHAR NOT NULL, "
	                  "auth_scheme VARCHAR NOT NULL, "
	                  "caller VARCHAR NOT NULL, "
	                  "authenticated BOOLEAN NOT NULL, "
	                  // The database the handler works in; empty without TENANT_CLAIM.
	                  "tenant VARCHAR NOT NULL, "
	                  // Cleared once the job has ended.
	                  "request BLOB, "
	                  "accept VARCHAR NOT NULL, "
	                  "keep_seconds BIGINT NOT NULL, "
	                  "status INTEGER, "
	                  "headers STRUCT(\"name\" VARCHAR, \"value\" VARCHAR)[], "
	                  "body BLOB, "
	                  "subject VARCHAR, "
	                  "progress DOUBLE, "
	                  "progress_message VARCHAR)"));
	for (auto &column : {"subject VARCHAR", "progress DOUBLE", "progress_message VARCHAR"}) {
		Checked(con.Query(string("ALTER TABLE quackapi_async_jobs ADD COLUMN IF NOT EXISTS ") + column));
	}
}

} // namespace

void QuackapiPrepareAsyncRoute(DatabaseInstance &db, const QuackapiRoute &route) {
	QuackapiQueue queue;
	queue.name = route.async_queue;
	QuackapiEnsureQueue(db, queue);
	EnsureAsyncJobsTable(*QuackapiCheckConnection(db));
}

void QuackapiUpgradeJobTables(DatabaseInstance &db) {
	QuackapiUpgradeJobsTable(db);
	Connection con(db);
	auto table = con.TableInfo("quackapi_async_jobs");
	if (table && std::none_of(table->columns.begin(), table->columns.end(), [](const ColumnDefinition &column) {
		    return column.GetName() == Identifier("progress_message");
	    })) {
		EnsureAsyncJobsTable(con);
	}
}

bool QuackapiIsJobParameter(const string &name) {
	return StringUtil::CIEquals(name, "job_id") || StringUtil::CIEquals(name, "job_attempt");
}

bool QuackapiQueueIsFull(Connection &con, const QuackapiQueue &queue, idx_t limit) {
	auto waiting = Checked(con.Query("SELECT count(*) FROM " + QuackapiSharedPrefix(con) +
	                                     "quackapi_jobs WHERE status = 'pending' AND queue = ?",
	                                 Value(queue.name)));
	return waiting->Collection().GetValue(0, 0).GetValue<idx_t>() >= limit;
}

void QuackapiSubmitAsyncJob(Connection &con, const QuackapiQueue &queue, QuackapiAsyncJob &job) {
	job.id = JOB_ID_PREFIX + QuackapiSecureRandomHex(JOB_ID_RANDOM_BYTES);
	const auto job_id = QuackapiInsertJob(con, queue, job.id, job.priority);
	const auto subject = job.claims.find("sub");
	Checked(
	    con.Query("INSERT INTO " + QuackapiSharedPrefix(con) +
	                  "quackapi_async_jobs "
	                  "(id, job_id, route, auth_scheme, caller, authenticated, tenant, request, accept, keep_seconds, "
	                  "subject) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
	              Value(job.id), Value::BIGINT(job_id), Value(job.route), Value(job.auth_scheme), Value(job.caller),
	              Value::BOOLEAN(job.authenticated), Value(job.tenant), PackRequest(job), Value(job.accept),
	              Value::BIGINT(job.keep_sec),
	              subject == job.claims.end() ? Value(LogicalType::VARCHAR) : Value(subject->second)));
}

bool QuackapiIsJobId(const string &id) {
	const auto prefix = strlen(JOB_ID_PREFIX);
	return id.size() == prefix + 2 * JOB_ID_RANDOM_BYTES && StringUtil::StartsWith(id, JOB_ID_PREFIX) &&
	       id.find_first_not_of("0123456789abcdef", prefix) == string::npos;
}

bool QuackapiParseJobPath(const string &path, string &id, bool &result_only) {
	static const string PREFIX = "/jobs/";
	if (!StringUtil::StartsWith(path, PREFIX)) {
		return false;
	}
	const auto end = MinValue<idx_t>(path.find('/', PREFIX.size()), path.size());
	id = path.substr(PREFIX.size(), end - PREFIX.size());
	const auto rest = path.substr(end);
	result_only = rest == "/result";
	return (rest.empty() || result_only) && QuackapiIsJobId(id);
}

bool QuackapiFindAsyncJob(Connection &con, const string &id, QuackapiAsyncJobStatus &job) {
	auto result = Checked(con.Query("SELECT a.route, a.auth_scheme, a.caller, a.status, a.headers, a.body, j.status, "
	                                "j.attempts, j.last_error, j.created_at, j.updated_at, "
	                                "j.visible_at <= " QUACKAPI_UTC_NOW ", a.progress, a.progress_message "
	                                "FROM quackapi_async_jobs a JOIN quackapi_jobs j ON j.id = a.job_id WHERE a.id = ?",
	                                Value(id)));
	if (result->RowCount() == 0) {
		return false;
	}
	auto get = [&](idx_t column) {
		return result->Collection().GetValue(column, 0);
	};
	job.id = id;
	job.route = get(0).GetValue<string>();
	job.auth_scheme = get(1).GetValue<string>();
	job.caller = get(2).GetValue<string>();
	if (!get(3).IsNull()) {
		job.answer.status = get(3).GetValue<int32_t>();
		job.answer.ReadHeaders(get(4));
		job.answer.body = StringValue::Get(get(5));
	}
	const auto state = get(6).GetValue<string>();
	// A lease that ran out had a worker that is gone. The job waits for the next one.
	const bool abandoned = state == "running" && !get(11).IsNull() && get(11).GetValue<bool>();
	job.state = state == "pending" || abandoned ? "queued" : state == "dead" ? "failed" : state;
	job.attempts = get(7).GetValue<int64_t>();
	job.last_error = get(8).IsNull() ? string() : get(8).GetValue<string>();
	job.created_at = get(9);
	job.progress = get(12);
	job.progress_message = get(13);
	job.finished_at = state == "done" || state == "dead" ? get(10) : Value();
	return true;
}

namespace {

constexpr const char *JOB_CANCELLED = "{\"detail\":\"Job cancelled\"}";

//! What is kept of a failure is the body of an error answer, or a plain message when there was no answer.
string ErrorJson(const string &error) {
	auto document = QuackapiReadJson(error);
	return document && yyjson_is_obj(yyjson_doc_get_root(document.get()))
	           ? error
	           : "{\"detail\":\"" + QuackapiJsonEscape(QuackapiWithoutSql(error)) + "\"}";
}

//! The message in it, for a person.
Value PlainError(const Value &error) {
	if (error.IsNull()) {
		return error;
	}
	auto document = QuackapiReadJson(StringValue::Get(error));
	auto detail = document ? yyjson_obj_get(yyjson_doc_get_root(document.get()), "detail") : nullptr;
	return yyjson_is_str(detail) ? Value(QuackapiJsonString(detail)) : error;
}

} // namespace

bool QuackapiCancelAsyncJob(DatabaseInstance &db, const string &id) {
	Connection con(db);
	if (!con.TableInfo("quackapi_async_jobs")) {
		return false;
	}
	auto found = Checked(con.Query("SELECT job_id FROM quackapi_async_jobs WHERE id = ?", Value(id)));
	if (found->RowCount() == 0) {
		return false;
	}
	QuackapiKeptAnswer answer;
	answer.status = 503;
	answer.headers = {{"Content-Type", "application/json"}};
	const bool cancelled = QuackapiCancelJob(
	    db, found->Collection().GetValue(0, 0).GetValue<int64_t>(), JOB_CANCELLED, [&](Connection &own) {
		    Checked(own.Query(
		        "UPDATE quackapi_async_jobs SET request = NULL, status = ?, headers = ?, body = ? WHERE id = ?",
		        Value::INTEGER(answer.status), answer.HeadersValue(), Value::BLOB_RAW(string(JOB_CANCELLED)),
		        Value(id)));
	    });
	if (cancelled) {
		// From here on, whatever a running handler answers is void. This stops it as well.
		QuackapiState::Get(db).ForEachServer([&](QuackapiHttpServer &server) { server.Live().Cancel(id); });
	}
	return cancelled;
}

string QuackapiAsyncJobJson(const QuackapiAsyncJobStatus &job, idx_t max_answer_bytes) {
	auto text = [](const string &value) {
		return "\"" + QuackapiJsonEscape(value) + "\"";
	};
	auto time = [&](const Value &value) {
		return value.IsNull() ? string("null") : text(StringUtil::Replace(value.ToString(), " ", "T") + "Z");
	};
	const auto address = "/jobs/" + job.id;
	string json = "{\"job_id\":" + text(job.id) + ",\"route\":" + text(job.route) + ",\"status\":" + text(job.state) +
	              ",\"attempts\":" + std::to_string(job.attempts) + ",\"created_at\":" + time(job.created_at) +
	              ",\"finished_at\":" + time(job.finished_at) + ",\"status_url\":" + text(address);
	if (!job.progress.IsNull()) {
		json += ",\"progress\":" + job.progress.ToString();
	}
	if (!job.progress_message.IsNull()) {
		json += ",\"message\":" + text(StringValue::Get(job.progress_message));
	}
	if (job.state == "failed") {
		json += ",\"error\":" + ErrorJson(job.last_error);
	}
	if (job.answer.status != 0) {
		json += ",\"response_status\":" + std::to_string(job.answer.status) +
		        ",\"result_url\":" + text(address + "/result");
		for (auto &header : job.answer.headers) {
			if (StringUtil::CIEquals(header.first, "Content-Type") && header.second == "application/json" &&
			    !job.answer.body.empty() && job.answer.body.size() <= max_answer_bytes) {
				json += ",\"result\":" + job.answer.body;
				break;
			}
		}
	}
	return json + "}";
}

//===--------------------------------------------------------------------===//
// Leases
//===--------------------------------------------------------------------===//

static std::chrono::steady_clock::time_point NextRenewal(const QuackapiDelivery &delivery) {
	return std::chrono::steady_clock::now() +
	       std::chrono::milliseconds(static_cast<int64_t>(delivery.queue.visibility_timeout_sec) * 1000 / 3);
}

QuackapiJobLease::QuackapiJobLease(QuackapiDelivery delivery_p)
    : delivery(std::move(delivery_p)), next_renewal(NextRenewal(delivery)) {
}

void QuackapiJobLease::OnStop(std::function<void()> stop_p) {
	std::lock_guard<std::mutex> guard(mutex);
	stop = std::move(stop_p);
	if (stop && stopped) {
		stop();
	}
}

void QuackapiJobLease::Stop(bool lease_lost) {
	std::lock_guard<std::mutex> guard(mutex);
	marked = true;
	stopped = true;
	lost = lost || lease_lost;
	if (stop) {
		stop();
	}
}

void QuackapiJobLease::Mark() {
	marked = true;
}

bool QuackapiJobLease::Lost() const {
	std::lock_guard<std::mutex> guard(mutex);
	return lost;
}

bool QuackapiJobLease::Stopped() const {
	return marked;
}

//===--------------------------------------------------------------------===//
// QuackapiJobRunner
//===--------------------------------------------------------------------===//

QuackapiJobRunner::QuackapiJobRunner(DatabaseInstance &db, idx_t async_threads, run_handler_t run_handler_p)
    : db_ptr(db.shared_from_this()), run_handler(std::move(run_handler_p)), signal(QuackapiState::Get(db).JobSignal()) {
	try {
		for (idx_t i = 0; i < async_threads; i++) {
			working++;
			threads.emplace_back([this]() {
				Work([this](const shared_ptr<DatabaseInstance> &db) { return RunAsyncJob(db); });
				working--;
			});
		}
		for (idx_t i = 0; i < WEBHOOK_THREADS && async_threads > 0; i++) {
			working++;
			threads.emplace_back([this]() {
				Work([this](const shared_ptr<DatabaseInstance> &db) { return SendWebhook(db); });
				working--;
			});
		}
		if (async_threads > 0) {
			working++;
			threads.emplace_back([this]() {
				RunSqlQueues();
				working--;
			});
		}
		// Also without workers: answers of IDEMPOTENT routes, and what an earlier run left, are deleted all the same.
		threads.emplace_back([this]() { DeleteOld(); });
		if (async_threads > 0) {
			threads.emplace_back([this]() { KeepLeases(); });
		}
		auto started = std::make_shared<Tending>();
		std::thread(TendConnections, started, db_ptr).detach();
		tending = std::move(started);
	} catch (...) {
		// The system has no thread to spare. Those that are there use this object, which will not exist.
		Stop();
		throw;
	}
}

QuackapiJobRunner::~QuackapiJobRunner() {
	Stop();
}

void QuackapiJobRunner::RequestStop() {
	{
		std::lock_guard<std::mutex> guard(leases_mutex);
		stopping = true;
	}
	signal->Notify();
	// KeepLeases() stops the work. Not here: that waits for a webhook that is connecting, and the caller holds locks.
	leases_changed.notify_all();
}

void QuackapiJobRunner::Stop() {
	RequestStop();
	if (tending) {
		std::unique_lock<std::mutex> guard(tending->mutex);
		tending->stopping = true;
		tending->changed.notify_all();
		// Not longer: it may wait for a host that is gone, which can take minutes. It uses nothing of this object.
		tending->changed.wait_for(guard, std::chrono::seconds(2), [&]() { return tending->ended; });
	}
	for (auto &thread : threads) {
		if (thread.joinable()) {
			thread.join();
		}
	}
}

void QuackapiJobRunner::Work(const std::function<bool(const shared_ptr<DatabaseInstance> &)> &run_one) {
	uint64_t seen = 0;
	while (!stopping) {
		{
			std::lock_guard<std::mutex> guard(signal->mutex);
			seen = signal->count;
		}
		bool worked = false;
		{
			auto db = db_ptr.lock();
			if (!db) {
				return;
			}
			try {
				worked = run_one(db);
			} catch (const std::exception &ex) {
				fprintf(stderr, "quackapi: background worker: %s\n", ErrorData(ex).Message().c_str());
			} catch (...) {
				fprintf(stderr, "quackapi: background worker: unknown error\n");
			}
		}
		if (!worked) {
			std::unique_lock<std::mutex> guard(signal->mutex);
			// KeepLeases() looks for jobs that nobody announced, such as a retry that is due.
			signal->changed.wait(guard, [&]() { return stopping || signal->count != seen; });
		}
	}
}

std::shared_ptr<QuackapiJobLease> QuackapiJobRunner::Hold(QuackapiDelivery delivery) {
	auto lease = std::make_shared<QuackapiJobLease>(std::move(delivery));
	{
		std::lock_guard<std::mutex> guard(leases_mutex);
		leases.push_back(lease);
		leases_changed_count++;
	}
	leases_changed.notify_all();
	return lease;
}

void QuackapiJobRunner::Release(const std::shared_ptr<QuackapiJobLease> &lease) {
	std::lock_guard<std::mutex> guard(leases_mutex);
	leases.erase(std::remove(leases.begin(), leases.end(), lease), leases.end());
}

namespace {

//! Small enough that a delete neither takes long nor needs much memory, however much there is to delete.
constexpr idx_t PURGE_ROWS = 5000;

//! Deletes at most PURGE_ROWS ASYNC jobs with their requests and answers.
idx_t PurgeAsyncJobs(Connection &con) {
	con.BeginTransaction();
	auto old = Checked(con.Query("SELECT list(job_id) FROM (SELECT a.job_id FROM quackapi_async_jobs a "
	                             "LEFT JOIN quackapi_jobs j ON j.id = a.job_id WHERE j.id IS NULL OR "
	                             "(j.status IN ('done', 'dead') AND "
	                             "j.updated_at + to_seconds(a.keep_seconds) <= " QUACKAPI_UTC_NOW ") LIMIT " +
	                             std::to_string(PURGE_ROWS) + ")"));
	const auto ids = old->Collection().GetValue(0, 0);
	idx_t count = 0;
	if (!ids.IsNull()) {
		count = ListValue::GetChildren(ids).size();
		Checked(con.Query("DELETE FROM quackapi_jobs WHERE id IN (SELECT unnest(?::BIGINT[]))", ids));
		Checked(con.Query("DELETE FROM quackapi_async_jobs WHERE job_id IN (SELECT unnest(?::BIGINT[]))", ids));
	}
	con.Commit();
	return count;
}

//! Whether quackapi has made this table in the database. A route that used it may be gone, and its rows still old.
bool HasTable(Connection &con, const string &table) {
	// Not from duckdb_tables(), which also asks every attached Postgres or MySQL server for its tables.
	return con.TableInfo(Identifier(table)) != nullptr;
}

//! One query for all workers of a server, so that an idle server does next to nothing.
bool JobsAreDue(DatabaseInstance &db) {
	auto &state = QuackapiState::Get(db);
	vector<string> queues;
	auto routes = state.LiveRoutes();
	for (auto &route : *routes) {
		if (!route.async_queue.empty()) {
			queues.push_back(QuackapiQuoteLiteral(route.async_queue));
		}
	}
	for (auto &webhook : state.Snapshot<QuackapiWebhook>()) {
		queues.push_back(QuackapiQuoteLiteral(webhook.queue));
	}
	for (auto &queue : state.Snapshot<QuackapiQueue>()) {
		if (queue.runs_sql) {
			queues.push_back(QuackapiQuoteLiteral(queue.name));
		}
	}
	if (queues.empty()) {
		return false;
	}
	Connection con(db);
	auto due = con.Query("SELECT 1 FROM quackapi_jobs WHERE " + QuackapiJobsToClaim(db) + " AND queue IN (" +
	                     StringUtil::Join(queues, ", ") + ") LIMIT 1");
	// On an error, the workers look for themselves and report it.
	return due->HasError() || due->RowCount() > 0;
}

} // namespace

void QuackapiJobRunner::DeleteOld() {
	while (true) {
		{
			auto db = db_ptr.lock();
			if (!db) {
				return;
			}
			// One kind after the other, each until nothing is left. An error of one does not keep the others.
			auto purge = [&](const char *table, const std::function<idx_t(Connection &)> &some) {
				try {
					Connection con(*db);
					if (stopping || !HasTable(con, table)) {
						return;
					}
					while (!stopping && some(con) == PURGE_ROWS) {
					}
				} catch (const std::exception &ex) {
					fprintf(stderr, "quackapi: could not delete old rows of %s: %s\n", table, ex.what());
				}
			};
			purge("quackapi_async_jobs", PurgeAsyncJobs);
			purge("quackapi_idempotency_keys",
			      [](Connection &con) { return QuackapiPurgeIdempotencyKeys(con, PURGE_ROWS); });
			auto &state = QuackapiState::Get(*db);
			for (auto &webhook : state.Snapshot<QuackapiWebhook>()) {
				QuackapiQueue queue;
				const auto keep_sec = state.Find(webhook.queue, queue) && queue.keep_sec > 0
				                          ? queue.keep_sec
				                          : QUACKAPI_KEEP_MESSAGES_SEC;
				purge("quackapi_jobs", [&](Connection &con) {
					return QuackapiPurgeQueue(con, webhook.queue, keep_sec, PURGE_ROWS, QUACKAPI_IS_WEBHOOK_MESSAGE);
				});
			}
			purge("quackapi_webhook_attempts",
			      [](Connection &con) { return QuackapiPurgeWebhookAttempts(con, PURGE_ROWS); });
			for (auto &queue : state.Snapshot<QuackapiQueue>()) {
				if (queue.keep_sec > 0) {
					purge("quackapi_jobs", [&](Connection &con) {
						// ASYNC jobs have a time of their own, and rows in another table.
						return QuackapiPurgeQueue(con, queue.name, queue.keep_sec, PURGE_ROWS,
						                          HasTable(con, "quackapi_async_jobs")
						                              ? "id NOT IN (SELECT job_id FROM quackapi_async_jobs)"
						                              : "true");
					});
				}
			}
			purge("quackapi_queue_runs", [](Connection &con) {
				return Checked(con.Query("DELETE FROM quackapi_queue_runs WHERE rowid IN (SELECT r.rowid FROM "
				                         "quackapi_queue_runs r ANTI JOIN quackapi_jobs j ON j.id = r.job_id LIMIT " +
				                         std::to_string(PURGE_ROWS) + ") RETURNING 1"))
				    ->RowCount();
			});
		}
		std::unique_lock<std::mutex> guard(leases_mutex);
		if (leases_changed.wait_for(guard, PURGE_INTERVAL, [&]() { return stopping.load(); })) {
			return;
		}
	}
}

void QuackapiJobRunner::TendConnections(std::shared_ptr<Tending> tending, weak_ptr<DatabaseInstance> database) {
	if (auto db = database.lock()) {
		QuackapiState::Get(*db).KeptConnections().Attend(1);
	}
	std::unique_lock<std::mutex> guard(tending->mutex);
	while (!tending->changed.wait_for(guard, TEND_INTERVAL, [&]() { return tending->stopping.load(); })) {
		guard.unlock();
		if (auto db = database.lock()) {
			try {
				QuackapiState::Get(*db).KeptConnections().Tend(*db, tending->stopping);
			} catch (const std::exception &ex) {
				fprintf(stderr, "quackapi: could not look after the connections to other databases: %s\n", ex.what());
			}
		}
		guard.lock();
	}
	guard.unlock();
	if (auto db = database.lock()) {
		QuackapiState::Get(*db).KeptConnections().Attend(-1);
	}
	guard.lock();
	tending->ended = true;
	tending->changed.notify_all();
}

bool QuackapiJobRunner::Renew(const std::vector<std::shared_ptr<QuackapiJobLease>> &held) {
	const auto now = std::chrono::steady_clock::now();
	auto db = db_ptr.lock();
	bool all = true;
	for (auto &lease : held) {
		if (!db || now < lease->next_renewal) {
			continue;
		}
		lease->next_renewal = NextRenewal(lease->delivery);
		try {
			if (!QuackapiRenewJob(*db, lease->delivery)) {
				lease->Stop(true);
			}
		} catch (const std::exception &ex) {
			// Soon again, and before anybody looks for work: this job must not seem to be left alone.
			lease->next_renewal = now + RENEWAL_RETRY;
			all = false;
			fprintf(stderr, "quackapi: could not renew the lease of job %lld: %s\n",
			        static_cast<long long>(lease->delivery.job_id), ex.what());
		}
	}
	return all;
}

void QuackapiJobRunner::KeepLeases() {
	auto next_poll = std::chrono::steady_clock::now();
	uint64_t seen = 0;
	while (!stopping) {
		std::vector<std::shared_ptr<QuackapiJobLease>> held;
		{
			std::unique_lock<std::mutex> guard(leases_mutex);
			const auto wait = leases.empty() ? std::chrono::milliseconds(1000) : std::chrono::milliseconds(200);
			leases_changed.wait_for(guard, wait, [&]() { return stopping || leases_changed_count != seen; });
			seen = leases_changed_count;
			held = leases;
		}
		const auto now = std::chrono::steady_clock::now();
		held.erase(
		    std::remove_if(held.begin(), held.end(),
		                   [&](const std::shared_ptr<QuackapiJobLease> &lease) { return now < lease->next_renewal; }),
		    held.end());
		if (stopping || (held.empty() && now < next_poll)) {
			continue;
		}
		auto db = db_ptr.lock();
		if (!db) {
			break;
		}
		const bool renewed = Renew(held);
		if (now >= next_poll && renewed) {
			next_poll = now + POLL_INTERVAL;
			try {
				if (JobsAreDue(*db)) {
					signal->Notify();
				}
			} catch (const std::exception &ex) {
				fprintf(stderr, "quackapi: could not look for jobs: %s\n", ErrorData(ex).Message().c_str());
			}
		}
	}
	// Until the workers have let go of everything: a webhook that is about to connect does not notice the first call.
	while (working > 0) {
		std::vector<std::shared_ptr<QuackapiJobLease>> held;
		{
			std::lock_guard<std::mutex> guard(leases_mutex);
			held = leases;
		}
		for (auto &lease : held) {
			lease->Mark();
		}
		for (auto &lease : held) {
			lease->Stop(false);
		}
		Renew(held);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
}

//! Gives a stopped worker's job back at once, so that the next server does not wait for the lease to run out. It does
//! not count as an attempt, except that a job which may run only once stays at that.
void QuackapiJobRunner::GiveBack(DatabaseInstance &db, const QuackapiDelivery &delivery, bool started) {
	if (started && delivery.max_attempts == 1) {
		QuackapiFailJob(db, delivery, true, "the server stopped while this was running", 0);
	} else {
		QuackapiReturnJob(db, delivery);
	}
}

//! Writes down how a job ended, and tries again when that fails: the work is done, and must not be done twice because
//! of a write conflict or a disk that is full for a moment. Meanwhile the lease is still held and renewed.
bool QuackapiJobRunner::Conclude(QuackapiJobLease &lease, const std::function<void()> &write, string &error) {
	const auto give_up = std::chrono::steady_clock::now() + CONCLUDE_TIME;
	auto pause = std::chrono::milliseconds(20);
	while (true) {
		try {
			write();
			return true;
		} catch (const std::exception &ex) {
			error = ErrorData(ex).RawMessage();
			// A stopping server has no time: it tries for a second.
			const auto now = std::chrono::steady_clock::now();
			if (lease.Lost() || now >= give_up ||
			    (stopping && now >= give_up - CONCLUDE_TIME + std::chrono::seconds(1))) {
				return false;
			}
		}
		std::this_thread::sleep_for(pause);
		pause = std::min(pause * 2, std::chrono::milliseconds(1000));
	}
}

bool QuackapiJobRunner::RunAsyncJob(const shared_ptr<DatabaseInstance> &db) {
	auto &state = QuackapiState::Get(*db);
	auto routes = state.LiveRoutes();
	// Queue -> its routes. A job waits until its route exists, for example while a restarted app is still loading.
	vector<std::pair<string, string>> route_lists;
	for (auto &route : *routes) {
		if (route.async_queue.empty()) {
			continue;
		}
		auto list = std::find_if(route_lists.begin(), route_lists.end(), [&](const std::pair<string, string> &entry) {
			// Exactly: that is how the jobs' queue is compared, too.
			return entry.first == route.async_queue;
		});
		if (list == route_lists.end()) {
			route_lists.emplace_back(route.async_queue, QuackapiQuoteLiteral(route.name));
		} else {
			list->second += ", " + QuackapiQuoteLiteral(route.name);
		}
	}
	for (auto &list : route_lists) {
		QuackapiQueue queue;
		QuackapiDelivery delivery;
		if (!state.Find(list.first, queue) ||
		    // A job also waits while the database of its tenant is not attached.
		    !QuackapiClaimJob(*db, queue,
		                      "id IN (SELECT job_id FROM quackapi_async_jobs WHERE route IN (" + list.second +
		                          ") AND (tenant = '' OR tenant IN (SELECT database_name FROM duckdb_databases())))",
		                      delivery)) {
			continue;
		}
		auto lease = Hold(std::move(delivery));
		QuackapiAsyncOutcome outcome;
		QuackapiAsyncJob job;
		bool started = false;
		try {
			Connection con(*db);
			auto stored = Checked(con.Query("SELECT id, route, auth_scheme, caller, authenticated, request, accept, "
			                                "tenant "
			                                "FROM quackapi_async_jobs WHERE job_id = ?",
			                                Value::BIGINT(lease->delivery.job_id)));
			// Also when it was cancelled a moment ago.
			if (stored->RowCount() == 0 || stored->Collection().GetValue(5, 0).IsNull()) {
				throw InvalidInputException("the job's request is missing");
			}
			auto get = [&](idx_t column) {
				return stored->Collection().GetValue(column, 0);
			};
			job.id = get(0).GetValue<string>();
			job.route = get(1).GetValue<string>();
			job.auth_scheme = get(2).GetValue<string>();
			job.caller = get(3).GetValue<string>();
			job.authenticated = get(4).GetValue<bool>();
			UnpackRequest(get(5), job);
			job.accept = get(6).GetValue<string>();
			job.tenant = get(7).GetValue<string>();
			// The handler runs with the route, the policies and the views of one moment, as a request does.
			const QuackapiRequestDefinitions definitions(state.DefinitionGate(), false);
			routes = state.LiveRoutes();
			auto route = std::find_if(routes->begin(), routes->end(), [&](const QuackapiRoute &entry) {
				return StringUtil::CIEquals(entry.name, job.route);
			});
			if (route == routes->end()) {
				throw InvalidInputException("the job's route was dropped");
			}
			started = !lease->Stopped();
			if (started) {
				outcome = run_handler(db, *route, job, *lease);
			} else {
				outcome.failed = true;
			}
		} catch (const std::exception &ex) {
			outcome.failed = true;
			outcome.retry = true;
			outcome.error = ErrorData(ex).RawMessage();
		}
		const LeaseEnd end {*this, lease};
		if (lease->Lost()) {
			// Another worker has the job, or will have it: this attempt's answer is void.
			return true;
		}
		const auto keep_answer = [&](Connection &con) {
			Checked(con.Query(
			    "UPDATE quackapi_async_jobs SET request = NULL, status = ?, headers = ?, body = ? WHERE id = ?",
			    outcome.answer.status == 0 ? Value(LogicalType::INTEGER) : Value::INTEGER(outcome.answer.status),
			    outcome.answer.HeadersValue(), Value::BLOB_RAW(outcome.answer.body), Value(job.id)));
		};
		string error;
		if (outcome.failed) {
			Conclude(
			    *lease,
			    [&]() {
				    if (lease->Stopped()) {
					    GiveBack(*db, lease->delivery, started);
				    } else {
					    QuackapiFailJob(*db, lease->delivery, outcome.retry, outcome.error, -1, keep_answer);
				    }
			    },
			    error);
		} else if (!Conclude(
		               *lease, [&]() { QuackapiFinishJob(*db, lease->delivery, keep_answer); }, error) &&
		           !lease->Lost() && !stopping) {
			// Perhaps the answer is what cannot be stored. The handler has done its work: don't run it again.
			error = "the handler finished, but its answer could not be stored: " + error;
			string ignored;
			Conclude(
			    *lease, [&]() { QuackapiFailJob(*db, lease->delivery, false, error); }, ignored);
		}
		return true;
	}
	return false;
}

bool QuackapiJobRunner::SendWebhook(const shared_ptr<DatabaseInstance> &db) {
	auto &state = QuackapiState::Get(*db);
	vector<string> queues;
	for (auto &webhook : state.Snapshot<QuackapiWebhook>()) {
		if (std::find(queues.begin(), queues.end(), webhook.queue) == queues.end()) {
			queues.push_back(webhook.queue);
		}
	}
	for (auto &name : queues) {
		QuackapiQueue queue;
		QuackapiDelivery delivery;
		if (!state.Find(name, queue) || !QuackapiClaimJob(*db, queue, QUACKAPI_IS_WEBHOOK_MESSAGE, delivery)) {
			continue;
		}
		auto lease = Hold(std::move(delivery));
		QuackapiWebhookOutcome outcome;
		try {
			outcome = QuackapiDeliverWebhook(*db, *lease);
		} catch (const std::exception &ex) {
			outcome.error = ErrorData(ex).RawMessage();
		}
		const LeaseEnd end {*this, lease};
		try {
			QuackapiLogWebhookAttempt(*db, lease->delivery, outcome);
		} catch (const std::exception &ex) {
			// The message counts, not its log.
			fprintf(stderr, "quackapi: could not log a webhook attempt: %s\n", ex.what());
		}
		string error;
		Conclude(
		    *lease,
		    [&]() {
			    if (outcome.delivered) {
				    QuackapiFinishJob(*db, lease->delivery, nullptr);
			    } else if (lease->Stopped()) {
				    GiveBack(*db, lease->delivery, true);
			    } else {
				    QuackapiFailJob(*db, lease->delivery, outcome.retry, outcome.error);
			    }
		    },
		    error);
		return true;
	}
	return false;
}

//===--------------------------------------------------------------------===//
// SQL functions
//===--------------------------------------------------------------------===//

namespace {

vector<vector<Value>> ListAsyncJobs(ClientContext &context, const vector<Value> &) {
	if (!QuackapiGetTenant(context).empty()) {
		QuackapiThrowAnswer(403, "quackapi_async_jobs() lists the jobs of every tenant");
	}
	vector<vector<Value>> jobs;
	QuackapiUpgradeJobTables(*context.db);
	Connection con(*context.db);
	if (!HasTable(con, "quackapi_async_jobs")) {
		return jobs;
	}
	auto result = Checked(
	    con.Query("SELECT a.id, a.route, a.subject, CASE WHEN j.status = 'pending' OR (j.status = 'running' AND "
	              "j.visible_at <= " QUACKAPI_UTC_NOW ") THEN 'queued' WHEN j.status = 'dead' THEN 'failed' "
	              "ELSE j.status END, j.attempts, j.max_attempts, j.last_error, a.progress, "
	              "a.progress_message, j.created_at, CASE WHEN j.status IN ('done', 'dead') THEN j.updated_at "
	              "END, j.queue, j.id FROM quackapi_async_jobs a JOIN quackapi_jobs j ON j.id = a.job_id "
	              "ORDER BY j.id"));
	for (idx_t row = 0; row < result->RowCount(); row++) {
		vector<Value> job;
		for (idx_t column = 0; column < result->ColumnCount(); column++) {
			job.push_back(result->Collection().GetValue(column, row));
		}
		job[6] = PlainError(job[6]);
		jobs.push_back(std::move(job));
	}
	return jobs;
}

//! job_progress(job_id, percent [, message]). Commits by itself, because nobody sees the handler's own transaction.
void JobProgressScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	Connection con(*state.GetContext().db);
	const bool has_table = HasTable(con, "quackapi_async_jobs");
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		// Each row is a transaction of its own, so a whole batch of them can take seconds.
		state.GetContext().InterruptCheck();
		auto id = args.data[0].GetValue(row);
		auto percent = args.data[1].GetValue(row);
		auto message = args.ColumnCount() > 2 ? args.data[2].GetValue(row) : Value(LogicalType::VARCHAR);
		if (id.IsNull() || percent.IsNull()) {
			result.SetValue(row, Value(LogicalType::BOOLEAN));
			continue;
		}
		const auto value = percent.GetValue<double>();
		if (!(value >= 0 && value <= 100)) {
			throw InvalidInputException("quackapi_job_progress: the progress must be between 0 and 100");
		}
		// Cancelling the job writes the same row, and must not lose to this.
		std::lock_guard<std::mutex> lock(QuackapiState::Get(*state.GetContext().db).DequeueClaimMutex());
		// The request is cleared when the job ends, and then its progress stays as it is.
		const bool stored =
		    has_table && Checked(con.Query("UPDATE quackapi_async_jobs SET progress = ?, progress_message = ? "
		                                   "WHERE id = ? AND request IS NOT NULL RETURNING 1",
		                                   Value::DOUBLE(value), message, id))
		                         ->RowCount() > 0;
		result.SetValue(row, Value::BOOLEAN(stored));
	}
}

} // namespace

void RegisterQuackapiJobFunctions(ExtensionLoader &loader) {
	QuackapiRegister(loader, QuackapiListing<vector<Value>>::Function("quackapi_async_jobs", {},
	                                                                  {{"job_id", LogicalType::VARCHAR},
	                                                                   {"route", LogicalType::VARCHAR},
	                                                                   {"subject", LogicalType::VARCHAR},
	                                                                   {"status", LogicalType::VARCHAR},
	                                                                   {"attempts", LogicalType::INTEGER},
	                                                                   {"max_attempts", LogicalType::INTEGER},
	                                                                   {"error", LogicalType::VARCHAR},
	                                                                   {"progress", LogicalType::DOUBLE},
	                                                                   {"message", LogicalType::VARCHAR},
	                                                                   {"created_at", LogicalType::TIMESTAMP},
	                                                                   {"finished_at", LogicalType::TIMESTAMP},
	                                                                   {"queue", LogicalType::VARCHAR},
	                                                                   {"queue_job_id", LogicalType::BIGINT}},
	                                                                  ListAsyncJobs,
	                                                                  [](const vector<Value> &job) { return job; }));
	ScalarFunctionSet progress("quackapi_job_progress");
	for (bool with_message : {false, true}) {
		vector<LogicalType> arguments {LogicalType::VARCHAR, LogicalType::DOUBLE};
		if (with_message) {
			arguments.push_back(LogicalType::VARCHAR);
		}
		ScalarFunction function("quackapi_job_progress", std::move(arguments), LogicalType::BOOLEAN, JobProgressScalar);
		function.SetVolatile();
		function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
		progress.AddFunction(function);
	}
	RegisterFallible(loader, progress);
}

} // namespace duckdb
