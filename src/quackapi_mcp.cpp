//===--------------------------------------------------------------------===//
// Routes as Model Context Protocol tools (CREATE ROUTE … MCP TOOL '<description>')
//
// POST /mcp speaks MCP's Streamable HTTP transport without sessions: revision 2026-07-28, and the
// initialize handshake of the revisions before it. A tool call is turned into the HTTP request the route
// already answers and handed to the ordinary request path, so nothing about auth, rate limits, middleware,
// policies or validation is repeated here.
//===--------------------------------------------------------------------===//
#include "quackapi_mcp.hpp"
#include "quackapi_edge.hpp"
#include "quackapi_param.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_extension.hpp"
#include "quackapi_oauth.hpp"
#include "quackapi_openapi.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"

#include "httplib.hpp"
#include "utf8proc_wrapper.hpp"
#include "quackapi_yyjson.hpp"

#include <algorithm>
#include <cstring>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {

namespace {

constexpr const char *MCP_VERSION = "2026-07-28";
//! Revisions that open with initialize, newest first.
constexpr const char *MCP_LEGACY_VERSIONS[] = {"2025-11-25", "2025-06-18", "2025-03-26"};
constexpr const char *MCP_VERSION_KEY = "io.modelcontextprotocol/protocolVersion";
constexpr int64_t MCP_LIST_TTL_MS = 60000;
constexpr idx_t MCP_MAX_TOOL_NAME = 64;
//! The one revision with several messages in one request, and how many this server takes.
constexpr const char *MCP_BATCH_VERSION = "2025-03-26";
constexpr idx_t MCP_MAX_BATCH = 100;

constexpr int MCP_PARSE_ERROR = -32700;
constexpr int MCP_INVALID_REQUEST = -32600;
constexpr int MCP_METHOD_NOT_FOUND = -32601;
constexpr int MCP_INVALID_PARAMS = -32602;
constexpr int MCP_INTERNAL_ERROR = -32603;
constexpr int MCP_HEADER_MISMATCH = -32020;
constexpr int MCP_UNSUPPORTED_VERSION = -32022;

//! Numbers stay as the text the client sent, so a DECIMAL or a 64-bit ID reaches the route unchanged.
string Quote(const string &text) {
	return "\"" + QuackapiJsonEscape(text) + "\"";
}

bool IsLegacyVersion(const string &version) {
	for (auto &legacy : MCP_LEGACY_VERSIONS) {
		if (version == legacy) {
			return true;
		}
	}
	return false;
}

string SupportedVersionsJson(bool with_legacy) {
	string json = "[" + Quote(MCP_VERSION);
	if (with_legacy) {
		for (auto &legacy : MCP_LEGACY_VERSIONS) {
			json += "," + Quote(legacy);
		}
	}
	return json + "]";
}

//===--------------------------------------------------------------------===//
// Tools
//===--------------------------------------------------------------------===//

bool IsReadOnly(Connection &con, const QuackapiRoute &route) {
	if (route.method != "GET") {
		return false;
	}
	auto prepared = con.Prepare(route.handler_sql);
	return !prepared->HasError() && prepared->GetStatementProperties().IsReadOnly();
}

string ToolJson(const QuackapiRouteCall &tool, bool read_only) {
	string properties, required;
	for (auto &argument : tool.arguments) {
		properties += (properties.empty() ? "" : ",") + Quote(argument.name) + ":" + argument.schema;
		if (argument.required) {
			required += (required.empty() ? "" : ",") + Quote(argument.name);
		}
	}
	return "{\"name\":" + Quote(tool.route.name) + ",\"description\":" + Quote(tool.route.mcp_description) +
	       ",\"inputSchema\":{\"type\":\"object\",\"properties\":{" + properties + "}" +
	       (required.empty() ? string() : ",\"required\":[" + required + "]") +
	       ",\"additionalProperties\":false},\"annotations\":{\"readOnlyHint\":" + (read_only ? "true" : "false") +
	       "}}";
}

string ToolsJson(DatabaseInstance &db) {
	Connection shared_con(db);
	Connection tenant_con(db);
	QuackapiEnterTenant(tenant_con, QuackapiExampleTenantDatabase(db));
	string tools;
	const auto routes = QuackapiState::Get(db).LiveRoutes();
	for (auto &route : *routes) {
		if (!route.mcp_description.empty()) {
			auto &con = QuackapiAuthHasTenants(db, route.require_auth) ? tenant_con : shared_con;
			tools += (tools.empty() ? "" : ",") + ToolJson(QuackapiDescribeRoute(db, route), IsReadOnly(con, route));
		}
	}
	return "\"tools\":[" + tools + "]";
}

//===--------------------------------------------------------------------===//
// Tool calls
//===--------------------------------------------------------------------===//

//! A tool result's members. Failures the model can act on are results with isError, not protocol errors.
string ToolResult(const string &text, bool is_error) {
	return "\"content\":[{\"type\":\"text\",\"text\":" + Quote(text) +
	       "}],\"isError\":" + (is_error ? "true" : "false");
}

string CallTool(QuackapiMcpServer &server, const QuackapiRouteCall &tool, yyjson_val *arguments,
                const quackapi_httplib::Request &req, quackapi_httplib::Response &res, bool &ran_route,
                int &route_status) {
	string error;
	quackapi_httplib::Request caller = req;
	caller.headers.erase("Origin"); // checked above against cors_origins
	quackapi_httplib::Response answer;
	if (!server.routes.Call(tool, arguments, caller, answer, error)) {
		return ToolResult(error, true);
	}
	ran_route = true;
	route_status = answer.status;

	for (auto &name : {"X-Request-ID", "Retry-After"}) {
		if (answer.has_header(name)) {
			res.set_header(name, answer.get_header_value(name));
		}
	}
	const bool failed = answer.status < 200 || answer.status >= 400;
	if (!Utf8Proc::IsValid(answer.body.data(), answer.body.size())) {
		return ToolResult("The route answered with binary data, which a tool result cannot carry as text", true);
	}
	string text;
	if (failed || answer.status >= 300 || answer.body.empty()) {
		text = "HTTP " + std::to_string(answer.status);
		if (answer.has_header("Location")) {
			text += " Location: " + answer.get_header_value("Location");
		}
		if (answer.has_header("Retry-After")) {
			text += " Retry-After: " + answer.get_header_value("Retry-After");
		}
		text += answer.body.empty() ? "" : "\n";
	}
	return ToolResult(text + answer.body, failed);
}

//===--------------------------------------------------------------------===//
// JSON-RPC over HTTP
//===--------------------------------------------------------------------===//

void SetBody(quackapi_httplib::Response &res, int status, const string &body) {
	res.status = status;
	res.set_content(body, "application/json");
}

void SetError(quackapi_httplib::Response &res, int status, const string &id, int code, const string &message,
              const string &data = string()) {
	SetBody(res, status,
	        "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"error\":{\"code\":" + std::to_string(code) +
	            ",\"message\":" + Quote(message) + (data.empty() ? string() : ",\"data\":" + data) + "}}");
}

//! Mcp-Name may arrive as =?base64?…?= when the name is not plain ASCII.
string DecodeMcpHeader(const string &value) {
	const string prefix = "=?base64?", suffix = "?=";
	if (value.size() < prefix.size() + suffix.size() || !StringUtil::StartsWith(value, prefix) ||
	    !StringUtil::EndsWith(value, suffix)) {
		return value;
	}
	try {
		return Blob::FromBase64(string_t(value.substr(prefix.size(), value.size() - prefix.size() - suffix.size())));
	} catch (...) {
		return value;
	}
}

//===--------------------------------------------------------------------===//
// Sign-in: which identity provider an assistant sends its user to (MCP authorization, RFC 9728)
//===--------------------------------------------------------------------===//

struct McpSignIn {
	//! The JWKS and OAUTH SERVER schemes that tools require, in route order. Others have nobody to send people to.
	vector<QuackapiAuth> providers;
	//! No tool can be called without one of them.
	bool always = true;

