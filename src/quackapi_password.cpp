#include "quackapi_password.hpp"
#include "quackapi_auth.hpp"

#include <algorithm>
#include <array>
#include <random>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

#include "mbedtls/constant_time.h"
#include "mbedtls/sha256.h"

namespace duckdb {

namespace {

// The format Django and passlib's django_pbkdf2_sha256 write, so existing users' hashes keep working:
// pbkdf2_sha256$<iterations>$<salt>$<base64 of 32 bytes>
constexpr const char *ALGORITHM = "pbkdf2_sha256";
//! OWASP's minimum for PBKDF2-HMAC-SHA256.
constexpr uint32_t ITERATIONS = 600000;
//! A hash that asks for more would hold a worker for many seconds.
constexpr uint32_t MAX_ITERATIONS = 10000000;

using Digest = std::array<unsigned char, 32>;
constexpr idx_t BLOCK_SIZE = 64;

void Check(int result) {
	if (result != 0) {
		throw InternalException("quackapi: SHA-256 failed");
	}
}

//! HMAC-SHA256 under one key. Hashes the key once, not once per iteration.
class KeyedHmac {
public:
	explicit KeyedHmac(const string &key) {
		std::array<unsigned char, BLOCK_SIZE> block {};
		if (key.size() > BLOCK_SIZE) {
			Check(mbedtls_sha256(reinterpret_cast<const unsigned char *>(key.data()), key.size(), block.data(), 0));
		} else {
			std::copy(key.begin(), key.end(), block.begin());
		}
		Start(inner, block, 0x36);
		Start(outer, block, 0x5c);
	}
	~KeyedHmac() {
		mbedtls_sha256_free(&inner);
		mbedtls_sha256_free(&outer);
	}
	KeyedHmac(const KeyedHmac &) = delete;
	KeyedHmac &operator=(const KeyedHmac &) = delete;

	Digest Sign(const unsigned char *data, idx_t size) const {
		Digest digest;
		Finish(inner, data, size, digest);
		Finish(outer, digest.data(), digest.size(), digest);
		return digest;
	}

private:
	static void Start(mbedtls_sha256_context &context, std::array<unsigned char, BLOCK_SIZE> block, unsigned char pad) {
		for (auto &byte : block) {
			byte ^= pad;
		}
		mbedtls_sha256_init(&context);
		Check(mbedtls_sha256_starts(&context, 0));
		Check(mbedtls_sha256_update(&context, block.data(), block.size()));
	}
	static void Finish(const mbedtls_sha256_context &start, const unsigned char *data, idx_t size, Digest &out) {
		mbedtls_sha256_context context;
		mbedtls_sha256_init(&context);
		mbedtls_sha256_clone(&context, &start);
		Check(mbedtls_sha256_update(&context, data, size));
		Check(mbedtls_sha256_finish(&context, out.data()));
		mbedtls_sha256_free(&context);
	}

