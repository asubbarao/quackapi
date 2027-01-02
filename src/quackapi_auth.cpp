#include "quackapi_auth.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/prepared_statement.hpp"

// Bundled mbedtls — same target httpfs/parquet link as duckdb_mbedtls.
#include "mbedtls/base64.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

#include <algorithm>
#include <cstring>
#include <random>
#include "quackapi_jwt.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_oauth.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"
#include "quackapi_webhook.hpp"

#include "yyjson.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

//===--------------------------------------------------------------------===//
// Crypto helpers. DuckDB-bundled mbedtls (same as httpfs/parquet), so auth
// needs no other extension. Tokens are verified and signed in quackapi_jwt.cpp.
//===--------------------------------------------------------------------===//

string QuackapiSha256(const string &data) {
	string out;
	out.resize(32);
	mbedtls_sha256_context ctx;
	mbedtls_sha256_init(&ctx);
	if (mbedtls_sha256_starts(&ctx, 0) != 0 ||
	    mbedtls_sha256_update(&ctx, reinterpret_cast<const unsigned char *>(data.data()), data.size()) != 0 ||
	    mbedtls_sha256_finish(&ctx, reinterpret_cast<unsigned char *>(&out[0])) != 0) {
		mbedtls_sha256_free(&ctx);
		throw InternalException("quackapi: SHA-256 failed");
	}
	mbedtls_sha256_free(&ctx);
	return out;
}

string QuackapiHmacSha256(const string &key, const string &data) {
	string out;
	out.resize(32);
	const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
	if (!md) {
		throw InternalException("quackapi: HMAC-SHA256 md info unavailable");
	}
	mbedtls_md_context_t ctx;
	mbedtls_md_init(&ctx);
	if (mbedtls_md_setup(&ctx, md, 1) != 0 ||
	    mbedtls_md_hmac_starts(&ctx, reinterpret_cast<const unsigned char *>(key.data()), key.size()) != 0 ||
	    mbedtls_md_hmac_update(&ctx, reinterpret_cast<const unsigned char *>(data.data()), data.size()) != 0 ||
	    mbedtls_md_hmac_finish(&ctx, reinterpret_cast<unsigned char *>(&out[0])) != 0) {
		mbedtls_md_free(&ctx);
		throw InternalException("quackapi: HMAC-SHA256 failed");
	}
	mbedtls_md_free(&ctx);
	return out;
}

bool QuackapiConstantTimeEquals(const string &a, const string &b) {
	if (a.size() != b.size()) {
		return false;
	}
	if (a.empty()) {
		return true;
	}
	return mbedtls_ct_memcmp(a.data(), b.data(), a.size()) == 0;
}

string QuackapiBase64Encode(const string &data) {
	size_t olen = 0;
	mbedtls_base64_encode(nullptr, 0, &olen, reinterpret_cast<const unsigned char *>(data.data()), data.size());
	string std_b64;
	std_b64.resize(olen);
	if (mbedtls_base64_encode(reinterpret_cast<unsigned char *>(&std_b64[0]), std_b64.size(), &olen,
	                          reinterpret_cast<const unsigned char *>(data.data()), data.size()) != 0) {
		throw InternalException("quackapi: base64 encode failed");
	}
	std_b64.resize(olen);
	return std_b64;
}

string QuackapiBase64UrlEncode(const string &data) {
	const auto std_b64 = QuackapiBase64Encode(data);
	// Standard base64 → base64url: +/ → -_, strip padding.
	string out;
	out.reserve(std_b64.size());
	for (char c : std_b64) {
		if (c == '+') {
			out += '-';
		} else if (c == '/') {
			out += '_';
		} else if (c == '=') {
			// drop padding
		} else {
			out += c;
		}
	}
	return out;
}

bool QuackapiBase64UrlDecode(const string &input, string &out) {
	// base64url → standard base64
	string std_b64;
	std_b64.reserve(input.size() + 4);
	for (char c : input) {
		if (c == '-') {
			std_b64 += '+';
		} else if (c == '_') {
			std_b64 += '/';
		} else {
			std_b64 += c;
		}
	}
	while (std_b64.size() % 4 != 0) {
		std_b64 += '=';
	}
	size_t olen = 0;
	int rc = mbedtls_base64_decode(nullptr, 0, &olen, reinterpret_cast<const unsigned char *>(std_b64.data()),
	                               std_b64.size());
	// First call returns BUFFER_TOO_SMALL with the needed size when dst is null —
	// or 0 with olen for empty. Accept either path that yields a size.
	if (rc != 0 && rc != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL) {
		return false;
	}
	out.resize(olen);
	if (olen == 0) {
		return true;
	}
	if (mbedtls_base64_decode(reinterpret_cast<unsigned char *>(&out[0]), out.size(), &olen,
	                          reinterpret_cast<const unsigned char *>(std_b64.data()), std_b64.size()) != 0) {
		out.clear();
		return false;
	}
	out.resize(olen);
	return true;
}

