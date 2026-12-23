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
#include "duckdb/parser/parser_extension.hpp"

// Bundled mbedtls — same target httpfs/parquet link as duckdb_mbedtls.
#include "mbedtls/base64.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

#include <algorithm>
#include <cstring>
#include "quackapi_jwt.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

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

//! The value of one cookie, matched by exact name; the first wins, which browsers make the most specific path.
string CookieGet(const string &cookie_header, const string &name) {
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
	}
	return "UNKNOWN";
}

string ExtractAuthString(const QuackapiAuth &auth, const case_insensitive_map_t<string> &headers, bool *from_cookie) {
	if (from_cookie) {
		*from_cookie = false;
	}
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
	string authorization = HeaderGet(headers, "Authorization");
	string token;
	// A request that sends a bearer token is judged by it, not rescued by a cookie.
	if (ExtractBearer(authorization, token) || auth.cookie.empty()) {
		return token;
	}
	token = CookieGet(HeaderGet(headers, "Cookie"), auth.cookie);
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

QuackapiAuthResult VerifyAuthScheme(DatabaseInstance &db, const string &scheme_name, const string &auth_string) {
	QuackapiAuth auth;
	if (!QuackapiState::Get(db).GetAuth(scheme_name, auth)) {
		return FailClosedUnconfiguredScheme();
	}

	if (auth.kind == QuackapiAuthKind::API_KEY) {
		if (auth_string.empty()) {
			return Fail401("Not authenticated", "ApiKey");
		}
		string hash = QuackapiSha256(auth_string);
		auto keys = QuackapiState::Get(db).SnapshotApiKeys(auth.name);
		string subject;
		bool matched = false;
		for (auto &entry : keys) {
			if (QuackapiConstantTimeEquals(hash, entry.key_hash)) {
				if (!matched) {
					subject = entry.subject;
					matched = true;
				}
			}
		}
		if (!matched) {
			return Fail401("Invalid authentication credentials");
		}
		QuackapiAuthResult ok;
		ok.ok = true;
		ok.status = 200;
		ok.claims["sub"] = subject;
		return ok;
	}

	if (auth_string.empty()) {
		return Fail401("Not authenticated", "Bearer");
	}
	auto token = QuackapiVerifyJwt(db, auth, auth_string);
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
	return ok;
}

//===--------------------------------------------------------------------===//
// CheckAuth — shared native verifier for REST and the SQL bridge
//===--------------------------------------------------------------------===//

QuackapiAuthResult CheckAuth(DatabaseInstance &db, const string &require_auth,
                             const case_insensitive_map_t<string> &headers) {
	if (require_auth.empty()) {
		QuackapiAuthResult ok;
		ok.ok = true;
		return ok;
	}

	QuackapiAuth auth;
	if (!QuackapiState::Get(db).GetAuth(require_auth, auth)) {
		return FailClosedUnconfiguredScheme();
	}

	bool from_cookie = false;
	string auth_string = ExtractAuthString(auth, headers, &from_cookie);

	auto result = VerifyAuthScheme(db, require_auth, auth_string);
	result.from_cookie = from_cookie;
	return result;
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
                            unordered_map<string, string> &options) {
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
		const bool is_quoted = listed(quoted, name);
		if (!is_quoted && !listed(bare, name)) {
			return noun + " options: " + StringUtil::Join(quoted, ", ") + ", " + StringUtil::Join(bare, ", ");
		}
		skip(false);
		string value;
		if (is_quoted) {
			if (pos >= rest.size() || rest[pos] != '\'') {
				return name + " expects a quoted string";
			}
			for (pos++;; pos++) {
				if (pos >= rest.size()) {
					return "Unterminated " + name + " string";
				}
				if (rest[pos] == '\'') {
					if (pos + 1 < rest.size() && rest[pos + 1] == '\'') {
						pos++;
					} else {
						break;
					}
				}
				value += rest[pos];
			}
			pos++;
		} else {
			const auto value_start = pos;
			while (pos < rest.size() && (StringUtil::CharacterIsAlphaNumeric(rest[pos]) || rest[pos] == '_')) {
				pos++;
			}
			value = rest.substr(value_start, pos - value_start);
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

//! Parsed CREATE/DROP AUTH, carried from parse to plan.
struct AuthDdlParseData : public ParserExtensionParseData {
	string action; // CREATE / DROP
	bool or_replace = false;
	QuackapiAuth auth;

	unique_ptr<ParserExtensionParseData> Copy() const override {
		auto copy = make_uniq<AuthDdlParseData>();
		copy->action = action;
		copy->or_replace = or_replace;
		copy->auth = auth;
		return std::move(copy);
	}
	string ToString() const override {
		return action + " AUTH " + auth.name;
	}
};

//! Reads the options of AS JWT ( ... ) into `auth` and checks that they belong together. Returns an error, or "".
//! `rest` starts at the parenthesis and is left after the closing one.
string ParseJwtOptions(string &rest, QuackapiAuth &auth) {
	unordered_map<string, string> options;
	auto parse_error =
	    QuackapiParseOptions(rest, "JWT", {"SECRET", "JWKS", "ISSUER", "AUDIENCE", "AUDIENCE_CLAIM", "COOKIE", "SCOPE"},
	                         {"ALGORITHM", "LEEWAY", "REFRESH"}, options);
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
		auth.secret = options["SECRET"];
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
	auth.cookie = options["COOKIE"];
	for (unsigned char c : auth.cookie) {
		if (c <= ' ' || c >= 0x7f || strchr("()<>@,;:\\\"/[]?={}", c)) {
			return "COOKIE must be a valid cookie name";
		}
	}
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
	return "";
}

//! Grammar:
//!   CREATE [OR REPLACE] AUTH <name> AS API_KEY [ ( HEADER '<hdr>' ) ];
//!   CREATE [OR REPLACE] AUTH <name> AS JWT ( SECRET '<secret>' [, ALGORITHM HS256 ] [, <check> ...] );
//!   CREATE [OR REPLACE] AUTH <name> AS JWT ( JWKS '<address>', ALGORITHM RS256 | ES256, ISSUER '<iss>',
//!                                            AUDIENCE '<aud>' [, REFRESH <seconds> ] [, SCOPE '<scopes>' ] [, <check>
//!                                            ...] );
//!     <check>: ISSUER '<iss>' | AUDIENCE '<aud>' | AUDIENCE_CLAIM '<claim>' | COOKIE '<name>' | LEEWAY <seconds>
//!   DROP AUTH <name>;
ParserExtensionParseResult AuthDdlParse(ParserExtensionInfo *, const string &query) {
	auto q = QuackapiTrim(query);
	auto upper = StringUtil::Upper(q);

	bool or_replace = false;
	idx_t pos;
	if (StringUtil::StartsWith(upper, "CREATE AUTH ")) {
		pos = 12;
	} else if (StringUtil::StartsWith(upper, "CREATE OR REPLACE AUTH ")) {
		pos = 23;
		or_replace = true;
	} else if (StringUtil::StartsWith(upper, "DROP AUTH ")) {
		auto name = QuackapiTrim(q.substr(10));
		if (name.empty() || name.find(' ') != string::npos) {
			return ParserExtensionParseResult("DROP AUTH expects a single auth name");
		}
		auto data = make_uniq<AuthDdlParseData>();
		data->action = "DROP";
		data->auth.name = name;
		return ParserExtensionParseResult(std::move(data));
	} else {
		return ParserExtensionParseResult();
	}

	auto rest = QuackapiTrim(q.substr(pos));

	// <name>
	auto first_space = rest.find(' ');
	if (first_space == string::npos) {
		return ParserExtensionParseResult("CREATE AUTH <name> AS API_KEY | JWT (...)");
	}
	auto name = rest.substr(0, first_space);
	rest = QuackapiTrim(rest.substr(first_space));
	auto rest_upper = StringUtil::Upper(rest);

	// AS <kind>
	if (!StringUtil::StartsWith(rest_upper, "AS ")) {
		return ParserExtensionParseResult("Expected AS API_KEY | JWT after auth name");
	}
	rest = QuackapiTrim(rest.substr(3));
	rest_upper = StringUtil::Upper(rest);

	QuackapiAuth auth;
	auth.name = name;

	if (StringUtil::StartsWith(rest_upper, "API_KEY")) {
		auth.kind = QuackapiAuthKind::API_KEY;
		auth.header = "X-API-Key";
		rest = QuackapiTrim(rest.substr(7));
		rest_upper = StringUtil::Upper(rest);
		// optional ( HEADER '<hdr>' )
		if (!rest.empty() && rest[0] == '(') {
			auto close = rest.find(')');
			if (close == string::npos) {
				return ParserExtensionParseResult("Unterminated API_KEY options");
			}
			auto opts = QuackapiTrim(rest.substr(1, close - 1));
			auto opts_upper = StringUtil::Upper(opts);
			if (StringUtil::StartsWith(opts_upper, "HEADER ")) {
				auto hrest = QuackapiTrim(opts.substr(7));
				if (hrest.size() < 2 || hrest.front() != '\'' || hrest.back() != '\'') {
					return ParserExtensionParseResult("HEADER expects a quoted string");
				}
				auth.header = hrest.substr(1, hrest.size() - 2);
				if (auth.header.empty()) {
					return ParserExtensionParseResult("HEADER must not be empty");
				}
			} else if (!opts.empty()) {
				return ParserExtensionParseResult("API_KEY options: expected HEADER '<name>'");
			}
			rest = QuackapiTrim(rest.substr(close + 1));
		}
		if (!rest.empty()) {
			return ParserExtensionParseResult("Unexpected tokens after API_KEY");
		}
	} else if (StringUtil::StartsWith(rest_upper, "JWT")) {
		rest = QuackapiTrim(rest.substr(3));
		if (rest.empty() || rest[0] != '(') {
			return ParserExtensionParseResult("JWT requires ( SECRET '<secret>' ) or ( JWKS '<address>', ... )");
		}
		auto error = ParseJwtOptions(rest, auth);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		if (!rest.empty()) {
			return ParserExtensionParseResult("Unexpected tokens after JWT options");
		}
	} else {
		return ParserExtensionParseResult("Unknown AUTH kind — expected API_KEY or JWT");
	}

	auto data = make_uniq<AuthDdlParseData>();
	data->action = "CREATE";
	data->or_replace = or_replace;
	data->auth = auth;
	return ParserExtensionParseResult(std::move(data));
}

struct ApplyAuthBindData : public TableFunctionData {
	string action;
	bool or_replace = false;
	QuackapiAuth auth;
	bool finished = false;
};

unique_ptr<FunctionData> ApplyAuthBind(ClientContext &, TableFunctionBindInput &input,
                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind_data = make_uniq<ApplyAuthBindData>();
	bind_data->action = input.inputs[0].GetValue<string>();
	bind_data->or_replace = input.inputs[1].GetValue<bool>();
	auto &auth = bind_data->auth;
	auth.name = input.inputs[2].GetValue<string>();
	auth.kind = static_cast<QuackapiAuthKind>(input.inputs[3].GetValue<uint8_t>());
	auth.header = input.inputs[4].GetValue<string>();
	auth.secret = input.inputs[5].GetValue<string>();
	auth.jwks_url = input.inputs[6].GetValue<string>();
	auth.issuer = input.inputs[7].GetValue<string>();
	auth.audience = input.inputs[8].GetValue<string>();
	auth.audience_claim = input.inputs[9].GetValue<string>();
	auth.cookie = input.inputs[10].GetValue<string>();
	auth.leeway_seconds = input.inputs[11].GetValue<int64_t>();
	auth.refresh_seconds = input.inputs[12].GetValue<int64_t>();
	auth.scope = input.inputs[13].GetValue<string>();
	BindStatusColumn(return_types, names);
	return std::move(bind_data);
}

void ApplyAuthExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<ApplyAuthBindData>();
	if (bind_data.finished) {
		return;
	}
	auto &state = QuackapiState::Get(*context.db);
	string message;
	if (bind_data.action == "CREATE") {
		state.AddAuth(bind_data.auth, bind_data.or_replace);
		message = StringUtil::Format("Auth %s: %s", bind_data.auth.name, QuackapiAuthKindName(bind_data.auth.kind));
	} else {
		if (state.DropAuth(bind_data.auth.name)) {
			message = StringUtil::Format("Dropped auth %s", bind_data.auth.name);
		} else {
			throw InvalidInputException("Auth \"%s\" does not exist", bind_data.auth.name);
		}
	}
	EmitOneShotStatus(output, bind_data.finished, message);
}

TableFunction MakeApplyAuthFunction() {
	return MakeApplyDdlFunction("quackapi_apply_auth",
	                            {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::VARCHAR,
	                             LogicalType::UTINYINT, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                             LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                             LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::VARCHAR},
	                            ApplyAuthExec, ApplyAuthBind);
}

ParserExtensionPlanResult AuthDdlPlan(ParserExtensionInfo *, ClientContext &,
                                      unique_ptr<ParserExtensionParseData> parse_data) {
	auto &data = static_cast<AuthDdlParseData &>(*parse_data);
	ParserExtensionPlanResult result;
	result.function = MakeApplyAuthFunction();
	result.parameters.push_back(Value(data.action));
	result.parameters.push_back(Value::BOOLEAN(data.or_replace));
	result.parameters.push_back(Value(data.auth.name));
	result.parameters.push_back(Value::UTINYINT(static_cast<uint8_t>(data.auth.kind)));
	result.parameters.push_back(Value(data.auth.header));
	// Secret is passed only through the plan→exec pipeline; never exposed via
	// quackapi_auths() or HTTP responses.
	result.parameters.push_back(Value(data.auth.secret));
	result.parameters.push_back(Value(data.auth.jwks_url));
	result.parameters.push_back(Value(data.auth.issuer));
	result.parameters.push_back(Value(data.auth.audience));
	result.parameters.push_back(Value(data.auth.audience_claim));
	result.parameters.push_back(Value(data.auth.cookie));
	result.parameters.push_back(Value::BIGINT(data.auth.leeway_seconds));
	result.parameters.push_back(Value::BIGINT(data.auth.refresh_seconds));
	result.parameters.push_back(Value(data.auth.scope));
	FinishDdlPlan(result);
	return result;
}

//===--------------------------------------------------------------------===//
// quackapi_auths() — the schemes and their key cache (NEVER secret)
//===--------------------------------------------------------------------===//

struct AuthsBindData : public TableFunctionData {
	idx_t offset = 0;
	bool initialized = false;
	vector<QuackapiAuth> auths;
};

unique_ptr<FunctionData> AuthsBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                   vector<Identifier> &names) {
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("name");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("kind");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("header");
	for (auto name : {"cookie", "issuer", "audience", "jwks"}) {
		return_types.emplace_back(LogicalType::VARCHAR);
		names.emplace_back(name);
	}
	return_types.emplace_back(LogicalType::BIGINT);
	names.emplace_back("keys_loaded");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("keys_error");
	return make_uniq<AuthsBindData>();
}

void AuthsExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<AuthsBindData>();
	if (!bind_data.initialized) {
		bind_data.auths = QuackapiState::Get(*context.db).SnapshotAuths();
		bind_data.initialized = true;
	}
	idx_t row = 0;
	for (; bind_data.offset < bind_data.auths.size() && row < STANDARD_VECTOR_SIZE; bind_data.offset++) {
		auto &auth = bind_data.auths[bind_data.offset];
		output.SetValue(0, row, Value(auth.name));
		output.SetValue(1, row, Value(QuackapiAuthKindName(auth.kind)));
		// For JWT, header is empty/unused; report Authorization conceptually.
		if (QuackapiAuthIsJwt(auth.kind)) {
			output.SetValue(2, row, Value("Authorization"));
		} else {
			output.SetValue(2, row, Value(auth.header));
		}
		auto text = [](const string &value) {
			return value.empty() ? Value(LogicalType::VARCHAR) : Value(value);
		};
		output.SetValue(3, row, text(auth.cookie));
		output.SetValue(4, row, text(auth.issuer));
		output.SetValue(5, row, text(auth.audience));
		output.SetValue(6, row, text(auth.jwks_url));
		// 0 keys and no error: nothing has needed them yet.
		QuackapiJwksState keys;
		if (!auth.jwks_url.empty()) {
			keys = QuackapiGetJwksState(*context.db, auth.jwks_url);
		}
		output.SetValue(7, row, auth.jwks_url.empty() ? Value(LogicalType::BIGINT) : Value::BIGINT(keys.keys));
		output.SetValue(8, row, text(keys.error));
		row++;
	}
	output.SetChildCardinality(row);
}

