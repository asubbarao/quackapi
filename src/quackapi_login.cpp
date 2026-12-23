#include "quackapi_login.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/object_cache.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_http_fetch.hpp"
#include "quackapi_jwt.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <random>

namespace duckdb {

namespace {

using steady = std::chrono::steady_clock;

constexpr int64_t PROVIDER_TIMEOUT_MS = 5000;
constexpr idx_t MAX_PROVIDER_BYTES = 512 * 1024;
//! How long a person may take on the provider's pages.
constexpr int64_t FLOW_SECONDS = 600;
constexpr int64_t DISCOVERY_REFRESH_SECONDS = 3600;
constexpr int64_t DISCOVERY_RETRY_SECONDS = 5;
//! The provider issued the token a moment ago, by its own clock.
constexpr int64_t ID_TOKEN_LEEWAY_SECONDS = 60;
constexpr idx_t MAX_RETURN_TO_BYTES = 1024;
//! Browsers drop a larger cookie without a word.
constexpr idx_t MAX_COOKIE_BYTES = 4096;

struct LoginOptions {
	string name;
	string path;
	string issuer;
	string client_id;
	//! Empty for a public client, which PKCE alone protects.
	string client_secret;
	//! The one redirect address registered with the provider, and its path on this server.
	string callback;
	string callback_path;
	//! CREATE AUTH ... JWT ( SECRET, COOKIE ) scheme that the session belongs to.
	string session;
	string scope = "openid email profile";
	//! ID token claims copied into the session, comma-separated.
	string claims = "email, email_verified, name";
	string return_to = "/";
	QuackapiAuthKind algorithm = QuackapiAuthKind::JWT_RS256;
	int64_t expires_seconds = 3600;

	bool Secure() const {
		return StringUtil::StartsWith(StringUtil::Lower(callback), "https://");
	}
	//! Holds the state of a login under way. __Host- keeps other hosts of the domain from planting one.
	string FlowCookie() const {
		return (Secure() ? "__Host-login-" : "login-") + name;
	}
};

//! What the provider's discovery document says.
struct ProviderEndpoints {
	string authorization;
	string token;
	string jwks;
	bool secret_in_body = false;
	bool sends_issuer = false;
	steady::time_point fetched_at;
};

int64_t SecondsSince(steady::time_point then) {
	return std::chrono::duration_cast<std::chrono::seconds>(steady::now() - then).count();
}

//! A login and what is known of its provider.
class Login {
public:
	explicit Login(LoginOptions options_p) : options(std::move(options_p)) {
	}

	const LoginOptions options;

	//! The provider's endpoints, fetched when due. Null when they never could be; `error` says why.
	shared_ptr<ProviderEndpoints> Endpoints(DatabaseInstance &db, string &error) {
		std::lock_guard<std::mutex> guard(fetch_lock);
		const bool due = !endpoints || SecondsSince(endpoints->fetched_at) >= DISCOVERY_REFRESH_SECONDS;
		if (due && (!attempted || SecondsSince(attempted_at) >= DISCOVERY_RETRY_SECONDS)) {
			auto fetched = make_shared_ptr<ProviderEndpoints>();
			discovery_error = Discover(db, *fetched);
			attempted = true;
			attempted_at = steady::now();
			if (discovery_error.empty()) {
				fetched->fetched_at = attempted_at;
				endpoints = std::move(fetched);
			}
		}
		error = discovery_error;
		return endpoints;
	}