string QuackapiRandomToken() {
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

string QuackapiUrlEncode(const string &text) {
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

string QuackapiCookieValue(const string &cookie_header, const string &name) {
	for (auto &pair : StringUtil::Split(cookie_header, ';')) {
		auto equals = pair.find('=');
		if (equals == string::npos || QuackapiTrim(pair.substr(0, equals)) != name) {
			continue;
		}
		auto value = QuackapiTrim(pair.substr(equals + 1));
		if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
			value = value.substr(1, value.size() - 2);
		}
		return value;
	}
	return "";
}

namespace {

string DetailJson(const string &detail) {
	// FastAPI-shaped simple string detail (not the 422 array form).
	return "{\"detail\":\"" + QuackapiJsonEscape(detail) + "\"}";
}

QuackapiAuthResult Fail401(const string &detail, const string &www_auth = "") {
	QuackapiAuthResult r;
	r.ok = false;
	r.status = 401;
	r.body = DetailJson(detail);
	r.www_authenticate = www_auth;
	return r;
}

//! Fail-closed for a REQUIRE clause that names an auth scheme not present in
//! the registry (missing entirely, or present under a different case). This
//! is client-reachable via any route's REQUIRE — it must never surface as a
//! 500 with the scheme name / internal registry state in the body (fuzz
//! catalog P1 "missing/wrong-case REQUIRE auth scheme"). Every unauthenticated
//! request is rejected exactly as if credentials were absent; the scheme name
//! is deliberately omitted so the response looks identical to an ordinary
//! auth failure rather than advertising server misconfiguration.
QuackapiAuthResult FailClosedUnconfiguredScheme() {
	return Fail401("Not authenticated");
}

bool ExtractBearer(const string &authorization, string &token) {
	// "Bearer <token>" — case-insensitive scheme.
	if (authorization.size() < 7) {
		return false;
	}
	auto scheme = StringUtil::Lower(authorization.substr(0, 6));
	if (scheme != "bearer" || !StringUtil::CharacterIsSpace(authorization[6])) {
		return false;
	}
	idx_t i = 6;
	while (i < authorization.size() && StringUtil::CharacterIsSpace(authorization[i])) {
		i++;
	}
	if (i >= authorization.size()) {
		return false;
	}
	token = authorization.substr(i);
	return !token.empty();
}

//! "user:password" from "Basic <base64>", or "".
string ExtractBasic(const string &authorization) {
	string decoded;
	if (authorization.size() < 7 || StringUtil::Lower(authorization.substr(0, 6)) != "basic " ||
	    !QuackapiBase64UrlDecode(QuackapiTrim(authorization.substr(6)), decoded) || !QuackapiIsValidUtf8(decoded) ||
	    decoded.find(':') == string::npos) {
		return "";
	}
	return decoded;
}

string HeaderGet(const case_insensitive_map_t<string> &headers, const string &name) {
	auto it = headers.find(name);
	if (it == headers.end()) {
		return "";
	}
	return it->second;
}

} // namespace

//===--------------------------------------------------------------------===//
// Policy engine (CREATE AUTH) — shared by SQL surface + REST
//===--------------------------------------------------------------------===//

const char *QuackapiAuthKindName(QuackapiAuthKind kind) {
	switch (kind) {
	case QuackapiAuthKind::API_KEY:
		return "API_KEY";
	case QuackapiAuthKind::JWT_HS256:
		return "JWT_HS256";
	case QuackapiAuthKind::JWT_RS256:
		return "JWT_RS256";
	case QuackapiAuthKind::JWT_ES256:
		return "JWT_ES256";
	case QuackapiAuthKind::HMAC:
		return "HMAC";
	case QuackapiAuthKind::BASIC:
		return "BASIC";
	case QuackapiAuthKind::OAUTH_SERVER:
		return "OAUTH_SERVER";
	}
	return "UNKNOWN";
}

string ExtractAuthString(const QuackapiAuth &auth, const case_insensitive_map_t<string> &headers,
                         const QuackapiQueryLookup &query, bool *from_cookie) {
	if (from_cookie) {
		*from_cookie = false;
	}
	string authorization = HeaderGet(headers, "Authorization");
	string token;
	if (auth.kind == QuackapiAuthKind::BASIC) {
		return ExtractBasic(authorization);
	}
	if (auth.kind == QuackapiAuthKind::API_KEY) {
		token = HeaderGet(headers, auth.header);
		if (!token.empty()) {
			return token;
		}
		const auto parameter = auth.query_param.empty() ? string() : query(auth.query_param);
		if (!parameter.empty() && !ExtractBearer(authorization, token)) {
			return parameter;
		}
	}
	// A request that sends a bearer token is judged by it, not rescued by a cookie.
	if (ExtractBearer(authorization, token) || auth.cookie.empty()) {
		return token;
	}
	token = QuackapiCookieValue(HeaderGet(headers, "Cookie"), auth.cookie);
	if (from_cookie) {
		*from_cookie = !token.empty();
	}
	return token;
}

//! Encode claims map as JSON (control-safe QuackapiJsonEscape).
static string ClaimsToJson(const unordered_map<string, string> &claims) {
	string out = "{";
	bool first = true;
	for (auto &kv : claims) {
		if (!first) {
			out += ",";
		}
		first = false;
		out += "\"" + QuackapiJsonEscape(kv.first) + "\":\"" + QuackapiJsonEscape(kv.second) + "\"";
	}
	out += "}";
	return out;
}

bool QuackapiFindUser(DatabaseInstance &db, const QuackapiAuth &auth, const string &username, string &hash,
                      unordered_map<string, string> &claims) {
	Connection con(db);
	auto prepared = con.Prepare(auth.users_sql);
	if (prepared->HasError()) {
		prepared->GetErrorObject().Throw();
	}
	identifier_map_t<BoundParameterData> values;
	values.emplace(Identifier("username"), BoundParameterData(Value(username)));
	auto answer = prepared->Execute(values);
	if (answer->HasError()) {
		answer->GetErrorObject().Throw();
	}
	auto user = answer->Fetch();
	if (!user || user->size() == 0) {
		return false;
	}
	auto next = answer->Fetch();
	if (user->size() > 1 || (next && next->size() > 0)) {
		throw InvalidInputException("the query returned several users of that name");
	}
	auto stored = user->GetValue(0, 0);
	hash = stored.IsNull() ? string() : stored.ToString();
	claims["sub"] = username;
	for (idx_t column = 1; column < user->ColumnCount(); column++) {
		auto value = user->GetValue(column, 0);
		if (!value.IsNull()) {
			claims[answer->GetNames()[column].GetIdentifierName()] = value.ToString();
		}
	}
	return true;
}

//! Checks "user:password" against the hash that the scheme's query returns for the user.
static QuackapiAuthResult VerifyPasswordScheme(DatabaseInstance &db, const QuackapiAuth &auth,
                                               const string &auth_string) {
	// Sent for a refused password too: it makes a browser ask again.
	const auto challenge = "Basic realm=\"" + StringUtil::Replace(auth.name, "\"", "") + "\", charset=\"UTF-8\"";
	if (auth_string.empty()) {
		return Fail401("Not authenticated", challenge);
	}
	const auto colon = auth_string.find(':');
	const auto username = auth_string.substr(0, colon);
	const auto password = colon == string::npos ? string() : auth_string.substr(colon + 1);
	QuackapiAuthResult result;
	string hash;
	try {
		QuackapiFindUser(db, auth, username, hash, result.claims);
		result.ok = QuackapiState::Get(db).passwords.Check(password, hash);
	} catch (std::exception &ex) {
		auto failed = Fail401("");
		failed.status = 503;
		failed.body = DetailJson("Authentication is temporarily unavailable");
		failed.reason = ErrorData(ex).RawMessage();
		return failed;
	}
	if (!result.ok) {
		return Fail401("Invalid authentication credentials", challenge);
	}
	result.status = 200;
	return result;
}

//! `accepted`, in the database that its claim names under a scheme with a TENANT_CLAIM. Refused when there is
//! none.
static QuackapiAuthResult ChooseTenant(DatabaseInstance &db, const QuackapiAuth &auth, QuackapiAuthResult accepted) {
	if (auth.tenant_claim.empty()) {
		return accepted;
	}
	auto claim = accepted.claims.find(auth.tenant_claim);
	accepted.tenant_database =
	    claim == accepted.claims.end() ? string() : QuackapiFindTenantDatabase(db, claim->second);
	if (!accepted.tenant_database.empty()) {
		return accepted;
	}
	QuackapiAuthResult refused;
	refused.status = 403;
	refused.body = DetailJson("No database for this account");
	refused.reason = "claim \"" + auth.tenant_claim + "\" does not name an attached tenant database";
	return refused;
}

static QuackapiAuthResult VerifyAuthScheme(DatabaseInstance &db, const QuackapiAuth &auth, const string &auth_string) {
	if (auth.kind == QuackapiAuthKind::BASIC) {
		return VerifyPasswordScheme(db, auth, auth_string);
	}
	if (auth.kind == QuackapiAuthKind::API_KEY) {
		if (auth_string.empty()) {
			return Fail401("Not authenticated", "ApiKey");
		}
		auto match = QuackapiState::Get(db).ApiKeys().Find(auth.name, QuackapiSha256(auth_string),
		                                                   Timestamp::GetCurrentTimestamp().value);
		if (match.status != QuackapiApiKeyMatch::Status::VALID) {
			// The client does not learn that a key was once good.
			auto failed = Fail401("Invalid authentication credentials");
			if (match.status == QuackapiApiKeyMatch::Status::EXPIRED) {
				failed.reason = "the API key has expired";
			} else if (match.status == QuackapiApiKeyMatch::Status::REVOKED) {
				failed.reason = "the API key was revoked";
			}
			return failed;
		}
		QuackapiAuthResult ok;
		ok.ok = true;
		ok.status = 200;
		ok.claims["sub"] = std::move(match.subject);
		ok.claims["key_id"] = std::move(match.id);
		if (!match.scopes.empty()) {
			ok.claims["scope"] = std::move(match.scopes);
		}
		ok.api_key = std::move(match.meter);
		return ChooseTenant(db, auth, std::move(ok));
	}

	if (auth.NeedsSecret()) {
		return FailClosedUnconfiguredScheme();
	}
	if (auth.kind == QuackapiAuthKind::HMAC) {
		auto refused = Fail401("Not authenticated");
		refused.reason = "an HMAC scheme checks the signature of a request body, not a credential";
		return refused;
	}
	if (auth_string.empty()) {
		return Fail401("Not authenticated", "Bearer");
	}
	auto token = auth.kind == QuackapiAuthKind::OAUTH_SERVER ? QuackapiVerifyOAuthToken(db, auth, auth_string)
	                                                         : QuackapiVerifyJwt(db, auth, auth_string);
	if (token.status != QuackapiJwtStatus::VALID) {
		// The client learns only that it was refused; `reason` is for quackapi_verify_auth.
		auto failed = Fail401("Invalid authentication credentials");
		if (token.status == QuackapiJwtStatus::KEYS_UNAVAILABLE) {
			failed.status = 503;
			failed.body = DetailJson("Authentication is temporarily unavailable");
		}
		failed.reason = token.reason;
		return failed;
	}
	QuackapiAuthResult ok;
	ok.ok = true;
	ok.status = 200;
	ok.claims = std::move(token.claims);
	ok.expires_at = token.expires_at;
	return ChooseTenant(db, auth, std::move(ok));
}

QuackapiAuthResult VerifyAuthScheme(DatabaseInstance &db, const string &scheme_name, const string &auth_string) {
	QuackapiAuth auth;
	if (!QuackapiState::Get(db).GetAuth(scheme_name, auth)) {
		return FailClosedUnconfiguredScheme();
	}
	return VerifyAuthScheme(db, auth, auth_string);
}

//===--------------------------------------------------------------------===//
// CheckAuth — shared native verifier for REST and the SQL bridge
//===--------------------------------------------------------------------===//

QuackapiAuthResult CheckAuth(DatabaseInstance &db, const string &require_auth,
                             const case_insensitive_map_t<string> &headers, const QuackapiQueryLookup &query,
                             bool optional, const string *body) {
	QuackapiAuthResult nobody;
	nobody.ok = true;
	nobody.anonymous = true;
	if (require_auth.empty()) {
		return nobody;
	}

	QuackapiAuth auth;
	if (!QuackapiState::Get(db).GetAuth(require_auth, auth)) {
		return FailClosedUnconfiguredScheme();
	}

	if (auth.kind == QuackapiAuthKind::HMAC && body) {
		return QuackapiVerifySignature(auth, headers, *body);
	}
	// Without a claim there is no tenant's database to work in.
	optional = optional && auth.tenant_claim.empty();
	bool from_cookie = false;
	string auth_string = ExtractAuthString(auth, headers, query, &from_cookie);
	// "Authorization: Basic garbage" is a credential, and a refused one.
	const bool sent_none =
	    auth_string.empty() && (auth.kind == QuackapiAuthKind::API_KEY || HeaderGet(headers, "Authorization").empty());
	if (optional && sent_none) {
		return nobody;
	}

	auto result = VerifyAuthScheme(db, auth, auth_string);
	if (optional && from_cookie && result.status == 401) {
		return nobody;
	}
	result.from_cookie = from_cookie;
	result.from_password = auth.kind == QuackapiAuthKind::BASIC;
	return result;
}

QuackapiAuthResult QuackapiAcceptRecordedClaims(DatabaseInstance &db, const string &require_auth,
                                                const unordered_map<string, string> &claims) {
	QuackapiAuthResult accepted;
	accepted.ok = true;
	accepted.status = 200;
	accepted.claims = claims;
	QuackapiAuth auth;
	QuackapiState::Get(db).GetAuth(require_auth, auth);
	return ChooseTenant(db, auth, std::move(accepted));
}

bool QuackapiAuthSignsBody(DatabaseInstance &db, const string &require_auth) {
	QuackapiAuth auth;
	return !require_auth.empty() && QuackapiState::Get(db).GetAuth(require_auth, auth) &&
	       auth.kind == QuackapiAuthKind::HMAC;
}

bool QuackapiAuthHasTenants(DatabaseInstance &db, const string &require_auth) {
	QuackapiAuth auth;
	return !require_auth.empty() && QuackapiState::Get(db).GetAuth(require_auth, auth) && !auth.tenant_claim.empty();
}

void QuackapiEnterExampleTenant(Connection &connection, const string &require_auth) {
	auto &db = *connection.context->db;
	if (!QuackapiAuthHasTenants(db, require_auth)) {
		return;
	}
	auto example = QuackapiExampleTenantDatabase(db);
	if (example.empty()) {
		throw InvalidInputException("Auth \"%s\" has a TENANT_CLAIM, so the handler is checked against a tenant's "
		                            "database, and none is attached: ATTACH '<file>' AS tenant_<claim value> first",
		                            require_auth);
	}
	QuackapiEnterTenant(connection, example);
}

//===--------------------------------------------------------------------===//
// Scopes and quotas
//===--------------------------------------------------------------------===//

string QuackapiGrantedScopes(const unordered_map<string, string> &claims) {
	string granted;
	for (auto name : {"scope", "scp", "permissions"}) {
		auto claim = claims.find(name);
		if (claim == claims.end() || claim->second.empty() || claim->second[0] == '{') {
			continue;
		}
		auto &text = claim->second;
		if (text[0] != '[') {
			granted += text + " ";
			continue;
		}
		std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> document(yyjson_read(text.data(), text.size(), 0),
		                                                                 yyjson_doc_free);
		size_t index, count;
		yyjson_val *element;
		yyjson_arr_foreach(yyjson_doc_get_root(document.get()), index, count, element) {
			if (yyjson_is_str(element)) {
				granted += string(yyjson_get_str(element), yyjson_get_len(element)) + " ";
			}
		}
	}
	return granted;
}

bool QuackapiAuthorize(QuackapiAuthResult &auth, const string &require_scope, const string &route) {
	if (!auth.ok) {
		return false;
	}
	const auto now = auth.api_key ? Timestamp::GetCurrentTimestamp().value : 0;
	if (!require_scope.empty() && !QuackapiScopesInclude(QuackapiGrantedScopes(auth.claims), require_scope)) {
		if (auth.api_key) {
			QuackapiApiKeys::CountRefused(*auth.api_key, route, now);
		}
		auth.ok = false;
		auth.status = 403;
		auth.body = DetailJson("Not enough permissions");
		auth.www_authenticate = "Bearer scope=\"" + require_scope + "\"";
		return false;
	}
	if (auth.api_key && !QuackapiApiKeys::Charge(*auth.api_key, route, now, auth.retry_after)) {
		auth.ok = false;
		auth.status = 429;
		auth.body = DetailJson("API key quota exceeded");
		return false;
	}
	return true;
}

//===--------------------------------------------------------------------===//
// REST auth SQL verifier
//===--------------------------------------------------------------------===//

namespace {

LogicalType VerifyAuthReturnType() {
	child_list_t<LogicalType> children;
	children.emplace_back("ok", LogicalType::BOOLEAN);
	children.emplace_back("status", LogicalType::INTEGER);
	children.emplace_back("body", LogicalType::VARCHAR);
	children.emplace_back("www_authenticate", LogicalType::VARCHAR);
	children.emplace_back("claims_json", LogicalType::VARCHAR);
	children.emplace_back("reason", LogicalType::VARCHAR);
	return LogicalType::STRUCT(std::move(children));
}

void QuackapiVerifyAuthFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = *state.GetContext().db;
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		auto scheme = args.GetValue(0, row);
		auto auth_string = args.GetValue(1, row);
		string scheme_s = scheme.IsNull() ? string() : scheme.GetValue<string>();
		string auth_s = auth_string.IsNull() ? string() : auth_string.GetValue<string>();
		auto auth_result = VerifyAuthScheme(db, scheme_s, auth_s);
		vector<Value> fields;
		fields.emplace_back(Value::BOOLEAN(auth_result.ok));
		fields.emplace_back(Value::INTEGER(auth_result.status));
		fields.emplace_back(Value(auth_result.body));
		fields.emplace_back(Value(auth_result.www_authenticate));
		fields.emplace_back(Value(auth_result.ok ? ClaimsToJson(auth_result.claims) : string("{}")));
		fields.emplace_back(auth_result.reason.empty() ? Value(LogicalType::VARCHAR) : Value(auth_result.reason));
		result.SetValue(row, Value::STRUCT(VerifyAuthReturnType(), std::move(fields)));
	}
}

