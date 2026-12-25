#include "quackapi_jwt.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/object_cache.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_http_fetch.hpp"

#include "mbedtls/rsa.h"
#include "p256-m.h"
#include "yyjson.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

namespace {

using steady = std::chrono::steady_clock;

//! Larger than any real token (httplib already caps a header line at 8 KiB); bounds the SQL entry point.
constexpr idx_t MAX_TOKEN_BYTES = 16 * 1024;
constexpr idx_t MAX_JWKS_BYTES = 512 * 1024;
constexpr idx_t MAX_JWKS_KEYS = 64;
constexpr int64_t JWKS_TIMEOUT_MS = 5000;
//! A failed fetch is tried again no sooner than this.
constexpr int64_t JWKS_RETRY_SECONDS = 5;
//! A key ID we do not have causes a fetch no more often than this: anyone can send a made-up one.
constexpr int64_t JWKS_UNKNOWN_KEY_SECONDS = 10;
//! While the address is down, fetched keys stay usable for this many refresh periods.
constexpr int64_t JWKS_STALE_PERIODS = 6;
constexpr idx_t MAX_VERIFIED_TOKENS = 4096;
constexpr idx_t RSA_MIN_BYTES = 256; // 2048 bits
constexpr idx_t RSA_MAX_BYTES = 1024;

//===--------------------------------------------------------------------===//
// JSON objects
//===--------------------------------------------------------------------===//

//! A parsed JSON object whose member names are unique. Two members of one name would let two readers of the same
//! signed token disagree about what it says.
class JsonObject {
public:
	explicit JsonObject(const string &json) : doc(nullptr, yyjson_doc_free) {
		doc.reset(yyjson_read(json.data(), json.size(), YYJSON_READ_NUMBER_AS_RAW));
		auto root = yyjson_doc_get_root(doc.get());
		if (!yyjson_is_obj(root)) {
			return;
		}
		unordered_set<string> names;
		size_t index, count;
		yyjson_val *key, *member;
		yyjson_obj_foreach(root, index, count, key, member) {
			if (!names.insert(Text(key)).second) {
				return;
			}
		}
		object = root;
	}

	bool Valid() const {
		return object != nullptr;
	}
	yyjson_val *Get(const char *name) const {
		return yyjson_obj_get(object, name);
	}
	yyjson_val *Root() const {
		return object;
	}
	yyjson_doc *Document() const {
		return doc.get();
	}

	static string Text(yyjson_val *value) {
		return string(yyjson_get_str(value), yyjson_get_len(value));
	}

private:
	std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc;
	yyjson_val *object = nullptr;
};

//! A string member's text; empty when the member is absent or is not a string.
string StringMember(yyjson_val *object, const char *name) {
	auto value = yyjson_obj_get(object, name);
	return yyjson_is_str(value) ? JsonObject::Text(value) : string();
}

//! Every member as text: strings as they are, other values as JSON, nulls left out.
bool ReadMembers(const JsonObject &object, unordered_map<string, string> &members) {
	size_t index, count;
	yyjson_val *key, *member;
	yyjson_obj_foreach(object.Root(), index, count, key, member) {
		if (yyjson_is_null(member)) {
			continue;
		}
		if (yyjson_is_str(member)) {
			members[JsonObject::Text(key)] = JsonObject::Text(member);
			continue;
		}
		size_t size = 0;
		std::unique_ptr<char, decltype(&free)> json(yyjson_val_write(member, 0, &size), free);
		if (!json) {
			return false;
		}
		members[JsonObject::Text(key)] = string(json.get(), size);
	}
	return true;
}

//! True when `value` is the string `expected`, or an array that has it.
bool IsOrContains(yyjson_val *value, const string &expected) {
	if (yyjson_is_str(value)) {
		return JsonObject::Text(value) == expected;
	}
	size_t index, count;
	yyjson_val *item;
	yyjson_arr_foreach(value, index, count, item) {
		if (yyjson_is_str(item) && JsonObject::Text(item) == expected) {
			return true;
		}
	}
	return false;
}

//===--------------------------------------------------------------------===//
// Keys
//===--------------------------------------------------------------------===//

struct JwksKey {
	string id;
	QuackapiAuthKind kind;
	//! RS256: modulus and exponent. ES256: x || y in `n`, `e` empty. Big-endian bytes.
	string n;
	string e;
};

//! One fetched key set. Replaced as a whole, so what was verified with withdrawn keys goes with them.
struct JwksKeySet {
	vector<JwksKey> keys;
	steady::time_point fetched_at;