	explicit McpSignIn(QuackapiState &state) {
		const auto routes = state.LiveRoutes();
		for (auto &route : *routes) {
			if (route.mcp_description.empty()) {
				continue;
			}
			QuackapiAuth auth;
			if (route.require_auth.empty() || route.auth_optional || !state.GetAuth(route.require_auth, auth) ||
			    (auth.jwks_url.empty() && auth.kind != QuackapiAuthKind::OAUTH_SERVER)) {
				always = false;
				continue;
			}
			if (!Find(auth.name)) {
				if (auth.kind == QuackapiAuthKind::OAUTH_SERVER) {
					auth.scope = QuackapiOAuthScopes(state, auth.name);
				}
				providers.push_back(std::move(auth));
			}
		}
		always = always && !providers.empty();
	}

	const QuackapiAuth *Find(const string &name) const {
		for (auto &provider : providers) {
			if (StringUtil::CIEquals(provider.name, name)) {
				return &provider;
			}
		}
		return nullptr;
	}

	//! The scopes to ask for, each once.
	vector<string> Scopes() const {
		vector<string> scopes;
		for (auto &provider : providers) {
			for (auto &scope : StringUtil::Split(provider.scope, ' ')) {
				if (!scope.empty() && std::find(scopes.begin(), scopes.end(), scope) == scopes.end()) {
					scopes.push_back(scope);
				}
			}
		}
		return scopes;
	}
};

QuackapiAuthResult CheckCredential(DatabaseInstance &db, const string &scheme, const quackapi_httplib::Request &req) {
	case_insensitive_map_t<string> headers;
	for (auto &header : req.headers) {
		headers.emplace(header.first, header.second);
	}
	return CheckAuth(db, scheme, headers, [&req](const string &name) { return string(req.get_param_value(name)); });
}

bool IsLoopbackHost(const string &host) {
	const auto name = StringUtil::Lower(host.substr(0, host[0] == '[' ? host.find(']') + 1 : host.find(':')));
	return name == "localhost" || name == "[::1]" ||
	       (StringUtil::StartsWith(name, "127.") && name.find_first_not_of("0123456789.") == string::npos);
}

//! The address the assistant's user typed in, which clients compare with theirs. An AUDIENCE that is this
//! endpoint's address says it outright. Otherwise it is the Host the request names, which only its sender sees,
//! over https unless that is this machine: a proxy's scheme is not visible here, and no assistant signs in to a
//! remote server over plain http.
string ResourceAddress(const McpSignIn &sign_in, const quackapi_httplib::Request &req, const string &listen_address) {
	for (auto &provider : sign_in.providers) {
		auto &audience = provider.audience;
		if ((StringUtil::StartsWith(audience, "https://") || StringUtil::StartsWith(audience, "http://")) &&
		    StringUtil::EndsWith(audience, QUACKAPI_MCP_PATH) &&
		    audience.find_first_of("\"\\ \t\r\n?#") == string::npos) {
			return audience;
		}
	}
	auto host = req.get_header_value("Host");
	for (auto c : host) {
		if (!StringUtil::CharacterIsAlphaNumeric(c) && !strchr(".-_:[]", c)) {
			host.clear();
			break;
		}
	}
	if (host.empty()) {
		host = listen_address;
	}
	return (IsLoopbackHost(host) ? "http://" : "https://") + host + QUACKAPI_MCP_PATH;
}

//! 401 with the address of the sign-in metadata: assistants start a sign-in on nothing else. With `missing_scope`, 403:
//! the user may do this, but has not let the assistant.
void AskToSignIn(quackapi_httplib::Response &res, const string &id, const McpSignIn &sign_in,
                 const quackapi_httplib::Request &req, const string &listen_address,
                 const string &missing_scope = string()) {
	const auto resource = ResourceAddress(sign_in, req, listen_address);
	const auto base = resource.substr(0, resource.size() - strlen(QUACKAPI_MCP_PATH));
	string challenge = "Bearer ";
	if (!missing_scope.empty()) {
		challenge += "error=\"insufficient_scope\", ";
	} else if (req.has_header("Authorization")) {
		challenge += "error=\"invalid_token\", ";
	}
	challenge += "resource_metadata=\"" + base + QUACKAPI_MCP_METADATA_PATH + QUACKAPI_MCP_PATH + "\"";
	const auto scopes = missing_scope.empty() ? StringUtil::Join(sign_in.Scopes(), " ") : missing_scope;
	if (!scopes.empty()) {
		challenge += ", scope=\"" + scopes + "\"";
	}
	res.set_header("WWW-Authenticate", challenge);
	res.set_header("Access-Control-Expose-Headers", "WWW-Authenticate"); // for assistants that run in a browser
	if (missing_scope.empty()) {
		SetError(res, 401, id, MCP_INVALID_REQUEST, "Sign in to use this server");
	} else {
		SetError(res, 403, id, MCP_INVALID_REQUEST, "This tool needs another permission");
	}
}

} // namespace