	mbedtls_sha256_context inner;
	mbedtls_sha256_context outer;
};

Digest Pbkdf2(const string &password, const string &salt, uint32_t iterations) {
	KeyedHmac hmac(password);
	// One 32-byte block is all we keep, so its number is always 1.
	auto first = salt + string("\0\0\0\1", 4);
	auto round = hmac.Sign(reinterpret_cast<const unsigned char *>(first.data()), first.size());
	auto result = round;
	for (uint32_t i = 1; i < iterations; i++) {
		round = hmac.Sign(round.data(), round.size());
		for (idx_t byte = 0; byte < result.size(); byte++) {
			result[byte] ^= round[byte];
		}
	}
	return result;
}

string HashPassword(const string &password) {
	// random_device reads the operating system's generator.
	std::random_device device;
	string salt;
	for (idx_t i = 0; i < 4; i++) {
		salt += StringUtil::Format("%08x", static_cast<uint32_t>(device()));
	}
	auto digest = Pbkdf2(password, salt, ITERATIONS);
	return string(ALGORITHM) + "$" + std::to_string(ITERATIONS) + "$" + salt + "$" +
	       Blob::ToBase64(string_t(const_char_ptr_cast(digest.data()), digest.size()));
}

bool VerifyPassword(const string &password, const string &hash, uint32_t &iterations) {
	auto parts = StringUtil::Split(hash, '$');
	if (parts.size() != 4 || parts[0] != ALGORITHM || parts[1].empty() || parts[1].size() > 8 ||
	    parts[1].find_first_not_of("0123456789") != string::npos) {
		throw InvalidInputException("quackapi_verify_password expects a hash from quackapi_hash_password()");
	}
	iterations = static_cast<uint32_t>(std::stoul(parts[1]));
	if (iterations == 0 || iterations > MAX_ITERATIONS) {
		throw InvalidInputException("quackapi_verify_password expects 1 to %d iterations", MAX_ITERATIONS);
	}
	auto digest = Pbkdf2(password, parts[2], iterations);
	auto expected = Blob::ToBase64(string_t(const_char_ptr_cast(digest.data()), digest.size()));
	return expected.size() == parts[3].size() &&
	       mbedtls_ct_memcmp(expected.data(), parts[3].data(), expected.size()) == 0;
}

void HashPasswordFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	// Row by row even for a constant input: each hash needs a salt of its own.
	args.data[0].Flatten(args.size());
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t password) {
		// Slow on purpose, so a whole batch of them can take minutes.
		state.GetContext().InterruptCheck();
		return StringVector::AddString(result, HashPassword(password.GetString()));
	});
}

//! Never NULL, so that `NOT quackapi_verify_password(...)` refuses too. A NULL hash gives false only after as long as a
//! wrong password takes: a sign-in route gets one for a name that does not exist.
void VerifyPasswordFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &checker = QuackapiState::Get(*state.GetContext().db).passwords;
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		state.GetContext().InterruptCheck();
		auto password = args.GetValue(0, row);
		auto hash = args.GetValue(1, row);
		const bool matches = !password.IsNull() &&
		                     checker.Verify(StringValue::Get(password), hash.IsNull() ? "" : StringValue::Get(hash));
		result.SetValue(row, Value::BOOLEAN(matches));
	}
}

} // namespace

QuackapiPasswordChecker::QuackapiPasswordChecker() {
	std::random_device device;
	for (idx_t i = 0; i < 8; i++) {
		digest_key += StringUtil::Format("%08x", static_cast<uint32_t>(device()));
	}
}

bool QuackapiPasswordChecker::Verify(const string &password, const string &hash) {
	uint32_t spent = 0;
	// Django writes '!' and random text for an account without a password.
	if (!hash.empty() && hash[0] != '!') {
		const bool matches = VerifyPassword(password, hash, spent);
		if (spent > slowest) {
			slowest = spent;
		}
		if (matches) {
			return true;
		}
	}
	const uint32_t full = MaxValue<uint32_t>(slowest, ITERATIONS);
	if (spent < full) {
		Pbkdf2(password, "unknown", full - spent);
	}
	return false;
}

bool QuackapiPasswordChecker::Check(const string &password, const string &hash) {
	static constexpr idx_t MAX_REMEMBERED = 10000;
	// A hash never holds a line break, so the two cannot run into each other.
	const auto digest = QuackapiHmacSha256(digest_key, hash + "\n" + password);
	{
		std::lock_guard<std::mutex> guard(lock);
		if (accepted.count(digest)) {
			return true;
		}
	}
	if (!Verify(password, hash)) {
		return false;
	}
	std::lock_guard<std::mutex> guard(lock);
	if (accepted.size() >= MAX_REMEMBERED) {
		accepted.clear();
	}
	accepted.insert(digest);
	return true;
}

void RegisterQuackapiPasswordFunctions(ExtensionLoader &loader) {
	ScalarFunction hash("quackapi_hash_password", {LogicalType::VARCHAR}, LogicalType::VARCHAR, HashPasswordFunction);
	hash.SetVolatile();
	QuackapiRegister(loader, hash);
	ScalarFunction verify("quackapi_verify_password", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                      LogicalType::BOOLEAN, VerifyPasswordFunction);
	verify.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	RegisterFallible(loader, verify);
}

} // namespace duckdb
