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

// Bundled mbedtls — same target httpfs/parquet link as duckdb_mbedtls.
#include "mbedtls/base64.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

#include <chrono>
#include <cstring>
#include "quackapi_clause.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"

#include "yyjson.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

//===--------------------------------------------------------------------===//
// Crypto helpers (JWT HS256 — intentionally self-contained)
//
// Community extension `crypto` (query-farm) exposes crypto_hash / crypto_hmac /
// crypto_random_bytes only. It is NOT a JWT stack: no compact-token parse, no
// alg allowlist, no exp/nbf, no claims map for $claims_*.
//
// JWT verify here uses DuckDB-bundled mbedtls (same as httpfs/parquet) so
// INSTALL quackapi does not require INSTALL crypto, and auth works offline in
// one process. If crypto ever gains first-class JWT verify, re-evaluate; until
// then HMAC-SHA256 + json_* claims parse is the product surface.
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

string QuackapiBase64UrlEncode(const string &data) {
	size_t olen = 0;
	mbedtls_base64_encode(nullptr, 0, &olen, reinterpret_cast<const unsigned char *>(data.data()), data.size());
	string std_b64;
	std_b64.resize(olen);
	if (mbedtls_base64_encode(reinterpret_cast<unsigned char *>(&std_b64[0]), std_b64.size(), &olen,
	                          reinterpret_cast<const unsigned char *>(data.data()), data.size()) != 0) {
		throw InternalException("quackapi: base64 encode failed");
	}
	std_b64.resize(olen);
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

//===--------------------------------------------------------------------===//
//===--------------------------------------------------------------------===//
// JWT claims JSON — DuckDB json_* (same substrate as body parse in server.cpp)
//===--------------------------------------------------------------------===//

namespace {

//! Flatten top-level JSON object keys via DuckDB (no hand-rolled recursive parser).
bool ParseJsonObjectClaims(DatabaseInstance &db, const string &json, unordered_map<string, string> &claims,
                           unordered_map<string, bool> &null_claims) {
	Connection con(db);
	auto check = con.Query("SELECT TRY_CAST(? AS JSON) IS NOT NULL", Value(json));
	if (check->HasError()) {
		return false;
	}
	auto check_chunk = check->Fetch();
	if (!check_chunk || check_chunk->size() == 0 || check_chunk->GetValue(0, 0).IsNull() ||
	    !check_chunk->GetValue(0, 0).GetValue<bool>()) {
		return false;
	}
	auto type_res = con.Query("SELECT json_type(?::JSON)", Value(json));
	if (type_res->HasError()) {
		return false;
	}
	auto type_chunk = type_res->Fetch();
	string jtype = type_chunk && type_chunk->size() > 0 && !type_chunk->GetValue(0, 0).IsNull()
	                   ? type_chunk->GetValue(0, 0).GetValue<string>()
	                   : string();
	if (jtype != "OBJECT") {
		return false;
	}
	auto fields_res = con.Query("SELECT key, "
	                            "  CASE type "
	                            "    WHEN 'VARCHAR' THEN json_extract_string(value, '$') "
	                            "    WHEN 'NULL' THEN NULL "
	                            "    ELSE CAST(value AS VARCHAR) "
	                            "  END AS val "
	                            "FROM json_each(?::JSON)",
	                            Value(json));
	if (fields_res->HasError()) {
		return false;
	}
	// JWT objects must not contain duplicate claim names. JSON objects are
	// commonly represented as maps, where a duplicate would otherwise be
	// silently overwritten and change the signed token's meaning.
	unordered_map<string, bool> seen_keys;
	while (true) {
		auto chunk = fields_res->Fetch();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			auto key_v = chunk->GetValue(0, row);
			if (key_v.IsNull()) {
				continue;
			}
			string key = key_v.GetValue<string>();
			if (seen_keys.find(key) != seen_keys.end()) {
				return false;
			}
			seen_keys[key] = true;
			auto val_v = chunk->GetValue(1, row);
			if (val_v.IsNull()) {
				null_claims[key] = true;
			} else {
				claims[key] = val_v.GetValue<string>();
			}
		}
	}
	return true;
}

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

QuackapiAuthResult Fail500(const string &detail) {
	QuackapiAuthResult r;
	r.ok = false;
	r.status = 500;
	r.body = DetailJson(detail);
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

int64_t NowEpochSeconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
	    .count();
}

//! Verify HS256 JWT. On success fills claims map.
//! Full RFC 7519 subset we implement (not "crypto_hmac of the whole token"):
//!   header.payload.signature → base64url decode → alg must be HS256 →
//!   constant-time HMAC-SHA256 over "header.payload" → payload claims via
//!   ParseJsonObjectClaims (DuckDB json_*) → optional exp/nbf checks.
bool VerifyJwtHs256(DatabaseInstance &db, const string &token, const string &secret,
                    unordered_map<string, string> &claims, string &error_detail) {
	// header.payload.signature
	auto d1 = token.find('.');
	if (d1 == string::npos) {
		error_detail = "Invalid authentication credentials";
		return false;
	}
	auto d2 = token.find('.', d1 + 1);
	if (d2 == string::npos) {
		error_detail = "Invalid authentication credentials";
		return false;
	}
	if (token.find('.', d2 + 1) != string::npos) {
		error_detail = "Invalid authentication credentials";
		return false;
	}
	string header_b64 = token.substr(0, d1);
	string payload_b64 = token.substr(d1 + 1, d2 - d1 - 1);
	string sig_b64 = token.substr(d2 + 1);
	if (header_b64.empty() || payload_b64.empty() || sig_b64.empty()) {
		error_detail = "Invalid authentication credentials";
		return false;
	}

	string signing_input = token.substr(0, d2); // header.payload
	string expected_sig = QuackapiHmacSha256(secret, signing_input);
	string actual_sig;
	if (!QuackapiBase64UrlDecode(sig_b64, actual_sig)) {
		error_detail = "Invalid authentication credentials";
		return false;
	}
	if (!QuackapiConstantTimeEquals(expected_sig, actual_sig)) {
		error_detail = "Invalid authentication credentials";
		return false;
	}

	string header_json;
	if (!QuackapiBase64UrlDecode(header_b64, header_json)) {
		error_detail = "Invalid authentication credentials";
		return false;
	}
	unordered_map<string, string> header_claims;
	unordered_map<string, bool> header_nulls;
	if (!ParseJsonObjectClaims(db, header_json, header_claims, header_nulls)) {
		error_detail = "Invalid authentication credentials";
		return false;
	}
	auto alg_it = header_claims.find("alg");
	if (alg_it == header_claims.end() || alg_it->second != "HS256") {
		// Reject "none" and any non-HS256 algorithm.
		error_detail = "Invalid authentication credentials";
		return false;
	}

	string payload_json;
	if (!QuackapiBase64UrlDecode(payload_b64, payload_json)) {
		error_detail = "Invalid authentication credentials";
		return false;
	}
	unordered_map<string, bool> null_claims;
	if (!ParseJsonObjectClaims(db, payload_json, claims, null_claims)) {
		error_detail = "Invalid authentication credentials";
		return false;
	}
	// A present NumericDate cannot be JSON null. Keep absence optional, but
	// reject malformed time constraints rather than silently dropping them.
	if (null_claims.find("exp") != null_claims.end() || null_claims.find("nbf") != null_claims.end()) {
		error_detail = "Invalid authentication credentials";
		return false;
	}

	// exp check if present (numeric unix seconds). RFC 7519 §4.1.4: the current
	// time MUST be before exp — reject exp == now, not just exp < now (fuzz
	// catalog P1 "exp == now accepted").
	auto exp_it = claims.find("exp");
	if (exp_it != claims.end()) {
		// payload numbers are stored as literal text
		try {
			// allow integer seconds only
			size_t consumed = 0;
			long long exp_val = std::stoll(exp_it->second, &consumed);
			if (consumed != exp_it->second.size()) {
				error_detail = "Invalid authentication credentials";
				return false;
			}
			if (exp_val <= NowEpochSeconds()) {
				error_detail = "Invalid authentication credentials";
				return false;
			}
		} catch (...) {
			error_detail = "Invalid authentication credentials";
			return false;
		}
	}

	// nbf check if present (numeric unix seconds). RFC 7519 §4.1.5: the token
	// MUST NOT be accepted before nbf. Previously ignored entirely — a future
	// nbf claim was accepted (fuzz catalog P0-sec "JWT nbf ignored").
	auto nbf_it = claims.find("nbf");
	if (nbf_it != claims.end()) {
		try {
			size_t consumed = 0;
			long long nbf_val = std::stoll(nbf_it->second, &consumed);
			if (consumed != nbf_it->second.size()) {
				error_detail = "Invalid authentication credentials";
				return false;
			}
			if (nbf_val > NowEpochSeconds()) {
				error_detail = "Invalid authentication credentials";
				return false;
			}
		} catch (...) {
			error_detail = "Invalid authentication credentials";
			return false;
		}
	}
	return true;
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

string ExtractAuthString(const QuackapiAuth &auth, const case_insensitive_map_t<string> &headers) {
	if (auth.kind == QuackapiAuthKind::API_KEY) {
		string raw_key = HeaderGet(headers, auth.header);
		if (!raw_key.empty()) {
			return raw_key;
		}
		string authorization = HeaderGet(headers, "Authorization");
		if (ExtractBearer(authorization, raw_key)) {
			return raw_key;
		}
		return "";
	}
	if (auth.kind == QuackapiAuthKind::JWT_HS256) {
		string authorization = HeaderGet(headers, "Authorization");
		string token;
		if (ExtractBearer(authorization, token)) {
			return token;
		}
		return "";
	}
	return "";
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

QuackapiAuthResult VerifyAuthScheme(DatabaseInstance &db, const string &scheme_name, const string &auth_string) {
	QuackapiAuth auth;
	if (!QuackapiState::Get(db).GetAuth(scheme_name, auth)) {
		return FailClosedUnconfiguredScheme();
	}

	if (auth.kind == QuackapiAuthKind::API_KEY) {
		if (auth_string.empty()) {
			return Fail401("Not authenticated", "ApiKey");
		}
		auto match = QuackapiState::Get(db).ApiKeys().Find(auth.name, QuackapiSha256(auth_string),
		                                                   Timestamp::GetCurrentTimestamp().value);
		if (match.status != QuackapiApiKeyMatch::Status::VALID) {
			// The client does not learn that a key was once good.
			return Fail401("Invalid authentication credentials");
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
		return ok;
	}

	if (auth.kind == QuackapiAuthKind::JWT_HS256) {
		if (auth.NeedsSecret()) {
			return FailClosedUnconfiguredScheme();
		}
		if (auth_string.empty()) {
			return Fail401("Not authenticated", "Bearer");
		}
		unordered_map<string, string> claims;
		string err;
		if (!VerifyJwtHs256(db, auth_string, auth.secret, claims, err)) {
			return Fail401(err);
		}
		QuackapiAuthResult ok;
		ok.ok = true;
		ok.status = 200;
		ok.claims = std::move(claims);
		return ok;
	}

	return Fail500("Unknown authentication kind");
}

//===--------------------------------------------------------------------===//
// CheckAuth — shared native verifier for REST and the SQL bridge
//===--------------------------------------------------------------------===//

QuackapiAuthResult CheckAuth(DatabaseInstance &db, const QuackapiRoute &route,
                             const case_insensitive_map_t<string> &headers) {
	if (route.require_auth.empty()) {
		QuackapiAuthResult ok;
		ok.ok = true;
		return ok;
	}

	QuackapiAuth auth;
	if (!QuackapiState::Get(db).GetAuth(route.require_auth, auth)) {
		return FailClosedUnconfiguredScheme();
	}

	string auth_string = ExtractAuthString(auth, headers);

	return VerifyAuthScheme(db, route.require_auth, auth_string);
}

//===--------------------------------------------------------------------===//
// Scopes and quotas
//===--------------------------------------------------------------------===//

//! What a token or key may do, separated by spaces. Providers differ in where they put it: `scope` is the standard,
//! Okta and Microsoft use `scp`, and Auth0 has `permissions`. Each is text or a JSON list.
static string GrantedScopes(const unordered_map<string, string> &claims) {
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
	if (!require_scope.empty() && !QuackapiScopesInclude(GrantedScopes(auth.claims), require_scope)) {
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
		result.SetValue(row, Value::STRUCT(VerifyAuthReturnType(), std::move(fields)));
	}
}

} // namespace

void RegisterQuackapiVerifyAuthFunction(ExtensionLoader &loader) {
	ScalarFunction verify("quackapi_verify_auth", {LogicalType::VARCHAR, LogicalType::VARCHAR}, VerifyAuthReturnType(),
	                      QuackapiVerifyAuthFunction);
	verify.SetVolatile();
	RegisterFallible(loader, verify);
}

//===--------------------------------------------------------------------===//
// CREATE AUTH / DROP AUTH parser extension
//===--------------------------------------------------------------------===//

namespace {

const char *AuthKindName(QuackapiAuthKind kind) {
	return kind == QuackapiAuthKind::JWT_HS256 ? "JWT_HS256" : "API_KEY";
}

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

//! API_KEY [ ( HEADER '<hdr>' ) ]
string ParseApiKey(string &rest, QuackapiAuth &auth) {
	auth.kind = QuackapiAuthKind::API_KEY;
	if (!rest.empty() && rest[0] == '(') {
		string options;
		if (!QuackapiConsumeParens(rest, options)) {
			return "Unterminated API_KEY options";
		}
		if (QuackapiConsumeKeyword(options, "HEADER")) {
			if (!QuackapiConsumeQuoted(options, auth.header)) {
				return "HEADER expects a quoted string";
			}
			if (auth.header.empty()) {
				return "HEADER must not be empty";
			}
		}
		if (!options.empty()) {
			return "API_KEY options: expected HEADER '<name>'";
		}
	}
	return rest.empty() ? string() : "Unexpected tokens after API_KEY";
}

//! JWT ( SECRET '<secret>' [, ALGORITHM HS256 ] )
string ParseJwt(string &rest, QuackapiAuth &auth) {
	auth.kind = QuackapiAuthKind::JWT_HS256;
	if (rest.empty() || rest[0] != '(') {
		return "JWT requires ( SECRET '<secret>' [, ALGORITHM HS256 ] )";
	}
	string options;
	if (!QuackapiConsumeParens(rest, options)) {
		return "Unterminated JWT options";
	}
	while (!options.empty()) {
		if (options[0] == ',') {
			options = QuackapiTrim(options.substr(1));
		} else if (QuackapiConsumeKeyword(options, "SECRET")) {
			if (!QuackapiConsumeQuoted(options, auth.secret)) {
				return "SECRET expects a quoted string";
			}
			if (auth.secret.empty()) {
				return "SECRET must not be empty";
			}
		} else if (QuackapiConsumeKeyword(options, "ALGORITHM")) {
			string algorithm;
			if (!QuackapiConsumeIdentifier(options, algorithm) || !StringUtil::CIEquals(algorithm, "HS256")) {
				return "Only ALGORITHM HS256 is supported";
			}
		} else {
			return "JWT options: SECRET '<secret>' [, ALGORITHM HS256 ]";
		}
	}
	if (auth.secret.empty()) {
		return "JWT requires SECRET '<secret>'";
	}
	return rest.empty() ? string() : "Unexpected tokens after JWT options";
}

//! Grammar:
//!   CREATE [OR REPLACE] AUTH <name> AS API_KEY [ ( HEADER '<hdr>' ) ];
//!   CREATE [OR REPLACE] AUTH <name> AS JWT ( SECRET '<secret>' [, ALGORITHM HS256 ] );
//!   DROP AUTH <name>;
ParserExtensionParseResult AuthDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	AuthStatement statement;
	auto &auth = statement.auth;
	if (QuackapiConsumePrefix(rest, "DROP AUTH")) {
		if (!QuackapiIsSingleName(rest)) {
			return ParserExtensionParseResult("DROP AUTH expects a single auth name");
		}
		statement.drop = true;
		auth.name = rest;
		return QuackapiStatement<AuthStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiConsumeCreate(rest, "AUTH", statement.or_replace)) {
		return ParserExtensionParseResult();
	}

	auth.name = QuackapiConsumeToken(rest);
	if (rest.empty()) {
		return ParserExtensionParseResult("CREATE AUTH <name> AS API_KEY | JWT (...)");
	}
	if (!QuackapiConsumeKeyword(rest, "AS")) {
		return ParserExtensionParseResult("Expected AS API_KEY | JWT after auth name");
	}
	string error;
	if (QuackapiConsumeKeyword(rest, "API_KEY")) {
		error = ParseApiKey(rest, auth);
	} else if (QuackapiConsumeKeyword(rest, "JWT")) {
		error = ParseJwt(rest, auth);
	} else {
		error = "Unknown AUTH kind — expected API_KEY or JWT";
	}
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	return QuackapiStatement<AuthStatement>::Parsed(std::move(statement));
}

string AuthStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (drop) {
		if (!state.DropAuth(auth.name)) {
			throw InvalidInputException("Auth \"%s\" does not exist", auth.name);
		}
		return StringUtil::Format("Dropped auth %s", auth.name);
	}
	state.AddAuth(auth, or_replace);
	return StringUtil::Format("Auth %s: %s", auth.name, AuthKindName(auth.kind));
}

} // namespace

ParserExtension AuthDdlParserExtension() {
	return QuackapiStatement<AuthStatement>::Extension<AuthDdlParse>();
}

//! name, kind, header. NEVER the secret.
TableFunction GetQuackapiAuthsFunction() {
	return QuackapiListing<QuackapiAuth>::Function(
	    "quackapi_auths", {},
	    {{"name", LogicalType::VARCHAR}, {"kind", LogicalType::VARCHAR}, {"header", LogicalType::VARCHAR}},
	    [](ClientContext &context, const vector<Value> &) { return QuackapiState::Get(*context.db).SnapshotAuths(); },
	    [](const QuackapiAuth &auth) -> vector<Value> {
		    // A JWT always arrives in Authorization; its `header` field is unused.
		    return {Value(auth.name), Value(AuthKindName(auth.kind)),
		            Value(auth.kind == QuackapiAuthKind::JWT_HS256 ? "Authorization" : auth.header)};
	    });
}

} // namespace duckdb
