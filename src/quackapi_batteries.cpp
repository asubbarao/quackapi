#include "quackapi_server.hpp"

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/query_result.hpp"

#include "quackapi_memory.hpp"
#include "quackapi_state.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#ifdef __GLIBC__
#include <malloc.h>
#endif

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
	// Default + "info" / empty / unknown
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

bool ApplyQuackapiServeThreads(ClientContext &context, const string &threads) {
	// Accept bare int or quoted.
	const bool all_digit = std::all_of(threads.begin(), threads.end(), [](char c) { return c >= '0' && c <= '9'; });
	const auto sql = all_digit ? StringUtil::Format("SET threads = %s", threads)
	                           : StringUtil::Format("SET threads TO '%s'", StringUtil::Replace(threads, "'", "''"));
	Connection con(*context.db);
	string err;
	if (RunSet(con, sql, err)) {
		return true;
	}
	fprintf(stderr, "quackapi: could not SET threads: %s\n", err.c_str());
	return false;
}

//! When the last large request finished, in steady clock ticks; 0 once its memory went back.
static std::atomic<int64_t> last_large_request {0};
//! When a release is over and glibc's limits go back up, in steady clock ticks; 0 outside a release.
static std::atomic<int64_t> release_ends {0};
//! Counts releases, so that each worker thread takes part in each of them once.
static std::atomic<uint64_t> releases {0};
//! Whether KeepFreedMemory raised glibc's limits, and so a release has to lower them for a moment.
static std::atomic<bool> limits_raised {false};
//! How long after the last large request its memory is kept for the next one.
static constexpr std::chrono::seconds KEEP_FREED_MEMORY {2};
//! How long worker threads have to take part in a release. They wake at least once a second.
static constexpr std::chrono::seconds RELEASE_LASTS {3};

static int64_t SteadyTicks() {
	return std::chrono::steady_clock::now().time_since_epoch().count();
}

static void SetKeptMemory(bool keep) {
#ifdef __GLIBC__
	// glibc's own defaults are 128 KB for both.
	mallopt(M_TRIM_THRESHOLD, keep ? 128 * 1024 * 1024 : 128 * 1024);
	mallopt(M_TOP_PAD, keep ? 16 * 1024 * 1024 : 128 * 1024);
#else
	(void)keep;
#endif
}

void QuackapiNoteLargeRequest() {
	last_large_request.store(SteadyTicks(), std::memory_order_relaxed);
}

void QuackapiReturnFreedMemory() {
	// WHY: freed memory stays with the thread that used it, in glibc and in DuckDB's own allocator, and
	// KeepFreedMemory lets glibc keep more of it. After 32 clients fetched a 12 MB answer the process held
	// 1.6 GB, of which 20 MB was in use, and it held that for good. Large requests in a row still reuse their
	// memory; two seconds after the last one it goes back to the system.
	const auto now = SteadyTicks();
	auto ends = release_ends.load(std::memory_order_relaxed);
	if (ends != 0) {
		if (now >= ends && release_ends.compare_exchange_strong(ends, 0, std::memory_order_relaxed) &&
		    limits_raised.load(std::memory_order_relaxed)) {
			SetKeptMemory(true);
		}
		return;
	}
	auto at = last_large_request.load(std::memory_order_relaxed);
	if (at == 0 || std::chrono::steady_clock::duration(now - at) < KEEP_FREED_MEMORY ||
	    !last_large_request.compare_exchange_strong(at, 0, std::memory_order_relaxed)) {
		return;
	}
	if (limits_raised.load(std::memory_order_relaxed)) {
		SetKeptMemory(false);
	}
	release_ends.store(now + std::chrono::steady_clock::duration(RELEASE_LASTS).count(), std::memory_order_relaxed);
	releases.fetch_add(1, std::memory_order_release);
	// Everything DuckDB's allocator holds free, and in glibc the free memory between allocations.
	Allocator::FlushAll();
}

void QuackapiReturnThreadMemory(uint64_t &seen) {
	const auto current = releases.load(std::memory_order_acquire);
	if (seen == current) {
		return;
	}
	seen = current;
	// What DuckDB's allocator keeps at hand for this thread.
	Allocator::ThreadIdle();
#ifdef __GLIBC__
	// WHY: malloc_trim leaves the free end of every arena but the first where it is, and that is where most of
	// the memory sits. glibc only gives that end back when the thread that owns the arena frees a block of
	// 64 KB or more, so each worker frees one.
	void *volatile block = malloc(128 * 1024);
	free(block);
#endif
}