	//! Tokens whose signature these keys have verified (SHA-256 of the token). A client sends one token many
	//! times and an ES256 check costs milliseconds. Claims and expiry are checked on every request regardless.
	bool WasVerified(const string &digest) {
		std::lock_guard<std::mutex> guard(verified_lock);
		return verified.find(digest) != verified.end();
	}
	void MarkVerified(const string &digest) {
		std::lock_guard<std::mutex> guard(verified_lock);
		if (verified.size() >= MAX_VERIFIED_TOKENS) {
			verified.clear();
		}
		verified.insert(digest);
	}

private:
	std::mutex verified_lock;
	unordered_set<string> verified;
};

const unsigned char *Bytes(const string &data) {
	return reinterpret_cast<const unsigned char *>(data.data());
}

struct RsaContext {
	mbedtls_rsa_context ctx;
	RsaContext() {
		mbedtls_rsa_init(&ctx);
	}
	~RsaContext() {
		mbedtls_rsa_free(&ctx);
	}
	bool Load(const JwksKey &key) {
		return mbedtls_rsa_import_raw(&ctx, Bytes(key.n), key.n.size(), nullptr, 0, nullptr, 0, nullptr, 0,
		                              Bytes(key.e), key.e.size()) == 0 &&
		       mbedtls_rsa_complete(&ctx) == 0 && mbedtls_rsa_check_pubkey(&ctx) == 0;
	}
};

bool SignatureMatches(const JwksKey &key, const string &signing_input, const string &signature) {
	auto hash = QuackapiSha256(signing_input);
	if (key.kind == QuackapiAuthKind::JWT_ES256) {
		return signature.size() == 64 &&
		       quackapi_p256_ecdsa_verify(Bytes(signature), Bytes(key.n), Bytes(hash), hash.size()) == P256_SUCCESS;
	}
	// A context per check: Mbed TLS caches into it while verifying, so it cannot be shared between threads.
	RsaContext rsa;
	return rsa.Load(key) && signature.size() == mbedtls_rsa_get_len(&rsa.ctx) &&
	       mbedtls_rsa_pkcs1_verify(&rsa.ctx, MBEDTLS_MD_SHA256, static_cast<unsigned int>(hash.size()), Bytes(hash),
	                                Bytes(signature)) == 0;
}

//! Read one JWK (RFC 7517). False for a key these schemes cannot use, which a key set may well contain.
bool ReadKey(yyjson_val *jwk, JwksKey &key) {
	if (!yyjson_is_obj(jwk)) {
		return false;
	}
	auto use = yyjson_obj_get(jwk, "use");
	if (use && StringMember(jwk, "use") != "sig") {
		return false;
	}
	auto operations = yyjson_obj_get(jwk, "key_ops");
	if (operations && !IsOrContains(operations, "verify")) {
		return false;
	}
	key.id = StringMember(jwk, "kid");
	auto type = StringMember(jwk, "kty");
	auto alg = yyjson_obj_get(jwk, "alg");
	if (type == "RSA" && (!alg || StringMember(jwk, "alg") == "RS256")) {
		key.kind = QuackapiAuthKind::JWT_RS256;
		if (!QuackapiBase64UrlDecode(StringMember(jwk, "n"), key.n) ||
		    !QuackapiBase64UrlDecode(StringMember(jwk, "e"), key.e)) {
			return false;
		}
		// Some providers write the modulus with a leading zero byte.
		key.n.erase(0, key.n.find_first_not_of('\0'));
		// A long exponent makes each check slow; real keys use 65537.
		if (key.n.size() < RSA_MIN_BYTES || key.n.size() > RSA_MAX_BYTES || key.e.empty() || key.e.size() > 4) {
			return false;
		}
		RsaContext rsa;
		return rsa.Load(key);
	}
	if (type == "EC" && StringMember(jwk, "crv") == "P-256" && (!alg || StringMember(jwk, "alg") == "ES256")) {
		key.kind = QuackapiAuthKind::JWT_ES256;
		string x, y;
		if (!QuackapiBase64UrlDecode(StringMember(jwk, "x"), x) ||
		    !QuackapiBase64UrlDecode(StringMember(jwk, "y"), y) || x.size() != 32 || y.size() != 32) {
			return false;
		}
		key.n = x + y;
		return quackapi_p256_validate_pubkey(Bytes(key.n)) == P256_SUCCESS;
	}
	return false;
}

//! The keys at one JWKS address, shared by every scheme that names it.
class JwksSource {
public:
	explicit JwksSource(string url_p) : url(std::move(url_p)) {
	}