	void Fail(string reason) {
		// Part of it may come from the query string.
		for (auto &c : reason) {
			if (static_cast<unsigned char>(c) < ' ' || c == 0x7f) {
				c = '?';
			}
		}
		{
			std::lock_guard<std::mutex> guard(error_lock);
			last_error = reason;
		}
		fprintf(stderr, "quackapi login %s: %s\n", options.name.c_str(), reason.c_str());
	}
	string LastError() {
		std::lock_guard<std::mutex> guard(error_lock);
		return last_error;
	}

private:
	string Discover(DatabaseInstance &db, ProviderEndpoints &out) const {
		auto base = options.issuer;
		while (!base.empty() && base.back() == '/') {
			base.pop_back();
		}
		const auto url = base + "/.well-known/openid-configuration";
		auto response = QuackapiHttpFetch::Trusted(db, url, nullptr, {}, PROVIDER_TIMEOUT_MS, MAX_PROVIDER_BYTES);
		if (!response.request_error.empty()) {
			return url + ": " + response.request_error;
		}
		if (response.status != HTTPStatusCode::OK_200) {
			return url + ": HTTP status " + std::to_string(static_cast<int>(response.status));
		}
		unordered_map<string, string> document;
		if (!QuackapiReadJsonObject(response.body, document)) {
			return url + ": the response is not a JSON object";
		}
		// OpenID Connect Discovery 4.3: the document must be about the issuer that was asked for.
		if (document["issuer"] != options.issuer) {
			return url + ": the document is for issuer \"" + document["issuer"].substr(0, 200) + "\"";
		}
		out.authorization = document["authorization_endpoint"];
		out.token = document["token_endpoint"];
		out.jwks = document["jwks_uri"];
		const bool https = StringUtil::StartsWith(StringUtil::Lower(options.issuer), "https://");
		for (auto endpoint : {&out.authorization, &out.token, &out.jwks}) {
			string error;
			if (!QuackapiProviderUrlAllowed("an endpoint", *endpoint, error)) {
				return url + ": " + error;
			}
			// A provider on the internet has no business naming an address on this machine.
			if (https && !StringUtil::StartsWith(StringUtil::Lower(*endpoint), "https://")) {
				return url + ": an endpoint is not https://";
			}
			if (endpoint->find('#') != string::npos) {
				return url + ": an endpoint has a fragment";
			}
		}
		// Without the list, the provider takes HTTP Basic.
		auto methods = document.find("token_endpoint_auth_methods_supported");
		out.secret_in_body = methods != document.end() &&
		                     methods->second.find("\"client_secret_basic\"") == string::npos &&
		                     methods->second.find("\"client_secret_post\"") != string::npos;
		out.sends_issuer = document["authorization_response_iss_parameter_supported"] == "true";
		return "";
	}

	//! Held during a fetch: without the endpoints, no login of this name can go on anyway.
	std::mutex fetch_lock;
	shared_ptr<ProviderEndpoints> endpoints;
	string discovery_error;
	bool attempted = false;
	steady::time_point attempted_at;

	std::mutex error_lock;
	string last_error;
};

//! The logins of one database. In the object cache, like the middleware registry.
class LoginRegistry : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "quackapi_logins";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	static shared_ptr<LoginRegistry> Get(DatabaseInstance &db) {
		auto registry = db.GetObjectCache().GetOrCreate<LoginRegistry>("quackapi_logins");
		if (!registry) {
			throw InternalException("quackapi: failed to create the login registry");
		}
		return registry;
	}