//! Fit the connection pools of attached Postgres databases to a server.
//! Stops glibc from handing request-sized memory back to the kernel after every request.
static void KeepFreedMemory(vector<string> &applied) {
#ifdef __GLIBC__
	// WHY: a request body, its copies and the response are each one allocation. Above 128 KB glibc maps
	// fresh pages for every one and unmaps them on free, and it shrinks the heap whenever 128 KB at its top
	// is free, so a server pays page faults on every large request for memory it had a moment ago. With the
	// limits raised, a 1 MB JSON body went from 269 to 492 requests a second and a 1 MB upload from 195 to 419.
	// The cost is that up to 128 MB of freed memory stays with the process. Process-wide, like the allocator.
	auto tunables = std::getenv("GLIBC_TUNABLES");
	if (tunables && (strstr(tunables, "mmap_threshold") || strstr(tunables, "trim_threshold"))) {
		applied.push_back("malloc thresholds=<GLIBC_TUNABLES> (WHY: set by the operator)");
		return;
	}
	if (mallopt(M_MMAP_THRESHOLD, 32 * 1024 * 1024) == 1 && mallopt(M_TRIM_THRESHOLD, 128 * 1024 * 1024) == 1 &&
	    mallopt(M_TOP_PAD, 16 * 1024 * 1024) == 1) {
		limits_raised.store(true, std::memory_order_relaxed);
		applied.push_back("malloc mmap_threshold=32MB trim_threshold=128MB top_pad=16MB (WHY: large requests "
		                  "reuse memory without page faults; GLIBC_TUNABLES overrides)");
	}
#else
	(void)applied;
#endif
}

//! How many connections an attached database's pool keeps for a server with that many workers.
static int32_t QuackapiPoolSize(int32_t workers) {
	return workers * 2;
}

static void TunePostgresPools(Connection &con, const QuackapiServeOptions &opts, vector<string> &applied) {
	string err;
	const auto workers =
	    opts.worker_threads > 0 ? opts.worker_threads : static_cast<int32_t>(QUACKAPI_DEFAULT_WORKER_THREADS);

	// WHY: the pool keeps 1.5 connections per core, sized for a few parallel scans. A server with more concurrent
	// requests than that opens a new Postgres connection and logs in for most of them, because a connection
	// returned to a full pool is closed. In the 'force' mode the number only says how many connections to keep,
	// so raising it never opens one more. In the other modes it is a limit someone chose: leave it.
	// Two per worker: QuackapiKeptConnections holds up to half of them back for the handlers that are one
	// postgres_query call, and the other half is for every other request.
	const auto wanted = QuackapiPoolSize(workers);
	const string too_small =
	    StringUtil::Format("acquire_mode = 'force' AND max_connections BETWEEN 1 AND %d", wanted - 1);
	// WHY: each request pinged Postgres with this query up to four times. A connection that died while idle shows
	// at its first statement instead, where the request takes another connection.
	const string pinged = "health_check_query = 'SELECT 1'";

	// Databases attached after this inherit the settings.
	auto settings = con.Query("SELECT current_setting('pg_pool_acquire_mode') AS acquire_mode, "
	                          "current_setting('pg_pool_max_connections') AS max_connections, "
	                          "current_setting('pg_pool_health_check_query') AS health_check_query");
	if (settings->HasError() || settings->RowCount() != 1) {
		return; // The postgres extension is not loaded.
	}
	auto current = settings->Fetch();
	const auto max_connections = current->GetValue(1, 0).GetValue<int64_t>();
	if (current->GetValue(0, 0).ToString() == "force" && max_connections >= 1 && max_connections < wanted) {
		RunSet(con, StringUtil::Format("SET GLOBAL pg_pool_max_connections = %d", wanted), err);
	}
	if (current->GetValue(2, 0).ToString() == "SELECT 1") {
		RunSet(con, "SET GLOBAL pg_pool_health_check_query = ''", err);
	}

	auto pools = con.Query("SELECT catalog_name, " + too_small + ", " + pinged + " FROM postgres_configure_pool()");
	if (pools->HasError()) {
		return;
	}
	auto rows = pools->Collection().GetRows();
	for (idx_t row = 0; row < rows.size(); row++) {
		auto name = rows.GetValue(0, row).ToString();
		string changes;
		if (rows.GetValue(1, row).GetValue<bool>()) {
			changes += StringUtil::Format(", max_connections := %d", wanted);
		}
		if (rows.GetValue(2, row).GetValue<bool>()) {
			changes += ", health_check_query := ''";
		}
		if (changes.empty()) {
			continue;
		}
		if (RunSet(con, "FROM postgres_configure_pool(catalog_name := " + Value(name).ToSQLString() + changes + ")",
		           err)) {
			applied.push_back("postgres pool " + name + changes +
			                  " (WHY: keep two connections per worker, without a ping before and after every use)");
		} else {
			fprintf(stderr, "quackapi: could not configure the Postgres pool of %s: %s\n", name.c_str(), err.c_str());
		}
	}
}

