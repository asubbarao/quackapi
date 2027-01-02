#pragma once

#include <functional>
#include <cstdint>
#include <mutex>
#include <utility>

#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/storage/object_cache.hpp"

namespace duckdb {

class DatabaseInstance;
class Connection;

//! Which point in a matched route's request lifecycle executes middleware.
enum class QuackapiMiddlewarePhase : uint8_t {
	BEFORE = 0,
	AFTER = 1,
	//! AFTER, and also for requests that were refused before any handler ran: 401, 403, 404, 405, 429.
	AFTER_ALL = 2,
};

//! A SQL middleware definition. `group_name` empty means every route.
//! Definitions are kept in their own ObjectCache entry so separately-loaded
//! extension copies share one registry for each DatabaseInstance.
struct QuackapiMiddleware {
	string name;
	QuackapiMiddlewarePhase phase = QuackapiMiddlewarePhase::BEFORE;
	string group_name;
	string handler_sql;
	//! Stable creation order. CREATE OR REPLACE retains this value.
	uint64_t registration_order = 0;
};

//! Types every unprotected `$body` reference as `($body::<sql_type>)` (quackapi_server.cpp).
string QuackapiRewriteTypedBody(const string &sql, const string &sql_type);
//! The SQL type that a BODY TYPE declaration gives `$body` (quackapi_server.cpp). False with an error when it is
//! invalid.
bool QuackapiTypedBodySqlType(Connection &con, const string &body_type, string &sql_type, string &error);

//! The SQL with each $name outside quotes and comments replaced by what `replacement` returns for the name.
string QuackapiReplaceParameters(const string &sql, const std::function<string(const string &name)> &replacement);

//! Request/response values exposed to the middleware executor. Server code
//! populates request fields after routing and authentication, and applies the
//! mutable response fields if ExecuteQuackapiMiddleware returns false.
struct QuackapiMiddlewareContext {
	string method;
	string path;
	string route_name;
	string group_name;
	string request_id;
	string request_body;
	//! The matched route declared BODY BLOB: $body binds as exact BLOB bytes, not text.
	bool body_blob = false;
	string headers_json;
	string query_json;
	//! What the path captured, as a JSON object.
	string path_json;
	string client_ip;
	string auth_subject;
	//! The response status/body visible to AFTER middleware. For BEFORE hooks,
	//! status is 0 until the route produces a response.
	int32_t status = 0;
	string response_body;
	//! The middleware wrote response_body itself, so no error handler replaces it.
	bool own_body = false;
	vector<std::pair<string, string>> response_headers;
	//! Total request deadline selected by quackapi_serve. The executor always
	//! inherits a tighter active deadline when one is already installed.
	int64_t timeout_ms = 30000;
	int64_t elapsed_ms = 0;
};

//! Whether a handler's parameter is a claim, as in $claims_sub, and which.
bool QuackapiIsClaimsParameter(const string &name, string &claim_key);
//! What it is bound to. Only ever from the verified credential; NULL without the claim.
Value QuackapiClaimValue(const unordered_map<string, string> &claims, const string &claim_key);

//! False for a header that could split the response or that only the server may set.
bool QuackapiIsSafeResponseHeader(const string &name, const string &value);

//! Middleware SQL receives only named prepared-statement parameters; server
//! code must never interpolate request values into handler_sql.
//!
//! Available in both phases: $request_id, $method, $path, $route, $group,
//! $client_ip, $auth_subject, $headers_json, $query_json, $path_json, $body.
//! AFTER additionally receives $status and $elapsed_ms. Values that are not
//! available (for example $auth_subject on a public route) bind SQL NULL.
//!
//! A middleware may return zero rows for a no-op/audit-only statement. Rows it
//! does return must use these typed control columns:
//!   allow        BOOLEAN NOT NULL (false stops the request)
//!   status       INTEGER NULL     (valid HTTP status when allow=false)
//!   body         VARCHAR NULL     (response body when allow=false)
//!   header_name  VARCHAR NULL
//!   header_value VARCHAR NULL
//! `header_name` and `header_value` must be present together. Header rows may
//! be emitted alongside a control row. The server validates this contract and
//! fails closed on invalid results or execution errors.
constexpr idx_t QUACKAPI_MIDDLEWARE_MAX_SQL_BYTES = 16 * 1024;
constexpr idx_t QUACKAPI_MIDDLEWARE_MAX_DEFINITIONS = 64;
constexpr idx_t QUACKAPI_MIDDLEWARE_MAX_RESULT_ROWS = 64;
constexpr idx_t QUACKAPI_MIDDLEWARE_MAX_HEADER_BYTES = 8 * 1024;
constexpr idx_t QUACKAPI_MIDDLEWARE_MAX_BODY_BYTES = 1024 * 1024;

string QuackapiMiddlewarePhaseName(QuackapiMiddlewarePhase phase);

//! Database-scoped middleware registry. This deliberately does not live in
//! QuackapiState: middleware has its own lifecycle and remains collision-free
//! if a static and a loadable copy of the extension are both present.
class QuackapiMiddlewareRegistry : public ObjectCacheEntry {
public:
	//! Up to 15 characters, so that no request has to allocate it to look the registry up.
	static constexpr const char *CACHE_KEY = "quackapi_mw";

