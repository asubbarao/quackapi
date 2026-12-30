//===----------------------------------------------------------------------===//
// quackapi_http_fetch.hpp
//
// Outbound HTTP for quackapi. Two paths, one rule: the TCP connection MUST
// survive across requests.
//
//   1. http://   → the VENDORED httplib client, checked out of a per-host
//                  free-list pool (QuackapiHttpPool). Keep-alive + TCP_NODELAY.
//                  Full method support, no companion extension required.
//   2. https://  → DuckDB's HTTPUtil, so `LOAD curl_httpfs` / `LOAD httpfs`
//                  transparently supplies TLS. Pooled the same way, via
//                  HTTPUtil::Request(request, client) which reuses the client
//                  we hand it instead of building a fresh one.
//
// DuckDB 2.0 also provides a managed transport pool. This explicit-client bridge
// preserves QuackAPI's existing per-call reused_connection and per-host pool
// counters. Query scheduling and I/O task ownership use the native scheduler;
// no outbound worker threads are created here.
//
// Never shell out to the curl binary. Never link libcurl into quackapi.
//===----------------------------------------------------------------------===//
#pragma once

#include "duckdb/common/http_util.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

//! Result of an in-database outbound HTTP call.
struct QuackapiHttpFetchResult {
	HTTPStatusCode status = HTTPStatusCode::INVALID;
	string body;
	string reason;
	bool success = false;
	//! Empty unless the transport failed before a response (DNS, connect, …).
	string request_error;
	HTTPHeaders headers;
	//! True when this call reused a pooled connection rather than dialling.
	bool reused_connection = false;
	//! Native schema and row values from local exec or explicitly decoded POST responses.
	QuackapiTypedResult typed_result;
	//! False when nothing was started.
	bool was_started = false;
	timestamp_t started_at;
	double elapsed_ms = 0;
	int32_t attempts = 0;

	void SetTiming(timestamp_t started_at_p, double elapsed_ms_p, int32_t attempts_p = 1) {
		was_started = true;
		started_at = started_at_p;
		elapsed_ms = elapsed_ms_p;
		attempts = attempts_p;
	}
};

//! Snapshot of the outbound connection pool, exposed as quackapi_http_pool().
struct QuackapiHttpPoolStats {
	string host;
	idx_t idle = 0;
	idx_t dialed = 0;
	idx_t reused = 0;
};

struct QuackapiHttpFetch {
	//! POST url with a raw body and Content-Type.
	//! http:// needs nothing loaded; https:// requires httpfs / curl_httpfs.
	static QuackapiHttpFetchResult Post(DatabaseInstance &db, const string &url, const string &body,
	                                    const string &content_type = "application/x-www-form-urlencoded",
	                                    const unordered_map<string, string> &extra_headers = {});

	//! Post() for an http:// url. Needs no database, so a background thread can call it without keeping one open.
	static QuackapiHttpFetchResult PostPlain(const string &url, const string &body, const string &content_type,
	                                         const unordered_map<string, string> &extra_headers = {});

	//! GET url, no body. Same pool, deadlines, and receipt shape as Post.
	//! http:// needs nothing loaded; https:// requires httpfs / curl_httpfs.
	static QuackapiHttpFetchResult Get(DatabaseInstance &db, const string &url,
	                                   const unordered_map<string, string> &extra_headers = {});

	//! Call an address whose answer decides who gets in: the certificate is always checked, redirects are not
	//! followed, and the whole call and the body have a limit. Uses no pooled connection. GET, or POST of `form`
	//! (already urlencoded) when it is given.
	static QuackapiHttpFetchResult Trusted(DatabaseInstance &db, const string &url, const string *form,
	                                       const unordered_map<string, string> &extra_headers, int64_t timeout_ms,
	                                       idx_t max_bytes);

	//! Per-host pool counters, for tests and quackapi_http_pool().
	static vector<QuackapiHttpPoolStats> PoolStats();
	//! Drop every idle connection (test isolation; not needed in production).
	static void ResetPool();
};

//! The struct that quackapi_get, quackapi_post and quackapi_selfdispatch answer with.
LogicalType QuackapiReceiptType();
Value QuackapiReceiptValue(const QuackapiHttpFetchResult &result);
int64_t QuackapiPositiveSetting(ClientContext &context, const string &name, int64_t fallback);
int64_t QuackapiNonNegativeSetting(ClientContext &context, const string &name, int64_t fallback);

//! quackapi_post / quackapi_get / quackapi_http_pool.
void RegisterQuackapiHttpFetchFunctions(ExtensionLoader &loader);

} // namespace duckdb
