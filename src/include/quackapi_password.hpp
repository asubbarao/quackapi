#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/unordered_set.hpp"

#include <atomic>
#include <mutex>

namespace duckdb {

class ExtensionLoader;

//! quackapi_hash_password(password) and quackapi_verify_password(password, hash).
void RegisterQuackapiPasswordFunctions(ExtensionLoader &loader);

//! Checks a password that arrives with every request (CREATE AUTH ... AS BASIC). Hashing takes a good part of a second
//! by design, so an accepted password is remembered, as a keyed digest of it and its hash: a changed hash is a miss.
class QuackapiPasswordChecker {
public:
	QuackapiPasswordChecker();
	//! Throws when `hash` was not made by quackapi_hash_password or Django. An empty hash is an unknown user. Every
	//! refusal takes as long as the slowest hash seen, so that nobody can find out which names exist.
	bool Verify(const string &password, const string &hash);
	//! The same, but quick for a password that was accepted before.
	bool Check(const string &password, const string &hash);

private:
	//! Rounds of the slowest hash seen.
	std::atomic<uint32_t> slowest {0};
	std::mutex lock;
	string digest_key;
	unordered_set<string> accepted;
};

} // namespace duckdb
