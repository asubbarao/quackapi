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
#include "quackapi_clause.hpp"
#include "quackapi_http_fetch.hpp"
#include "quackapi_jwt.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"
#include "quackapi_yyjson.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>

using namespace duckdb_yyjson; // NOLINT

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
	explicit Login(QuackapiLoginOptions options_p) : options(std::move(options_p)) {
	}

	const QuackapiLoginOptions options;

	//! The provider's endpoints, fetched when due. Null when they never could be; `error` says why.
	shared_ptr<ProviderEndpoints> Endpoints(DatabaseInstance &db, string &error) {
		if (options.IsOAuth2()) {
			auto known = make_shared_ptr<ProviderEndpoints>();
			known->authorization = options.authorize_url;
			known->token = options.token_url;
			known->secret_in_body = options.secret_in_body;
			return known;
		}
		std::unique_lock<std::mutex> fetching(fetch_lock, std::try_to_lock);
		std::unique_lock<std::mutex> guard(state_lock);
		if (!fetching.owns_lock()) {
			if (attempted) {
				// Another request asks the provider. Waiting for it too would take one more worker.
				error = discovery_error;
				return endpoints;
			}
			guard.unlock();
			fetching.lock();
			guard.lock();
		}
		const bool due = !endpoints || SecondsSince(endpoints->fetched_at) >= DISCOVERY_REFRESH_SECONDS;
		if (due && (!attempted || SecondsSince(attempted_at) >= DISCOVERY_RETRY_SECONDS)) {
			auto fetched = make_shared_ptr<ProviderEndpoints>();
			guard.unlock();
			auto problem = Discover(db, *fetched);
			guard.lock();
			discovery_error = std::move(problem);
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
		// Part of it may come from the query string, and be cut inside a character.
		reason = QuackapiValidUtf8(std::move(reason));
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
		auto response = QuackapiHttpFetch::Trusted(db, {"GET", url}, PROVIDER_TIMEOUT_MS, MAX_PROVIDER_BYTES);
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

	//! Held during a fetch, and taken before state_lock.
	std::mutex fetch_lock;
	//! Guards what follows.
	std::mutex state_lock;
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
		auto staging = QuackapiStaging::Current(db);
		auto registry = staging ? shared_ptr_cast<ObjectCacheEntry, LoginRegistry>(staging->copy.logins)
		                        : db.GetObjectCache().GetOrCreate<LoginRegistry>("quackapi_logins");
		if (!registry) {
			throw InternalException("quackapi: failed to create the login registry");
		}
		return registry;
	}

	shared_ptr<Login> Find(const string &name) {
		std::lock_guard<std::mutex> guard(lock);
		auto entry = logins.find(name);
		if (entry == logins.end()) {
			// Names that differ only in case can both come from a restored file; otherwise there is one.
			entry = std::find_if(logins.begin(), logins.end(),
			                     [&](const auto &login) { return StringUtil::CIEquals(login.first, name); });
		}
		return entry == logins.end() ? nullptr : entry->second;
	}
	void Set(const QuackapiLoginOptions &options) {
		std::lock_guard<std::mutex> guard(lock);
		logins[options.name] = make_shared_ptr<Login>(options);
	}
	void Keep(const shared_ptr<Login> &login) {
		std::lock_guard<std::mutex> guard(lock);
		logins[login->options.name] = login;
	}
	void CopyLogins(LoginRegistry &from) {
		std::scoped_lock locks(lock, from.lock);
		logins = from.logins;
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

string FormEncode(const vector<std::pair<string, string>> &fields) {
	string out;
	for (auto &field : fields) {
		out += (out.empty() ? "" : "&") + field.first + "=" + QuackapiUrlEncode(field.second);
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

//! The names that the session sets itself.
bool IsReservedClaim(const string &name) {
	for (auto reserved : {"", "sub", "login", "iss", "aud", "exp", "iat", "nbf"}) {
		if (StringUtil::CIEquals(name, reserved)) {
			return true;
		}
	}
	return false;
}

//! CLAIMS as pairs of the provider's name and the session's.
vector<std::pair<string, string>> ClaimNames(const string &claims) {
	vector<std::pair<string, string>> names;
	for (auto &item : StringUtil::Split(claims, ',')) {
		auto claim = QuackapiTrim(item);
		const auto as = StringUtil::Lower(claim).find(" as ");
		if (as == string::npos) {
			names.emplace_back(claim, claim);
		} else {
			names.emplace_back(QuackapiTrim(claim.substr(0, as)), QuackapiTrim(claim.substr(as + 4)));
		}
	}
	return names;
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
string GetSession(DatabaseInstance &db, const QuackapiLoginOptions &options, QuackapiAuth &session) {
	if (!QuackapiState::Get(db).GetAuth(options.session, session)) {
		return "SESSION: auth \"" + options.session + "\" does not exist";
	}
	if (session.kind != QuackapiAuthKind::JWT_HS256 || session.secret.Empty() || session.cookie.empty()) {
		return "SESSION: auth \"" + options.session + "\" must be JWT with a SECRET and a COOKIE";
	}
	return "";
}

string MissingSecret(const QuackapiLoginOptions &options) {
	auto &variable = options.client_secret.variable;
	return variable.empty()
	           ? "the client secret was not saved with the login; set it again with CREATE OR REPLACE LOGIN"
	           : "the environment variable " + variable + " with the client secret is not set or cannot be read";
}

//! Signs the flow cookie. Its key comes from the session's secret but is not that secret, and differs per login, so
//! a flow cookie is never a session, nor good for another login.
QuackapiAuth FlowSigner(const QuackapiLoginOptions &options, const QuackapiAuth &session) {
	QuackapiAuth signer;
	signer.name = options.name;
	signer.kind = QuackapiAuthKind::JWT_HS256;
	signer.secret.value = QuackapiHmacSha256(session.secret.value, "quackapi login flow " + options.name);
	return signer;
}

string CookieHeader(const QuackapiLoginOptions &options, const string &name, const string &value, int64_t max_age) {
	const bool secure = options.Secure() || StringUtil::StartsWith(name, "__");
	return name + "=" + value + "; Path=/; Max-Age=" + std::to_string(max_age) + "; HttpOnly; SameSite=Lax" +
	       (secure ? "; Secure" : "");
}

struct LoginStep {
	bool ok = false;
	//! The person is known, and ALLOW does not name them.
	bool denied = false;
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

//! How long the next call to the provider may take: no longer than what is left of the request.
int64_t TimeLeft(ClientContext &context) {
	context.InterruptCheck();
	const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(QuackapiContextDeadline(context) -
	                                                                        std::chrono::steady_clock::now());
	return MaxValue<int64_t>(1, MinValue<int64_t>(PROVIDER_TIMEOUT_MS, left.count()));
}

//! Runs ALLOW for `claims`, and adds its columns to them. False when there is no row.
bool RunAllow(DatabaseInstance &db, const QuackapiLoginOptions &options, ClientContext *parent,
              unordered_map<string, string> &claims) {
	if (options.allow_sql.empty()) {
		return true;
	}
	const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(PROVIDER_TIMEOUT_MS);
	Connection con(db);
	QuackapiQueryDeadline deadline(con, parent ? MinValue(limit, QuackapiContextDeadline(*parent)) : limit, parent);
	auto prepared = con.Prepare(options.allow_sql);
	if (prepared->HasError()) {
		prepared->GetErrorObject().Throw();
	}
	identifier_map_t<BoundParameterData> values;
	for (auto &parameter : prepared->GetNamedParameterMap()) {
		auto claim = claims.find(parameter.first.GetIdentifierName().substr(strlen("claims_")));
		values.emplace(parameter.first,
		               BoundParameterData(claim == claims.end() ? Value(LogicalType::VARCHAR) : Value(claim->second)));
	}
	auto answer = prepared->Execute(values);
	if (answer->HasError()) {
		answer->GetErrorObject().Throw();
	}
	auto user = answer->Fetch();
	if (!user || user->size() == 0) {
		if (answer->HasError()) {
			answer->GetErrorObject().Throw();
		}
		return false;
	}
	auto next = answer->Fetch();
	if (user->size() > 1 || (next && next->size() > 0)) {
		throw InvalidInputException("ALLOW returned several rows for one user");
	}
	for (idx_t column = 0; column < user->ColumnCount(); column++) {
		const auto name = answer->GetNames()[column].GetIdentifierName();
		if (IsReservedClaim(name)) {
			throw InvalidInputException("ALLOW must not return a column named \"%s\"", name);
		}
		// Names of columns ignore case. What the provider said must not stay beside this under another spelling.
		auto claim = std::find_if(claims.begin(), claims.end(),
		                          [&](const auto &known) { return StringUtil::CIEquals(known.first, name); });
		auto value = user->GetValue(column, 0);
		if (!value.IsNull()) {
			claims[claim == claims.end() ? name : claim->first] = value.ToString();
		} else if (claim != claims.end()) {
			claims.erase(claim);
		}
	}
	return true;
}

//! Send the browser to the provider.
LoginStep Begin(DatabaseInstance &db, Login &login, const string &return_to) {
	auto &options = login.options;
	QuackapiAuth session;
	auto error = GetSession(db, options, session);
	if (!error.empty()) {
		return Failed(error);
	}
	if (options.secret_missing) {
		return Failed(MissingSecret(options));
	}
	auto endpoints = login.Endpoints(db, error);
	if (!endpoints) {
		return Failed("the provider is not available: " + error);
	}
	const auto state = QuackapiRandomToken(), nonce = QuackapiRandomToken(), verifier = QuackapiRandomToken();
	auto flow = QuackapiSignJwt(FlowSigner(options, session),
	                            JsonOfStrings({{"state", state},
	                                           {"nonce", nonce},
	                                           {"verifier", verifier},
	                                           {"return_to", IsLocalPath(return_to) ? return_to : options.return_to}}),
	                            FLOW_SECONDS);
	LoginStep step;
	step.ok = true;
	step.cookies.push_back(CookieHeader(options, options.FlowCookie(), flow, FLOW_SECONDS));
	vector<std::pair<string, string>> query = {{"response_type", "code"},
	                                           {"client_id", options.client_id},
	                                           {"redirect_uri", options.callback},
	                                           {"state", state},
	                                           {"code_challenge", QuackapiBase64UrlEncode(QuackapiSha256(verifier))},
	                                           {"code_challenge_method", "S256"}};
	if (!options.scope.empty()) {
		query.emplace_back("scope", options.scope);
	}
	if (!options.IsOAuth2()) {
		query.emplace_back("nonce", nonce);
	}
	step.location =
	    endpoints->authorization + (endpoints->authorization.find('?') == string::npos ? "?" : "&") + FormEncode(query);
	return step;
}

struct CallbackQuery {
	string code;
	string state;
	string issuer;
	string error;
	string flow_cookie;
};

//! Swap the code for a token: the ID token of OpenID Connect, or the access token. Returns an error, or "".
string Exchange(ClientContext &context, const QuackapiLoginOptions &options, const ProviderEndpoints &endpoints,
                const string &code, const string &verifier, string &token) {
	vector<std::pair<string, string>> fields = {{"grant_type", "authorization_code"},
	                                            {"code", code},
	                                            {"redirect_uri", options.callback},
	                                            {"code_verifier", verifier}};
	unordered_map<string, string> headers {{"Accept", "application/json"}};
	if (options.client_secret.Empty() || endpoints.secret_in_body) {
		fields.emplace_back("client_id", options.client_id);
		if (!options.client_secret.Empty()) {
			fields.emplace_back("client_secret", options.client_secret.value);
		}
	} else {
		// RFC 6749 2.3.1: both halves are urlencoded first.
		headers["Authorization"] = "Basic " + QuackapiBase64Encode(QuackapiUrlEncode(options.client_id) + ":" +
		                                                           QuackapiUrlEncode(options.client_secret.value));
	}
	auto response = QuackapiHttpFetch::Trusted(
	    *context.db, {"POST", endpoints.token, FormEncode(fields), "application/x-www-form-urlencoded", headers},
	    TimeLeft(context), MAX_PROVIDER_BYTES);
	if (!response.request_error.empty()) {
		return "the token request failed: " + response.request_error;
	}
	unordered_map<string, string> answer;
	const bool readable = QuackapiReadJsonObject(response.body, answer);
	if (response.status != HTTPStatusCode::OK_200) {
		return "the provider refused the code: HTTP status " + std::to_string(static_cast<int>(response.status)) +
		       (readable ? " " + answer["error"].substr(0, 100) : string());
	}
	const string name = options.IsOAuth2() ? "access_token" : "id_token";
	token = readable ? answer[name] : string();
	if (token.empty()) {
		// GitHub refuses a code with status 200.
		return answer["error"].empty() ? "the provider sent no " + name
		                               : "the provider refused the code: " + answer["error"].substr(0, 100);
	}
	const auto type = StringUtil::Lower(answer["token_type"]);
	if (options.IsOAuth2() && !type.empty() && type != "bearer") {
		return "the provider's token is not a bearer token";
	}
	return "";
}

//! A member of an object, or with dots of an object inside it, as text. "" when it is not there or is null.
string FindMember(unordered_map<string, string> &object, const string &path) {
	auto member = object.find(path);
	if (member != object.end()) {
		return member->second;
	}
	const auto dot = path.find('.');
	member = object.find(path.substr(0, dot));
	unordered_map<string, string> inner;
	if (dot == string::npos || member == object.end() || !QuackapiReadJsonObject(member->second, inner)) {
		return string();
	}
	return FindMember(inner, path.substr(dot + 1));
}

//! GET with the access token. Returns an error, or "".
string CallApi(ClientContext &context, const string &url, const string &access_token, string &body) {
	// GitHub refuses requests without a User-Agent.
	auto response = QuackapiHttpFetch::Trusted(
	    *context.db,
	    {"GET",
	     url,
	     "",
	     "",
	     {{"Accept", "application/json"}, {"User-Agent", "quackapi"}, {"Authorization", "Bearer " + access_token}}},
	    TimeLeft(context), MAX_PROVIDER_BYTES);
	if (!response.request_error.empty()) {
		return url + ": " + response.request_error;
	}
	if (response.status != HTTPStatusCode::OK_200) {
		return url + ": HTTP status " + std::to_string(static_cast<int>(response.status));
	}
	body = std::move(response.body);
	return "";
}

//! Who the access token was given for, from the provider's API. Returns an error, or "".
string ReadUser(ClientContext &context, const QuackapiLoginOptions &options, const string &access_token,
                unordered_map<string, string> &claims) {
	for (unsigned char c : access_token) {
		if (c <= ' ' || c >= 0x7f) {
			return "the provider's access token cannot go into a header";
		}
	}
	string body;
	auto error = CallApi(context, options.user_url, access_token, body);
	if (!error.empty()) {
		return error;
	}
	unordered_map<string, string> user;
	if (!QuackapiReadJsonObject(body, user)) {
		return options.user_url + ": the response is not a JSON object";
	}
	const auto subject = FindMember(user, options.subject);
	if (subject.empty() || subject[0] == '{' || subject[0] == '[' || subject.size() > 255) {
		return options.user_url + ": it has no \"" + options.subject + "\" that can be the user's ID";
	}
	bool wants_email = false;
	for (auto &name : ClaimNames(options.claims)) {
		wants_email = wants_email || name.first == "email" || name.first == "email_verified";
		auto value = FindMember(user, name.first);
		if (!value.empty()) {
			claims[name.first] = std::move(value);
		}
	}
	claims["sub"] = subject;
	if (options.emails_url.empty() || !wants_email) {
		return "";
	}
	claims.erase("email");
	claims.erase("email_verified");
	error = CallApi(context, options.emails_url, access_token, body);
	if (!error.empty()) {
		return error;
	}
	auto document = QuackapiReadJson(body);
	auto list = document ? yyjson_doc_get_root(document.get()) : nullptr;
	if (!yyjson_is_arr(list)) {
		return options.emails_url + ": the response is not a JSON list";
	}
	size_t index, count;
	yyjson_val *entry;
	yyjson_arr_foreach(list, index, count, entry) {
		if (yyjson_is_true(yyjson_obj_get(entry, "primary")) && yyjson_is_true(yyjson_obj_get(entry, "verified"))) {
			claims["email"] = QuackapiJsonString(yyjson_obj_get(entry, "email"));
			claims["email_verified"] = "true";
		}
	}
	return "";
}

//! Who the ID token is about. Returns an error, or "".
string ReadIdToken(DatabaseInstance &db, const QuackapiLoginOptions &options, const ProviderEndpoints &endpoints,
                   const string &id_token, const string &nonce, unordered_map<string, string> &claims) {
	QuackapiAuth provider;
	provider.name = options.name;
	provider.kind = options.algorithm;
	provider.jwks_url = endpoints.jwks;
	provider.issuer = options.issuer;
	provider.audience = options.client_id;
	provider.leeway_seconds = ID_TOKEN_LEEWAY_SECONDS;
	auto identity = QuackapiVerifyJwt(db, provider, id_token);
	if (identity.status != QuackapiJwtStatus::VALID) {
		return "the ID token: " + identity.reason;
	}
	claims = std::move(identity.claims);
	if (nonce.empty() || !QuackapiConstantTimeEquals(claims["nonce"], nonce)) {
		return "the ID token: the nonce is not the one of this login";
	}
	if (claims.find("azp") != claims.end() && claims["azp"] != options.client_id) {
		return "the ID token: it was issued to another client (azp)";
	}
	return claims["sub"].empty() ? "the ID token: it has no sub" : "";
}

//! The browser is back from the provider: check everything, then start the session.
LoginStep Finish(ClientContext &context, Login &login, const CallbackQuery &query) {
	auto &db = *context.db;
	auto &options = login.options;
	QuackapiAuth session;
	auto error = GetSession(db, options, session);
	if (!error.empty()) {
		return Failed(error);
	}
	if (options.secret_missing) {
		return Failed(MissingSecret(options));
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
	// RFC 9207: an answer from another provider must not have its code sent to this one. An OAuth 2.0 provider has told
	// nobody its issuer, and GitHub sends one now and then; what separates providers there is that each login has a
	// callback address and a signed state of its own.
	if (!options.IsOAuth2() && (!query.issuer.empty() || endpoints->sends_issuer) && query.issuer != options.issuer) {
		return Failed("the answer is from another issuer");
	}
	if (!query.error.empty()) {
		return Failed("the provider answered " + query.error.substr(0, 100));
	}
	if (query.code.empty()) {
		return Failed("the provider sent no code");
	}

	string token;
	error = Exchange(context, options, *endpoints, query.code, flow.claims["verifier"], token);
	if (!error.empty()) {
		return Failed(error);
	}
	unordered_map<string, string> claims;
	error = options.IsOAuth2() ? ReadUser(context, options, token, claims)
	                           : ReadIdToken(db, options, *endpoints, token, flow.claims["nonce"], claims);
	if (!error.empty()) {
		return Failed(error);
	}

	unordered_map<string, string> kept {{"sub", claims["sub"]}, {"login", options.name}};
	for (auto &name : ClaimNames(options.claims)) {
		auto claim = claims.find(name.first);
		if (claim != claims.end()) {
			kept[name.second] = claim->second;
		}
	}
	if (!RunAllow(db, options, &context, kept)) {
		auto step = Failed("ALLOW has no row for the user " + kept["sub"]);
		step.denied = true;
		return step;
	}
	const auto session_token =
	    QuackapiSignJwt(session, JsonOfStrings({kept.begin(), kept.end()}), options.expires_seconds);
	if (session.cookie.size() + 1 + session_token.size() > MAX_COOKIE_BYTES) {
		return Failed("the session does not fit in a cookie (4 KB): name fewer CLAIMS");
	}
	LoginStep step;
	step.ok = true;
	step.location = flow.claims["return_to"];
	step.cookies.push_back(CookieHeader(options, session.cookie, session_token, options.expires_seconds));
	step.cookies.push_back(CookieHeader(options, options.FlowCookie(), "", 0));
	return step;
}

//===--------------------------------------------------------------------===//
// SQL functions behind the two routes
//===--------------------------------------------------------------------===//

LogicalType StepType() {
	child_list_t<LogicalType> children;
	children.emplace_back("ok", LogicalType::BOOLEAN);
	children.emplace_back("denied", LogicalType::BOOLEAN);
	children.emplace_back("location", LogicalType::VARCHAR);
	children.emplace_back("cookies", LogicalType::LIST(LogicalType::VARCHAR));
	return LogicalType::STRUCT(std::move(children));
}

template <class STEP>
void RunStep(DataChunk &args, ExpressionState &state, Vector &result, STEP step_function) {
	auto &context = state.GetContext();
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		auto text = [&](idx_t column) {
			auto value = args.GetValue(column, row);
			return value.IsNull() ? string() : value.GetValue<string>();
		};
		LoginStep step;
		auto login = LoginRegistry::Get(*context.db)->Find(text(0));
		if (login) {
			try {
				step = step_function(context, *login, text);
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
		result.SetValue(
		    row, Value::STRUCT(StepType(), {Value::BOOLEAN(step.ok), Value::BOOLEAN(step.denied), Value(step.location),
		                                    Value::LIST(LogicalType::VARCHAR, std::move(cookies))}));
	}
}

void LoginBeginFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RunStep(args, state, result, [](ClientContext &context, Login &login, const std::function<string(idx_t)> &text) {
		return Begin(*context.db, login, text(1));
	});
}

void LoginFinishFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RunStep(args, state, result, [](ClientContext &context, Login &login, const std::function<string(idx_t)> &text) {
		CallbackQuery query;
		query.code = text(1);
		query.state = text(2);
		query.issuer = text(3);
		query.error = text(4);
		query.flow_cookie = text(5);
		return Finish(context, login, query);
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

vector<QuackapiRoute> LoginRoutes(const QuackapiLoginOptions &options) {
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
	                     options.name +
	                     "', $code, $state, $iss, $error, $flow) AS step) WHERE CASE WHEN step.denied "
	                     "THEN quackapi_error(403, 'This account may not sign in here') IS NULL ELSE step.ok END";
	finish.empty_status = 401;
	finish.empty_body = "{\"detail\":\"Login failed; start again\"}";
	return {begin, finish};
}

//! CREATE [OR REPLACE] LOGIN / DROP LOGIN.
struct LoginStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_login";

	bool drop = false;
	bool or_replace = false;
	QuackapiLoginOptions login;

	string ToString() const {
		return (drop ? "DROP LOGIN " : "CREATE LOGIN ") + login.name;
	}
	string Apply(ClientContext &context);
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

//! The options that say how to reach the provider. Returns an error, or "".
string ReadProvider(unordered_map<string, string> &options, QuackapiLoginOptions &login) {
	auto has = [&](const string &name) {
		return options.find(name) != options.end();
	};
	const vector<string> oauth2 = {"PROVIDER",   "AUTHORIZE_URL", "TOKEN_URL", "USER_URL",
	                               "EMAILS_URL", "SUBJECT",       "SECRET_IN"};
	if (has("ISSUER")) {
		for (auto &name : oauth2) {
			if (has(name)) {
				return name + " is for providers without OpenID Connect, which have no ISSUER";
			}
		}
		login.issuer = options["ISSUER"];
		string error;
		if (!QuackapiProviderUrlAllowed("ISSUER", login.issuer, error)) {
			return error;
		}
		return login.issuer.find_first_of("?#") == string::npos ? "" : "ISSUER must not have a query or a fragment";
	}
	if (has("ALGORITHM")) {
		return "ALGORITHM is for ID tokens, which need an ISSUER";
	}
	login.scope.clear();
	if (has("PROVIDER")) {
		if (!QuackapiSameName(options["PROVIDER"], "github")) {
			return "PROVIDER expects github. Describe others with ISSUER (OpenID Connect), or with AUTHORIZE_URL, "
			       "TOKEN_URL, USER_URL and SUBJECT";
		}
		if (has("SUBJECT")) {
			return "PROVIDER github sets SUBJECT: the number of the account, because names change hands";
		}
		login.authorize_url = "https://github.com/login/oauth/authorize";
		login.token_url = "https://github.com/login/oauth/access_token";
		login.user_url = "https://api.github.com/user";
		login.emails_url = "https://api.github.com/user/emails";
		login.subject = "id";
		login.secret_in_body = true;
		login.scope = "read:user user:email";
		login.claims = "login AS username, name, email, email_verified";
	}
	for (auto &option : {std::make_pair("AUTHORIZE_URL", &login.authorize_url),
	                     std::make_pair("TOKEN_URL", &login.token_url), std::make_pair("USER_URL", &login.user_url),
	                     std::make_pair("EMAILS_URL", &login.emails_url), std::make_pair("SUBJECT", &login.subject)}) {
		const string name = option.first;
		if (has(name)) {
			*option.second = options[name];
		}
		if (option.second->empty() && name != "EMAILS_URL") {
			return "LOGIN requires ISSUER, PROVIDER github, or AUTHORIZE_URL, TOKEN_URL, USER_URL and SUBJECT; "
			       "missing " +
			       name;
		}
		string error;
		if (name != "SUBJECT" && !option.second->empty() &&
		    (!QuackapiProviderUrlAllowed(name, *option.second, error) || option.second->find('#') != string::npos)) {
			return error.empty() ? name + " must not have a fragment" : error;
		}
	}
	if (has("SECRET_IN")) {
		const auto place = StringUtil::Lower(options["SECRET_IN"]);
		if (place != "header" && place != "body") {
			return "SECRET_IN expects header (the default) or body";
		}
		login.secret_in_body = place == "body";
	}
	return "";
}

string ReadLoginOptions(string &rest, QuackapiLoginOptions &login) {
	unordered_map<string, string> options;
	auto error = QuackapiParseOptions(rest, "LOGIN",
	                                  {"ISSUER", "AUTHORIZE_URL", "TOKEN_URL", "USER_URL", "EMAILS_URL", "SUBJECT",
	                                   "CLIENT_ID", "CALLBACK", "SCOPE", "CLAIMS", "RETURN_TO"},
	                                  {"PROVIDER", "SECRET_IN", "SESSION", "ALGORITHM", "EXPIRES"}, options,
	                                  {{"CLIENT_SECRET", &login.client_secret}}, {{"ALLOW", &login.allow_sql}});
	if (!error.empty()) {
		return error;
	}
	error = ReadProvider(options, login);
	if (!error.empty()) {
		return error;
	}
	for (auto name : {"CLIENT_ID", "CALLBACK", "SESSION"}) {
		if (options.find(name) == options.end()) {
			return string("LOGIN requires CLIENT_ID, CALLBACK and SESSION; missing ") + name;
		}
	}
	login.client_id = options["CLIENT_ID"];
	login.callback = options["CALLBACK"];
	login.session = options["SESSION"];
	if (!QuackapiProviderUrlAllowed("CALLBACK", login.callback, error)) {
		return error;
	}
	const auto path_start = login.callback.find('/', login.callback.find("://") + 3);
	login.callback_path = path_start == string::npos ? string() : login.callback.substr(path_start);
	if (!IsPlainRoutePath(login.callback_path) || login.callback_path == login.path) {
		return "CALLBACK expects the full address of a path of its own, such as 'https://app.example/login/callback'";
	}
	if (options.find("SCOPE") != options.end()) {
		login.scope = options["SCOPE"];
		auto scopes = StringUtil::Split(login.scope, ' ');
		if (!login.IsOAuth2() && std::find(scopes.begin(), scopes.end(), "openid") == scopes.end()) {
			return "SCOPE must include openid";
		}
	}
	if (options.find("CLAIMS") != options.end()) {
		login.claims = options["CLAIMS"];
		for (auto &name : ClaimNames(login.claims)) {
			if (IsReservedClaim(name.second)) {
				return "CLAIMS must not name \"" + name.second + "\": the session sets it itself";
			}
			if (name.first.empty()) {
				return "CLAIMS expects '<claim>' or '<claim> AS <name>', separated by commas";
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
//!   CREATE [OR REPLACE] LOGIN <name> AT '<path>' ( <provider>, CLIENT_ID '<id>' [, CLIENT_SECRET <secret>],
//!     CALLBACK '<address>', SESSION <auth> [, ALLOW ( SELECT ... $claims_sub ... )] [, SCOPE '<scopes>']
//!     [, CLAIMS '<a, b AS c>'] [, RETURN_TO '<path>'] [, EXPIRES <seconds>] );
//!     <provider>: ISSUER '<iss>' [, ALGORITHM RS256 | ES256]
//!               | PROVIDER github
//!               | AUTHORIZE_URL '<address>', TOKEN_URL '<address>', USER_URL '<address>', SUBJECT '<member>'
//!                 [, EMAILS_URL '<address>'] [, SECRET_IN header | body]
//!     <secret>: '<text>' | getenv('<NAME>')
//!   DROP LOGIN <name>;
ParserExtensionParseResult LoginDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	LoginStatement statement;
	auto &login = statement.login;
	if (QuackapiConsumePrefix(rest, "DROP LOGIN")) {
		statement.drop = true;
		auto error = QuackapiConsumeLastName(rest, "DROP LOGIN", login.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		return QuackapiStatement<LoginStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiConsumeCreate(rest, "LOGIN", statement.or_replace)) {
		return ParserExtensionParseResult();
	}

	auto error = QuackapiConsumeName(rest, "CREATE LOGIN", login.name);
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	if (!IsLoginName(login.name)) {
		return ParserExtensionParseResult("CREATE LOGIN: a name has letters, digits and _, at most 64");
	}
	if (!QuackapiConsumeKeyword(rest, "AT") || !QuackapiConsumeQuoted(rest, login.path)) {
		return ParserExtensionParseResult("Expected AT '<path>' after the login name");
	}
	if (!IsPlainRoutePath(login.path)) {
		return ParserExtensionParseResult("CREATE LOGIN: AT expects a plain path such as '/login'");
	}
	if (rest.empty() || rest[0] != '(') {
		return ParserExtensionParseResult(
		    "Expected ( ISSUER '<iss>' | PROVIDER github, CLIENT_ID '<id>', ... ) after the path");
	}
	error = ReadLoginOptions(rest, login);
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	if (!rest.empty()) {
		return ParserExtensionParseResult("Unexpected tokens after LOGIN options");
	}
	return QuackapiStatement<LoginStatement>::Parsed(std::move(statement));
}

//! A misspelled claim would be NULL for everyone, and a changed one could let everyone in.
void CheckAllow(DatabaseInstance &db, const QuackapiLoginOptions &login) {
	if (login.allow_sql.empty()) {
		return;
	}
	QuackapiCheckConnection check(db);
	auto prepared = (*check).Prepare(login.allow_sql);
	if (prepared->HasError()) {
		throw InvalidInputException("Invalid ALLOW query of login \"%s\": %s", login.name, prepared->GetError());
	}
	if (prepared->GetStatementType() != StatementType::SELECT_STATEMENT || prepared->GetParameterCount() == 0) {
		throw InvalidInputException("ALLOW expects one SELECT that finds the user, by $claims_sub for example");
	}
	vector<string> known = {"claims_sub", "claims_login"};
	for (auto &name : ClaimNames(login.claims)) {
		known.push_back("claims_" + name.second);
	}
	for (auto &parameter : prepared->GetNamedParameterMap()) {
		const auto name = parameter.first.GetIdentifierName();
		if (std::find(known.begin(), known.end(), name) == known.end()) {
			throw InvalidInputException("ALLOW knows no $%s. It can use $%s", name, StringUtil::Join(known, ", $"));
		}
	}
	for (auto &column : prepared->GetNames()) {
		if (IsReservedClaim(column.GetIdentifierName())) {
			throw InvalidInputException("ALLOW must not return a column named \"%s\": the session sets that claim",
			                            column.GetIdentifierName());
		}
	}
}

string LoginStatement::Apply(ClientContext &context) {
	auto &db = *context.db;
	auto &state = QuackapiState::Get(db);
	auto registry = LoginRegistry::Get(db);
	auto existing = registry->Find(login.name);
	if (drop) {
		if (!existing) {
			throw InvalidInputException("Login \"%s\" does not exist", login.name);
		}
		registry->Drop(existing->options.name);
		for (auto &route : LoginRoutes(existing->options)) {
			state.DropRoute(route.name);
		}
		return "Dropped login " + login.name;
	}
	or_replace = QuackapiMayReplace(typeid(QuackapiLoginOptions), login.name, existing != nullptr, or_replace);
	if (existing && !or_replace) {
		throw InvalidInputException("Login \"%s\" already exists — use CREATE OR REPLACE LOGIN", login.name);
	}
	if (existing) {
		login.name = existing->options.name;
	}
	QuackapiAuth session;
	auto error = GetSession(db, login, session);
	if (!error.empty()) {
		throw InvalidInputException(error);
	}
	CheckAllow(db, login);
	login.client_secret.Read(db);
	// Refuses a name or path that another route has, so the login is only registered once its routes are.
	state.AddRoutes(LoginRoutes(login), or_replace);
	registry->Set(login);
	return StringUtil::Format("Login %s: GET %s, GET %s", login.name, login.path, login.callback_path);
}

} // namespace

bool QuackapiLoginAllows(DatabaseInstance &db, const QuackapiLoginOptions &login,
                         unordered_map<string, string> &claims) {
	return RunAllow(db, login, nullptr, claims);
}

bool QuackapiGetLogin(DatabaseInstance &db, const string &name, QuackapiLoginOptions &login) {
	auto found = LoginRegistry::Get(db)->Find(name);
	if (found) {
		login = found->options;
	}
	return found != nullptr;
}

vector<QuackapiLoginOptions> QuackapiSnapshotLogins(DatabaseInstance &db) {
	vector<QuackapiLoginOptions> logins;
	for (auto &login : LoginRegistry::Get(db)->All()) {
		logins.push_back(login->options);
	}
	return logins;
}

void QuackapiRestoreLogin(DatabaseInstance &db, const QuackapiLoginOptions &options) {
	LoginRegistry::Get(db)->Set(options);
}

shared_ptr<ObjectCacheEntry> QuackapiCopyLogins(DatabaseInstance &db) {
	auto copy = make_shared_ptr<LoginRegistry>();
	copy->CopyLogins(*LoginRegistry::Get(db));
	return copy;
}

void QuackapiPutLogins(DatabaseInstance &db, ObjectCacheEntry &copy, const std::set<string> &unchanged) {
	auto &from = static_cast<LoginRegistry &>(copy);
	auto live = LoginRegistry::Get(db);
	for (auto &login : live->All()) {
		// It knows the provider's keys, and its last error.
		if (unchanged.count(StringUtil::Lower(login->options.name)) > 0) {
			from.Keep(login);
		}
	}
	live->CopyLogins(from);
}

bool QuackapiForgetLogin(DatabaseInstance &db, const string &name) {
	return LoginRegistry::Get(db)->Drop(name);
}

ParserExtension LoginDdlParserExtension() {
	return QuackapiStatement<LoginStatement>::Extension<LoginDdlParse>();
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
	// Never the client secret.
	QuackapiRegister(loader, QuackapiListing<shared_ptr<Login>>::Function(
	                             "quackapi_logins", {},
	                             {{"name", text},
	                              {"path", text},
	                              {"issuer", text},
	                              {"client_id", text},
	                              {"callback", text},
	                              {"session", text},
	                              {"last_error", text},
	                              {"user_url", text},
	                              {"allow", text}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             return LoginRegistry::Get(*context.db)->All();
	                             },
	                             [](const shared_ptr<Login> &login) -> vector<Value> {
		                             auto &options = login->options;
		                             auto error = login->LastError();
		                             return {Value(options.name),
		                                     Value(options.path),
		                                     QuackapiTextOrNull(options.issuer),
		                                     Value(options.client_id),
		                                     Value(options.callback),
		                                     Value(options.session),
		                                     QuackapiTextOrNull(error),
		                                     QuackapiTextOrNull(options.user_url),
		                                     QuackapiTextOrNull(options.allow_sql)};
	                             }));
}

} // namespace duckdb
