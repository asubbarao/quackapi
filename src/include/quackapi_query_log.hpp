#pragma once
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/common/constants.hpp"
namespace duckdb {
class Connection;
class QuackapiRequestDefinitions;
// Request-local connections retain ownership across DuckDB worker threads.
struct QuackapiHttpRequestState : public ClientContextState {
	//! The request, while its handler runs.
	QuackapiRequestDefinitions *definitions = nullptr;
};
struct QuackapiSqlSubmissionState : public ClientContextState {
	idx_t id = DConstants::INVALID_INDEX;
	idx_t parent_query_id = DConstants::INVALID_INDEX;
	idx_t parent_connection_id = DConstants::INVALID_INDEX;
	string origin;
	void Reset() {
		id = DConstants::INVALID_INDEX;
		parent_query_id = DConstants::INVALID_INDEX;
		parent_connection_id = DConstants::INVALID_INDEX;
		origin.clear();
	}
};
//! True while this query is part of an HTTP request, a hook or a self-dispatch: waiting for every server could wait for
//! itself, and the SQL may be a client's.
bool QuackapiInsideRequest(ClientContext &context);
void QuackapiBeginSqlSubmission(Connection &con, const string &origin,
                                idx_t parent_query_id = DConstants::INVALID_INDEX,
                                idx_t parent_connection_id = DConstants::INVALID_INDEX);
//! Whether this thread asked for the query that runs. DuckDB evaluates parts of it on other threads.
bool QuackapiAskedForQuery(ClientContext &context);
} // namespace duckdb