	shared_ptr<Login> Find(const string &name) {
		std::lock_guard<std::mutex> guard(lock);
		auto entry = logins.find(name);
		return entry == logins.end() ? nullptr : entry->second;
	}
	void Set(const LoginOptions &options) {
		std::lock_guard<std::mutex> guard(lock);
		logins[options.name] = make_shared_ptr<Login>(options);
	}
	bool Drop(const string &name) {
		std::lock_guard<std::mutex> guard(lock);
		return logins.erase(name) > 0;
	}
	vector<shared_ptr<Login>> All() {
		std::lock_guard<std::mutex> guard(lock);
		vector<shared_ptr<Login>> all;
		for (auto &entry : logins) {
			all.push_back(entry.second);
		}
		return all;
	}

private:
	std::mutex lock;
	std::map<string, shared_ptr<Login>> logins;
};

//===--------------------------------------------------------------------===//
// The flow
//===--------------------------------------------------------------------===//

//! 256 bits from the operating system's generator, as 43 base64url characters.
string RandomToken() {
	std::random_device device;
	string bytes;
	for (idx_t i = 0; i < 8; i++) {
		const uint32_t word = device();
		for (idx_t shift = 0; shift < 32; shift += 8) {
			bytes += static_cast<char>((word >> shift) & 0xff);
		}
	}
	return QuackapiBase64UrlEncode(bytes);
}

string UrlEncode(const string &text) {
	static const char *hex = "0123456789ABCDEF";
	string out;
	for (unsigned char c : text) {
		if (StringUtil::CharacterIsAlphaNumeric(static_cast<char>(c)) || c == '-' || c == '.' || c == '_' || c == '~') {
			out += static_cast<char>(c);
		} else {
			out += '%';
			out += hex[c >> 4];
			out += hex[c & 15];
		}
	}
	return out;
}

string FormEncode(const vector<std::pair<string, string>> &fields) {
	string out;
	for (auto &field : fields) {
		out += (out.empty() ? "" : "&") + field.first + "=" + UrlEncode(field.second);
	}
	return out;
}

string JsonOfStrings(const vector<std::pair<string, string>> &members) {
	string out;
	for (auto &member : members) {
		out += string(out.empty() ? "{" : ",") + "\"" + QuackapiJsonEscape(member.first) + "\":\"" +
		       QuackapiJsonEscape(member.second) + "\"";
	}
	return out + "}";
}

//! A path on this server and nothing else. Browsers read "//host" and "/\host" as another site, and drop tabs and
//! newlines before they look.
bool IsLocalPath(const string &path) {
	if (path.empty() || path.size() > MAX_RETURN_TO_BYTES || path[0] != '/' || (path.size() > 1 && path[1] == '/')) {
		return false;
	}
	for (unsigned char c : path) {
		if (c <= ' ' || c >= 0x7f || c == '\\') {
			return false;
		}
	}
	return true;
}

//! The session's scheme, which must be able to sign and must read its token from a cookie. Returns an error, or "".
string GetSession(DatabaseInstance &db, const LoginOptions &options, QuackapiAuth &session) {
	if (!QuackapiState::Get(db).GetAuth(options.session, session)) {
		return "SESSION: auth \"" + options.session + "\" does not exist";
	}
	if (session.kind != QuackapiAuthKind::JWT_HS256 || session.secret.empty() || session.cookie.empty()) {
		return "SESSION: auth \"" + options.session + "\" must be JWT with a SECRET and a COOKIE";
	}
	return "";
}

//! Signs the flow cookie. Its key comes from the session's secret but is not that secret, and differs per login, so
//! a flow cookie is never a session, nor good for another login.
QuackapiAuth FlowSigner(const LoginOptions &options, const QuackapiAuth &session) {
	QuackapiAuth signer;
	signer.name = options.name;
	signer.kind = QuackapiAuthKind::JWT_HS256;
	signer.secret = QuackapiHmacSha256(session.secret, "quackapi login flow " + options.name);
	return signer;
}

string CookieHeader(const LoginOptions &options, const string &name, const string &value, int64_t max_age) {
	const bool secure = options.Secure() || StringUtil::StartsWith(name, "__");
	return name + "=" + value + "; Path=/; Max-Age=" + std::to_string(max_age) + "; HttpOnly; SameSite=Lax" +
	       (secure ? "; Secure" : "");
}

struct LoginStep {
	bool ok = false;
	string location;
	vector<string> cookies;
	//! For the operator only.
	string reason;
};

LoginStep Failed(const string &reason) {
	LoginStep step;
	step.reason = reason;
	return step;
}

//! Send the browser to the provider.
LoginStep Begin(DatabaseInstance &db, Login &login, const string &return_to) {
	auto &options = login.options;
	QuackapiAuth session;
	auto error = GetSession(db, options, session);
	if (!error.empty()) {
		return Failed(error);
	}
	auto endpoints = login.Endpoints(db, error);
	if (!endpoints) {
		return Failed("the provider is not available: " + error);
	}
	const auto state = RandomToken(), nonce = RandomToken(), verifier = RandomToken();
	auto flow = QuackapiSignJwt(FlowSigner(options, session),
	                            JsonOfStrings({{"state", state},
	                                           {"nonce", nonce},
	                                           {"verifier", verifier},
	                                           {"return_to", IsLocalPath(return_to) ? return_to : options.return_to}}),
	                            FLOW_SECONDS);
	LoginStep step;
	step.ok = true;
	step.cookies.push_back(CookieHeader(options, options.FlowCookie(), flow, FLOW_SECONDS));
	step.location = endpoints->authorization + (endpoints->authorization.find('?') == string::npos ? "?" : "&") +
	                FormEncode({{"response_type", "code"},
	                            {"client_id", options.client_id},
	                            {"redirect_uri", options.callback},
	                            {"scope", options.scope},
	                            {"state", state},
	                            {"nonce", nonce},
	                            {"code_challenge", QuackapiBase64UrlEncode(QuackapiSha256(verifier))},
	                            {"code_challenge_method", "S256"}});
	return step;
}

struct CallbackQuery {
	string code;
	string state;
	string issuer;
	string error;
	string flow_cookie;
};

//! Swap the code for an ID token. Returns an error, or "".
string Exchange(DatabaseInstance &db, const LoginOptions &options, const ProviderEndpoints &endpoints,
                const string &code, const string &verifier, string &id_token) {
	vector<std::pair<string, string>> fields = {{"grant_type", "authorization_code"},
	                                            {"code", code},
	                                            {"redirect_uri", options.callback},
	                                            {"code_verifier", verifier}};
	unordered_map<string, string> headers {{"Accept", "application/json"}};
	if (options.client_secret.empty() || endpoints.secret_in_body) {
		fields.emplace_back("client_id", options.client_id);
		if (!options.client_secret.empty()) {
			fields.emplace_back("client_secret", options.client_secret);
		}
	} else {
		// RFC 6749 2.3.1: both halves are urlencoded first.
		headers["Authorization"] =
		    "Basic " + QuackapiBase64Encode(UrlEncode(options.client_id) + ":" + UrlEncode(options.client_secret));
	}
	const auto form = FormEncode(fields);
	auto response =
	    QuackapiHttpFetch::Trusted(db, endpoints.token, &form, headers, PROVIDER_TIMEOUT_MS, MAX_PROVIDER_BYTES);
	if (!response.request_error.empty()) {
		return "the token request failed: " + response.request_error;
	}
	unordered_map<string, string> answer;
	const bool readable = QuackapiReadJsonObject(response.body, answer);
	if (response.status != HTTPStatusCode::OK_200) {
		return "the provider refused the code: HTTP status " + std::to_string(static_cast<int>(response.status)) +
		       (readable ? " " + answer["error"].substr(0, 100) : string());
	}
	id_token = readable ? answer["id_token"] : string();
	return id_token.empty() ? "the provider sent no id_token" : "";
}

//! The browser is back from the provider: check everything, then start the session.
LoginStep Finish(DatabaseInstance &db, Login &login, const CallbackQuery &query) {
	auto &options = login.options;
	QuackapiAuth session;
	auto error = GetSession(db, options, session);
	if (!error.empty()) {
		return Failed(error);
	}

	// Only the browser that started this login has its state, so nobody can sign a visitor in as someone else.
	if (query.flow_cookie.empty()) {
		return Failed("no login was started in this browser, or not on the host that CALLBACK names");
	}
	auto flow = QuackapiVerifyJwt(db, FlowSigner(options, session), query.flow_cookie);
	if (flow.status != QuackapiJwtStatus::VALID) {
		return Failed("the login cookie: " + flow.reason);
	}
	if (query.state.empty() || !QuackapiConstantTimeEquals(flow.claims["state"], query.state)) {
		return Failed("the state is not the one of the login started in this browser");
	}

	auto endpoints = login.Endpoints(db, error);
	if (!endpoints) {
		return Failed("the provider is not available: " + error);
	}
	// RFC 9207: an answer from another provider must not have its code sent to this one.
	if ((!query.issuer.empty() || endpoints->sends_issuer) && query.issuer != options.issuer) {
		return Failed("the answer is from another issuer");
	}
	if (!query.error.empty()) {
		return Failed("the provider answered " + query.error.substr(0, 100));
	}
	if (query.code.empty()) {
		return Failed("the provider sent no code");
	}

	string id_token;
	error = Exchange(db, options, *endpoints, query.code, flow.claims["verifier"], id_token);
	if (!error.empty()) {
		return Failed(error);
	}
	QuackapiAuth provider;
	provider.name = options.name;
	provider.kind = options.algorithm;
	provider.jwks_url = endpoints->jwks;
	provider.issuer = options.issuer;
	provider.audience = options.client_id;
	provider.leeway_seconds = ID_TOKEN_LEEWAY_SECONDS;
	auto identity = QuackapiVerifyJwt(db, provider, id_token);
	if (identity.status != QuackapiJwtStatus::VALID) {
		return Failed("the ID token: " + identity.reason);
	}
	auto &claims = identity.claims;
	if (flow.claims["nonce"].empty() || !QuackapiConstantTimeEquals(claims["nonce"], flow.claims["nonce"])) {
		return Failed("the ID token: the nonce is not the one of this login");
	}
	if (claims.find("azp") != claims.end() && claims["azp"] != options.client_id) {
		return Failed("the ID token: it was issued to another client (azp)");
	}
	if (claims["sub"].empty()) {
		return Failed("the ID token: it has no sub");
	}

	vector<std::pair<string, string>> kept {{"sub", claims["sub"]}, {"login", options.name}};
	for (auto &item : StringUtil::Split(options.claims, ',')) {
		auto claim = claims.find(QuackapiTrim(item));
		if (claim != claims.end()) {
			kept.emplace_back(claim->first, claim->second);
		}
	}
	auto token = QuackapiSignJwt(session, JsonOfStrings(kept), options.expires_seconds);
	if (session.cookie.size() + 1 + token.size() > MAX_COOKIE_BYTES) {
		return Failed("the session does not fit in a cookie (4 KB): name fewer CLAIMS");
	}
	LoginStep step;
	step.ok = true;
	step.location = flow.claims["return_to"];
	step.cookies.push_back(CookieHeader(options, session.cookie, token, options.expires_seconds));
	step.cookies.push_back(CookieHeader(options, options.FlowCookie(), "", 0));
	return step;
}

//===--------------------------------------------------------------------===//
// SQL functions behind the two routes
//===--------------------------------------------------------------------===//

LogicalType StepType() {
	child_list_t<LogicalType> children;
	children.emplace_back("ok", LogicalType::BOOLEAN);
	children.emplace_back("location", LogicalType::VARCHAR);
	children.emplace_back("cookies", LogicalType::LIST(LogicalType::VARCHAR));
	return LogicalType::STRUCT(std::move(children));
}

template <class STEP>
void RunStep(DataChunk &args, ExpressionState &state, Vector &result, STEP step_function) {
	auto &db = *state.GetContext().db;
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		auto text = [&](idx_t column) {
			auto value = args.GetValue(column, row);
			return value.IsNull() ? string() : value.GetValue<string>();
		};
		LoginStep step;
		auto login = LoginRegistry::Get(db)->Find(text(0));
		if (login) {
			try {
				step = step_function(db, *login, text);
			} catch (std::exception &ex) {
				step = Failed(ErrorData(ex).RawMessage());
			}
			if (!step.ok) {
				login->Fail(step.reason);
			}
		}
		vector<Value> cookies;
		for (auto &cookie : step.cookies) {
			cookies.emplace_back(cookie);
		}
		result.SetValue(row, Value::STRUCT(StepType(), {Value::BOOLEAN(step.ok), Value(step.location),
		                                                Value::LIST(LogicalType::VARCHAR, std::move(cookies))}));
	}
}

void LoginBeginFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RunStep(args, state, result, [](DatabaseInstance &db, Login &login, const std::function<string(idx_t)> &text) {
		return Begin(db, login, text(1));
	});
}

void LoginFinishFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RunStep(args, state, result, [](DatabaseInstance &db, Login &login, const std::function<string(idx_t)> &text) {
		CallbackQuery query;
		query.code = text(1);
		query.state = text(2);
		query.issuer = text(3);
		query.error = text(4);
		query.flow_cookie = text(5);
		return Finish(db, login, query);
	});
}

//===--------------------------------------------------------------------===//
// CREATE LOGIN / DROP LOGIN
//===--------------------------------------------------------------------===//

QuackapiParamSpec TextParam(const string &name) {
	QuackapiParamSpec param;
	param.name = name;
	param.type_name = "VARCHAR";
	param.has_default = true;
	param.default_is_null = true;
	return param;
}

vector<QuackapiRoute> LoginRoutes(const LoginOptions &options) {
	QuackapiRoute begin;
	begin.name = options.name + "_login";
	begin.method = "GET";
	begin.pattern = options.path;
	begin.status = 302;
	begin.params = {TextParam("return_to")};
	begin.handler_sql = "SELECT step.location AS location, unnest(step.cookies) AS set_cookie "
	                    "FROM (SELECT quackapi_login_begin('" +
	                    options.name + "', $return_to) AS step) WHERE step.ok";
	begin.empty_status = 503;
	begin.empty_body = "{\"detail\":\"Login is temporarily unavailable\"}";

	auto finish = begin;
	finish.name = options.name + "_callback";
	finish.pattern = options.callback_path;
	finish.params = {TextParam("code"), TextParam("state"), TextParam("iss"), TextParam("error"), TextParam("flow")};
	finish.params.back().source = QuackapiParamSource::COOKIE;
	finish.params.back().external_name = options.FlowCookie();
	finish.handler_sql = "SELECT step.location AS location, unnest(step.cookies) AS set_cookie "
	                     "FROM (SELECT quackapi_login_finish('" +
	                     options.name + "', $code, $state, $iss, $error, $flow) AS step) WHERE step.ok";
	finish.empty_status = 401;
	finish.empty_body = "{\"detail\":\"Login failed; start again\"}";
	return {begin, finish};
}

