#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "quackapi_state.hpp"

namespace duckdb {

class DatabaseInstance;

//===--------------------------------------------------------------------===//
// JSON Web Tokens: verify (HS256 with a shared secret, RS256 / ES256 with keys
// from an identity provider's JWKS address) and sign (HS256).
//===--------------------------------------------------------------------===//

enum class QuackapiJwtStatus : uint8_t {
	VALID,
	INVALID,
	//! The provider's keys are not available, so the token can be neither accepted nor called wrong.
	KEYS_UNAVAILABLE,
};

struct QuackapiJwtResult {
	QuackapiJwtStatus status = QuackapiJwtStatus::INVALID;
	//! What failed, for the operator (quackapi_verify_auth). Never sent to an HTTP client.
	string reason;
	//! Claim name -> text; nested values as JSON text, null claims left out. Filled only for a valid token.
	unordered_map<string, string> claims;
	//! Unix second after which the token is no longer accepted (LEEWAY included); 0 when it has no exp.
	int64_t expires_at = 0;
};

//! Verify `token` against a JWT scheme: the scheme's one algorithm, signature, exp, nbf, and the issuer and
//! audience it names. May fetch the scheme's keys (at most once per cooldown, whatever clients send).
QuackapiJwtResult QuackapiVerifyJwt(DatabaseInstance &db, const QuackapiAuth &auth, const string &token);

//! Sign an HS256 token for `auth` from a JSON object of claims. Adds iat, exp, and the scheme's issuer and
//! audience; throws when the claims already name one of those.
string QuackapiSignJwt(const QuackapiAuth &auth, const string &claims_json, int64_t expires_in_seconds);

//! An identity provider's address may be https://, or http:// on this machine. Fills `error`, which names `option`,
//! otherwise.
bool QuackapiProviderUrlAllowed(const string &option, const string &url, string &error);

//! The members of a JSON object as text: strings as they are, other values as JSON, nulls left out. False when `json`
//! is not an object with unique names.
bool QuackapiReadJsonObject(const string &json, unordered_map<string, string> &members);

//! Key cache state of a JWKS address, for quackapi_auths().
struct QuackapiJwksState {
	idx_t keys = 0;
	//! Why the latest fetch failed; empty after a successful one.
	string error;
};
QuackapiJwksState QuackapiGetJwksState(DatabaseInstance &db, const string &url);

} // namespace duckdb
