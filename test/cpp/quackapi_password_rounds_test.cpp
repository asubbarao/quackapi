// A refused password costs the same number of hashes for every name, so that nobody can find out from the time which
// names exist. This counts the hashes: a clock would also measure what else the machine does.
#include "mbedtls/sha256.h"

#include <iostream>
#include <string>

static uint64_t hashes = 0;
static int CountedFinish(mbedtls_sha256_context *context, unsigned char *output) {
	hashes++;
	return mbedtls_sha256_finish(context, output);
}
#define mbedtls_sha256_finish CountedFinish
#include "../../src/quackapi_password.cpp"

int main() {
	const std::string digest = "$salt$YywoEuRtRgQQK6dhjp1tfS+BKPYma0oDJk0qBGC33LM=";
	duckdb::QuackapiPasswordChecker checker;
	auto spent = [&](const std::string &hash) {
		hashes = 0;
		if (checker.Verify("wrong", hash)) {
			std::cerr << "FAIL: accepted a wrong password for '" << hash << "'\n";
			exit(1);
		}
		return hashes;
	};
	// A round is two hashes. Adding the rounds that a hash lacks costs up to one more round.
	auto expect = [&](const std::string &who, const std::string &hash, uint64_t rounds) {
		const auto count = spent(hash);
		if (count < 2 * rounds || count > 2 * rounds + 2) {
			std::cerr << "FAIL: " << who << " took " << count << " hashes, not " << 2 * rounds << "\n";
			exit(1);
		}
	};
	expect("an unknown name, before any hash was seen", "", 600000);
	expect("a hash with more rounds", "pbkdf2_sha256$1200000" + digest, 1200000);
	expect("a hash with fewer rounds", "pbkdf2_sha256$1000" + digest, 1200000);
	expect("a hash of quackapi_hash_password", "pbkdf2_sha256$600000" + digest, 1200000);
	expect("an unknown name", "", 1200000);
	expect("an account without a password", "!Kx2vJqkR7f", 1200000);
	std::cout << "PASS: every refused password costs the same number of hashes\n";
}