//! quackapi_sign_token(scheme, claims, expires_in_seconds) -> VARCHAR
void QuackapiSignTokenFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = *state.GetContext().db;
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		auto scheme = args.GetValue(0, row);
		auto claims = args.GetValue(1, row);
		auto expires_in = args.GetValue(2, row);
		if (scheme.IsNull() || claims.IsNull() || expires_in.IsNull()) {
			result.SetValue(row, Value(LogicalType::VARCHAR));
			continue;
		}
		QuackapiAuth auth;
		if (!QuackapiState::Get(db).GetAuth(scheme.GetValue<string>(), auth)) {
			throw InvalidInputException("quackapi_sign_token: auth \"%s\" does not exist", scheme.GetValue<string>());
		}
		result.SetValue(row, Value(QuackapiSignJwt(auth, claims.GetValue<string>(), expires_in.GetValue<int64_t>())));
	}
}

} // namespace

void RegisterQuackapiVerifyAuthFunction(ExtensionLoader &loader) {
	ScalarFunction verify("quackapi_verify_auth", {LogicalType::VARCHAR, LogicalType::VARCHAR}, VerifyAuthReturnType(),
	                      QuackapiVerifyAuthFunction);
	verify.SetVolatile();
	RegisterFallible(loader, verify);

	ScalarFunction sign("quackapi_sign_token", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT},
	                    LogicalType::VARCHAR, QuackapiSignTokenFunction);
	sign.SetVolatile();
	RegisterFallible(loader, sign);
}

