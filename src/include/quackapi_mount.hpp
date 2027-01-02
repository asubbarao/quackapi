#pragma once

#include "duckdb.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_state.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>

namespace quackapi_httplib {
class Stream;
struct Request;
} // namespace quackapi_httplib

namespace duckdb {

class ExtensionLoader;

//! One target of a mount, as quackapi_mount_targets() lists it.
struct QuackapiMountTargetState {
	string mount;
	string address;
	//! False while requests go to the others.
	bool up = true;
	idx_t open_requests = 0;
	//! Since the mount was created. A request that goes on to the next target counts for both.
	idx_t requests = 0;
	idx_t failures = 0;
	string last_error;
	timestamp_tz_t last_error_at;
};

//! What a server knows about the targets of one mount. Requests that still run keep it after DROP MOUNT.
class QuackapiMountTargets {
public:
	using Clock = std::chrono::steady_clock;
	enum class Failure : uint8_t {
		//! No connection: the request never left.
		UNDELIVERED,
		//! The target may have acted on it.
		UNANSWERED
	};

	//! One request at one target, from its choice until the answer has ended.
	class Attempt {
	public:
		Attempt(shared_ptr<QuackapiMountTargets> targets, idx_t index, bool probe);
		~Attempt();
		Attempt(const Attempt &) = delete;
		Attempt &operator=(const Attempt &) = delete;

		const string &Origin() const;
		const string &Path() const;
		void Answered();
		void Failed(Failure failure, const string &error);

		const idx_t index;

	private:
		shared_ptr<QuackapiMountTargets> targets;
		//! The first request after a time in which the target was left out.
		const bool probe;
		const Clock::time_point started = Clock::now();
	};

	//! `addresses` as in QuackapiMount::target.
	explicit QuackapiMountTargets(const string &addresses);

	//! The target with the fewest open requests, in turn when several have as few. Those that are left out come last,
	//! because one of them may be back. NULL when all were `tried`.
	static unique_ptr<Attempt> Choose(const shared_ptr<QuackapiMountTargets> &targets, const vector<idx_t> &tried);
	//! Asks the targets that were not asked lately for `path`, until `stopped`.
	void CheckHealth(const string &path, const std::function<bool()> &stopped);
	void List(const string &mount, vector<QuackapiMountTargetState> &result);
	idx_t Count() const {
		return targets.size();
	}

private:
	struct Target {
		string address;
		//! 'http://host:port', and the path without a slash at the end.
		string origin, path;
		QuackapiMountTargetState state;
		idx_t unanswered_in_a_row = 0;
		//! How long it is left out; zero while it is not.
		std::chrono::seconds pause {0};
		Clock::time_point out_since, next_try, asked_at;
		//! The last answer to the health path was not a good one.
		bool unhealthy = false;
	};

	static void NoteError(Target &target, const string &error);

	std::mutex mutex;
	vector<Target> targets;
	idx_t turn = 0;
};

vector<QuackapiMountTargetState> QuackapiListMountTargets(DatabaseInstance &db);

//! Asks the health paths of all mounts regularly, for as long as it exists.
class QuackapiMountHealth {
public:
	explicit QuackapiMountHealth(weak_ptr<DatabaseInstance> db);
	~QuackapiMountHealth();

private:
	struct Shared {
		std::mutex mutex;
		std::condition_variable changed;
		std::atomic<bool> stopping {false};
	};
	static void Run(const std::shared_ptr<Shared> &shared, const weak_ptr<DatabaseInstance> &db);
	std::shared_ptr<Shared> shared = std::make_shared<Shared>();
};

//! The answer of the server behind a mount, read as it arrives.
class QuackapiForwardedAnswer {
public:
	virtual ~QuackapiForwardedAnswer() = default;

	int status = 0;
	//! Without the ones that only concern the connection between the two servers.
	vector<std::pair<string, string>> headers;
	string content_type;
	optional_idx length;

	enum class Read : uint8_t { DATA, WAITING, DONE, FAILED };
	//! Appends what has arrived to `out`. WAITING after a tenth of a second without anything.
	virtual Read Next(string &out) = 0;
	//! After a 101: passes bytes on in both directions until one side closes, one side takes nothing for
	//! `stall_seconds`, or `serving` says no. It is asked every tenth of a second. Returns what went to the client.
	virtual idx_t Relay(quackapi_httplib::Stream &client, int64_t stall_seconds,
	                    const std::function<bool()> &serving) = 0;
};

//! `path` is the mount's own path or below it, and holds no "..", which could leave what the mount shows.
bool QuackapiMountCovers(const QuackapiMount &mount, const string &path);

//! Sends one request on to the targets of a mount, without the credential of the scheme `checked` when there is one.
class QuackapiForwarder {
public:
	QuackapiForwarder(const QuackapiMount &mount, const quackapi_httplib::Request &req, const QuackapiAuthResult &auth,
	                  optional_ptr<const QuackapiAuth> checked, const string &request_id, int64_t timeout_ms,
	                  std::function<bool()> stopped);
	~QuackapiForwarder();

	//! The answer, once its headers are there. NULL when no target gave one; `timed_out` says why. Called again after
	//! an answer that broke off, it asks another target if the request may be repeated.
	unique_ptr<QuackapiForwardedAnswer> Send();

	bool timed_out = false;

private:
	unique_ptr<QuackapiForwardedAnswer> SendTo(unique_ptr<QuackapiMountTargets::Attempt> attempt, bool &delivered);

	const QuackapiMount &mount;
	const std::chrono::steady_clock::time_point deadline;
	const std::function<bool()> stopped;
	//! The request without its path below the mount's target.
	struct Outgoing;
	unique_ptr<Outgoing> outgoing;
	vector<idx_t> tried;
	//! How often a target took it and gave no whole answer.
	idx_t deliveries = 0;
};

//! CREATE [OR REPLACE] MOUNT / DROP MOUNT
ParserExtension MountDdlParserExtension();
void RegisterQuackapiMountFunctions(ExtensionLoader &loader);

} // namespace duckdb
