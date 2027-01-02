#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "quackapi_admin.hpp"
#include "quackapi_static.hpp"
#include "quackapi_live.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"
#include "quackapi_edge.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_stages.hpp"
#include "quackapi_openapi.hpp"
#include "quackapi_postgres_call.hpp"
#include "quackapi_reload.hpp"
#include "quackapi_saved.hpp"
#include "quackapi_util.hpp"

namespace quackapi_httplib {
class Server;
struct Request;
struct Response;
namespace ws {
class WebSocket;
} // namespace ws
} // namespace quackapi_httplib

namespace duckdb {
class QueryResult;

class ClientContext;
class Connection;
class DatabaseInstance;
struct QuackapiRouteCall;
struct QuackapiRouteCaller;
class QuackapiQueryDeadline;
class SQLStatement;
struct QuackapiReplayedRequest;
class Value;
struct QuackapiAuthResult;
struct QuackapiAsyncJob;
struct QuackapiAsyncOutcome;
struct QuackapiRoute;
struct QuackapiStream;
struct QuackapiStreamAccess;
struct QuackapiPendingWebSocket;
class QuackapiJobLease;
class QuackapiJobRunner;
struct QuackapiAuth;
struct QuackapiMount;
bool QuackapiInRequest();

//! Goes on with nested work on a thread with more stack (QuackapiStackRunsLow), as part of the same request: what this
//! thread knows about the request goes along.
void QuackapiContinueOnNewStack(const std::function<void()> &work);
void QuackapiLogSqlSubmission(Connection &con, const string &sql, timestamp_t started_at, double duration,
                              const string &origin, bool success, const string &error);

//! Max request body accepted by quackapi (8 MiB). Larger bodies get 413.
static constexpr size_t QUACKAPI_PAYLOAD_MAX_LENGTH = 8ull * 1024ull * 1024ull;
static constexpr int64_t QUACKAPI_MAX_PAYLOAD_MAX_LENGTH = 1024ll * 1024ll * 1024ll;

//! Default HTTP worker thread-pool size (httplib TaskQueue).
static constexpr size_t QUACKAPI_DEFAULT_WORKER_THREADS = 32;
static constexpr int32_t QUACKAPI_DEFAULT_MAX_PENDING_REQUESTS = 10000;
static constexpr size_t QUACKAPI_MAX_WORKER_THREADS = 128;
//! On top of those once all of them hang (QuackapiPoolLimits::reserve).
static constexpr size_t QUACKAPI_RESERVE_THREADS = 16;
//! Default keep-alive max requests per connection.
static constexpr size_t QUACKAPI_DEFAULT_KEEP_ALIVE_MAX = 10000;
//! Default keep-alive idle timeout (seconds).
static constexpr time_t QUACKAPI_DEFAULT_KEEP_ALIVE_TIMEOUT_SEC = 10;
//! Default socket read/write timeout (seconds).
static constexpr time_t QUACKAPI_DEFAULT_IO_TIMEOUT_SEC = 30;

//! Access-log / server log verbosity. Default INFO is informative, not silent.
enum class QuackapiLogLevel : uint8_t {
	SILENT = 0,
	ERROR_LEVEL = 1,
	WARN = 2,
	INFO = 3,
	DEBUG_LEVEL = 4,
};

//! Response compression policy. AUTO negotiates zstd/gzip from Accept-Encoding.
enum class QuackapiCompressionMode : uint8_t { OFF = 0, GZIP = 1, ZSTD = 2, AUTO = 3 };

//! Where finished requests go as OpenTelemetry traces, and how many.
struct QuackapiTraceOptions {
	//! The collector's trace URL. Empty (default): traces are recorded and not sent.
	string endpoint;
	//! Extra request headers, such as the collector's credentials.
	unordered_map<string, string> headers;
	string service_name = "quackapi";
	//! Which release this is. Empty: not said.
	string service_version;
	//! The share of traces that start here to export. A caller's trace follows the caller's choice.
	double sample_rate = 1;
};

//! Serve options (static files, CORS, batteries-included server defaults,
//! response compression). Defaults are correct-by-default for a server
//! process: logging on, health routes on, throughput-oriented DuckDB SETs
//! applied at serve time, and Accept-Encoding compression on (zstd preferred,
//! then gzip). CORS stays off (browser cross-origin blocked) until the
//! operator opts in with cors_origins.
struct QuackapiServeOptions {
	//! Set only for quackapi_request, whose handler runs inside the caller's query.
	QuackapiNesting nesting;
	//! Set only for quackapi_run_route: the claims to run with, in place of a sign-in. Without any, nobody signed in.
	const unordered_map<string, string> *run_as = nullptr;
	//! Set only for a request that quackapi_replay() sends.
	QuackapiReplayedRequest *replay = nullptr;
	string static_dir;
	//! Empty = CORS disabled. "*" = reflect any Origin (or * when no Origin).
	//! Otherwise a comma-separated allow-list of origins.
	string cors_origins;
	QuackapiEdgeOptions edge;
	//! Hard maximum request-body bytes accepted by this server. Defaults to 8 MiB.
	int64_t max_request_bytes = static_cast<int64_t>(QUACKAPI_PAYLOAD_MAX_LENGTH);
	//! Treat downstream socket EOF as cancellation (opt-in; half-close is otherwise legal).
	bool cancel_on_disconnect = false;
	//! Remember each handler's parameters so a repeat request plans its SQL once instead of twice.
	bool handler_cache = true;
	//! Serve /docs, /redoc and /openapi.json.
	bool docs = true;
	QuackapiApiInfo api_info;

