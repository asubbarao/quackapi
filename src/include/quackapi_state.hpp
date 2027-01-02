#pragma once

#include "duckdb/common/types/value.hpp"

#include <memory>
#include <set>
#include <atomic>
#include <condition_variable>
#include <future>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>

#include <functional>
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/storage/object_cache.hpp"

#include "quackapi_api_keys.hpp"
#include "quackapi_handler_cache.hpp"
#include "quackapi_password.hpp"
#include "quackapi_hook.hpp"
#include "quackapi_lane.hpp"
#include "quackapi_openapi.hpp"
#include "quackapi_paginate.hpp"
#include "quackapi_response_cache.hpp"
#include "quackapi_recording.hpp"
#include "quackapi_secret.hpp"
#include "quackapi_server.hpp"
#include "quackapi_static.hpp"
#include "quackapi_table_routes.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_upload.hpp"

namespace duckdb_re2 {
class RE2;
} // namespace duckdb_re2

namespace duckdb {

class DatabaseInstance;

//! Auth scheme kind registered via CREATE AUTH.
enum class QuackapiAuthKind : uint8_t {
	API_KEY = 0,
	JWT_HS256 = 1,
	//! Signed by an identity provider; verified with the public keys at a JWKS address.
	JWT_RS256 = 2,
	JWT_ES256 = 3,
	//! The sender signs the request body with a shared secret, as webhooks do.
	HMAC = 4,
	//! A user name and password in every request, checked against a hash a query returns.
	BASIC = 5,
	//! quackapi itself signs AI assistants in and issues their tokens (quackapi_oauth.hpp).
	OAUTH_SERVER = 6,
};

inline bool QuackapiAuthIsJwt(QuackapiAuthKind kind) {
	return kind != QuackapiAuthKind::API_KEY && kind != QuackapiAuthKind::HMAC && kind != QuackapiAuthKind::BASIC;
}
//! "API_KEY", "JWT_HS256", "JWT_RS256", "JWT_ES256", "HMAC", "BASIC" or "OAUTH_SERVER".
const char *QuackapiAuthKindName(QuackapiAuthKind kind);

//! What an HMAC scheme signs, and where the signature is.
enum class QuackapiSignatureStyle : uint8_t { STANDARD = 0, STRIPE = 1, GITHUB = 2, SLACK = 3 };

//! One registered auth scheme. Secret is never exposed via table functions.
struct QuackapiAuth {
	string name;
	QuackapiAuthKind kind = QuackapiAuthKind::API_KEY;
	//! For API_KEY: header to read (default "X-API-Key"; empty when only query_param or cookie is named).
	//! Authorization: Bearer is always accepted as a fallback for API_KEY.
	string header = "X-API-Key";
	//! For JWT_HS256 and HMAC: the shared secret. Empty for the other kinds.
	QuackapiSecret secret;
	//! For JWT_RS256 / JWT_ES256: address of the provider's JSON Web Key Set.
	string jwks_url;
	//! JWT: required `iss` and required member of `audience_claim`. Empty = not checked (JWT_HS256 only).
	string issuer;
	string audience;
	string audience_claim = "aud";
	//! JWT and API_KEY: cookie to read the credential from when no header carries one. Empty = none.
	string cookie;
	//! JWT and API_KEY: claim that names the caller's tenant, whose own database the request then uses. Empty = no
	//! tenants.
	string tenant_claim;
	//! JWT: clock difference accepted on exp and nbf.
	int64_t leeway_seconds = 0;
	//! JWKS: how old fetched keys get before they are fetched again.
	int64_t refresh_seconds = 600;
	//! JWKS: scopes an AI assistant asks the provider for when it signs its user in. Not checked on tokens.
	string scope;
	//! HMAC: also accepted, while a sender changes to a new secret.
	QuackapiSecret previous_secret;
	QuackapiSignatureStyle signature_style = QuackapiSignatureStyle::STANDARD;
	//! HMAC: how far the signed time may be from now, in either direction.
	int64_t tolerance_sec = 300;
	//! API_KEY: query parameter that may carry the key. Empty = none.
	string query_param;
	//! JWT: route that answers a user name and password with a token. Only described, for the Authorize button of
	//! /docs.
	string token_url;
	//! BASIC: SELECT with $username. Its first column is the password hash; the others become claims.
	string users_sql;
	//! OAUTH_SERVER: the BASIC scheme or, with users_login, the CREATE LOGIN that says who may sign in.
	string users_from;
	bool users_login = false;
	//! OAUTH_SERVER: an assistant that does nothing for this long has to sign in again.
	int64_t idle_seconds = 30 * 86400;