//! The same for attached MySQL databases, whose pool keeps 1.5 connections per core too.
static void TuneMySQLPools(Connection &con, const QuackapiServeOptions &opts, vector<string> &applied) {
	string err;
	const auto wanted = QuackapiPoolSize(
	    opts.worker_threads > 0 ? opts.worker_threads : static_cast<int32_t>(QUACKAPI_DEFAULT_WORKER_THREADS));
	auto settings = con.Query("SELECT current_setting('mysql_pool_acquire_mode') AS acquire_mode, "
	                          "current_setting('mysql_pool_size') AS max_connections");
	if (settings->HasError() || settings->RowCount() != 1) {
		return; // The mysql extension is not loaded.
	}
	auto current = settings->Fetch();
	const auto max_connections = current->GetValue(1, 0).GetValue<int64_t>();
	if (current->GetValue(0, 0).ToString() == "force" && max_connections >= 1 && max_connections < wanted) {
		RunSet(con, StringUtil::Format("SET GLOBAL mysql_pool_size = %d", wanted), err);
	}
	auto pools = con.Query(StringUtil::Format("SELECT catalog_name FROM mysql_configure_pool() WHERE acquire_mode = "
	                                          "'force' AND max_connections BETWEEN 1 AND %d",
	                                          wanted - 1));
	if (pools->HasError()) {
		return;
	}
	auto rows = pools->Collection().GetRows();
	for (idx_t row = 0; row < rows.size(); row++) {
		auto name = rows.GetValue(0, row).ToString();
		const auto changes = StringUtil::Format(", max_connections := %d", wanted);
		if (RunSet(con, "FROM mysql_configure_pool(catalog_name := " + Value(name).ToSQLString() + changes + ")",
		           err)) {
			applied.push_back("mysql pool " + name + changes + " (WHY: keep two connections per worker)");
		} else {
			fprintf(stderr, "quackapi: could not configure the MySQL pool of %s: %s\n", name.c_str(), err.c_str());
		}
	}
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
			throw InvalidInputException("quackapi_serve: invalid memory_limit '%s': %s", opts.memory_limit, ex.what());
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

	TunePostgresPools(con, opts, applied);
	TuneMySQLPools(con, opts, applied);
	KeepFreedMemory(applied);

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

	// --- DuckDB built-in logging (OFF by default unless already enabled) ---
	// WHY: QueryLog-per-handler-SQL to stdout is a multi-ms tax under load and
	// serializes workers. HTTP ops use access_log (structured stderr). Opt in
	// with enable_logging:=true when debugging query plans / errors; preserve an
	// operator-enabled logger unless enable_logging:=false was explicit.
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

	// --- Compose quack transport log if the option exists ---
	// WHY: when duckdb-quack is loaded, share one log surface with REST.
	{
		auto &config = DBConfig::GetConfig(*context.db);
		Value existing;
		if (config.TryGetCurrentSetting("quack_log_level", existing) ||
		    config.TryGetCurrentSetting("quack_logging", existing)) {
			// Best-effort: set to a verbose-enough value when present.
			if (config.TryGetCurrentSetting("quack_log_level", existing)) {
				RunSet(con, "SET quack_log_level = 'info'", err);
				applied.push_back("quack_log_level=info (WHY: wire quack transport log when present)");
			}
			if (config.TryGetCurrentSetting("quack_logging", existing)) {
				RunSet(con, "SET quack_logging = true", err);
				applied.push_back("quack_logging=true (WHY: wire quack transport log when present)");
			}
		} else {
			applied.push_back("quack transport log=<n/a> (WHY: quack not loaded; no settings to wire)");
		}
	}

	// --- Outbound HTTP client: prefer curl_httpfs (pooled libcurl + HTTP/2 + async) ---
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
	{
		string pref = StringUtil::Lower(opts.http_client);
		StringUtil::Trim(pref);
		if (pref.empty()) {
			pref = "auto";
		}
		if (pref != "auto" && pref != "curl" && pref != "httplib") {
			throw InvalidInputException("quackapi_serve: http_client must be 'auto', 'curl', or 'httplib' (got '%s')",
			                            opts.http_client);
		}

		if (pref == "httplib") {
			// Operator forced stock client — do not INSTALL/LOAD curl_httpfs.
			// If curl_httpfs was already LOADed earlier in the process, flip the
			// backend back to httplib so this serve matches the knob.
			string set_err;
			if (RunSet(con, "SET httpfs_client_implementation = 'httplib'", set_err)) {
				// ok
			} else {
				// Setting may not exist until httpfs/curl_httpfs is loaded — fine.
				(void)set_err;
			}
			opts.http_client_active = "httplib";
			opts.http_client_reason = "operator_forced";
			fprintf(stderr, "quackapi.http_client=httplib reason=operator_forced\n");
			applied.push_back("http_client=httplib (WHY: operator forced stock httplib client; "
			                  "no curl_httpfs install)");
		} else {
			// auto | curl — probe curl_httpfs. auto falls back; curl fails hard.
			string fail_detail;
			bool loaded = false;
			// Set when the download host cannot be reached. Trying again takes seconds, on every start.
			string offline_error;

			// Best-effort: ensure core httpfs first (curl_httpfs is 100% compatible
			// with it and usually loads it, but explicit order matches the README).
			auto httpfs_load = con.Query("LOAD httpfs");
			if (httpfs_load->HasError()) {
				auto httpfs_inst = con.Query("INSTALL httpfs");
				if (!httpfs_inst->HasError()) {
					httpfs_load = con.Query("LOAD httpfs");
				} else if (httpfs_inst->GetError().find("Could not establish connection") != string::npos) {
					offline_error = httpfs_inst->GetError();
				}
			}
			// httpfs failure is non-fatal here — curl_httpfs may still provide the layer.

			auto curl_load = con.Query("LOAD curl_httpfs");
			if (curl_load->HasError() && !offline_error.empty() && pref == "auto") {
				fail_detail = offline_error;
			} else if (curl_load->HasError()) {
				auto curl_inst = con.Query("INSTALL curl_httpfs FROM community");
				if (curl_inst->HasError()) {
					fail_detail = curl_inst->GetError();
				} else {
					curl_load = con.Query("LOAD curl_httpfs");
					if (curl_load->HasError()) {
						fail_detail = curl_load->GetError();
					} else {
						loaded = true;
					}
				}
			} else {
				loaded = true;
			}

			if (loaded) {
				// Toggle the shared httpfs client backend. 'curl' selects the
				// curl-based implementation (MultiCurl / HTTPFS-Curl depending on
				// curl_httpfs version); leave multi_curl default if SET fails.
				string set_err;
				if (!RunSet(con, "SET httpfs_client_implementation = 'curl'", set_err)) {
					// Some builds expose only curl_httpfs_client_implementation.
					if (!RunSet(con, "SET curl_httpfs_client_implementation = 'curl'", set_err) &&
					    !RunSet(con, "SET curl_httpfs_client_implementation = 'multi_curl'", set_err)) {
						// Still loaded — default after LOAD is already MultiCurl.
						(void)set_err;
					}
				}
				opts.http_client_active = "curl";
				opts.http_client_reason.clear();
				fprintf(stderr, "quackapi.http_client=curl\n");
				applied.push_back("http_client=curl (WHY: curl_httpfs — libcurl pool + HTTP/2 + async IO for "
				                  "outbound https reads from handlers; 100% httpfs-compatible)");
			} else if (pref == "curl") {
				// Production guarantee: no silent httplib when operator required curl.
				const string detail =
				    fail_detail.empty() ? string("unknown") : StringUtil::Replace(fail_detail, "\n", " ");
				fprintf(stderr, "quackapi.http_client=curl FAILED reason=curl_httpfs_unavailable detail=%s\n",
				        detail.c_str());
				throw InvalidInputException(
				    "quackapi_serve: http_client='curl' requires curl_httpfs but INSTALL/LOAD failed "
				    "(platform excluded, offline catalog, or load error). "
				    "Use http_client:='auto' for graceful fallback, or install curl_httpfs. detail=%s",
				    detail);
			} else {
				// auto — graceful but LOUD fallback (healthz + servers + stderr carry reason).
				opts.http_client_active = "httplib";
				opts.http_client_reason = "curl_httpfs_unavailable";
				const string detail =
				    fail_detail.empty() ? string("unknown") : StringUtil::Replace(fail_detail, "\n", " ");
				fprintf(stderr,
				        "quackapi.http_client=httplib reason=curl_httpfs_unavailable "
				        "WARN=auto_fallback production_should_force_curl_or_ensure_curl_httpfs "
				        "detail=%s\n",
				        detail.c_str());
				applied.push_back(StringUtil::Format(
				    "http_client=httplib reason=curl_httpfs_unavailable (WHY: auto fallback — "
				    "curl_httpfs not installable/loadable; /healthz + quackapi_servers report reason; "
				    "production: http_client:='curl' or ensure curl_httpfs; detail=%s)",
				    detail));
			}
		}
	}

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

	string summary = StringUtil::Join(applied, "\n");
	if (opts.log_level >= QuackapiLogLevel::INFO) {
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
