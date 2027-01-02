//! The admin page's answers: the page itself, the numbers it shows, and cancelling a request.

#include "quackapi_admin.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/error_data.hpp"
#include "httplib.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "quackapi_api_keys.hpp"
#include "quackapi_auth.hpp"
#include "quackapi_server.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

static constexpr const char *ADMIN_PAGE = "/quackapi/admin";
static constexpr const char *ADMIN_DATA = "/quackapi/admin/data";
static constexpr const char *ADMIN_CANCEL = "/quackapi/admin/cancel";

//! Everything the page shows, as one JSON object. The page's own requests are left out, so that watching a quiet
//! server shows a quiet server. {requests} is one SELECT per running server, of the requests the page has not seen;
//! `seq` is the last of them all, for the page to continue from.
static constexpr const char *SNAPSHOT_SQL = R"SQL(
WITH requests AS ({requests}),
seen AS (
	FROM requests
	SELECT *, row_number() OVER (ORDER BY seq DESC) AS age_rank,
	       row_number() OVER (PARTITION BY status >= 400 ORDER BY seq DESC) AS kind_rank,
	       row_number() OVER (ORDER BY duration_ms DESC) AS slow_rank
	WHERE NOT starts_with(path, '/quackapi/admin')
),
recent AS (
	FROM seen
	SELECT list({port: port, request_id: request_id, received_at: epoch_ms(received_at), method: method, path: path,
	             route_name: route_name, status: status, duration_ms: duration_ms, rows_out: rows_out,
	             bytes_out: bytes_out, client_ip: client_ip, error: error_message, seq: seq,
	             stages: [route_ms, auth_ms, setup_ms, params_ms, sql_prepare_ms, bind_ms, sql_execute_ms, encode_ms,
	                      finish_ms]}
	            ORDER BY seq DESC) AS items
	WHERE age_rank <= 100 OR slow_rank <= 100 OR (status >= 400 AND kind_rank <= 100)
),
newest AS (FROM requests SELECT max(seq) AS seq),
servers AS (
	FROM quackapi_servers()
	SELECT list({url: listen_url, port: port, workers: worker_threads, busy: busy_workers,
	             connections: open_connections, waiting: waiting_requests, rejected: rejected_connections,
	             streams: streaming_sessions} ORDER BY port) AS items
),
running AS (
	FROM quackapi_active_requests()
	SELECT list({port: port, request_id: request_id, method: method, path: path, route_name: route_name,
	             client_ip: client_ip, stage: stage, age_ms: age_ms, stage_ms: stage_ms, sql: sql,
	             cancelled: cancelled} ORDER BY age_ms DESC) AS items
	WHERE coalesce(NOT starts_with(path, '/quackapi/admin'), true)
),
declared AS (
	FROM quackapi_routes() SELECT name, method, pattern, require_auth, handler
	WHERE NOT starts_with(name, '__quackapi_')
	UNION ALL BY NAME
	FROM quackapi_streams() SELECT name, method, pattern, require_auth, handler
),
routes AS (
	FROM declared
	FULL JOIN (FROM quackapi_route_stats()
	           WHERE route_path IS DISTINCT FROM '/quackapi/admin') AS stats ON stats.route_name = declared.name
	SELECT list({port: port, name: coalesce(name, route_name), method: method, path: coalesce(pattern, route_path),
	             auth: require_auth, sql: handler, window_sec: window_sec, requests: coalesce(requests, 0),
	             requests_per_sec: coalesce(requests_per_sec, 0), client_errors: coalesce(client_errors, 0),
	             server_errors: coalesce(server_errors, 0), p50_ms: p50_ms, p99_ms: p99_ms, max_ms: max_ms,
	             requests_total: coalesce(requests_total, 0),
	             errors_total: coalesce(client_errors_total + server_errors_total, 0)}
	            ORDER BY coalesce(pattern, route_path), method, port) AS items
),
queues AS (
	FROM quackapi_queues()
	SELECT list({name: name, depth: depth, in_flight: in_flight, dead: dead} ORDER BY name) AS items
)
SELECT to_json({now: epoch_ms(now()), servers: servers.items, running: running.items, routes: routes.items,
                requests: recent.items, seq: newest.seq, queues: queues.items})::VARCHAR AS snapshot
FROM servers, running, routes, recent, newest, queues
)SQL";

static constexpr const char *REQUESTS_SQL =
    "SELECT %d AS port, request_id, received_at, method, path, route_name, status, duration_ms, rows_out, bytes_out, "
    "client_ip, error_message, seq, route_ms, auth_ms, setup_ms, params_ms, sql_prepare_ms, bind_ms, sql_execute_ms, "
    "encode_ms, finish_ms FROM quackapi_requests(%d, after := %d)";