string QuackapiParseOptions(string &rest, const string &noun, const vector<string> &quoted, const vector<string> &bare,
                            unordered_map<string, string> &options,
                            const unordered_map<string, QuackapiSecret *> &secrets,
                            const unordered_map<string, string *> &queries) {
	auto listed = [](const vector<string> &names, const string &name) {
		return std::find(names.begin(), names.end(), name) != names.end();
	};
	idx_t pos = 1;
	auto skip = [&](bool commas) {
		while (pos < rest.size() && (StringUtil::CharacterIsSpace(rest[pos]) || (commas && rest[pos] == ','))) {
			pos++;
		}
	};
	for (skip(true); pos < rest.size() && rest[pos] != ')'; skip(true)) {
		const auto name_start = pos;
		while (pos < rest.size() && (StringUtil::CharacterIsAlpha(rest[pos]) || rest[pos] == '_')) {
			pos++;
		}
		const auto name = StringUtil::Upper(rest.substr(name_start, pos - name_start));
		const auto secret = secrets.find(name);
		const auto query = queries.find(name);
		if (secret != secrets.end() || query != queries.end()) {
			rest = QuackapiTrim(rest.substr(pos));
			pos = 0;
			if (query != queries.end()) {
				if (!QuackapiConsumeParens(rest, *query->second) || query->second->empty()) {
					return name + " expects ( SELECT ... )";
				}
			} else {
				auto error = QuackapiConsumeSecret(rest, name, *secret->second);
				if (!error.empty()) {
					return error;
				}
			}
			if (!options.emplace(name, string()).second) {
				return name + " specified more than once";
			}
			continue;
		}
		const bool is_quoted = listed(quoted, name);
		if (!is_quoted && !listed(bare, name)) {
			vector<string> known;
			for (auto &entry : secrets) {
				known.push_back(entry.first);
			}
			std::sort(known.begin(), known.end());
			known.insert(known.end(), quoted.begin(), quoted.end());
			known.insert(known.end(), bare.begin(), bare.end());
			for (auto &entry : queries) {
				known.push_back(entry.first);
			}
			return noun + " has no option " + rest.substr(name_start, QuackapiTokenLength(rest.substr(name_start))) +
			       "; it has " + QuackapiJoinNames(known);
		}
		skip(false);
		string value;
		if (is_quoted) {
			if (pos >= rest.size() || !QuackapiReadQuoted(rest, pos, value, pos)) {
				return name + " expects a quoted string";
			}
		} else if (pos < rest.size() && !QuackapiReadQuoted(rest, pos, value, pos)) {
			// A sign is a token of its own, with a space after it.
			while (pos < rest.size() && (rest[pos] == '-' || rest[pos] == '+')) {
				value += rest[pos++];
				skip(false);
			}
			const auto value_start = pos;
			while (pos < rest.size() && (StringUtil::CharacterIsAlphaNumeric(rest[pos]) || rest[pos] == '_')) {
				pos++;
			}
			value += rest.substr(value_start, pos - value_start);
		}
		if (value.empty()) {
			return name + " must not be empty";
		}
		if (!options.emplace(name, value).second) {
			return name + " specified more than once";
		}
	}
	if (pos >= rest.size()) {
		return "Unterminated " + noun + " options";
	}
	rest = QuackapiTrim(rest.substr(pos + 1));
	return "";
}