//! Parsed CREATE/DROP LOGIN, carried from parse to plan.
struct LoginDdlParseData : public ParserExtensionParseData {
	bool drop = false;
	bool or_replace = false;
	LoginOptions login;

	unique_ptr<ParserExtensionParseData> Copy() const override {
		auto copy = make_uniq<LoginDdlParseData>();
		copy->drop = drop;
		copy->or_replace = or_replace;
		copy->login = login;
		return std::move(copy);
	}
	string ToString() const override {
		return (drop ? "DROP LOGIN " : "CREATE LOGIN ") + login.name;
	}
};

bool IsLoginName(const string &name) {
	for (char c : name) {
		if (!StringUtil::CharacterIsAlphaNumeric(c) && c != '_') {
			return false;
		}
	}
	return !name.empty() && name.size() <= 64;
}

bool IsPlainRoutePath(const string &path) {
	return IsLocalPath(path) && path.find_first_of(":{}*?#%'") == string::npos;
}

string ReadLoginOptions(string &rest, LoginOptions &login) {
	unordered_map<string, string> options;
	auto error = QuackapiParseOptions(
	    rest, "LOGIN", {"ISSUER", "CLIENT_ID", "CLIENT_SECRET", "CALLBACK", "SCOPE", "CLAIMS", "RETURN_TO"},
	    {"SESSION", "ALGORITHM", "EXPIRES"}, options);
	if (!error.empty()) {
		return error;
	}
	for (auto name : {"ISSUER", "CLIENT_ID", "CALLBACK", "SESSION"}) {
		if (options.find(name) == options.end()) {
			return string("LOGIN requires ISSUER, CLIENT_ID, CALLBACK and SESSION; missing ") + name;
		}
	}
	login.issuer = options["ISSUER"];
	login.client_id = options["CLIENT_ID"];
	login.client_secret = options["CLIENT_SECRET"];
	login.callback = options["CALLBACK"];
	login.session = options["SESSION"];
	if (!QuackapiProviderUrlAllowed("ISSUER", login.issuer, error) ||
	    !QuackapiProviderUrlAllowed("CALLBACK", login.callback, error)) {
		return error;
	}
	if (login.issuer.find_first_of("?#") != string::npos) {
		return "ISSUER must not have a query or a fragment";
	}
	const auto path_start = login.callback.find('/', login.callback.find("://") + 3);
	login.callback_path = path_start == string::npos ? string() : login.callback.substr(path_start);
	if (!IsPlainRoutePath(login.callback_path) || login.callback_path == login.path) {
		return "CALLBACK expects the full address of a path of its own, such as 'https://app.example/login/callback'";
	}
	if (options.find("SCOPE") != options.end()) {
		login.scope = options["SCOPE"];
		auto scopes = StringUtil::Split(login.scope, ' ');
		if (std::find(scopes.begin(), scopes.end(), "openid") == scopes.end()) {
			return "SCOPE must include openid";
		}
	}
	if (options.find("CLAIMS") != options.end()) {
		login.claims = options["CLAIMS"];
		for (auto &item : StringUtil::Split(login.claims, ',')) {
			auto claim = QuackapiTrim(item);
			for (auto reserved : {"", "sub", "login", "iss", "aud", "exp", "iat", "nbf"}) {
				if (claim == reserved) {
					return "CLAIMS must not name \"" + claim + "\": the session sets it itself";
				}
			}
		}
	}
	if (options.find("RETURN_TO") != options.end()) {
		login.return_to = options["RETURN_TO"];
		if (!IsLocalPath(login.return_to)) {
			return "RETURN_TO expects a path on this server, such as '/'";
		}
	}
	const auto algorithm = StringUtil::Upper(options["ALGORITHM"]);
	if (algorithm == "ES256") {
		login.algorithm = QuackapiAuthKind::JWT_ES256;
	} else if (!algorithm.empty() && algorithm != "RS256") {
		return "ALGORITHM expects RS256 (the default) or ES256";
	}
	if (!QuackapiReadSeconds(options, "EXPIRES", 60, 30 * 86400, login.expires_seconds)) {
		return "EXPIRES expects 60 to 2592000 seconds";
	}
	return "";
}

