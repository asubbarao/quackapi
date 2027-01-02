#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/typedefs.hpp"
#include "duckdb/common/unordered_set.hpp"

#include <atomic>
#include <mutex>

namespace duckdb {

class ExtensionLoader;

//! 256 bits from the operating system's generator, as 43 base64url characters.
string QuackapiRandomToken();

//! quackapi_hash_password(password) and quackapi_verify_password(password, hash).
void RegisterQuackapiPasswordFunctions(ExtensionLoader &loader);

//! Digests of the credentials that passed a slow check. Starts over when it is full.
class QuackapiAcceptedDigests {
public:
	explicit QuackapiAcceptedDigests(idx_t limit_p) : limit(limit_p) {
	}
	bool Has(const string &digest) {
		std::lock_guard<std::mutex> guard(lock);
		return digests.count(digest) > 0;
	}
	void Add(const string &digest) {
		std::lock_guard<std::mutex> guard(lock);
		if (digests.size() >= limit) {
			digests.clear();
		}
		digests.insert(digest);
	}

private:
	const idx_t limit;
	std::mutex lock;
	unordered_set<string> digests;
};

//! Checks a password that arrives with every request (CREATE AUTH ... AS BASIC). Hashing takes a good part of a second
//! by design, so an accepted password is remembered, as a keyed digest of it and its hash: a changed hash is a miss.
class QuackapiPasswordChecker {
public:
	//! Throws when `hash` was not made by quackapi_hash_password or Django. An empty hash is an unknown user. Every
	//! refusal takes as long as the slowest hash seen, so that nobody can find out which names exist.
	bool Verify(const string &password, const string &hash);
	//! The same, but quick for a password that was accepted before.
	bool Check(const string &password, const string &hash);

private:
	//! Rounds of the slowest hash seen.
	std::atomic<uint32_t> slowest {0};
	const string digest_key = QuackapiRandomToken();
	QuackapiAcceptedDigests accepted {10000};
};

} // namespace duckdb