string QuackapiMcpToolError(const QuackapiRoute &route) {
	if (route.name.size() > MCP_MAX_TOOL_NAME) {
		return "the route name is the tool name, which can have at most 64 characters";
	}
	for (auto c : route.name) {
		if (!StringUtil::CharacterIsAlphaNumeric(c) && c != '_' && c != '-') {
			return "the route name is the tool name, which can only have letters, digits, _ and -";
		}
	}
	return QuackapiRouteCallError(route, "a tool result");
}

bool QuackapiMcpEnabled(QuackapiState &state) {
	bool has_tool = false;
	const auto routes = state.LiveRoutes();
	for (auto &route : *routes) {
		if (route.pattern == QUACKAPI_MCP_PATH) {
			return false;
		}
		has_tool = has_tool || !route.mcp_description.empty();
	}
	if (!has_tool) {
		return false;
	}
	const auto streams = state.LiveStreams();
	for (auto &stream : *streams) {
		if (stream.pattern == QUACKAPI_MCP_PATH) {
			return false;
		}
	}
	return true;
}

bool QuackapiMcpServer::HandleMetadata(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	const McpSignIn sign_in(QuackapiState::Get(db));
	if (sign_in.providers.empty() || (req.method != "GET" && req.method != "HEAD")) {
		return false;
	}
	vector<string> issuers, scopes;
	for (auto &provider : sign_in.providers) {
		const auto issuer = Quote(provider.issuer);
		if (std::find(issuers.begin(), issuers.end(), issuer) == issuers.end()) {
			issuers.push_back(issuer);
		}
	}
	for (auto &scope : sign_in.Scopes()) {
		scopes.push_back(Quote(scope));
	}
	// The answer can depend on the Host header, so no cache may hand it to someone else.
	res.set_header("Cache-Control", "no-store");
	SetBody(res, 200,
	        "{\"resource\":" + Quote(ResourceAddress(sign_in, req, listen_address)) + ",\"authorization_servers\":[" +
	            StringUtil::Join(issuers, ",") + "]" +
	            (scopes.empty() ? string() : ",\"scopes_supported\":[" + StringUtil::Join(scopes, ",") + "]") +
	            ",\"bearer_methods_supported\":[\"header\"]}");
	return true;
}

