#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <mutex>

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class CatalogSearchPath;
class ClientContext;
class ExtensionLoader;
struct QuackapiRoute;

//! Stands where a secret was.
constexpr const char *QUACKAPI_LEFT_OUT = "[left out]";

//! One request to a route and its answer, with secrets left out.
struct QuackapiRecordedRequest {
	int64_t id = 0;
	int64_t recorded_at_micros = 0;
	string request_id;
	string route;
	string method;
	//! Decoded, without the query.
	string path;
	string query;
	unordered_map<string, string> headers;
	string body;
	//! Whether the route's sign-in accepted it, and what the sign-in said.
	bool signed_in = false;
	unordered_map<string, string> claims;
	int status = 0;
	string answer_type;
	//! Empty with has_answer false when it was too large, or not text. answer_sha256 can still tell a change.
	string answer;
	bool has_answer = false;
	string answer_sha256;
	int64_t answer_bytes = 0;
	string location;
	double duration_ms = 0;
	//! What was left out, for example "header authorization", "body password", "answer token".
	vector<string> left_out;

	idx_t Bytes() const;
};

//! A finished request as the server holds it.
struct QuackapiExchange {
	const QuackapiRoute &route;
	const vector<std::pair<string, string>> &path_params;
	const case_insensitive_map_t<string> &headers;
	const unordered_map<string, string> &claims;
	bool signed_in;
	const string &request_id;
	int64_t received_at_micros;
	string method;
	string path;
	string query;
	const string &body;
	int status;
	string answer_type;
	const string &answer;
	string location;
	double duration_ms;
	//! The header that carries the key or token of the route's sign-in.
	string auth_header;
	//! The query parameter that carries it.
	string auth_query;
};

//! Takes secrets out of one request and its answer. Values found under a secret name are remembered, so that a copy of
//! one elsewhere, such as in an error message, goes too.
class QuackapiRedactor {
public:
	explicit QuackapiRedactor(const vector<string> &extra_names);

	bool IsSecretName(const string &name) const;
	void Remember(const string &value);
	//! More secrets than can be looked for everywhere: the text must not be kept.
	bool TooMany() const;
	//! `where` names the part in left_out: "body", "answer". False when the text is not JSON.
	bool Json(const string &text, const string &where, string &result);
	//! name=value&name=value, percent-encoded. `key_name` is the parameter that carries the API key, if one does.
	string Pairs(const string &text, const string &where, const string &key_name = string());
	//! Remembered values only.
	string Scrub(string text) const;
	//! Any text or bytes: whether it holds a remembered value or talks about secrets.
	bool Mentions(const string &text) const;
	void LeaveOut(const string &where, const string &name);

	vector<string> left_out;

private:
	vector<string> extra_names;
	vector<string> values;
};

//! `path` with the values of the parameters of `pattern` left out that are named like a secret or look like one.
string QuackapiRedactPath(const string &path, const string &pattern);

//! The answer as it is stored: JSON and CSV with secrets left out, other text and bytes only when they hold none.
//! False when it cannot be kept.
bool QuackapiRedactAnswer(QuackapiRedactor &redactor, const string &answer_type, const string &answer, string &result);

//! A Location header as it is stored.
string QuackapiRedactLocation(QuackapiRedactor &redactor, const string &location);

//! What answer_sha256 holds, in hexadecimal.
string QuackapiAnswerHash(const string &answer);

struct QuackapiRecordingOptions {
	//! Empty: every route.
	vector<string> routes;
	//! Names to treat as secret, besides the built-in ones.
	vector<string> secrets;
	int64_t max_bytes = 64 * 1024 * 1024;
	int64_t max_body_bytes = 64 * 1024;
};

struct QuackapiRecordingStatus {
	QuackapiRecordingOptions options;
	bool recording = false;
	int64_t requests = 0;
	int64_t bytes = 0;
	//! Oldest requests removed to stay within max_bytes.
	int64_t dropped = 0;
	//! Not recorded: refused sign-ins, large bodies, and bodies in which secrets cannot be found.
	int64_t skipped = 0;
};

//! The recorded requests of one database, in memory and off until quackapi_record().
class QuackapiRecorder {
public:
	//! Forgets what was recorded before.
	void Start(QuackapiRecordingOptions options);
	void Stop();
	bool Active() const {
		return active.load(std::memory_order_relaxed);
	}
	void Record(const QuackapiExchange &exchange);
	//! Counts a request to `route` that cannot be kept.
	void Skip(const string &route);
	QuackapiRecordingStatus Status() const;
	vector<QuackapiRecordedRequest> Snapshot() const;

private:
	mutable std::mutex mutex;
	std::atomic<bool> active {false};
	QuackapiRecordingStatus status;
	std::deque<QuackapiRecordedRequest> requests;
	int64_t next_id = 1;
};

//! Set on the serve options of an in-process request that quackapi_replay() sends.
struct QuackapiReplayedRequest {
	const QuackapiRecordedRequest *recorded = nullptr;
	//! Asked once the route is known; false means the route must not run.
	std::function<bool(const QuackapiRoute &route)> may_run;
	bool refused = false;
};

//! While alive, every connection opened on this thread starts in the database `name`, so that a replayed request uses
//! a copy. An empty name changes nothing.
class QuackapiReplayDatabase {
public:
	explicit QuackapiReplayDatabase(string name);
	~QuackapiReplayDatabase();
	QuackapiReplayDatabase(const QuackapiReplayDatabase &) = delete;
	QuackapiReplayDatabase &operator=(const QuackapiReplayDatabase &) = delete;

	//! The search path of a connection opened now on this thread.
	static unique_ptr<CatalogSearchPath> SearchPath(ClientContext &context);
	static bool Active();
	static string Name();

private:
	string previous;
};

//! quackapi_record(), quackapi_record_stop(), quackapi_record_status() and quackapi_recorded().
void RegisterQuackapiRecordingFunctions(ExtensionLoader &loader);
//! quackapi_replay().
void RegisterQuackapiReplayFunction(ExtensionLoader &loader);

} // namespace duckdb