	//! The current keys, fetched first when they are due. Null when there are none young enough to trust.
	shared_ptr<JwksKeySet> Current(DatabaseInstance &db, int64_t refresh_seconds) {
		auto keys = Usable(refresh_seconds);
		if (keys && !Due(refresh_seconds)) {
			return keys;
		}
		std::unique_lock<std::mutex> fetching(fetch_lock, std::defer_lock);
		if (keys) {
			// One request renews the keys; the others carry on with the ones there are.
			if (!fetching.try_lock()) {
				return keys;
			}
		} else if (!fetching.try_lock()) {
			if (SinceAttempt() != NumericLimits<int64_t>::Maximum()) {
				// The provider did not answer before. Requests that all waited for it to fail again would take every
				// worker from the routes that don't need it.
				return nullptr;
			}
			fetching.lock();
		}
		if (Due(refresh_seconds) && SinceAttempt() >= MinValue(JWKS_RETRY_SECONDS, refresh_seconds)) {
			Fetch(db);
		}
		return Usable(refresh_seconds);
	}

	//! For a key ID that `seen` lacks: the provider may have rotated its keys. Null when it is too soon to ask
	//! again; `busy` when another request is asking now.
	shared_ptr<JwksKeySet> Newer(DatabaseInstance &db, const shared_ptr<JwksKeySet> &seen, int64_t refresh_seconds,
	                             bool &busy) {
		busy = false;
		std::unique_lock<std::mutex> fetching(fetch_lock, std::try_to_lock);
		if (!fetching.owns_lock()) {
			busy = true;
			return nullptr;
		}
		auto keys = Usable(refresh_seconds);
		if (keys != seen) {
			return keys;
		}
		if (SinceAttempt() < MinValue(JWKS_UNKNOWN_KEY_SECONDS, refresh_seconds) || !Fetch(db)) {
			return nullptr;
		}
		return Usable(refresh_seconds);
	}

	QuackapiJwksState State() {
		std::lock_guard<std::mutex> guard(state_lock);
		QuackapiJwksState state;
		state.keys = current ? current->keys.size() : 0;
		state.error = error;
		return state;
	}

private:
	static int64_t SecondsSince(steady::time_point then) {
		return std::chrono::duration_cast<std::chrono::seconds>(steady::now() - then).count();
	}
	shared_ptr<JwksKeySet> Usable(int64_t refresh_seconds) {
		std::lock_guard<std::mutex> guard(state_lock);
		return current && SecondsSince(current->fetched_at) < refresh_seconds * JWKS_STALE_PERIODS ? current : nullptr;
	}
	bool Due(int64_t refresh_seconds) {
		std::lock_guard<std::mutex> guard(state_lock);
		return !current || SecondsSince(current->fetched_at) >= refresh_seconds;
	}
	int64_t SinceAttempt() {
		std::lock_guard<std::mutex> guard(state_lock);
		return attempted ? SecondsSince(attempted_at) : NumericLimits<int64_t>::Maximum();
	}