	//! Restored from a file that does not hold the secret (quackapi_saved.hpp). Every request must be
	//! refused: anyone can sign with an empty key.
	bool NeedsSecret() const {
		return (kind == QuackapiAuthKind::JWT_HS256 || kind == QuackapiAuthKind::HMAC) && secret.Empty();
	}
	void ReadSecrets(DatabaseInstance &db) {
		secret.Read(db);
		previous_secret.Read(db);
	}
	void TryReadSecrets(DatabaseInstance &db) {
		secret.TryRead(db);
		previous_secret.TryRead(db);
	}
};

//! Where a route param is bound from (FastAPI Query / Header / Cookie).
enum class QuackapiParamSource : uint8_t {
	QUERY = 0,  // default: query string (+ path captures still win by pattern)
	HEADER = 1, // request header (name: external_name or underscore→hyphen of name)
	COOKIE = 2, // Cookie header field (name: external_name or param name)
};

//! Optional/constraint metadata for a route parameter (FastAPI Query/Header/Cookie parity).
//! Declared via CREATE ROUTE … PARAM <name> [TYPE] [HEADER|COOKIE [name]] [DEFAULT …] [GE/…]
struct QuackapiParamSpec {
	string name;
	//! Optional type hint (INTEGER, BIGINT, VARCHAR, …). Empty = infer from SQL.
	string type_name;
	QuackapiParamSource source = QuackapiParamSource::QUERY;
	//! Wire name for HEADER/COOKIE when different from param name. Empty = derive:
	//! HEADER → name with '_' → '-'; COOKIE → param name as-is.
	string external_name;
	bool has_default = false;
	bool default_is_null = false;
	//! Raw default literal (digits / true / false / unquoted text). Empty when default_is_null.
	string default_raw;
	//! Original literal type/value, retained across DDL planning for VARIANT binding.
	Value default_variant;
	bool has_ge = false;
	Value ge;
	bool has_gt = false;
	Value gt;
	bool has_le = false;
	Value le;
	bool has_lt = false;
	Value lt;
	bool has_min_length = false;
	idx_t min_length = 0;
	bool has_max_length = false;
	idx_t max_length = 0;
	//! PATTERN: a regular expression the text must match somewhere, like Pydantic's.
	string pattern;
	bool has_multiple_of = false;
	Value multiple_of;
	//! MIN_ITEMS, MAX_ITEMS: how many values a list may have. The other limits hold for each value.
	bool has_min_items = false;
	idx_t min_items = 0;
	bool has_max_items = false;
	idx_t max_items = 0;
	//! Only for the API docs.
	string description;
	string example;
	bool deprecated = false;
	bool hidden = false;
	//! Set from type_name and pattern when the route is created.
	LogicalType type;
	shared_ptr<const duckdb_re2::RE2> regex;
};

//! What the API docs say about a route beyond its SQL.
struct QuackapiRouteDocs {
	string summary;
	string description;
	//! Comma-separated.
	string tags;
	bool deprecated = false;
	//! HIDDEN: the route works but is not in the API description.
	bool hidden = false;
	//! OPENAPI '<json>': merged into what the API description says about the route.
	string openapi;
};

//! One column that RETURNS declares.
struct QuackapiReturnColumn {
	string name;
	string type_name;
	//! NOT NULL: a NULL here is a failure of the handler.
	bool not_null = false;
	//! Set from type_name when the route is created.
	LogicalType type;
	//! Nothing said the handler's type when the route was created, so requests are not held to `type`.
	bool open = true;
};

//! One durable job queue registered via CREATE QUEUE.
//! Jobs live in the shared `quackapi_jobs` table (survives restart in the .db
//! file). Queue options live on the DatabaseInstance (like routes) and must be
//! re-declared after reopen — same lifecycle as CREATE ROUTE.
struct QuackapiQueue {
	string name;
	//! Attempts before a job is moved to status='dead' (dead-letter).
	int32_t max_attempts = 3;
	//! Lease duration in seconds after a successful claim (visibility timeout).
	int32_t visibility_timeout_sec = 30;
	//! Base delay in seconds for exponential nack backoff: base^min(attempts,6).
	int32_t backoff_base_sec = 2;
	//! How long done and dead jobs are kept. 0: until somebody deletes them.
	int64_t keep_sec = 0;
	//! WITH (run = 'sql'): each payload is SQL, which a running server runs.
	bool runs_sql = false;
	//! How many of them at a time.
	int32_t at_once = 4;
	//! The lane in which they run. Empty for none.
	string lane;
	//! The time limit of each.
	int64_t timeout_ms = 3600000;
};

class QuackapiMountTargets;

//! CREATE MOUNT: a path below which another server answers what no route here does.
struct QuackapiMount {
	string name;
	//! '/legacy', or '/' for everything.
	string path;
	//! 'http://host:port', with a path that takes the place of `path` when there is one. Several are joined with ", ".
	string target;
	string require_auth;
	bool auth_optional = false;
	//! Scopes that the caller's key or token needs, all of them, separated by spaces.
	string require_scope;
	//! As on a route.
	string cors;
	//! Headers for the other server, which may be secrets: "<name>: <value>" lines. They replace the client's.
	string headers;
	//! Restored from a file that does not hold them. Nothing is sent on without them.
	bool headers_missing = false;
	//! Also send on the credential that REQUIRE checked.
	bool forward_credential = false;
	//! The path that each target is asked for regularly, or empty.
	string health;
	//! What is known about the targets now. Not part of the definition; AddMount() makes it.
	shared_ptr<QuackapiMountTargets> targets;
};

//! CREATE ERROR HANDLER: what answers a request that failed.
struct QuackapiErrorHandler {
	//! "404", "4XX", "5XX" or "ANY".
	string name;
	string handler_sql;
};

//! One registered route group (FastAPI APIRouter-style prefix + default auth).
//! Expanded into routes at CREATE ROUTE time — runtime registry stays flat.
struct QuackapiGroup {
	string name;
	//! Absolute URL prefix (must start with /). Joined onto route paths at CREATE.
	string prefix;
	//! Default auth scheme name. Empty = public. Inherited when route omits REQUIRE.
	string require_auth;
	//! Scopes that the caller's key or token needs, all of them, separated by spaces.
	string require_scope;
	//! OpenAPI tags CSV (e.g. "items,v1"). Inherited by routes that join the group.
	string tags;
	//! Seam for future shared policy / middleware name. Unused in v1 — do not depend.
	string policy;
	//! CORS list for the routes and streams that name none themselves. Empty = the server's.
	string cors;
};

class GraphqlSchema;

//! A table, view or route that a GraphQL endpoint shows.
struct QuackapiGraphqlTable {
	//! As the catalog spells it.
	string name;
	//! The mutations it has: any of CREATE, UPDATE and REMOVE. Empty = read-only.
	vector<QuackapiTableOperation> writes;
	//! The name is a CREATE ROUTE's instead.
	bool is_route = false;
};

//! CREATE GRAPHQL RELATION: how the rows of two tables belong together where no foreign key says so.
struct QuackapiGraphqlRelation {
	//! The field on `table`, answering with the one row of `target` whose target_columns equal its columns.
	string name;
	string table;
	vector<string> columns;
	string target;
	vector<string> target_columns;
	//! The field on `target` with all rows of `table` that belong to it. Empty = no such field.
	string inverse;
};

//! Named GraphQL-over-HTTP mount (CREATE GRAPHQL ROUTE). Independent of the
//! built-in POST /graphql global allowlist.
struct QuackapiGraphqlRoute {
	string name;
	//! Upper-case HTTP method; only POST. GET serves queries as well.
	string method = "POST";
	//! Absolute path, trailing slash stripped (except "/"). Schema is GET path+"/schema".
	string path;
	//! Per-route table allowlist (required, ≥1). Does not mutate global graphql_tables.
	vector<QuackapiGraphqlTable> tables;
	//! Empty = public. Non-empty = CREATE AUTH scheme name.
	string require_auth;
	//! Scopes that the caller's key or token needs, all of them, separated by spaces.
	string require_scope;
	//! Rows of a list whose query gives no `limit`.
	idx_t limit = 100;
	//! WITH (max_depth, max_rows, introspection). 0 and an empty text stand for the global setting.
	idx_t max_depth = 0;
	idx_t max_rows = 0;
	string introspection;
};

//! One registered route. Immutable once snapshotted; the registry replaces
//! entries wholesale on CREATE OR REPLACE ROUTE.
struct QuackapiRoute {
	string name;
	string method;      // upper-case: GET / POST / PUT / DELETE / PATCH / HEAD
	string pattern;     // e.g. /items/:id — ':name' and '{name}' segments capture path params
	string handler_sql; // the AS <select> body; named parameters ($id) bind request params
	int status = 200;   // success status code
	//! Empty = public. Non-empty = name of a CREATE AUTH scheme required to call.
	string require_auth;
	//! REQUIRE ... OPTIONAL: a request without a credential is served too, with every claim NULL.
	bool auth_optional = false;
	//! Scopes that the caller's key or token needs, all of them, separated by spaces.
	string require_scope;
	//! PARAM specs: optional defaults + FastAPI-style numeric/string constraints.
	vector<QuackapiParamSpec> params;
	//! Optional JSON Schema (draft) for the request body. Empty = no schema check.
	//! The community `json_schema` extension is resolved when the route is created;
	//! request time only loads the already-installed extension.
	string body_schema;
	//! Optional DuckDB JSON transform structure for a typed request body. The
	//! structure uses native DuckDB names (e.g. {"items":[{"id":"INTEGER"}]}),
	//! is checked by json_transform_strict, and lets $body bind as STRUCT/LIST
	//! without a duplicate application model. Empty = no typed body transform.
	string body_type;
	//! Explicit BODY BLOB: reserved $body binds exact application/octet-stream bytes.
	bool body_blob = false;
	//! BODY ARROW, CSV, NDJSON, PARQUET: quackapi_body() returns the rows of the request body.
	bool body_rows = false;
	//! Which of them, as in BODY CSV, NDJSON. Empty = ARROW alone. See QuackapiBodyFormats().
	string body_formats;
	//! The text between the parentheses after them. Empty = the columns the client sends, for ARROW alone.
	string body_columns;
	//! Group this route joined (empty if none). Pattern/auth already expanded.
	string group_name;
	QuackapiMemberAccess own;
	//! Its tags fall back to the group's.
	QuackapiRouteDocs docs;
	//! Send rows as they are produced instead of collecting the answer first. Not for parquet and binary.
	bool stream = false;
	//! CACHE: answer again from memory until the data changes, or with a TTL, for that long.
	bool cache = false;
	int64_t cache_ttl_ms = 0;
	//! PAGINATE BY: the answer is one page of rows in the order of these columns. handler_sql is already rewritten.
	vector<QuackapiPageKey> page_keys;
	//! Optional per-route request-body ceiling in bytes. Zero inherits the 8 MiB default.
	int64_t max_request_bytes = 0;
	//! RATE LIMIT <n> PER <seconds> [BY ip|token|key]. n==0 disables.
	int rate_limit_n = 0;
	int rate_limit_per_sec = 0;
	//! "ip" (default), "token" (Authorization / X-API-Key header raw), "key" alias of token.
	string rate_limit_by;
	//! Default response body format: "json" (default), "ndjson", "csv", "parquet", or "arrow".
	//! Explicit non-json wins over Accept negotiation; json allows Accept override.
	string response_format = "json";
	//! JSON shape for FORMAT json: "array" (default, `[{…}]`) or "object" (single row → `{…}`).
	//! Object requires exactly one row; >1 rows → 500. Only valid with FORMAT json.
	string response_envelope = "array";
	//! When handler returns 0 rows and this is set (≠0), respond with this status instead of
	//! the success STATUS + empty array/null. 0 = unset (default empty-result behavior).
	int empty_status = 0;
	//! Body for EMPTY STATUS responses. Empty string → `{"detail":"Not Found"}`.
	string empty_body;
	//! Per-request httplib socket read/write timeout in seconds. 0 = use serve
	//! defaults (QUACKAPI_DEFAULT_IO_TIMEOUT_SEC / quackapi_serve read/write_timeout_sec).
	//! When set, HandleRequest extends SO_RCVTIMEO/SO_SNDTIMEO and the active
	//! SocketStream select deadlines for this connection only.
	int32_t timeout_sec = 0;
	//! Optional six-field cron expression (seconds first), owned by cronjob.
	//! Empty means this route is not scheduled.
	string schedule;
	//! Set for a route made by CREATE API FOR TABLE, whose SQL is written per request. `handler_sql` is then what it
	//! runs for a plain request, and what quackapi_routes() shows.
	shared_ptr<const QuackapiTableApi> table_api;
	//! MCP TOOL '<description>': offer this route to AI assistants at /mcp. Empty means it is not offered.
	string mcp_description;
	//! ASYNC: answer 202 and run the handler as a job of this queue. Empty = the client waits for the answer.
	string async_queue;
	//! How long the job may run, and how long it and its answer are kept once it has ended.
	int64_t async_timeout_sec = 3600;
	int64_t async_keep_sec = 86400;
	//! Which of a queue's waiting jobs runs first.
	int32_t async_priority = 0;
	//! IDEMPOTENT: the request header with the key. Empty = the route runs every request.
	string idempotency_header;
	//! A request without a key gets 400 instead of running unprotected.
	bool idempotency_required = false;
	//! Allows a public route, where all clients share one set of keys.
	bool idempotency_shared = false;
	int64_t idempotency_keep_sec = 86400;
	//! RETURNS (...): the columns of the answer, checked when the route is created and on every request.
	vector<QuackapiReturnColumn> returns;
	//! CORS '<origins>': who may call this route from a web page. Empty = the server's cors_origins, "none" = nobody.
	string cors;
	//! WITH (extra := 'forbid'): refuse query parameters and body fields that the handler does not read.
	bool forbid_extra = false;
	//! Why a restored route cannot answer, for example because a type it names is gone. Every request gets a 500.
	string problem;
};

//! CREATE WEBHOOK: where messages go and how they are signed. The secret is never shown.
struct QuackapiWebhook {
	string name;
	//! Empty = every message names its own address, and each address has its own secret derived from `secret`.
	string url;
	//! "whsec_" and the key in base64, as Standard Webhooks writes it.
	QuackapiSecret secret;
	string queue = "webhooks";
	//! For one attempt, from connecting to the end of the answer.
	int64_t timeout_sec = 10;
	bool allow_http = false;
	bool allow_private = false;
};

//! Wakes the background workers when there may be a job. Shared, so a worker can wait without holding the database.
struct QuackapiJobSignal {
	std::mutex mutex;
	std::condition_variable changed;
	uint64_t count = 0;
	//! How many jobs of each queue WITH (run = 'sql') run, on all servers together, and how many have ended.
	unordered_map<string, int32_t> sql_running;
	uint64_t sql_ended = 0;