//! Grammar:
//!   CREATE [OR REPLACE] LOGIN <name> AT '<path>' ( ISSUER '<iss>', CLIENT_ID '<id>' [, CLIENT_SECRET '<secret>'],
//!     CALLBACK '<address>', SESSION <auth> [, SCOPE '<scopes>'] [, CLAIMS '<a, b>'] [, RETURN_TO '<path>']
//!     [, EXPIRES <seconds>] [, ALGORITHM RS256 | ES256] );
//!   DROP LOGIN <name>;
ParserExtensionParseResult LoginDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	const auto upper = StringUtil::Upper(rest);
	auto data = make_uniq<LoginDdlParseData>();
	if (StringUtil::StartsWith(upper, "DROP LOGIN ")) {
		data->drop = true;
		data->login.name = QuackapiTrim(rest.substr(11));
		if (!IsLoginName(data->login.name)) {
			return ParserExtensionParseResult("DROP LOGIN expects a single login name");
		}
		return ParserExtensionParseResult(std::move(data));
	}
	if (StringUtil::StartsWith(upper, "CREATE LOGIN ")) {
		rest = QuackapiTrim(rest.substr(13));
	} else if (StringUtil::StartsWith(upper, "CREATE OR REPLACE LOGIN ")) {
		rest = QuackapiTrim(rest.substr(24));
		data->or_replace = true;
	} else {
		return ParserExtensionParseResult();
	}

	auto &login = data->login;
	auto space = rest.find(' ');
	login.name = rest.substr(0, space);
	if (!IsLoginName(login.name)) {
		return ParserExtensionParseResult("CREATE LOGIN: a name has letters, digits and _, at most 64");
	}
	rest = space == string::npos ? string() : QuackapiTrim(rest.substr(space));
	auto close = rest.size() > 4 ? rest.find('\'', 4) : string::npos;
	if (!StringUtil::StartsWith(StringUtil::Upper(rest), "AT '") || close == string::npos) {
		return ParserExtensionParseResult("Expected AT '<path>' after the login name");
	}
	login.path = rest.substr(4, close - 4);
	if (!IsPlainRoutePath(login.path)) {
		return ParserExtensionParseResult("CREATE LOGIN: AT expects a plain path such as '/login'");
	}
	rest = QuackapiTrim(rest.substr(close + 1));
	if (rest.empty() || rest[0] != '(') {
		return ParserExtensionParseResult("Expected ( ISSUER '<iss>', CLIENT_ID '<id>', ... ) after the path");
	}
	auto error = ReadLoginOptions(rest, login);
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	if (!rest.empty()) {
		return ParserExtensionParseResult("Unexpected tokens after LOGIN options");
	}
	return ParserExtensionParseResult(std::move(data));
}