	//! Fetch and read the key set. Call with fetch_lock held. A failure keeps the keys there were.
	bool Fetch(DatabaseInstance &db) {
		string failure;
		auto fetched = make_shared_ptr<JwksKeySet>();
		try {
			auto response = QuackapiHttpFetch::Trusted(db, url, nullptr, {}, JWKS_TIMEOUT_MS, MAX_JWKS_BYTES);
			if (!response.request_error.empty()) {
				failure = response.request_error;
			} else if (response.status != HTTPStatusCode::OK_200) {
				failure = "HTTP status " + std::to_string(static_cast<int>(response.status));
			} else {
				failure = Read(response.body, *fetched);
			}
		} catch (std::exception &ex) {
			failure = ErrorData(ex).RawMessage();
		}
		{
			std::lock_guard<std::mutex> guard(state_lock);
			attempted = true;
			attempted_at = steady::now();
			error = failure;
			if (failure.empty()) {
				fetched->fetched_at = attempted_at;
				current = std::move(fetched);
				return true;
			}
		}
		fprintf(stderr, "quackapi auth: no keys from %s: %s\n", url.c_str(), failure.c_str());
		return false;
	}

	static string Read(const string &body, JwksKeySet &out) {
		JsonObject document(body);
		auto keys = document.Valid() ? document.Get("keys") : nullptr;
		if (!yyjson_is_arr(keys)) {
			return "the response is not a JSON Web Key Set";
		}
		size_t index, count;
		yyjson_val *jwk;
		yyjson_arr_foreach(keys, index, count, jwk) {
			JwksKey key;
			if (ReadKey(jwk, key)) {
				out.keys.push_back(std::move(key));
			}
			if (out.keys.size() == MAX_JWKS_KEYS) {
				break;
			}
		}
		return out.keys.empty() ? "the key set has no RS256 or ES256 signing key" : string();
	}

	const string url;
	std::mutex fetch_lock;
	//! Guards everything below; never held during a fetch.
	std::mutex state_lock;
	shared_ptr<JwksKeySet> current;
	string error;
	bool attempted = false;
	steady::time_point attempted_at;
};

//! Every JWKS address of one database. In the object cache, like the middleware registry, and not part of
//! QuackapiAuth: fetched keys are never saved with the scheme.
class JwksRegistry : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "quackapi_jwks";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	static shared_ptr<JwksRegistry> Get(DatabaseInstance &db) {
		auto registry = db.GetObjectCache().GetOrCreate<JwksRegistry>("quackapi_jwks");
		if (!registry) {
			throw InternalException("quackapi: failed to create the JWKS registry");
		}
		return registry;
	}
	shared_ptr<JwksSource> Source(const string &url) {
		std::lock_guard<std::mutex> guard(lock);
		auto &source = sources[url];
		if (!source) {
			source = make_shared_ptr<JwksSource>(url);
		}
		return source;
	}

private:
	std::mutex lock;
	unordered_map<string, shared_ptr<JwksSource>> sources;
};

//===--------------------------------------------------------------------===//
// Verification
//===--------------------------------------------------------------------===//

const char *AlgorithmName(QuackapiAuthKind kind) {
	switch (kind) {
	case QuackapiAuthKind::JWT_HS256:
		return "HS256";
	case QuackapiAuthKind::JWT_RS256:
		return "RS256";
	case QuackapiAuthKind::JWT_ES256:
		return "ES256";
	default:
		return "";
	}
}

int64_t NowEpochSeconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
	    .count();
}

QuackapiJwtResult Invalid(const string &reason) {
	QuackapiJwtResult result;
	result.reason = reason;
	return result;
}

QuackapiJwtResult KeysUnavailable(const string &reason) {
	auto result = Invalid(reason);
	result.status = QuackapiJwtStatus::KEYS_UNAVAILABLE;
	return result;
}