	void Notify() {
		{
			std::lock_guard<std::mutex> guard(mutex);
			count++;
		}
		changed.notify_all();
	}
};

//! The idempotency keys whose request is running now, each with the fingerprint of that request.
struct QuackapiRunningKeys {
	std::mutex mutex;
	unordered_map<string, string> fingerprints;
};

//! Row-access policy: predicate over table columns + $claims_* (JWT/auth claims).
//! CREATE ROW ACCESS POLICY name AS (col [type], ...) RETURNS BOOLEAN USING (expr)
struct QuackapiRowAccessPolicy {
	string name;
	//! Argument column names from the AS (...) signature (order preserved).
	vector<string> arg_columns;
	//! Optional type names parallel to arg_columns (may be empty strings).
	vector<string> arg_types;
	//! Boolean SQL expression; may reference arg column names and $claims_*.
	string expression;
};

//! Dynamic data masking policy: rewrite a column value from claims context.
//! CREATE MASKING POLICY name ON <type> USING (expr) — `val` is the column value.
struct QuackapiMaskingPolicy {
	string name;
	string value_type; // e.g. VARCHAR, INTEGER
	//! SQL expression returning the same type; use identifier `val` for the raw value.
	string expression;
};

//! Table binding for a row-access policy (ALTER TABLE … ADD ROW ACCESS POLICY).
struct QuackapiRowAccessBinding {
	string table_name;
	string policy_name;
	//! Table columns mapped onto the policy signature (same arity as policy args).
	vector<string> columns;
};

//! Column binding for a masking policy (ALTER TABLE … SET MASKING POLICY).
struct QuackapiMaskingBinding {
	string table_name;
	string column_name;
	string policy_name;
};

//! Transport for CREATE STREAM: SSE (GET, text/event-stream) or WebSocket (WS).
enum class QuackapiStreamTransport : uint8_t {
	SSE = 0,
	WS = 1,
};

//! One push stream registered via CREATE STREAM. Each result row is one SSE
//! event or one WebSocket text frame. Optional interval re-runs the SELECT for
//! polling/tailing — no separate thread pool (blocks the httplib worker).
struct QuackapiStream {
	string name;
	string method = "GET"; // GET for SSE, WS for WebSocket
	string pattern;        // e.g. /events
	string handler_sql;    // AS <select>; named params bind like routes
	//! 0 = run SELECT once and close the stream. >0 = re-run after each empty/full cycle.
	int64_t interval_ms = 0;
	QuackapiStreamTransport transport = QuackapiStreamTransport::SSE;
	//! Auth scheme checked before the stream opens (REQUIRE, or the group's). Empty = public.
	string require_auth;
	//! REQUIRE ... OPTIONAL, as on a route.
	bool auth_optional = false;
	//! Scopes the credential must all have (SCOPE), separated by spaces. Empty = none.
	string require_scope;
	//! Group whose prefix and auth this stream took; its middleware runs too.
	string group_name;
	QuackapiMemberAccess own;
	//! As for a route.
	string cors;
};

//! While one lives, this thread takes names that differ only in case for two names. Only for restoring: older versions
//! told such names apart, so a file can hold both.
class QuackapiExactNames {
public:
	QuackapiExactNames();
	~QuackapiExactNames();
	QuackapiExactNames(const QuackapiExactNames &) = delete;
	QuackapiExactNames &operator=(const QuackapiExactNames &) = delete;
};
//! Whether two definitions have the same name. Case does not count, as in SQL.
bool QuackapiSameName(const string &left, const string &right);

//! The jobs that workers of this process are on. Nobody else can write the file, so their leases can't run out: when
//! they seem to, the clock was set, or the machine slept.
class QuackapiHeldJobs : public std::enable_shared_from_this<QuackapiHeldJobs> {
public:
	std::shared_ptr<void> Hold(int64_t job_id);
	//! "id NOT IN (...)", or "true".
	string Others();

private:
	std::mutex mutex;
	std::set<int64_t> ids;
};

//! Per-database quackapi state: the route registry, auth registry, and running servers.
//! Lives in the DatabaseInstance's ObjectCache (non-evictable), so LOAD never
//! touches the user's catalog and state dies with the database.
class QuackapiState : public ObjectCacheEntry {
public:
	//! Passwords of BASIC schemes.
	QuackapiPasswordChecker passwords;

