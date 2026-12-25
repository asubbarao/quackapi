//===----------------------------------------------------------------------===//
// quackapi_idempotency.hpp
//
// IDEMPOTENT routes: a request repeated with the same key gets the first request's answer, and the handler does not
// run again. The answer is committed in the handler's own transaction, so a crash leaves both or neither.
//
// A transaction writes to one database only. For a handler that writes somewhere other than the default database,
// where the keys are, the key is first marked as being committed. If the process dies before the answer is stored, that
// mark remains, and a repeated request is told that the outcome is not known instead of running the handler again.
//===----------------------------------------------------------------------===//
#pragma once

#include "quackapi_jobs.hpp"

namespace duckdb {

//! Creates the table. For CREATE ROUTE ... IDEMPOTENT.
void QuackapiPrepareIdempotentRoute(DatabaseInstance &db);
idx_t QuackapiPurgeIdempotencyKeys(Connection &con, idx_t limit);

enum class QuackapiKeyStatus : uint8_t {
	//! First use, or the last answer has expired: run the handler.
	NEW,
	//! Answered before; the answer is given back.
	ANSWERED,
	//! The key was used for a different request.
	OTHER_REQUEST,
	//! The first request is still running.
	RUNNING,
	//! The process died while the handler's commit was in progress.
	UNKNOWN_OUTCOME
};

//! One request with a key. While it exists, other requests with that key get RUNNING.
class QuackapiIdempotentRequest {
public:
	//! `key` identifies route, caller and key; `fingerprint` the content of the request.
	QuackapiIdempotentRequest(QuackapiState &state, string key, string fingerprint);
	~QuackapiIdempotentRequest();
	QuackapiIdempotentRequest(const QuackapiIdempotentRequest &) = delete;
	QuackapiIdempotentRequest &operator=(const QuackapiIdempotentRequest &) = delete;

	QuackapiKeyStatus Begin(Connection &con, QuackapiKeptAnswer &answer);
	//! Commits the open transaction of `con`, in which the handler ran, together with its answer. Throws when the
	//! handler's transaction could not commit; nothing is kept then.
	void Commit(Connection &con, DatabaseInstance &db, const QuackapiKeptAnswer &answer, int64_t keep_sec);
	//! After Commit() threw: the handler's writes may have been committed, so it must not run again.
	bool MayHaveCommitted() const {
		return may_have_committed;
	}

private:
	QuackapiState &state;
	const string key;
	const string fingerprint;
	bool running = false;
	bool may_have_committed = false;
};

} // namespace duckdb