static void Answer(quackapi_httplib::Response &res, int status, const string &body) {
	res.status = status;
	res.set_content(body, "application/json");
}

static void AnswerDetail(quackapi_httplib::Response &res, int status, const string &detail) {
	Answer(res, status, "{\"detail\":\"" + QuackapiJsonEscape(detail) + "\"}");
}

//! The name and value of "claim=value"; false when either is missing.
static bool SplitClaim(const string &claim, string &name, string &value) {
	const auto equals = claim.find('=');
	if (equals == string::npos) {
		return false;
	}
	name = claim.substr(0, equals);
	value = claim.substr(equals + 1);
	StringUtil::Trim(name);
	StringUtil::Trim(value);
	return !name.empty() && !value.empty();
}

//! A key or token proves who somebody is, not that they run the server: customers have keys too. So the options must
//! say what makes an administrator. Null when they do.
static const char *AdminClaimProblem(const string &claim) {
	string name, value;
	if (claim.empty()) {
		return "admin_auth needs admin_claim, because everyone with a key or token of the scheme would otherwise be an "
		       "administrator. Say who is one, for example admin_claim := 'scope=admin'";
	}
	return SplitClaim(claim, name, value) ? nullptr : "admin_claim must look like 'scope=admin'";
}

void CheckQuackapiAdminOptions(DatabaseInstance &db, const QuackapiAdminOptions &options) {
	if (options.auth.empty()) {
		if (!options.claim.empty()) {
			throw InvalidInputException("quackapi_serve: admin_claim needs admin_auth");
		}
		return;
	}
	QuackapiAuth auth;
	if (!QuackapiState::Get(db).GetAuth(options.auth, auth)) {
		throw InvalidInputException("quackapi_serve: admin_auth names the auth scheme \"%s\", which does not exist. "
		                            "Create it first with CREATE AUTH",
		                            options.auth);
	}
	const auto problem = AdminClaimProblem(options.claim);
	if (problem) {
		throw InvalidInputException("quackapi_serve: %s", problem);
	}
}

bool IsQuackapiAdminPath(const string &path) {
	return path == ADMIN_PAGE || path == ADMIN_DATA || path == ADMIN_CANCEL || path == string(ADMIN_PAGE) + "/";
}

//! One VARCHAR from one row, or an exception.
static string QueryText(DatabaseInstance &db, const string &sql, vector<Value> values) {
	Connection con(db);
	auto prepared = con.Prepare(sql);
	if (prepared->HasError()) {
		prepared->GetErrorObject().Throw();
	}
	auto result = prepared->Execute(values);
	if (result->HasError()) {
		result->ThrowError();
	}
	auto chunk = result->Fetch();
	if (!chunk || chunk->size() == 0 || chunk->GetValue(0, 0).IsNull()) {
		return string();
	}
	return chunk->GetValue(0, 0).ToString();
}

//! True when the caller has the claim. A claim that is a JSON list, such as groups, has every value in it, and a claim
//! that holds scopes has each of the scopes.
static bool HasClaim(DatabaseInstance &db, const unordered_map<string, string> &claims, const string &claim) {
	string name, value;
	if (!SplitClaim(claim, name, value)) {
		return false;
	}
	const auto entry = claims.find(name);
	if (entry == claims.end()) {
		return false;
	}
	if (entry->second == value) {
		return true;
	}
	if ((name == "scope" || name == "scp") && QuackapiScopesInclude(entry->second, value)) {
		return true;
	}
	return !entry->second.empty() && entry->second[0] == '[' &&
	       QueryText(db, "SELECT list_contains(TRY_CAST(TRY_CAST($1 AS JSON) AS VARCHAR[]), $2)::VARCHAR",
	                 {Value(entry->second), Value(value)}) == "true";
}

//! Fills `res` with the refusal and returns false, unless the caller is an administrator. The options are checked again
//! because the scheme can be replaced or dropped while the server runs.
static bool LetIn(DatabaseInstance &db, const QuackapiAdminOptions &options, const quackapi_httplib::Request &req,
                  quackapi_httplib::Response &res) {
	QuackapiAuth auth;
	if (!QuackapiState::Get(db).GetAuth(options.auth, auth) || AdminClaimProblem(options.claim)) {
		AnswerDetail(res, 403, "The admin page has no usable sign-in. Start the server again with admin_auth");
		return false;
	}
	case_insensitive_map_t<string> headers;
	for (const auto &header : req.headers) {
		headers.emplace(header.first, header.second);
	}
	const auto caller =
	    CheckAuth(db, options.auth, headers, [&req](const string &name) { return string(req.get_param_value(name)); });
	if (!caller.ok) {
		if (!caller.www_authenticate.empty()) {
			res.set_header("WWW-Authenticate", caller.www_authenticate);
		}
		Answer(res, caller.status, caller.body);
		return false;
	}
	if (!HasClaim(db, caller.claims, options.claim)) {
		AnswerDetail(res, 403, "You are signed in, but not as an administrator");
		return false;
	}
	return true;
}

