#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_state.hpp"

#include <functional>

namespace duckdb {

class Connection;
class DatabaseInstance;
class ExtensionLoader;

//===--------------------------------------------------------------------===//
// Crypto helpers (bundled mbedtls — same lib as httpfs / duckdb_mbedtls)
//===--------------------------------------------------------------------===//

//! SHA-256 digest; returns 32 raw bytes.
string QuackapiSha256(const string &data);

//! HMAC-SHA256; returns 32 raw bytes.
string QuackapiHmacSha256(const string &key, const string &data);

//! Constant-time equality for equal-length buffers. Returns false if sizes differ.
bool QuackapiConstantTimeEquals(const string &a, const string &b);

//! Base64url (RFC 7515) encode/decode. Decode returns false on invalid input.
string QuackapiBase64UrlEncode(const string &data);
//! Standard base64, padded (HTTP Basic).
string QuackapiBase64Encode(const string &data);
bool QuackapiBase64UrlDecode(const string &input, string &out);

//! The seconds since 1970 that tokens and signatures count in.
int64_t QuackapiNowSeconds();
//! The value of one cookie, matched by exact name; the first wins, which browsers make the most specific path.
string QuackapiCookieValue(const string &cookie_header, const string &name);
//! A Set-Cookie header for a cookie that scripts cannot read, and that other sites' pages send only with a link.
string QuackapiSetCookie(const string &name, const string &value, int64_t max_age, bool secure);
//! Claims as a JSON object of strings.
string QuackapiClaimsJson(const unordered_map<string, string> &claims);

//===--------------------------------------------------------------------===//
// Auth enforcement (called from HandleRequest BEFORE prepare/execute)
//===--------------------------------------------------------------------===//

struct QuackapiAuthResult {
	bool ok = false;
	int status = 401;
	string body;
	//! Set when a WWW-Authenticate header should be sent (missing credentials).
	string www_authenticate;
	//! Claim name -> string form for binding as $claims_<name>.
	//! Non-string / nested JSON values are stored as compact JSON text.
	//! Absent claims are simply missing from the map (bind SQL NULL).
	unordered_map<string, string> claims;
	//! For an API key: what its requests are counted on.
	shared_ptr<QuackapiApiKeyMeter> api_key;
	//! Seconds for a Retry-After header; 0 = none.
	int64_t retry_after = 0;
	//! Why a token was refused. For the operator only; never part of an HTTP response.
	string reason;
	//! Unix second at which the credential stops being accepted; 0 = never. Open streams end then.
	int64_t expires_at = 0;
	//! The credential came from a cookie, which a browser also sends for other sites' pages.
	bool from_cookie = false;
	//! The credential is a password that a browser remembers and also sends for other sites' pages.
	bool from_password = false;
	//! HMAC: a hash of what the signature covers. The same for every way to write the signature of one message.
	string signed_hash;
	//! Nobody signed in: `ok` because sign-in is optional or not asked for.
	bool anonymous = false;
	//! The caller's own database, for a scheme with TENANT_CLAIM. Everything the request runs must go through
	//! QuackapiEnterTenant with it.
	string tenant_database;
};

//! True when the scheme checks a signature of the request's body.
bool QuackapiAuthSignsBody(DatabaseInstance &db, const string &require_auth);

//! The first value of a parameter of the request's address, or "".
using QuackapiQueryLookup = std::function<string(const string &name)>;

//! Policy engine for one CREATE AUTH scheme against a raw credential string
//! (API key material or JWT). Used by the SQL surface and by REST handlers via
//! EvaluateAuthQuery-style SQL (mirrors quack_server.cpp::EvaluateAuthQuery).
QuackapiAuthResult VerifyAuthScheme(DatabaseInstance &db, const string &scheme_name, const string &auth_string);

//! Extract the credential string a scheme expects from a request: X-API-Key / custom header / Authorization: Bearer /
//! the scheme's query parameter / its cookie; "user:password" for BASIC. Empty if missing.
string ExtractAuthString(const QuackapiAuth &auth, const case_insensitive_map_t<string> &headers,
                         const QuackapiQueryLookup &query, bool *from_cookie = nullptr);

//! Check a request's credential against the scheme `require_auth` names. Server code calls
//! QuackapiHttpServer::Authenticate instead, which adds the Origin check a cookie needs.
//! Public routes (empty require_auth) return ok=true with empty claims.
//! Unknown auth name fails closed (ok=false).
//! Never puts secrets or key hashes into body/claims.
//! `body` is the request body as it arrived, which an HMAC scheme checks. Without it, such a scheme refuses.
//! `optional` also lets a request without a credential in, or with a cookie that is no longer good: a browser keeps
//! sending that one, and a page that needs no sign-in should not fail over it.
QuackapiAuthResult CheckAuth(DatabaseInstance &db, const string &require_auth,
                             const case_insensitive_map_t<string> &headers, const QuackapiQueryLookup &query,
                             bool optional = false, const string *body = nullptr);

//! The only row that a query of the app finds, as names and values, or nothing. `parameter` gives the value of each of
//! its parameters. Throws when the query fails, and with the message `several` when it finds more rows.
vector<std::pair<string, Value>> QuackapiFindRow(Connection &con, const string &sql,
                                                 const std::function<Value(const string &name)> &parameter,
                                                 const string &several);
//! Asks a BASIC scheme's query for a user: the password hash ("" when it is NULL) and the claims, `sub` included. False
//! when there is no such user; throws when the query fails.
bool QuackapiFindUser(DatabaseInstance &db, const QuackapiAuth &auth, const string &username, string &hash,
                      unordered_map<string, string> &claims);

//! What the scheme says about a caller whose credential was accepted when the request was recorded.
QuackapiAuthResult QuackapiAcceptRecordedClaims(DatabaseInstance &db, const string &require_auth,
                                                const unordered_map<string, string> &claims);
//! Whether callers under this scheme each have a database of their own.
bool QuackapiAuthHasTenants(DatabaseInstance &db, const string &require_auth);
//! For checking a handler at CREATE time: with such a scheme, enter the database of any tenant, because the tables are
//! theirs and not the shared database's. Throws when no tenant's database is attached.
void QuackapiEnterExampleTenant(Connection &connection, const string &require_auth);

//! What a token or key may do, separated by spaces. Providers differ in where they put it: `scope` is the standard,
//! Okta and Microsoft use `scp`, and Auth0 has `permissions`. Each is text or a JSON list.
string QuackapiGrantedScopes(const unordered_map<string, string> &claims);

//! The second half of the check, once the credential was accepted and the request is about to run: `require_scope`
//! (every one of them) and the quota of an API key. Counts the request in the key's usage under `route`. False when
//! the request must not run; `auth` then holds the answer.
bool QuackapiAuthorize(QuackapiAuthResult &auth, const string &require_scope, const string &route);

//===--------------------------------------------------------------------===//
// CREATE AUTH / DROP AUTH parser extension (mirrors CREATE ROUTE pattern)
//===--------------------------------------------------------------------===//

//! CREATE [OR REPLACE] AUTH / DROP AUTH syntax.
ParserExtension AuthDdlParserExtension();

//===--------------------------------------------------------------------===//
// Table / scalar functions registered from LoadInternal
//===--------------------------------------------------------------------===//

TableFunction GetQuackapiAuthsFunction();

//! Register the SQL auth verifier used by REST route authentication.
void RegisterQuackapiVerifyAuthFunction(ExtensionLoader &loader);

//! Read `( NAME 'value', NAME value, ... )` at the start of `rest`, and leave `rest` after it. `quoted` options take
//! a string, `bare` ones a word or number, and `secrets` and the text of `queries` (NAME ( SELECT ... )) go where they
//! point, with an empty text in `options`. Returns an error, or "".
string QuackapiParseOptions(string &rest, const string &noun, const vector<string> &quoted, const vector<string> &bare,
                            unordered_map<string, string> &options,
                            const unordered_map<string, QuackapiSecret *> &secrets = {},
                            const unordered_map<string, string *> &queries = {});
//! Read a number of seconds from the options into `out`, unchanged when absent. False when it is out of range.
bool QuackapiReadSeconds(const unordered_map<string, string> &options, const string &name, int64_t min, int64_t max,
                         int64_t &out);

} // namespace duckdb