	static constexpr const char *CACHE_KEY = "quackapi_state";

	~QuackapiState() override;

	static string ObjectType() {
		return "quackapi_state";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		// Invalid index marks the entry non-evictable — the registry must never
		// be dropped by cache pressure.
		return optional_idx();
	}

	//! The registries, or the copy of them that this thread is changing: see QuackapiStaging.
	static QuackapiState &Get(DatabaseInstance &db);
	//! Always the ones that requests read, with the servers, caches and signals.
	static QuackapiState &Live(DatabaseInstance &db);
	//! Takes over every definition of `from` except API keys. Requests see all of the changes to one registry at once.
	void CopyDefinitions(QuackapiState &from);
	//! Says that this scheme is the same as in `from`, so that streams it opened stay open.
	void KeepAuthVersion(const string &name, QuackapiState &from);
	//! The mount has not changed, so what `from` knows about its targets still holds.
	void KeepMountTargets(const string &name, QuackapiState &from);
	//! Tells the servers that all routes may be other ones.
	void TellServersOfReload(const vector<string> &dropped) {
		TellServers(dropped, SnapshotRoutes());
	}
	const std::shared_ptr<QuackapiDefinitionGate> &DefinitionGate() const {
		return definition_gate;
	}
	//! Database-scoped quotas; raw credentials are never retained as keys.
	bool AllowRateLimit(const string &route, const string &client, int limit, int per_sec, int &retry_after);
	void ClearRouteRateLimit(const string &route);