bool QuackapiMcpServer::Handle(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	// A browser puts Origin on every cross-site POST, and on a DNS-rebinding one the Host header matches it, so
	// only origins the operator listed by name pass. cors_origins := '*' lists none.
	const auto origin = req.get_header_value("Origin");
	if (req.has_header("Origin") && !QuackapiOriginListed(cors_origins, origin)) {
		SetError(res, 403, "null", MCP_INVALID_REQUEST,
		         "Origin not allowed: list it in cors_origins to call /mcp from a web page");
		return false;
	}
	if (req.method == "OPTIONS" && !origin.empty()) {
		res.status = 204;
		res.set_header("Allow", "POST, OPTIONS");
		return false;
	}
	if (req.method != "POST") {
		res.set_header("Allow", "POST");
		SetBody(res, 405, "{\"detail\":\"Method Not Allowed\"}");
		return false;
	}
	const McpSignIn sign_in(QuackapiState::Get(db));
	if (sign_in.always) {
		// Nothing here works without a sign-in, so ask on connecting instead of at the first call.
		bool signed_in = false, unavailable = false;
		for (auto &provider : sign_in.providers) {
			const auto credential = CheckCredential(db, provider.name, req);
			signed_in = signed_in || credential.ok;
			unavailable = unavailable || credential.status == 503;
		}
		if (!signed_in && unavailable) {
			SetError(res, 503, "null", MCP_INTERNAL_ERROR, "Authentication is temporarily unavailable");
			return false;
		}
		if (!signed_in) {
			AskToSignIn(res, "null", sign_in, req, listen_address);
			return false;
		}
	}
	auto media = StringUtil::Lower(req.get_header_value("Content-Type"));
	media = QuackapiTrim(media.substr(0, media.find(';')));
	if (media != "application/json") {
		SetError(res, 415, "null", MCP_INVALID_REQUEST, "Content-Type must be application/json");
		return false;
	}
	if (req.body.size() > static_cast<size_t>(max_request_bytes)) {
		SetError(res, 413, "null", MCP_INVALID_REQUEST, "Request body too large");
		return false;
	}
	auto document = QuackapiReadJson(req.body);
	if (!document) {
		SetError(res, 400, "null", MCP_PARSE_ERROR, "Parse error");
		return false;
	}
	auto root = yyjson_doc_get_root(document.get());
	// That revision did not have the header yet.
	const auto version = req.get_header_value("MCP-Protocol-Version");
	if (!yyjson_is_arr(root) || (!version.empty() && version != MCP_BATCH_VERSION)) {
		return HandleMessage(req, root, res);
	}
	if (yyjson_arr_size(root) == 0 || yyjson_arr_size(root) > MCP_MAX_BATCH) {
		SetError(res, 400, "null", MCP_INVALID_REQUEST,
		         "A batch has from 1 to " + std::to_string(MCP_MAX_BATCH) + " messages");
		return false;
	}
	bool ran_route = false;
	string answers;
	size_t index, count;
	yyjson_val *message;
	yyjson_arr_foreach(root, index, count, message) {
		quackapi_httplib::Response answer;
		ran_route = HandleMessage(req, message, answer) || ran_route;
		// A notification has no answer. Errors, a missing sign-in too, say themselves which message they are about.
		if (!answer.body.empty()) {
			answers += (answers.empty() ? "" : ",") + answer.body;
		}
	}
	if (answers.empty()) {
		res.status = 202;
	} else {
		SetBody(res, 200, "[" + answers + "]");
	}
	return ran_route;
}