//! The keys the token may have been signed with: those of its key ID, or, when it names none, the only key of the
//! scheme's algorithm. Never "try them all".
vector<const JwksKey *> CandidateKeys(const JwksKeySet &set, QuackapiAuthKind kind, bool has_id, const string &id) {
	vector<const JwksKey *> candidates;
	for (auto &key : set.keys) {
		if (key.kind == kind && (!has_id || key.id == id)) {
			candidates.push_back(&key);
		}
	}
	if (!has_id && candidates.size() != 1) {
		candidates.clear();
	}
	return candidates;
}

//! Check the signature with the provider's keys. VALID here means only that.
QuackapiJwtResult VerifyWithJwks(DatabaseInstance &db, const QuackapiAuth &auth, const JsonObject &header,
                                 const string &token, const string &signing_input, const string &signature) {
	auto kid = header.Get("kid");
	if (kid && !yyjson_is_str(kid)) {
		return Invalid("the token's kid is not a string");
	}
	const bool has_id = kid != nullptr;
	const string id = has_id ? JsonObject::Text(kid) : string();

	auto source = JwksRegistry::Get(db)->Source(auth.jwks_url);
	auto keys = source->Current(db, auth.refresh_seconds);
	if (!keys) {
		return KeysUnavailable("the keys at " + auth.jwks_url + " are not available: " + source->State().error);
	}
	auto candidates = CandidateKeys(*keys, auth.kind, has_id, id);
	if (candidates.empty()) {
		bool busy;
		auto newer = source->Newer(db, keys, auth.refresh_seconds, busy);
		if (busy) {
			return KeysUnavailable("the keys are being fetched again for a new key ID");
		}
		if (newer) {
			keys = std::move(newer);
			candidates = CandidateKeys(*keys, auth.kind, has_id, id);
		}
	}
	if (candidates.empty()) {
		return Invalid(has_id ? "no key of the provider has the token's kid"
		                      : "the token has no kid and the provider does not have exactly one key");
	}
	QuackapiJwtResult verified;
	verified.status = QuackapiJwtStatus::VALID;
	const auto digest = QuackapiSha256(string(AlgorithmName(auth.kind)) + token);
	if (keys->WasVerified(digest)) {
		return verified;
	}
	for (auto key : candidates) {
		if (SignatureMatches(*key, signing_input, signature)) {
			keys->MarkVerified(digest);
			return verified;
		}
	}
	return Invalid("the signature is wrong");
}

//! Read a NumericDate claim. False when it is present and not a whole number of seconds.
bool ReadTime(const unordered_map<string, string> &claims, const JsonObject &payload, const char *name, bool &present,
              int64_t &seconds) {
	present = payload.Get(name) != nullptr;
	if (!present) {
		return true;
	}
	auto entry = claims.find(name);
	if (entry == claims.end()) {
		return false; // JSON null
	}
	try {
		size_t consumed = 0;
		seconds = std::stoll(entry->second, &consumed);
		return consumed == entry->second.size();
	} catch (std::exception &) {
		return false;
	}
}

} // namespace