	//! CREATE [OR REPLACE] ROUTE. Throws on duplicate name unless or_replace.
	void AddRoute(const QuackapiRoute &route, bool or_replace);
	void AddRoutes(const vector<QuackapiRoute> &new_routes, bool or_replace);
	//! Publish the routes of one table's API at once. Replacing an API also removes the routes the new one lacks.
	void AddTableApi(const string &table, const vector<QuackapiRoute> &new_routes, bool or_replace);
	//! Remove the generated routes of a table and return how many there were.
	idx_t DropTableApi(const string &table);
	//! DROP ROUTE. Returns false if no such route.
	bool DropRoute(const string &name);
	vector<QuackapiRoute> SnapshotRoutes();
	//! Shared immutable view for the HTTP hot path (refcount only — no deep copy).
	shared_ptr<const vector<QuackapiRoute>> LiveRoutes();
	QuackapiUploadStore &UploadStore() {
		return upload_store;
	}
	QuackapiHandlerCache &HandlerCache() {
		return handler_cache;
	}
	QuackapiKeptDocuments &Documents() {
		return documents;
	}
	QuackapiKeptConnections &KeptConnections() {
		return kept_connections;
	}
	QuackapiResponseCache &ResponseCache() {
		return response_cache;
	}
	QuackapiRecorder &Recorder() {
		return recorder;
	}

	//! CREATE [OR REPLACE] STREAM. Throws on duplicate name unless or_replace.
	void AddStream(const QuackapiStream &stream, bool or_replace);
	//! DROP STREAM. Returns false if no such stream.
	bool DropStream(const string &name);
	vector<QuackapiStream> SnapshotStreams();
	//! Shared immutable view for the HTTP hot path (refcount only — no deep copy).
	shared_ptr<const vector<QuackapiStream>> LiveStreams();

	//! CREATE [OR REPLACE] STATIC. Throws on a duplicate name unless or_replace, and on a prefix that is taken.
	void AddStatic(const QuackapiStaticFolder &folder, bool or_replace);
	//! Answers 404 for everything in a restored folder that this session may not read, until it is created again.
	void CloseStatic(const string &name);
	bool StaticIsClosed(const string &name);
	//! DROP STATIC. Returns false if no such folder.
	bool DropStatic(const string &name);
	//! Shared immutable view, the longest prefix first.
	shared_ptr<const vector<QuackapiStaticFolder>> LiveStatics();

	//! CREATE [OR REPLACE] HOOK. Throws on duplicate name unless or_replace.
	void AddHook(const QuackapiHook &hook, bool or_replace);
	//! DROP HOOK. Returns false if no such hook.
	bool DropHook(const string &name);
	//! In the order they were created.
	vector<QuackapiHook> SnapshotHooks();

	//! CREATE [OR REPLACE] GROUP. Throws on duplicate name unless or_replace.
	void AddMount(const QuackapiMount &mount, bool or_replace);
	bool DropMount(const string &name);
	//! The mount with the longest path that covers this one.
	bool FindMount(const string &path, QuackapiMount &out);
	vector<QuackapiMount> SnapshotMounts();

	void AddErrorHandler(const QuackapiErrorHandler &handler, bool or_replace);
	bool DropErrorHandler(const string &name);
	//! The handler for exactly this status, else for its class, else for any.
	bool FindErrorHandler(int status, QuackapiErrorHandler &out);
	vector<QuackapiErrorHandler> SnapshotErrorHandlers();

