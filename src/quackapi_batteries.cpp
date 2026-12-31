#include "quackapi_server.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension_install_info.hpp"
#include "duckdb/main/http/http_util.hpp"
#include "duckdb/main/query_result.hpp"

#include "quackapi_memory.hpp"
#include "quackapi_state.hpp"

#include "httplib.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

namespace duckdb {

QuackapiLogLevel ParseQuackapiLogLevel(const string &raw) {
	auto lower = StringUtil::Lower(raw);
	StringUtil::Trim(lower);
	if (lower == "silent" || lower == "off" || lower == "none") {
		return QuackapiLogLevel::SILENT;
	}
	if (lower == "error") {
		return QuackapiLogLevel::ERROR_LEVEL;
	}
	if (lower == "warn" || lower == "warning") {
		return QuackapiLogLevel::WARN;
	}
	if (lower == "debug" || lower == "trace" || lower == "verbose") {
		return QuackapiLogLevel::DEBUG_LEVEL;
	}
	if (!lower.empty() && lower != "info") {
		throw InvalidInputException("log_level must be silent, error, warn, info or debug, not \"%s\"", raw);
	}
	return QuackapiLogLevel::INFO;
}

static const char *LogLevelDuckDBName(QuackapiLogLevel level) {
	switch (level) {
	case QuackapiLogLevel::SILENT:
	case QuackapiLogLevel::ERROR_LEVEL:
		return "ERROR";
	case QuackapiLogLevel::WARN:
		return "WARNING";
	case QuackapiLogLevel::DEBUG_LEVEL:
		return "DEBUG";
	case QuackapiLogLevel::INFO:
	default:
		return "INFO";
	}
}

static bool RunSet(Connection &con, const string &sql, string &err_out) {
	auto res = con.Query(sql);
	if (res->HasError()) {
		err_out = res->GetError();
		return false;
	}
	return true;
}

void ApplyQuackapiServeThreads(ClientContext &context, const string &threads) {
	// Accept bare int or quoted.
	const bool all_digit = std::all_of(threads.begin(), threads.end(), [](char c) { return c >= '0' && c <= '9'; });
	const auto sql = all_digit ? StringUtil::Format("SET threads = %s", threads)
	                           : StringUtil::Format("SET threads TO '%s'", StringUtil::Replace(threads, "'", "''"));
	Connection con(*context.db);
	string err;
	if (!RunSet(con, sql, err)) {
		throw InvalidInputException("quackapi_serve: threads := '%s': %s", threads, err);
	}
}

//! The connection pools of one of DuckDB's database extensions, and what it calls their settings.
struct DatabasePools {
	const char *title;
	const char *extension;
	const char *acquire_mode;
	const char *size;
	const char *lifetime;
	//! What it runs before and after every use of a connection, or nullptr when that is nothing by default.
	const char *health_check;
};

static constexpr DatabasePools POSTGRES_POOLS = {"Postgres",
                                                 "postgres",
                                                 "pg_pool_acquire_mode",
                                                 "pg_pool_max_connections",
                                                 "pg_pool_max_lifetime_millis",
                                                 "pg_pool_health_check_query"};
static constexpr DatabasePools MYSQL_POOLS = {
    "MySQL", "mysql", "mysql_pool_acquire_mode", "mysql_pool_size", "mysql_pool_connection_max_lifetime_millis",
    nullptr};

//! How long a connection to another database is used before a new one takes its place: ten minutes.
static constexpr const char *POOLED_LIFETIME_MILLIS = "600000";

//! Fit the connection pools of attached databases to a server.
static void TunePools(Connection &con, const QuackapiServeOptions &opts, const DatabasePools &pools,
                      vector<string> &applied) {
	string err;
	const string configure = string(pools.extension) + "_configure_pool";
	// WHY: the pool keeps 1.5 connections per core, sized for a few parallel scans. A server with more concurrent
	// requests than that opens a new connection and logs in for most of them, because a connection
	// returned to a full pool is closed. In the 'force' mode the number only says how many connections to keep,
	// so raising it never opens one more. In the other modes it is a limit someone chose: leave it.
	// Two per worker: QuackapiKeptConnections holds up to half of them back for the handlers that are one
	// postgres_query or mysql_query call, and the other half is for every other request.
	const auto wanted =
	    2 * (opts.worker_threads > 0 ? opts.worker_threads : static_cast<int32_t>(QUACKAPI_DEFAULT_WORKER_THREADS));

	struct Change {
		string setting;
		string argument;
		string value;
		//! Of current_setting('x') or of a pool's column.
		string when;
		string pool_when;
	};
	auto setting = [](const char *name) {
		return string("current_setting('") + name + "')";
	};
	vector<Change> changes;
	const auto too_small = StringUtil::Format(" BETWEEN 1 AND %d", wanted - 1);
	changes.push_back({pools.size, "max_connections", std::to_string(wanted),
	                   setting(pools.acquire_mode) + " = 'force' AND " + setting(pools.size) + too_small,
	                   "acquire_mode = 'force' AND max_connections" + too_small});
	// WHY: a busy connection was never replaced, so after a switch to another host under the same name the server went
	// on reading the old one for as long as that ran.
	changes.push_back({pools.lifetime, "max_lifetime_millis", POOLED_LIFETIME_MILLIS, setting(pools.lifetime) + " = 0",
	                   "coalesce(max_lifetime_millis, 0) = 0"});
	if (pools.health_check) {
		// WHY: each request pinged the database with this query up to four times. A connection that died while idle
		// shows at its first statement instead, where the request takes another connection.
		const string pinged = " = 'SELECT 1'";
		changes.push_back({pools.health_check, "health_check_query", "''", setting(pools.health_check) + pinged,
		                   "health_check_query" + pinged});
	}

	vector<string> settings_due, pool_due;
	for (auto &change : changes) {
		settings_due.push_back("coalesce(" + change.when + ", false)");
		pool_due.push_back("coalesce(" + change.pool_when + ", false)");
	}
	auto settings = con.Query("SELECT " + StringUtil::Join(settings_due, ", "));
	if (settings->HasError() || settings->RowCount() != 1) {
		return; // The extension is not loaded.
	}
	// Databases attached after this inherit the settings.
	auto due = settings->Fetch();
	for (idx_t i = 0; i < changes.size(); i++) {
		if (due->GetValue(i, 0).GetValue<bool>()) {
			RunSet(con, "SET GLOBAL " + changes[i].setting + " = " + changes[i].value, err);
		}
	}

	auto attached = con.Query("SELECT catalog_name, " + StringUtil::Join(pool_due, ", ") + " FROM " + configure + "()");
	if (attached->HasError()) {
		return;
	}
	auto rows = attached->Collection().GetRows();
	for (idx_t row = 0; row < rows.size(); row++) {
		auto name = rows.GetValue(0, row).ToString();
		string arguments;
		for (idx_t i = 0; i < changes.size(); i++) {
			if (rows.GetValue(i + 1, row).GetValue<bool>()) {
				arguments += ", " + changes[i].argument + " := " + changes[i].value;
			}
		}
		if (arguments.empty()) {
			continue;
		}
		if (RunSet(con, "FROM " + configure + "(catalog_name := " + Value(name).ToSQLString() + arguments + ")", err)) {
			applied.push_back(string(pools.extension) + " pool " + name + arguments +
			                  " (WHY: keep two connections per worker, follow the host name when it moves to another "
			                  "server, and don't ping before and after every use)");
		} else {
			fprintf(stderr, "quackapi: could not configure the %s pool of %s: %s\n", pools.title, name.c_str(),
			        err.c_str());
		}
	}
}

static void SetUpLogging(ClientContext &context, Connection &con, const QuackapiServeOptions &opts,
                         vector<string> &applied) {
	// DuckDB's own logging is off unless it was on already.
	// WHY: QueryLog-per-handler-SQL to stdout is a multi-ms tax under load and
	// serializes workers. HTTP ops use access_log (structured stderr). Opt in
	// with enable_logging:=true when debugging query plans / errors; preserve an
	// operator-enabled logger unless enable_logging:=false was explicit.
	string err;
	const auto log_config = context.db->GetLogManager().GetConfig();
	if (opts.enable_logging && opts.log_level != QuackapiLogLevel::SILENT) {
		const char *level = LogLevelDuckDBName(opts.log_level);
		// Prefer CALL enable_logging (current DuckDB API) — sets storage + level.
		auto call = con.Query(StringUtil::Format("CALL enable_logging(level:='%s', storage:='stdout')", level));
		if (call->HasError()) {
			// Fall back to SET surface if CALL signature differs.
			RunSet(con, "SET enable_logging = true", err);
			RunSet(con, StringUtil::Format("SET logging_level = '%s'", level), err);
			RunSet(con, "SET logging_storage = 'stdout'", err);
			applied.push_back(StringUtil::Format("enable_logging=true logging_level=%s logging_storage=stdout "
			                                     "(WHY: built-in query/error capture for server ops; CALL failed: %s)",
			                                     level, call->GetError()));
		} else {
			applied.push_back(StringUtil::Format("CALL enable_logging(level:='%s', storage:='stdout') "
			                                     "(WHY: DuckDB built-in logger ON — queries + errors to stdout)",
			                                     level));
		}
		// Deprecated but still present: keep HTTP client logging on (already true
		// by default on v1.5.4 — re-assert for older forks).
		if (RunSet(con, "SET enable_http_logging = true", err)) {
			applied.push_back("enable_http_logging=true (WHY: outbound HTTP client request log; "
			                  "deprecated DuckDB setting, still effective)");
		}
	} else if (log_config.enabled && !opts.enable_logging_explicit) {
		applied.push_back("enable_logging=<operator/prior> (WHY: non-clobber; left alone)");
		if (log_config.enabled_log_types.find("QueryLog") != log_config.enabled_log_types.end()) {
			fprintf(stderr,
			        "quackapi: WARN DuckDB QueryLog is enabled; per-request logging can reduce HTTP throughput\n");
		}
	} else {
		// Force OFF when logging was not already enabled, or when the operator
		// explicitly requested false; QueryLog serializes every handler SQL.
		if (RunSet(con, "SET enable_logging = false", err)) {
			applied.push_back("enable_logging=false (WHY: default — QueryLog-per-request kills HTTP RPS; "
			                  "opt in with enable_logging:=true; use access_log for ops)");
		} else {
			applied.push_back(StringUtil::Format("enable_logging=<could not disable: %s>", err));
		}
		RunSet(con, "SET enable_http_logging = false", err);
	}
}

//! How long a download server gets to show that it is there.
static constexpr int EXTENSION_SERVER_SECONDS = 3;

//! Whether the server of DuckDB's own extensions, or its backup, answers. INSTALL asks each of them four times, with up
//! to 30 seconds for each, which would hold up every start on a host without internet access. http_retries and
//! http_timeout would shorten that, but they are settings of httpfs, which is what is missing here.
static bool ExtensionServerAnswers(ClientContext &context) {
	const auto repository = ExtensionRepository::GetDefaultRepository(context).path;
	if (!StringUtil::StartsWith(repository, "http://")) {
		return true; // A directory, or a server that only httpfs can ask. INSTALL finds out.
	}
	struct Answer {
		std::mutex mutex;
		std::condition_variable changed;
		idx_t waiting = 0;
		bool reached = false;
	};
	auto answer = std::make_shared<Answer>();
	for (auto &server : {repository, ExtensionRepository::TryGetBackupRepositoryUrl(repository)}) {
		if (server.empty()) {
			continue;
		}
		string origin, path;
		HTTPUtil::DecomposeURL(server + "/", path, origin);
		auto params = HTTPUtil::Get(*context.db).InitializeParameters(context, server);
		auto client = std::make_shared<quackapi_httplib::Client>(origin);
		client->set_connection_timeout(EXTENSION_SERVER_SECONDS);
		client->set_read_timeout(EXTENSION_SERVER_SECONDS);
		if (!params->http_proxy.empty()) {
			client->set_proxy(params->http_proxy, static_cast<int>(params->http_proxy_port));
			if (!params->http_proxy_username.empty()) {
				client->set_proxy_basic_auth(params->http_proxy_username, params->http_proxy_password);
			}
		}
		answer->waiting++;
		// Not joined: looking up a name can take longer than anyone wants to wait.
		std::thread([answer, client]() {
			auto response = client->Head("/");
			std::lock_guard<std::mutex> guard(answer->mutex);
			answer->reached |= response && response->status < 500;
			answer->waiting--;
			answer->changed.notify_all();
		}).detach();
	}
	std::unique_lock<std::mutex> guard(answer->mutex);
	answer->changed.wait_for(guard, std::chrono::seconds(EXTENSION_SERVER_SECONDS),
	                         [&]() { return answer->reached || answer->waiting == 0; });
	return answer->reached;
}

//! Loads curl_httpfs, installing it when it has to. False with the reason in `failure`.
static bool LoadCurlHttpfs(Connection &con, bool give_up_offline, string &failure) {
	// Best-effort: ensure core httpfs first (curl_httpfs is 100% compatible
	// with it and usually loads it, but explicit order matches the README).
	// httpfs failure is non-fatal here — curl_httpfs may still provide the layer.
	string ignored;
	const bool has_httpfs = RunSet(con, "LOAD httpfs", ignored);
	if (RunSet(con, "LOAD curl_httpfs", failure)) {
		return true;
	}
	if (!has_httpfs) {
		if (give_up_offline && !ExtensionServerAnswers(*con.context)) {
			failure = "The server that DuckDB downloads extensions from does not answer";
			return false;
		}
		RunSet(con, "INSTALL httpfs", ignored) && RunSet(con, "LOAD httpfs", ignored);
	}
	if (give_up_offline) {
		// Only for this connection. There is a backup server, which is the second try.
		RunSet(con, "SET SESSION http_retries = 0", ignored);
		RunSet(con, StringUtil::Format("SET SESSION http_timeout = %d", EXTENSION_SERVER_SECONDS), ignored);
	}
	return RunSet(con, "INSTALL curl_httpfs FROM community", failure) && RunSet(con, "LOAD curl_httpfs", failure);
}

static void ChooseHttpClient(Connection &con, QuackapiServeOptions &opts, vector<string> &applied) {
	// Outbound HTTP client: prefer curl_httpfs (pooled libcurl + HTTP/2 + async).
	// WHY: routes that read remote https (read_json/read_parquet/read_csv/read_text)
	// or proxy upstream APIs collapse under concurrency on DuckDB's default
	// per-request httplib client. curl_httpfs is a drop-in httpfs client layer.
	// CLIENT only — does not replace the inbound httplib SERVER.
	// Platform matrix (community description.yml excluded_platforms): unavailable on
	// wasm_* and windows_*; available on linux_* and osx_*.
	//
	// Preference semantics:
	//   auto    — prefer curl_httpfs; fall back to httplib with LOUD reason on
	//             healthz / quackapi_servers() / stderr (never silent)
	//   curl    — REQUIRE curl_httpfs; fail serve if INSTALL/LOAD fails
	//   httplib — operator forced stock client (no curl_httpfs install)
	string pref = StringUtil::Lower(opts.http_client);
	StringUtil::Trim(pref);
	if (pref.empty()) {
		pref = "auto";
	}
	if (pref != "auto" && pref != "curl" && pref != "httplib") {
		throw InvalidInputException("quackapi_serve: http_client must be 'auto', 'curl', or 'httplib' (got '%s')",
		                            opts.http_client);
	}

	string ignored;
	if (pref == "httplib") {
		// Operator forced stock client — do not INSTALL/LOAD curl_httpfs.
		// If curl_httpfs was already LOADed earlier in the process, flip the
		// backend back to httplib so this serve matches the knob. Otherwise leave
		// DuckDB's setting alone: DuckDB prints a deprecation warning when it is set.
		if (con.context->db->ExtensionIsLoaded("curl_httpfs")) {
			RunSet(con, "SET httpfs_client_implementation = 'httplib'", ignored);
		}
		opts.http_client_active = "httplib";
		opts.http_client_reason = "operator_forced";
		applied.push_back("http_client=httplib (WHY: operator forced stock httplib client; "
		                  "no curl_httpfs install)");
		return;
	}

	string failure;
	if (LoadCurlHttpfs(con, pref == "auto", failure)) {
		// Toggle the shared httpfs client backend. 'curl' selects the
		// curl-based implementation (MultiCurl / HTTPFS-Curl depending on
		// curl_httpfs version). Some builds expose only curl_httpfs_client_implementation.
		// Still loaded when all fail: the default after LOAD is already MultiCurl.
		RunSet(con, "SET httpfs_client_implementation = 'curl'", ignored) ||
		    RunSet(con, "SET curl_httpfs_client_implementation = 'curl'", ignored) ||
		    RunSet(con, "SET curl_httpfs_client_implementation = 'multi_curl'", ignored);
		opts.http_client_active = "curl";
		opts.http_client_reason.clear();
		applied.push_back("http_client=curl (WHY: curl_httpfs — libcurl pool + HTTP/2 + async IO for "
		                  "outbound https reads from handlers; 100% httpfs-compatible)");
		return;
	}
	const string detail = failure.empty() ? string("unknown") : StringUtil::Replace(failure, "\n", " ");
	if (pref == "curl") {
		// Production guarantee: no silent httplib when operator required curl.
		fprintf(stderr, "quackapi.http_client=curl FAILED reason=curl_httpfs_unavailable detail=%s\n", detail.c_str());
		throw InvalidInputException("quackapi_serve: http_client='curl' requires curl_httpfs but INSTALL/LOAD failed "
		                            "(platform excluded, offline catalog, or load error). "
		                            "Use http_client:='auto' for graceful fallback, or install curl_httpfs. detail=%s",
		                            detail);
	}
	// auto — graceful but LOUD fallback (healthz + servers + stderr carry reason).
	opts.http_client_active = "httplib";
	opts.http_client_reason = "curl_httpfs_unavailable";
	fprintf(stderr,
	        "quackapi.http_client=httplib reason=curl_httpfs_unavailable "
	        "WARN=auto_fallback production_should_force_curl_or_ensure_curl_httpfs "
	        "detail=%s\n",
	        detail.c_str());
	applied.push_back(
	    StringUtil::Format("http_client=httplib reason=curl_httpfs_unavailable (WHY: auto fallback — "
	                       "curl_httpfs not installable/loadable; /healthz + quackapi_servers report reason; "
	                       "production: http_client:='curl' or ensure curl_httpfs; detail=%s)",
	                       detail));
}

static void DescribeTransport(const QuackapiServeOptions &opts, vector<string> &applied) {
	// Transport knobs are applied in QuackapiHttpServer ctor (httplib SERVER).
	applied.push_back(StringUtil::Format("http keep_alive_max_count=%d keep_alive_timeout_sec=%d "
	                                     "(WHY: connection reuse cuts TCP/TLS handshake cost)",
	                                     opts.keep_alive_max_count, opts.keep_alive_timeout_sec));
	applied.push_back(StringUtil::Format("http read_timeout_sec=%d write_timeout_sec=%d "
	                                     "(WHY: bound stalled clients so workers are not pinned forever)",
	                                     opts.read_timeout_sec, opts.write_timeout_sec));
	applied.push_back(StringUtil::Format(
	    "http worker_threads=%d (WHY: concurrent request handlers; cap prevents "
	    "unbounded thread spawn under load)",
	    opts.worker_threads > 0 ? opts.worker_threads : static_cast<int32_t>(QUACKAPI_DEFAULT_WORKER_THREADS)));
	applied.push_back(StringUtil::Format("http payload_max_length=%llu (WHY: body size DoS guard — 413 above cap)",
	                                     (unsigned long long)opts.max_request_bytes));
	const string access_log_destination =
	    opts.access_log_table.empty() ? (opts.access_log ? "stderr" : "off") : opts.access_log_table;
	applied.push_back(StringUtil::Format("access_log=%s log_level=%s (WHY: every request → structured access log "
	                                     "for correlation with X-Request-ID)",
	                                     access_log_destination, LogLevelDuckDBName(opts.log_level)));
	applied.push_back(StringUtil::Format("health_routes=%s (WHY: /health liveness + /healthz readiness out of the box)",
	                                     opts.health_routes ? "true" : "false"));
}

string ApplyQuackapiServerDefaults(ClientContext &context, QuackapiServeOptions &opts) {
	// Correct-by-default SETs/PRAGMAs for a long-lived HTTP server process.
	// Each SET is documented (WHY) and overridable via serve() named params.
	// NEVER disables safety (no allow_unsigned_extensions, no disabled checks).
	vector<string> applied;
	// Build stamp so operators/agents can confirm the loaded extension matches the tree.
	applied.push_back(StringUtil::Format("quackapi_request_path=perf (enable_logging=%s access_log=%s) "
	                                     "(WHY: per-request Connection reset + uuidv7 ids)",
	                                     opts.enable_logging ? "true" : "false", opts.access_log ? "true" : "false"));
	Connection con(*context.db);
	string err;

	// --- memory_limit ---
	// WHY: memory_limit is database-wide; serve runs inside a database that other
	// sessions also query, so it applies a limit only when the operator passed
	// memory_limit := … or SET quackapi_memory_limit.
	if (!opts.memory_limit.empty()) {
		try {
			DBConfig::ParseMemoryLimit(opts.memory_limit);
		} catch (std::exception &ex) {
			throw InvalidInputException("quackapi_serve: invalid memory_limit '%s': %s", opts.memory_limit,
			                            ErrorData(ex).RawMessage());
		}
		auto escaped = StringUtil::Replace(opts.memory_limit, "'", "''");
		if (RunSet(con, StringUtil::Format("SET memory_limit TO '%s'", escaped), err)) {
			applied.push_back(StringUtil::Format("memory_limit=%s (WHY: operator-set RAM guardrail for HTTP workers)",
			                                     opts.memory_limit));
		} else {
			fprintf(stderr, "quackapi: could not SET memory_limit: %s\n", err.c_str());
		}
	} else {
		applied.push_back("memory_limit=<DuckDB setting> (WHY: database-wide; left alone unless memory_limit := … "
		                  "or SET quackapi_memory_limit)");
	}

	// --- preserve_insertion_order ---
	// WHY: also database-wide; turning it off reorders every unordered query in
	// the process, not only HTTP handlers. Applied only when the operator passed
	// preserve_insertion_order := ….
	if (opts.preserve_insertion_order_explicit) {
		const char *pio = opts.preserve_insertion_order ? "true" : "false";
		if (RunSet(con, StringUtil::Format("SET preserve_insertion_order = %s", pio), err)) {
			applied.push_back(StringUtil::Format("preserve_insertion_order=%s (WHY: operator request)", pio));
		} else {
			fprintf(stderr, "quackapi: could not SET preserve_insertion_order: %s\n", err.c_str());
		}
	} else {
		applied.push_back("preserve_insertion_order=<DuckDB setting> (WHY: database-wide; left alone unless "
		                  "preserve_insertion_order := …)");
	}

	// --- postgres attach OLTP: disable ctid parallel page scan ---
	// WHY: with pg_use_ctid_scan=true (DuckDB default), point lookups like
	//   SELECT … FROM pg.t WHERE id = $id
	// profile as POSTGRES_SCAN cumulative_rows_scanned ≈ whole table (~100k+),
	// not an index probe. false forces COPY (SELECT … WHERE id=…) so Postgres
	// uses the PK. Best-effort: no-op if postgres extension not loaded yet.
	if (RunSet(con, "SET pg_use_ctid_scan = false", err)) {
		applied.push_back("pg_use_ctid_scan=false (WHY: ATTACH point lookups use PG index via "
		                  "WHERE pushdown, not full ctid range scan)");
	}

	TunePools(con, opts, POSTGRES_POOLS, applied);
	TunePools(con, opts, MYSQL_POOLS, applied);
	QuackapiKeepFreedMemory(applied);

	// --- enable_http_metadata_cache ---
	// WHY: outbound HTTP (httpfs / curl_httpfs companions) reuses ETag /
	// Last-Modified; cuts origin load for repeated remote reads from handlers.
	// (enable_object_cache is a DuckDB no-op placeholder — intentionally skipped.)
	{
		const char *v = opts.enable_http_metadata_cache ? "true" : "false";
		if (RunSet(con, StringUtil::Format("SET enable_http_metadata_cache = %s", v), err)) {
			applied.push_back(
			    StringUtil::Format("enable_http_metadata_cache=%s (WHY: cache HTTP ETag/Last-Modified for "
			                       "outbound companion fetches)",
			                       v));
		} else {
			fprintf(stderr, "quackapi: could not SET enable_http_metadata_cache: %s\n", err.c_str());
		}
	}

	// --- threads ---
	// WHY: default leaves DuckDB at all-cores (correct for a dedicated server).
	// Already applied by ApplyQuackapiServeThreads when the call was bound; only
	// reported here, because this runs on a scheduler worker.
	if (!opts.threads.empty()) {
		applied.push_back(
		    StringUtil::Format("threads=%s (WHY: operator-capped worker pool for multi-tenant hosts)", opts.threads));
	} else {
		applied.push_back("threads=<DuckDB default=all cores> (WHY: max parallel query work for server)");
	}

	SetUpLogging(context, con, opts, applied);
	ChooseHttpClient(con, opts, applied);
	DescribeTransport(opts, applied);

	string summary = StringUtil::Join(applied, "\n");
	if (opts.log_level >= QuackapiLogLevel::DEBUG_LEVEL) {
		fprintf(stderr, "quackapi: server defaults applied:\n%s\n", summary.c_str());
	}
	return summary;
}

void ProbeQuackapiRequestIdSource(DatabaseInstance &db, QuackapiServeOptions &opts) {
	// Request IDs are always core uuidv7 generated in C++ (see NextRequestId).
	// Never INSTALL/LOAD/SELECT tsid at serve or per request — that path added
	// a full SQL round-trip to every HTTP handler for no correctness gain.
	(void)db;
	opts.request_id_source = "uuidv7";
}

void RegisterQuackapiHealthRoutes(DatabaseInstance &db, const QuackapiServeOptions &opts) {
	auto &state = QuackapiState::Get(db);
	// Not while a file is being loaded, which would lose them.
	std::lock_guard<std::recursive_mutex> statements(state.StatementMutex());
	if (!opts.health_routes) {
		// Re-serve with health_routes:=false must drop prior auto-routes; a no-op
		// left __quackapi_health* in the registry (and still HTTP-reachable).
		state.DropRoute("__quackapi_health");
		state.DropRoute("__quackapi_healthz");
		return;
	}

	// Liveness: process is up and accepting HTTP. No auth. Listed in routes().
	QuackapiRoute health;
	health.name = "__quackapi_health";
	health.method = "GET";
	health.pattern = "/health";
	// Handler is also answered in C++ (object body); SQL is the registry source of truth.
	health.handler_sql = "SELECT 'ok' AS status";
	health.status = 200;
	state.AddRoute(health, true);

	// Readiness: DB handle usable + version + uptime (C++ enriches the body).
	QuackapiRoute healthz;
	healthz.name = "__quackapi_healthz";
	healthz.method = "GET";
	healthz.pattern = "/healthz";
	healthz.handler_sql = "SELECT 'ok' AS status, version() AS version";
	healthz.status = 200;
	state.AddRoute(healthz, true);
}

} // namespace duckdb