//! True when the page that sent this request came from this server. Every current browser names the page's origin on a
//! POST, so a request without one is refused too. cors_origins does not apply: it is about the API, not this page.
static bool FromThisPage(const quackapi_httplib::Request &req) {
	const auto site = req.get_header_value("Sec-Fetch-Site");
	if (!site.empty() && site != "same-origin") {
		return false;
	}
	const auto host = req.get_header_value("Host");
	const auto origin = req.get_header_value("Origin");
	return !host.empty() && (origin == "http://" + host || origin == "https://" + host);
}

static const string &AdminHtml() {
	static const string html = string("<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
	                                  "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
	                                  "<title>Quackapi admin</title>\n<style>") +
	                           QUACKAPI_ADMIN_STYLE + "</style>\n</head>\n<body>" + QUACKAPI_ADMIN_BODY + "<script>" +
	                           QUACKAPI_ADMIN_SCRIPT + "</script>\n</body>\n</html>\n";
	return html;
}

static string HashSource(const string &text) {
	return "'sha256-" + Blob::ToBase64(string_t(QuackapiSha256(text))) + "'";
}

//! Nothing from anywhere else, no script or style but the page's own, no HTML built from text, and no framing.
static const string &AdminPolicy() {
	static const string policy = "default-src 'none'; style-src " + HashSource(QUACKAPI_ADMIN_STYLE) + "; script-src " +
	                             HashSource(QUACKAPI_ADMIN_SCRIPT) +
	                             "; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'; "
	                             "require-trusted-types-for 'script'; trusted-types 'none'";
	return policy;
}

static string Snapshot(DatabaseInstance &db, int64_t after) {
	string requests;
	for (const auto &server : QuackapiState::Get(db).ListServers()) {
		requests +=
		    (requests.empty() ? "" : " UNION ALL ") + StringUtil::Format(REQUESTS_SQL, server.port, server.port, after);
	}
	if (requests.empty()) {
		throw InvalidInputException("No server is running");
	}
	return QueryText(db, StringUtil::Replace(SNAPSHOT_SQL, "{requests}", requests), {});
}

void AnswerQuackapiAdmin(DatabaseInstance &db, const QuackapiAdminOptions &options,
                         const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	res.set_header("Cache-Control", "no-store");
	res.set_header("X-Content-Type-Options", "nosniff");
	res.set_header("Referrer-Policy", "no-referrer");

	const bool cancel = req.path == ADMIN_CANCEL;
	if (cancel ? req.method != "POST" : (req.method != "GET" && req.method != "HEAD")) {
		res.set_header("Allow", cancel ? "POST" : "GET, HEAD");
		return AnswerDetail(res, 405, "Method Not Allowed");
	}
	if (!cancel && req.path != ADMIN_DATA) {
		// The page holds no data and asks for the credential itself, because a browser cannot send one with a link.
		res.set_header("Content-Security-Policy", AdminPolicy());
		res.set_header("X-Frame-Options", "DENY");
		res.set_header("Cross-Origin-Opener-Policy", "same-origin");
		res.status = 200;
		res.set_content(AdminHtml(), "text/html; charset=utf-8");
		return;
	}
	if (cancel && !FromThisPage(req)) {
		return AnswerDetail(res, 403,
		                    "A request can only be cancelled from the admin page. In SQL, use "
		                    "quackapi_cancel_request()");
	}
	try {
		if (!LetIn(db, options, req, res)) {
			return;
		}
		if (!cancel) {
			// The last request the page has seen; anything that is not a number starts from the oldest.
			const auto after = Value(req.get_param_value("after")).DefaultTryCastAs(LogicalType::BIGINT);
			return Answer(res, 200, Snapshot(db, after ? after->GetValue<int64_t>() : 0));
		}
		if (!StringUtil::StartsWith(req.get_header_value("Content-Type"), "application/json")) {
			return AnswerDetail(res, 415, "Send application/json");
		}
		const auto cancelled = QueryText(
		    db, "SELECT quackapi_cancel_request(json_extract_string(TRY_CAST($1 AS JSON), '$.request_id'))::VARCHAR",
		    {Value(req.body)});
		if (cancelled.empty()) {
			return AnswerDetail(res, 422, "Name the request: {\"request_id\": \"...\"}");
		}
		Answer(res, 200, "{\"cancelled\":" + cancelled + "}");
	} catch (std::exception &ex) {
		AnswerDetail(res, 500, ErrorData(ex).RawMessage());
	}
}

} // namespace duckdb