QuackapiJwtResult QuackapiVerifyJwt(DatabaseInstance &db, const QuackapiAuth &auth, const string &token) {
	if (token.size() > MAX_TOKEN_BYTES) {
		return Invalid("the token is too long");
	}
	auto parts = StringUtil::Split(token, '.');
	if (parts.size() != 3 || std::count(token.begin(), token.end(), '.') != 2 || parts[0].empty() || parts[1].empty() ||
	    parts[2].empty()) {
		return Invalid("the token is not header.payload.signature");
	}
	string header_json, payload_json, signature;
	if (!QuackapiBase64UrlDecode(parts[0], header_json) || !QuackapiBase64UrlDecode(parts[1], payload_json) ||
	    !QuackapiBase64UrlDecode(parts[2], signature) ||
	    // One spelling only: the signature does not cover itself, and the token can stand for its caller.
	    QuackapiBase64UrlEncode(signature) != parts[2]) {
		return Invalid("the token is not base64url");
	}

	// The scheme decides the algorithm. The header can only agree with it, and nothing else in the header is
	// followed: a key or a key address in it (jwk, jku, x5c, x5u) is the sender's word.
	JsonObject header(header_json);
	if (!header.Valid()) {
		return Invalid("the token's header is not a JSON object with unique names");
	}
	if (StringMember(header.Root(), "alg") != AlgorithmName(auth.kind)) {
		return Invalid(string("the token's algorithm is not ") + AlgorithmName(auth.kind));
	}
	if (header.Get("crit")) {
		return Invalid("the token requires an extension (crit)"); // RFC 7515 4.1.11
	}

	const string signing_input = parts[0] + "." + parts[1];
	if (auth.kind == QuackapiAuthKind::JWT_HS256) {
		// Anyone can sign with an empty secret.
		if (auth.secret.Empty()) {
			return Invalid("the scheme has no secret");
		}
		if (!QuackapiConstantTimeEquals(QuackapiHmacSha256(auth.secret.value, signing_input), signature)) {
			return Invalid("the signature is wrong");
		}
	} else {
		auto verified = VerifyWithJwks(db, auth, header, token, signing_input, signature);
		if (verified.status != QuackapiJwtStatus::VALID) {
			return verified;
		}
	}

	JsonObject payload(payload_json);
	if (!payload.Valid()) {
		return Invalid("the token's claims are not a JSON object with unique names");
	}
	QuackapiJwtResult result;
	if (!ReadMembers(payload, result.claims)) {
		return Invalid("a claim cannot be read");
	}

	bool has_exp, has_nbf;
	int64_t exp = 0, nbf = 0;
	if (!ReadTime(result.claims, payload, "exp", has_exp, exp) ||
	    !ReadTime(result.claims, payload, "nbf", has_nbf, nbf)) {
		return Invalid("exp or nbf is not a whole number of seconds");
	}
	const auto now = NowEpochSeconds();
	// RFC 7519 4.1.4: the time must be before exp, so exp == now is already too late.
	if (has_exp && exp <= now - auth.leeway_seconds) {
		return Invalid("the token has expired");
	}
	if (has_nbf && nbf > now + auth.leeway_seconds) {
		return Invalid("the token is not valid yet (nbf)");
	}
	if (!has_exp && auth.kind != QuackapiAuthKind::JWT_HS256) {
		return Invalid("the token has no exp");
	}
	if (!auth.issuer.empty() && StringMember(payload.Root(), "iss") != auth.issuer) {
		return Invalid("the issuer (iss) is not " + auth.issuer);
	}
	if (!auth.audience.empty() && !IsOrContains(payload.Get(auth.audience_claim.c_str()), auth.audience)) {
		return Invalid("the audience (" + auth.audience_claim + ") does not include " + auth.audience);
	}
	if (has_exp) {
		result.expires_at =
		    MinValue<int64_t>(exp, NumericLimits<int64_t>::Maximum() - auth.leeway_seconds) + auth.leeway_seconds;
	}
	result.status = QuackapiJwtStatus::VALID;
	return result;
}

