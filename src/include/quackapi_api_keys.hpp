#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <unordered_map>

#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"

#include "quackapi_registry.hpp"

namespace duckdb {

class ExtensionLoader;

//! Calendar period, in UTC, after which a key's quota starts again.
enum class QuackapiQuotaPeriod : uint8_t { NONE = 0, DAY = 1, MONTH = 2 };

//! One API key as it was issued. The key itself is never kept, only its SHA-256 hash.
//! Times are microseconds since 1970 in UTC; 0 = not set.
struct QuackapiApiKeyEntry {
	static constexpr QuackapiKind KIND {"api key", "API key", "API KEY"};

	string auth_name;
	string key_hash; // 32 raw SHA-256 bytes
	string subject;
	//! Public name of the key. Generated keys start with it.
	string id;
	string label;
	//! Separated by one space, sorted, without duplicates.
	string scopes;
	int64_t created_at = 0;
	int64_t expires_at = 0;
	int64_t revoked_at = 0;
	int64_t quota = 0;
	QuackapiQuotaPeriod quota_period = QuackapiQuotaPeriod::NONE;
	//! The key that this one replaced.
	string rotated_from;
	//! ID of the first key of a chain of rotations: the whole chain draws on one quota.
	string quota_group;
};

//! Requests of one key to one route on one day (UTC).
struct QuackapiApiKeyUsage {
	string key_id;
	string route;
	date_t day;
	int64_t requests = 0;
	//! Turned away with this key: over its quota (429) or without a scope that the route needs (403).
	int64_t refused = 0;
	int64_t last_used_at = 0;
};

//! What requests share about a key. Everything a request changes is here and nothing is copied for it.
class QuackapiApiKeyMeter {
public:
	//! Successful requests of a chain of keys in the current period.
	struct Quota {
		std::mutex mutex;
		date_t period_start;
		int64_t used = 0;
	};

	//! The key was revoked or its time is over. A long response checks this while it runs.
	bool Stopped(int64_t now) const {
		auto at = stops_at.load(std::memory_order_acquire);
		return at != 0 && now >= at;
	}

private:
	friend class QuackapiApiKeys;

	string key_id;
	std::atomic<int64_t> stops_at {0};
	//! Set for keys with a quota.
	int64_t quota_limit = 0;
	QuackapiQuotaPeriod quota_period = QuackapiQuotaPeriod::NONE;
	shared_ptr<Quota> quota;

	struct Counter {
		int64_t requests = 0;
		int64_t refused = 0;
		int64_t last_used_at = 0;
		//! Counted since the last TakeUnsavedUsage.
		bool unsaved = false;
	};
	std::mutex mutex;
	std::map<date_t, unordered_map<string, Counter>> usage;
};

//! A credential that matched a stored key.
struct QuackapiApiKeyMatch {
	enum class Status : uint8_t { UNKNOWN, VALID, EXPIRED, REVOKED };
	Status status = Status::UNKNOWN;
	string id;
	string subject;
	string scopes;
	shared_ptr<QuackapiApiKeyMeter> meter;
};

//! Row of quackapi_api_keys().
struct QuackapiApiKeyListing {
	QuackapiApiKeyEntry entry;
	int64_t quota_used = 0;
	int64_t quota_resets_at = 0;
	int64_t requests = 0;
	int64_t last_used_at = 0;
};

//! The API keys of one database. A request finds its key by hash, whatever the number of keys.
class QuackapiApiKeys {
public:
	using Definition = QuackapiApiKeyEntry;

	//! Usage older than this many days is dropped.
	static constexpr int32_t USAGE_DAYS = 92;

	//! Adds a key, or replaces the settings of the one with the same hash in that scheme. Fills in `entry.id` and
	//! `entry.created_at` when they are missing. Throws when that key was revoked.
	void Add(QuackapiApiKeyEntry &entry);
	//! `hash` is the SHA-256 of the presented key.
	QuackapiApiKeyMatch Find(const string &auth_name, const string &hash, int64_t now);
	//! False when there is no such key or it was revoked before.
	bool Revoke(const string &id, int64_t now);
	//! Puts `replacement` in the place of key `id`, which stops at `old_stops_at`. `replacement` needs only its hash
	//! and ID; the rest comes from the old key. `expires_at` overrides the lifetime when it is not 0.
	void Rotate(const string &id, QuackapiApiKeyEntry &replacement, int64_t now, int64_t old_stops_at,
	            int64_t expires_at);

	void RemoveScheme(const string &auth_name);
	void RenameScheme(const string &old_name, const string &new_name);

	//! In the order they were added.
	vector<QuackapiApiKeyEntry> Snapshot();
	vector<QuackapiApiKeyListing> SnapshotListing(int64_t now);

	//! Counts one request against the key's quota and usage. False when the quota is used up; `retry_after` is then
	//! the number of seconds until it starts again.
	static bool Charge(QuackapiApiKeyMeter &meter, const string &route, int64_t now, int64_t &retry_after);
	//! Counts a request that was turned away for another reason.
	static void CountRefused(QuackapiApiKeyMeter &meter, const string &route, int64_t now);

	vector<QuackapiApiKeyUsage> SnapshotUsage();
	//! Totals that changed since the last call.
	vector<QuackapiApiKeyUsage> TakeUnsavedUsage();
	//! Saving these failed: hand them out again next time.
	void MarkUnsaved(const vector<QuackapiApiKeyUsage> &usage);
	//! Totals from an earlier run, added to what was counted since. Usage of unknown keys is ignored.
	void RestoreUsage(const vector<QuackapiApiKeyUsage> &usage, int64_t now);

private:
	vector<QuackapiApiKeyUsage> CollectUsage(const std::function<bool(QuackapiApiKeyMeter::Counter &)> &wanted);
	struct Key {
		QuackapiApiKeyEntry entry;
		shared_ptr<QuackapiApiKeyMeter> meter;
	};

	shared_ptr<Key> FindById(const string &id);
	void Insert(QuackapiApiKeyEntry entry);
	//! Bring the meter in line with a new or changed entry.
	void ApplyEntry(Key &key);

	std::mutex mutex;
	vector<shared_ptr<Key>> keys;
	//! By the first 8 bytes of the hash. The rest is compared in constant time.
	std::unordered_multimap<uint64_t, shared_ptr<Key>> by_hash;
	unordered_map<string, shared_ptr<Key>> by_id;
	unordered_map<string, shared_ptr<QuackapiApiKeyMeter::Quota>> quotas;
};

//! Scopes from text with spaces between them: sorted, once each, one space apart. Throws on a character that OAuth
//! does not allow in a scope.
string QuackapiNormalizeScopes(const string &scopes);
//! `granted` and `required` are separated by spaces. True when every required scope is granted.
bool QuackapiScopesInclude(const string &granted, const string &required);
//! The quoted text after SCOPE in a statement, added to `scopes`. Returns an error message, or an empty string.
string QuackapiConsumeScopes(string &rest, string &scopes);

//! quackapi_create_api_key, quackapi_rotate_api_key, quackapi_add_api_key, quackapi_revoke_api_key,
//! quackapi_api_keys, quackapi_api_key_usage.
void RegisterQuackapiApiKeyFunctions(ExtensionLoader &loader);

} // namespace duckdb
