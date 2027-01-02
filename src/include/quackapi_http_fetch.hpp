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
// counters. Calls wait on threads of their own (quackapi_fetch_threads.hpp), because
// DuckDB's async_threads are few and shared by the whole database. An answer that is
// read while it arrives has a thread to itself (quackapi_http_stream.cpp).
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

#include <chrono>
#include <functional>

namespace duckdb {

//! One outbound HTTP request.
struct QuackapiHttpRequest {
	//! In upper case, one of QuackapiReadMethod's.
	string method = "GET";
	string url;
	string body;
	//! Empty: none is sent for an empty body, and application/octet-stream for any other.
	string content_type;
	unordered_map<string, string> headers;
	//! Refuse an address that is private, loopback or link-local, and follow no redirect.
	bool public_only = false;
	//! How often to try again, and whether that is fine for a method that may not be repeated safely.
	int64_t retries = -1;
	bool retry_unsafe = false;
	//! The SQL function, for error messages.
	string caller = "quackapi_fetch";
};

//! Result of an in-database outbound HTTP call.
struct QuackapiHttpFetchResult {
	HTTPStatusCode status = HTTPStatusCode::INVALID;
	string body;
	string reason;
	bool success = false;
	//! Empty unless the transport failed before a response (DNS, connect, …).
	string request_error;
	//! The connection failed, so the same request may work a moment later.
	bool connection_failed = false;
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

	//! Why there is no answer with status 200; empty when there is one.
	string Problem() const {
		return !request_error.empty() || status == HTTPStatusCode::OK_200
		           ? request_error
		           : "HTTP status " + std::to_string(static_cast<int>(status));
	}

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
	//! Sends the request once. http:// needs nothing loaded; https:// requires httpfs / curl_httpfs. `context` is the
	//! query that the answer is for: it can be interrupted, and says how large an answer may be.
	static QuackapiHttpFetchResult Send(DatabaseInstance &db, const QuackapiHttpRequest &request,
	                                    std::chrono::steady_clock::time_point deadline,
	                                    optional_ptr<ClientContext> context = nullptr);

	//! Send() for an http:// url. Needs no database, so a background thread can call it without keeping one open.
	static QuackapiHttpFetchResult SendPlain(const QuackapiHttpRequest &request,
	                                         std::chrono::steady_clock::time_point deadline,
	                                         optional_ptr<ClientContext> context = nullptr);

	//! For a request that depends on whom it reaches: the certificate is always checked, redirects are not followed,
	//! and the whole call and the body have a limit. Uses no pooled connection, and never tries twice.
	static QuackapiHttpFetchResult Trusted(DatabaseInstance &db, const QuackapiHttpRequest &request, int64_t timeout_ms,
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

//! An http:// request whose answer is read while it arrives.
struct QuackapiPlainExchange {
	//! Called once, before the body. An answer without a body may leave it out.
	std::function<bool(int status)> head;
	//! False breaks the answer off.
	std::function<bool(const char *data, size_t size)> body;
	//! Gets a function that breaks the request off, and an empty one when it is over.
	std::function<void(std::function<void()> stop)> on_stoppable;
	//! For the whole exchange (0: no limit), and for each wait.
	int64_t total_ms = 0;
	int64_t idle_ms = 0;
	//! On a connection of its own, which is closed after it, and without following redirects.
	bool alone = false;
};
//! Over the same pooled connections as Send(), unless `alone`. The result has no body.
QuackapiHttpFetchResult QuackapiExchangePlain(const QuackapiHttpRequest &request,
                                              const QuackapiPlainExchange &exchange);

//! The method in upper case. Throws for one that is not GET, HEAD, OPTIONS, POST, PUT, PATCH or DELETE.
string QuackapiReadMethod(const string &method);
//! Text, JSON or BLOB, or NULL for none. Sets the content type that goes with it.
void QuackapiReadBody(const Value &body, QuackapiHttpRequest &request);
//! Reads the retries, retry_unsafe and public_only arguments, after the method and headers. Throws when `retries` would
//! repeat a request that may not be repeated.
void QuackapiReadSendOptions(const std::function<Value(const char *name)> &option, QuackapiHttpRequest &request);
//! Takes a Content-Type out of the headers. It counts when `content_type` is NULL. So one is sent either way.
void QuackapiReadHeaders(const Value &headers, const Value &content_type, QuackapiHttpRequest &request);
//! The largest answer that a call made by this query may bring back.
idx_t QuackapiMaxResponseBytes(ClientContext &context);
//! How long one call may take: timeout_ms, or else quackapi_http_timeout_ms.
int64_t QuackapiHttpTimeoutMs(ClientContext &context, const Value &timeout_ms);

//! quackapi_fetch / quackapi_post / quackapi_get / quackapi_http_pool.
void RegisterQuackapiHttpFetchFunctions(ExtensionLoader &loader);
//! quackapi_fetch_lines / quackapi_fetch_events.
void RegisterQuackapiHttpStreamFunctions(ExtensionLoader &loader);

} // namespace duckdb