	// --- Batteries: logging (ON by default) ---
	//! Access log + server log verbosity. Default INFO.
	QuackapiLogLevel log_level = QuackapiLogLevel::INFO;
	//! Requests at or above this duration are included at WARN level.
	int64_t slow_request_ms = 1000;
	//! Emit one structured access-log line per request (stderr, JSON). Default true.
	bool access_log = true;
	//! When non-empty, append access-log rows to this operator-created table instead
	//! of stderr. The writer falls back to stderr if the table cannot be used.
	string access_log_table;
	//! Header names permitted in the access-log map; empty avoids retaining headers.
	string log_headers;
	//! Preserve the raw query string in the access log after key-based redaction.
	bool log_query = false;
	//! Enable DuckDB built-in QueryLog at serve (CALL enable_logging). Default
	//! **false** when DuckDB logging was not already enabled — per-handler QueryLog
	//! to stdout destroys HTTP throughput. Preserve prior operator logging unless
	//! explicitly overridden; use access_log for ops.
	bool enable_logging = false;
	//! True when the operator supplied the enable_logging named parameter.
	bool enable_logging_explicit = false;
	//! Number of completed TCP requests retained for quackapi_requests().
	//! Zero disables the ring and its allocation.
	int64_t request_ring = 10000;
	QuackapiTraceOptions trace;
	//! Tell every client in a Server-Timing header how long its request took. A stranger could learn from that what the
	//! handler does, for example whether an account exists, so it is off by default.
	bool server_timing = false;

	// --- Batteries: health routes (ON by default) ---
	//! Auto-register GET /health + GET /healthz. Default true.
	bool health_routes = true;

	QuackapiReloadOptions reload;