bool QuackapiReadSeconds(const unordered_map<string, string> &options, const string &name, int64_t min, int64_t max,
                         int64_t &out) {
	auto option = options.find(name);
	if (option == options.end()) {
		return true;
	}
	auto &text = option->second;
	if (text.size() > 8 || text.find_first_not_of("0123456789") != string::npos) {
		return false;
	}
	out = std::stoll(text);
	return out >= min && out <= max;
}

//===--------------------------------------------------------------------===//
// CREATE AUTH / DROP AUTH parser extension
//===--------------------------------------------------------------------===//

namespace {

//! CREATE [OR REPLACE] AUTH / DROP AUTH. The secret stays inside the statement: quackapi_auths() and HTTP responses
//! never show it.
struct AuthStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_auth";

	bool drop = false;
	bool or_replace = false;
	QuackapiAuth auth;

	string ToString() const {
		return (drop ? "DROP AUTH " : "CREATE AUTH ") + auth.name;
	}
	string Apply(ClientContext &context);
};

//! API_KEY [ ( HEADER '<name>' | QUERY '<name>' | COOKIE '<name>' | TENANT_CLAIM 'sub' [, ...] ) ]
string ParseApiKey(string &rest, QuackapiAuth &auth) {
	auth.kind = QuackapiAuthKind::API_KEY;
	if (!rest.empty() && rest[0] == '(') {
		unordered_map<string, string> options;
		auto error = QuackapiParseOptions(rest, "API_KEY", {"HEADER", "QUERY", "COOKIE", "TENANT_CLAIM"}, {}, options);
		if (!error.empty()) {
			return error;
		}
		auth.tenant_claim = options["TENANT_CLAIM"];
		if (!auth.tenant_claim.empty() && auth.tenant_claim != "sub") {
			return "TENANT_CLAIM of API_KEY must be 'sub': a key names its tenant by its subject";
		}
		options.erase("TENANT_CLAIM");
		if (!options.empty()) {
			// Only the places that are named.
			auth.header = options["HEADER"];
			auth.query_param = options["QUERY"];
			auth.cookie = options["COOKIE"];
		}
		if (!QuackapiIsHttpToken(auth.cookie)) {
			return "COOKIE must be a valid cookie name";
		}
		if (!QuackapiIsHttpToken(auth.header)) {
			return "HEADER must be the name of a request header";
		}
	}
	return rest.empty() ? string() : "Unexpected tokens after API_KEY";
}

