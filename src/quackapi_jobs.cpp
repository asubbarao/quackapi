#include "quackapi_jobs.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_idempotency.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_webhook.hpp"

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

} // namespace

void QuackapiPrepareAsyncRoute(DatabaseInstance &db, const QuackapiRoute &route) {
	QuackapiQueue queue;
	queue.name = route.async_queue;
	QuackapiEnsureQueue(db, queue);
	Connection con(db);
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
	                  "body BLOB)"));
}

void QuackapiSubmitAsyncJob(Connection &con, const QuackapiQueue &queue, QuackapiAsyncJob &job) {
	job.id = JOB_ID_PREFIX + QuackapiSecureRandomHex(JOB_ID_RANDOM_BYTES);
	const auto job_id = QuackapiInsertJob(con, queue, job.id);
	Checked(
	    con.Query("INSERT INTO " + QuackapiSharedPrefix(con) +
	                  "quackapi_async_jobs "
	                  "(id, job_id, route, auth_scheme, caller, authenticated, tenant, request, accept, keep_seconds) "
	                  "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
	              Value(job.id), Value::BIGINT(job_id), Value(job.route), Value(job.auth_scheme), Value(job.caller),
	              Value::BOOLEAN(job.authenticated), Value(job.tenant), PackRequest(job), Value(job.accept),
	              Value::BIGINT(job.keep_sec)));
}

bool QuackapiParseJobPath(const string &path, string &id, bool &result_only) {
	static const string PREFIX = "/jobs/";
	const auto id_size = strlen(JOB_ID_PREFIX) + 2 * JOB_ID_RANDOM_BYTES;
	if (!StringUtil::StartsWith(path, PREFIX + JOB_ID_PREFIX) || path.size() < PREFIX.size() + id_size) {
		return false;
	}
	id = path.substr(PREFIX.size(), id_size);
	const auto rest = path.substr(PREFIX.size() + id_size);
	result_only = rest == "/result";
	return (rest.empty() || result_only) &&
	       id.find_first_not_of("0123456789abcdef", strlen(JOB_ID_PREFIX)) == string::npos;
}