//===--------------------------------------------------------------------===//
// quackapi_add_api_key(auth_name, raw_key, subject) → subject
//===--------------------------------------------------------------------===//

struct AddApiKeyBindData : public TableFunctionData {
	string auth_name;
	string raw_key;
	string subject;
	bool finished = false;
};

unique_ptr<FunctionData> AddApiKeyBind(ClientContext &, TableFunctionBindInput &input,
                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind_data = make_uniq<AddApiKeyBindData>();
	bind_data->auth_name = input.inputs[0].GetValue<string>();
	bind_data->raw_key = input.inputs[1].GetValue<string>();
	bind_data->subject = input.inputs[2].GetValue<string>();
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("subject");
	return std::move(bind_data);
}

void AddApiKeyExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<AddApiKeyBindData>();
	if (bind_data.finished) {
		return;
	}
	auto subject = QuackapiState::Get(*context.db).AddApiKey(bind_data.auth_name, bind_data.raw_key, bind_data.subject);
	output.SetValue(0, 0, Value(subject));
	output.SetChildCardinality(1);
	bind_data.finished = true;
}

} // namespace

AuthDdlParserExtension::AuthDdlParserExtension() {
	parse_function = QuackapiTokenParse<AuthDdlParse>;
	plan_function = AuthDdlPlan;
}

TableFunction GetApplyAuthFunction() {
	return MakeApplyAuthFunction();
}

TableFunction GetQuackapiAuthsFunction() {
	return TableFunction("quackapi_auths", {}, AuthsExec, AuthsBind);
}

TableFunction GetQuackapiAddApiKeyFunction() {
	return TableFunction("quackapi_add_api_key", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                     AddApiKeyExec, AddApiKeyBind);
}

} // namespace duckdb