//! BASIC ( SELECT <hash> [, <claim> ...] FROM ... WHERE ... = $username )
string ParseBasic(string &rest, QuackapiAuth &auth) {
	auth.kind = QuackapiAuthKind::BASIC;
	if (!QuackapiConsumeParens(rest, auth.users_sql) || auth.users_sql.empty()) {
		return "BASIC requires ( SELECT <password hash> [, <claim> ...] FROM ... WHERE ... = $username )";
	}
	return rest.empty() ? string() : "Unexpected tokens after BASIC (...)";
}

//! Reads the options of AS JWT ( ... ) into `auth` and checks that they belong together. Returns an error, or "".
string ParseJwt(string &rest, QuackapiAuth &auth) {
	if (rest.empty() || rest[0] != '(') {
		return "JWT requires ( SECRET '<secret>' ) or ( JWKS '<address>', ... )";
	}
	unordered_map<string, string> options;
	auto parse_error = QuackapiParseOptions(
	    rest, "JWT", {"JWKS", "ISSUER", "AUDIENCE", "AUDIENCE_CLAIM", "COOKIE", "TENANT_CLAIM", "SCOPE", "TOKEN_URL"},
	    {"ALGORITHM", "LEEWAY", "REFRESH"}, options, {{"SECRET", &auth.secret}});
	if (!parse_error.empty()) {
		return parse_error;
	}

	auto has = [&](const char *name) {
		return options.find(name) != options.end();
	};
	if (has("SECRET") == has("JWKS")) {
		return "JWT requires SECRET '<secret>' or JWKS '<address>', and not both";
	}
	const auto algorithm =
	    has("ALGORITHM") ? StringUtil::Upper(options["ALGORITHM"]) : string(has("SECRET") ? "HS256" : "");
	if (has("SECRET")) {
		if (algorithm != "HS256") {
			return "Only ALGORITHM HS256 works with SECRET";
		}
		if (has("REFRESH")) {
			return "REFRESH applies to JWKS only";
		}
		auth.kind = QuackapiAuthKind::JWT_HS256;
	} else {
		// One algorithm per scheme, chosen here and never by the token.
		if (algorithm != "RS256" && algorithm != "ES256") {
			return "JWT with JWKS requires ALGORITHM RS256 or ES256";
		}
		// A provider signs tokens for all of its customers' applications with the same keys.
		if (!has("ISSUER") || !has("AUDIENCE")) {
			return "JWT with JWKS requires ISSUER and AUDIENCE: the provider's keys also sign tokens meant for others";
		}
		string error;
		if (!QuackapiProviderUrlAllowed("JWKS", options["JWKS"], error)) {
			return error;
		}
		auth.kind = algorithm == "RS256" ? QuackapiAuthKind::JWT_RS256 : QuackapiAuthKind::JWT_ES256;
		auth.jwks_url = options["JWKS"];
	}
	auth.issuer = options["ISSUER"];
	auth.audience = options["AUDIENCE"];
	if (has("AUDIENCE_CLAIM")) {
		if (!has("AUDIENCE")) {
			return "AUDIENCE_CLAIM requires AUDIENCE";
		}
		auth.audience_claim = options["AUDIENCE_CLAIM"];
	}
	auth.tenant_claim = options["TENANT_CLAIM"];
	auth.cookie = options["COOKIE"];
	if (!QuackapiIsHttpToken(auth.cookie)) {
		return "COOKIE must be a valid cookie name";
	}
	auth.token_url = options["TOKEN_URL"];
	if (has("SCOPE") && !has("JWKS")) {
		return "SCOPE applies to JWKS only";
	}
	auth.scope = options["SCOPE"];
	for (unsigned char c : auth.scope) {
		if (c < ' ' || c >= 0x7f || c == '"' || c == '\\') {
			return "SCOPE must be scope names separated by spaces";
		}
	}
	if (!QuackapiReadSeconds(options, "LEEWAY", 0, 300, auth.leeway_seconds)) {
		return "LEEWAY expects 0 to 300 seconds";
	}
	if (!QuackapiReadSeconds(options, "REFRESH", 1, 86400, auth.refresh_seconds)) {
		return "REFRESH expects 1 to 86400 seconds";
	}
	return rest.empty() ? string() : "Unexpected tokens after JWT options";
}