	//! Also gives the group's prefix, sign-in, scopes, tags and CORS to the routes, streams and static folders that are
	//! in it already. All of them change, or nothing does.
	void AddGroup(DatabaseInstance &db, const QuackapiGroup &group, bool or_replace);
	//! DROP GROUP. Its members stay as they are. Returns false if missing.
	bool DropGroup(const string &name);
	//! Lookup by name. Returns false if not registered.
	bool GetGroup(const string &name, QuackapiGroup &out);
	vector<QuackapiGroup> SnapshotGroups();
	//! The names of the routes, streams and static folders in a group.
	vector<string> GroupMembers(const string &group_name);

	//! CREATE [OR REPLACE] AUTH. Throws on duplicate name unless or_replace.
	void AddAuth(const QuackapiAuth &auth, bool or_replace);
	//! DROP AUTH. Also removes API keys bound to that auth name. Returns false if missing.
	bool DropAuth(const string &name);
	//! Lookup by name. Returns false if not registered.
	bool GetAuth(const string &name, QuackapiAuth &out);
	//! Another number after every CREATE, REPLACE or DROP of this scheme. 0 when it is not registered.
	idx_t AuthVersion(const string &name);
	//! Another number after every change to what the OpenAPI document says besides routes: auth schemes, API keys with
	//! a quota and error handlers.
	idx_t DescribedVersion();
	vector<QuackapiAuth> SnapshotAuths();

	//! Store an issued key. Throws if its scheme is missing or not API_KEY. Fills in what the caller left out.
	void AddApiKey(QuackapiApiKeyEntry &entry);
	QuackapiApiKeys &ApiKeys() {
		return api_keys;
	}

	//! CREATE [OR REPLACE] QUEUE. Throws on duplicate name unless or_replace.
	void AddQueue(const QuackapiQueue &queue, bool or_replace);
	//! DROP QUEUE. Returns false if no such queue. Does not delete job rows.
	bool DropQueue(const string &name);
	//! Lookup by name. Returns false if not registered.
	bool GetQueue(const string &name, QuackapiQueue &out);
	vector<QuackapiQueue> SnapshotQueues();

	//! CREATE [OR REPLACE] WEBHOOK. Throws on duplicate name unless or_replace.
	void AddWebhook(const QuackapiWebhook &webhook, bool or_replace);
	bool DropWebhook(const string &name);
	bool GetWebhook(const string &name, QuackapiWebhook &out);
	vector<QuackapiWebhook> SnapshotWebhooks();

	const std::shared_ptr<QuackapiJobSignal> &JobSignal() const {
		return job_signal;
	}
	QuackapiRunningKeys &RunningKeys() {
		return running_keys;
	}

	//! Shared queue delivery fence for this database. It serializes dequeue,
	//! expiry recovery, acknowledgement, retry, and lease renewal across static
	//! and loadable copies of the extension.
	std::mutex &DequeueClaimMutex() {
		return dequeue_claim_mutex;
	}
	QuackapiLanes &Lanes() {
		return lanes;
	}
	QuackapiHeldJobs &HeldJobs() {
		return *held_jobs;
	}

	//! Start serving on host:port. Throws if a server already listens there.
	void StartServer(DatabaseInstance &db, const string &host, int port, const QuackapiServeOptions &opts);
	//! Stop the server on port (any host). Returns false if none.
	bool StopServer(int port);
	//! Stop all servers (used at teardown).
	void StopAllServers();
	//! Wait until the stopped servers on this port (0 = every stopped server) have finished their running requests.
	//! Not for the first `skip` that were ever stopped.
	void WaitForStoppedServers(int port = 0, idx_t skip = 0);
	idx_t CountStoppedServers();
	//! Permanently reject new work, then drain HTTP closers and admitted native SQL calls. With at_once, running
	//! requests get only the drain time that was asked for, by default none, instead of as long as they take.
	void Shutdown(bool at_once = false);
	//! Admission is balanced by EndNativeSqlCall after all child tasks have finished.
	void BeginNativeSqlCall();
	void EndNativeSqlCall();
	//! True when a quackapi server is registered on this port (any host).
	bool HasServerOnPort(int port);
	//! Host for the server on port, if any. Returns false if none.
	bool GetServerHost(int port, string &host_out);
	//! (host, port, http_client_active, http_client_reason) for each running server.
	vector<QuackapiServerLoad> ListServers();
	//! Runs `callback` on every running server while none can stop.
	void ForEachServer(const std::function<void(QuackapiHttpServer &)> &callback);
	//! Snapshot one server's request ring; port 0 means the only running server.
	//! A port is required when more than one server is running.
	vector<QuackapiRequestRecord> SnapshotRequests(int port = 0, int64_t after = 0);
	//! Snapshot telemetry sinks; port 0 means the only running server.
	//! A port is required when more than one server is running.
	vector<QuackapiTelemetryStatus> SnapshotTelemetryStatus(int port = 0);
	//! Flush queued telemetry for one running server. Port 0 means the only server.
	//! A port is required when more than one server is running.
	bool FlushTelemetry(int port = 0);

	// --- Row access + masking policies (JWT/claims keyed, not DB roles) ---
	void AddRowAccessPolicy(const QuackapiRowAccessPolicy &policy, bool or_replace);
	bool DropRowAccessPolicy(const string &name);
	bool GetRowAccessPolicy(const string &name, QuackapiRowAccessPolicy &out);
	vector<QuackapiRowAccessPolicy> SnapshotRowAccessPolicies();

	void AddMaskingPolicy(const QuackapiMaskingPolicy &policy, bool or_replace);
	bool DropMaskingPolicy(const string &name);
	bool GetMaskingPolicy(const string &name, QuackapiMaskingPolicy &out);
	vector<QuackapiMaskingPolicy> SnapshotMaskingPolicies();