bool QuackapiMcpServer::HandleMessage(const quackapi_httplib::Request &req, void *message,
                                      quackapi_httplib::Response &res) {
	auto root = static_cast<yyjson_val *>(message);
	auto id_value = yyjson_obj_get(root, "id");
	const bool id_usable = yyjson_is_str(id_value) || yyjson_is_raw(id_value);
	const string id = id_usable ? QuackapiWriteJson(id_value) : "null";
	const auto method = QuackapiJsonString(yyjson_obj_get(root, "method"));
	if (QuackapiJsonString(yyjson_obj_get(root, "jsonrpc")) != "2.0" || method.empty() || (id_value && !id_usable)) {
		SetError(res, 400, id, MCP_INVALID_REQUEST, "Expected one JSON-RPC 2.0 request");
		return false;
	}
	if (!id_value) {
		// A notification. None of them asks this server for anything.
		res.status = 202;
		return false;
	}

	// Which revision: 2026-07-28 names itself in every request, earlier ones only in a header after initialize.
	auto params = yyjson_obj_get(root, "params");
	const auto header_version = QuackapiValidUtf8(req.get_header_value("MCP-Protocol-Version"));
	const auto body_version = QuackapiJsonString(yyjson_obj_get(yyjson_obj_get(params, "_meta"), MCP_VERSION_KEY));
	const bool modern = !body_version.empty() || header_version == MCP_VERSION;
	if (modern && body_version != header_version) {
		SetError(res, 400, id, MCP_HEADER_MISMATCH,
		         "Header mismatch: MCP-Protocol-Version is '" + header_version + "' and _meta says '" + body_version +
		             "'");
		return false;
	}
	const auto requested = modern ? body_version : header_version;
	if (modern ? requested != MCP_VERSION : !requested.empty() && !IsLegacyVersion(requested)) {
		SetError(res, 400, id, MCP_UNSUPPORTED_VERSION, "Unsupported protocol version",
		         "{\"supported\":" + SupportedVersionsJson(true) + ",\"requested\":" + Quote(requested) + "}");
		return false;
	}
	const auto tool_name = QuackapiJsonString(yyjson_obj_get(params, "name"));
	if (modern) {
		if (req.get_header_value("Mcp-Method") != method) {
			SetError(res, 400, id, MCP_HEADER_MISMATCH, "Header mismatch: Mcp-Method must be '" + method + "'");
			return false;
		}
		if (method == "tools/call" && DecodeMcpHeader(req.get_header_value("Mcp-Name")) != tool_name) {
			SetError(res, 400, id, MCP_HEADER_MISMATCH, "Header mismatch: Mcp-Name must be '" + tool_name + "'");
			return false;
		}
	}

	const string server_info = "{\"name\":\"quackapi\",\"version\":" + Quote(QuackapiExtension().Version()) + "}";
	const string cacheable =
	    modern ? ",\"ttlMs\":" + std::to_string(MCP_LIST_TTL_MS) + ",\"cacheScope\":\"public\"" : string();
	bool ran_route = false;
	string members;
	try {
		if (method == "tools/list") {
			members = QuackapiState::Get(db).Documents().Get(db, "tools", [&]() { return ToolsJson(db); }) + cacheable;
		} else if (method == "tools/call") {
			const QuackapiRoute *route = nullptr;
			const auto routes = QuackapiState::Get(db).LiveRoutes();
			for (auto &candidate : *routes) {
				if (candidate.name == tool_name && !candidate.mcp_description.empty()) {
					route = &candidate;
				}
			}
			auto arguments = yyjson_obj_get(params, "arguments");
			if (!route) {
				SetError(res, 200, id, MCP_INVALID_PARAMS, "Unknown tool: " + tool_name);
				return false;
			}
			if (arguments && !yyjson_is_obj(arguments)) {
				SetError(res, 200, id, MCP_INVALID_PARAMS, "arguments must be an object");
				return false;
			}
			int route_status = 0;
			members = CallTool(*this, QuackapiDescribeRoute(db, *route), arguments, req, res, ran_route, route_status);
			// A 401 can also be the handler's own; only a missing or refused token is worth a sign-in.
			if (route_status == 401) {
				const McpSignIn sign_in(QuackapiState::Get(db));
				if (sign_in.Find(route->require_auth) && CheckCredential(db, route->require_auth, req).status == 401) {
					AskToSignIn(res, id, sign_in, req, listen_address);
					return ran_route;
				}
			}
			if (route_status == 403 && !route->require_scope.empty()) {
				const McpSignIn sign_in(QuackapiState::Get(db));
				auto scheme = sign_in.Find(route->require_auth);
				if (scheme && scheme->kind == QuackapiAuthKind::OAUTH_SERVER) {
					// What it has already is asked for again: the new token replaces the old one.
					auto caller = CheckCredential(db, route->require_auth, req);
					auto granted = caller.claims.find("scope");
					const auto wanted = QuackapiNormalizeScopes(
					    (granted == caller.claims.end() ? "" : granted->second + " ") + route->require_scope);
					if (caller.ok &&
					    (granted == caller.claims.end() ||
					     !QuackapiScopesInclude(granted->second, route->require_scope)) &&
					    QuackapiOAuthUserHasScopes(db, caller.claims, route->require_scope)) {
						AskToSignIn(res, id, sign_in, req, listen_address, wanted);
						return ran_route;
					}
				}
			}
		} else if (modern && method == "server/discover") {
			members = "\"supportedVersions\":" + SupportedVersionsJson(false) + ",\"capabilities\":{\"tools\":{}}" +
			          cacheable;
		} else if (!modern && method == "initialize") {
			const auto wanted = QuackapiJsonString(yyjson_obj_get(params, "protocolVersion"));
			members = "\"protocolVersion\":" + Quote(IsLegacyVersion(wanted) ? wanted : MCP_LEGACY_VERSIONS[0]) +
			          ",\"capabilities\":{\"tools\":{}},\"serverInfo\":" + server_info;
		} else if (!modern && method == "ping") {
			members = string();
		} else {
			SetError(res, modern ? 404 : 200, id, MCP_METHOD_NOT_FOUND, "Method not found");
			return false;
		}
	} catch (std::exception &) {
		SetError(res, 200, id, MCP_INTERNAL_ERROR, "Internal error");
		return ran_route;
	}
	if (modern) {
		members +=
		    ",\"resultType\":\"complete\",\"_meta\":{\"io.modelcontextprotocol/serverInfo\":" + server_info + "}";
	}
	SetBody(res, 200, "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":{" + members + "}}");
	return ran_route;
}

} // namespace duckdb