//! Grammar:
//!   CREATE [OR REPLACE] AUTH <name> AS API_KEY [ ( HEADER | QUERY | COOKIE '<name>' | TENANT_CLAIM 'sub'
//!                                                [, ...] ) ];
//!   CREATE [OR REPLACE] AUTH <name> AS BASIC ( SELECT <hash> [, <claim> ...] FROM ... WHERE ... = $username );
//!   CREATE [OR REPLACE] AUTH <name> AS JWT ( SECRET <secret> [, ALGORITHM HS256 ] [, <check> ...] );
//!   CREATE [OR REPLACE] AUTH <name> AS JWT ( JWKS '<address>', ALGORITHM RS256 | ES256, ISSUER '<iss>',
//!                                            AUDIENCE '<aud>' [, REFRESH <seconds> ] [, SCOPE '<scopes>' ] [, <check>
//!                                            ...] );
//!     <check>: ISSUER '<iss>' | AUDIENCE '<aud>' | AUDIENCE_CLAIM '<claim>' | COOKIE '<name>' | LEEWAY <seconds>
//!              | TENANT_CLAIM '<claim>' | TOKEN_URL '<path>'
//!   CREATE [OR REPLACE] AUTH <name> AS HMAC ( STYLE standard | stripe | github | slack, SECRET <secret>
//!                                            [, PREVIOUS_SECRET <secret> ] [, HEADER '<hdr>' ]
//!                                            [, TOLERANCE '5m' ] );
//!   CREATE [OR REPLACE] AUTH <name> AS OAUTH SERVER ( ISSUER '<address>', USERS <basic auth or login>
//!                                                    [, EXPIRES <seconds> ] [, TENANT_CLAIM '<claim>' ] );
//!     <secret>: '<text>' | getenv('<NAME>')
//!   DROP AUTH <name>;
ParserExtensionParseResult AuthDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	AuthStatement statement;
	auto &auth = statement.auth;
	if (QuackapiConsumePrefix(rest, "DROP AUTH")) {
		auto error = QuackapiConsumeLastName(rest, "DROP AUTH", auth.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		statement.drop = true;
		return QuackapiStatement<AuthStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiConsumeCreate(rest, "AUTH", statement.or_replace)) {
		return ParserExtensionParseResult();
	}

	auto error = QuackapiConsumeName(rest, "CREATE AUTH", auth.name);
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	if (rest.empty()) {
		return ParserExtensionParseResult(
		    "CREATE AUTH <name> AS API_KEY | BASIC (...) | JWT (...) | HMAC (...) | OAUTH SERVER (...)");
	}
	if (!QuackapiConsumeKeyword(rest, "AS")) {
		return ParserExtensionParseResult("Expected AS API_KEY | BASIC | JWT | HMAC | OAUTH SERVER after auth name");
	}
	if (QuackapiConsumeKeyword(rest, "API_KEY")) {
		error = ParseApiKey(rest, auth);
	} else if (QuackapiConsumeKeyword(rest, "JWT")) {
		error = ParseJwt(rest, auth);
	} else if (QuackapiConsumeKeyword(rest, "HMAC")) {
		error = QuackapiParseHmacAuth(rest, auth);
	} else if (QuackapiConsumeKeyword(rest, "BASIC")) {
		error = ParseBasic(rest, auth);
	} else if (QuackapiConsumeKeyword(rest, "OAUTH") && QuackapiConsumeKeyword(rest, "SERVER")) {
		error = QuackapiParseOAuthServer(rest, auth);
	} else {
		error = "Unknown AUTH kind — expected API_KEY, BASIC, JWT, HMAC or OAUTH SERVER";
	}
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	return QuackapiStatement<AuthStatement>::Parsed(std::move(statement));
}