bool QuackapiFindAsyncJob(Connection &con, const string &id, QuackapiAsyncJobStatus &job) {
	auto result = Checked(con.Query("SELECT a.route, a.auth_scheme, a.caller, a.status, a.headers, a.body, j.status, "
	                                "j.attempts, j.last_error, j.created_at, j.updated_at, "
	                                "j.visible_at <= now()::TIMESTAMP "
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
	job.finished_at = state == "done" || state == "dead" ? get(10) : Value();
	return true;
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
	if (job.state == "failed") {
		json += ",\"error\":" + text(job.last_error);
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
	stopped = true;
	lost = lost || lease_lost;
	if (stop) {
		stop();
	}
}

bool QuackapiJobLease::Lost() const {
	std::lock_guard<std::mutex> guard(mutex);
	return lost;
}

bool QuackapiJobLease::Stopped() const {
	std::lock_guard<std::mutex> guard(mutex);
	return stopped;
}

//===--------------------------------------------------------------------===//
// QuackapiJobRunner
//===--------------------------------------------------------------------===//

QuackapiJobRunner::QuackapiJobRunner(DatabaseInstance &db, idx_t async_threads, run_handler_t run_handler_p)
    : db_ptr(db.shared_from_this()), run_handler(std::move(run_handler_p)), signal(QuackapiState::Get(db).JobSignal()) {
	for (idx_t i = 0; i < async_threads; i++) {
		threads.emplace_back(
		    [this]() { Work([this](const shared_ptr<DatabaseInstance> &db) { return RunAsyncJob(db); }); });
	}
	for (idx_t i = 0; i < WEBHOOK_THREADS; i++) {
		threads.emplace_back(
		    [this]() { Work([this](const shared_ptr<DatabaseInstance> &db) { return SendWebhook(db); }); });
	}
	threads.emplace_back([this]() { KeepLeases(); });
}

QuackapiJobRunner::~QuackapiJobRunner() {
	Stop();
}

void QuackapiJobRunner::RequestStop() {
	stopping = true;
	signal->Notify();
	{
		std::lock_guard<std::mutex> guard(leases_mutex);
		for (auto &lease : leases) {
			lease->Stop(false);
		}
	}
	leases_changed.notify_all();
}

void QuackapiJobRunner::Stop() {
	RequestStop();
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
				fprintf(stderr, "quackapi: background worker: %s\n", ex.what());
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
		if (stopping) {
			lease->Stop(false);
		}
	}
	leases_changed.notify_all();
	return lease;
}

void QuackapiJobRunner::Release(const std::shared_ptr<QuackapiJobLease> &lease) {
	std::lock_guard<std::mutex> guard(leases_mutex);
	leases.erase(std::remove(leases.begin(), leases.end(), lease), leases.end());
}

namespace {

//! Deletes what has been kept long enough.
void Purge(DatabaseInstance &db) {
	auto &state = QuackapiState::Get(db);
	bool async_routes = false;
	bool idempotent_routes = false;
	auto routes = state.LiveRoutes();
	for (auto &route : *routes) {
		async_routes = async_routes || !route.async_queue.empty();
		idempotent_routes = idempotent_routes || !route.idempotency_header.empty();
	}
	Connection con(db);
	if (async_routes) {
		con.BeginTransaction();
		Checked(con.Query("DELETE FROM quackapi_jobs WHERE status IN ('done', 'dead') AND id IN ("
		                  "SELECT a.job_id FROM quackapi_async_jobs a JOIN quackapi_jobs j ON j.id = a.job_id "
		                  "WHERE j.updated_at + to_seconds(a.keep_seconds) <= now()::TIMESTAMP)"));
		Checked(con.Query("DELETE FROM quackapi_async_jobs WHERE job_id NOT IN (SELECT id FROM quackapi_jobs)"));
		con.Commit();
	}
	if (idempotent_routes) {
		QuackapiPurgeIdempotencyKeys(con);
	}
	auto webhooks = state.SnapshotWebhooks();
	if (!webhooks.empty()) {
		QuackapiPurgeWebhookMessages(con, webhooks);
	}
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
	for (auto &webhook : state.SnapshotWebhooks()) {
		queues.push_back(QuackapiQuoteLiteral(webhook.queue));
	}
	if (queues.empty()) {
		return false;
	}
	Connection con(db);
	auto due = con.Query("SELECT 1 FROM quackapi_jobs WHERE status IN ('pending', 'running') "
	                     "AND visible_at <= now()::TIMESTAMP AND queue IN (" +
	                     StringUtil::Join(queues, ", ") + ") LIMIT 1");
	// On an error, the workers look for themselves and report it.
	return due->HasError() || due->RowCount() > 0;
}

} // namespace

void QuackapiJobRunner::KeepLeases() {
	auto next_purge = std::chrono::steady_clock::now();
	auto next_poll = next_purge;
	while (!stopping) {
		std::vector<std::shared_ptr<QuackapiJobLease>> held;
		{
			std::unique_lock<std::mutex> guard(leases_mutex);
			const auto wait = leases.empty() ? std::chrono::milliseconds(1000) : std::chrono::milliseconds(200);
			leases_changed.wait_for(guard, wait, [&]() { return stopping.load(); });
			held = leases;
		}
		const auto now = std::chrono::steady_clock::now();
		held.erase(
		    std::remove_if(held.begin(), held.end(),
		                   [&](const std::shared_ptr<QuackapiJobLease> &lease) { return now < lease->next_renewal; }),
		    held.end());
		if (stopping || (held.empty() && now < next_purge && now < next_poll)) {
			continue;
		}
		auto db = db_ptr.lock();
		if (!db) {
			return;
		}
		for (auto &lease : held) {
			lease->next_renewal = NextRenewal(lease->delivery);
			try {
				if (!QuackapiRenewJob(*db, lease->delivery)) {
					lease->Stop(true);
				}
			} catch (const std::exception &ex) {
				// The next round tries again; the lease lasts for two more.
				fprintf(stderr, "quackapi: could not renew the lease of job %lld: %s\n",
				        static_cast<long long>(lease->delivery.job_id), ex.what());
			}
		}
		if (now >= next_poll) {
			next_poll = now + POLL_INTERVAL;
			if (JobsAreDue(*db)) {
				signal->Notify();
			}
		}
		if (now >= next_purge) {
			next_purge = now + PURGE_INTERVAL;
			try {
				Purge(*db);
			} catch (const std::exception &ex) {
				fprintf(stderr, "quackapi: could not delete old jobs: %s\n", ex.what());
			}
		}
	}
}

//! Gives a stopped worker's job back at once, so that the next server does not wait for the lease to run out.
static constexpr const char *SERVER_STOPPED = "the server stopped while this was running";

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
			return StringUtil::CIEquals(entry.first, route.async_queue);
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
		if (!state.GetQueue(list.first, queue) ||
		    !QuackapiClaimJob(*db, queue,
		                      "id IN (SELECT job_id FROM quackapi_async_jobs WHERE route IN (" + list.second + "))",
		                      delivery)) {
			continue;
		}
		auto lease = Hold(std::move(delivery));
		QuackapiAsyncOutcome outcome;
		QuackapiAsyncJob job;
		try {
			Connection con(*db);
			auto stored = Checked(con.Query("SELECT id, route, auth_scheme, caller, authenticated, request, accept, "
			                                "tenant "
			                                "FROM quackapi_async_jobs WHERE job_id = ?",
			                                Value::BIGINT(lease->delivery.job_id)));
			if (stored->RowCount() == 0) {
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
			auto route = std::find_if(routes->begin(), routes->end(),
			                          [&](const QuackapiRoute &entry) { return entry.name == job.route; });
			outcome = run_handler(db, *route, job, *lease);
		} catch (const std::exception &ex) {
			outcome.failed = true;
			outcome.retry = true;
			outcome.error = ErrorData(ex).RawMessage();
		}
		Release(lease);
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
		if (!outcome.failed) {
			QuackapiFinishJob(*db, lease->delivery, keep_answer);
		} else if (lease->Stopped()) {
			QuackapiFailJob(*db, lease->delivery, true, SERVER_STOPPED, 0);
		} else {
			QuackapiFailJob(*db, lease->delivery, outcome.retry, outcome.error, -1, keep_answer);
		}
		return true;
	}
	return false;
}

bool QuackapiJobRunner::SendWebhook(const shared_ptr<DatabaseInstance> &db) {
	auto &state = QuackapiState::Get(*db);
	vector<string> queues;
	for (auto &webhook : state.SnapshotWebhooks()) {
		if (std::find(queues.begin(), queues.end(), webhook.queue) == queues.end()) {
			queues.push_back(webhook.queue);
		}
	}
	for (auto &name : queues) {
		QuackapiQueue queue;
		QuackapiDelivery delivery;
		if (!state.GetQueue(name, queue) || !QuackapiClaimJob(*db, queue, QUACKAPI_IS_WEBHOOK_MESSAGE, delivery)) {
			continue;
		}
		auto lease = Hold(std::move(delivery));
		QuackapiWebhookOutcome outcome;
		try {
			outcome = QuackapiDeliverWebhook(*db, *lease);
		} catch (const std::exception &ex) {
			outcome.error = ErrorData(ex).RawMessage();
		}
		Release(lease);
		if (outcome.delivered) {
			QuackapiFinishJob(*db, lease->delivery, nullptr);
		} else if (lease->Stopped()) {
			QuackapiFailJob(*db, lease->delivery, true, SERVER_STOPPED, 0);
		} else {
			QuackapiFailJob(*db, lease->delivery, outcome.retry, outcome.error);
		}
		return true;
	}
	return false;
}

} // namespace duckdb