struct ApplyLoginBindData : public TableFunctionData {
	bool drop = false;
	bool or_replace = false;
	LoginOptions login;
	bool finished = false;
};

unique_ptr<FunctionData> ApplyLoginBind(ClientContext &, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto data = make_uniq<ApplyLoginBindData>();
	auto &login = data->login;
	data->drop = input.inputs[0].GetValue<bool>();
	data->or_replace = input.inputs[1].GetValue<bool>();
	idx_t next = 2;
	for (auto field : {&login.name, &login.path, &login.issuer, &login.client_id, &login.client_secret, &login.callback,
	                   &login.callback_path, &login.session, &login.scope, &login.claims, &login.return_to}) {
		*field = input.inputs[next++].GetValue<string>();
	}
	login.algorithm = static_cast<QuackapiAuthKind>(input.inputs[next++].GetValue<uint8_t>());
	login.expires_seconds = input.inputs[next].GetValue<int64_t>();
	BindStatusColumn(return_types, names);
	return std::move(data);
}

void ApplyLoginExec(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->CastNoConst<ApplyLoginBindData>();
	if (data.finished) {
		return;
	}
	auto &db = *context.db;
	auto &state = QuackapiState::Get(db);
	auto registry = LoginRegistry::Get(db);
	auto &login = data.login;
	auto existing = registry->Find(login.name);
	if (data.drop) {
		if (!existing) {
			throw InvalidInputException("Login \"%s\" does not exist", login.name);
		}
		registry->Drop(login.name);
		for (auto &route : LoginRoutes(existing->options)) {
			state.DropRoute(route.name);
		}
		EmitOneShotStatus(output, data.finished, "Dropped login " + login.name);
		return;
	}
	if (existing && !data.or_replace) {
		throw InvalidInputException("Login \"%s\" already exists — use CREATE OR REPLACE LOGIN", login.name);
	}
	QuackapiAuth session;
	auto error = GetSession(db, login, session);
	if (!error.empty()) {
		throw InvalidInputException(error);
	}
	// Refuses a name or path that another route has, so the login is only registered once its routes are.
	state.AddRoutes(LoginRoutes(login), data.or_replace);
	registry->Set(login);
	EmitOneShotStatus(output, data.finished,
	                  StringUtil::Format("Login %s: GET %s, GET %s", login.name, login.path, login.callback_path));
}