void CheckUsersQuery(DatabaseInstance &db, const QuackapiAuth &auth) {
	QuackapiCheckConnection check(db);
	auto prepared = (*check).Prepare(auth.users_sql);
	if (prepared->HasError()) {
		throw InvalidInputException("Invalid query for auth \"%s\": %s", auth.name, prepared->GetError());
	}
	if (prepared->GetStatementType() != StatementType::SELECT_STATEMENT || prepared->GetParameterCount() != 1 ||
	    prepared->GetNamedParameterMap().count(Identifier("username")) != 1) {
		throw InvalidInputException("Auth \"%s\": BASIC expects one SELECT with $username as its only parameter",
		                            auth.name);
	}
}

string AuthStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (drop) {
		if (!state.DropAuth(auth.name)) {
			throw InvalidInputException("Auth \"%s\" does not exist", auth.name);
		}
		return StringUtil::Format("Dropped auth %s", auth.name);
	}
	if (auth.kind == QuackapiAuthKind::BASIC) {
		CheckUsersQuery(*context.db, auth);
	}
	if (auth.kind == QuackapiAuthKind::OAUTH_SERVER) {
		QuackapiCheckOAuthServer(*context.db, auth);
	}
	auth.ReadSecrets(*context.db);
	auto error = QuackapiCheckHmacSecrets(auth);
	if (!error.empty()) {
		throw InvalidInputException(error);
	}
	state.AddAuth(auth, or_replace);
	return StringUtil::Format("Auth %s: %s", auth.name, QuackapiAuthKindName(auth.kind));
}

} // namespace

ParserExtension AuthDdlParserExtension() {
	return QuackapiStatement<AuthStatement>::Extension<AuthDdlParse>();
}

//! The schemes and what is known of their keys. NEVER the secret.
struct AuthListing {
	QuackapiAuth auth;
	QuackapiJwksState keys;
};

TableFunction GetQuackapiAuthsFunction() {
	return QuackapiListing<AuthListing>::Function(
	    "quackapi_auths", {},
	    {{"name", LogicalType::VARCHAR},
	     {"kind", LogicalType::VARCHAR},
	     {"header", LogicalType::VARCHAR},
	     {"cookie", LogicalType::VARCHAR},
	     {"issuer", LogicalType::VARCHAR},
	     {"audience", LogicalType::VARCHAR},
	     {"jwks", LogicalType::VARCHAR},
	     {"keys_loaded", LogicalType::BIGINT},
	     {"keys_error", LogicalType::VARCHAR},
	     {"tenant_claim", LogicalType::VARCHAR},
	     {"query_param", LogicalType::VARCHAR},
	     {"token_url", LogicalType::VARCHAR},
	     {"users", LogicalType::VARCHAR}},
	    [](ClientContext &context, const vector<Value> &) {
		    vector<AuthListing> listing;
		    for (auto &auth : QuackapiState::Get(*context.db).SnapshotAuths()) {
			    // 0 keys and no error: nothing has needed them yet.
			    listing.push_back({auth, auth.jwks_url.empty() ? QuackapiJwksState()
			                                                   : QuackapiGetJwksState(*context.db, auth.jwks_url)});
		    }
		    return listing;
	    },
	    [](const AuthListing &entry) -> vector<Value> {
		    auto &auth = entry.auth;
		    auto text = [](const string &value) {
			    return value.empty() ? Value(LogicalType::VARCHAR) : Value(value);
		    };
		    const bool own_header = auth.kind == QuackapiAuthKind::API_KEY || auth.kind == QuackapiAuthKind::HMAC;
		    // A JWT arrives in Authorization or the cookie; its `header` field is unused.
		    return {Value(auth.name),
		            Value(QuackapiAuthKindName(auth.kind)),
		            text(own_header ? auth.header : "Authorization"),
		            text(auth.cookie),
		            text(auth.issuer),
		            text(auth.audience),
		            text(auth.jwks_url),
		            auth.jwks_url.empty() ? Value(LogicalType::BIGINT) : Value::BIGINT(entry.keys.keys),
		            text(entry.keys.error),
		            text(auth.tenant_claim),
		            text(auth.query_param),
		            text(auth.token_url),
		            text(auth.users_sql.empty() ? auth.users_from : auth.users_sql)};
	    });
}

} // namespace duckdb