	// --- Batteries: transport (overridable; sensible server defaults) ---
	//! Requests answered at the same time. 0: QUACKAPI_DEFAULT_WORKER_THREADS, and up to QUACKAPI_MAX_WORKER_THREADS
	//! while slow ones hold those up. A number is exact.
	int32_t worker_threads = 0;
	//! Open SSE streams, WebSockets and streamed answers, each on its own thread besides the workers.
	int32_t max_streams = 1000;
	//! Jobs of ASYNC routes that run at the same time. 0: this server runs no background work and sends no webhooks.
	int32_t job_workers = 2;
	//! Jobs that may wait in the queue of an ASYNC route. Past it the route answers 503.
	int32_t max_queued_jobs = 10000;
	//! Keep-alive max requests per connection. Default 10000.
	int32_t keep_alive_max_count = static_cast<int32_t>(QUACKAPI_DEFAULT_KEEP_ALIVE_MAX);
	//! Keep-alive idle timeout seconds. Default 10.
	int32_t keep_alive_timeout_sec = static_cast<int32_t>(QUACKAPI_DEFAULT_KEEP_ALIVE_TIMEOUT_SEC);
	//! Socket read timeout seconds. Default 30.
	int32_t read_timeout_sec = static_cast<int32_t>(QUACKAPI_DEFAULT_IO_TIMEOUT_SEC);
	//! Socket write timeout seconds. Default 30.
	int32_t write_timeout_sec = static_cast<int32_t>(QUACKAPI_DEFAULT_IO_TIMEOUT_SEC);
	//! How long a stopping server waits for running requests before it cancels them. Below 0: until they are done.
	int32_t drain_timeout_sec = -1;
	//! Query deadline is distinct from socket I/O timeouts. Always finite.
	int64_t query_timeout_ms = 30000;
	int64_t max_response_bytes = 16 * 1024 * 1024;
	//! Connections kept open beyond one per worker. An idle one costs a socket, not a thread.
	int32_t max_pending_requests = QUACKAPI_DEFAULT_MAX_PENDING_REQUESTS;
	//! Let other processes serve the same port (SO_REUSEPORT). Default false: a taken port is an error.
	bool reuse_port = false;
	//! Addresses whose X-Forwarded-For header names the client (trusted_proxies). Empty: believe no one.
	std::vector<std::string> trusted_proxies;
	//! Who the admin page lets in (admin_auth, admin_claim). Without admin_auth there is no page.
	QuackapiAdminOptions admin;

	// --- Batteries: DuckDB SETs applied at serve (overridable) ---
	//! Empty = leave DuckDB memory_limit alone. Else SET memory_limit to it.
	string memory_limit;
	//! Empty = leave DuckDB threads at system default (all cores). Else e.g. "8".
	string threads;
	//! Applied only when preserve_insertion_order_explicit (named param given).
	bool preserve_insertion_order = false;
	bool preserve_insertion_order_explicit = false;
	//! When true (default), SET enable_http_metadata_cache=true for outbound HTTP.
	bool enable_http_metadata_cache = true;

	// --- Batteries: outbound HTTP client (curl_httpfs preferred) ---
	//! Preference: "auto" (default — prefer curl_httpfs, fall back to httplib with
	//! loud reason), "curl" (require curl_httpfs — fail serve if unavailable), or
	//! "httplib" (skip curl_httpfs). Named param / SET quackapi_http_client.
	//! Does NOT touch the inbound httplib SERVER — only the client used by
	//! httpfs / read_* over https.
	string http_client = "auto";
	//! Filled at serve after probe: "curl" or "httplib".
	string http_client_active;
	//! Why active is what it is. Empty when curl is active after a successful
	//! probe. "operator_forced" when operator chose httplib.
	//! "curl_httpfs_unavailable" when auto fell back (never silent).
	string http_client_reason;

	//! Request-id source for X-Request-ID. Always **uuidv7** (C++ core, no SQL)
	//! so the hot path never pays a SELECT per request. Probe may still record
	//! "tsid" only if an operator forces a future path; default is uuidv7.
	string request_id_source;

	// --- Compression (auto by default) ---
	//! AUTO honors Accept-Encoding; GZIP/ZSTD restrict the negotiated coding.
	QuackapiCompressionMode compression = QuackapiCompressionMode::AUTO;
	//! Bodies smaller than this many bytes are left uncompressed (default 1024).
	idx_t compression_min_bytes = 1024;

	// --- Native Postgres (optional; same shape as FastAPI+psycopg) ---
};

//! One completed request, shared by the stderr and table access-log sinks.
struct QuackapiRequestRecord {
	string request_id;
	int64_t received_at_micros;
	string method;
	string path;
	string route_name;
	string route_path;
	int status;
	double duration_ms;
	QuackapiStageTimes stages;
	QuackapiExecutionPath execution_path = QuackapiExecutionPath::NONE;
	int64_t rows_out = -1;
	int64_t bytes_in;
	int64_t bytes_out;
	string client_ip;
	string user_agent;
	string http_version;
	string error_type;
	string error_message;
	string trace_id;
	string span_id;
	string parent_span_id;
	bool sampled = true;
	bool headers_logged = false;
	unordered_map<string, string> headers;
	bool query_logged = false;
	string query;
	//! When it entered the ring, in microseconds since 1970, and later than the one before it.
	int64_t seq = 0;
};

struct QuackapiTelemetryStatus {
	string sink;
	string target;
	idx_t queued = 0;
	idx_t exported_total = 0;
	idx_t dropped_total = 0;
	string last_error;
	int64_t last_export_age_ms = -1;
};

class QuackapiTelemetrySink {
public:
	virtual ~QuackapiTelemetrySink() = default;