ParserExtensionPlanResult LoginDdlPlan(ParserExtensionInfo *, ClientContext &,
                                       unique_ptr<ParserExtensionParseData> parse_data) {
	auto &data = static_cast<LoginDdlParseData &>(*parse_data);
	auto &login = data.login;
	ParserExtensionPlanResult result;
	vector<LogicalType> types {LogicalType::BOOLEAN, LogicalType::BOOLEAN};
	result.parameters.push_back(Value::BOOLEAN(data.drop));
	result.parameters.push_back(Value::BOOLEAN(data.or_replace));
	for (auto field : {&login.name, &login.path, &login.issuer, &login.client_id, &login.client_secret, &login.callback,
	                   &login.callback_path, &login.session, &login.scope, &login.claims, &login.return_to}) {
		types.push_back(LogicalType::VARCHAR);
		result.parameters.push_back(Value(*field));
	}
	types.push_back(LogicalType::UTINYINT);
	result.parameters.push_back(Value::UTINYINT(static_cast<uint8_t>(login.algorithm)));
	types.push_back(LogicalType::BIGINT);
	result.parameters.push_back(Value::BIGINT(login.expires_seconds));
	result.function = MakeApplyDdlFunction("quackapi_apply_login", std::move(types), ApplyLoginExec, ApplyLoginBind);
	FinishDdlPlan(result);
	return result;
}

//===--------------------------------------------------------------------===//
// quackapi_logins() (never the client secret)
//===--------------------------------------------------------------------===//

struct LoginsBindData : public TableFunctionData {
	idx_t offset = 0;
	vector<shared_ptr<Login>> logins;
};

unique_ptr<FunctionData> LoginsBind(ClientContext &context, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                    vector<Identifier> &names) {
	for (auto name : {"name", "path", "issuer", "client_id", "callback", "session", "last_error"}) {
		return_types.emplace_back(LogicalType::VARCHAR);
		names.emplace_back(name);
	}
	auto data = make_uniq<LoginsBindData>();
	data->logins = LoginRegistry::Get(*context.db)->All();
	return std::move(data);
}

void LoginsExec(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->CastNoConst<LoginsBindData>();
	idx_t row = 0;
	for (; data.offset < data.logins.size() && row < STANDARD_VECTOR_SIZE; data.offset++, row++) {
		auto &login = *data.logins[data.offset];
		idx_t column = 0;
		for (auto field : {&login.options.name, &login.options.path, &login.options.issuer, &login.options.client_id,
		                   &login.options.callback, &login.options.session}) {
			output.SetValue(column++, row, Value(*field));
		}
		auto error = login.LastError();
		output.SetValue(column, row, error.empty() ? Value(LogicalType::VARCHAR) : Value(error));
	}
	output.SetChildCardinality(row);
}

} // namespace

LoginDdlParserExtension::LoginDdlParserExtension() {
	parse_function = QuackapiTokenParse<LoginDdlParse>;
	plan_function = LoginDdlPlan;
}

void RegisterQuackapiLogin(ExtensionLoader &loader) {
	const LogicalType text = LogicalType::VARCHAR;
	ScalarFunction begin("quackapi_login_begin", {text, text}, StepType(), LoginBeginFunction);
	ScalarFunction finish("quackapi_login_finish", {text, text, text, text, text, text}, StepType(),
	                      LoginFinishFunction);
	for (auto function : {&begin, &finish}) {
		function->SetVolatile();
		// An absent query parameter is NULL, and that is for the function to judge.
		function->SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
		RegisterFallible(loader, *function);
	}
	loader.RegisterFunction(TableFunction("quackapi_logins", {}, LoginsExec, LoginsBind));
}

} // namespace duckdb
