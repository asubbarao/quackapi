//===----------------------------------------------------------------------===//
// What duckdb_functions() says about every function of Quackapi
//===----------------------------------------------------------------------===//

#include "quackapi_function_docs.hpp"

#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

namespace duckdb {

namespace {

struct FunctionDocs {
	const char *name;
	//! Names of the positional parameters, in order. An overload with fewer uses the first ones.
	vector<string> parameters;
	const char *description;
	const char *example;
	const char *category;
};

//! In the order of docs/reference/functions.md, which says more about each.
const vector<FunctionDocs> &ScalarDocs() {
	static const vector<FunctionDocs> docs = {
	    {"quackapi_metrics_text",
	     {},
	     "Returns the counters of every running server in Prometheus's text format",
	     "quackapi_metrics_text()",
	     "monitoring"},
	    {"quackapi_cancel_request",
	     {"request_id"},
	     "Interrupts the SQL or the stream of a running request. Returns whether there was one with this ID",
	     "quackapi_cancel_request('0198c0de-7a11-7000-8000-000000000000')",
	     "monitoring"},
	    {"quackapi_revoke_api_key",
	     {"key_id"},
	     "Stops an API key at once and for good. Returns whether it still worked",
	     "quackapi_revoke_api_key('key_id')",
	     "auth"},
	    {"quackapi_verify_auth",
	     {"scheme", "auth_string"},
	     "Checks a key, token or password against an auth scheme, and returns its claims or why it was refused",
	     "quackapi_verify_auth('site', 'the-key')",
	     "auth"},
	    {"quackapi_sign_token",
	     {"scheme", "claims", "expires_in_seconds"},
	     "Signs a token (HS256) with the secret of a JWT auth scheme",
	     "quackapi_sign_token('session', {'sub': 'alice'}::JSON, 3600)",
	     "auth"},
	    {"quackapi_hash_password",
	     {"password"},
	     "Returns a salted PBKDF2-SHA256 hash of a password, in Django's format",
	     "quackapi_hash_password('correct horse battery staple')",
	     "auth"},
	    {"quackapi_verify_password",
	     {"password", "hash"},
	     "Returns whether a password made the hash that quackapi_hash_password or Django stored",
	     "quackapi_verify_password('guess', quackapi_hash_password('secret'))",
	     "auth"},
	    {"quackapi_login_begin",
	     {"login", "next"},
	     "Starts a browser login. The route that CREATE LOGIN adds calls it, so there is no need to",
	     "quackapi_login_begin('google', '/')",
	     "auth"},
	    {"quackapi_login_finish",
	     {"login", "code", "state", "issuer", "error", "flow_cookie"},
	     "Ends a browser login. The callback route that CREATE LOGIN adds calls it, so there is no need to",
	     "quackapi_login_finish('google', 'code', 'state', NULL, NULL, 'cookie')",
	     "auth"},
	    {"quackapi_error",
	     {"status", "detail", "headers"},
	     "Ends the request with this status (400 to 599) and {\"detail\": detail}",
	     "quackapi_error(404, 'Item not found')",
	     "routes"},
	    {"quackapi_run_route",
	     {"name", "params", "claims"},
	     "Runs a route by its name without a sign-in and returns the body of its answer. An error answer is an error",
	     "quackapi_run_route('refresh', '{\"day\": \"2026-01-31\"}')",
	     "routes"},
	    {"quackapi_job_progress",
	     {"job_id", "percent", "message"},
	     "Reports how far an ASYNC handler is, for GET /jobs/<id>. Seen at once, before the handler ends",
	     "quackapi_job_progress('job_0123456789abcdef0123456789abcdef', 50, 'half way')",
	     "queue"},
	    {"quackapi_enqueue",
	     {"queue", "payload", "max_attempts", "priority"},
	     "Adds a job to a queue and returns its ID",
	     "quackapi_enqueue('mail', '{\"to\": \"alice@example.com\"}')",
	     "queue"},
	    {"quackapi_ack",
	     {"queue", "job_id", "delivery_generation"},
	     "Marks a job from quackapi_dequeue as done. Returns false when its lease has passed to another worker",
	     "quackapi_ack('mail', 1, 1)",
	     "queue"},
	    {"quackapi_nack",
	     {"queue", "job_id", "delivery_generation", "requeue", "error"},
	     "Reports that a job failed, and returns its new status: pending for another try, or dead",
	     "quackapi_nack('mail', 1, 1, true, 'mail server is down')",
	     "queue"},
	    {"quackapi_renew",
	     {"queue", "job_id", "delivery_generation"},
	     "Keeps a job from quackapi_dequeue leased for longer. Returns false when the lease was lost",
	     "quackapi_renew('mail', 1, 1)",
	     "queue"},
	    {"quackapi_send_webhook",
	     {"webhook", "payload", "url", "endpoint"},
	     "Stores a message for a running server to sign and send, and returns the ID of its job",
	     "quackapi_send_webhook('order_events', '{\"type\": \"order.created\", \"id\": 7}')",
	     "webhooks"},
	    {"quackapi_webhook_secret",
	     {"webhook", "url", "endpoint"},
	     "Returns the signing secret for one address, or one customer's endpoint at it, of a webhook that was created "
	     "without a URL",
	     "quackapi_webhook_secret('customer_events', 'https://customer.example.com/in')",
	     "webhooks"},
	    {"quackapi_post",
	     {"url", "body", "content_type", "headers"},
	     "Sends an HTTP POST over pooled connections and returns the status, body and headers of the answer",
	     "quackapi_post('https://api.example.com/jobs', '{\"run\": true}')",
	     "http client"},
	    {"quackapi_get",
	     {"url", "headers"},
	     "Sends an HTTP GET over pooled connections and returns the status, body and headers of the answer",
	     "quackapi_get('https://api.example.com/items')",
	     "http client"},
	    {"quackapi_selfdispatch",
	     {"sql"},
	     "Runs SQL statements on a new connection to this database and returns the rows of the last one",
	     "quackapi_selfdispatch('SELECT 42 AS answer')",
	     "sql"},
	    {"quackapi_keep_file",
	     {"path", "folder", "name"},
	     "Keeps a file that this request sent, under a name in a folder, and returns its new path. Answers 409 when "
	     "there "
	     "is one of that name, and 422 when the name is not a plain file name",
	     "CREATE ROUTE keep POST '/videos' PARAM video FILE AS "
	     "SELECT quackapi_keep_file($video.path, '/srv/videos', $video.filename) AS path;",
	     "routes"},
	};
	return docs;
}

const vector<FunctionDocs> &TableDocs() {
	static const vector<FunctionDocs> docs = {
	    {"quackapi_serve",
	     {"port"},
	     "Starts an HTTP server for the routes of this database",
	     "SELECT * FROM quackapi_serve(8000);",
	     "server"},
	    {"quackapi_requests",
	     {"port"},
	     "Lists the latest requests to a running server, with their status and timings",
	     "FROM quackapi_requests() WHERE status >= 500;",
	     "monitoring"},
	    {"quackapi_spans",
	     {"port"},
	     "Lists the latest requests to a running server as OpenTelemetry spans",
	     "FROM quackapi_spans() ORDER BY duration_ms DESC;",
	     "monitoring"},
	    {"quackapi_metrics",
	     {},
	     "Lists the counters of every running server",
	     "SELECT name, labels, value FROM quackapi_metrics();",
	     "monitoring"},
	    {"quackapi_telemetry_status",
	     {"port"},
	     "Shows where a running server sends its access log and traces, and how much is waiting or lost",
	     "FROM quackapi_telemetry_status();",
	     "monitoring"},
	    {"quackapi_telemetry_flush",
	     {"port"},
	     "Writes out the access log entries and traces that a running server still holds",
	     "FROM quackapi_telemetry_flush();",
	     "monitoring"},
	    {"quackapi_wait",
	     {"port", "max_wait_ms"},
	     "Waits until a port accepts connections, or until the time is up",
	     "SELECT ready FROM quackapi_wait(8000, 5000);",
	     "server"},
	    {"quackapi_stop",
	     {"port"},
	     "Stops the server on a port, or every server when no port is given",
	     "SELECT * FROM quackapi_stop(8000);",
	     "server"},
	    {"quackapi_servers",
	     {},
	     "Lists the running servers with their load at this moment",
	     "SELECT port, busy_workers, waiting_requests FROM quackapi_servers();",
	     "monitoring"},
	    {"quackapi_active_requests",
	     {},
	     "Lists the requests that servers are working on now",
	     "FROM quackapi_active_requests() WHERE age_ms > 1000;",
	     "monitoring"},
	    {"quackapi_route_stats",
	     {},
	     "Shows the request rate, error rate and latency of every route that has been called",
	     "FROM quackapi_route_stats() ORDER BY p99_ms DESC;",
	     "monitoring"},
	    {"quackapi_routes",
	     {},
	     "Lists the routes, and how each one's SQL runs",
	     "SELECT name, method, pattern FROM quackapi_routes();",
	     "routes"},
	    {"quackapi_auths",
	     {},
	     "Lists the auth schemes, without their secrets",
	     "SELECT name, kind, header FROM quackapi_auths();",
	     "auth"},
	    {"quackapi_groups",
	     {},
	     "Lists the route groups",
	     "SELECT name, prefix, members FROM quackapi_groups();",
	     "routes"},
	    {"quackapi_queues",
	     {},
	     "Lists the job queues, with how many jobs are waiting, running and dead",
	     "SELECT name, depth, in_flight, dead FROM quackapi_queues();",
	     "queue"},
	    {"quackapi_streams",
	     {},
	     "Lists the event streams and WebSockets",
	     "SELECT name, pattern, transport FROM quackapi_streams();",
	     "routes"},
	    {"quackapi_error_handlers",
	     {},
	     "Lists the SQL that answers failed requests, by status",
	     "FROM quackapi_error_handlers();",
	     "routes"},
	    {"quackapi_mounts",
	     {},
	     "Lists the paths that are passed on to another application",
	     "SELECT name, path, target FROM quackapi_mounts();",
	     "routes"},
	    {"quackapi_middlewares",
	     {},
	     "Lists the SQL that runs before or after the routes",
	     "SELECT name, phase, group_name FROM quackapi_middlewares();",
	     "routes"},
	    {"quackapi_policies",
	     {},
	     "Lists the row access and masking policies, and the tables they protect",
	     "SELECT name, kind, bound_table FROM quackapi_policies();",
	     "auth"},
	    {"quackapi_statics",
	     {},
	     "Lists the folders whose files are served",
	     "SELECT name, prefix, directory FROM quackapi_statics();",
	     "routes"},
	    {"quackapi_hooks",
	     {},
	     "Lists the SQL that runs when a server starts or stops",
	     "FROM quackapi_hooks();",
	     "server"},
	    {"quackapi_cache",
	     {},
	     "Lists the answers that routes with CACHE keep now",
	     "SELECT route, hits, bytes FROM quackapi_cache();",
	     "routes"},
	    {"quackapi_clear_cache",
	     {"route"},
	     "Drops the kept answers of a route, or of every route when none is given",
	     "FROM quackapi_clear_cache('items');",
	     "routes"},
	    {"quackapi_save",
	     {},
	     "Keeps the routes, auth schemes and other definitions in the database file",
	     "FROM quackapi_save();",
	     "definitions"},
	    {"quackapi_restore",
	     {},
	     "Brings back the definitions that quackapi_save keeps in the database file",
	     "FROM quackapi_restore();",
	     "definitions"},
	    {"quackapi_saved",
	     {},
	     "Lists the definitions kept in the database file, without using them",
	     "SELECT kind, name FROM quackapi_saved();",
	     "definitions"},
	    {"quackapi_forget",
	     {},
	     "Removes the kept definitions from the database file",
	     "FROM quackapi_forget();",
	     "definitions"},
	    {"quackapi_check",
	     {},
	     "Plans the SQL behind every route without running it, and shows which routes are broken",
	     "FROM quackapi_check() WHERE status <> 'ok';",
	     "definitions"},
	    {"quackapi_route_dependencies",
	     {},
	     "Lists the tables, columns, macros and functions that every route uses",
	     "SELECT name FROM quackapi_route_dependencies() WHERE object_name = 'items';",
	     "definitions"},
	    {"quackapi_record",
	     {},
	     "Starts recording requests and their answers in memory, without secrets",
	     "FROM quackapi_record(routes := ['items']);",
	     "recording"},
	    {"quackapi_record_stop",
	     {},
	     "Stops recording requests, and shows how much was recorded",
	     "FROM quackapi_record_stop();",
	     "recording"},
	    {"quackapi_record_status",
	     {},
	     "Shows whether requests are being recorded, and how much was recorded",
	     "FROM quackapi_record_status();",
	     "recording"},
	    {"quackapi_recorded",
	     {},
	     "Lists the recorded requests and their answers",
	     "SELECT method, path, status FROM quackapi_recorded();",
	     "recording"},
	    {"quackapi_replay",
	     {"source"},
	     "Sends recorded requests to the current routes and compares the answers",
	     "FROM quackapi_replay() WHERE outcome <> 'same';",
	     "recording"},
	    {"quackapi_create_api_key",
	     {"auth_name", "subject"},
	     "Creates an API key and shows it once",
	     "SELECT api_key FROM quackapi_create_api_key('site', 'alice', scopes := ['orders:read']);",
	     "auth"},
	    {"quackapi_rotate_api_key",
	     {"key_id"},
	     "Replaces an API key with a new one that may do the same",
	     "SELECT api_key FROM quackapi_rotate_api_key('key_id', grace := INTERVAL 1 DAY);",
	     "auth"},
	    {"quackapi_add_api_key",
	     {"auth_name", "raw_key", "subject"},
	     "Adds an API key that a client already has, or changes its settings",
	     "FROM quackapi_add_api_key('site', 'a-long-random-key', 'alice');",
	     "auth"},
	    {"quackapi_api_keys",
	     {},
	     "Lists the API keys with their status, quota and use, but never the keys themselves",
	     "SELECT key_id, subject, status FROM quackapi_api_keys();",
	     "auth"},
	    {"quackapi_api_key_usage",
	     {},
	     "Counts the requests of every API key by route and day",
	     "FROM quackapi_api_key_usage() WHERE day = current_date;",
	     "auth"},
	    {"quackapi_logins",
	     {},
	     "Lists the browser logins, without their client secrets",
	     "SELECT name, path, issuer, last_error FROM quackapi_logins();",
	     "auth"},
	    {"quackapi_body",
	     {},
	     "Returns the rows of an Arrow, CSV, NDJSON or Parquet request body. Only for the SQL of a route with BODY "
	     "ARROW, "
	     "CSV, NDJSON or PARQUET",
	     "CREATE ROUTE add_items POST '/items' BODY ARROW (id INTEGER, name VARCHAR) AS "
	     "INSERT INTO items SELECT * FROM quackapi_body();",
	     "routes"},
	    {"quackapi_dequeue",
	     {"queue", "n"},
	     "Leases the next jobs of a queue to the caller, one unless n says more",
	     "SELECT id, payload, delivery_generation FROM quackapi_dequeue('mail', 10);",
	     "queue"},
	    {"quackapi_async_jobs",
	     {},
	     "Lists the background jobs of ASYNC routes with their status, attempts, progress and error",
	     "SELECT job_id, route, error FROM quackapi_async_jobs() WHERE status = 'failed';",
	     "queue"},
	    {"quackapi_webhooks",
	     {},
	     "Lists the outgoing webhooks, without their secrets",
	     "SELECT name, url FROM quackapi_webhooks();",
	     "webhooks"},
	    {"quackapi_post",
	     {"url", "body"},
	     "Sends an HTTP POST over pooled connections and returns the status, body and headers of the answer",
	     "SELECT status, body FROM quackapi_post('https://api.example.com/jobs', '{\"run\": true}');",
	     "http client"},
	    {"quackapi_get",
	     {"url"},
	     "Sends an HTTP GET over pooled connections and returns the status, body and headers of the answer",
	     "SELECT status, body FROM quackapi_get('https://api.example.com/items');",
	     "http client"},
	    {"quackapi_http_pool",
	     {},
	     "Lists the pooled connections of quackapi_get and quackapi_post by address",
	     "SELECT host, idle, dialed, reused FROM quackapi_http_pool();",
	     "http client"},
	    {"quackapi_selfdispatch",
	     {"sql"},
	     "Runs SQL statements on a new connection to this database and returns the rows of the last one",
	     "SELECT rows FROM quackapi_selfdispatch('SELECT 42 AS answer');",
	     "sql"},
	    {"quackapi_request",
	     {"method", "path", "body"},
	     "Sends a request to the routes of this database without a server, for tests",
	     "SELECT status, decode(body) FROM quackapi_request('GET', '/items');",
	     "routes"},
	    {"quackapi_graphql_tables",
	     {},
	     "Lists the tables and routes that GraphQL offers",
	     "FROM quackapi_graphql_tables();",
	     "graphql"},
	    {"quackapi_graphql_relations",
	     {},
	     "Lists the links between tables that GraphQL follows",
	     "FROM quackapi_graphql_relations();",
	     "graphql"},
	    {"quackapi_graphql_routes",
	     {},
	     "Lists the GraphQL addresses and what each one offers",
	     "SELECT name, path, tables FROM quackapi_graphql_routes();",
	     "graphql"},
	    {"quack_from_routes",
	     {"framework", "path"},
	     "Finds the routes in the source code of a FastAPI, Rails, Express or Gin application",
	     "SELECT method, path, handler_name FROM quack_from_routes('fastapi', './my_app');",
	     "migration"},
	    {"quack_from_models",
	     {"framework", "path"},
	     "Finds the models and their fields in the source code of a FastAPI, Rails, Express or Gin application",
	     "SELECT model_name, field_name, field_type FROM quack_from_models('fastapi', './my_app');",
	     "migration"},
	};
	return docs;
}

template <class INFO, class SET>
void Register(ExtensionLoader &loader, SET functions, const vector<FunctionDocs> &all_docs) {
	FunctionDescription description;
	for (auto &docs : all_docs) {
		if (functions.name == Identifier(docs.name)) {
			description.parameter_names = docs.parameters;
			description.description = docs.description;
			description.examples = {docs.example};
			description.categories = {docs.category};
			break;
		}
	}
	SET named(functions.name);
	for (idx_t i = 0; i < functions.Size(); i++) {
		auto function = *functions.GetFunctionByOffset(i);
		auto &signature = function.GetSignature();
		// Only by position, so the names are for people and a caller cannot come to depend on them.
		const auto count =
		    MinValue<idx_t>(signature.GetPositionalOnlyParameterCount(), description.parameter_names.size());
		for (idx_t p = 0; p < count; p++) {
			signature.GetParameter(p).SetName(Identifier(description.parameter_names[p]));
		}
		named.AddFunction(std::move(function));
	}
	INFO info(std::move(named));
	info.descriptions.push_back(std::move(description));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	loader.RegisterFunction(std::move(info));
}

} // namespace

void QuackapiRegister(ExtensionLoader &loader, ScalarFunctionSet functions) {
	Register<CreateScalarFunctionInfo>(loader, std::move(functions), ScalarDocs());
}

void QuackapiRegister(ExtensionLoader &loader, TableFunctionSet functions) {
	Register<CreateTableFunctionInfo>(loader, std::move(functions), TableDocs());
}

void QuackapiRegister(ExtensionLoader &loader, ScalarFunction function) {
	QuackapiRegister(loader, ScalarFunctionSet(std::move(function)));
}

void QuackapiRegister(ExtensionLoader &loader, TableFunction function) {
	QuackapiRegister(loader, TableFunctionSet(std::move(function)));
}

void RegisterFallible(ExtensionLoader &loader, ScalarFunctionSet functions) {
	functions.SetFallible();
	QuackapiRegister(loader, std::move(functions));
}

void RegisterFallible(ExtensionLoader &loader, ScalarFunction function) {
	RegisterFallible(loader, ScalarFunctionSet(std::move(function)));
}

} // namespace duckdb