	//! Bind / unbind row-access policy on a table. Throws if policy missing or arity mismatch.
	void BindRowAccessPolicy(const QuackapiRowAccessBinding &binding, bool or_replace);
	bool UnbindRowAccessPolicy(const string &table_name, const string &policy_name);
	vector<QuackapiRowAccessBinding> SnapshotRowAccessBindings();

	void BindMaskingPolicy(const QuackapiMaskingBinding &binding, bool or_replace);
	bool UnbindMaskingPolicy(const string &table_name, const string &column_name);
	vector<QuackapiMaskingBinding> SnapshotMaskingBindings();

	// --- Tables of the built-in POST /graphql; none are shown until registered ---
	//! Register a main-schema table/view for GraphQL. Throws on duplicate unless or_replace.
	void AddGraphqlTable(const QuackapiGraphqlTable &table, bool or_replace);
	//! Returns false if not registered.
	bool DropGraphqlTable(const string &name, bool is_route);
	void ClearGraphqlTables();
	//! Sorted by name.
	vector<QuackapiGraphqlTable> SnapshotGraphqlTables();

	// --- CREATE GRAPHQL RELATION, for every GraphQL endpoint that shows both tables ---
	void AddGraphqlRelation(const QuackapiGraphqlRelation &relation, bool or_replace);
	bool DropGraphqlRelation(const string &table, const string &name);
	vector<QuackapiGraphqlRelation> SnapshotGraphqlRelations();

	// --- Named GraphQL mounts (CREATE GRAPHQL ROUTE) ---
	void AddGraphqlRoute(const QuackapiGraphqlRoute &route, bool or_replace);
	bool DropGraphqlRoute(const string &name);
	//! `path` without a trailing slash.
	bool GetGraphqlRoute(const string &path, QuackapiGraphqlRoute &out);
	vector<QuackapiGraphqlRoute> SnapshotGraphqlRoutes();

	//! The schema last made for `key`, unless the catalogs have changed since. Null when there is none.
	shared_ptr<const GraphqlSchema> FindGraphqlSchema(const string &key, const QuackapiCatalogStamp &stamp);
	void KeepGraphqlSchema(const string &key, const QuackapiCatalogStamp &stamp,
	                       shared_ptr<const GraphqlSchema> schema);

	//! Held while a statement runs, so that what changes meanwhile is known to be its work.
	std::recursive_mutex &StatementMutex() {
		return statement_mutex;
	}
	//! Calls `edit(vector<T> &)` for every registry, for ROLLBACK. It returns whether it changed the list, and requests
	//! see all of its changes to one registry at once.
	template <class EDIT>
	void EditDefinitions(EDIT edit) {
		{
			std::lock_guard<std::mutex> lock(auths_mutex);
			if (edit(auths)) {
				auth_versions.clear();
				for (auto &auth : auths) {
					auth_versions[auth.name] = ++last_auth_version;
				}
			}
		}
		{
			std::lock_guard<std::mutex> lock(policies_mutex);
			edit(row_access_policies);
			edit(row_access_bindings);
			edit(masking_policies);
			edit(masking_bindings);
		}
		auto edit_locked = [&](std::mutex &mutex, auto &list) {
			std::lock_guard<std::mutex> lock(mutex);
			edit(list);
		};
		edit_locked(error_handlers_mutex, error_handlers);
		edit_locked(mounts_mutex, mounts);
		edit_locked(groups_mutex, groups);
		edit_locked(queues_mutex, queues);
		lanes.Edit(edit);
		edit_locked(webhooks_mutex, webhooks);
		edit_locked(hooks_mutex, hooks);
		edit_locked(graphql_mutex, graphql_tables);
		edit_locked(graphql_mutex, graphql_relations);
		edit_locked(graphql_mutex, graphql_routes);
		{
			std::lock_guard<std::mutex> lock(streams_mutex);
			edit(streams);
			PublishStreams();
		}
		{
			std::lock_guard<std::mutex> lock(statics_mutex);
			auto folders = *live_statics;
			edit(folders);
			live_statics = make_shared_ptr<vector<QuackapiStaticFolder>>(std::move(folders));
		}
		vector<string> dropped;
		vector<QuackapiRoute> now;
		{
			std::lock_guard<std::mutex> lock(routes_mutex);
			for (auto &route : routes) {
				dropped.push_back(route.name);
			}
			edit(routes);
			PublishRoutes();
			now = routes;
		}
		// The servers note the routes that are there now last.
		TellServers(dropped, now);
	}

private:
	void AddRoutesInternal(vector<QuackapiRoute> proposed, const vector<QuackapiRoute> &new_routes, bool or_replace);
	void PublishRoutes();
	//! What the servers counted for dropped routes can go. Called without a lock.
	void TellServers(const vector<string> &dropped, const vector<QuackapiRoute> &added);
	void PublishStreams();

	struct RateLimitEntry {
		int count = 0;
		//! Where the client is in `by_expiry`.
		std::multimap<std::chrono::steady_clock::time_point, string>::iterator place;
	};
	//! The clients of one route in their current windows. Those whose window ends first leave first when there are too
	//! many: each route has its own, because many clients of one must not reset the counts of another.
	struct RateLimitBuckets {
		unordered_map<string, RateLimitEntry> clients;
		std::multimap<std::chrono::steady_clock::time_point, string> by_expiry;
	};
	static constexpr idx_t MAX_RATE_LIMIT_CLIENTS = 100000;
	std::recursive_mutex statement_mutex;
	const std::shared_ptr<QuackapiDefinitionGate> definition_gate = std::make_shared<QuackapiDefinitionGate>(*this);