	virtual void Enqueue(const QuackapiRequestRecord &record) = 0;
	//! Waits until the requests so far are exported. It may outlive the sink. Empty when nothing ever waits.
	virtual std::function<void()> PendingFlush() = 0;
	virtual void Flush() = 0;
	virtual QuackapiTelemetryStatus Status() const = 0;
};

//! Fixed storage keeps request recording bounded while the mutex makes snapshots
//! safe without holding the request path behind a reader's work.
class QuackapiRequestRing {
public:
	explicit QuackapiRequestRing(size_t capacity) : records(capacity) {
	}

	//! Swaps the record in, so the lock covers no allocation; `record` leaves with the evicted one.
	void Push(QuackapiRequestRecord &record) {
		std::lock_guard<std::mutex> lock(mutex);
		if (records.empty()) {
			return;
		}
		// A clock, not a counter, so that a reader's place outlives the server and the process.
		last_seq = MaxValue(last_seq + 1, Timestamp::GetCurrentTimestamp().value);
		record.seq = last_seq;
		std::swap(records[head], record);
		head = (head + 1) % records.size();
		if (count < records.size()) {
			count++;
		}
	}

	//! The requests with a `seq` above `after`, oldest first.
	std::vector<QuackapiRequestRecord> Snapshot(int64_t after = 0) const {
		std::lock_guard<std::mutex> lock(mutex);
		std::vector<QuackapiRequestRecord> result;
		const auto size = records.size();
		size_t newer = 0;
		while (newer < count && records[(head + size - newer - 1) % size].seq > after) {
			newer++;
		}
		result.reserve(newer);
		for (size_t i = newer; i > 0; i--) {
			result.push_back(records[(head + size - i) % size]);
		}
		return result;
	}

private:
	std::vector<QuackapiRequestRecord> records;
	mutable std::mutex mutex;
	size_t head = 0;
	size_t count = 0;
	int64_t last_seq = 0;
};

//! How loaded one server is, as quackapi_servers() lists it. -1 where the platform's pool cannot tell.
struct QuackapiServerLoad {
	string host;
	int port = 0;
	string http_client;
	string http_client_reason;
	int64_t workers = 0;
	int64_t busy_workers = 0;
	int64_t open_connections = -1;
	int64_t waiting_requests = -1;
	int64_t rejected_connections = -1;
	//! Open SSE streams, WebSocket sessions and streamed answers.
	int64_t streaming_sessions = 0;
	//! Microseconds since 1970.
	int64_t started_at_micros = 0;
};

//! Parse log_level named param / setting. Accepts silent|error|warn|info|debug
//! (case-insensitive). Unknown → INFO.
QuackapiLogLevel ParseQuackapiLogLevel(const string &raw);
//! The trusted_proxies option as addresses; throws when one is not an IP address.
std::vector<std::string> ParseQuackapiTrustedProxies(const Value &value);

//! REST sidecar that dispatches requests to routes in QuackapiState.
//!
//! Why a sidecar (architecture C): the core quack HttpQuackServer hardcodes
//! only GET `/`, OPTIONS `/quack`, POST `/quack` (duckdb-quack
//! src/quack_http_server.cpp) and exposes no path-registration hook. Plain
//! curl REST therefore cannot ride quack's listener without an upstream change.
//!
//! Lifecycle, bind discipline, and stop semantics intentionally mirror
//! HttpQuackServer / QuackServer (StopAccepting vs Close, synchronous
//! bind_to_port, detached destroy) so this file would read as a natural
//! chapter of duckdb-quack if a route hook were ever added.
//! Who an address belongs to, for limits: an IPv4 address itself, and the first half of an IPv6 address.
string QuackapiClientNetwork(const string &address);

class QuackapiHttpServer {
public:
	//! opts.static_dir: optional directory of files for unrouted GETs.
	//! opts.cors_origins: empty (default) = CORS off; "*" or list enables CORS
	//! headers on responses and automatic OPTIONS preflight.
	//! When bind_and_listen is false, no TCP socket is opened — only in-process
	//! Dispatch (quackapi_request) is supported.
	QuackapiHttpServer(DatabaseInstance &db, const string &host, int port, const QuackapiServeOptions &opts,
	                   bool bind_and_listen = true);
	~QuackapiHttpServer();

