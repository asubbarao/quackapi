#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/unordered_set.hpp"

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
	//! Throws when `hash` was not made by quackapi_hash_password. An empty hash is an unknown user: false, after as
	//! long as a wrong password takes, so that nobody can find out which names exist.
	bool Check(const string &password, const string &hash);

private:
	std::mutex lock;
	string digest_key;
	unordered_set<string> accepted;
};

} // namespace duckdb