	// The readers that a request can call, without regard for when it started.
	shared_ptr<const vector<QuackapiRoute>> LiveRoutesNow();
	shared_ptr<const vector<QuackapiStream>> LiveStreamsNow();
	shared_ptr<const vector<QuackapiStaticFolder>> LiveStaticsNow();
	bool StaticIsClosedNow(const string &name);
	bool FindMountNow(const string &path, QuackapiMount &out);
	bool FindErrorHandlerNow(int status, QuackapiErrorHandler &out);
	bool GetGroupNow(const string &name, QuackapiGroup &out);
	bool GetAuthNow(const string &name, QuackapiAuth &out);
	vector<QuackapiAuth> SnapshotAuthsNow();
	idx_t AuthVersionNow(const string &name);
	bool GetQueueNow(const string &name, QuackapiQueue &out);
	bool GetWebhookNow(const string &name, QuackapiWebhook &out);
	vector<QuackapiRowAccessBinding> SnapshotRowAccessBindingsNow();
	vector<QuackapiMaskingBinding> SnapshotMaskingBindingsNow();
	bool GetRowAccessPolicyNow(const string &name, QuackapiRowAccessPolicy &out);
	bool GetMaskingPolicyNow(const string &name, QuackapiMaskingPolicy &out);
	vector<QuackapiGraphqlTable> SnapshotGraphqlTablesNow();
	vector<QuackapiGraphqlRelation> SnapshotGraphqlRelationsNow();
	bool GetGraphqlRouteNow(const string &path, QuackapiGraphqlRoute &out);
	vector<QuackapiGraphqlRoute> SnapshotGraphqlRoutesNow();
	vector<QuackapiErrorHandler> SnapshotErrorHandlersNow();
	vector<QuackapiMount> SnapshotMountsNow();

	std::mutex rate_limit_mutex;
	unordered_map<string, RateLimitBuckets> rate_limits;

	std::mutex routes_mutex;
	vector<QuackapiRoute> routes;
	//! Published under routes_mutex; readers take a shared_ptr copy and drop the lock.
	shared_ptr<const vector<QuackapiRoute>> routes_live;

	QuackapiHandlerCache handler_cache;
	QuackapiKeptDocuments documents;
	QuackapiKeptConnections kept_connections;
	QuackapiResponseCache response_cache;
	QuackapiRecorder recorder;

	std::mutex streams_mutex;
	vector<QuackapiStream> streams;
	shared_ptr<const vector<QuackapiStream>> streams_live;

	std::mutex statics_mutex;
	case_insensitive_set_t closed_statics;
	shared_ptr<const vector<QuackapiStaticFolder>> live_statics = make_shared_ptr<vector<QuackapiStaticFolder>>();

	std::mutex hooks_mutex;
	vector<QuackapiHook> hooks;

	std::mutex groups_mutex;
	vector<QuackapiGroup> groups;

	std::mutex mounts_mutex;
	vector<QuackapiMount> mounts;

	std::mutex error_handlers_mutex;
	vector<QuackapiErrorHandler> error_handlers;

	std::mutex auths_mutex;
	vector<QuackapiAuth> auths;
	case_insensitive_map_t<idx_t> auth_versions;
	idx_t last_auth_version = 0;
	std::atomic<idx_t> described_version {0};
	QuackapiApiKeys api_keys;

	QuackapiLanes lanes;

	std::mutex queues_mutex;
	vector<QuackapiQueue> queues;
	//! Serialize queue delivery transitions for this database. Function-local
	//! statics are unsafe: static+loadable extension copies would each get an
	//! independent mutex, allowing concurrent HTTP workers to bypass the fence.
	std::mutex dequeue_claim_mutex;
	const std::shared_ptr<QuackapiHeldJobs> held_jobs = std::make_shared<QuackapiHeldJobs>();

	std::mutex webhooks_mutex;
	vector<QuackapiWebhook> webhooks;
	QuackapiUploadStore upload_store;
	const std::shared_ptr<QuackapiJobSignal> job_signal = std::make_shared<QuackapiJobSignal>();
	QuackapiRunningKeys running_keys;

	std::mutex policies_mutex;
	vector<QuackapiRowAccessPolicy> row_access_policies;
	vector<QuackapiMaskingPolicy> masking_policies;
	vector<QuackapiRowAccessBinding> row_access_bindings;
	vector<QuackapiMaskingBinding> masking_bindings;

	//! Guards the three GraphQL registries and the schemas made from them.
	std::mutex graphql_mutex;
	vector<QuackapiGraphqlTable> graphql_tables;
	vector<QuackapiGraphqlRelation> graphql_relations;
	//! Named GraphQL path mounts (independent of graphql_tables).
	vector<QuackapiGraphqlRoute> graphql_routes;
	unordered_map<string, std::pair<QuackapiCatalogStamp, shared_ptr<const GraphqlSchema>>> graphql_schemas;

	std::mutex servers_mutex;
	unordered_map<string, unique_ptr<QuackapiHttpServer>> servers;
	//! Promise-backed futures do not join their producers during state destruction.
	struct ServerCloser {
		int port;
		std::shared_future<void> done;
		//! How many were stopped before it.
		idx_t number;
	};
	vector<ServerCloser> server_closers;
	idx_t stopped_servers = 0;
	vector<std::function<void()>> late_closers;
	std::condition_variable native_sql_drained;
	idx_t native_sql_calls = 0;
	bool draining = false;
	//! Called only while servers_mutex is held; the detached closer owns no registry reference.
	void RetireServer(unique_ptr<QuackapiHttpServer> server);
	//! Closes what RetireServer() left, on threads as far as the system has any. The caller holds servers_mutex.
	void StartLateClosers();
	//! The same, and what is left on this thread.
	void RunLateClosers();
};

} // namespace duckdb