	//! Close the listener socket only; safe from a request-handler thread.
	//! Mirrors QuackServer::StopAccepting (quack_server.hpp).
	void StopAccepting();
	//! Stop accepting AND join listener threads. Must not be called from a
	//! worker thread (httplib's listen teardown joins all workers).
	//! Mirrors QuackServer::Close.
	void Close();
	//! Without a drain time, Drain() cancels running requests at once instead of leaving them as long as they take.
	void DoNotWaitForRequests() {
		cancel_requests = true;
	}
	//! Gives running requests the drain time to finish, then cancels their queries. Call after StopAccepting.
	void Drain();
	//! Same handler path as the TCP server — for quackapi_request() tests.
	void Dispatch(const quackapi_httplib::Request &req, quackapi_httplib::Response &res);
	//! Calls routes by name through the same handler path.
	QuackapiRouteCaller RouteCaller(DatabaseInstance &db, bool keep_refusals = false);
	//! /health and /healthz, unless a route of the user's has taken the path.
	bool AnswersHealth(const quackapi_httplib::Request &req) const;
	//! trusted_hosts and https_redirect. True when `res` holds the answer.
	bool RefuseAtEdge(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) const;

	const string &Host() const {
		return host;
	}
	int Port() const {
		return port;
	}
	weak_ptr<DatabaseInstance> Database() const {
		return db_ptr;
	}
	const QuackapiServeOptions &Options() const {
		return options;
	}
	//! Copy the retained records oldest-first while holding only the ring lock.
	std::vector<QuackapiRequestRecord> SnapshotRequests(int64_t after = 0) const;
	//! Requests in progress and per-route counters.
	QuackapiLive &Live() {
		return live;
	}
	QuackapiServerLoad Load();
	//! Keep per-sink counters queryable without exposing sink ownership to the registry.
	std::vector<QuackapiTelemetryStatus> SnapshotTelemetryStatus() const;
	//! Calls that wait until the requests so far are exported. They may outlive the server; some are empty.
	std::vector<std::function<void()>> PendingTelemetryFlushes() const;
	//! Compatibility counter used by /healthz.
	idx_t AccessLogOverflowCount() const;

private:
	friend struct QuackapiRequestRun;
	static void ListenThread(QuackapiHttpServer *server);
	//! `keep_refusals` is for callers that read an error's own "detail": below 500, no error handler replaces it.
	void HandleRequest(const quackapi_httplib::Request &req, quackapi_httplib::Response &res,
	                   bool keep_refusals = false);
	//! On every way out of HandleRequest: limits, headers, compression and the access log.
	void FinishRequest(struct QuackapiRequestRun &run);
	//! The stages of HandleRequest, in order. The request state they share is defined in quackapi_server.cpp.
	bool ServeBuiltInRoute(struct QuackapiRequestRun &run);
	bool ServeGraphql(struct QuackapiRequestRun &run);
	bool MatchJob(struct QuackapiRequestRun &run);
	bool MatchRoute(struct QuackapiRequestRun &run);
	bool ServeStream(struct QuackapiRequestRun &run);
	bool ServeRoute(struct QuackapiRequestRun &run);
	bool RouteHangs(const string &route_name);
	//! The stages of ServeRoute. Each calls the next; true means the request was answered and finished.
	bool StartRoute(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	//! Writes the body to disk for a route that wants it there. False: answered with what was wrong, but not finished.
	bool ReceiveBody(struct QuackapiRequestRun &run, const string &media);
	//! In place of the later stages: GET /jobs/<id>, a route with IDEMPOTENT, and a route with ASYNC.
	bool ServeJob(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	bool ServeIdempotentRoute(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	bool SubmitJob(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	//! One attempt at the handler of an ASYNC route, on a background worker.
	QuackapiAsyncOutcome RunAsyncJob(const shared_ptr<DatabaseInstance> &db, const QuackapiRoute &definition,
	                                 const QuackapiAsyncJob &job, QuackapiJobLease &lease);
	bool CollectRouteParameters(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	bool PrepareRouteHandler(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	bool BindRouteParameters(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	bool AnswerFromCache(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	bool ServeStaticFolder(struct QuackapiRequestRun &run);
	unique_ptr<QueryResult> AnswerThenCommit(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route,
	                                         const std::function<unique_ptr<QueryResult>()> &execute);
	bool ExecuteRouteHandler(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	bool StreamRouteRows(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	bool SendInPieces(struct QuackapiRequestRun &run, shared_ptr<class QuackapiBodySource> source,
	                  shared_ptr<void> place, string first, bool more);
	bool WriteRouteResponse(struct QuackapiRequestRun &run, struct QuackapiRouteRun &route);
	//! Whether a handler that met a write conflict must not run again: no time, no client or no server is left.
	bool StopsRetrying(const struct QuackapiRouteRun &route) const;
	//! Runs a registered route for the protocols that offer routes under another shape.

	//! Answer a request to /mcp when some route is an MCP TOOL. Returns false when it is not MCP's to answer.
	bool HandleMcp(const quackapi_httplib::Request &req, quackapi_httplib::Response &res);
	//! Answer a request to an endpoint of CREATE AUTH ... AS OAUTH SERVER. Returns false when there is none.
	bool HandleOAuth(const quackapi_httplib::Request &req, quackapi_httplib::Response &res);
	//! Request ID, CORS, compression and the access log for these two.
	void FinishOwnEndpoint(const quackapi_httplib::Request &req, quackapi_httplib::Response &res,
	                       struct QuackapiRequestEntry &entry, bool log);
	//! Before a WebSocket upgrade: match a WS stream, check policy/Origin and bind
	//! its parameters. Returns true after answering 4xx over HTTP instead.
	bool RejectWebSocket(const quackapi_httplib::Request &req, quackapi_httplib::Response &res);
	//! After the upgrade: run the stream's SELECT and send each row as a text frame.
	void HandleWebSocket(const quackapi_httplib::Request &req, quackapi_httplib::ws::WebSocket &ws);
	//! Rewrites an error body when the server answers with problem details.
	void ApplyErrorFormat(const quackapi_httplib::Request &req, quackapi_httplib::Response &res);
	const string &Origins(const string &route_cors) const {
		return route_cors.empty() ? cors_origins : route_cors;
	}
	bool OriginAllowed(const quackapi_httplib::Request &req, const string &route_cors) const;
	bool OriginNamed(const quackapi_httplib::Request &req, const string &route_cors) const;
	//! Every credential check of the server goes through here.
	QuackapiAuthResult Authenticate(DatabaseInstance &db, const string &require_auth,
	                                const quackapi_httplib::Request &req, const case_insensitive_map_t<string> &headers,
	                                const string &route_cors = string(), bool optional = false) const;
	bool ServeMount(QuackapiRequestRun &run, const QuackapiMount &mount);
	//! Passes a WebSocket on to the server behind a mount, until it ends. False when `res` holds a refusal.
	bool ServeMountSocket(DatabaseInstance &db, const QuackapiMount &mount, QuackapiPendingWebSocket &pending,
	                      const quackapi_httplib::Request &req, quackapi_httplib::Response &res, bool &let_in);
	//! Checks REQUIRE and SCOPE of a mount. False when `res` holds a refusal. `checked` is set when the credential must
	//! not go further.
	bool LetIntoMount(DatabaseInstance &db, const QuackapiMount &mount, const quackapi_httplib::Request &req,
	                  quackapi_httplib::Response &res, QuackapiAuthResult &auth,
	                  unique_ptr<QuackapiAuth> &checked) const;
	//! Whether this server decides about other sites here. Behind a mount without CORS, the other server does.
	bool AnswersCors(const string &route_cors) const;
	//! Whether an answer that nobody waits for any more ends early.
	bool WatchesClient(const quackapi_httplib::Request &req) const;
	void WatchMountHealth();
	//! Answers a request that httplib refused while it read it, so that no route ever saw it.
	void AnswerUnreadRequest(const quackapi_httplib::Request &req, quackapi_httplib::Response &res);
	bool AnswerFailure(const quackapi_httplib::Request &req, quackapi_httplib::Response &res,
	                   const QuackapiRequestEntry &entry, const string &tenant) const;
	bool OpenStream(DatabaseInstance &db, const QuackapiStream &stream, const quackapi_httplib::Request &req,
	                const vector<std::pair<string, string>> &path_params, const string &request_id,
	                QuackapiStreamAccess &access, quackapi_httplib::Response &res, bool &own_answer) const;
	void RecordRefusal(DatabaseInstance &db, const QuackapiRequestEntry &entry, const string &group,
	                   const quackapi_httplib::Request &req, int status,
	                   const vector<std::pair<string, string>> &path_params, const QuackapiAuthResult *auth) const;
	//! One of the max_streams, free again once the last copy is gone. Null when all are taken.
	shared_ptr<void> TakeStreamPlace();
	void CloseStream(DatabaseInstance &db, QuackapiStreamAccess &access, int status) const;
	//! `route_cors` is what the route or stream says about CORS; empty leaves it to the server's cors_origins.
	void ApplyCorsHeaders(const quackapi_httplib::Request &req, quackapi_httplib::Response &res,
	                      const string &route_cors = string());
	//! Hand one finished request to the log sinks and the request ring.
	void EmitAccessLog(QuackapiRequestRecord entry);
	void ExportAccessLog(const QuackapiRequestRecord &entry);
	void MaybeCompressResponse(const quackapi_httplib::Request &req, quackapi_httplib::Response &res);
	//! Choose a route-specific payload ceiling after headers arrive and before httplib reads the body.
	void SetRequestPayloadLimit(quackapi_httplib::Request &req) const;

	weak_ptr<DatabaseInstance> db_ptr;
	//! Of its own, because the last request may end after the database.
	const std::shared_ptr<QuackapiDefinitionGate> definition_gate;
	string host;
	int port;
	string cors_origins;
	QuackapiServeOptions options;
	//! The folder of static_dir. Its directory is empty without one.
	QuackapiStaticFolder static_root;
	std::chrono::steady_clock::time_point started_at;
	const int64_t started_at_micros = Timestamp::GetCurrentTimestamp().value;
	QuackapiCompressionMode compression = QuackapiCompressionMode::AUTO;
	idx_t compression_min_bytes = 1024;
	unique_ptr<quackapi_httplib::Server> server;
	std::vector<std::thread> listen_threads;
	std::atomic<bool> cancel_requests {false};
	//! SQLite files that requests of this server leave open for the next request.
	QuackapiOpenFiles open_files;
	std::atomic<bool> is_running {false};
	std::atomic<idx_t> open_streams {0};
	idx_t stream_limit = 1;
	unique_ptr<QuackapiRequestRing> request_ring;
	QuackapiLive live;
	//! The access log. Obeys access_log and log_level.
	std::vector<unique_ptr<QuackapiTelemetrySink>> telemetry_sinks;
	unique_ptr<QuackapiTelemetrySink> trace_sink;
	unique_ptr<QuackapiUsageSaver> usage_saver;
	std::mutex mount_health_mutex;
	unique_ptr<class QuackapiMountHealth> mount_health;
	//! Last, so that its threads end before what they use.
	unique_ptr<QuackapiJobRunner> job_runner;
	//! With reload := '<file>'.
	unique_ptr<QuackapiReloader> reloader;
};

struct QuackapiRoute;

//! How a route's handler runs, and why. No path: it cannot run, and the reason says so.
struct QuackapiHandlerPath {
	QuackapiExecutionPath path = QuackapiExecutionPath::NONE;
	string reason;
};

//! Plans the handler as a request would, with sample values, and runs nothing.
QuackapiHandlerPath QuackapiDescribeHandler(DatabaseInstance &db, const QuackapiRoute &route);

//! In-process HTTP-shape invoke (no TCP). Builds a Request, runs Dispatch, returns
//! status + body + response headers. path may include ?query.
//! Optional body for POST/PUT/PATCH (Content-Type application/json when non-empty).
//! req_headers: optional request headers (e.g. X-Request-ID, Accept, Authorization).
//! headers_out: response header map (first value per name; case as httplib stores it).
void QuackapiInProcessRequest(DatabaseInstance &db, const string &method, const string &path, const string &body,
                              int &status_out, string &body_out, string &content_type_out,
                              const unordered_map<string, string> *req_headers = nullptr,
                              unordered_map<string, string> *headers_out = nullptr,
                              const QuackapiServeOptions *request_options = nullptr);

//! Sends the recorded request in options.replay through the same handler path, signed in as it was.
void QuackapiSendRecorded(DatabaseInstance &db, const QuackapiServeOptions &options, int &status, string &answer_type,
                          string &answer, string &location);

//! Runs the route with these JSON arguments ("" = none) for options.run_as, and returns its answer. Throws when that is
//! an error.
string QuackapiRunRoute(DatabaseInstance &db, const QuackapiRouteCall &route, const string &arguments,
                        const QuackapiServeOptions &options);

//! What an exec route (`AS $sql`) with default STATUS/FORMAT/ENVELOPE answers for one SQL text.
struct QuackapiExecResponse {
	int status = 200;
	string body;
	vector<std::pair<string, string>> headers;
	idx_t rows = 0;
	//! Native result schema and rows for local exec receipts; NULL for failures.
	QuackapiTypedResult typed_result;
};

//! Run every statement of `sql` on `con` in order; the last one answers. Used by an
//! exec route with default STATUS/FORMAT/ENVELOPE and by quackapi_selfdispatch(). A failed
//! statement is 422 on `loc`.`param`, or 504 when `deadline` expired first. Past the
//! deadline the answer is 504, and a body over `max_response_bytes` is 507. When
//! `cancelled` answers true before a statement, that statement and the rest never run.
QuackapiExecResponse QuackapiExecSql(Connection &con, const string &sql, idx_t max_response_bytes,
                                     const QuackapiQueryDeadline &deadline, const string &loc, const string &param,
                                     const std::function<bool()> &cancelled = nullptr, bool collect_typed_rows = false,
                                     const string &origin = "quackapi");
//! Why SQL inside a call or a request cannot run this statement, or nothing when it can. It cannot change DuckDB's
//! thread counts, because DuckDB would then wait for the thread that runs it.
string QuackapiNestedStatementError(const SQLStatement &statement);
//! The 504 an exec route answers past its deadline.
QuackapiExecResponse QuackapiExecTimeoutResponse();
//! The 403 an exec route answers while any row access or masking policy is bound.
QuackapiExecResponse QuackapiExecPolicyDeniedResponse();
//! Serialize a completed native query handle without executing the SQL again.
QuackapiExecResponse QuackapiExecResult(QueryResult &result, idx_t max_response_bytes, bool collect_typed_rows = false);
QuackapiExecResponse QuackapiExecErrorResponse(const string &error);

//! SET threads for quackapi_serve(threads := …). Call it while binding, never while executing: a changed thread count
//! makes DuckDB join and relaunch every scheduler worker at the end of the SET, and the table function's body runs on
//! one of them, which would then join itself ("Resource deadlock avoided", or std::terminate). The binder runs on the
//! thread that sent the query. Throws when DuckDB refuses the value.
void ApplyQuackapiServeThreads(ClientContext &context, const string &threads);

//! Apply batteries-included DuckDB SETs / logging at quackapi_serve() time.
//! Overridable via QuackapiServeOptions; never disables safety features.
//! Returns a human-readable summary of what was applied (for docs / debugging).
string ApplyQuackapiServerDefaults(ClientContext &context, QuackapiServeOptions &opts);

//! Auto-register GET /health + GET /healthz into the route registry (OR REPLACE
//! reserved names). When opts.health_routes is false, drops those reserved
//! routes so a prior serve(true) → stop → serve(false) does not leave them.
void RegisterQuackapiHealthRoutes(DatabaseInstance &db, const QuackapiServeOptions &opts);

//! Probe community tsid extension once; set opts.request_id_source to "tsid" or
//! "uuidv7". Compose-only (LOAD); never fails serve.
void ProbeQuackapiRequestIdSource(DatabaseInstance &db, QuackapiServeOptions &opts);

//! TCP connect probe: true when host:port accepts a connection (any HTTP
//! response, including 404). Used by quackapi_wait for readiness.
bool QuackapiPortIsAccepting(const string &host, int port, int connect_timeout_ms = 200);

} // namespace duckdb
