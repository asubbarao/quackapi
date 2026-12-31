#include "quackapi_idempotency.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "quackapi_queue.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_tenant.hpp"

namespace duckdb {

namespace {

unique_ptr<QueryResult> Checked(unique_ptr<QueryResult> result) {
	if (result->HasError()) {
		result->ThrowError();
	}
	return result;
}

//! A NULL status marks a commit in another database that has started.
void Keep(Connection &con, const string &key, const string &fingerprint, optional_ptr<const QuackapiKeptAnswer> answer,
          int64_t keep_sec) {
	const QuackapiKeptAnswer none;
	Checked(con.Query("INSERT OR REPLACE INTO " + QuackapiSharedPrefix(con) +
	                      "quackapi_idempotency_keys "
	                      "VALUES (?, ?, ?, ?, ?, " QUACKAPI_UTC_NOW ", " QUACKAPI_UTC_NOW " + to_seconds(?))",
	                  Value(key), Value(fingerprint),
	                  answer ? Value::INTEGER(answer->status) : Value(LogicalType::INTEGER),
	                  answer ? answer->HeadersValue() : none.HeadersValue(),
	                  Value::BLOB_RAW(answer ? answer->body : none.body), Value::BIGINT(keep_sec)));
}

//! The database that the transaction of `con` has written to, when that is not the one with the keys.
shared_ptr<AttachedDatabase> WroteElsewhere(Connection &con) {
	auto &context = *con.context;
	auto modified = MetaTransaction::Get(context).ModifiedDatabase();
	return modified && modified->GetName() != DatabaseManager::Get(context).GetDefaultDatabase()
	           ? modified->shared_from_this()
	           : nullptr;
}

//! A commit that failed like this did nothing, and says so for certain.
bool CommitDidNothing(const ErrorData &error) {
	return error.Type() == ExceptionType::TRANSACTION || error.Type() == ExceptionType::CONSTRAINT;
}

} // namespace

void QuackapiPrepareIdempotentRoute(DatabaseInstance &db) {
	QuackapiCheckConnection check(db);
	Checked((*check).Query("CREATE TABLE IF NOT EXISTS quackapi_idempotency_keys ("
	                       // A hash of the route, the caller and the key. The key itself is not kept.
	                       "key_hash VARCHAR PRIMARY KEY, "
	                       "request_hash VARCHAR NOT NULL, "
	                       "status INTEGER, "
	                       "headers STRUCT(\"name\" VARCHAR, \"value\" VARCHAR)[], "
	                       "body BLOB, "
	                       "created_at TIMESTAMP NOT NULL, "
	                       "expires_at TIMESTAMP NOT NULL)"));
}

idx_t QuackapiPurgeIdempotencyKeys(Connection &con, idx_t limit) {
	return Checked(con.Query("DELETE FROM quackapi_idempotency_keys WHERE key_hash IN ("
	                         "SELECT key_hash FROM quackapi_idempotency_keys WHERE expires_at <= " QUACKAPI_UTC_NOW
	                         " LIMIT " +
	                         std::to_string(limit) + ") RETURNING 1"))
	    ->RowCount();
}

QuackapiIdempotentRequest::QuackapiIdempotentRequest(QuackapiState &state_p, string key_p, string fingerprint_p)
    : state(state_p), key(std::move(key_p)), fingerprint(std::move(fingerprint_p)) {
}

QuackapiIdempotentRequest::~QuackapiIdempotentRequest() {
	if (running) {
		auto &keys = state.RunningKeys();
		std::lock_guard<std::mutex> guard(keys.mutex);
		keys.fingerprints.erase(key);
	}
}

QuackapiKeyStatus QuackapiIdempotentRequest::Begin(Connection &con, QuackapiKeptAnswer &answer) {
	{
		// One process has the database open, so memory is enough to know which keys are in use, and a crash frees them.
		auto &keys = state.RunningKeys();
		std::lock_guard<std::mutex> guard(keys.mutex);
		auto entry = keys.fingerprints.emplace(key, fingerprint);
		if (!entry.second) {
			return entry.first->second == fingerprint ? QuackapiKeyStatus::RUNNING : QuackapiKeyStatus::OTHER_REQUEST;
		}
		running = true;
	}
	// Only now: an answer is stored before its key stops running, so none can appear after this read.
	auto kept = Checked(con.Query("SELECT request_hash, status, headers, body FROM " + QuackapiSharedPrefix(con) +
	                                  "quackapi_idempotency_keys "
	                                  "WHERE key_hash = ? AND expires_at > " QUACKAPI_UTC_NOW,
	                              Value(key)));
	if (kept->RowCount() == 0) {
		return QuackapiKeyStatus::NEW;
	}
	auto &rows = kept->Collection();
	if (rows.GetValue(0, 0).GetValue<string>() != fingerprint) {
		return QuackapiKeyStatus::OTHER_REQUEST;
	}
	auto status = rows.GetValue(1, 0);
	if (status.IsNull()) {
		return QuackapiKeyStatus::UNKNOWN_OUTCOME;
	}
	answer.status = status.GetValue<int32_t>();
	answer.ReadHeaders(rows.GetValue(2, 0));
	answer.body = StringValue::Get(rows.GetValue(3, 0));
	return QuackapiKeyStatus::ANSWERED;
}

void QuackapiIdempotentRequest::Commit(Connection &con, DatabaseInstance &db, const QuackapiKeptAnswer &answer,
                                       int64_t keep_sec) {
	const auto other = WroteElsewhere(con);
	if (!other) {
		Keep(con, key, fingerprint, answer, keep_sec);
		con.Commit();
		return;
	}
	Connection keys(db);
	Keep(keys, key, fingerprint, nullptr, keep_sec);
	// From here to the second Keep, a crash leaves the mark. A commit that reports an error may still have happened in
	// another system (a lost connection does not say), so the mark stays then too.
	may_have_committed = true;
	try {
		con.Commit();
	} catch (std::exception &ex) {
		if (other->GetCatalog().IsDuckCatalog() && CommitDidNothing(ErrorData(ex))) {
			Checked(
			    keys.Query("DELETE FROM " + QuackapiSharedPrefix(keys) + "quackapi_idempotency_keys WHERE key_hash = ?",
			               Value(key)));
			may_have_committed = false;
		}
		throw;
	}
	Keep(keys, key, fingerprint, answer, keep_sec);
}

} // namespace duckdb