	static string ObjectType() {
		return CACHE_KEY;
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		// DDL-defined behavior must not disappear under object-cache pressure.
		return optional_idx();
	}

	static QuackapiMiddlewareRegistry &Get(DatabaseInstance &db);

	//! CREATE [OR REPLACE] MIDDLEWARE. Replacing preserves registration order.
	void Add(const QuackapiMiddleware &middleware, bool or_replace);
	//! DROP MIDDLEWARE. Returns false if absent.
	bool Drop(const string &name);
	//! Applicable snapshot in deterministic lifecycle order. BEFORE runs global
	//! then group middleware; AFTER runs group then global middleware, AFTER ALL included.
	vector<QuackapiMiddleware> Snapshot(QuackapiMiddlewarePhase phase, const string &group_name);
	//! Whether that snapshot would hold any. Copies none of them.
	bool Has(QuackapiMiddlewarePhase phase, const string &group_name);
	//! Takes over every middleware of `from`.
	void CopyDefinitions(QuackapiMiddlewareRegistry &from);
	//! Full registration-order snapshot for quackapi_middlewares().
	vector<QuackapiMiddleware> SnapshotAll();
	//! As QuackapiState::EditDefinitions.
	template <class EDIT>
	void EditDefinitions(EDIT edit) {
		std::lock_guard<std::mutex> lock(mutex);
		edit(middlewares);
	}

private:
	bool HasNow(QuackapiMiddlewarePhase phase, const string &group_name);
	vector<QuackapiMiddleware> SnapshotNow(QuackapiMiddlewarePhase phase, const string &group_name);

	std::mutex mutex;
	vector<QuackapiMiddleware> middlewares;
	uint64_t next_registration_order = 1;
};

//! Parser extension for CREATE [OR REPLACE] / DROP MIDDLEWARE.
ParserExtension MiddlewareDdlParserExtension();

//! Why every request through a middleware with this SQL would fail, or an empty string. Runs nothing.
string QuackapiMiddlewareProblem(Connection &con, const string &handler_sql);

//! Introspection: name, phase, group_name, handler_sql, registration_order.
TableFunction GetQuackapiMiddlewaresFunction();

//! Execute matching SQL middleware in snapshot order. The caller must enforce
//! route authentication before this function; it receives only verified claims.
//!
//! Returns true when all hooks allow the next lifecycle stage. Returns false
//! when a hook blocks the request or when execution/output validation fails;
//! `context.status`/`response_body` then contain a safe response.
bool ExecuteQuackapiMiddleware(Connection &connection, DatabaseInstance &db, QuackapiMiddlewarePhase phase,
                               const string &group_name, QuackapiMiddlewareContext &context, bool authenticated,
                               const unordered_map<string, string> &claims);

} // namespace duckdb