string QuackapiSignJwt(const QuackapiAuth &auth, const string &claims_json, int64_t expires_in_seconds) {
	constexpr int64_t MAX_LIFETIME_SECONDS = 10LL * 365 * 86400;
	if (auth.kind != QuackapiAuthKind::JWT_HS256) {
		throw InvalidInputException("quackapi_sign_token: auth \"%s\" is not JWT with a SECRET, so there is nothing to "
		                            "sign with",
		                            auth.name);
	}
	if (auth.secret.Empty()) {
		throw InvalidInputException("quackapi_sign_token: auth \"%s\" has no secret", auth.name);
	}
	if (expires_in_seconds <= 0 || expires_in_seconds > MAX_LIFETIME_SECONDS) {
		throw InvalidInputException("quackapi_sign_token: expires_in_seconds must be from 1 to %lld",
		                            (long long)MAX_LIFETIME_SECONDS);
	}
	JsonObject claims(claims_json);
	if (!claims.Valid()) {
		throw InvalidInputException("quackapi_sign_token: claims must be a JSON object with unique names, for example "
		                            "{'sub': 'alice'}::JSON");
	}
	std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> payload(
	    yyjson_doc_mut_copy(claims.Document(), nullptr), yyjson_mut_doc_free);
	auto root = payload ? yyjson_mut_doc_get_root(payload.get()) : nullptr;
	auto set_by_us = [&](const string &name) {
		if (claims.Get(name.c_str())) {
			throw InvalidInputException(
			    "quackapi_sign_token: \"%s\" is set by the function; leave it out of the claims", name);
		}
	};
	set_by_us("iat");
	set_by_us("exp");
	const auto now = NowEpochSeconds();
	bool ok = yyjson_mut_obj_add_int(payload.get(), root, "iat", now) &&
	          yyjson_mut_obj_add_int(payload.get(), root, "exp", now + expires_in_seconds);
	if (!auth.issuer.empty()) {
		set_by_us("iss");
		ok = ok && yyjson_mut_obj_add_strn(payload.get(), root, "iss", auth.issuer.data(), auth.issuer.size());
	}
	if (!auth.audience.empty()) {
		set_by_us(auth.audience_claim);
		ok = ok && yyjson_mut_obj_add_strn(payload.get(), root, auth.audience_claim.c_str(), auth.audience.data(),
		                                   auth.audience.size());
	}
	size_t size = 0;
	std::unique_ptr<char, decltype(&free)> json(ok ? yyjson_mut_write(payload.get(), 0, &size) : nullptr, free);
	if (!json) {
		throw InvalidInputException("quackapi_sign_token: the claims cannot be written as JSON");
	}
	auto signing_input = QuackapiBase64UrlEncode(R"({"alg":"HS256","typ":"JWT"})") + "." +
	                     QuackapiBase64UrlEncode(string(json.get(), size));
	return signing_input + "." + QuackapiBase64UrlEncode(QuackapiHmacSha256(auth.secret.value, signing_input));
}

bool QuackapiProviderUrlAllowed(const string &option, const string &url, string &error) {
	const auto lower = StringUtil::Lower(url);
	const auto authority_start = lower.find("://");
	const auto authority_end = authority_start == string::npos ? 0 : lower.find_first_of("/?#", authority_start + 3);
	const auto authority =
	    authority_start == string::npos
	        ? string()
	        : lower.substr(authority_start + 3,
	                       authority_end == string::npos ? string::npos : authority_end - authority_start - 3);
	for (unsigned char c : url) {
		if (c <= ' ' || c == 0x7f || c == '\\') {
			error = option + " must not contain spaces, control characters or backslashes";
			return false;
		}
	}
	if (authority.empty() || authority.find('@') != string::npos) {
		error = option + " expects an address such as 'https://issuer.example/path'";
		return false;
	}
	if (StringUtil::StartsWith(lower, "https://")) {
		return true;
	}
	// Whoever can change the keys on the way can sign any token, so plain http stays on this machine.
	const auto host =
	    authority[0] == '[' ? authority.substr(0, authority.find(']') + 1) : authority.substr(0, authority.find(':'));
	if (StringUtil::StartsWith(lower, "http://") && (host == "127.0.0.1" || host == "localhost" || host == "[::1]")) {
		return true;
	}
	error = option + " must use https:// (http:// is accepted only for localhost)";
	return false;
}

bool QuackapiReadJsonObject(const string &json, unordered_map<string, string> &members) {
	JsonObject object(json);
	return object.Valid() && ReadMembers(object, members);
}

QuackapiJwksState QuackapiGetJwksState(DatabaseInstance &db, const string &url) {
	return JwksRegistry::Get(db)->Source(url)->State();
}

} // namespace duckdb
