#include "quackapi_body_format.hpp"
#include "quackapi_server.hpp"
#include "quackapi_query_log.hpp"

#include <algorithm>
#include <condition_variable>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <numeric>
#include <set>
#include <system_error>
#include <thread>

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/random_engine.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/main/appender.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/profiler/gathered_metrics.hpp"
#include "duckdb/logging/log_type.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/pragma_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/literal.hpp"

#include "quackapi_answer.hpp"
#include "quackapi_arrow.hpp"
#include "quackapi_auth.hpp"
#include "quackapi_direct_select.hpp"
#include "quackapi_error_handler.hpp"
#include "quackapi_mount.hpp"
#include "quackapi_graphql.hpp"
#include "quackapi_idempotency.hpp"
#include "quackapi_jobs.hpp"
#include "quackapi_route_call.hpp"
#include "quackapi_yyjson.hpp"
#include "quackapi_openapi.hpp"
#include "quackapi_param.hpp"
#include "quackapi_policy.hpp"
#include "quackapi_problem.hpp"
#include "quackapi_row_stream.hpp"
#include "quackapi_row_writer.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_mcp.hpp"
#include "quackapi_oauth.hpp"
#include "quackapi_memory.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_returns.hpp"
#include "quackapi_script.hpp"
#include "quackapi_stack.hpp"
#include "quackapi_state.hpp"
#include "quackapi_telemetry.hpp"
#include "quackapi_trace.hpp"
#include "quackapi_type_issue.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"

#include "quackapi_connection_pool.hpp"
#include "httplib.hpp"
#include "miniz_wrapper.hpp"
#include "yyjson.hpp"
#include "zstd.h"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"
#include "quackapi_write_conflict.hpp"
#include "quackapi_yyjson.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {

//! A request or an answer of this size leaves memory behind worth handing back; see QuackapiReturnFreedMemory.
static constexpr size_t LARGE_REQUEST_BYTES = 1024 * 1024;

//! What the client sent. A form's files are not in the body.
static size_t ReceivedBytes(const quackapi_httplib::Request &req) {
	auto bytes = req.body.size();
	for (auto &file : req.form.files) {
		bytes += file.second.content.size();
	}
	return bytes;
}

//! Who opened a stream, and the middleware context of its session.
struct QuackapiStreamAccess {
	QuackapiAuthResult auth;
	bool authenticated = false;
	//! Set once BEFORE middleware has let the stream open; AFTER middleware runs when it ends.
	std::unique_ptr<QuackapiMiddlewareContext> middleware;
	std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	//! What the stream was opened as: its definition, and the SQL that the policies of that moment made of it.
	QuackapiStream stream;
	string sql;
	idx_t auth_version = 0;

	//! The stream, its auth scheme or a policy on its tables was changed or dropped since. The client has to open it
	//! again, and gets what holds now.
	bool Changed(DatabaseInstance &db) const {
		auto &state = QuackapiState::Get(db);
		const auto streams = state.LiveStreams();
		const auto now = std::find_if(streams->begin(), streams->end(),
		                              [&](const QuackapiStream &other) { return other.name == stream.name; });
		if (now == streams->end() || now->handler_sql != stream.handler_sql || now->pattern != stream.pattern ||
		    now->method != stream.method || now->require_auth != stream.require_auth ||
		    now->auth_optional != stream.auth_optional || now->require_scope != stream.require_scope ||
		    now->interval_ms != stream.interval_ms) {
			return true;
		}
		if (state.AuthVersion(stream.require_auth) != auth_version) {
			return true;
		}
		bool denied = false;
		string error;
		return RewriteHandlerWithPolicies(db, stream.handler_sql, authenticated, denied, error, auth.tenant_database) !=
		           sql ||
		       denied || !error.empty();
	}

	//! The token or key that opened the stream has expired or was revoked since.
	bool Expired() const {
		if (auth.api_key && auth.api_key->Stopped(Timestamp::GetCurrentTimestamp().value)) {
			return true;
		}
		return auth.expires_at > 0 &&
		       std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
		               .count() >= auth.expires_at;
	}
};

//! A WS stream bound before its upgrade. httplib runs the pre-routing handler
//! and the WebSocket handler for one request on the same worker thread, so the
//! prepared statement is handed between them here.
struct QuackapiPendingWebSocket {
	QuackapiStream stream;
	shared_ptr<Connection> con;
	unique_ptr<PreparedStatement> prepared;
	identifier_map_t<BoundParameterData> named_values;
	LogicalType message_type = LogicalType::UNKNOWN;
	bool takes_message = false;
	//! The rows of a push stream's first run, which was done before the upgrade.
	unique_ptr<QueryResult> first_result;
	QuackapiStreamAccess access;
	string request_id;
	string trace_id, span_id, parent_span_id;
	bool sampled = true;
	std::chrono::steady_clock::time_point started;
	int64_t received_at_micros = 0;
	//! The server's open-session count, held from admission until the session ends.
	std::atomic<idx_t> *session_count = nullptr;

	QuackapiPendingWebSocket() = default;
	QuackapiPendingWebSocket(const QuackapiPendingWebSocket &) = delete;
	QuackapiPendingWebSocket &operator=(const QuackapiPendingWebSocket &) = delete;
	~QuackapiPendingWebSocket() {
		if (session_count) {
			session_count->fetch_sub(1);
		}
	}
};

namespace {

//! A new uuidv7. DuckDB's argument-free overload asks the kernel for a seed on every call;
//! one seeded engine per thread gives every request its ids without system calls.
string QuackapiRandomUuid() {
	static thread_local RandomEngine engine;
	return UUID::ToString(UUIDv7::GenerateRandomUUID(engine));
}

//! Active connection for this httplib worker — set around process_request so a
//! matched CREATE ROUTE … TIMEOUT can extend SocketStream + SO_*TIMEO deadlines.
thread_local socket_t quackapi_tls_sock = INVALID_SOCKET;
thread_local quackapi_httplib::Stream *quackapi_tls_stream = nullptr;
//! Set when the current request changed those deadlines, so they get restored.
thread_local bool quackapi_tls_io_timeout_changed = false;
thread_local idx_t quackapi_request_depth = 0;
struct ScopedQuackapiRequest {
	ScopedQuackapiRequest() {
		quackapi_request_depth++;
	}
	~ScopedQuackapiRequest() {
		quackapi_request_depth--;
	}
};

//! How long an event stream may be silent before a comment is sent.
constexpr std::chrono::seconds QUACKAPI_SSE_SILENCE {15};

thread_local unique_ptr<QuackapiPendingWebSocket> quackapi_pending_ws;

//! With server_timing: from the handler to the moment the headers are written, which is on the same thread.
struct AnswerTiming {
	std::chrono::steady_clock::time_point started;
	//! Below 0: no SQL ran, or it still runs while the answer is sent.
	double sql_ms;
};
thread_local AnswerTiming answer_timing {{}, -1};

void AddServerTiming(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	const auto timing = answer_timing;
	answer_timing = {{}, -1};
	// A request that no handler saw, such as one with a body that is too large, only has the time of its first line.
	const auto started = timing.started == decltype(timing.started)() ? req.start_time_ : timing.started;
	const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
	string id;
	// The client may have chosen it.
	for (auto c : res.get_header_value("X-Request-ID")) {
		if (c == '"' || c == '\\') {
			id += '\\';
		}
		id += c;
	}
	auto value = "request;desc=\"" + id + "\"" + StringUtil::Format(";dur=%.3f", elapsed);
	if (timing.sql_ms >= 0) {
		value += StringUtil::Format(", sql;dur=%.3f", timing.sql_ms);
	}
	// Besides one of the handler's own.
	res.headers.emplace("Server-Timing", std::move(value));
}

//! Read/write deadlines of one connection: the stream's poll timeouts and SO_*TIMEO.
//! How long a client may take to acknowledge what was sent before the system gives the connection up, given how long a
//! write may take. Larger than that, because Linux also counts the time in which a living client reads nothing.
int SilenceMillis(time_t write_sec) {
	return static_cast<int>(MinValue<int64_t>(MaxValue<int64_t>(write_sec, 0) + 60, 7 * 86400) * 1000);
}

void SetIoTimeouts(quackapi_httplib::Stream &strm, socket_t sock, time_t read_sec, time_t read_usec, time_t write_sec,
                   time_t write_usec) {
	auto *stream = dynamic_cast<quackapi_httplib::detail::SocketStream *>(&strm);
	if (stream) {
		stream->set_read_timeout(read_sec, read_usec);
		stream->set_write_timeout(write_sec, write_usec);
	}
	quackapi_httplib::detail::set_socket_opt_time(sock, SOL_SOCKET, SO_RCVTIMEO, read_sec, read_usec);
	quackapi_httplib::detail::set_socket_opt_time(sock, SOL_SOCKET, SO_SNDTIMEO, write_sec, write_usec);
#ifdef TCP_USER_TIMEOUT
	quackapi_httplib::set_socket_opt(sock, IPPROTO_TCP, TCP_USER_TIMEOUT, SilenceMillis(write_sec));
#endif
}

//! Whether the client of the current request has to keep sending at a pace; see SocketStream::set_paced.
void SetPaced(bool paced) {
	if (auto *stream = dynamic_cast<quackapi_httplib::detail::SocketStream *>(quackapi_tls_stream)) {
		stream->set_paced(paced);
	}
}

//! httplib Server subclass: stash the live Stream/socket for per-route IO timeouts.
struct QuackapiHttplibServer : quackapi_httplib::Server {
	explicit QuackapiHttplibServer(QuackapiLive &live) : live(live) {
	}

	QuackapiLive &live;
	std::function<void(quackapi_httplib::Request &)> request_setup;

	//! Answers one request on an open connection. False closes the connection.
	bool ServeRequest(socket_t sock, quackapi_httplib::Stream &strm, const std::string &remote_addr, int remote_port,
	                  const std::string &local_addr, int local_port, bool close_connection, bool &connection_closed) {
		QuackapiServingScope serving(live);
		quackapi_tls_sock = sock;
		quackapi_tls_stream = &strm;
		// However the request ends: an exception ends it too, and the thread serves others after it.
		struct Leave {
			~Leave() {
				SetPaced(false);
				quackapi_tls_io_timeout_changed = false;
				quackapi_tls_stream = nullptr;
				quackapi_tls_sock = INVALID_SOCKET;
				// A handshake that failed after preparation leaves its connection here.
				quackapi_pending_ws.reset();
			}
		} leave;
		auto ok = process_request(strm, remote_addr, remote_port, local_addr, local_port, close_connection,
		                          connection_closed, [this](quackapi_httplib::Request &req) {
			                          if (request_setup) {
				                          request_setup(req);
			                          }
		                          });
		// Restore the serve defaults after handler+write when a per-route TIMEOUT
		// raised them, so the next keep-alive request starts from the defaults.
		if (quackapi_tls_io_timeout_changed) {
			SetIoTimeouts(strm, sock, read_timeout_sec_, read_timeout_usec_, write_timeout_sec_, write_timeout_usec_);
		}
		return ok;
	}

#ifdef QUACKAPI_EVENT_CONNECTIONS
	//! Owned by httplib's accept loop, which outlives every call below.
	QuackapiConnectionPool *connection_pool = nullptr;
	const std::shared_ptr<QuackapiConnectionTable> connection_table = std::make_shared<QuackapiConnectionTable>();

	quackapi_httplib::TaskQueue *CreateConnectionPool(QuackapiPoolLimits limits) {
		connection_pool = new QuackapiConnectionPool(
		    limits, keep_alive_max_count_, keep_alive_timeout_sec_,
		    [this](QuackapiConnection &connection, bool last) {
			    bool closed = false;
			    return ServeRequest(connection.sock, connection.stream, connection.remote_addr, connection.remote_port,
			                        connection.local_addr, connection.local_port, last, closed) &&
			           !closed;
		    },
		    connection_table);
		return connection_pool;
	}

	//! Runs on the accept thread: hands the socket to the pool and returns.
	bool process_and_close_socket(socket_t sock) override {
		auto connection = make_uniq<QuackapiConnection>(sock, read_timeout_sec_, read_timeout_usec_, write_timeout_sec_,
		                                                write_timeout_usec_);
		quackapi_httplib::detail::get_remote_ip_and_port(sock, connection->remote_addr, connection->remote_port);
		quackapi_httplib::detail::get_local_ip_and_port(sock, connection->local_addr, connection->local_port);
		return connection_pool->Add(std::move(connection));
	}
#else
	bool process_and_close_socket(socket_t sock) override {
		std::string remote_addr;
		int remote_port = 0;
		quackapi_httplib::detail::get_remote_ip_and_port(sock, remote_addr, remote_port);

		std::string local_addr;
		int local_port = 0;
		quackapi_httplib::detail::get_local_ip_and_port(sock, local_addr, local_port);

		auto ret = quackapi_httplib::detail::process_server_socket(
		    svr_sock_, sock, keep_alive_max_count_, keep_alive_timeout_sec_, read_timeout_sec_, read_timeout_usec_,
		    write_timeout_sec_, write_timeout_usec_,
		    [&](quackapi_httplib::Stream &strm, bool close_connection, bool &connection_closed) {
			    return ServeRequest(sock, strm, remote_addr, remote_port, local_addr, local_port, close_connection,
			                        connection_closed);
		    });

		quackapi_httplib::detail::shutdown_socket(sock);
		quackapi_httplib::detail::close_socket(sock);
		return ret;
	}
#endif
};

//! The rest of the current request is a stream, which gets a thread besides the workers.
void StartStreaming(QuackapiHandlingScope &live_request) {
	live_request.Streaming();
#ifdef QUACKAPI_EVENT_CONNECTIONS
	QuackapiConnectionPool::CurrentRequestStreams();
#endif
}

//! Extend httplib read/write deadlines for the current request.
//! Sets SocketStream select timeouts (covers the response write after the
//! handler returns) and SO_RCVTIMEO/SO_SNDTIMEO on the accepted socket.
//! SO_* is restored to serve defaults in QuackapiHttplibServer after
//! process_request returns (keep-alive safe). Do not restore in a HandleRequest
//! destructor — that runs before httplib's write_response.
void ApplyRouteIoTimeout(time_t timeout_sec) {
	if (timeout_sec <= 0) {
		return;
	}
	if (quackapi_tls_stream && quackapi_tls_sock != INVALID_SOCKET) {
		quackapi_tls_io_timeout_changed = true;
		SetIoTimeouts(*quackapi_tls_stream, quackapi_tls_sock, timeout_sec, 0, timeout_sec, 0);
	}
}

//! Content-Encoding choice after Accept-Encoding negotiation.
enum class NegotiatedEncoding { IDENTITY, ZSTD, GZIP };

//! Parse one Accept-Encoding token's q-value (default 1.0 when omitted).
double ParseEncodingQ(const string &token) {
	// token forms: "zstd", "gzip;q=0.8", " *; q=0.1"
	auto parts = StringUtil::Split(token, ';');
	if (parts.size() < 2) {
		return 1.0;
	}
	for (idx_t i = 1; i < parts.size(); i++) {
		string p = parts[i];
		StringUtil::Trim(p);
		auto lower = StringUtil::Lower(p);
		if (StringUtil::StartsWith(lower, "q=")) {
			auto qstr = p.substr(2);
			StringUtil::Trim(qstr);
			try {
				auto q = std::stod(qstr);
				return q >= 0.0 && q <= 1.0 ? q : 0.0;
			} catch (...) {
				return 0.0;
			}
		}
	}
	return 1.0;
}

//! Negotiate Content-Encoding: choose the highest q-value, preferring zstd on ties.
//! Missing Accept-Encoding → identity. q=0 rejects a coding. `*` accepts any.
NegotiatedEncoding NegotiateContentEncoding(const quackapi_httplib::Request &req, QuackapiCompressionMode mode) {
	auto it = req.headers.find("Accept-Encoding");
	if (it == req.headers.end() || it->second.empty()) {
		return NegotiatedEncoding::IDENTITY;
	}
	// Case-insensitive multimap: first value wins (CollectHeaders pattern).
	string header = it->second;
	double zstd_q = -1.0;
	double gzip_q = -1.0;
	double identity_q = -1.0;
	double star_q = -1.0;
	auto tokens = StringUtil::Split(header, ',');
	for (auto &raw : tokens) {
		string tok = raw;
		StringUtil::Trim(tok);
		if (tok.empty()) {
			continue;
		}
		// Coding name is before optional parameters.
		string name = tok;
		auto semi = name.find(';');
		if (semi != string::npos) {
			name = name.substr(0, semi);
		}
		StringUtil::Trim(name);
		auto lower = StringUtil::Lower(name);
		double q = ParseEncodingQ(tok);
		if (lower == "zstd") {
			zstd_q = q;
		} else if (lower == "gzip" || lower == "x-gzip") {
			gzip_q = q;
		} else if (lower == "identity") {
			identity_q = q;
		} else if (lower == "*") {
			star_q = q;
		}
	}
	auto accepted = [](double explicit_q, double star) -> double {
		if (explicit_q >= 0.0) {
			return explicit_q;
		}
		if (star >= 0.0) {
			return star;
		}
		return 0.0;
	};
	double zstd_quality = accepted(zstd_q, star_q);
	double gzip_quality = accepted(gzip_q, star_q);
	if (mode == QuackapiCompressionMode::GZIP) {
		zstd_quality = 0.0;
	} else if (mode == QuackapiCompressionMode::ZSTD) {
		gzip_quality = 0.0;
	}
	if (zstd_quality > 0.0 && zstd_quality >= gzip_quality) {
		return NegotiatedEncoding::ZSTD;
	}
	if (gzip_quality > 0.0) {
		return NegotiatedEncoding::GZIP;
	}
	(void)identity_q;
	return NegotiatedEncoding::IDENTITY;
}

//! True for content types that are already compressed (skip re-compression).
bool IsAlreadyCompressedContentType(const string &content_type) {
	if (content_type.empty()) {
		return false;
	}
	string ct = StringUtil::Lower(content_type);
	auto semi = ct.find(';');
	if (semi != string::npos) {
		ct = ct.substr(0, semi);
	}
	StringUtil::Trim(ct);
	// Treat the image media type as opaque. Some formats compress further, but
	// callers may serve already-encoded assets and expect byte-for-byte identity.
	if (StringUtil::StartsWith(ct, "image/")) {
		return true;
	}
	if (StringUtil::StartsWith(ct, "audio/") || StringUtil::StartsWith(ct, "video/")) {
		return true;
	}
	static const char *kCompressed[] = {
	    "application/gzip",
	    "application/x-gzip",
	    "application/zip",
	    "application/x-zip-compressed",
	    "application/zstd",
	    "application/x-zstd",
	    "application/brotli",
	    "application/x-brotli",
	    "application/x-compress",
	    "application/x-xz",
	    "application/x-bzip",
	    "application/x-bzip2",
	    "application/x-lzip",
	    "application/x-lzma",
	    "application/x-lz4",
	    "application/x-snappy-framed",
	    "application/x-7z-compressed",
	    "application/x-rar-compressed",
	    "application/vnd.rar",
	    "application/wasm",
	    "font/woff",
	    "font/woff2",
	    "application/font-woff",
	    "application/font-woff2",
	};
	for (auto *t : kCompressed) {
		if (ct == t) {
			return true;
		}
	}
	return false;
}

//! Compress body with DuckDB-bundled zstd (duckdb_zstd). Returns false on failure.
bool CompressZstd(const string &input, string &output) {
	size_t bound = duckdb_zstd::ZSTD_compressBound(input.size());
	if (duckdb_zstd::ZSTD_isError(bound)) {
		return false;
	}
	output.resize(bound);
	// A compression context is about a megabyte of tables. Keep one per worker thread
	// instead of allocating and clearing it for every response.
	static thread_local std::unique_ptr<duckdb_zstd::ZSTD_CCtx, decltype(&duckdb_zstd::ZSTD_freeCCtx)> context(
	    duckdb_zstd::ZSTD_createCCtx(), duckdb_zstd::ZSTD_freeCCtx);
	if (!context) {
		return false;
	}
	auto written = duckdb_zstd::ZSTD_compressCCtx(context.get(), &output[0], bound, input.data(), input.size(),
	                                              /*level=*/3);
	if (duckdb_zstd::ZSTD_isError(written)) {
		return false;
	}
	output.resize(written);
	return true;
}

//! Compress body with DuckDB-bundled miniz gzip wrapper. Returns false on failure.
bool CompressGzip(const string &input, string &output) {
	try {
		MiniZStream s;
		size_t out_size = MiniZStream::MaxCompressedLength(input.size());
		output.resize(out_size);
		s.Compress(input.data(), input.size(), &output[0], &out_size);
		output.resize(out_size);
		return true;
	} catch (...) {
		return false;
	}
}

//! Compresses an answer that is sent in pieces. What went in so far can be read as soon as a piece is out.
class StreamCompressor {
public:
	explicit StreamCompressor(NegotiatedEncoding encoding) : gzip(encoding == NegotiatedEncoding::GZIP) {
		if (gzip) {
			memset(&deflate, 0, sizeof(deflate));
			// Raw deflate: this class writes the gzip header and footer.
			if (duckdb_miniz::mz_deflateInit2(&deflate, duckdb_miniz::MZ_DEFAULT_LEVEL, MZ_DEFLATED,
			                                  -MZ_DEFAULT_WINDOW_BITS, 1, 0) != duckdb_miniz::MZ_OK) {
				throw IOException("could not start gzip");
			}
		} else {
			zstd = duckdb_zstd::ZSTD_createCCtx();
			if (!zstd) {
				throw IOException("could not start zstd");
			}
		}
	}
	~StreamCompressor() {
		if (gzip) {
			duckdb_miniz::mz_deflateEnd(&deflate);
		}
		duckdb_zstd::ZSTD_freeCCtx(zstd);
	}
	StreamCompressor(const StreamCompressor &) = delete;
	StreamCompressor &operator=(const StreamCompressor &) = delete;

	const char *Name() const {
		return gzip ? "gzip" : "zstd";
	}

	string Add(const string &input, bool last) {
		return gzip ? AddGzip(input, last) : AddZstd(input, last);
	}

private:
	string AddZstd(const string &input, bool last) {
		string output;
		duckdb_zstd::ZSTD_inBuffer in {input.data(), input.size(), 0};
		size_t left;
		do {
			const auto written = output.size();
			output.resize(written + duckdb_zstd::ZSTD_compressBound(input.size() - in.pos) + 64);
			duckdb_zstd::ZSTD_outBuffer out {&output[0], output.size(), written};
			left = duckdb_zstd::ZSTD_compressStream2(zstd, &out, &in,
			                                         last ? duckdb_zstd::ZSTD_e_end : duckdb_zstd::ZSTD_e_flush);
			if (duckdb_zstd::ZSTD_isError(left)) {
				throw IOException("zstd: %s", duckdb_zstd::ZSTD_getErrorName(left));
			}
			output.resize(out.pos);
		} while (left != 0);
		return output;
	}

	string AddGzip(const string &input, bool last) {
		string output;
		if (!started) {
			started = true;
			// Deflate, no flags, no time, unknown system.
			output.assign("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff", 10);
		}
		checksum = duckdb_miniz::mz_crc32(checksum, const_data_ptr_cast(input.data()), input.size());
		total += input.size();
		deflate.next_in = const_data_ptr_cast(input.data());
		deflate.avail_in = NumericCast<unsigned int>(input.size());
		do {
			const auto written = output.size();
			output.resize(written + deflate.avail_in / 2 + 1024);
			deflate.next_out = data_ptr_cast(&output[written]);
			deflate.avail_out = NumericCast<unsigned int>(output.size() - written);
			auto status =
			    duckdb_miniz::mz_deflate(&deflate, last ? duckdb_miniz::MZ_FINISH : duckdb_miniz::MZ_SYNC_FLUSH);
			if (status != duckdb_miniz::MZ_OK && status != duckdb_miniz::MZ_STREAM_END &&
			    status != duckdb_miniz::MZ_BUF_ERROR) {
				throw IOException("gzip failed");
			}
			output.resize(output.size() - deflate.avail_out);
			if (status == duckdb_miniz::MZ_STREAM_END) {
				break;
			}
		} while (deflate.avail_out == 0 || last);
		if (last) {
			for (auto number : {static_cast<uint32_t>(checksum), static_cast<uint32_t>(total)}) {
				for (idx_t byte = 0; byte < 4; byte++) {
					output += static_cast<char>((number >> (8 * byte)) & 0xff);
				}
			}
		}
		return output;
	}

	const bool gzip;
	duckdb_zstd::ZSTD_CCtx *zstd = nullptr;
	duckdb_miniz::mz_stream deflate;
	bool started = false;
	duckdb_miniz::mz_ulong checksum = MZ_CRC32_INIT;
	uint64_t total = 0;
};

//! FastAPI-shaped validation error body (loc = [kind, name]).
string ValidationErrorJson(const string &loc_kind, const string &param_name, const string &msg, const string &type) {
	return "{\"detail\":[{\"loc\":[\"" + QuackapiJsonEscape(loc_kind) + "\",\"" + QuackapiJsonEscape(param_name) +
	       "\"],\"msg\":\"" + QuackapiJsonEscape(QuackapiWithoutConnection(msg)) + "\",\"type\":\"" +
	       QuackapiJsonEscape(type) + "\"}]}";
}

string ValidationLocJson(const string &loc_kind, const string &param_name) {
	return "[\"" + QuackapiJsonEscape(loc_kind) + "\",\"" + QuackapiJsonEscape(param_name) + "\"]";
}

//! FastAPI-shaped body-only validation error (loc = ["body"]).
string ValidationErrorJsonBody(const string &msg, const string &type) {
	return "{\"detail\":[{\"loc\":[\"body\"],\"msg\":\"" + QuackapiJsonEscape(QuackapiWithoutSql(msg)) +
	       "\",\"type\":\"" + QuackapiJsonEscape(type) + "\"}]}";
}

//! httplib Headers/Params → JSON object. Function template, not a generic lambda
//! (C++14), so the extension stays on DuckDB's C++11 dialect.
template <class PairRange>
string PairsToJsonObject(const PairRange &pairs, bool lower_names = false) {
	string json = "{";
	bool first = true;
	for (const auto &pair : pairs) {
		if (!first) {
			json += ",";
		}
		first = false;
		const auto name = QuackapiValidUtf8(pair.first);
		json += "\"" + QuackapiJsonEscape(lower_names ? StringUtil::Lower(name) : name) + "\":\"" +
		        QuackapiJsonEscape(QuackapiValidUtf8(pair.second)) + "\"";
	}
	return json + "}";
}

//! The json_schema extension includes an RFC 6901 pointer in failures (for
//! example, "At /items/0/qty: ..."; json_schema 837f39dcd9 says "JSON document
//! does not match the schema: /items/0/qty: ..."). Surface it as FastAPI's typed
//! loc array instead of losing the field path behind a synthetic _schema member.
string ValidationErrorJsonSchema(const string &msg, const string &type, const string &raw_body) {
	const string markers[] = {"At /", "at /", "schema: /"};
	for (auto &marker : markers) {
		auto start_marker = msg.find(marker);
		if (start_marker == string::npos) {
			continue;
		}
		auto start = start_marker + marker.size() - 1; // retain the leading '/'
		// json_schema phrases a failing location as "At /path of <value>";
		// older releases use a colon or newline after the pointer instead.
		auto end = msg.find(" of ", start);
		auto punctuation_end = msg.find_first_of(":\n\r", start);
		if (end == string::npos || (punctuation_end != string::npos && punctuation_end < end)) {
			end = punctuation_end;
		}
		if (end == string::npos) {
			end = msg.size();
		}
		while (end > start && StringUtil::CharacterIsSpace(msg[end - 1])) {
			end--;
		}
		if (end > start) {
			return QuackapiValidationErrorsJson(
			    {{QuackapiValidationBodyPointerLoc(msg.substr(start, end - start), raw_body), msg, type}});
		}
	}
	return ValidationErrorJson("body", "_schema", msg, type);
}

//! Preserve whether a JSON member was an actual JSON null. A string value of
//! "null" remains a string and must not silently become SQL NULL.
struct JsonBodyField {
	string value;
	string json_value;
	bool explicit_null;
	JsonBodyField() : explicit_null(false) {
	}
	JsonBodyField(string value_p, bool explicit_null_p, string json_value_p = string())
	    : value(std::move(value_p)), json_value(std::move(json_value_p)), explicit_null(explicit_null_p) {
	}
};

//! Media type from Content-Type (strip parameters; lowercased).
string ContentTypeMedia(const case_insensitive_map_t<string> &headers) {
	auto it = headers.find("Content-Type");
	if (it == headers.end()) {
		return string();
	}
	string ct = it->second;
	auto sc = ct.find(';');
	if (sc != string::npos) {
		ct = ct.substr(0, sc);
	}
	StringUtil::Trim(ct);
	return StringUtil::Lower(ct);
}

bool IsJsonMediaType(const string &media) {
	return media == "application/json" || StringUtil::EndsWith(media, "+json");
}

// Text a route can take whole as $body: SDP for WebRTC (WHIP, RFC 9725), XML, YAML, CSV and other text/ types.
// Not text/plain: a page of another site can send that without asking first (CORS), as it can a body with no type.
bool IsTextBodyMediaType(const string &media) {
	return (StringUtil::StartsWith(media, "text/") && media != "text/plain") || media == "application/sdp" ||
	       media == "application/xml" || media == "application/yaml" || StringUtil::EndsWith(media, "+xml");
}

bool IsFormUrlEncodedMediaType(const string &media) {
	return media == "application/x-www-form-urlencoded";
}

bool IsMultipartMediaType(const string &media) {
	return StringUtil::StartsWith(media, "multipart/form-data");
}

//! A DELETE may carry its values in a body too. Unless the route declares a body, the API description has them in the
//! query, where every client can put them.
bool ReadsBody(const string &method) {
	return QuackapiMethodHasBody(method) || method == "DELETE";
}

//! application/x-www-form-urlencoded → key/value map (last wins). Names a client chooses go into trees: it could pick
//! thousands that share one hash, and every lookup in a hash map would then read them all.
void ParseFormUrlEncoded(const string &body, case_insensitive_tree_t<string> &out) {
	idx_t i = 0;
	while (i < body.size()) {
		idx_t amp = body.find('&', i);
		if (amp == string::npos) {
			amp = body.size();
		}
		string pair = body.substr(i, amp - i);
		if (!pair.empty()) {
			auto eq = pair.find('=');
			string key, val;
			if (eq == string::npos) {
				key = quackapi_httplib::decode_query_component(pair, true);
			} else {
				key = quackapi_httplib::decode_query_component(pair.substr(0, eq), true);
				val = quackapi_httplib::decode_query_component(pair.substr(eq + 1), true);
			}
			if (!key.empty()) {
				out[key] = val;
			}
		}
		i = amp + 1;
	}
}

//! A field that is a described one but for upper and lower case. Parameters ignore case and validation does not, so it
//! would fill the parameter with a value that nothing checked.
bool IsOtherSpelling(const case_insensitive_map_t<string> &described, const string &name) {
	auto field = described.find(name);
	return field != described.end() && field->second != name;
}

//! Fast path: flat JSON object of string/number/bool/null scalars (no DuckDB round-trip).
//! Returns true on success. false → caller may fall back to SQL extract or error.
bool TryExtractFlatJsonObject(const string &raw_body, const case_insensitive_map_t<string> &described,
                              case_insensitive_tree_t<JsonBodyField> &fields) {
	const char *s = raw_body.c_str();
	const char *end = s + raw_body.size();
	auto skip_ws = [&]() {
		while (s < end && (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')) {
			s++;
		}
	};
	auto is_digit = [](char c) {
		return c >= '0' && c <= '9';
	};
	// This path deliberately accepts only unescaped JSON strings.  Escapes require
	// full JSON decoding (in particular, UTF-16 surrogate handling), so leave them
	// to DuckDB instead of attempting a partial implementation here.
	auto parse_plain_string = [&](string &out) {
		if (s >= end || *s != '"') {
			return false;
		}
		// Find the end first and copy once: a byte at a time, a 1 MB string cost more than the query.
		const char *start = ++s;
		auto close = static_cast<const char *>(memchr(start, '"', end - start));
		if (!close) {
			return false;
		}
		if (memchr(start, '\\', close - start)) {
			return false;
		}
		// The lowest byte, without an early exit, so the compiler checks many bytes at a time.
		unsigned char lowest = 0xff;
		for (const char *p = start; p < close; p++) {
			lowest = MinValue<unsigned char>(lowest, static_cast<unsigned char>(*p));
		}
		if (close > start && lowest < 0x20) {
			return false;
		}
		out.assign(start, close - start);
		s = close + 1;
		return true;
	};
	auto parse_number = [&]() {
		const char *start = s;
		if (s < end && *s == '-') {
			s++;
		}
		if (s >= end) {
			return false;
		}
		if (*s == '0') {
			s++;
			if (s < end && is_digit(*s)) {
				return false;
			}
		} else if (*s >= '1' && *s <= '9') {
			do {
				s++;
			} while (s < end && is_digit(*s));
		} else {
			return false;
		}
		if (s < end && *s == '.') {
			s++;
			if (s >= end || !is_digit(*s)) {
				return false;
			}
			do {
				s++;
			} while (s < end && is_digit(*s));
		}
		if (s < end && (*s == 'e' || *s == 'E')) {
			s++;
			if (s < end && (*s == '+' || *s == '-')) {
				s++;
			}
			if (s >= end || !is_digit(*s)) {
				return false;
			}
			do {
				s++;
			} while (s < end && is_digit(*s));
		}
		return s > start;
	};
	skip_ws();
	if (s >= end || *s != '{') {
		return false;
	}
	s++;
	fields.clear();
	skip_ws();
	if (s < end && *s == '}') {
		s++;
		skip_ws();
		return s == end;
	}
	while (s < end) {
		skip_ws();
		string key;
		if (!parse_plain_string(key)) {
			return false;
		}
		skip_ws();
		if (s >= end || *s != ':') {
			return false;
		}
		s++;
		skip_ws();
		if (s >= end) {
			return false;
		}
		string val;
		const char *json_start = s;
		bool explicit_null = false;
		bool is_string = false;
		if (*s == '"') {
			if (!parse_plain_string(val)) {
				return false;
			}
			is_string = true;
		} else if (*s == 'n' && s + 4 <= end && string(s, 4) == "null") {
			explicit_null = true;
			s += 4;
		} else if (*s == 't' && s + 4 <= end && string(s, 4) == "true") {
			val = "true";
			s += 4;
		} else if (*s == 'f' && s + 5 <= end && string(s, 5) == "false") {
			val = "false";
			s += 5;
		} else if (*s == '-' || (*s >= '0' && *s <= '9')) {
			const char *start = s;
			if (!parse_number()) {
				return false;
			}
			val.assign(start, s - start);
		} else {
			// nested object/array — not flat; fall back
			return false;
		}
		// A string here has no escapes, so its JSON text is the value in quotes: leave it empty
		// and let the one reader that wants it (a VARIANT parameter) add them, not copy it again.
		if (!IsOtherSpelling(described, key)) {
			fields[key] = {std::move(val), explicit_null, is_string ? string() : string(json_start, s - json_start)};
		}
		skip_ws();
		if (s < end && *s == ',') {
			s++;
			continue;
		}
		if (s < end && *s == '}') {
			s++;
			skip_ws();
			return s == end;
		}
		return false;
	}
	return false;
}

using JsonDocument = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;

string NestingMessage() {
	return "JSON is nested more than " + std::to_string(QUACKAPI_MAX_JSON_NESTING) + " levels deep";
}

//! JSONCommon::READ_FLAG of DuckDB's json extension.
constexpr yyjson_read_flag QUACKAPI_JSON_READ_FLAGS =
    YYJSON_READ_ALLOW_INF_AND_NAN | YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_BIGNUM_AS_RAW;

//! The fields of a JSON schema for an object, also those that it takes from the schemas it refers to or combines.
void AddSchemaFields(yyjson_doc *document, yyjson_val *schema, unordered_set<yyjson_val *> &seen,
                     case_insensitive_map_t<string> &result) {
	if (!yyjson_is_obj(schema) || !seen.insert(schema).second) {
		return;
	}
	size_t index, count;
	yyjson_val *key, *member;
	auto fields = yyjson_obj_get(schema, "properties");
	if (yyjson_is_obj(fields)) {
		yyjson_obj_foreach(fields, index, count, key, member) {
			string name(yyjson_get_str(key), yyjson_get_len(key));
			result.emplace(name, name);
		}
	}
	for (auto same : QuackapiSchemasInPlace(document, schema)) {
		AddSchemaFields(document, same, seen, result);
	}
}

//! True when an object in `value` names a field twice. JSON readers differ in which of the two they take.
bool HasRepeatedField(yyjson_val *value) {
	size_t index, count;
	yyjson_val *key, *member;
	if (yyjson_is_arr(value)) {
		yyjson_arr_foreach(value, index, count, member) {
			if (HasRepeatedField(member)) {
				return true;
			}
		}
	} else if (yyjson_is_obj(value)) {
		std::set<string> names;
		yyjson_obj_foreach(value, index, count, key, member) {
			if (!names.emplace(yyjson_get_str(key), yyjson_get_len(key)).second || HasRepeatedField(member)) {
				return true;
			}
		}
	}
	return false;
}

//! The fields that BODY SCHEMA or BODY TYPE describes, each under its exact name, and "body" for the body itself.
//! Only the validated body may fill them.
case_insensitive_map_t<string> DescribedBodyFields(const QuackapiRoute &route) {
	case_insensitive_map_t<string> result;
	if (route.body_schema.empty() && route.body_type.empty()) {
		return result;
	}
	for (auto description : {&route.body_schema, &route.body_type}) {
		JsonDocument document(yyjson_read(description->data(), description->size(), QUACKAPI_JSON_READ_FLAGS),
		                      yyjson_doc_free);
		auto fields = yyjson_doc_get_root(document.get());
		if (description == &route.body_schema) {
			unordered_set<yyjson_val *> seen;
			AddSchemaFields(document.get(), fields, seen, result);
			continue;
		}
		if (!yyjson_is_obj(fields)) {
			continue;
		}
		size_t index, count;
		yyjson_val *key, *member;
		yyjson_obj_foreach(fields, index, count, key, member) {
			string name(yyjson_get_str(key), yyjson_get_len(key));
			result.emplace(name, name);
		}
	}
	result.emplace("body", string());
	return result;
}

//! Extract top-level JSON object fields as string values for binding.
//! On invalid JSON sets err_json and returns false. Arrays/non-objects → model_attributes_type.
bool ExtractJsonBodyFields(const string &raw_body, const case_insensitive_map_t<string> &described,
                           case_insensitive_tree_t<JsonBodyField> &fields, string &err_json) {
	fields.clear();
	if (raw_body.empty()) {
		err_json = ValidationErrorJsonBody("JSON decode error", "json_invalid");
		return false;
	}
	// Hot path: flat object without spinning DuckDB (POST /write etc.).
	if (TryExtractFlatJsonObject(raw_body, described, fields)) {
		return true;
	}
	// Everything else goes through the JSON parser DuckDB's own json extension uses, with the
	// same flags, so a member reads as json_each would return it without a query per request.
	JsonDocument document(yyjson_read(raw_body.data(), raw_body.size(), QUACKAPI_JSON_READ_FLAGS), yyjson_doc_free);
	if (!document) {
		err_json = ValidationErrorJsonBody("JSON decode error", "json_invalid");
		return false;
	}
	auto root = yyjson_doc_get_root(document.get());
	// Must be an object to extract named fields (FastAPI body model).
	if (!yyjson_is_obj(root)) {
		err_json = ValidationErrorJsonBody("Input should be a valid dictionary or object to extract fields from",
		                                   "model_attributes_type");
		return false;
	}
	size_t index, count;
	yyjson_val *key, *member;
	yyjson_obj_foreach(root, index, count, key, member) {
		string name(yyjson_get_str(key), yyjson_get_len(key));
		if (IsOtherSpelling(described, name)) {
			continue;
		}
		if (yyjson_is_null(member)) {
			fields[name] = {string(), true, "null"};
			continue;
		}
		size_t json_size = 0;
		std::unique_ptr<char, decltype(&free)> json(
		    yyjson_val_write_opts(member, YYJSON_WRITE_ALLOW_INF_AND_NAN, nullptr, &json_size, nullptr), free);
		if (!json) {
			err_json = ValidationErrorJsonBody("JSON decode error", "json_invalid");
			return false;
		}
		string json_value(json.get(), json_size);
		string value = yyjson_is_str(member) ? string(yyjson_get_str(member), yyjson_get_len(member)) : json_value;
		fields[name] = {std::move(value), false, std::move(json_value)};
	}
	return true;
}

//! Call a two-argument JSON function directly, without parsing and planning a query around it.
//! False on any failure or NULL: the caller then runs the query that explains what was wrong.
bool TryCallJsonFunction(Connection &con, const char *function, const string &first, const string &second, Value &out) {
	try {
		Value result;
		con.context->RunFunctionInTransaction([&]() {
			vector<unique_ptr<Expression>> arguments;
			arguments.push_back(make_uniq<BoundConstantExpression>(Value(first)));
			arguments.push_back(make_uniq<BoundConstantExpression>(Value(second)));
			FunctionBinder binder(*con.context);
			auto call = binder.BindScalarFunction(DEFAULT_SCHEMA, function, std::move(arguments));
			result = ExpressionExecutor::EvaluateScalar(*con.context, *call, true);
		});
		if (result.IsNull()) {
			return false;
		}
		out = std::move(result);
		return true;
	} catch (std::exception &) {
		return false;
	}
}

//! Validate body against BODY SCHEMA using community json_schema extension.
//! json_schema_validate returns true on pass and THROWS on fail — wrap with try().
bool ValidateBodySchema(Connection &con, const string &schema, const string &raw_body, string &err_json) {
	// The extension checks one of two fields of the same name, and the handler could get the other.
	JsonDocument document(yyjson_read(raw_body.data(), raw_body.size(), QUACKAPI_JSON_READ_FLAGS), yyjson_doc_free);
	if (HasRepeatedField(yyjson_doc_get_root(document.get()))) {
		err_json = ValidationErrorJsonBody("The JSON names a field twice", "json_invalid");
		return false;
	}
	Value valid;
	if (TryCallJsonFunction(con, "json_schema_validate", schema, raw_body, valid) &&
	    valid.type().id() == LogicalTypeId::BOOLEAN && valid.GetValue<bool>()) {
		return true;
	}
	// CREATE ROUTE resolves this dependency before requests start. LOAD is
	// idempotent on the database instance; never install from a request path.
	auto load = con.Query("LOAD json_schema");
	if (load->HasError()) {
		fprintf(stderr, "quackapi: json_schema unavailable: %s\n", load->GetError().c_str());
		err_json = ValidationErrorJsonBody("json_schema extension unavailable", "value_error");
		return false;
	}
	// try() → true on pass, NULL when the function throws (never returns false).
	auto res = con.Query("SELECT try(json_schema_validate(?::JSON, ?::JSON))", Value(schema), Value(raw_body));
	if (res->HasError()) {
		fprintf(stderr, "quackapi: body schema check error: %s\n", res->GetError().c_str());
		err_json = ValidationErrorJsonBody("Body schema validation failed", "value_error");
		return false;
	}
	auto chunk = res->Fetch();
	bool ok = chunk && chunk->size() > 0 && !chunk->GetValue(0, 0).IsNull() && chunk->GetValue(0, 0).GetValue<bool>();
	if (ok) {
		return true;
	}
	// Recover a client-facing message from the bare throw.
	string msg = "Body schema validation failed";
	auto strict = con.Query("SELECT json_schema_validate(?::JSON, ?::JSON)", Value(schema), Value(raw_body));
	if (strict->HasError()) {
		msg = strict->GetError();
		const string prefixes[] = {"Invalid Input Error: ", "Invalid Error: ", "Binder Error: "};
		for (auto &p : prefixes) {
			if (StringUtil::StartsWith(msg, p)) {
				msg = msg.substr(p.size());
				break;
			}
		}
		if (msg.size() > 200) {
			msg = msg.substr(0, 200);
		}
	}
	err_json = ValidationErrorJsonSchema(QuackapiWithoutSql(msg), "value_error", raw_body);
	return false;
}

//! Run the bound transform on one body. False on any failure or NULL, as TryCallJsonFunction.
bool TryTransformTypedBody(Connection &con, QuackapiHandlerCache &cache, const QuackapiCatalogStamp &stamp,
                           const string &body_type, const string &raw_body, Value &out) {
	try {
		auto transform = cache.BodyTransform(con, body_type, stamp);
		Value result;
		con.context->RunFunctionInTransaction([&]() {
			DataChunk input;
			input.Initialize(*con.context, {LogicalType::VARCHAR}, 1);
			input.SetValue(0, 0, Value(raw_body));
			input.SetCardinality(1);
			Vector output(transform->GetReturnType(), 1);
			ExpressionExecutor executor(*con.context, *transform);
			executor.ExecuteExpression(input, output);
			result = output.GetValue(0);
		});
		if (result.IsNull()) {
			return false;
		}
		out = std::move(result);
		return true;
	} catch (std::exception &) {
		return false;
	}
}

//! The 422 for a body that doesn't fit `type`, naming the parts that are wrong. Without such a part it is `message`
//! about the whole body.
string TypedBodyErrorJson(const string &raw_body, const LogicalType &type, const string &message) {
	JsonDocument document(yyjson_read(raw_body.data(), raw_body.size(), QUACKAPI_JSON_READ_FLAGS), yyjson_doc_free);
	if (!document) {
		return ValidationErrorJsonBody("JSON decode error", "json_invalid");
	}
	auto issues = QuackapiNestedIssues(raw_body, type, "[\"body\"]", true);
	return issues.empty() ? ValidationErrorJsonBody(message, "value_error") : QuackapiValidationErrorsJson(issues);
}

//! Run DuckDB's native JSON transform in strict mode. This is deliberately
//! independent of the optional json_schema extension: a BODY TYPE declaration
//! is a DuckDB type structure and validates/coerces through the engine itself.
bool ReadTypedBody(Connection &con, QuackapiHandlerCache &cache, const QuackapiCatalogStamp &stamp,
                   const string &body_type, const string &raw_body, Value &out, string &err_json) {
	if (TryTransformTypedBody(con, cache, stamp, body_type, raw_body, out)) {
		return true;
	}
	// The failure may have aborted the request's shared transaction. Explain it in a fresh one.
	if (con.HasActiveTransaction()) {
		con.context->transaction.Rollback(nullptr);
	}
	// Reading a large body that is wrong throughout is slow in DuckDB, so look for what is wrong before a second time.
	JsonDocument document(yyjson_read(raw_body.data(), raw_body.size(), QUACKAPI_JSON_READ_FLAGS), yyjson_doc_free);
	if (!document) {
		err_json = ValidationErrorJsonBody("JSON decode error", "json_invalid");
		return false;
	}
	try {
		auto type = cache.BodyTransform(con, body_type, stamp)->GetReturnType();
		auto issues = QuackapiNestedIssues(raw_body, type, "[\"body\"]", true);
		if (!issues.empty()) {
			err_json = QuackapiValidationErrorsJson(issues);
			return false;
		}
		// Every value is right, but DuckDB may not read it the way the client wrote it: "on", or a time that ends in Z.
		auto fitted = raw_body;
		if (QuackapiFitJson(fitted, type, QuackapiJsonFields::DROP_UNKNOWN) &&
		    TryTransformTypedBody(con, cache, stamp, body_type, fitted, out)) {
			return true;
		}
	} catch (std::exception &) {
		// DuckDB's own message below says what is wrong.
	}
	auto result = con.Query("SELECT try(json_transform_strict(?::JSON, ?::JSON))", Value(raw_body), Value(body_type));
	// json_transform is supplied by DuckDB's bundled json extension. Test and
	// embedded deployments may turn automatic extension loading off, so load it
	// explicitly only after DuckDB identifies this precise missing dependency.
	if (result->HasError() && result->GetError().find("json extension") != string::npos) {
		auto load = con.Query("LOAD json");
		if (!load->HasError()) {
			result =
			    con.Query("SELECT try(json_transform_strict(?::JSON, ?::JSON))", Value(raw_body), Value(body_type));
		}
	}
	if (!result->HasError()) {
		auto chunk = result->Fetch();
		if (chunk && chunk->size() > 0 && !chunk->GetValue(0, 0).IsNull()) {
			out = chunk->GetValue(0, 0);
			return true;
		}
	}

	string msg = "Body type validation failed";
	auto strict = con.Query("SELECT json_transform_strict(?::JSON, ?::JSON)", Value(raw_body), Value(body_type));
	if (strict->HasError()) {
		msg = strict->GetError();
		const string prefixes[] = {"Invalid Input Error: ", "Invalid Error: ", "Binder Error: "};
		for (auto &prefix : prefixes) {
			if (StringUtil::StartsWith(msg, prefix)) {
				msg = msg.substr(prefix.size());
				break;
			}
		}
	}
	err_json = ValidationErrorJsonBody(QuackapiWithoutSql(msg), "value_error");
	return false;
}

//! The body as its BODY TYPE. A value that DuckDB's transform would change without a word is refused, or read again as
//! what it means.
bool TransformTypedBody(Connection &con, QuackapiHandlerCache &cache, const QuackapiCatalogStamp &stamp,
                        const string &body_type, const string &raw_body, Value &out, string &err_json) {
	if (!ReadTypedBody(con, cache, stamp, body_type, raw_body, out, err_json)) {
		return false;
	}
	vector<QuackapiValidationIssue> issues;
	auto fitted = raw_body;
	if (!QuackapiCheckJsonValues(fitted, out.type(), "[\"body\"]", QuackapiJsonFields::DROP_UNKNOWN, issues)) {
		err_json = QuackapiValidationErrorsJson(issues);
		return false;
	}
	return fitted == raw_body || ReadTypedBody(con, cache, stamp, body_type, fitted, out, err_json);
}

//! Resolve a BODY TYPE containing VARIANT by transforming through JSON leaves.
//! This preserves exact DECIMAL and other typed fields while allowing selected
//! JSON leaves to become VARIANT in the final declared type.
bool ResolveVariantTypedBodyTypes(Connection &con, const string &body_type, LogicalType &intermediate_type,
                                  LogicalType &target_type, string &error) {
	auto load = con.Query("LOAD json");
	if (load->HasError()) {
		error = "JSON extension unavailable";
		return false;
	}
	string normalized_body_type;
	if (!QuackapiDuckdbTransformVariantLeavesAsJson(body_type, normalized_body_type)) {
		error = "BODY TYPE does not contain a valid VARIANT declaration";
		return false;
	}
	auto first = body_type.find_first_not_of(" \t\n\r");
	string sample = "null";
	if (first != string::npos && body_type[first] == '{') {
		sample = "{}";
	} else if (first != string::npos && body_type[first] == '[') {
		sample = "[]";
	}
	auto result = con.Query("SELECT json_transform(?::JSON, ?::JSON)", Value(sample), Value(normalized_body_type));
	if (result->HasError()) {
		error = result->GetError();
		return false;
	}
	auto types = result->GetTypes();
	if (types.empty() || !QuackapiDuckdbTransformRestoreVariantLeaves(types[0], body_type, target_type)) {
		error = "BODY TYPE does not describe a DuckDB value type";
		return false;
	}
	intermediate_type = types[0];
	return true;
}

bool TransformVariantTypedBody(Connection &con, const string &body_type, const string &raw_body, Value &out,
                               string &err_json) {
	LogicalType intermediate_type;
	LogicalType target_type;
	string type_error;
	if (!ResolveVariantTypedBodyTypes(con, body_type, intermediate_type, target_type, type_error)) {
		err_json = ValidationErrorJsonBody(type_error, "value_error");
		return false;
	}
	auto body = raw_body;
	vector<QuackapiValidationIssue> issues;
	if (!QuackapiCheckJsonValues(body, intermediate_type, "[\"body\"]", QuackapiJsonFields::DROP_UNKNOWN, issues)) {
		err_json = QuackapiValidationErrorsJson(issues);
		return false;
	}
	auto transform = [&]() {
		auto json_value = Value(body).CastAs(*con.context, LogicalType::JSON());
		auto intermediate_value = QuackapiCastJson(*con.context, json_value, intermediate_type, true);
		out = QuackapiCastJson(*con.context, intermediate_value, target_type, true);
	};
	try {
		try {
			transform();
		} catch (std::exception &) {
			// The cast refuses fields that the type does not have. Without them it says what else is wrong.
			if (!QuackapiFitJson(body, intermediate_type, QuackapiJsonFields::DROP_UNKNOWN)) {
				throw;
			}
			transform();
		}
		return true;
	} catch (std::exception &ex) {
		err_json = TypedBodyErrorJson(body, intermediate_type, QuackapiWithoutSql(ErrorData(ex).RawMessage()));
		return false;
	}
}

bool IsNumericType(const LogicalType &type) {
	return QuackapiIsWholeNumber(type) || type.id() == LogicalTypeId::FLOAT || type.id() == LogicalTypeId::DOUBLE ||
	       type.id() == LogicalTypeId::DECIMAL;
}

//! Look up a PARAM spec by name (case-insensitive).
const QuackapiParamSpec *FindParamSpec(const vector<QuackapiParamSpec> &specs, const string &name) {
	for (auto &s : specs) {
		if (StringUtil::Lower(s.name) == StringUtil::Lower(name)) {
			return &s;
		}
	}
	return nullptr;
}

//! True for text with the shape of one number: an optional minus, then digits, letters (hex, exponent),
//! '_' and '.', with a sign only after an exponent. Client text must pass this before it reaches the SQL
//! parser, whose time grows with the square of nested parentheses and which no query deadline interrupts.
bool LooksLikeNumericLiteral(string raw) {
	StringUtil::Trim(raw);
	idx_t i = !raw.empty() && raw[0] == '-' ? 1 : 0;
	if (i >= raw.size() || !(StringUtil::CharacterIsDigit(raw[i]) || raw[i] == '.')) {
		return false;
	}
	for (; i < raw.size(); i++) {
		const char c = raw[i];
		const bool exponent_sign = (c == '-' || c == '+') && (raw[i - 1] == 'e' || raw[i - 1] == 'E');
		if (!StringUtil::CharacterIsAlphaNumeric(c) && c != '_' && c != '.' && !exponent_sign) {
			return false;
		}
	}
	return true;
}

//! Apply FastAPI-style numeric/string constraints. Returns false and fills
//! msg/type when violated.
bool IsMultipleOf(const Value &value, const Value &factor) {
	Value whole, whole_factor;
	string error;
	if (value.type().IsIntegral() && factor.type().IsIntegral() &&
	    QuackapiTryCast(value, LogicalType::HUGEINT, whole, &error) &&
	    QuackapiTryCast(factor, LogicalType::HUGEINT, whole_factor, &error)) {
		return HugeIntValue::Get(whole) % HugeIntValue::Get(whole_factor) == hugeint_t(0);
	}
	// 0.3 is a multiple of 0.1 for whoever wrote it, whatever binary fractions say.
	const auto number = value.GetValue<double>();
	const auto step = factor.GetValue<double>();
	const auto rest = std::fabs(std::fmod(number, step));
	const auto tolerance = std::fabs(number) * 4 * std::numeric_limits<double>::epsilon();
	return std::isfinite(number) && (rest <= tolerance || std::fabs(rest - step) <= tolerance);
}

//! The kind of number a value is, for comparing two without a cast: 1 fits int64, 2 is a double.
int PlainNumberKind(const Value &value) {
	switch (value.type().id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		return 1;
	case LogicalTypeId::DOUBLE:
		return 2;
	default:
		return 0;
	}
}

//! left >= right, as DuckDB compares the two. Whole numbers and doubles, the usual case of a limit on a
//! parameter, are compared as they are; DuckDB's comparison of two Values casts both on every call.
bool AtLeast(const Value &left, const Value &right) {
	const auto left_kind = PlainNumberKind(left);
	const auto right_kind = PlainNumberKind(right);
	if (left_kind == 1 && right_kind == 1) {
		return left.GetValue<int64_t>() >= right.GetValue<int64_t>();
	}
	if (left_kind != 0 && right_kind != 0) {
		const auto left_number = left.GetValue<double>();
		const auto right_number = right.GetValue<double>();
		if (!Value::IsNan(left_number) && !Value::IsNan(right_number)) {
			return left_number >= right_number;
		}
	}
	return ValueOperations::GreaterThanEquals(left, right);
}

//! ["query","tag"] -> ["query","tag",1]
string ElementLoc(string loc_json, idx_t index) {
	loc_json.insert(loc_json.size() - 1, "," + std::to_string(index));
	return loc_json;
}

bool CheckParamConstraints(const QuackapiParamSpec &spec, const string &raw, const Value &bound, string &msg,
                           string &err_type, bool native_variant = false) {
	// The binder validates UTF-8 before calling this function. Count code points,
	// not bytes, to match character-based min_length/max_length constraints.
	idx_t character_count = 0;
	if (spec.has_min_length || spec.has_max_length) {
		for (unsigned char byte : raw) {
			character_count += (byte & 0xc0) != 0x80;
		}
	}
	if ((spec.has_min_length || spec.has_max_length) && native_variant && !bound.IsNull() &&
	    bound.type().id() != LogicalTypeId::VARCHAR) {
		msg = "Input should be a valid string";
		err_type = "string_type";
		return false;
	}
	if (spec.has_min_length && character_count < spec.min_length) {
		msg = StringUtil::Format("String should have at least %llu character%s", (unsigned long long)spec.min_length,
		                         spec.min_length == 1 ? "" : "s");
		err_type = "string_too_short";
		return false;
	}
	if (spec.has_max_length && character_count > spec.max_length) {
		msg = StringUtil::Format("String should have at most %llu character%s", (unsigned long long)spec.max_length,
		                         spec.max_length == 1 ? "" : "s");
		err_type = "string_too_long";
		return false;
	}
	if (!QuackapiMatchesPattern(spec, raw)) {
		msg = "String should match pattern '" + spec.pattern + "'";
		err_type = "string_pattern_mismatch";
		return false;
	}
	if (!spec.has_ge && !spec.has_gt && !spec.has_le && !spec.has_lt && !spec.has_multiple_of) {
		return true;
	}
	if (bound.IsNull()) {
		return true;
	}
	// Keep the request's native numeric type for exact comparisons. VARCHAR
	// parameters may still carry numeric text; parse only a single numeric
	// literal, using DuckDB's own parser and literal conversion.
	Value numeric = bound;
	if (bound.type().id() == LogicalTypeId::BOOLEAN) {
		numeric = bound.DefaultCastAs(LogicalType::TINYINT);
	} else if (!IsNumericType(bound.type()) && native_variant) {
		msg = "Input should be a valid number";
		err_type = "float_type";
		return false;
	} else if (!IsNumericType(bound.type())) {
		try {
			if (!LooksLikeNumericLiteral(raw)) {
				throw InvalidInputException("Expected a numeric literal");
			}
			auto parser = Parser::GetBuiltinParser();
			auto expression = parser.ParseSingleExpression(raw);
			if (expression->HasAlias() || expression->GetExpressionClass() != ExpressionClass::CONSTANT) {
				throw InvalidInputException("Expected a numeric literal");
			}
			const auto &literal = expression->Cast<ConstantExpression>().GetLiteral();
			if (!literal.IsNumeric()) {
				throw InvalidInputException("Expected a numeric literal");
			}
			numeric = literal.ToValue();
		} catch (...) {
			msg = "Input should be a valid number, unable to parse string as a number";
			err_type = "float_parsing";
			return false;
		}
	}
	if (numeric.IsNull()) {
		return true;
	}
	if ((numeric.type().id() == LogicalTypeId::DOUBLE || numeric.type().id() == LogicalTypeId::FLOAT) &&
	    Value::IsNan(numeric.GetValue<double>())) {
		// DuckDB sorts NaN above every other number.
		msg = "Input should be a finite number";
		err_type = "finite_number";
		return false;
	}
	if (spec.has_ge && !AtLeast(numeric, spec.ge)) {
		msg = "Input should be greater than or equal to " + spec.ge.ToString();
		err_type = "greater_than_equal";
		return false;
	}
	if (spec.has_gt && AtLeast(spec.gt, numeric)) {
		msg = "Input should be greater than " + spec.gt.ToString();
		err_type = "greater_than";
		return false;
	}
	if (spec.has_le && !AtLeast(spec.le, numeric)) {
		msg = "Input should be less than or equal to " + spec.le.ToString();
		err_type = "less_than_equal";
		return false;
	}
	if (spec.has_lt && AtLeast(numeric, spec.lt)) {
		msg = "Input should be less than " + spec.lt.ToString();
		err_type = "less_than";
		return false;
	}
	if (spec.has_multiple_of && !IsMultipleOf(numeric, spec.multiple_of)) {
		msg = "Input should be a multiple of " + spec.multiple_of.ToString();
		err_type = "multiple_of";
		return false;
	}
	return true;
}

//! MIN_ITEMS and MAX_ITEMS.
bool CheckItemCount(const QuackapiParamSpec &spec, idx_t count, string &msg, string &err_type) {
	const bool too_short = spec.has_min_items && count < spec.min_items;
	if (!too_short && !(spec.has_max_items && count > spec.max_items)) {
		return true;
	}
	const auto limit = too_short ? spec.min_items : spec.max_items;
	auto issue = QuackapiItemCountIssue(string(), too_short, limit, count);
	msg = std::move(issue.message);
	err_type = std::move(issue.type);
	return false;
}

//! Every rule of a PARAM but MIN_ITEMS and MAX_ITEMS holds for each element of a list. An issue names the position:
//! ["body","tags",1].
void CheckElements(const QuackapiParamSpec &spec, const Value &list, const string &loc_json,
                   vector<QuackapiValidationIssue> &issues) {
	if (!spec.has_ge && !spec.has_gt && !spec.has_le && !spec.has_lt && !spec.has_multiple_of && !spec.has_min_length &&
	    !spec.has_max_length && !spec.regex) {
		return;
	}
	auto &children =
	    list.type().id() == LogicalTypeId::LIST ? ListValue::GetChildren(list) : ArrayValue::GetChildren(list);
	for (idx_t i = 0; i < children.size(); i++) {
		string message, error_type;
		if (!children[i].IsNull() &&
		    !CheckParamConstraints(spec, children[i].ToString(), children[i], message, error_type)) {
			issues.push_back({ElementLoc(loc_json, i), message, error_type});
		}
	}
}

//! False for text that is not UTF-8, and for JSON nested deeper than a JSON body may be: a handler that reads it as a
//! VARIANT would overflow the stack. Other text may hold as many brackets as it likes.
bool CheckText(const string &raw, QuackapiValidationIssue &issue) {
	if (!QuackapiIsValidUtf8(raw)) {
		issue = QuackapiUnicodeIssue(issue.loc_json);
		return false;
	}
	const auto start = raw.find_first_not_of(" \t\r\n");
	if (start == string::npos || (raw[start] != '[' && raw[start] != '{') ||
	    !QuackapiJsonNestingExceeds(raw, QUACKAPI_MAX_JSON_NESTING) ||
	    !JsonDocument(yyjson_read(raw.data(), raw.size(), QUACKAPI_JSON_READ_FLAGS), yyjson_doc_free)) {
		return true;
	}
	issue = {issue.loc_json, NestingMessage(), "json_invalid"};
	return false;
}

//! Binds one text value of a stream or a WebSocket message. When it is false, `err_json` is the 422.
bool BindParamValue(const string &raw, const LogicalType &expected, const string &loc_kind, const string &param_name,
                    BoundParameterData &out, string &err_json) {
	QuackapiValidationIssue issue;
	Value value;
	if (CheckText(raw, issue) && QuackapiCastText(raw, expected, value, issue)) {
		out = BoundParameterData(std::move(value));
		return true;
	}
	issue.loc_json = ValidationLocJson(loc_kind, param_name);
	err_json = QuackapiValidationErrorsJson({issue});
	return false;
}

//! Every value a form body gives one field, in order.
vector<string> FormFieldValues(const string &body, const string &name) {
	vector<string> values;
	for (auto &pair : StringUtil::Split(body, '&')) {
		auto eq = pair.find('=');
		if (StringUtil::CIEquals(quackapi_httplib::decode_query_component(pair.substr(0, eq), true), name)) {
			values.push_back(eq == string::npos ? string()
			                                    : quackapi_httplib::decode_query_component(pair.substr(eq + 1), true));
		}
	}
	return values;
}

//! Every value the query string, form or multipart body gives a list parameter: ?tag=a&tag=b.
vector<string> RepeatedParamValues(const quackapi_httplib::Request &req, const string &name, const string &loc_kind,
                                   bool form, bool multipart) {
	vector<string> values;
	if (loc_kind == "query") {
		// Not the merged req.params, which also holds a form body.
		auto question = req.target.find('?');
		return question == string::npos ? values : FormFieldValues(req.target.substr(question + 1), name);
	}
	if (loc_kind == "body" && form) {
		return FormFieldValues(req.body, name);
	}
	if (loc_kind == "body" && multipart) {
		for (auto &field : req.form.fields) {
			if (StringUtil::CIEquals(field.first, name)) {
				values.push_back(field.second.content);
			}
		}
	}
	if (loc_kind == "header") {
		auto lines = req.headers.equal_range(name);
		for (auto line = lines.first; line != lines.second; ++line) {
			values.push_back(line->second);
		}
	}
	return values;
}

//! Casts and checks each value of a list parameter. An issue names the position: ["query", "tag", 1].
bool BindParamList(const QuackapiParamSpec *spec, const vector<string> &values, const LogicalType &type,
                   const string &loc_json, Value &out, vector<QuackapiValidationIssue> &issues) {
	auto &child = ListType::GetChildType(type);
	vector<Value> children;
	const auto issues_before = issues.size();
	for (idx_t i = 0; i < values.size() && issues.size() < issues_before + QUACKAPI_MAX_BODY_ISSUES; i++) {
		auto fail = [&](const string &message, const string &error_type) {
			issues.push_back({ElementLoc(loc_json, i), message, error_type});
		};
		Value value;
		QuackapiValidationIssue issue {ElementLoc(loc_json, i), "", ""};
		if (!CheckText(values[i], issue)) {
			issues.push_back(std::move(issue));
			continue;
		}
		string message, error_type;
		if (!QuackapiCastText(values[i], child, value, issue)) {
			fail(issue.message, issue.type);
		} else if (spec && !CheckParamConstraints(*spec, values[i], value, message, error_type)) {
			fail(message, error_type);
		} else {
			children.push_back(std::move(value));
		}
	}
	string count_message, count_type;
	if (issues.size() == issues_before && spec && !CheckItemCount(*spec, children.size(), count_message, count_type)) {
		issues.push_back({loc_json, count_message, count_type});
	}
	out = Value::LIST(child, std::move(children));
	return issues.size() == issues_before;
}

//! `with_content` is false for a handler that reads the content from a parameter of its own.
Value UploadValue(const LogicalType &type, const quackapi_httplib::FormData &file, bool with_content = true) {
	return Value::STRUCT(type, {Value(file.filename), Value(file.content_type),
	                            Value::BIGINT(NumericCast<int64_t>(file.content.size())),
	                            with_content ? Value::BLOB_RAW(file.content) : Value(LogicalType::BLOB)});
}

//! The content of the file sent for a PARAM of type UPLOAD. NULL without a usable file: BindUpload says what is
//! wrong with the request then.
Value UploadContent(const quackapi_httplib::Request &req, const QuackapiParamSpec &spec) {
	auto &wire_name = spec.external_name.empty() ? spec.name : spec.external_name;
	const quackapi_httplib::FormData *file = nullptr;
	for (auto &entry : req.form.files) {
		if (StringUtil::CIEquals(entry.first, wire_name)) {
			// The last one, as in BindUpload.
			file = &entry.second;
		}
	}
	if (!file || !Value::StringIsValid(file->filename) || !Value::StringIsValid(file->content_type)) {
		return Value(LogicalType::BLOB);
	}
	return Value::BLOB_RAW(file->content);
}

//! Binds a PARAM of type UPLOAD or UPLOAD[] to the files sent under its name. Without `out` it only checks them,
//! which copies no file.
bool BindUpload(const quackapi_httplib::Request &req, const QuackapiReceivedBody *received,
                const QuackapiParamSpec &spec, Value *out, QuackapiValidationIssue &issue, bool with_content = true) {
	auto &wire_name = spec.external_name.empty() ? spec.name : spec.external_name;
	issue.loc_json = ValidationLocJson("body", wire_name);
	const bool many = spec.type.id() == LogicalTypeId::LIST;
	const auto type = many ? ListType::GetChildType(spec.type) : spec.type;
	vector<Value> files;
	idx_t count = 0;
	for (auto &entry : req.form.files) {
		// quackapi_request() has all parts here, also those that went to disk.
		if (QuackapiIsFile(spec) || !StringUtil::CIEquals(entry.first, wire_name)) {
			continue;
		}
		if (!Value::StringIsValid(entry.second.filename) || !Value::StringIsValid(entry.second.content_type)) {
			issue = QuackapiUnicodeIssue(issue.loc_json);
			return false;
		}
		count++;
		if (out) {
			files.push_back(UploadValue(type, entry.second, with_content));
		}
	}
	if (received && QuackapiIsFile(spec)) {
		for (auto &file : received->Files()) {
			// A body that is no form is the file itself.
			if (!file->field.empty() && !StringUtil::CIEquals(file->field, wire_name)) {
				continue;
			}
			count++;
			if (out) {
				files.push_back(
				    Value::STRUCT(type, {file->filename, file->content_type,
				                         Value::BIGINT(NumericCast<int64_t>(file->size)), Value(file->path)}));
			}
		}
	}
	if (count == 0) {
		if (req.form.has_field(wire_name)) {
			issue = {issue.loc_json, "Input should be an uploaded file", "value_error"};
			return false;
		}
		if (spec.has_default) {
			if (out) {
				*out = Value(spec.type);
			}
			return true;
		}
		issue = {issue.loc_json, "Field required", "missing"};
		return false;
	}
	if (many && req.form.has_field(wire_name)) {
		issue = {ValidationLocJson("body", spec.name), "Input should be a list of uploaded files, and one is text",
		         "value_error"};
		return false;
	}
	if (!many) {
		// The last one, as for any field that is there once.
		if (out) {
			*out = std::move(files.back());
		}
		return true;
	}
	if (!CheckItemCount(spec, count, issue.message, issue.type)) {
		return false;
	}
	if (out) {
		*out = Value::LIST(type, std::move(files));
	}
	return true;
}

//! Mark quoted text and comments before looking for $params. The DuckDB lexer
//! owns SQL quoting rules, including dollar-quoted bodies, so route body
//! detection cannot mistake '$body' in a literal or comment for a request
//! parameter.
vector<bool> ProtectedSqlText(const string &sql) {
	vector<bool> protected_text(sql.size(), false);
	auto tokens = Parser::Tokenize(sql);
	for (idx_t t = 0; t < tokens.size(); t++) {
		auto &token = tokens[t];
		if (token.type != SimplifiedTokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT &&
		    token.type != SimplifiedTokenType::SIMPLIFIED_TOKEN_COMMENT &&
		    !(token.start < sql.size() && sql[token.start] == '"')) {
			continue;
		}
		auto end = t + 1 < tokens.size() ? tokens[t + 1].start : sql.size();
		for (idx_t p = token.start; p < end && p < sql.size(); p++) {
			protected_text[p] = true;
		}
	}
	return protected_text;
}

//! Parse request SQL without executing it. The /sql route delegates the
//! submitted text to a dynamic SQL table function; some remote query paths
//! report parser failures as an empty result instead of an error result.
//! Extracting each statement preserves valid multi-statement input without
//! binding against the route server's catalog instead of the remote database.
bool ValidateRequestSql(Connection &con, const string &sql, string &error) {
	try {
		auto statements = con.ExtractStatements(sql);
		if (statements.empty()) {
			error = "No statement to parse!";
			return false;
		}
		return true;
	} catch (std::exception &ex) {
		error = ErrorData(ex).Message();
		return false;
	} catch (...) {
		error = "unknown SQL validation error";
		return false;
	}
}

//! Execute request SQL text for an exec route (`AS $sql`): every statement in
//! order on the request connection, stopping at the first failure. The last
//! statement's result is the response. Unlike Connection::Query(string), which
//! answers with the first statement that produces rows, a batch such as
//! `CREATE …; INSERT …; SELECT …` answers with its final SELECT. When `stop` answers
//! true before a statement, that statement and the rest never run.
bool ExecuteRequestSqlInternal(Connection &con, const string &sql, unique_ptr<QueryResult> &result, string &error,
                               const std::function<bool()> &stop) {
	// DuckDB's statement extraction truncates at the first null byte, which
	// would silently drop the tail of the batch while executing the prefix.
	// Null bytes are never legitimate in request SQL text.
	if (sql.find('\0') != string::npos) {
		error = "SQL text must not contain null bytes";
		return false;
	}
	vector<unique_ptr<SQLStatement>> statements;
	try {
		statements = con.ExtractStatements(sql);
		for (auto &statement : statements) {
			error = QuackapiNestedStatementError(*statement);
			if (!error.empty()) {
				return false;
			}
		}
	} catch (std::exception &ex) {
		error = ErrorData(ex).Message();
		return false;
	}
	if (statements.empty()) {
		error = "No statement to execute";
		return false;
	}
	const auto statement_count = statements.size();
	for (idx_t i = 0; i < statement_count; i++) {
		// DuckDB clears an interrupt as each statement starts, so one that lands after the
		// previous statement's last check is seen only here.
		if (stop()) {
			error =
			    StringUtil::Format("Statement %llu of %llu not run: the call was cancelled", i + 1, statement_count);
			return false;
		}
		unique_ptr<QueryResult> statement_result = con.Query(std::move(statements[i]));
		if (statement_result->HasError()) {
			error = statement_result->GetError();
			if (statement_count > 1) {
				error = StringUtil::Format("Statement %llu of %llu failed: %s", i + 1, statement_count, error);
			}
			return false;
		}
		result = std::move(statement_result);
	}
	return true;
}

bool ExecuteRequestSql(Connection &con, const string &sql, unique_ptr<QueryResult> &result, string &error,
                       const std::function<bool()> &stop, const string &origin = "quackapi") {
	QuackapiBeginSqlSubmission(con, origin);
	auto state = con.context->registered_state->Get<QuackapiSqlSubmissionState>("quackapi.sql_submission");
	struct ResetSubmission {
		shared_ptr<QuackapiSqlSubmissionState> state;
		~ResetSubmission() {
			state->Reset();
		}
	} reset {state};
	auto begin = Timestamp::GetCurrentTimestamp();
	auto started = std::chrono::steady_clock::now();
	auto finish = [&](bool success) {
		QuackapiLogSqlSubmission(con, sql, begin,
		                         std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(),
		                         origin, success, error);
	};
	try {
		bool success = ExecuteRequestSqlInternal(con, sql, result, error, stop);
		finish(success);
		return success;
	} catch (std::exception &ex) {
		error = ErrorData(ex).Message();
		if (state->id != DConstants::INVALID_INDEX)
			finish(false);
		throw;
	}
}

//! Resolve the native DuckDB type represented by a BODY TYPE declaration.
//! This lets route SQL use $body.items directly: the server inserts the cast
//! from the one declaration before DuckDB prepares the handler.
bool ResolveTypedBodySqlType(Connection &con, const string &body_type, string &sql_type, string &error) {
	if (QuackapiDuckdbTransformHasVariant(body_type)) {
		LogicalType intermediate_type;
		LogicalType target_type;
		if (!ResolveVariantTypedBodyTypes(con, body_type, intermediate_type, target_type, error)) {
			return false;
		}
		sql_type = target_type.ToString();
		return true;
	}
	auto first = body_type.find_first_not_of(" \t\n\r");
	string sample = "null";
	if (first != string::npos && body_type[first] == '{') {
		sample = "{}";
	} else if (first != string::npos && body_type[first] == '[') {
		sample = "[]";
	}
	auto result = con.Query("SELECT typeof(json_transform(?::JSON, ?::JSON))", Value(sample), Value(body_type));
	if (result->HasError()) {
		// Without the line of SQL, which is not the author's.
		error = QuackapiWithoutSql(result->GetErrorObject().RawMessage());
		return false;
	}
	auto chunk = result->Fetch();
	if (!chunk || chunk->size() == 0 || chunk->GetValue(0, 0).IsNull()) {
		error = "BODY TYPE does not describe a DuckDB value type";
		return false;
	}
	sql_type = chunk->GetValue(0, 0).GetValue<string>();
	return true;
}

bool IsBodyParameterAt(const string &sql, const vector<bool> &protected_text, idx_t index) {
	if (index + 5 > sql.size() || protected_text[index] || sql[index] != '$') {
		return false;
	}
	if (StringUtil::Lower(sql.substr(index + 1, 4)) != "body") {
		return false;
	}
	if (index + 5 < sql.size()) {
		auto next = sql[index + 5];
		if ((next >= 'A' && next <= 'Z') || (next >= 'a' && next <= 'z') || (next >= '0' && next <= '9') ||
		    next == '_') {
			return false;
		}
	}
	return true;
}

string RewriteTypedBodyParameter(const string &sql, const string &sql_type) {
	if (QuackapiScript::Is(sql)) {
		auto script = QuackapiScript::Parse(sql);
		for (auto &step : script.steps) {
			step.sql = RewriteTypedBodyParameter(step.sql, sql_type);
		}
		return script.ToString();
	}
	auto protected_text = ProtectedSqlText(sql);
	string rewritten;
	rewritten.reserve(sql.size() + sql_type.size());
	for (idx_t i = 0; i < sql.size();) {
		if (IsBodyParameterAt(sql, protected_text, i)) {
			// Preserve a developer-supplied explicit cast for compatibility.
			if (i + 6 < sql.size() && sql[i + 5] == ':' && sql[i + 6] == ':') {
				rewritten += sql.substr(i, 5);
			} else {
				rewritten += "($body::" + sql_type + ")";
			}
			i += 5;
			continue;
		}
		rewritten += sql[i++];
	}
	return rewritten;
}

enum class TextUse : uint8_t {
	//! The planner knows better, or nobody does.
	OTHER,
	//! Read as text: $q::VARCHAR, CAST($q AS VARCHAR), $q || '%'.
	TEXT,
	//! Cast to text and then to something else, $q::VARCHAR::INTEGER. The planner says VARCHAR and yet it may be
	//! rounded.
	TEXT_THEN_CAST
};

//! How the $name in sql[begin, end) is used where it stands. OTHER when in doubt.
TextUse FindTextUse(const string &sql, idx_t begin, idx_t end) {
	auto skip_spaces = [&sql](idx_t at) {
		while (at < sql.size() && StringUtil::CharacterIsSpace(sql[at])) {
			at++;
		}
		return at;
	};
	auto word_end = [&sql](idx_t at) {
		while (at < sql.size() && (StringUtil::CharacterIsAlphaNumeric(sql[at]) || sql[at] == '_')) {
			at++;
		}
		return at;
	};
	auto at = skip_spaces(end);
	if (sql.compare(at, 2, "||") == 0) {
		return TextUse::TEXT;
	}
	const bool standard_cast = StringUtil::CIEquals(sql.substr(at, word_end(at) - at), "as");
	if (standard_cast) {
		auto before = sql.substr(0, begin);
		StringUtil::RTrim(before);
		if (before.empty() || before.back() != '(') {
			return TextUse::OTHER;
		}
		before.pop_back();
		StringUtil::RTrim(before);
		auto word = before.size();
		while (word > 0 && (StringUtil::CharacterIsAlphaNumeric(before[word - 1]) || before[word - 1] == '_')) {
			word--;
		}
		if (!StringUtil::CIEquals(before.substr(word), "cast")) {
			return TextUse::OTHER;
		}
	} else if (sql.compare(at, 2, "::") != 0) {
		auto before = sql.substr(0, begin);
		StringUtil::RTrim(before);
		return StringUtil::EndsWith(before, "||") ? TextUse::TEXT : TextUse::OTHER;
	}
	at = skip_spaces(at + 2);
	const auto type_end = word_end(at);
	const auto type = StringUtil::Upper(sql.substr(at, type_end - at));
	if (type != "VARCHAR" && type != "TEXT" && type != "STRING") {
		return TextUse::OTHER;
	}
	at = skip_spaces(type_end);
	if (standard_cast) {
		if (at >= sql.size() || sql[at] != ')') {
			return TextUse::OTHER;
		}
		at = skip_spaces(at + 1);
	}
	if (sql.compare(MinValue<idx_t>(at, sql.size()), 2, "::") == 0) {
		return TextUse::TEXT_THEN_CAST;
	}
	return at < sql.size() && (sql[at] == '[' || sql[at] == '(') ? TextUse::OTHER : TextUse::TEXT;
}

QuackapiHandlerNames DollarNames(const string &sql) {
	QuackapiHandlerNames names;
	case_insensitive_set_t other_uses;
	auto protected_text = ProtectedSqlText(sql);
	for (idx_t i = 0; i < sql.size(); i++) {
		if (protected_text[i] || sql[i] != '$') {
			continue;
		}
		if (i + 1 >= sql.size() || !((sql[i + 1] >= 'A' && sql[i + 1] <= 'Z') ||
		                             (sql[i + 1] >= 'a' && sql[i + 1] <= 'z') || sql[i + 1] == '_')) {
			continue;
		}
		idx_t j = i + 1;
		while (j < sql.size() && ((sql[j] >= 'A' && sql[j] <= 'Z') || (sql[j] >= 'a' && sql[j] <= 'z') ||
		                          (sql[j] >= '0' && sql[j] <= '9') || sql[j] == '_')) {
			j++;
		}
		auto name = sql.substr(i + 1, j - (i + 1));
		const auto use = FindTextUse(sql, i, j);
		(use == TextUse::TEXT ? names.text : other_uses).insert(name);
		if (use == TextUse::TEXT_THEN_CAST) {
			names.text_then_cast.insert(name);
		}
		names.all.push_back(std::move(name));
		i = j - 1;
	}
	for (auto &name : other_uses) {
		names.text.erase(name);
	}
	return names;
}

//! How often `expression` reads one of `parameters`, not counting its subqueries.
static idx_t CountParameters(const ParsedExpression &expression, const case_insensitive_map_t<string> &parameters) {
	if (expression.GetExpressionClass() == ExpressionClass::PARAMETER) {
		return parameters.count(expression.Cast<ParameterExpression>().Identifier().GetIdentifierName());
	}
	idx_t count = 0;
	ParsedExpressionIterator::EnumerateChildren(
	    expression, [&](const ParsedExpression &child) { count += CountParameters(child, parameters); });
	return count;
}

//! How often `sql` reads one of `parameters` in a place where a parameter means what `$file.content` means there.
//! That is not everywhere: a column without a name is called by its expression, which would then be the
//! parameter's, and GROUP BY takes no bare parameter. So these are the places that are known to be the same: the
//! named columns, WHERE, HAVING and QUALIFY of a SELECT, and what an INSERT or UPDATE stores. RETURNING takes no
//! parameter at all.
static idx_t CountPlainUses(const string &sql, const case_insensitive_map_t<string> &parameters) {
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(sql);
	if (parser.statements.size() != 1) {
		return 0;
	}
	idx_t count = 0;
	auto in = [&](const unique_ptr<ParsedExpression> &expression) {
		if (expression) {
			count += CountParameters(*expression, parameters);
		}
	};
	auto &statement = *parser.statements[0];
	const QueryNode *node = nullptr;
	// What an INSERT selects is stored, and its names are not seen.
	bool names_show = true;
	if (statement.type == StatementType::SELECT_STATEMENT) {
		node = statement.Cast<SelectStatement>().node.get();
	} else if (statement.type == StatementType::INSERT_STATEMENT) {
		auto &insert = *statement.Cast<InsertStatement>().node;
		if (insert.select_statement) {
			node = insert.select_statement->node.get();
			names_show = false;
		}
	} else if (statement.type == StatementType::UPDATE_STATEMENT) {
		auto &update = *statement.Cast<UpdateStatement>().node;
		if (update.set_info) {
			in(update.set_info->condition);
			for (auto &expression : update.set_info->expressions) {
				in(expression);
			}
		}
	}
	if (!node || node->type != QueryNodeType::SELECT_NODE) {
		return count;
	}
	auto &select = node->Cast<SelectNode>();
	// Grouping and DISTINCT may take a column for a key, and a bare parameter is no key.
	if (!select.groups.group_expressions.empty() || select.aggregate_handling != AggregateHandling::STANDARD_HANDLING) {
		return count;
	}
	for (auto &modifier : select.modifiers) {
		if (modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
			return count;
		}
	}
	for (auto &column : select.select_list) {
		if (!names_show || column->HasAlias()) {
			in(column);
		}
	}
	in(select.where_clause);
	in(select.having);
	in(select.qualify);
	if (!names_show && select.from_table && select.from_table->type == TableReferenceType::EXPRESSION_LIST) {
		for (auto &row : select.from_table->Cast<ExpressionListRef>().values) {
			for (auto &value : row) {
				in(value);
			}
		}
	}
	return count;
}

//! Gives each place where `sql` reads the content of one of the files called `uploads`, as in `$file.content`, a
//! parameter of its own. See QuackapiUploadFields. A file that the handler also uses whole, as in `$file` or
//! `$file['content']`, is left as it is, and so is everything in literals and comments. So is a handler that reads
//! the content anywhere but in the places of CountPlainUses.
QuackapiUploadFields SplitUploadFields(const string &sql, const vector<string> &uploads) {
	// The fields of an UPLOAD. Reading one of the others leaves the content alone.
	static const char *const FIELDS[] = {"content", "filename", "content_type", "size"};
	struct Use {
		idx_t from;
		idx_t to;
		string upload;
	};
	vector<Use> uses;
	case_insensitive_set_t names;
	case_insensitive_set_t used_whole;
	auto is_word = [&](idx_t at) {
		return at < sql.size() && (StringUtil::CharacterIsAlphaNumeric(sql[at]) || sql[at] == '_');
	};
	auto protected_text = ProtectedSqlText(sql);
	for (idx_t i = 0; i + 1 < sql.size(); i++) {
		if (!protected_text[i] && sql[i] == '$' && sql[i + 1] == '"') {
			// `$"file"` may be one of the files, and would read it without its content.
			return QuackapiUploadFields();
		}
		if (protected_text[i] || sql[i] != '$' || !is_word(i + 1) || StringUtil::CharacterIsDigit(sql[i + 1])) {
			continue;
		}
		const idx_t name_start = i + 1;
		idx_t name_end = name_start;
		while (is_word(name_end)) {
			name_end++;
		}
		auto name = sql.substr(name_start, name_end - name_start);
		names.insert(name);
		i = name_end - 1;
		for (auto &upload : uploads) {
			if (!StringUtil::CIEquals(upload, name)) {
				continue;
			}
			idx_t field_end = name_end + 1;
			while (is_word(field_end)) {
				field_end++;
			}
			idx_t field = 0;
			const auto word = name_end < sql.size() && sql[name_end] == '.'
			                      ? sql.substr(name_end + 1, field_end - (name_end + 1))
			                      : "";
			while (field < 4 && !StringUtil::CIEquals(word, FIELDS[field])) {
				field++;
			}
			if (field == 4) {
				used_whole.insert(upload);
			} else if (field == 0) {
				uses.push_back({name_start, field_end, upload});
				i = field_end - 1;
			}
		}
	}
	QuackapiUploadFields split;
	idx_t replaced = 0;
	idx_t copied = 0;
	for (auto &use : uses) {
		auto parameter = "quackapi_upload_content_of_" + use.upload;
		if (used_whole.count(use.upload) || names.count(parameter)) {
			continue;
		}
		split.sql.append(sql, copied, use.from - copied);
		split.sql += parameter;
		copied = use.to;
		split.content_of[parameter] = use.upload;
		split.uploads.insert(use.upload);
		replaced++;
	}
	if (split.content_of.empty()) {
		return split;
	}
	split.sql.append(sql, copied, string::npos);
	try {
		if (CountPlainUses(split.sql, split.content_of) == replaced) {
			return split;
		}
	} catch (std::exception &) { // NOLINT: preparing the handler as it is written reports what is wrong with it
	}
	return QuackapiUploadFields();
}

struct RouteMatch {
	bool matched = false;
	//! In the request's list of live routes, which outlives the request, or `own`. Never null.
	const QuackapiRoute *route = &NoRoute();
	//! Set when the request changes its route, or uses one that nobody created.
	unique_ptr<QuackapiRoute> own;

	//! The route as a copy that this request may change.
	QuackapiRoute &OwnRoute() {
		own = make_uniq<QuackapiRoute>(*route);
		route = own.get();
		return *own;
	}

	static const QuackapiRoute &NoRoute() {
		static const QuackapiRoute none;
		return none;
	}

	// captured path params (name -> raw value)
	vector<std::pair<string, string>> path_params;
};

struct StreamMatch {
	bool matched = false;
	QuackapiStream stream;
	vector<std::pair<string, string>> path_params;
};

//! One result row as a JSON object: one WebSocket frame.
string RowJsonObject(const vector<string> &names, const vector<Value> &cols) {
	string json = "{";
	bool first = true;
	for (idx_t c = 0; c < names.size() && c < cols.size(); c++) {
		if (!first) {
			json += ",";
		}
		first = false;
		json += "\"" + QuackapiJsonEscape(names[c]) + "\":" + QuackapiValueToJson(cols[c]);
	}
	json += "}";
	return json;
}

//! Trailing-slash presence for paths other than "/".
bool HasTrailingSlash(const string &path) {
	return path.size() > 1 && path.back() == '/';
}

string StripTrailingSlash(const string &path) {
	if (HasTrailingSlash(path)) {
		return path.substr(0, path.size() - 1);
	}
	return path;
}

//! A decoded request path as the path of a Location header. One slash between segments: a path
//! that starts with two is another host to a browser. Bytes with a meaning in a URL are encoded.
string EncodeLocationPath(const string &path) {
	static const char *const HEX = "0123456789ABCDEF";
	static const string PLAIN = "-._~!$&'()*+,;=:@";
	string out;
	for (auto &segment : QuackapiSplitPath(path)) {
		out += '/';
		for (unsigned char ch : segment) {
			if (StringUtil::CharacterIsAlphaNumeric(static_cast<char>(ch)) || PLAIN.find(ch) != string::npos) {
				out += static_cast<char>(ch);
			} else {
				out += '%';
				out += HEX[ch >> 4];
				out += HEX[ch & 0xF];
			}
		}
	}
	if (HasTrailingSlash(path)) {
		out += '/';
	}
	return out;
}

//! Match a request path against a route pattern. ':name' and '{name}' segments
//! capture; all other segments must match exactly.
//! Trailing-slash is significant (Starlette parity): `/users` ≠ `/users/`.
bool MatchPattern(const string &pattern, const string &path, vector<std::pair<string, string>> &captures) {
	static constexpr const char *REST_SUFFIX = ":path}";
	static constexpr idx_t REST_SUFFIX_SIZE = 6;
	const bool takes_rest = StringUtil::EndsWith(pattern, REST_SUFFIX);
	// Exact trailing-slash policy: patterns without trailing slash do not match
	// paths with one (and vice versa). Empty segments are skipped below, so
	// enforce slash equality explicitly.
	if (!takes_rest && HasTrailingSlash(pattern) != HasTrailingSlash(path)) {
		return false;
	}
	// Runs for every registered route on every request: compare in place and
	// build strings only for the captures.
	auto next_segment = [](const string &text, idx_t &start, idx_t &end) {
		start = end;
		while (start < text.size() && text[start] == '/') {
			start++;
		}
		end = start;
		while (end < text.size() && text[end] != '/') {
			end++;
		}
		return start < end;
	};
	idx_t pattern_start, pattern_end = 0, path_start, path_end = 0;
	while (true) {
		const bool has_pattern = next_segment(pattern, pattern_start, pattern_end);
		const bool has_path = next_segment(path, path_start, path_end);
		if (takes_rest && has_pattern && pattern_end == pattern.size() && pattern[pattern_start] == '{') {
			auto rest = has_path ? path.substr(path_start) : string();
			// "/files/" gives an empty rest, "/files" does not match. A handler may well read a file of this name,
			// so a path that climbs out of its folder matches nothing. Nor does /files/./private/x, which would
			// miss a route at /files/private/{name:path}.
			if ((!has_path && !HasTrailingSlash(path) && path != "/") || QuackapiHasDotSegment(rest)) {
				return false;
			}
			captures.emplace_back(pattern.substr(pattern_start + 1, pattern_end - pattern_start - 1 - REST_SUFFIX_SIZE),
			                      std::move(rest));
			return true;
		}
		if (has_pattern != has_path) {
			return false;
		}
		if (!has_pattern) {
			return true;
		}
		const auto size = pattern_end - pattern_start;
		if (pattern[pattern_start] == ':') {
			captures.emplace_back(pattern.substr(pattern_start + 1, size - 1),
			                      path.substr(path_start, path_end - path_start));
		} else if (size >= 2 && pattern[pattern_start] == '{' && pattern[pattern_end - 1] == '}') {
			captures.emplace_back(pattern.substr(pattern_start + 1, size - 2),
			                      path.substr(path_start, path_end - path_start));
		} else if (path.compare(path_start, path_end - path_start, pattern, pattern_start, size) != 0) {
			return false;
		}
	}
}

//! Of two patterns that match the same path, true when `left` says more about it: the first segment that differs in
//! kind decides, and a literal goes before a capture before the rest of the path. So /users/me wins over /users/:id
//! whichever was created first.
bool IsMoreSpecific(const string &left, const string &right) {
	auto kinds = [](const string &pattern) {
		vector<int> result;
		for (auto &segment : QuackapiSplitPath(pattern)) {
			string name;
			bool rest;
			result.push_back(!QuackapiPathCapture(segment, name, rest) ? 0 : rest ? 2 : 1);
		}
		return result;
	};
	return kinds(left) < kinds(right);
}

//! The route or stream that answers this method and path. Null when there is none.
template <class T>
const T *FindMostSpecific(const vector<T> &entries, const string &method, const string &path,
                          vector<std::pair<string, string>> &path_params) {
	const T *best = nullptr;
	for (auto &entry : entries) {
		vector<std::pair<string, string>> captures;
		if (entry.method == method && MatchPattern(entry.pattern, path, captures) &&
		    (!best || !IsMoreSpecific(best->pattern, entry.pattern))) {
			best = &entry;
			path_params = std::move(captures);
		}
	}
	return best;
}

//! Rebuild query string from httplib params (order not guaranteed; fine for redirects).
string BuildQueryString(const quackapi_httplib::Request &req) {
	if (req.params.empty()) {
		return string();
	}
	string qs;
	bool first = true;
	for (auto &kv : req.params) {
		if (!first) {
			qs += "&";
		}
		first = false;
		qs += quackapi_httplib::encode_query_component(kv.first);
		qs += "=";
		qs += quackapi_httplib::encode_query_component(kv.second);
	}
	return qs;
}

//! Wire name for a HEADER/COOKIE PARAM (FastAPI Header convert_underscores).
string ParamWireName(const QuackapiParamSpec &spec) {
	if (!spec.external_name.empty()) {
		return spec.external_name;
	}
	if (spec.source == QuackapiParamSource::HEADER) {
		// user_agent → user-agent (matched case-insensitively against User-Agent)
		string out = spec.name;
		for (char &c : out) {
			if (c == '_') {
				c = '-';
			}
		}
		return out;
	}
	// COOKIE / QUERY: param name as-is
	return spec.name;
}

//! Parse Cookie header into name → value (first wins; values unquoted).
case_insensitive_map_t<string> ParseCookieHeader(const string &cookie_header) {
	case_insensitive_map_t<string> out;
	idx_t i = 0;
	while (i < cookie_header.size()) {
		// skip whitespace and separators
		while (i < cookie_header.size() &&
		       (cookie_header[i] == ' ' || cookie_header[i] == ';' || cookie_header[i] == '\t')) {
			i++;
		}
		if (i >= cookie_header.size()) {
			break;
		}
		idx_t start = i;
		while (i < cookie_header.size() && cookie_header[i] != '=' && cookie_header[i] != ';') {
			i++;
		}
		string name = cookie_header.substr(start, i - start);
		StringUtil::Trim(name);
		string val;
		if (i < cookie_header.size() && cookie_header[i] == '=') {
			i++;
			idx_t vstart = i;
			while (i < cookie_header.size() && cookie_header[i] != ';') {
				i++;
			}
			val = cookie_header.substr(vstart, i - vstart);
			StringUtil::Trim(val);
			// Strip surrounding quotes if present
			if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
				val = val.substr(1, val.size() - 2);
			}
		}
		if (!name.empty() && out.find(name) == out.end()) {
			out[name] = val;
		}
		if (i < cookie_header.size() && cookie_header[i] == ';') {
			i++;
		}
	}
	return out;
}

//! Case-insensitive header lookup by wire name.
bool FindHeaderValue(const case_insensitive_map_t<string> &headers, const string &wire_name, string &out) {
	auto it = headers.find(wire_name);
	if (it != headers.end()) {
		out = it->second;
		return true;
	}
	return false;
}

void SetJson(quackapi_httplib::Response &res, int status, string body) {
	res.status = status;
	// The body replaces one that would have been sent in pieces. What that one releases stays in place.
	res.content_provider_ = nullptr;
	res.content_length_ = 0;
	res.is_chunked_content_provider_ = false;
	res.set_content(std::move(body), "application/json");
}

//! Wire format for multi-row data responses (not html/text column modes).
enum class BodyFormat { JSON, NDJSON, CSV, PARQUET, ARROW, BINARY, SSE };

BodyFormat ParseBodyFormatToken(const string &token) {
	auto t = StringUtil::Lower(token);
	if (t == "binary") {
		return BodyFormat::BINARY;
	}
	if (t == "sse") {
		return BodyFormat::SSE;
	}
	if (t == "ndjson") {
		return BodyFormat::NDJSON;
	}
	if (t == "csv") {
		return BodyFormat::CSV;
	}
	if (t == "parquet") {
		return BodyFormat::PARQUET;
	}
	if (t == "arrow" || t == "arrows") {
		return BodyFormat::ARROW;
	}
	return BodyFormat::JSON;
}

//! Map Accept media-type (no parameters) to BodyFormat. Returns false if unknown.
bool MediaTypeToBodyFormat(const string &media, BodyFormat &out) {
	auto m = StringUtil::Lower(media);
	// strip parameters already; still trim
	m = QuackapiTrim(m);
	if (m == "application/x-ndjson" || m == "application/jsonl" || m == "application/ndjson") {
		out = BodyFormat::NDJSON;
		return true;
	}
	if (m == "text/csv" || m == "application/csv") {
		out = BodyFormat::CSV;
		return true;
	}
	if (m == "application/vnd.apache.parquet" || m == "application/parquet") {
		out = BodyFormat::PARQUET;
		return true;
	}
	if (QuackapiIsArrowMediaType(m)) {
		out = BodyFormat::ARROW;
		return true;
	}
	if (m == "application/json" || m == "text/json" || m == "*/*") {
		out = BodyFormat::JSON;
		return true;
	}
	return false;
}

//! Parse one Accept token's q-value (default 1.0).
double ParseAcceptQ(const string &token) {
	if (token.find(';') == string::npos) {
		return 1.0;
	}
	auto parts = StringUtil::Split(token, ';');
	if (parts.size() < 2) {
		return 1.0;
	}
	for (idx_t i = 1; i < parts.size(); i++) {
		auto p = QuackapiTrim(parts[i]);
		auto pl = StringUtil::Lower(p);
		if (StringUtil::StartsWith(pl, "q=")) {
			return atof(p.c_str() + 2);
		}
	}
	return 1.0;
}

//! When route FORMAT is default/json, honor Accept for ndjson/csv/parquet/arrow/json.
//! Explicit route FORMAT (ndjson|csv|parquet|arrow) always wins.
static BodyFormat NegotiateBodyFormat(const QuackapiRoute &route, const quackapi_httplib::Request &req) {
	auto route_fmt = StringUtil::Lower(route.response_format);
	if (route_fmt == "ndjson" || route_fmt == "csv" || route_fmt == "parquet" || route_fmt == "arrow" ||
	    route_fmt == "arrows" || route_fmt == "binary" || route_fmt == "sse") {
		return ParseBodyFormatToken(route_fmt);
	}
	// Default / explicit json: negotiate Accept when present.
	auto it = req.headers.find("Accept");
	if (it == req.headers.end() || it->second.empty()) {
		return BodyFormat::JSON;
	}
	// Pick the highest-q recognized type among json / ndjson / csv / parquet / arrow.
	BodyFormat best = BodyFormat::JSON;
	double best_q = -1.0;
	bool saw_recognized = false;
	bool best_is_wildcard = false;
	// WHY: StringUtil::Split builds a string stream, which costs more than all the rest here for one short type.
	auto &accept = it->second;
	for (size_t begin = 0; begin < accept.size();) {
		const auto comma = std::min(accept.find(',', begin), accept.size());
		auto t = QuackapiTrim(accept.substr(begin, comma - begin));
		begin = comma + 1;
		if (t.empty()) {
			continue;
		}
		double q = ParseAcceptQ(t);
		if (q <= 0.0) {
			continue;
		}
		auto semi = t.find(';');
		string media = semi == string::npos ? t : QuackapiTrim(t.substr(0, semi));
		BodyFormat f;
		if (!MediaTypeToBodyFormat(media, f)) {
			continue;
		}
		// The first of the highest q wins, but one that names a format wins over */*.
		const bool wildcard = media == "*/*";
		if (!saw_recognized || q > best_q || (q == best_q && best_is_wildcard && !wildcard)) {
			best = f;
			best_q = q;
			best_is_wildcard = wildcard;
			saw_recognized = true;
		}
	}
	return saw_recognized ? best : BodyFormat::JSON;
}

//! Whether the client's Accept has a say in the format. A cache in between must then keep one answer per Accept.
static bool AcceptPicksFormat(const QuackapiRoute &route) {
	return route.response_format.empty() || StringUtil::CIEquals(route.response_format, "json");
}

BodyFormat ResolveBodyFormat(const QuackapiRoute &route, const quackapi_httplib::Request &req) {
	auto format = NegotiateBodyFormat(route, req);
	// A Parquet file can only be read once it is complete.
	return format == BodyFormat::PARQUET && route.stream ? BodyFormat::JSON : format;
}

string EmptyResultBody(const QuackapiRoute &route) {
	if (!route.empty_body.empty()) {
		return route.empty_body;
	}
	return "{\"detail\":\"Not Found\"}";
}

//! Create the typed staging table used by the native Parquet writer.
void CreateTempTableForSerdes(Connection &con, const string &table, const vector<string> &names,
                              const vector<LogicalType> &types, const vector<idx_t> &data_cols, const char *label) {
	string create_sql = "CREATE TEMP TABLE " + table + " (";
	for (idx_t i = 0; i < data_cols.size(); i++) {
		if (i > 0) {
			create_sql += ", ";
		}
		auto c = data_cols[i];
		create_sql += KeywordHelper::WriteOptionallyQuoted(names[c]);
		create_sql += " ";
		create_sql += types[c].ToString();
	}
	create_sql += ")";
	auto create_res = con.Query(create_sql);
	if (create_res->HasError()) {
		throw InvalidInputException("%s serialize CREATE: %s", label, create_res->GetError());
	}
}

//! Fill the typed staging table from native column vectors without reconstructing row Values.
void FillTempTableForSerdes(Connection &con, const string &table, const vector<string> &names,
                            const vector<LogicalType> &types, const vector<idx_t> &data_cols,
                            ColumnDataCollection &chunks, const char *label) {
	CreateTempTableForSerdes(con, table, names, types, data_cols, label);
	auto table_info = con.TableInfo(Identifier(table));
	if (!table_info) {
		throw InvalidInputException("%s serialize: staging table metadata unavailable", label);
	}
	con.Append(*table_info, chunks);
}

//! OS temp dir + basename for Parquet scratch files. Never hardcode /tmp
//! (Windows CI has no /tmp). Paths use forward slashes for SQL COPY literals.
string SerdesTempFilePath(FileSystem &fs, const string &filename) {
	string dir;
#if defined(_WIN32) || defined(WIN32)
	const char *t = std::getenv("TEMP");
	if (!t || !t[0]) {
		t = std::getenv("TMP");
	}
	dir = (t && t[0]) ? string(t) : string(".");
#else
	const char *t = std::getenv("TMPDIR");
	dir = (t && t[0]) ? string(t) : string("/tmp");
#endif
	string path = fs.JoinPath(dir, filename);
	return StringUtil::Replace(path, "\\", "/");
}

string SqlQuotePath(const string &path) {
	return StringUtil::Replace(path, "'", "''");
}

struct ResponseTooLarge {};

//! Read a bounded file body, then delete it on success and on every failure path.
string ReadAndRemoveFileBytes(Connection &con, const string &path, idx_t max_response_bytes) {
	auto &fs = FileSystem::GetFileSystem(*con.context);
	unique_ptr<FileHandle> handle;
	try {
		handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		idx_t file_size = handle->GetFileSize();
		if (file_size > max_response_bytes) {
			handle->Close();
			handle.reset();
			fs.TryRemoveFile(path);
			throw ResponseTooLarge {};
		}
		string body;
		if (file_size > 0) {
			// mutable buffer — data_ptr_cast rejects const char* from string::data()
			vector<data_t> buf(file_size);
			handle->Read(buf.data(), file_size);
			body.assign(reinterpret_cast<const char *>(buf.data()), file_size);
		}
		handle->Close();
		handle.reset();
		fs.TryRemoveFile(path);
		return body;
	} catch (...) {
		if (handle) {
			try {
				handle->Close();
			} catch (...) {
			}
		}
		fs.TryRemoveFile(path);
		throw;
	}
}

struct ParquetResponseData {
	string body;
	idx_t row_count = 0;
};

struct ParquetRequestStopped {};

//! Serialize the already-executed result from native chunks. Only the final Parquet COPY is submitted
//! asynchronously; the route SQL is never repeated, and no per-row Values are reconstructed.
ParquetResponseData SerializeResultParquet(Connection &con, QueryResult &result, const vector<string> &names,
                                           const vector<LogicalType> &types, QuackapiControlColumns &control,
                                           QuackapiPageCut &page, idx_t max_response_bytes,
                                           const std::function<bool()> &stop,
                                           const std::function<void(DataChunk &)> &check) {
	auto &data_cols = control.DataColumns();
	if (data_cols.empty()) {
		throw InvalidInputException("parquet serialize: no data columns");
	}
	vector<LogicalType> parquet_types;
	vector<column_t> parquet_columns;
	for (auto col : data_cols) {
		parquet_types.push_back(types[col]);
		parquet_columns.push_back(NumericCast<column_t>(col));
	}
	auto &fs = FileSystem::GetFileSystem(*con.context);
	string uid = StringUtil::Replace(UUID::ToString(UUIDv7::GenerateRandomUUID()), "-", "");
	string table = "qa_parquet_" + uid;
	string path = SerdesTempFilePath(fs, table + ".parquet");
	ParquetResponseData output;
	try {
		ColumnDataCollection chunks(*con.context, parquet_types);
		ColumnDataAppendState append_state;
		chunks.InitializeAppend(append_state);
		while (auto chunk = result.Fetch()) {
			if (stop()) {
				result.Close();
				throw ParquetRequestStopped {};
			}
			page.Cut(*chunk);
			if (chunk->size() == 0) {
				continue;
			}
			check(*chunk);
			output.row_count += chunk->size();
			for (idx_t row = 0; control.Any() && row < chunk->size(); row++) {
				control.Read(*chunk, row);
			}
			DataChunk projected;
			projected.InitializeEmpty(parquet_types);
			projected.ReferenceColumns(*chunk, parquet_columns);
			chunks.Append(append_state, projected);
		}
		if (stop()) {
			result.Close();
			throw ParquetRequestStopped {};
		}

		FillTempTableForSerdes(con, table, names, types, data_cols, chunks, "parquet");
		auto copy_res = con.Submit("COPY " + table + " TO '" + SqlQuotePath(path) + "' (FORMAT PARQUET)");
		if (copy_res->HasError()) {
			throw InvalidInputException("parquet serialize COPY: %s", copy_res->GetError());
		}
		copy_res->Complete();
		if (copy_res->HasError()) {
			throw InvalidInputException("parquet serialize COPY: %s", copy_res->GetError());
		}
		if (stop()) {
			copy_res->Close();
			throw ParquetRequestStopped {};
		}
		output.body = ReadAndRemoveFileBytes(con, path, max_response_bytes);
		auto drop_res = con.Query("DROP TABLE IF EXISTS " + table);
		if (drop_res->HasError()) {
			throw InvalidInputException("parquet serialize DROP: %s", drop_res->GetError());
		}
		return output;
	} catch (...) {
		try {
			con.Query("DROP TABLE IF EXISTS " + table);
		} catch (...) {
		}
		fs.TryRemoveFile(path);
		throw;
	}
}

//! The whole Arrow answer. `visit` sees every chunk, for the columns that become headers.
string SerializeResultArrow(Connection &con, QueryResult &result, const vector<string> &names,
                            const vector<idx_t> &data_cols, idx_t max_response_bytes, idx_t &row_count,
                            const std::function<void(DataChunk &)> &visit) {
	QuackapiArrowWriter writer(*con.context, names, result.GetTypes(), data_cols);
	string body;
	while (auto chunk = result.Fetch()) {
		if (chunk->size() == 0) {
			break;
		}
		visit(*chunk);
		if (chunk->size() == 0) {
			continue;
		}
		row_count += chunk->size();
		writer.Append(*chunk, body);
		if (body.size() > max_response_bytes) {
			throw ResponseTooLarge {};
		}
	}
	writer.Finish(body);
	if (body.size() > max_response_bytes) {
		throw ResponseTooLarge {};
	}
	return body;
}

void SetInternalError(const QuackapiServeOptions &options, quackapi_httplib::Response &res, const string &error) {
	const auto server_side_detail = QuackapiWithoutConnection(error);
	// A client that left, or a request that was stopped, is no error of ours.
	if (!StringUtil::StartsWith(server_side_detail, "INTERRUPT Error")) {
		fprintf(stderr, "quackapi: internal error: %s\n", server_side_detail.c_str());
	}
	// By default the answer holds DuckDB's diagnostic, so that a client can tell why a route failed.
	SetJson(res, 500,
	        "{\"detail\":\"" +
	            QuackapiJsonEscape(options.edge.hide_errors ? "Internal Server Error"
	                                                        : QuackapiWithoutSql(server_side_detail)) +
	            "\"}");
}

//! Answers what the handler asked for with quackapi_error(), or what a broken constraint means. False: neither.
bool SetHandlerError(const QuackapiServeOptions &options, quackapi_httplib::Response &res, const ErrorData &error) {
	QuackapiErrorAnswer answer;
	if (!QuackapiAnswerForError(error, answer, options.edge.hide_errors)) {
		return false;
	}
	for (auto &header : answer.headers) {
		res.set_header(header.first, header.second);
	}
	SetJson(res, answer.status, std::move(answer.body));
	return true;
}

//! What the client reads about a value that a handler's SQL did not take. The database's words can hold SQL and data.
string ValueErrorText(const QuackapiServeOptions &options, const string &error) {
	return options.edge.hide_errors ? string("Input should be a valid value") : QuackapiWithoutSql(error);
}

void SetWriteConflict(quackapi_httplib::Response &res, const string &error) {
	fprintf(stderr, "quackapi: write conflict → 409: %s\n", error.c_str());
	res.set_header("Retry-After", "1");
	SetJson(res, 409, "{\"detail\":\"" + string(QUACKAPI_WRITE_CONFLICT_DETAIL) + "\"}");
}

//! Collect request headers into a case-insensitive map (first value wins).
case_insensitive_map_t<string> CollectHeaders(const quackapi_httplib::Request &req) {
	case_insensitive_map_t<string> headers;
	for (auto &kv : req.headers) {
		if (headers.find(kv.first) == headers.end()) {
			headers[kv.first] = kv.second;
		}
	}
	return headers;
}

//! True if a prepared named parameter is a claims binding ($claims_<k>).
bool IsClaimsParam(const string &param_name, string &claim_key) {
	static const string prefix = "claims_";
	if (param_name.size() <= prefix.size()) {
		return false;
	}
	// named_param_map keys are without '$'. Match prefix case-insensitively;
	// claim key preserves the suffix casing from the SQL parameter name.
	if (!StringUtil::StartsWith(StringUtil::Lower(param_name), prefix)) {
		return false;
	}
	claim_key = param_name.substr(prefix.size());
	return !claim_key.empty();
}

//! True if `param_name` is a path-pattern capture (`:name` or `{name}`).
bool IsPathParam(const string &pattern, const string &param_name) {
	auto segments = QuackapiSplitPath(pattern);
	for (auto &ps : segments) {
		string name;
		bool rest;
		if (QuackapiPathCapture(ps, name, rest) && name == param_name) {
			return true;
		}
	}
	return false;
}

//! Bind a stream handler's named parameters from the request values. A parameter
//! named in `optional` binds NULL when absent. On failure fills a 422 body.
bool BindStreamParams(PreparedStatement &prepared, const string &pattern,
                      const case_insensitive_map_t<string> &provided, const vector<string> &optional,
                      const unordered_map<string, string> &claims, identifier_map_t<BoundParameterData> &named_values,
                      string &err_json) {
	auto expected_types = prepared.GetExpectedParameterTypes();
	for (auto &entry : prepared.GetNamedParameterMap()) {
		auto &param_name = entry.first.GetIdentifierName();
		string claim_key;
		if (IsClaimsParam(param_name, claim_key)) {
			// Only ever from the verified credential; a query parameter of this name is ignored.
			auto claim = claims.find(claim_key);
			named_values[Identifier(param_name)] =
			    claim == claims.end() ? BoundParameterData(Value()) : BoundParameterData(Value(claim->second));
			continue;
		}
		auto type_it = expected_types.find(param_name);
		LogicalType expected = LogicalType::UNKNOWN;
		if (type_it != expected_types.end()) {
			expected = type_it->second;
		}
		string loc = IsPathParam(pattern, param_name) ? "path" : "query";
		auto it = provided.find(param_name);
		if (it == provided.end()) {
			if (std::find(optional.begin(), optional.end(), param_name) != optional.end()) {
				named_values[Identifier(param_name)] = BoundParameterData(Value());
				continue;
			}
			err_json = ValidationErrorJson(loc, param_name, "Field required", "missing");
			return false;
		}
		BoundParameterData bound;
		if (!BindParamValue(it->second, expected, loc, param_name, bound, err_json)) {
			return false;
		}
		named_values[Identifier(param_name)] = bound;
	}
	return true;
}

//! The query as the client wrote it, without the "?".
string QueryString(const quackapi_httplib::Request &req) {
	const auto question = req.target.find('?');
	return question == string::npos ? string() : QuackapiValidUtf8(req.target.substr(question + 1));
}

//! Values a stream handler can bind: query, path captures and request identity.
case_insensitive_map_t<string> StreamProvidedParams(const quackapi_httplib::Request &req,
                                                    const vector<std::pair<string, string>> &path_params,
                                                    const string &request_id, const string &trace_id,
                                                    const string &span_id) {
	case_insensitive_map_t<string> provided;
	for (auto &kv : req.params) {
		provided[kv.first] = kv.second;
	}
	provided["query_string"] = QueryString(req);
	for (auto &kv : path_params) {
		provided[kv.first] = kv.second;
	}
	provided["request_id"] = request_id;
	provided["trace_id"] = trace_id;
	provided["span_id"] = span_id;
	return provided;
}

bool MethodListContains(const vector<string> &list, const string &method) {
	for (auto &s : list) {
		if (s == method) {
			return true;
		}
	}
	return false;
}

} // namespace

string QuackapiBodySqlType(Connection &con, const string &body_type) {
	string sql_type, error;
	if (!ResolveTypedBodySqlType(con, body_type, sql_type, error)) {
		throw InvalidInputException("Invalid BODY TYPE declaration: %s", error);
	}
	return sql_type;
}

bool QuackapiTypedBodySqlType(Connection &con, const string &body_type, string &sql_type, string &error) {
	return ResolveTypedBodySqlType(con, body_type, sql_type, error);
}

string QuackapiRewriteTypedBody(const string &sql, const string &sql_type) {
	return RewriteTypedBodyParameter(sql, sql_type);
}

string QuackapiReplaceParameters(const string &sql, const std::function<string(const string &name)> &replacement) {
	auto protected_text = ProtectedSqlText(sql);
	auto is_name_char = [](char c) {
		return StringUtil::CharacterIsAlphaNumeric(c) || c == '_';
	};
	string result;
	for (idx_t i = 0; i < sql.size();) {
		auto end = i + 1;
		while (sql[i] == '$' && !protected_text[i] && end < sql.size() && is_name_char(sql[end])) {
			end++;
		}
		result += end > i + 1 ? replacement(sql.substr(i + 1, end - i - 1)) : string(1, sql[i]);
		i = end;
	}
	return result;
}

static QuackapiExecResponse ExecJsonResponse(int status, string body) {
	QuackapiExecResponse out;
	out.status = status;
	out.body = std::move(body);
	out.headers.emplace_back("Content-Type", "application/json");
	return out;
}

QuackapiExecResponse QuackapiExecTimeoutResponse() {
	return ExecJsonResponse(504, "{\"detail\":\"Query execution deadline exceeded\"}");
}

QuackapiExecResponse QuackapiExecPolicyDeniedResponse() {
	return ExecJsonResponse(403, "{\"detail\":\"" + QuackapiPolicyDenied(false) + "\"}");
}

QuackapiExecResponse QuackapiExecErrorResponse(const string &error) {
	return ExecJsonResponse(422, ValidationErrorJson("body", "sql", error, "value_error"));
}

QuackapiExecResponse QuackapiExecResult(QueryResult &result, idx_t max_response_bytes, bool collect_typed_rows) {
	QuackapiExecResponse out;
	try {
		auto names = QuackapiNames(result.GetNames());
		unique_ptr<QuackapiTypedRowCollector> typed_rows;
		if (collect_typed_rows) {
			typed_rows = make_uniq<QuackapiTypedRowCollector>(names, result.GetTypes(), max_response_bytes);
		}
		QuackapiControlColumns control(names);
		auto &data_cols = control.DataColumns();
		vector<string> data_names;
		for (auto col : data_cols) {
			data_names.push_back(names[col]);
		}
		auto mode = ResponseModeFor(data_names);
		const bool json = mode == ResponseMode::JSON && !data_cols.empty();
		if (json) {
			out.body = "[";
		}
		if (!data_cols.empty()) {
			out.headers.emplace_back("Content-Type", ResponseModeContentType(mode));
		}
		QuackapiRowWriter writer(json ? QuackapiRowFormat::JSON_OBJECT : QuackapiRowFormat::TEXT, names,
		                         result.GetTypes(), data_cols);
		while (auto chunk = result.Fetch()) {
			if (typed_rows) {
				typed_rows->AppendChunk(*chunk);
			}
			writer.SetChunk(*chunk);
			for (idx_t row = 0; row < chunk->size(); row++) {
				if (json && out.rows) {
					out.body += ',';
				}
				writer.AppendRow(row, out.body);
				// The closing bracket counts towards the limit too.
				if (out.body.size() + (json ? 1 : 0) > max_response_bytes) {
					return ExecJsonResponse(507, "{\"detail\":\"Response exceeds configured byte limit\"}");
				}
				if (control.Any()) {
					control.Read(*chunk, row);
				}
				out.rows++;
			}
		}
		if (json) {
			out.body += ']';
		} else if (names.empty()) {
			out = ExecJsonResponse(200, "[]");
		}
		if (typed_rows) {
			out.typed_result = typed_rows->Finish();
		}
		out.status = control.Status(out.status);
		out.headers.insert(out.headers.end(), control.Headers().begin(), control.Headers().end());
	} catch (const QuackapiTypedRowsTooLarge &) {
		return ExecJsonResponse(507, "{\"detail\":\"Native typed rows exceed configured byte limit\"}");
	} catch (std::exception &ex) {
		fprintf(stderr, "quackapi: internal error: %s\n", ErrorData(ex).Message().c_str());
		out = ExecJsonResponse(500, "{\"detail\":\"" +
		                                QuackapiJsonEscape(QuackapiWithoutConnection(ErrorData(ex).Message())) + "\"}");
	}
	if (out.body.size() > max_response_bytes) {
		return ExecJsonResponse(507, "{\"detail\":\"Response exceeds configured byte limit\"}");
	}
	return out;
}

static QuackapiExecResponse ExecSqlResponse(Connection &con, const string &sql, idx_t max_response_bytes,
                                            const QuackapiQueryDeadline &deadline, const string &loc,
                                            const string &param, const std::function<bool()> &cancelled,
                                            bool collect_typed_rows, const string &origin) {
	unique_ptr<QueryResult> result;
	string error;
	auto stop = [&]() {
		return deadline.Expired() || (cancelled && cancelled());
	};
	try {
		if (!ExecuteRequestSql(con, sql, result, error, stop, origin)) {
			return deadline.Expired() ? QuackapiExecTimeoutResponse()
			                          : ExecJsonResponse(422, ValidationErrorJson(loc, param, error, "value_error"));
		}
		return QuackapiExecResult(*result, max_response_bytes, collect_typed_rows);
	} catch (std::exception &ex) {
		fprintf(stderr, "quackapi: internal error: %s\n", ErrorData(ex).Message().c_str());
		return ExecJsonResponse(
		    500, "{\"detail\":\"" + QuackapiJsonEscape(QuackapiWithoutConnection(ErrorData(ex).Message())) + "\"}");
	}
}

void QuackapiBeginSqlSubmission(Connection &con, const string &origin, idx_t parent_query_id,
                                idx_t parent_connection_id) {
	auto &context = *con.context;
	auto state = context.registered_state->GetOrCreate<QuackapiSqlSubmissionState>("quackapi.sql_submission");
	if (state->id != DConstants::INVALID_INDEX)
		return;
	state->id = context.db->GetDatabaseManager().GetNewQueryNumber();
	state->origin = origin;
	state->parent_query_id = parent_query_id;
	state->parent_connection_id = parent_connection_id;
}

void QuackapiLogSqlSubmission(Connection &con, const string &sql, timestamp_t started_at, double duration,
                              const string &origin, bool success, const string &error) {
	auto &context = *con.context;
	auto &manager = LogManager::Get(context);
	LoggingContext log_context(LogContextScope::CONNECTION);
	log_context.connection_id = context.GetConnectionId();
	QuackapiBeginSqlSubmission(con, origin);
	auto state = context.registered_state->Get<QuackapiSqlSubmissionState>("quackapi.sql_submission");
	log_context.query_id = state->id;
	auto parent_query_id = state->parent_query_id;
	auto parent_connection_id = state->parent_connection_id;
	state->Reset();
	auto logger = manager.CreateLogger(log_context, true);
	if (!logger->ShouldLog(MetricsLogType::NAME, MetricsLogType::LEVEL))
		return;
	MetricTiming timing;
	timing.Add(0, started_at, Timestamp::GetCurrentTimestamp());
	logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
	                 MetricsLogType::ConstructLogMessage("request.total_time", Value::DOUBLE(duration), &timing));
	logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
	                 MetricsLogType::ConstructLogMessage("request.sql", Value(sql)));
	logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
	                 MetricsLogType::ConstructLogMessage("request.origin", Value(origin)));
	if (parent_query_id != DConstants::INVALID_INDEX)
		logger->WriteLog(
		    MetricsLogType::NAME, MetricsLogType::LEVEL,
		    MetricsLogType::ConstructLogMessage("request.parent_query_id", Value::UBIGINT(parent_query_id)));
	if (parent_connection_id != DConstants::INVALID_INDEX)
		logger->WriteLog(
		    MetricsLogType::NAME, MetricsLogType::LEVEL,
		    MetricsLogType::ConstructLogMessage("request.parent_connection_id", Value::UBIGINT(parent_connection_id)));
	logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
	                 MetricsLogType::ConstructLogMessage("request.success", Value::BOOLEAN(success)));
	if (!success)
		logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
		                 MetricsLogType::ConstructLogMessage("request.error", Value(error)));
	logger->Flush();
}

string QuackapiNestedStatementError(const SQLStatement &statement) {
	string name;
	switch (statement.type) {
	case StatementType::SET_STATEMENT:
		name = statement.Cast<SetStatement>().name.GetIdentifierName();
		break;
	case StatementType::PRAGMA_STATEMENT:
		name = statement.Cast<PragmaStatement>().info->name.GetIdentifierName();
		break;
	case StatementType::PREPARE_STATEMENT:
		return QuackapiNestedStatementError(*statement.Cast<PrepareStatement>().statement);
	default:
		return string();
	}
	for (auto setting : {"threads", "worker_threads", "external_threads", "async_threads"}) {
		if (StringUtil::CIEquals(name, setting)) {
			return string(setting) +
			       " cannot be changed from inside a dispatch or a request, which runs on one of these "
			       "threads. Set it on a connection of its own";
		}
	}
	return string();
}

bool QuackapiInRequest() {
	return quackapi_request_depth > 0;
}

void QuackapiContinueOnNewStack(const std::function<void()> &work) {
	const auto depth = quackapi_request_depth;
	const auto deadline = QuackapiCurrentDeadline();
	const auto replayed = QuackapiReplayDatabase::Name();
	const auto definitions = QuackapiRequestDefinitions::Current();
	QuackapiRunOnNewStack([&]() {
		QuackapiRequestDefinitions::Continue(definitions);
		quackapi_request_depth = depth;
		QuackapiSetCurrentDeadline(deadline);
		QuackapiReplayDatabase replay(replayed);
		work();
	});
}

QuackapiExecResponse QuackapiExecSql(Connection &con, const string &sql, idx_t max_response_bytes,
                                     const QuackapiQueryDeadline &deadline, const string &loc, const string &param,
                                     const std::function<bool()> &cancelled, bool collect_typed_rows,
                                     const string &origin) {
	auto out =
	    ExecSqlResponse(con, sql, max_response_bytes, deadline, loc, param, cancelled, collect_typed_rows, origin);
	// What a served route checks last, after serialization: values under the cap can
	// serialize past it, and the deadline can pass while they do.
	if (deadline.Expired()) {
		return QuackapiExecTimeoutResponse();
	}
	if (out.body.size() > max_response_bytes) {
		return ExecJsonResponse(507, "{\"detail\":\"Response exceeds configured byte limit\"}");
	}
	return out;
}

namespace {

//! An exec route whose answer is exactly QuackapiExecSql's: no STATUS, EMPTY STATUS,
//! ENVELOPE object, or FORMAT / Accept other than JSON.
bool IsPlainExecRoute(const QuackapiRoute &route, BodyFormat body_format) {
	auto envelope = StringUtil::Lower(route.response_envelope);
	return route.status == 200 && route.empty_status == 0 && (envelope.empty() || envelope == "array") &&
	       body_format == BodyFormat::JSON;
}

void ApplyExecResponse(quackapi_httplib::Response &res, QuackapiExecResponse response) {
	res.status = response.status;
	string content_type;
	for (auto &header : response.headers) {
		if (StringUtil::CIEquals(header.first, "Content-Type")) {
			content_type = header.second;
		} else {
			// httplib Headers is a multimap: set_header appends each Set-Cookie.
			res.set_header(header.first, header.second);
		}
	}
	if (content_type.empty()) {
		res.body.clear();
	} else {
		res.set_content(std::move(response.body), content_type);
	}
}

} // namespace

string SanitizeClientRequestId(const string &s);
static void MakeTraceContext(const quackapi_httplib::Request &req, const QuackapiServeOptions &options,
                             string &trace_id, string &span_id, string &parent_span_id, bool &sampled);
static QuackapiRequestRecord MakeRequestRecord(const quackapi_httplib::Request &req,
                                               const quackapi_httplib::Response &res, const string &request_id,
                                               const string &route_name, const string &route_path, double latency_ms,
                                               int64_t received_at_micros, int64_t rows_out, const string &trace_id,
                                               const string &span_id, const string &parent_span_id, bool sampled,
                                               const QuackapiServeOptions &options);

//! The most that the body of a request to `route` may hold. The server's own limit protects its memory, so a route that
//! writes the body to disk may go beyond it.
static int64_t RouteBodyLimit(const QuackapiRoute *route, const QuackapiServeOptions &options, bool to_disk) {
	const int64_t hard_limit = std::max<int64_t>(1, options.max_request_bytes);
	if (!route || route->max_request_bytes <= 0) {
		return std::min<int64_t>(QUACKAPI_PAYLOAD_MAX_LENGTH, hard_limit);
	}
	return to_disk ? route->max_request_bytes : std::min(route->max_request_bytes, hard_limit);
}

//! Whether the route has a body of this media type written to disk.
static bool GoesToDisk(const QuackapiRoute &route, const string &media) {
	QuackapiBodyFormat format;
	return QuackapiRouteReceivesFiles(route) &&
	       !(route.body_rows && QuackapiFindBodyFormat(route, media, format) && format == QuackapiBodyFormat::ARROW);
}

void QuackapiHttpServer::SetRequestPayloadLimit(quackapi_httplib::Request &req) const {
	auto limit = RouteBodyLimit(nullptr, options, false);
	// Without a body there is nothing to limit, so skip matching the route twice.
	const bool has_body = quackapi_httplib::detail::expect_content(req);
#ifdef QUACKAPI_EVENT_CONNECTIONS
	QuackapiConnectionPool::CurrentRequestReceives(has_body);
#endif
	if (has_body) {
		SetPaced(true);
	}
	auto db = has_body ? db_ptr.lock() : nullptr;
	if (db) {
		const auto routes = QuackapiState::Get(*db).LiveRoutes();
		vector<std::pair<string, string>> captures;
		auto route = FindMostSpecific(*routes, req.method, req.path, captures);
		if (!route && req.method == "HEAD") {
			route = FindMostSpecific(*routes, "GET", req.path, captures);
		}
		if (route) {
			QuackapiGraphqlRoute graphql;
			GraphqlResource resource;
			// These answer before a route does, and read the body from memory.
			const bool built_in = req.path == QUACKAPI_MCP_PATH || IsQuackapiAdminPath(req.path) ||
			                      GraphqlFindEndpoint(*db, req.path, graphql, resource);
			req.body_on_demand = !built_in && GoesToDisk(*route, ContentTypeMedia(CollectHeaders(req)));
			limit = RouteBodyLimit(route, options, req.body_on_demand);
		}
	}
	req.payload_max_length = static_cast<size_t>(limit);
}

//! Exact addresses only: they are compared with the text of the peer's address, so a range or name would never match.
std::vector<std::string> ParseQuackapiTrustedProxies(const Value &value) {
	std::vector<std::string> proxies;
	for (auto &part : StringUtil::Split(value.IsNull() ? "" : value.GetValue<string>(), ',')) {
		StringUtil::Trim(part);
		proxies.push_back(part);
	}
	for (auto &proxy : proxies) {
		if (!quackapi_httplib::detail::is_ip_address(proxy)) {
			proxies.clear();
			break;
		}
	}
	if (proxies.empty()) {
		throw InvalidInputException("quackapi_serve: trusted_proxies must be a comma-separated list of IP addresses");
	}
	return proxies;
}

//! `path` is the page at `url`, with or without a slash at the end. An empty `url` turns the page off.
static bool IsPagePath(const string &path, const string &url) {
	return !url.empty() && (path == url || path == url + "/");
}

static bool IsDocsPath(const string &path, const QuackapiApiInfo &info) {
	return IsPagePath(path, info.openapi_url) || IsPagePath(path, info.docs_url) || IsPagePath(path, info.redoc_url);
}

QuackapiHttpServer::QuackapiHttpServer(DatabaseInstance &db, const string &host_p, int port_p,
                                       const QuackapiServeOptions &opts, bool bind_and_listen)
    : db_ptr(db.shared_from_this()), definition_gate(QuackapiState::Live(db).DefinitionGate()), host(host_p),
      port(port_p), cors_origins(opts.cors_origins), options(opts), started_at(std::chrono::steady_clock::now()),
      compression(opts.compression), compression_min_bytes(opts.compression_min_bytes) {
	if (options.access_log) {
		if (options.access_log_table.empty()) {
			telemetry_sinks.push_back(MakeQuackapiStderrSink());
		} else {
			telemetry_sinks.push_back(MakeQuackapiTableSink(db, options.access_log_table));
		}
	}
	if (!options.static_dir.empty()) {
		static_root.name = "static";
		static_root.prefix = "/";
		static_root.directory = QuackapiStaticDirectory(options.static_dir);
	}
	// In-process only (quackapi_request): no TCP server object, no bind.
	if (!bind_and_listen) {
		is_running.store(false);
		return;
	}

	if (!options.trace.endpoint.empty()) {
		trace_sink = MakeQuackapiTraceSink(db, options.trace);
	}
	server = make_uniq<QuackapiHttplibServer>(live);
	static_cast<QuackapiHttplibServer &>(*server).request_setup = [this](quackapi_httplib::Request &req) {
		SetRequestPayloadLimit(req);
	};
	if (options.request_ring > 0) {
		request_ring = make_uniq<QuackapiRequestRing>(static_cast<size_t>(options.request_ring));
	}

	server->set_error_handler([this](const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
		AnswerUnreadRequest(req, res);
	});
	server->set_post_routing_handler([this](const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
		QuackapiApplySecurityHeaders(options.edge, req, res);
		if (options.server_timing) {
			AddServerTiming(req, res);
		}
	});

	// Transport defaults (overridable via serve opts) — correct-by-default for servers.
	int32_t workers =
	    opts.worker_threads > 0 ? opts.worker_threads : static_cast<int32_t>(QUACKAPI_DEFAULT_WORKER_THREADS);
	const auto max_pending = opts.max_pending_requests;
#ifdef QUACKAPI_EVENT_CONNECTIONS
	auto &http_server = static_cast<QuackapiHttplibServer &>(*server);
	QuackapiPoolLimits limits;
	limits.workers = static_cast<size_t>(workers);
	limits.max_workers = opts.worker_threads > 0 ? limits.workers : QUACKAPI_MAX_WORKER_THREADS;
	limits.reserve = opts.worker_threads > 0 ? 0 : QUACKAPI_RESERVE_THREADS;
	limits.max_pending = static_cast<size_t>(max_pending);
	limits.max_streams = static_cast<size_t>(opts.max_streams);
	limits.last_words = std::chrono::seconds(opts.drain_timeout_sec >= 0 ? opts.drain_timeout_sec
	                                         : opts.read_timeout_sec > 0 ? opts.read_timeout_sec
	                                                                     : QUACKAPI_DEFAULT_IO_TIMEOUT_SEC);
	stream_limit = limits.max_streams;
	server->new_task_queue = [&http_server, limits] {
		return http_server.CreateConnectionPool(limits);
	};
#else
	// Each stream holds a worker here; keep half of them for HTTP.
	stream_limit = MinValue<idx_t>(static_cast<idx_t>(opts.max_streams), MaxValue<idx_t>(1, idx_t(workers) / 2));
	// A fixed pool: httplib would otherwise grow past worker_threads under load.
	server->new_task_queue = [workers, max_pending] {
		return new quackapi_httplib::ThreadPool(static_cast<size_t>(workers), static_cast<size_t>(workers),
		                                        static_cast<size_t>(max_pending));
	};
#endif
	server->set_keep_alive_max_count(opts.keep_alive_max_count > 0 ? static_cast<size_t>(opts.keep_alive_max_count)
	                                                               : QUACKAPI_DEFAULT_KEEP_ALIVE_MAX);
	server->set_keep_alive_timeout(opts.keep_alive_timeout_sec > 0 ? static_cast<time_t>(opts.keep_alive_timeout_sec)
	                                                               : QUACKAPI_DEFAULT_KEEP_ALIVE_TIMEOUT_SEC);
	server->set_read_timeout(opts.read_timeout_sec > 0 ? static_cast<time_t>(opts.read_timeout_sec)
	                                                   : QUACKAPI_DEFAULT_IO_TIMEOUT_SEC);
	server->set_write_timeout(opts.write_timeout_sec > 0 ? static_cast<time_t>(opts.write_timeout_sec)
	                                                     : QUACKAPI_DEFAULT_IO_TIMEOUT_SEC);
	server->set_tcp_nodelay(true);
	server->set_trusted_proxies(opts.trusted_proxies);
	// Hard-cap all request bodies. Header-phase setup may lower this further for
	// a matched route, but can never raise it past the operator's serve ceiling.
	server->set_payload_max_length(static_cast<size_t>(options.max_request_bytes));

	auto handler = [this](const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
#ifdef QUACKAPI_EVENT_CONNECTIONS
		QuackapiConnectionPool::CurrentRequestReceives(false);
#endif
		Dispatch(req, res);
	};
	// Route matching happens against the live registry per request, so routes
	// created after quackapi_serve() are served immediately.
	server->Get(".*", handler);
	server->Post(".*", handler);
	server->Put(".*", handler);
	server->Delete(".*", handler);
	server->Patch(".*", handler);
	// HEAD is dispatched to get_handlers_ by httplib (no separate Head API).
	// Automatic HEAD-for-GET is handled inside HandleRequest.
	// OPTIONS: CORS preflight + Allow listing for registered paths.
	server->Options(".*", handler);
	// WebSocket upgrades: httplib runs the pre-routing handler before switching
	// protocols, so an upgrade with no WS stream, a denied policy or a bad
	// parameter is answered over HTTP instead.
	server->set_pre_routing_handler([this](const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
		using Response = quackapi_httplib::Server::HandlerResponse;
		if (RefuseAtEdge(req, res)) {
			return Response::Handled;
		}
		if (RejectWebSocket(req, res)) {
			return Response::Handled;
		}
		return Response::Unhandled;
	});
	// A client that is gone, or hangs, without closing the connection would keep its session for good.
	server->set_websocket_max_missed_pongs(3);
	server->WebSocket(".*", [this](const quackapi_httplib::Request &req, quackapi_httplib::ws::WebSocket &ws) {
		HandleWebSocket(req, ws);
	});

	if (!server->is_valid()) {
		throw IOException("quackapi: failed to instantiate HTTP server for %s:%d", host, port);
	}
	is_running.store(true);

	// httplib sets SO_REUSEPORT by default. With it a second process binds the same port without an error, and the
	// kernel then gives each connection to one of the two servers.
	const bool reuse_port = options.reuse_port;
#ifndef SO_REUSEPORT
	if (reuse_port) {
		throw InvalidInputException("quackapi_serve: reuse_port is not available on this platform");
	}
#endif
	// Accepted connections take these over from the listening socket. A client that lost its network says no goodbye:
	// without them its stream would stay open for good, and one that data is sent to for about 15 minutes.
	const int silence_ms = SilenceMillis(static_cast<time_t>(options.write_timeout_sec));
	server->set_socket_options([reuse_port, silence_ms](socket_t sock) {
		quackapi_httplib::set_socket_opt(sock, SOL_SOCKET, SO_KEEPALIVE, 1);
#ifdef TCP_KEEPIDLE
		quackapi_httplib::set_socket_opt(sock, IPPROTO_TCP, TCP_KEEPIDLE, 60);
#endif
#ifdef TCP_KEEPINTVL
		quackapi_httplib::set_socket_opt(sock, IPPROTO_TCP, TCP_KEEPINTVL, 15);
#endif
#ifdef TCP_KEEPCNT
		quackapi_httplib::set_socket_opt(sock, IPPROTO_TCP, TCP_KEEPCNT, 4);
#endif
#ifdef TCP_USER_TIMEOUT
		quackapi_httplib::set_socket_opt(sock, IPPROTO_TCP, TCP_USER_TIMEOUT, silence_ms);
#else
		(void)silence_ms;
#endif
#ifdef _WIN32
		(void)reuse_port;
		quackapi_httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
		// Bind again right after a stop, while old connections are still in TIME_WAIT. A listening socket still blocks
		// it.
		quackapi_httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#ifdef SO_REUSEPORT
		if (reuse_port) {
			quackapi_httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEPORT, 1);
		}
#endif
#endif
	});

	// Bind synchronously so EADDRINUSE etc. propagate to quackapi_serve()
	if (!server->bind_to_port(host, port)) {
		throw IOException("quackapi: failed to bind to %s:%d (address in use, permission denied, or invalid host)",
		                  host, port);
	}
	// After what can fail, because it is destroyed with a last write, which can wait for another one.
	usage_saver = make_uniq<QuackapiUsageSaver>(db);
	job_runner = make_uniq<QuackapiJobRunner>(
	    db, static_cast<idx_t>(MaxValue<int64_t>(0, options.job_workers)),
	    [this](const shared_ptr<DatabaseInstance> &job_db, const QuackapiRoute &route, const QuackapiAsyncJob &job,
	           QuackapiJobLease &lease) { return RunAsyncJob(job_db, route, job, lease); });
	const auto mounts = QuackapiState::Get(db).SnapshotMounts();
	if (std::any_of(mounts.begin(), mounts.end(), [](const QuackapiMount &mount) { return !mount.health.empty(); })) {
		WatchMountHealth();
	}
	if (!options.reload.files.empty()) {
		reloader = make_uniq<QuackapiReloader>(db, options.reload);
	}
	// Last: from here on this object must not go away without Close().
	listen_threads.emplace_back(ListenThread, this);
}

bool QuackapiHttpServer::AnswersHealth(const quackapi_httplib::Request &req) const {
	if (!options.health_routes || (req.method != "GET" && req.method != "HEAD") ||
	    (req.path != "/health" && req.path != "/healthz")) {
		return false;
	}
	auto db = db_ptr.lock();
	const auto routes = db ? QuackapiState::Get(*db).LiveRoutes() : make_shared_ptr<const vector<QuackapiRoute>>();
	return std::none_of(routes->begin(), routes->end(), [&](const QuackapiRoute &route) {
		return route.method == "GET" && route.pattern == req.path && !StringUtil::StartsWith(route.name, "__quackapi_");
	});
}

bool QuackapiHttpServer::RefuseAtEdge(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) const {
	// A load balancer checks these by IP address and over plain HTTP.
	return !AnswersHealth(req) && QuackapiRefuseAtEdge(options.edge, req, res);
}

void QuackapiHttpServer::Dispatch(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	if (options.server_timing) {
		answer_timing = {std::chrono::steady_clock::now(), -1};
	}
	QuackapiRequestDefinitions definitions(definition_gate, false);
	if (QuackapiIsOAuthPath(req.path) && HandleOAuth(req, res)) {
		return;
	}
	const bool for_mcp = req.path == QUACKAPI_MCP_PATH || req.path == QUACKAPI_MCP_METADATA_PATH ||
	                     req.path == string(QUACKAPI_MCP_METADATA_PATH) + QUACKAPI_MCP_PATH;
	if (!for_mcp || !HandleMcp(req, res)) {
		HandleRequest(req, res);
	}
}

QuackapiRouteCaller QuackapiHttpServer::RouteCaller(DatabaseInstance &db, bool keep_refusals) {
	auto reaches_route = [&db](const string &method, const string &path, const string &route_name) {
		vector<std::pair<string, string>> captures;
		const auto routes = QuackapiState::Get(db).LiveRoutes();
		const auto streams = QuackapiState::Get(db).LiveStreams();
		auto route = FindMostSpecific(*routes, method, path, captures);
		// A WebSocket stream has a method of its own.
		auto stream = FindMostSpecific(*streams, method, path, captures);
		if (stream && (!route || IsMoreSpecific(stream->pattern, route->pattern))) {
			return false;
		}
		return (route ? route->name : string()) == route_name;
	};
	return {db, reaches_route,
	        [this, keep_refusals](const quackapi_httplib::Request &call, quackapi_httplib::Response &answer) {
		        HandleRequest(call, answer, keep_refusals);
	        }};
}

bool QuackapiHttpServer::HandleMcp(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	auto db = db_ptr.lock();
	if (!db || !QuackapiMcpEnabled(QuackapiState::Get(*db))) {
		return false;
	}
	const auto started = std::chrono::steady_clock::now();
	const auto received_at = Timestamp::GetCurrentTimestamp().value;
	auto routes = RouteCaller(*db);
	QuackapiMcpServer mcp {*db, cors_origins, options.max_request_bytes, host + ":" + std::to_string(port), routes};
	bool ran_route = false;
	if (req.path == QUACKAPI_MCP_PATH) {
		ran_route = mcp.Handle(req, res);
	} else if (!routes.reaches_route("GET", req.path, string()) || !mcp.HandleMetadata(req, res)) {
		return false;
	}
	// A tool call is already logged as a request to its route.
	FinishOwnEndpoint(*db, req, res, "mcp", started, received_at, !ran_route);
	return true;
}

bool QuackapiHttpServer::HandleOAuth(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	auto db = db_ptr.lock();
	const auto started = std::chrono::steady_clock::now();
	const auto received_at = Timestamp::GetCurrentTimestamp().value;
	if (!db || !QuackapiHandleOAuth(*db, req, QuackapiClientNetwork(req.remote_addr), res)) {
		return false;
	}
	FinishOwnEndpoint(*db, req, res, "oauth", started, received_at, true);
	return true;
}

void QuackapiHttpServer::FinishOwnEndpoint(DatabaseInstance &db, const quackapi_httplib::Request &req,
                                           quackapi_httplib::Response &res, const string &name,
                                           std::chrono::steady_clock::time_point started, int64_t received_at,
                                           bool log) {
	auto request_id = res.get_header_value("X-Request-ID");
	if (request_id.empty()) {
		request_id = SanitizeClientRequestId(req.get_header_value("X-Request-ID"));
		if (request_id.empty()) {
			request_id = NextRequestId(db);
		}
		res.set_header("X-Request-ID", request_id);
	}
	ApplyCorsHeaders(req, res);
	MaybeCompressResponse(req, res);
	if (log) {
		string trace_id, span_id, parent_span_id;
		bool sampled = true;
		MakeTraceContext(req, options, trace_id, span_id, parent_span_id, sampled);
		const double latency_ms =
		    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
		EmitAccessLog(MakeRequestRecord(req, res, request_id, name, req.path, latency_ms, received_at, -1, trace_id,
		                                span_id, parent_span_id, sampled, options));
	}
}

//! Parse application/x-www-form-urlencoded query into httplib Params.
void ParseQueryStringIntoParams(const string &query, quackapi_httplib::Params &params) {
	if (query.empty()) {
		return;
	}
	idx_t start = 0;
	while (start < query.size()) {
		idx_t amp = query.find('&', start);
		if (amp == string::npos) {
			amp = query.size();
		}
		string pair = query.substr(start, amp - start);
		start = amp + 1;
		if (pair.empty()) {
			continue;
		}
		auto eq = pair.find('=');
		if (eq == string::npos) {
			params.emplace(quackapi_httplib::decode_query_component(pair, true), string());
		} else {
			params.emplace(quackapi_httplib::decode_query_component(pair.substr(0, eq), true),
			               quackapi_httplib::decode_query_component(pair.substr(eq + 1), true));
		}
	}
}

//! Splits a multipart body into its parts, which the server does while it reads one from a socket.
static void ParseInProcessForm(quackapi_httplib::Request &req) {
	string boundary;
	if (!req.is_multipart_form_data() ||
	    !quackapi_httplib::detail::parse_multipart_boundary(req.get_header_value("Content-Type"), boundary)) {
		return;
	}
	quackapi_httplib::detail::FormDataParser parser;
	parser.set_boundary(std::move(boundary));
	string *content = nullptr;
	parser.parse(
	    req.body.data(), req.body.size(),
	    [&](const quackapi_httplib::FormData &part) {
		    if (part.filename.empty()) {
			    content =
			        &req.form.fields.emplace(part.name, quackapi_httplib::FormField {part.name, "", part.headers})
			             ->second.content;
		    } else {
			    content = &req.form.files.emplace(part.name, part)->second.content;
		    }
		    return true;
	    },
	    [&](const char *data, size_t size) {
		    content->append(data, size);
		    return true;
	    });
}

void QuackapiInProcessRequest(DatabaseInstance &db, const string &method, const string &path_in, const string &body,
                              int &status_out, string &body_out, string &content_type_out,
                              const unordered_map<string, string> *req_headers,
                              unordered_map<string, string> *headers_out, const QuackapiServeOptions *request_options) {
	if (QuackapiStackRunsLow()) {
		return QuackapiContinueOnNewStack([&]() {
			QuackapiInProcessRequest(db, method, path_in, body, status_out, body_out, content_type_out, req_headers,
			                         headers_out, request_options);
		});
	}
	// Quiet defaults for SQL tests unless request_options explicitly enables logging.
	QuackapiServeOptions opts;
	if (request_options) {
		opts = *request_options;
	} else {
		opts.access_log = false;
	}
	opts.compression = QuackapiCompressionMode::OFF;
	opts.health_routes = true;
	// No TCP — Dispatch only.
	QuackapiHttpServer server(db, "127.0.0.1", 0, opts, /*bind_and_listen=*/false);

	quackapi_httplib::Request req;
	req.method = StringUtil::Upper(method);
	string path = path_in;
	string query;
	auto qpos = path.find('?');
	if (qpos != string::npos) {
		query = path.substr(qpos + 1);
		path = path.substr(0, qpos);
	}
	if (path.empty()) {
		path = "/";
	}
	// Decoded, as the server does it for a request from a socket.
	req.path = quackapi_httplib::decode_path_component(path);
	req.target = path_in;
	req.version = "HTTP/1.1";
	req.remote_addr = "127.0.0.1";
	req.remote_port = 0;
	req.local_addr = "127.0.0.1";
	req.local_port = 0;
	ParseQueryStringIntoParams(query, req.params);
	if (req_headers) {
		for (auto &kv : *req_headers) {
			req.set_header(kv.first, kv.second);
		}
	}
	if (!body.empty()) {
		req.body = body;
		if (!req.has_header("Content-Type")) {
			req.set_header("Content-Type", "application/json");
		}
		req.set_header("Content-Length", std::to_string(body.size()));
	}

	quackapi_httplib::Response res;
	ParseInProcessForm(req);
	// The caller's own SQL is as trusted as a proxy.
	req.from_trusted_proxy = true;
	if (!server.RefuseAtEdge(req, res)) {
		server.Dispatch(req, res);
	}
	QuackapiApplySecurityHeaders(opts.edge, req, res);

	status_out = res.status;
	body_out = res.body;
	content_type_out = res.get_header_value("Content-Type");
	if (headers_out) {
		headers_out->clear();
		for (auto &h : res.headers) {
			// First value wins for MAP (SQLLogic asserts one value).
			if (headers_out->find(h.first) == headers_out->end()) {
				(*headers_out)[h.first] = h.second;
			}
		}
	}
}

string QuackapiRunRoute(DatabaseInstance &db, const QuackapiRouteCall &route, const string &arguments,
                        const QuackapiServeOptions &options) {
	if (QuackapiStackRunsLow()) {
		string answer;
		QuackapiContinueOnNewStack([&]() { answer = QuackapiRunRoute(db, route, arguments, options); });
		return answer;
	}
	const auto &name = route.route.name;
	auto document = QuackapiReadJson(arguments.empty() ? "{}" : arguments);
	auto values = document ? duckdb_yyjson::yyjson_doc_get_root(document.get()) : nullptr;
	if (!duckdb_yyjson::yyjson_is_obj(values)) {
		throw InvalidInputException("quackapi_run_route: the parameters must be a JSON object");
	}
	QuackapiHttpServer server(db, "127.0.0.1", 0, options, /*bind_and_listen=*/false);
	quackapi_httplib::Request req;
	req.version = "HTTP/1.1";
	req.remote_addr = "127.0.0.1";
	req.local_addr = "127.0.0.1";
	quackapi_httplib::Response res;
	string error;
	if (!server.RouteCaller(db).Call(route, values, req, res, error)) {
		throw InvalidInputException("Route \"%s\": %s", name, error);
	}
	if (res.status >= 400) {
		throw InvalidInputException("Route \"%s\" answered %d: %s", name, res.status,
		                            QuackapiValidUtf8(QuackapiErrorDetail(res.body)));
	}
	return QuackapiValidUtf8(res.body);
}

void QuackapiSendRecorded(DatabaseInstance &db, const QuackapiServeOptions &options, int &status, string &answer_type,
                          string &answer, string &location) {
	if (QuackapiStackRunsLow()) {
		return QuackapiContinueOnNewStack(
		    [&]() { QuackapiSendRecorded(db, options, status, answer_type, answer, location); });
	}
	auto &recorded = *options.replay->recorded;
	QuackapiHttpServer server(db, "127.0.0.1", 0, options, /*bind_and_listen=*/false);
	quackapi_httplib::Request req;
	req.method = recorded.method;
	req.path = recorded.path;
	req.target = recorded.path + (recorded.query.empty() ? "" : "?" + recorded.query);
	req.version = "HTTP/1.1";
	req.remote_addr = "127.0.0.1";
	req.local_addr = "127.0.0.1";
	ParseQueryStringIntoParams(recorded.query, req.params);
	for (auto &header : recorded.headers) {
		req.set_header(header.first, header.second);
	}
	if (!recorded.request_id.empty()) {
		req.set_header("X-Request-ID", recorded.request_id);
	}
	if (!recorded.body.empty()) {
		req.body = recorded.body;
		req.set_header("Content-Length", std::to_string(req.body.size()));
	}
	quackapi_httplib::Response res;
	server.Dispatch(req, res);
	status = res.status;
	answer_type = res.get_header_value("Content-Type");
	answer = std::move(res.body);
	location = res.get_header_value("Location");
}

string QuackapiHttpServer::NextRequestId(DatabaseInstance &db) {
	// Always C++ uuidv7 — never SELECT per request (tsid() was a multi-ms tax
	// on every route including /hello). request_id_source is informational.
	(void)db;
	return QuackapiRandomUuid();
}

//! Client-supplied X-Request-ID: strip controls / non-printable, cap at 128 chars.
//! Empty result → caller mints uuidv7.
string SanitizeClientRequestId(const string &s) {
	string out;
	out.reserve(std::min<size_t>(s.size(), 128));
	for (unsigned char c : s) {
		if (c >= 0x21 && c <= 0x7e) {
			out.push_back(static_cast<char>(c));
			if (out.size() >= 128) {
				break;
			}
		}
	}
	return out;
}

static void MakeTraceContext(const quackapi_httplib::Request &req, const QuackapiServeOptions &options,
                             string &trace_id, string &span_id, string &parent_span_id, bool &sampled) {
	auto context = QuackapiStartTrace(req.get_header_value("traceparent"), options.trace.sample_rate);
	trace_id = std::move(context.trace_id);
	span_id = std::move(context.span_id);
	parent_span_id = std::move(context.parent_span_id);
	sampled = context.sampled;
}

static string ErrorMessageFromResponse(const string &body) {
	static constexpr const char *detail = "\"detail\":\"";
	const auto found = body.find(detail);
	if (found == string::npos) {
		return body.substr(0, 512);
	}
	auto start = found + strlen(detail);
	for (idx_t i = start; i < body.size(); i++) {
		if (body[i] == '"' && (i == start || body[i - 1] != '\\')) {
			return body.substr(start, std::min<idx_t>(i - start, 512));
		}
	}
	return body.substr(start, 512);
}

static string ErrorTypeForStatus(int status) {
	switch (status) {
	case 502:
		return "upstream_error";
	case 503:
		return "service_unavailable";
	case 504:
		return "timeout";
	case 507:
		return "response_too_large";
	default:
		return status >= 500 ? "internal_error" : "http_error";
	}
}

static int64_t ResponseBytes(const quackapi_httplib::Response &res) {
	size_t bytes = res.body.size();
	// Prefer Content-Length when set; body may be empty for HEAD.
	auto cl = res.headers.find("Content-Length");
	if (cl != res.headers.end()) {
		try {
			bytes = static_cast<size_t>(std::stoull(cl->second));
		} catch (...) {
		}
	}
	return static_cast<int64_t>(bytes);
}

static bool IsDeniedHeaderName(const string &name) {
	return name == "authorization" || name == "proxy-authorization" || name == "cookie" || name == "set-cookie" ||
	       name == "x-api-key" || StringUtil::Contains(name, "token") || StringUtil::Contains(name, "secret") ||
	       StringUtil::Contains(name, "password");
}

static unordered_map<string, string> RedactedHeaders(const quackapi_httplib::Request &req, const string &allowlist) {
	vector<string> allowed;
	for (auto name : StringUtil::Split(allowlist, ',')) {
		StringUtil::Trim(name);
		name = StringUtil::Lower(name);
		if (!name.empty()) {
			allowed.push_back(std::move(name));
		}
	}
	unordered_map<string, string> result;
	for (auto &header : req.headers) {
		auto name = StringUtil::Lower(header.first);
		bool is_allowed = false;
		for (auto &candidate : allowed) {
			if (name == candidate) {
				is_allowed = true;
				break;
			}
		}
		if (is_allowed && result.find(name) == result.end()) {
			result.emplace(name, IsDeniedHeaderName(name) ? "[REDACTED]" : QuackapiValidUtf8(header.second));
		}
	}
	return result;
}

static bool IsDeniedQueryKey(const string &raw_key, const vector<string> &credentials) {
	static const QuackapiRedactor SECRET_NAMES({});
	const auto decoded = quackapi_httplib::decode_query_component(raw_key, true);
	if (SECRET_NAMES.IsSecretName(decoded)) {
		return true;
	}
	auto key = StringUtil::Lower(decoded);
	static constexpr const char *DENIED_QUERY_KEY_PARTS[] = {"token", "key",  "secret", "password",
	                                                         "sig",   "code", "auth"};
	for (auto part : DENIED_QUERY_KEY_PARTS) {
		if (StringUtil::Contains(key, part)) {
			return true;
		}
	}
	for (auto &name : credentials) {
		if (StringUtil::CIEquals(key, name)) {
			return true;
		}
	}
	return false;
}

//! `credentials`: parameters that carry a key, whatever they are called.
static string RedactRawQuery(const string &target, const vector<string> &credentials = {}) {
	auto query_start = target.find('?');
	if (query_start == string::npos) {
		return string();
	}
	auto raw_query = target.substr(query_start + 1);
	string redacted;
	redacted.reserve(raw_query.size());
	idx_t start = 0;
	while (start <= raw_query.size()) {
		if (start > 0) {
			redacted.push_back('&');
		}
		auto end = raw_query.find('&', start);
		if (end == string::npos) {
			end = raw_query.size();
		}
		auto pair = raw_query.substr(start, end - start);
		auto equals = pair.find('=');
		auto raw_key = pair.substr(0, equals);
		redacted += raw_key;
		if (IsDeniedQueryKey(raw_key, credentials)) {
			redacted += "=[REDACTED]";
		} else if (equals != string::npos) {
			redacted += pair.substr(equals);
		}
		if (end == raw_query.size()) {
			break;
		}
		start = end + 1;
	}
	return redacted;
}

static QuackapiRequestRecord MakeRequestRecord(const quackapi_httplib::Request &req,
                                               const quackapi_httplib::Response &res, const string &request_id,
                                               const string &route_name, const string &route_path, double latency_ms,
                                               int64_t received_at_micros, int64_t rows_out, const string &trace_id,
                                               const string &span_id, const string &parent_span_id, bool sampled,
                                               const QuackapiServeOptions &options) {
	QuackapiRequestRecord entry;
	entry.request_id = request_id;
	entry.received_at_micros = received_at_micros;
	entry.method = QuackapiValidUtf8(req.method);
	entry.path = QuackapiValidUtf8(QuackapiRedactPath(req.path, route_path));
	entry.route_name = route_name;
	entry.route_path = route_path;
	entry.status = res.status;
	entry.duration_ms = latency_ms;
	entry.rows_out = rows_out;
	entry.bytes_in = static_cast<int64_t>(req.body.size());
	entry.bytes_out = ResponseBytes(res);
	entry.client_ip = req.remote_addr;
	entry.user_agent = QuackapiValidUtf8(req.get_header_value("User-Agent").substr(0, 256));
	entry.http_version = req.version;
	if (res.status >= 400) {
		entry.error_type = ErrorTypeForStatus(res.status);
		if (res.status >= 500) {
			entry.error_message = ErrorMessageFromResponse(res.body);
		}
	}
	entry.trace_id = trace_id;
	entry.span_id = span_id;
	entry.parent_span_id = parent_span_id;
	entry.sampled = sampled;
	entry.headers_logged = !options.log_headers.empty();
	if (entry.headers_logged) {
		entry.headers = RedactedHeaders(req, options.log_headers);
	}
	entry.query_logged = options.log_query;
	if (entry.query_logged) {
		entry.query = QuackapiValidUtf8(RedactRawQuery(req.target));
	}
	return entry;
}

QuackapiServerLoad QuackapiHttpServer::Load() {
	QuackapiServerLoad load;
	load.host = host;
	load.port = port;
	load.http_client = options.http_client_active.empty() ? string("httplib") : options.http_client_active;
	load.http_client_reason = options.http_client_reason;
	load.started_at_micros = started_at_micros;
	load.workers =
	    options.worker_threads > 0 ? options.worker_threads : NumericCast<int64_t>(QUACKAPI_DEFAULT_WORKER_THREADS);
	for (auto &request : live.ActiveRequests()) {
#ifdef QUACKAPI_EVENT_CONNECTIONS
		// A stream has a thread of its own.
		load.busy_workers += request.on_worker && request.stage != QuackapiRequestStage::STREAMING;
#else
		load.busy_workers += request.on_worker;
#endif
	}
	load.streaming_sessions = NumericCast<int64_t>(open_streams.load());
#ifdef QUACKAPI_EVENT_CONNECTIONS
	if (server) {
		auto &table = *static_cast<QuackapiHttplibServer &>(*server).connection_table;
		load.waiting_requests = NumericCast<int64_t>(table.CountWaiting());
		std::lock_guard<std::mutex> guard(table.mutex);
		load.open_connections = NumericCast<int64_t>(table.connections.size());
		load.rejected_connections = NumericCast<int64_t>(table.rejected);
	}
#endif
	return load;
}

void QuackapiHttpServer::EmitAccessLog(QuackapiRequestRecord entry) {
	live.CountRequest(entry.route_name, entry.route_path, entry.status, entry.duration_ms, entry.stages);
	auto db = entry.query.empty() && entry.headers.empty() ? nullptr : db_ptr.lock();
	if (db) {
		vector<string> credentials;
		for (auto &auth : QuackapiState::Get(*db).SnapshotAuths()) {
			credentials.push_back(auth.query_param);
			auto key = entry.headers.find(StringUtil::Lower(auth.header));
			if (key != entry.headers.end()) {
				key->second = "[REDACTED]";
			}
		}
		if (!entry.query.empty()) {
			entry.query = RedactRawQuery("?" + entry.query, credentials);
		}
	}
	ExportAccessLog(entry);
	if (trace_sink) {
		trace_sink->Enqueue(entry);
	}
	if (request_ring) {
		request_ring->Push(entry);
	}
}

void QuackapiHttpServer::ExportAccessLog(const QuackapiRequestRecord &entry) {
	if (!options.access_log) {
		return;
	}
	bool emit = false;
	switch (options.log_level) {
	case QuackapiLogLevel::DEBUG_LEVEL:
	case QuackapiLogLevel::INFO:
		emit = true;
		break;
	case QuackapiLogLevel::WARN:
		emit = entry.status >= 400 || entry.duration_ms >= static_cast<double>(options.slow_request_ms);
		break;
	case QuackapiLogLevel::ERROR_LEVEL:
		emit = entry.status >= 500;
		break;
	case QuackapiLogLevel::SILENT:
		break;
	}
	if (!emit) {
		return;
	}
	for (auto &sink : telemetry_sinks) {
		sink->Enqueue(entry);
	}
}

std::vector<QuackapiRequestRecord> QuackapiHttpServer::SnapshotRequests(int64_t after) const {
	return request_ring ? request_ring->Snapshot(after) : std::vector<QuackapiRequestRecord>();
}

std::vector<QuackapiTelemetryStatus> QuackapiHttpServer::SnapshotTelemetryStatus() const {
	std::vector<QuackapiTelemetryStatus> result;
	result.reserve(telemetry_sinks.size());
	for (auto &sink : telemetry_sinks) {
		result.push_back(sink->Status());
	}
	if (trace_sink) {
		result.push_back(trace_sink->Status());
	}
	return result;
}

std::vector<std::function<void()>> QuackapiHttpServer::PendingTelemetryFlushes() const {
	std::vector<std::function<void()>> result;
	for (auto &sink : telemetry_sinks) {
		result.push_back(sink->PendingFlush());
	}
	if (trace_sink) {
		result.push_back(trace_sink->PendingFlush());
	}
	return result;
}

idx_t QuackapiHttpServer::AccessLogOverflowCount() const {
	idx_t result = 0;
	for (auto &sink : telemetry_sinks) {
		result += sink->Status().dropped_total;
	}
	return result;
}

static string TelemetryHealthJson(const std::vector<QuackapiTelemetryStatus> &statuses) {
	string result = "[";
	for (idx_t i = 0; i < statuses.size(); i++) {
		if (i > 0) {
			result += ",";
		}
		const auto &status = statuses[i];
		result += StringUtil::Format("{\"sink\":\"%s\",\"queued\":%llu,\"exported_total\":%llu,"
		                             "\"dropped_total\":%llu,\"last_error\":\"%s\"}",
		                             QuackapiJsonEscape(status.sink), (unsigned long long)status.queued,
		                             (unsigned long long)status.exported_total,
		                             (unsigned long long)status.dropped_total, QuackapiJsonEscape(status.last_error));
	}
	result += "]";
	return result;
}

void QuackapiHttpServer::ApplyCorsHeaders(const quackapi_httplib::Request &req, quackapi_httplib::Response &res,
                                          const string &route_cors) {
	QuackapiApplyCors(options.edge, Origins(route_cors), req, res);
}

//! A compressed answer has other bytes, so it can no longer have the strong ETag of the plain one, nor its ranges.
static void WeakenValidators(quackapi_httplib::Response &res) {
	const auto etag = res.get_header_value("ETag");
	if (!etag.empty() && !StringUtil::StartsWith(etag, "W/")) {
		res.headers.erase("ETag");
		res.set_header("ETag", "W/" + etag);
	}
	res.headers.erase("Accept-Ranges");
}

void QuackapiHttpServer::MaybeCompressResponse(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	if (compression == QuackapiCompressionMode::OFF) {
		return;
	}
	// No entity / no point compressing tiny payloads.
	if (res.body.empty() || res.body.size() < compression_min_bytes) {
		return;
	}
	// 204/304 must not carry a body, and the ranges of a 206 count the bytes of the plain file.
	if (res.status == 204 || res.status == 304 || res.status == 206) {
		return;
	}
	// Already encoded (shouldn't happen on our paths).
	if (res.has_header("Content-Encoding")) {
		return;
	}
	string content_type = res.get_header_value("Content-Type");
	if (IsAlreadyCompressedContentType(content_type)) {
		return;
	}
	// This response was eligible for negotiation, even when the client selects
	// identity. Keep caches from sharing the identity representation with an
	// encoded representation.
	QuackapiAddVary(res, "Accept-Encoding");
	auto encoding = NegotiateContentEncoding(req, compression);
	if (encoding == NegotiatedEncoding::IDENTITY) {
		return;
	}
	string compressed;
	const char *encoding_name = nullptr;
	if (encoding == NegotiatedEncoding::ZSTD) {
		if (!CompressZstd(res.body, compressed)) {
			return;
		}
		encoding_name = "zstd";
	} else if (encoding == NegotiatedEncoding::GZIP) {
		if (!CompressGzip(res.body, compressed)) {
			return;
		}
		encoding_name = "gzip";
	} else {
		return;
	}
	// Only swap body if compression actually shrank it.
	if (compressed.size() >= res.body.size()) {
		return;
	}
	res.body = std::move(compressed);
	res.set_header("Content-Encoding", encoding_name);
	WeakenValidators(res);
	// Content-Length is recomputed by httplib from body; strip any stale value.
	res.headers.erase("Content-Length");
}

constexpr idx_t QuackapiState::MAX_RATE_LIMIT_CLIENTS;

// In-process fixed-window rate limiter (no Redis): a client's window starts with its first request. CREATE OR REPLACE
// and DROP of a route clear its counts, so that a new registration does not inherit a spent window.
bool QuackapiState::AllowRateLimit(const string &route, const string &client, int limit, int per_sec,
                                   int &retry_after_sec) {
	const auto now = std::chrono::steady_clock::now();
	std::lock_guard<std::mutex> guard(rate_limit_mutex);
	auto &buckets = rate_limits[route];
	auto &waiting = buckets.by_expiry;
	// Windows that are over, and the one that ends first when there is no room for another client. Refusing the new
	// client instead would shut everybody out who comes after the first hundred thousand of a long window.
	while (!waiting.empty() &&
	       (waiting.begin()->first <= now || (buckets.clients.size() >= MAX_RATE_LIMIT_CLIENTS &&
	                                          buckets.clients.find(client) == buckets.clients.end()))) {
		buckets.clients.erase(waiting.begin()->second);
		waiting.erase(waiting.begin());
	}
	auto found = buckets.clients.find(client);
	if (found == buckets.clients.end()) {
		found = buckets.clients.emplace(client, RateLimitEntry()).first;
		found->second.place = waiting.emplace(now + std::chrono::seconds(per_sec), client);
	}
	auto &entry = found->second;
	const auto left = std::chrono::duration_cast<std::chrono::seconds>(entry.place->first - now).count();
	retry_after_sec = NumericCast<int>(MaxValue<int64_t>(1, left + 1));
	if (entry.count >= limit) {
		return false;
	}
	entry.count++;
	return true;
}

void QuackapiState::ClearRouteRateLimit(const string &route) {
	std::lock_guard<std::mutex> guard(rate_limit_mutex);
	rate_limits.erase(route);
}

static QuackapiQueryLookup QueryLookup(const quackapi_httplib::Request &req) {
	return [&req](const string &name) {
		return string(req.get_param_value(name));
	};
}

//! The query parameter that carries the key of the scheme `require_auth` names, or "". It is not input of the route.
static string CredentialParameter(DatabaseInstance &db, const string &require_auth) {
	QuackapiAuth auth;
	return !require_auth.empty() && QuackapiState::Get(db).GetAuth(require_auth, auth) ? auth.query_param : string();
}

//! The answer to a request that authentication or QuackapiAuthorize turned away.
static void SetAuthError(quackapi_httplib::Response &res, const QuackapiAuthResult &auth) {
	if (!auth.www_authenticate.empty()) {
		res.set_header("WWW-Authenticate", auth.www_authenticate);
	}
	if (auth.retry_after > 0) {
		res.set_header("Retry-After", std::to_string(auth.retry_after));
	}
	SetJson(res, auth.status, auth.body);
}

//! Who an address belongs to: an IPv4 address itself, and the first half of an IPv6 address. Every IPv6 customer has
//! at least a /64, so a quota for each address would be no quota.
string QuackapiClientNetwork(const string &address) {
	unsigned char bytes[16];
	const auto text = address.substr(0, address.find('%'));
	if (inet_pton(AF_INET6, text.c_str(), bytes) != 1) {
		return address;
	}
	static const unsigned char MAPPED[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
	if (memcmp(bytes, MAPPED, sizeof(MAPPED)) == 0) {
		return StringUtil::Format("%d.%d.%d.%d", bytes[12], bytes[13], bytes[14], bytes[15]);
	}
	string result;
	for (idx_t i = 0; i < 8; i += 2) {
		result += StringUtil::Format("%02x%02x:", bytes[i], bytes[i + 1]);
	}
	return result + ":/64";
}

static string RateLimitClientKey(DatabaseInstance &db, const quackapi_httplib::Request &req, const string &by,
                                 const QuackapiRoute &route, const QuackapiAuthResult &verified) {
	if (by == "token" || by == "key") {
		// Only verified identities can select their own bucket. An unauthenticated
		// caller cannot evade an IP quota by inventing arbitrary token strings.
		QuackapiAuth scheme;
		if (!route.require_auth.empty() && verified.ok && !verified.anonymous &&
		    QuackapiState::Get(db).GetAuth(route.require_auth, scheme)) {
			auto sub = verified.claims.find("sub");
			if (sub != verified.claims.end() && !sub->second.empty()) {
				auto login = verified.claims.find("login");
				return "sub:" + QuackapiSha256(route.require_auth + ":" + sub->second) +
				       (login == verified.claims.end() ? string() : QuackapiSha256(login->second));
			}
			return "tok:" + QuackapiSha256(ExtractAuthString(scheme, CollectHeaders(req), QueryLookup(req)));
		}
		// Fall back to IP when no credential presented.
	}
	return "ip:" + (req.remote_addr.empty() ? string("unknown") : QuackapiClientNetwork(req.remote_addr));
}

//! A browser's Origin must be allowed by cors_origins or be this server itself:
//! browsers apply no CORS to WebSockets, so any page could otherwise read a stream.
bool QuackapiHttpServer::OriginAllowed(const quackapi_httplib::Request &req, const string &route_cors) const {
	auto origin = req.get_header_value("Origin");
	if (origin.empty() || QuackapiTrim(Origins(route_cors)) == "*") {
		return true;
	}
	return OriginNamed(req, route_cors);
}

//! The Origin header is present, and is this server or listed by name in cors_origins ("*" names nobody).
bool QuackapiHttpServer::OriginNamed(const quackapi_httplib::Request &req, const string &route_cors) const {
	auto origin = req.get_header_value("Origin");
	if (origin.empty() || origin == "null" || origin == "*") {
		return false;
	}
	if (QuackapiOriginListed(Origins(route_cors), origin)) {
		return true;
	}
	auto host_header = req.get_header_value("Host");
	return !host_header.empty() && (origin == "http://" + host_header || origin == "https://" + host_header);
}

void QuackapiHttpServer::ApplyErrorFormat(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	if (!options.api_info.problem_errors || res.status < 400 || res.body.empty() ||
	    res.get_header_value("Content-Type") != "application/json" ||
	    !QuackapiProblemDetails(res.status, quackapi_httplib::status_message(res.status), QuackapiValidUtf8(req.path),
	                            res.body)) {
		return;
	}
	res.headers.erase("Content-Type");
	res.set_header("Content-Type", "application/problem+json");
}

//! Check the request's credential, and its Origin when the credential is a cookie: a browser attaches cookies to
//! requests that other sites' pages make, so for a write or a WebSocket the cookie alone does not show intent.
QuackapiAuthResult QuackapiHttpServer::Authenticate(DatabaseInstance &db, const string &require_auth,
                                                    const quackapi_httplib::Request &req,
                                                    const case_insensitive_map_t<string> &headers,
                                                    const string &route_cors, bool optional) const {
	// A multipart body has been taken apart, so its signature can no longer be checked.
	auto result = CheckAuth(db, require_auth, headers, QueryLookup(req), optional,
	                        req.is_multipart_form_data() ? nullptr : &req.body);
	const bool reads_only = (req.method == "GET" || req.method == "HEAD" || req.method == "OPTIONS") &&
	                        !quackapi_httplib::detail::is_websocket_upgrade(req);
	// A cookie always comes from a browser, which names the page's origin. A password comes from other programs too,
	// which name none.
	const bool sent_by_browser = result.from_cookie || (result.from_password && req.has_header("Origin"));
	if (result.ok && sent_by_browser && !reads_only && !OriginNamed(req, route_cors)) {
		QuackapiAuthResult refused;
		refused.status = 403;
		refused.body = "{\"detail\":\"Origin not allowed for cookie authentication\"}";
		return refused;
	}
	return result;
}

//! What a middleware can know about the request itself.
static void DescribeRequest(QuackapiMiddlewareContext &context, const quackapi_httplib::Request &req,
                            const vector<std::pair<string, string>> &path_params,
                            const unordered_map<string, string> &claims) {
	context.method = quackapi_httplib::detail::is_websocket_upgrade(req) ? "WS" : req.method;
	// As the route was matched, so that a check on $path sees /admin/x for //admin/x too.
	context.path = QuackapiValidUtf8(QuackapiSingleSlashes(req.path));
	context.client_ip = req.remote_addr;
	auto subject = claims.find("sub");
	if (subject != claims.end()) {
		context.auth_subject = subject->second;
	}
	context.headers_json = PairsToJsonObject(req.headers, true);
	context.query_json = PairsToJsonObject(req.params);
	context.path_json = PairsToJsonObject(path_params);
}

//! Runs AFTER ALL middleware for a request that was refused before a handler or BEFORE middleware let it in. It can
//! record the refusal, not change it.
void QuackapiHttpServer::RecordRefusal(DatabaseInstance &db, QuackapiMiddlewareContext &context,
                                       const quackapi_httplib::Request &req,
                                       const vector<std::pair<string, string>> &path_params,
                                       const QuackapiAuthResult *auth,
                                       std::chrono::steady_clock::time_point started) const {
	if (options.replay ||
	    !QuackapiMiddlewareRegistry::Get(db).Has(QuackapiMiddlewarePhase::AFTER_ALL, context.group_name)) {
		return;
	}
	static const unordered_map<string, string> NOBODY;
	const auto &claims = auth ? auth->claims : NOBODY;
	try {
		DescribeRequest(context, req, path_params, claims);
		context.request_body = QuackapiValidUtf8(req.body);
		context.timeout_ms = options.query_timeout_ms;
		context.elapsed_ms =
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
		Connection con(db);
		con.context->registered_state->GetOrCreate<QuackapiHttpRequestState>("quackapi.http_request");
		ExecuteQuackapiMiddleware(con, db, QuackapiMiddlewarePhase::AFTER_ALL, context.group_name, context,
		                          !claims.empty(), claims);
	} catch (std::exception &ex) {
		fprintf(stderr, "quackapi: AFTER ALL middleware failed: %s\n", ex.what());
	}
}

//! Puts what middleware left for the client into `res`: its headers, and its answer when it did not allow the request.
static void AnswerForMiddleware(const QuackapiMiddlewareContext &context, bool allowed, quackapi_httplib::Response &res,
                                bool &own_answer) {
	if (!allowed) {
		own_answer = context.own_body;
		SetJson(res, context.status, context.response_body);
	}
	for (const auto &header : context.response_headers) {
		res.set_header(header.first, header.second);
	}
}

//! Run BEFORE middleware for a stream about to open. False when `res` holds a refusal.
bool QuackapiHttpServer::OpenStream(DatabaseInstance &db, const QuackapiStream &stream,
                                    const quackapi_httplib::Request &req,
                                    const vector<std::pair<string, string>> &path_params, const string &request_id,
                                    QuackapiStreamAccess &access, quackapi_httplib::Response &res,
                                    bool &own_answer) const {
	auto &registry = QuackapiMiddlewareRegistry::Get(db);
	if (!registry.Has(QuackapiMiddlewarePhase::BEFORE, stream.group_name) &&
	    !registry.Has(QuackapiMiddlewarePhase::AFTER, stream.group_name)) {
		return true;
	}
	std::unique_ptr<QuackapiMiddlewareContext> context(new QuackapiMiddlewareContext());
	DescribeRequest(*context, req, path_params, access.auth.claims);
	context->route_name = stream.name;
	context->group_name = stream.group_name;
	context->request_id = request_id;
	context->timeout_ms = options.query_timeout_ms;
	Connection con(db);
	con.context->registered_state->GetOrCreate<QuackapiHttpRequestState>("quackapi.http_request");
	const bool allowed = ExecuteQuackapiMiddleware(con, db, QuackapiMiddlewarePhase::BEFORE, stream.group_name,
	                                               *context, access.authenticated, access.auth.claims);
	AnswerForMiddleware(*context, allowed, res, own_answer);
	if (allowed) {
		access.middleware = std::move(context);
	}
	return allowed;
}

//! Run AFTER middleware for a stream that has ended, or that failed to open after BEFORE let it. The response is
//! already out for a finished session, so the hooks' own answers are not used.
void QuackapiHttpServer::CloseStream(DatabaseInstance &db, QuackapiStreamAccess &access, int status) const {
	auto context = std::move(access.middleware);
	if (!context) {
		return;
	}
	try {
		context->status = status;
		context->elapsed_ms =
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - access.started)
		        .count();
		Connection con(db);
		con.context->registered_state->GetOrCreate<QuackapiHttpRequestState>("quackapi.http_request");
		ExecuteQuackapiMiddleware(con, db, QuackapiMiddlewarePhase::AFTER, context->group_name, *context,
		                          access.authenticated, access.auth.claims);
	} catch (std::exception &ex) {
		fprintf(stderr, "quackapi stream: AFTER middleware failed: %s\n", ErrorData(ex).Message().c_str());
	}
}

bool QuackapiHttpServer::RejectWebSocket(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	quackapi_pending_ws.reset();
	if (!quackapi_httplib::detail::is_websocket_upgrade(req)) {
		return false;
	}
	QuackapiRequestDefinitions definitions(definition_gate, false);
	auto pending = make_uniq<QuackapiPendingWebSocket>();
	pending->started = std::chrono::steady_clock::now();
	pending->received_at_micros = Timestamp::GetCurrentTimestamp().value;
	MakeTraceContext(req, options, pending->trace_id, pending->span_id, pending->parent_span_id, pending->sampled);
	vector<std::pair<string, string>> path_params;
	bool let_in = false;
	auto reject = [&](int status, const string &body) {
		if (status > 0) {
			SetJson(res, status, body);
			ApplyErrorFormat(req, res);
		}
		if (!pending->request_id.empty()) {
			res.set_header("X-Request-ID", pending->request_id);
		}
		if (auto live = db_ptr.lock()) {
			CloseStream(*live, pending->access, res.status);
			if (!let_in) {
				QuackapiMiddlewareContext context;
				context.route_name = pending->stream.name;
				context.group_name = pending->stream.group_name;
				context.request_id = pending->request_id;
				context.status = res.status;
				RecordRefusal(*live, context, req, path_params, &pending->access.auth, pending->started);
			}
		}
		auto latency_ms =
		    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pending->started).count();
		EmitAccessLog(MakeRequestRecord(req, res, pending->request_id.empty() ? string("-") : pending->request_id,
		                                pending->stream.name, pending->stream.pattern, latency_ms,
		                                pending->received_at_micros, -1, pending->trace_id, pending->span_id,
		                                pending->parent_span_id, pending->sampled, options));
		return true;
	};

	auto db = db_ptr.lock();
	if (!db) {
		return reject(503, "{\"detail\":\"database shutting down\"}");
	}
	pending->request_id = SanitizeClientRequestId(req.get_header_value("X-Request-ID"));
	if (pending->request_id.empty()) {
		pending->request_id = NextRequestId(*db);
	}

	const auto live_streams = QuackapiState::Get(*db).LiveStreams();
	const auto stream = FindMostSpecific(*live_streams, "WS", req.path, path_params);
	if (!stream) {
		QuackapiMount mount;
		if (!QuackapiState::Get(*db).FindMount(req.path, mount)) {
			return reject(404, "{\"detail\":\"Not Found\"}");
		}
		pending->stream.name = mount.name;
		pending->stream.pattern = mount.path;
		return ServeMountSocket(*db, mount, *pending, req, res, let_in) || reject(0, string());
	}
	pending->stream = *stream;
	if (!OriginAllowed(req, pending->stream.cors)) {
		return reject(403, "{\"detail\":\"Origin not allowed\"}");
	}
	auto &access = pending->access;
	// Before the credentials are checked: a scheme that changes meanwhile ends the session.
	access.auth_version = QuackapiState::Get(*db).AuthVersion(pending->stream.require_auth);
	access.auth = Authenticate(*db, pending->stream.require_auth, req, CollectHeaders(req), pending->stream.cors,
	                           pending->stream.auth_optional);
	if (!QuackapiAuthorize(access.auth, pending->stream.require_scope, pending->stream.name)) {
		SetAuthError(res, access.auth);
		return reject(0, string());
	}
	access.authenticated = !access.auth.anonymous;
	if (open_streams.fetch_add(1) >= stream_limit) {
		open_streams.fetch_sub(1);
		return reject(503, "{\"detail\":\"Too many open WebSocket sessions\"}");
	}
	pending->session_count = &open_streams;

	try {
		bool own_answer = false; // no error handler answers an upgrade
		if (!OpenStream(*db, pending->stream, req, path_params, pending->request_id, access, res, own_answer)) {
			return reject(0, string());
		}
		let_in = true;
		bool policy_denied = false;
		string policy_error;
		auto sql = RewriteHandlerWithPolicies(*db, pending->stream.handler_sql, access.authenticated, policy_denied,
		                                      policy_error, access.auth.tenant_database);
		if (policy_denied || !policy_error.empty()) {
			return reject(403, "{\"detail\":\"" + QuackapiPolicyDenied(access.authenticated) + "\"}");
		}
		access.stream = pending->stream;
		access.sql = sql;
		pending->con = make_shared_ptr<Connection>(*db);
		QuackapiEnterTenant(*pending->con, access.auth.tenant_database);
		QuackapiQueryDeadline deadline(*pending->con, options.query_timeout_ms);
		QuackapiSetServingBudget(*pending->con, options.query_timeout_ms, options.max_response_bytes);
		pending->prepared = pending->con->Prepare(sql);
		if (pending->prepared->HasError()) {
			SetInternalError(options, res, pending->prepared->GetError());
			return reject(0, string());
		}
		for (auto &entry : pending->prepared->GetNamedParameterMap()) {
			pending->takes_message = pending->takes_message || entry.first.GetIdentifierName() == "message";
		}
		auto expected_types = pending->prepared->GetExpectedParameterTypes();
		auto message_type = expected_types.find("message");
		if (message_type != expected_types.end()) {
			pending->message_type = message_type->second;
		}
		// $message is the client's text, bound per message once connected.
		auto provided =
		    StreamProvidedParams(req, path_params, pending->request_id, pending->trace_id, pending->span_id);
		string err_json;
		if (!BindStreamParams(*pending->prepared, pending->stream.pattern, provided, {"message", "last_id"},
		                      access.auth.claims, pending->named_values, err_json)) {
			return reject(422, err_json);
		}
		if (!pending->takes_message) {
			// While the upgrade can still be refused with a status.
			QuackapiActiveRequest named;
			named.request_id = pending->request_id;
			named.method = "WS";
			named.path = req.path;
			named.client_ip = req.remote_addr;
			named.route_name = pending->stream.name;
			named.route_path = pending->stream.pattern;
			QuackapiServingScope::Identify(named);
			QuackapiServingScope::Querying(deadline);
			pending->first_result = pending->prepared->Execute(pending->named_values);
			if (QuackapiServingScope::Cancelled()) {
				return reject(503, "{\"detail\":\"Request cancelled\"}");
			}
			if (deadline.Expired()) {
				return reject(504, "{\"detail\":\"Query execution deadline exceeded\"}");
			}
			if (pending->first_result->HasError()) {
				pending->first_result->GetErrorObject().Throw();
			}
		}
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (!SetHandlerError(options, res, error)) {
			SetInternalError(options, res, error.Message());
		}
		return reject(0, string());
	}
	quackapi_pending_ws = std::move(pending);
	return false;
}

//! A close reason is at most 123 bytes; cut on a UTF-8 boundary.
static string WebSocketCloseReason(const string &message) {
	idx_t end = MinValue<idx_t>(message.size(), 123);
	while (end > 0 && end < message.size() && (static_cast<uint8_t>(message[end]) & 0xC0) == 0x80) {
		end--;
	}
	return message.substr(0, end);
}

//! The column that numbers a stream's events: sse_id, or else id. The number of columns when there is none.
static idx_t EventIdColumn(const vector<string> &names) {
	idx_t id_column = names.size();
	for (idx_t col = 0; col < names.size(); col++) {
		const auto lower = StringUtil::Lower(names[col]);
		if (lower == "sse_id" || (lower == "id" && id_column == names.size())) {
			id_column = col;
		}
	}
	return id_column;
}

//! Each run goes on where the last one ended, as a client that reconnects does.
static void BindLastId(identifier_map_t<BoundParameterData> &values, const Value &last_id) {
	auto parameter = values.find(Identifier("last_id"));
	if (parameter != values.end() && !last_id.IsNull()) {
		parameter->second = BoundParameterData(last_id);
	}
}

//! Push mode (no $message): run the SELECT, send each row, then close, or
//! re-run every interval until the client leaves.
//! Reply mode ($message in the SELECT): each client message runs it once.
//! Reads poll every 100 ms, so the client's Close is answered while pushing and
//! quackapi_stop ends the session.
void QuackapiHttpServer::HandleWebSocket(const quackapi_httplib::Request &req, quackapi_httplib::ws::WebSocket &ws) {
	using quackapi_httplib::ws::CloseStatus;
	namespace qws = quackapi_httplib::ws;
	auto pending = std::move(quackapi_pending_ws);
	if (!pending) {
		ws.close(CloseStatus::InternalError, "stream was not prepared");
		return;
	}
	ws.set_read_timeout(0, 100000);
	QuackapiHandlingScope live_request(live);
	live_request.Identify(pending->request_id, "WS", req.path, req.remote_addr);
	live_request.Matched(pending->stream.name, pending->stream.pattern);
	StartStreaming(live_request);
#ifdef QUACKAPI_EVENT_CONNECTIONS
	QuackapiConnectionPool::CurrentRequestReceives(true);
#endif
	auto serving = [&]() {
		return is_running.load() && !live_request.Cancelled() && !pending->access.Expired();
	};
	// What quackapi_error() or a constraint says closes with 4000 and the status, for example 4404. Any other error
	// closes with 1011 and the database's message, or without it when hide_errors is set, as for HTTP routes.
	auto close_failed = [&](const ErrorData &error) {
		QuackapiErrorAnswer answer;
		if (QuackapiAnswerForError(error, answer, options.edge.hide_errors)) {
			ws.close(static_cast<CloseStatus>(4000 + answer.status),
			         WebSocketCloseReason(QuackapiErrorDetail(answer.body)));
			return;
		}
		fprintf(stderr, "quackapi: stream %s failed: %s\n", pending->stream.name.c_str(), error.Message().c_str());
		ws.close(CloseStatus::InternalError,
		         WebSocketCloseReason(options.edge.hide_errors ? string("Internal Server Error")
		                                                       : QuackapiWithoutSql(error.Message())));
	};
	Value last_id;
	// httplib waits 300 s for the rest of a started frame; a client stalled mid-frame
	// gets the serve read timeout instead, as an HTTP request would.
	if (quackapi_tls_stream) {
		quackapi_tls_stream->set_read_timeout(options.read_timeout_sec > 0
		                                          ? static_cast<time_t>(options.read_timeout_sec)
		                                          : QUACKAPI_DEFAULT_IO_TIMEOUT_SEC,
		                                      0);
	}
	int64_t rows_sent = 0;
	idx_t bytes_sent = 0;
	auto ended_by_change = [&]() {
		if (!pending->access.Changed(*pending->con->context->db)) {
			return false;
		}
		ws.close(static_cast<CloseStatus>(1012), "the stream or a policy has changed");
		return true;
	};
	// False once the session is over (send failed, or the SELECT failed and closed it).
	auto send_rows = [&]() -> bool {
		if (pending->access.Expired()) {
			return false;
		}
		try {
			// Each run is a request of its own, as in ServeStream.
			QuackapiRequestDefinitions definitions(definition_gate, false);
			if (ended_by_change()) {
				return false;
			}
			QuackapiQueryDeadline deadline(*pending->con, options.query_timeout_ms);
			QuackapiServingScope::Querying(deadline);
			auto result = std::move(pending->first_result);
			if (!result) {
				BindLastId(pending->named_values, last_id);
				result = pending->prepared->Execute(pending->named_values);
			}
			definitions.End();
			if (result->HasError()) {
				close_failed(result->GetErrorObject());
				return false;
			}
			auto names = QuackapiNames(result->GetNames());
			const auto id_column = EventIdColumn(names);
			while (auto chunk = result->Fetch()) {
				if (chunk->size() == 0) {
					break;
				}
				for (idx_t row = 0; row < chunk->size(); row++) {
					vector<Value> cols(chunk->ColumnCount());
					for (idx_t col = 0; col < chunk->ColumnCount(); col++) {
						cols[col] = chunk->GetValue(col, row);
					}
					auto frame = RowJsonObject(names, cols);
					if (bytes_sent + frame.size() > static_cast<idx_t>(options.max_response_bytes)) {
						ws.close(CloseStatus::MessageTooBig, "Response exceeds configured byte limit");
						return false;
					}
					if (!ws.send(frame)) {
						return false;
					}
					bytes_sent += frame.size();
					rows_sent++;
					if (id_column < cols.size() && !cols[id_column].IsNull()) {
						last_id = cols[id_column];
					}
				}
			}
			return true;
		} catch (std::exception &ex) {
			close_failed(ErrorData(ex));
			return false;
		}
	};

	// The client's message as $message; false (after an error reply) when it does not bind.
	auto bind_message = [&](const string &message) -> bool {
		BoundParameterData bound;
		string err_json;
		try {
			if (BindParamValue(message, pending->message_type, "body", "message", bound, err_json)) {
				pending->named_values[Identifier("message")] = bound;
				return true;
			}
		} catch (std::exception &ex) {
			err_json =
			    ValidationErrorJson("body", "message", QuackapiWithoutSql(ErrorData(ex).RawMessage()), "value_error");
		}
		ws.send(err_json);
		return false;
	};

	// An exception escaping a WebSocket handler terminates the process.
	try {
		string message;
		if (pending->takes_message) {
			auto next_look = std::chrono::steady_clock::now();
			while (serving()) {
				auto read = ws.read(message);
				if (read == qws::Fail) {
					break;
				}
				if (read == qws::Timeout && std::chrono::steady_clock::now() >= next_look) {
					next_look = std::chrono::steady_clock::now() + std::chrono::seconds(1);
					if (ended_by_change()) {
						break;
					}
				}
				if (read == qws::Timeout || !serving() || !bind_message(message)) {
					continue;
				}
				if (!send_rows()) {
					break;
				}
			}
		} else if (send_rows()) {
			// Messages a push client sends are read and dropped; Fail means it left.
			bool client_open = true;
			while (client_open && pending->stream.interval_ms > 0 && serving()) {
				auto next_run =
				    std::chrono::steady_clock::now() + std::chrono::milliseconds(pending->stream.interval_ms);
				while (client_open && serving() && std::chrono::steady_clock::now() < next_run) {
					client_open = ws.read(message) != qws::Fail;
				}
				client_open = client_open && serving() && send_rows();
			}
		}
	} catch (std::exception &ex) {
		close_failed(ErrorData(ex));
	} catch (...) {
		ws.close(CloseStatus::InternalError, "unknown exception");
	}
	if (ws.is_open() && pending->access.Expired()) {
		ws.close(CloseStatus::PolicyViolation,
		         pending->access.auth.api_key ? "API key expired or revoked" : "token expired");
	}
	if (ws.is_open()) {
		ws.close(is_running.load() ? CloseStatus::Normal : CloseStatus::GoingAway);
	}

	CloseStream(*pending->con->context->db, pending->access, 101);

	// One access-log row per session: status 101, duration = session length.
	quackapi_httplib::Response res;
	res.status = 101;
	res.set_header("Content-Length", std::to_string(bytes_sent));
	auto latency_ms =
	    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pending->started).count();
	EmitAccessLog(MakeRequestRecord(req, res, pending->request_id, pending->stream.name, pending->stream.pattern,
	                                latency_ms, pending->received_at_micros, rows_sent, pending->trace_id,
	                                pending->span_id, pending->parent_span_id, pending->sampled, options));
}

//! Each try discards one dead connection, and a pool may hold as many as there are workers.
static constexpr idx_t MAX_LOST_CONNECTION_RETRIES = 64;
//! How long a request waits for another one that is computing the same answer before it computes it too.
static constexpr std::chrono::seconds QUACKAPI_CACHE_WAIT {5};

//! Whether a handler failed because a pooled Postgres connection had died before the handler used it, for example
//! in a Postgres restart: the connection is gone, and nothing past opening the transaction was attempted on it.
static bool LostIdlePostgresConnection(const string &error) {
	if (!StringUtil::Contains(error, "Failed to execute query \"BEGIN TRANSACTION") &&
	    !StringUtil::Contains(error, "Failed to prepare query \"")) {
		return false;
	}
	for (auto &reason : {"server closed the connection", "terminating connection", "no connection to the server",
	                     "could not receive data from server", "could not send data to server",
	                     "SSL connection has been closed", "SSL SYSCALL error"}) {
		if (StringUtil::Contains(error, reason)) {
			return true;
		}
	}
	return false;
}

//! One request's right to compute a cached answer. Others with the same key wait until it is published or given up.
struct QuackapiCacheClaim {
	QuackapiCacheClaim(QuackapiResponseCache &cache_p, string key_p) : cache(cache_p), key(std::move(key_p)) {
	}
	~QuackapiCacheClaim() {
		if (!published) {
			cache.Abandon(key, not_kept);
		}
	}

	QuackapiResponseCache &cache;
	const string key;
	bool published = false;
	//! There is an answer, but it is not one to keep.
	bool not_kept = false;
	//! What is known before the handler ran.
	shared_ptr<QuackapiCachedAnswer> answer = make_shared_ptr<QuackapiCachedAnswer>();
	idx_t max_bytes = 0;
	//! The finish step this one runs before.
	void (*next_step)(void *) = nullptr;
	void *next_argument = nullptr;
};

static void SetUnsupportedBody(quackapi_httplib::Response &res, const QuackapiRoute &route) {
	const auto media = StringUtil::Join(QuackapiBodyFormats(route), " or ", [](QuackapiBodyFormat format) {
		return string(QuackapiBodyMediaType(format));
	});
	SetJson(res, 415,
	        ValidationErrorJsonBody(QuackapiBodyClause(route) + " requires " + media, "unsupported_media_type"));
}

//! Gives quackapi_body() the request body, or answers the request and returns false.
static bool ReadBodyRows(Connection &con, const QuackapiRoute &route, const quackapi_httplib::Request &req,
                         quackapi_httplib::Response &res, const string &media,
                         const shared_ptr<QuackapiReceivedBody> &received) {
	QuackapiBodyFormat format;
	if (!QuackapiFindBodyFormat(route, media, format)) {
		SetUnsupportedBody(res, route);
		return false;
	}
	if (format != QuackapiBodyFormat::ARROW) {
		if (!received || received->Files().empty()) {
			// The route was replaced while the request came in.
			SetJson(res, 503, "{\"detail\":\"The route has changed. Send the request again\"}");
			return false;
		}
		auto file = make_shared_ptr<QuackapiFileBody>(received->Files()[0], format);
		auto issues =
		    file->Open(con, QuackapiParseBodyColumns(route.body_columns), NumericCast<idx_t>(req.payload_max_length));
		if (!issues.empty()) {
			SetJson(res, 422, QuackapiValidationErrorsJson(issues));
			return false;
		}
		QuackapiSetRequestBody(con, route, nullptr, std::move(file));
		return true;
	}
	shared_ptr<QuackapiArrowBody> body;
	try {
		body = make_shared_ptr<QuackapiArrowBody>(req.body, NumericCast<idx_t>(req.payload_max_length));
	} catch (std::exception &ex) {
		SetJson(res, 422,
		        ValidationErrorJsonBody("Invalid Arrow data: " + ErrorData(ex).RawMessage(), "arrow_invalid"));
		return false;
	}
	QuackapiSetRequestBody(con, route, body);
	vector<QuackapiValidationIssue> missing;
	for (auto &column : QuackapiGetBodyColumns(con)) {
		if (!body->HasColumn(column.name)) {
			missing.push_back({ValidationLocJson("body", column.name), "Field required", "missing"});
		}
	}
	if (!missing.empty()) {
		SetJson(res, 422, QuackapiValidationErrorsJson(missing));
		return false;
	}
	return true;
}

//! What a handler is remembered under when its description depends on declared body columns. Empty when it does not.
static string ArrowHandlerKey(const QuackapiRoute &route, const string &handler_sql) {
	return route.body_columns.empty() ? string() : route.body_columns + ")" + handler_sql;
}

//! Answers 422 with what is wrong with the rows of a CSV, NDJSON or Parquet body. False when nothing is, or when the
//! time is up before that is known.
static bool AnswerBadRows(QuackapiRequestRun &run, const QuackapiServeOptions &options);

//! True when the handler of a BODY ARROW route cannot be planned because of the columns the client sent, and not
//! because the handler itself is broken.
static bool ArrowBodyDoesNotFit(Connection &con, const QuackapiRoute &route, const string &handler_sql) {
	if (!route.body_rows) {
		return false;
	}
	if (route.body_columns.empty()) {
		// Nothing says which columns the handler expects.
		return true;
	}
	QuackapiSetRequestBody(con, route, nullptr);
	return !con.Prepare(handler_sql)->HasError();
}

//! What the stages of one request share. HandleRequest owns the values up to the request ID, and the
//! stages see them by reference; MatchRoute fills in the route or stream.
struct QuackapiRequestRun {
	const quackapi_httplib::Request &req;
	quackapi_httplib::Response &res;
	//! Tells quackapi_active_requests() how far this request is.
	QuackapiHandlingScope &live_request;
	//! When the work on the request began. A body that the route takes to disk comes in before that.
	std::chrono::steady_clock::time_point &t0;
	const int64_t received_at_micros;
	string &request_id;
	string &route_name;
	string &route_path;
	//! What the matched route or stream says about CORS. Empty leaves it to the server.
	string &route_cors;
	string &trace_id;
	string &span_id;
	string &parent_span_id;
	bool &sampled;
	QuackapiStageClock &stages;
	QuackapiExecutionPath &execution_path;
	int64_t &rows_out;
	//! False when a middleware has replaced the answer.
	std::function<bool()> &after_middleware;
	//! The handler or a middleware chose this failure itself, so no error handler replaces it.
	bool &own_answer;
	//! Finishes the response: limits, headers, compression and the access log. A plain function and its
	//! argument, because a std::function would allocate for it on every request.
	void (*finish_step)(void *);
	void *finish_argument;
	shared_ptr<DatabaseInstance> db;
	QuackapiState *state = nullptr;
	RouteMatch match;
	StreamMatch stream_match;
	shared_ptr<const vector<QuackapiRoute>> routes;
	shared_ptr<const vector<QuackapiStream>> streams;
	//! Set when the matched route stands for a folder of files.
	const QuackapiStaticFolder *static_folder = nullptr;
	shared_ptr<const vector<QuackapiStaticFolder>> statics;
	//! The change clock before anything of this request read the database. Only for a route with CACHE.
	uint64_t cache_clock = 0;
	//! Set while this request computes an answer that will be kept.
	unique_ptr<QuackapiCacheClaim> cache_claim;
	//! Set once the route's sign-in was checked.
	const QuackapiAuthResult *auth_result = nullptr;
	//! The handler with the policies that held when the request was let in, and whether time has passed since then.
	string policed_sql;
	bool waited_for_body = false;
	//! The body, when the route has it written to disk. Its files are deleted with the last copy of this.
	shared_ptr<QuackapiReceivedBody> received;
	//! Set for GET /jobs/<id>, which goes through the stages of a route for its authorization and middleware.
	unique_ptr<QuackapiAsyncJobStatus> job;
	bool job_result_only = false;
	//! Set while a worker runs the handler of an ASYNC job, whose own limit replaces that of a request.
	int64_t job_timeout_ms = 0;
	//! The handler runs in a transaction that its caller opened and ends, so nothing on the way may open or end one.
	bool in_transaction = false;
	//! Every check before the handler has passed, BEFORE middleware included.
	bool let_in = false;
	//! The handler ran to its end, and the response holds its answer rather than an error.
	bool handler_answered = false;
	//! With in_transaction, for the caller to decide on another run: the handler, and the error it ended in.
	vector<QuackapiRanStatement> ran;
	ErrorData handler_error;
	//! What the handler changed is committed, so the answer may no longer turn into an error.
	bool committed = false;
	//! What the handler changed was undone, although it made an answer: the time was up, or the answer too large.
	bool undone = false;
};

//! How long the SQL of this request may take: the route's TIMEOUT, or else the server's query_timeout_ms. For a job,
//! the timeout of its ASYNC clause.
static int64_t QueryTimeoutMs(const QuackapiRequestRun &run, const QuackapiServeOptions &options) {
	if (run.job_timeout_ms > 0) {
		return run.job_timeout_ms;
	}
	return run.match.matched && run.match.route && run.match.route->timeout_sec > 0
	           ? static_cast<int64_t>(run.match.route->timeout_sec) * 1000
	           : options.query_timeout_ms;
}

static bool TimeIsUp(const QuackapiRequestRun &run, const QuackapiServeOptions &options) {
	return std::chrono::steady_clock::now() - run.t0 >= std::chrono::milliseconds(QueryTimeoutMs(run, options));
}

//! Whether the client will get the answer the handler made, and not an error in its place. Asked before a commit.
static bool AnswerWillBeSent(const QuackapiRequestRun &run, const QuackapiServeOptions &options) {
	return run.handler_answered && run.res.body.size() <= static_cast<size_t>(options.max_response_bytes) &&
	       !TimeIsUp(run, options);
}

//! A transaction around the handler and the making of its answer. Rolled back unless it was committed.
struct QuackapiHandlerTransaction {
	QuackapiHandlerTransaction(QuackapiRequestRun &run, Connection &con)
	    : run(run), con(con), finish_step(run.finish_step) {
		con.BeginTransaction();
		run.in_transaction = true;
		// The response is finished after the transaction has ended.
		run.finish_step = [](void *) {
		};
	}
	~QuackapiHandlerTransaction() {
		run.finish_step = finish_step;
		run.in_transaction = false;
		if (con.HasActiveTransaction()) {
			con.Query("ROLLBACK");
		}
	}
	QuackapiHandlerTransaction(const QuackapiHandlerTransaction &) = delete;
	QuackapiHandlerTransaction &operator=(const QuackapiHandlerTransaction &) = delete;

	QuackapiRequestRun &run;
	Connection &con;
	void (*const finish_step)(void *);
};

//! Keeps the request and its answer when quackapi_record() asked for them.
static void RecordExchange(const QuackapiRequestRun &run) {
	if (!run.state || !run.match.matched || run.job || !run.auth_result || !run.state->Recorder().Active()) {
		return;
	}
	if (run.received) {
		// The files are not kept, and without them it is not the same request.
		run.state->Recorder().Skip(run.match.route->name);
		return;
	}
	auto &route = *run.match.route;
	string auth_header;
	string auth_query;
	QuackapiAuth auth;
	if (!route.require_auth.empty() && run.state->GetAuth(route.require_auth, auth)) {
		auth_header = auth.header;
		auth_query = auth.query_param;
	}
	const auto question = run.req.target.find('?');
	const auto headers = CollectHeaders(run.req);
	QuackapiExchange exchange {
	    route,
	    run.match.path_params,
	    headers,
	    run.auth_result->claims,
	    !route.require_auth.empty() && run.auth_result->ok,
	    run.request_id,
	    run.received_at_micros,
	    run.req.method,
	    run.req.path,
	    question == string::npos ? string() : run.req.target.substr(question + 1),
	    run.req.body,
	    run.res.status,
	    run.res.get_header_value("Content-Type"),
	    run.res.body,
	    run.res.get_header_value("Location"),
	    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - run.t0).count(),
	    std::move(auth_header),
	    std::move(auth_query)};
	run.state->Recorder().Record(exchange);
}

//! The values the stages of a route request hand on, each owned by the stage that declares it.
struct QuackapiRouteRun {
	case_insensitive_map_t<string> *headers = nullptr;
	QuackapiAuthResult *auth_result = nullptr;
	bool *authenticated = nullptr;
	string *handler_sql = nullptr;
	string *exec_param = nullptr;
	const bool *exec_route = nullptr;
	//! Set for a generated update that cannot return its row. See QuackapiRunTableWrite.
	string *table_read_back = nullptr;
	Connection *con = nullptr;
	QuackapiQueryDeadline *deadline = nullptr;
	case_insensitive_tree_t<std::pair<string, string>> *provided = nullptr;
	//! With WITH (extra := 'forbid'), the names in the query that only the body may fill.
	case_insensitive_set_t *ignored_query = nullptr;
	case_insensitive_map_t<const string *> *uploaded = nullptr;
	shared_ptr<const QuackapiHandlerNames> names;
	//! Set when the handler reads fields of an uploaded file. `handler_sql` is its `sql` then.
	shared_ptr<const QuackapiUploadFields> upload_fields;
	//! Whether `handler_sql` was the route's own text before that.
	bool upload_handler_was_routes = false;
	case_insensitive_tree_t<bool> *explicit_json_nulls = nullptr;
	case_insensitive_tree_t<string> *json_body_values = nullptr;
	bool *json_variant_extension_loaded = nullptr;
	Value *validated_typed_body = nullptr;
	bool *has_validated_typed_body = nullptr;
	string *media = nullptr;
	case_insensitive_map_t<string> *cookies = nullptr;
	bool *body_method = nullptr;
	const bool *body_type_has_variant = nullptr;
	QuackapiCatalogStamp *catalog_stamp = nullptr;
	QuackapiRequestTransaction *transaction = nullptr;
	shared_ptr<const QuackapiHandlerSignature> *signature = nullptr;
	unique_ptr<PreparedStatement> *prepared = nullptr;
	const BodyFormat *body_format = nullptr;
	identifier_map_t<BoundParameterData> *named_values = nullptr;
	case_insensitive_map_t<std::pair<string, const string *>> *bound_raw = nullptr;
	//! Exactly one of the two answers the request.
	unique_ptr<QueryResult> *result = nullptr;
	unique_ptr<QuackapiDirectResult> *direct = nullptr;
	//! AnswerThenCommit has written the response.
	bool answered = false;
};

//! Lets CREATE ERROR HANDLER replace the body and status of a failure. Its other headers stay. False: nothing changed.
bool QuackapiHttpServer::AnswerFailure(const quackapi_httplib::Request &req, quackapi_httplib::Response &res,
                                       const string &request_id, const string &route_name, const string &tenant) const {
	auto db = db_ptr.lock();
	QuackapiErrorPage page;
	if (!db || !QuackapiHandleError(*db,
	                                {res.status, QuackapiErrorDetail(res.body), QuackapiValidUtf8(req.method),
	                                 QuackapiValidUtf8(req.path), route_name, request_id,
	                                 QuackapiValidUtf8(req.get_header_value("Accept"))},
	                                options.query_timeout_ms, options.max_response_bytes, tenant, page)) {
		return false;
	}
	res.status = page.status;
	res.headers.erase("Content-Encoding");
	res.set_content(std::move(page.body), page.content_type);
	for (auto &header : page.headers) {
		if (StringUtil::CIEquals(header.first, "content-type")) {
			res.headers.erase("Content-Type");
		}
		res.set_header(header.first, header.second);
	}
	return true;
}

//! Answers 304 when the client already has the version that a cached route or a handler's own ETag header names.
static void AnswerConditionalRequest(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	if (res.headers.empty() || !res.has_header("ETag")) {
		return;
	}
	if (res.status >= 400) {
		// An error replaced the answer that these describe.
		res.headers.erase("ETag");
		res.headers.erase("Cache-Control");
		return;
	}
	if (res.status == 200 && (req.method == "GET" || req.method == "HEAD") && req.has_header("If-None-Match") &&
	    QuackapiETagMatches(req.get_header_value("If-None-Match"), res.get_header_value("ETag"))) {
		res.status = 304;
	}
}

static string BodyTooLarge(size_t limit) {
	return "{\"detail\":\"Request body too large: the limit is " + std::to_string(limit) + " bytes\"}";
}

void QuackapiHttpServer::AnswerUnreadRequest(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	ScopedQuackapiRequest request_scope;
	const auto received_at = Timestamp::GetCurrentTimestamp().value;
	const QuackapiRequestDefinitions definitions(definition_gate, false);
	if (res.status == 413) {
		SetJson(res, 413, BodyTooLarge(req.payload_max_length));
	} else if (res.status == 400) {
		SetJson(res, 400,
		        req.is_multipart_form_data() ? "{\"detail\":\"The form could not be read\"}"
		                                     : "{\"detail\":\"The request could not be read\"}");
	} else {
		SetJson(res, res.status, string("{\"detail\":\"") + quackapi_httplib::status_message(res.status) + "\"}");
	}
	string request_id, route_name, route_path, route_cors;
	if (auto db = db_ptr.lock()) {
		request_id = SanitizeClientRequestId(req.get_header_value("X-Request-ID"));
		if (request_id.empty()) {
			request_id = NextRequestId(*db);
		}
		res.set_header("X-Request-ID", request_id);
		const auto routes = QuackapiState::Get(*db).LiveRoutes();
		vector<std::pair<string, string>> captures;
		if (auto route = FindMostSpecific(*routes, req.method, req.path, captures)) {
			route_name = route->name;
			route_path = route->pattern;
			route_cors = route->cors;
		}
	}
	if (!AnswerFailure(req, res, request_id, route_name, string())) {
		ApplyErrorFormat(req, res);
	}
	ApplyCorsHeaders(req, res, route_cors);
	string trace_id, span_id, parent_span_id;
	bool sampled = true;
	MakeTraceContext(req, options, trace_id, span_id, parent_span_id, sampled);
	const auto elapsed =
	    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - req.start_time_).count();
	EmitAccessLog(MakeRequestRecord(req, res, request_id.empty() ? string("-") : request_id, route_name, route_path,
	                                elapsed, received_at, -1, trace_id, span_id, parent_span_id, sampled, options));
}

void QuackapiHttpServer::HandleRequest(const quackapi_httplib::Request &req, quackapi_httplib::Response &res,
                                       bool keep_refusals) {
	ScopedQuackapiRequest request_scope;
	QuackapiRequestDefinitions definitions(definition_gate, options.nesting.depth > 0);
	QuackapiHandlingScope live_request(live);
	// Always attach CORS headers when configured (including error responses).
	// Stamp X-Request-ID + emit structured access log on every exit path.
	// Applied once at the end via a small RAII-ish pattern: call ApplyCors on
	// every exit path is error-prone, so we apply after handling via a lambda
	// wrapper below. Compression runs after CORS so both sets of headers land
	// on the response; the access log is emitted last so its byte count
	// reflects the (possibly compressed) final body.
	auto t0 = std::chrono::steady_clock::now();
	const auto received_at_micros = Timestamp::GetCurrentTimestamp().value;
	string request_id; // filled once db is available; may be empty on 503 shutdown
	string route_name;
	string route_path;
	string route_cors;
	string trace_id, span_id, parent_span_id;
	bool sampled = true;
	QuackapiStageClock stages(t0);
	auto execution_path = QuackapiExecutionPath::NONE;
	int64_t rows_out = -1;
	MakeTraceContext(req, options, trace_id, span_id, parent_span_id, sampled);

	QuackapiRequestRun *current_run = nullptr;
	std::function<bool()> after_middleware;
	bool own_answer = false;
	auto finish = [&]() {
		stages.Enter(QuackapiStage::FINISH);
		if (ReceivedBytes(req) + res.body.size() >= LARGE_REQUEST_BYTES) {
			QuackapiNoteLargeRequest();
		}
		if (after_middleware) {
			auto run_after = std::move(after_middleware);
			after_middleware = nullptr;
			run_after();
		} else if (current_run && !current_run->let_in && res.status >= 400) {
			QuackapiMiddlewareContext context;
			context.route_name = route_name;
			context.group_name = current_run->match.matched ? current_run->match.route->group_name
			                                                : current_run->stream_match.stream.group_name;
			context.request_id = request_id;
			context.status = res.status;
			RecordRefusal(*current_run->db, context, req,
			              current_run->match.matched ? current_run->match.path_params
			                                         : current_run->stream_match.path_params,
			              current_run->auth_result, t0);
		}
		if (live_request.Cancelled() && (res.status < 200 || res.status >= 400)) {
			SetJson(res, 503, "{\"detail\":\"Request cancelled\"}");
		}
		if (current_run
		        ? !current_run->committed && TimeIsUp(*current_run, options)
		        : std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(options.query_timeout_ms)) {
			res.headers.erase("Content-Encoding");
			SetJson(res, 504, "{\"detail\":\"Query execution deadline exceeded\"}");
		} else if (res.body.size() > static_cast<size_t>(options.max_response_bytes)) {
			res.headers.erase("Content-Encoding");
			SetJson(res, 507, "{\"detail\":\"Response exceeds configured byte limit\"}");
		}
		if (current_run && current_run->received &&
		    (current_run->committed || AnswerWillBeSent(*current_run, options))) {
			current_run->received->Commit();
		}
		AnswerConditionalRequest(req, res);
		if (current_run && current_run->match.matched && !current_run->job &&
		    current_run->match.route->response_format == "binary") {
			QuackapiServeRanges(req, res);
			own_answer = own_answer && res.status != 416;
		}
		const auto auth_result = current_run ? current_run->auth_result : nullptr;
		const bool keep = keep_refusals && res.status < 500;
		const bool replaced =
		    res.status >= 400 && !own_answer && !keep &&
		    AnswerFailure(req, res, request_id, route_name, auth_result ? auth_result->tenant_database : string());
		if (!replaced && !keep) {
			ApplyErrorFormat(req, res);
		}
		if (!request_id.empty()) {
			res.set_header("X-Request-ID", request_id);
		}
		// Other sites may read the API's answers, never the admin page's.
		if (options.admin.auth.empty() || !IsQuackapiAdminPath(req.path)) {
			ApplyCorsHeaders(req, res, route_cors);
		}
		// RFC 9110 §15.3.5/§15.3.6: 204/304 responses MUST NOT carry a body.
		// Routes with STATUS 204 serialize one anyway ("[]" / an empty Arrow
		// stream) before reaching here; drop it and the Content-Type so the
		// wire carries Content-Length: 0 instead of a body httplib then drops.
		if (res.status == 204 || res.status == 304) {
			res.body.clear();
			res.content_length_ = 0;
			res.headers.erase("Content-Type");
			res.headers.erase("Content-Length");
		}
		if (current_run && !options.replay) {
			try {
				RecordExchange(*current_run);
			} catch (...) { // NOLINT: the client gets its answer, recorded or not
			}
		}
		MaybeCompressResponse(req, res);
		auto t1 = std::chrono::steady_clock::now();
		double latency_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
		auto record = MakeRequestRecord(req, res, request_id.empty() ? string("-") : request_id, route_name, route_path,
		                                latency_ms, received_at_micros, rows_out, trace_id, span_id, parent_span_id,
		                                sampled, options);
		if (current_run && current_run->received) {
			record.bytes_in = NumericCast<int64_t>(current_run->received->Bytes());
		}
		record.stages = stages.Stop(t1);
		record.execution_path = execution_path;
		if (options.server_timing) {
			answer_timing.sql_ms =
			    record.stages[QuackapiStage::EXECUTE] < 0
			        ? -1
			        : record.stages[QuackapiStage::EXECUTE] + std::max(record.stages[QuackapiStage::PREPARE], 0.0);
		}
		EmitAccessLog(std::move(record));
	};

	auto db = db_ptr.lock();
	if (!db) {
		SetJson(res, 503, "{\"detail\":\"database shutting down\"}");
		finish();
		return;
	}
	// Honor inbound X-Request-ID when usable; else mint uuidv7 (always set header).
	// Lookup is case-insensitive (httplib Headers). Strip controls + cap 128.
	{
		auto client_rid = SanitizeClientRequestId(req.get_header_value("X-Request-ID"));
		if (!client_rid.empty()) {
			request_id = std::move(client_rid);
		} else {
			request_id = NextRequestId(*db);
		}
	}
	live_request.Identify(request_id, req.method, req.path, req.remote_addr);

	auto finish_step = [](void *step) {
		(*static_cast<decltype(finish) *>(step))();
	};
	QuackapiRequestRun run {req,
	                        res,
	                        live_request,
	                        t0,
	                        received_at_micros,
	                        request_id,
	                        route_name,
	                        route_path,
	                        route_cors,
	                        trace_id,
	                        span_id,
	                        parent_span_id,
	                        sampled,
	                        stages,
	                        execution_path,
	                        rows_out,
	                        after_middleware,
	                        own_answer,
	                        finish_step,
	                        &finish,
	                        db};
	// Each stage answers the request and returns true, or leaves it to the next one.
	current_run = &run;
	if (ServeBuiltInRoute(run)) {
		return;
	}
	const bool is_job = MatchJob(run);
	if (!is_job && MatchRoute(run)) {
		return;
	}
	if (options.replay && (is_job || !run.match.matched || !options.replay->may_run(*run.match.route))) {
		options.replay->refused = true;
		return;
	}
	if (!is_job && ServeStream(run)) {
		return;
	}
	ServeRoute(run);
}

bool QuackapiHttpServer::WatchesClient(const quackapi_httplib::Request &req) const {
	// quackapi_request() has no socket, and httplib's default callback would report a closed one.
	return options.cancel_on_disconnect && quackapi_tls_sock != INVALID_SOCKET && req.remote_port >= 0;
}

bool QuackapiHttpServer::AnswersCors(const string &route_cors) const {
	auto &origins = Origins(route_cors);
	return !origins.empty() && !StringUtil::CIEquals(origins, "none");
}

bool QuackapiHttpServer::LetIntoMount(DatabaseInstance &db, const QuackapiMount &mount,
                                      const quackapi_httplib::Request &req, quackapi_httplib::Response &res,
                                      QuackapiAuthResult &auth, unique_ptr<QuackapiAuth> &checked) const {
	auth = Authenticate(db, mount.require_auth, req, CollectHeaders(req), mount.cors, mount.auth_optional);
	if (!QuackapiAuthorize(auth, mount.require_scope, mount.name)) {
		SetAuthError(res, auth);
		return false;
	}
	if (mount.headers_missing) {
		SetJson(res, 503, "{\"detail\":\"The headers for the server behind this path were not saved\"}");
		return false;
	}
	if (!mount.forward_credential && !mount.require_auth.empty()) {
		checked = make_uniq<QuackapiAuth>();
		if (!QuackapiState::Get(db).GetAuth(mount.require_auth, *checked)) {
			checked.reset();
		}
	}
	return true;
}

void QuackapiHttpServer::WatchMountHealth() {
	std::lock_guard<std::mutex> guard(mount_health_mutex);
	if (mount_health || !is_running.load()) {
		return;
	}
	try {
		mount_health = make_uniq<QuackapiMountHealth>(db_ptr);
	} catch (std::system_error &) {
		// No thread to spare. The next request tries again, and until then failed requests tell which targets are down.
	}
}

static void SetMountUnanswered(quackapi_httplib::Response &res, const QuackapiForwarder &forwarder) {
	SetJson(res, forwarder.timed_out ? 504 : 502,
	        forwarder.timed_out ? "{\"detail\":\"The server behind this path took too long\"}"
	                            : "{\"detail\":\"The server behind this path did not answer\"}");
}

bool QuackapiHttpServer::ServeMountSocket(DatabaseInstance &db, const QuackapiMount &mount,
                                          QuackapiPendingWebSocket &pending, const quackapi_httplib::Request &req,
                                          quackapi_httplib::Response &res, bool &let_in) {
	static constexpr size_t LONGEST_REFUSAL = 1024 * 1024;
	QuackapiHandlingScope live_request(live);
	live_request.Identify(pending.request_id, "WS", req.path, req.remote_addr);
	live_request.Matched(mount.name, mount.path);
	auto &access = pending.access;
	auto &state = QuackapiState::Get(db);
	// Without CORS here, the server behind decides about other sites. It gets the Origin.
	if (AnswersCors(mount.cors) && !OriginAllowed(req, mount.cors)) {
		SetJson(res, 403, "{\"detail\":\"Origin not allowed\"}");
		return false;
	}
	// Before the credentials are checked: a scheme that changes meanwhile ends the session.
	access.auth_version = state.AuthVersion(mount.require_auth);
	unique_ptr<QuackapiAuth> checked;
	if (!LetIntoMount(db, mount, req, res, access.auth, checked)) {
		return false;
	}
	if (open_streams.fetch_add(1) >= stream_limit) {
		open_streams.fetch_sub(1);
		SetJson(res, 503, "{\"detail\":\"Too many open WebSocket sessions\"}");
		return false;
	}
	pending.session_count = &open_streams;
	let_in = true;
	live_request.Polling();
	auto stopped = [&]() {
		return live_request.Cancelled() || (WatchesClient(req) && req.is_connection_closed());
	};
	QuackapiForwarder forwarder(mount, req, access.auth, checked.get(), pending.request_id, options.query_timeout_ms,
	                            stopped);
	auto answer = forwarder.Send();
	if (!answer) {
		SetMountUnanswered(res, forwarder);
		return false;
	}
	res.status = answer->status;
	if (answer->status != 101) {
		string body;
		auto read = QuackapiForwardedAnswer::Read::DATA;
		const auto by = std::chrono::steady_clock::now() + std::chrono::milliseconds(options.query_timeout_ms);
		while (read != QuackapiForwardedAnswer::Read::DONE && read != QuackapiForwardedAnswer::Read::FAILED &&
		       body.size() <= LONGEST_REFUSAL && !stopped() && std::chrono::steady_clock::now() < by) {
			read = answer->Next(body);
		}
		if (read != QuackapiForwardedAnswer::Read::DONE) {
			SetJson(res, 502, "{\"detail\":\"The server behind this path broke off its answer\"}");
			return false;
		}
		for (auto &header : answer->headers) {
			res.headers.emplace(header.first, header.second);
		}
		res.set_content(std::move(body), answer->content_type);
		return false;
	}

	string head = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n";
	for (auto &header : answer->headers) {
		head += header.first + ": " + header.second + "\r\n";
	}
	head += "X-Request-ID: " + pending.request_id + "\r\n\r\n";
	StartStreaming(live_request);
#ifdef QUACKAPI_EVENT_CONNECTIONS
	QuackapiConnectionPool::CurrentRequestReceives(true);
#endif
	// The session can go on for hours, and has to notice what changes meanwhile.
	QuackapiRequestDefinitions::Current()->End();
	auto next_look = std::chrono::steady_clock::now();
	auto changed = [&]() {
		if (state.AuthVersion(mount.require_auth) != access.auth_version) {
			return true;
		}
		if (std::chrono::steady_clock::now() < next_look) {
			return false;
		}
		next_look = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		QuackapiMount now;
		return !state.FindMount(req.path, now) || now.name != mount.name || now.target != mount.target ||
		       now.require_auth != mount.require_auth || now.auth_optional != mount.auth_optional ||
		       now.require_scope != mount.require_scope;
	};
	idx_t sent = 0;
	if (quackapi_httplib::detail::write_data(*quackapi_tls_stream, head.data(), head.size())) {
		sent = answer->Relay(
		    *quackapi_tls_stream,
		    options.write_timeout_sec > 0 ? options.write_timeout_sec : QUACKAPI_DEFAULT_IO_TIMEOUT_SEC,
		    [&]() { return is_running.load() && !live_request.Cancelled() && !access.Expired() && !changed(); });
	}
	quackapi_httplib::Response completed;
	completed.status = 101;
	completed.set_header("Content-Length", std::to_string(sent));
	const auto latency_ms =
	    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pending.started).count();
	EmitAccessLog(MakeRequestRecord(req, completed, pending.request_id, mount.name, mount.path, latency_ms,
	                                pending.received_at_micros, -1, pending.trace_id, pending.span_id,
	                                pending.parent_span_id, pending.sampled, options));
	return true;
}

//! Has the server behind a mount answer. A short answer is read whole; a long or endless one passes through.
void QuackapiHttpServer::ServeMount(QuackapiRequestRun &run, const QuackapiMount &mount) {
	static constexpr idx_t SHORT_ANSWER = 1024 * 1024;
	auto &req = run.req;
	auto &res = run.res;
	run.route_name = mount.name;
	run.route_path = mount.path;
	run.live_request.Matched(mount.name, mount.path);
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};
	const bool own_cors = AnswersCors(mount.cors);
	if (own_cors && req.method == "OPTIONS" && req.has_header("Access-Control-Request-Method")) {
		// Which methods exist there is not known here.
		res.status = 204;
		res.set_header("Allow", "GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS");
		finish();
		return;
	}
	QuackapiAuthResult auth;
	unique_ptr<QuackapiAuth> checked;
	run.auth_result = &auth;
	if (!LetIntoMount(*run.db, mount, req, res, auth, checked)) {
		finish();
		return;
	}
	run.let_in = true;
	if (!mount.health.empty()) {
		WatchMountHealth(); // for a mount that is newer than the server
	}
	run.live_request.Polling();
	auto stopped = [&]() {
		return run.live_request.Cancelled() || (WatchesClient(req) && req.is_connection_closed());
	};
	QuackapiForwarder forwarder(mount, req, auth, checked.get(), run.request_id, options.query_timeout_ms, stopped);
	shared_ptr<QuackapiForwardedAnswer> answer(forwarder.Send().release());
	bool no_body = false, read_whole = false;
	string body;
	auto read = QuackapiForwardedAnswer::Read::DATA;
	while (answer) {
		no_body = req.method == "HEAD" || answer->status == 204 || answer->status == 304;
		read_whole = no_body || !server || (answer->length.IsValid() && answer->length.GetIndex() <= SHORT_ANSWER);
		if (!read_whole) {
			break;
		}
		body.clear();
		read = no_body ? QuackapiForwardedAnswer::Read::DONE : QuackapiForwardedAnswer::Read::DATA;
		while (read == QuackapiForwardedAnswer::Read::DATA || read == QuackapiForwardedAnswer::Read::WAITING) {
			const bool late =
			    std::chrono::steady_clock::now() - run.t0 >= std::chrono::milliseconds(options.query_timeout_ms);
			if (late || run.live_request.Cancelled() || (server && !is_running.load()) ||
			    body.size() > static_cast<size_t>(options.max_response_bytes)) {
				break; // finish() says why
			}
			read = answer->Next(body);
		}
		// Nothing has gone to the client yet, so another target may still answer.
		shared_ptr<QuackapiForwardedAnswer> next(
		    read == QuackapiForwardedAnswer::Read::FAILED ? forwarder.Send().release() : nullptr);
		if (!next) {
			break;
		}
		answer = std::move(next);
	}
	if (!answer) {
		SetMountUnanswered(res, forwarder);
		finish();
		return;
	}
	run.own_answer = true;
	res.status = answer->status;
	for (auto &header : answer->headers) {
		if (!own_cors || !StringUtil::StartsWith(StringUtil::Lower(header.first), "access-control-")) {
			res.headers.emplace(header.first, header.second);
		}
	}
	if (read_whole) {
		if (read == QuackapiForwardedAnswer::Read::FAILED) {
			res.headers.clear();
			SetJson(res, 502, "{\"detail\":\"The server behind this path broke off its answer\"}");
		} else if (!answer->content_type.empty()) {
			res.set_content(std::move(body), answer->content_type);
		} else {
			res.body = std::move(body);
		}
		finish();
		return;
	}

	if (open_streams.fetch_add(1) >= stream_limit) {
		open_streams.fetch_sub(1);
		res.headers.clear();
		SetJson(res, 503, "{\"detail\":\"Too many open streams\"}");
		finish();
		return;
	}
	// Leaves with the last copy of the content provider.
	shared_ptr<void> place(nullptr, [this](void *) { open_streams.fetch_sub(1); });
	ApplyCorsHeaders(req, res, mount.cors);
	res.set_header("X-Request-ID", run.request_id);
	StartStreaming(run.live_request);
	auto sent_bytes = make_shared_ptr<idx_t>(0);
	auto send = [this, answer, sent_bytes, place](quackapi_httplib::DataSink &sink) {
		string text;
		// Returning false drops the connection, so that a client can tell a broken answer from a complete one.
		if (!is_running.load() || QuackapiServingScope::Cancelled() || !sink.is_writable()) {
			return false;
		}
		const auto read = answer->Next(text);
		if (read == QuackapiForwardedAnswer::Read::FAILED || (!text.empty() && !sink.write(text.data(), text.size()))) {
			return false;
		}
		*sent_bytes += text.size();
		if (read == QuackapiForwardedAnswer::Read::DONE) {
			sink.done();
		}
		return true;
	};
	const auto status = res.status;
	auto log = [this, sent_bytes, status, req = req, t0 = run.t0, received_at_micros = run.received_at_micros,
	            request_id = run.request_id, mount, trace_id = run.trace_id, span_id = run.span_id,
	            parent_span_id = run.parent_span_id, sampled = run.sampled](bool) {
		quackapi_httplib::Response completed;
		completed.status = status;
		completed.set_header("Content-Length", std::to_string(*sent_bytes));
		auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		EmitAccessLog(MakeRequestRecord(req, completed, request_id, mount.name, mount.path, elapsed, received_at_micros,
		                                -1, trace_id, span_id, parent_span_id, sampled, options));
	};
	if (answer->length.IsValid()) {
		res.set_content_provider(
		    answer->length.GetIndex(), answer->content_type,
		    [send](size_t, size_t, quackapi_httplib::DataSink &sink) mutable { return send(sink); }, log);
	} else {
		res.set_chunked_content_provider(
		    answer->content_type, [send](size_t, quackapi_httplib::DataSink &sink) mutable { return send(sink); }, log);
	}
}

//! /graphql and the paths of CREATE GRAPHQL ROUTE. True when it answered.
bool QuackapiHttpServer::ServeGraphql(QuackapiRequestRun &run) {
	auto &req = run.req;
	auto &res = run.res;
	auto &db = run.db;
	QuackapiGraphqlRoute endpoint;
	GraphqlResource resource;
	if (!GraphqlFindEndpoint(*db, req.path, endpoint, resource)) {
		return false;
	}
	const bool is_read = req.method == "GET" || req.method == "HEAD";
	const bool is_endpoint = resource == GraphqlResource::ENDPOINT;
	const bool wants_page = is_endpoint && is_read && options.docs && !req.has_param("query") &&
	                        StringUtil::Contains(req.get_header_value("Accept"), "text/html");
	const bool runs = is_endpoint ? req.method == "POST" || (req.method == "GET" && req.has_param("query")) : is_read;
	const char *allow = is_endpoint ? "GET, POST" : "GET, HEAD";
	const bool preflight = req.method == "OPTIONS" && !cors_origins.empty();
	const bool is_built_in = endpoint.path == "/graphql";
	if (!runs && !wants_page && !is_built_in) {
		// Another method on the path of a CREATE GRAPHQL ROUTE can be a route of its own.
		return false;
	}
	run.route_name = endpoint.name + (is_endpoint ? "" : ".schema");
	run.route_path = is_endpoint || !is_built_in ? endpoint.path + (is_endpoint ? "" : "/schema") : "/graphql/schema";
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
		return true;
	};
	if (wants_page) {
		// The page holds nothing about the API. It asks for the schema itself, with the headers entered there.
		res.status = 200;
		res.set_content(GraphqlPageHtml(), "text/html; charset=utf-8");
		return finish();
	}
	if (!runs) {
		res.set_header("Allow", string(allow) + (preflight ? ", OPTIONS" : ""));
		if (preflight) {
			res.status = 204;
			res.body.clear();
		} else {
			SetJson(res, 405, "{\"detail\":\"Method Not Allowed\"}");
		}
		return finish();
	}
	auto headers = CollectHeaders(req);
	GraphqlHttpRequest request;
	if (!endpoint.require_auth.empty()) {
		auto auth_result = Authenticate(*db, endpoint.require_auth, req, headers);
		if (!QuackapiAuthorize(auth_result, endpoint.require_scope, run.route_name)) {
			SetAuthError(res, auth_result);
			return finish();
		}
		request.authenticated = true;
		request.claims = std::move(auth_result.claims);
		request.tenant_database = std::move(auth_result.tenant_database);
	}
	const auto media = ContentTypeMedia(headers);
	if (req.method == "POST" && (media.empty() ? req.has_header("Origin") : !IsJsonMediaType(media))) {
		// Also what keeps a page on another site from sending a mutation: a browser asks first before it sends JSON,
		// but not before it sends a body without a type. It always says where that comes from.
		SetJson(res, 415, "{\"detail\":\"Send GraphQL requests as application/json\"}");
		return finish();
	}
	request.method = req.method;
	request.accept = req.get_header_value("Accept");
	request.body = req.body;
	request.parameters.assign(req.params.begin(), req.params.end());
	request.query_timeout_ms = options.query_timeout_ms;
	request.max_response_bytes = options.max_response_bytes;
	request.hide_errors = options.edge.hide_errors;
	request.nesting = options.nesting;
	request.querying = [&](QuackapiQueryDeadline &deadline) {
		run.live_request.Querying(deadline);
		if (WatchesClient(req)) {
			deadline.WatchDisconnect(req.is_connection_closed);
		}
	};
	auto routes = RouteCaller(*db, true);
	request.call_route = [&](const QuackapiRouteCall &route, duckdb_yyjson::yyjson_val *arguments) {
		quackapi_httplib::Response answer;
		GraphqlRouteAnswer result;
		if (routes.Call(route, arguments, req, answer, result.error)) {
			result.status = answer.status;
			result.body = std::move(answer.body);
			// A route that signs someone in does so for whoever called it.
			for (auto cookies = answer.headers.equal_range("Set-Cookie"); cookies.first != cookies.second;
			     ++cookies.first) {
				res.headers.emplace("Set-Cookie", cookies.first->second);
			}
		}
		return result;
	};
	try {
		auto response = GraphqlServe(*db, endpoint, resource, request);
		res.status = response.status;
		res.set_content(std::move(response.body), response.content_type);
		if (response.status == 405) {
			res.set_header("Allow", "POST");
		}
	} catch (std::exception &ex) {
		SetInternalError(options, res, ErrorData(ex).Message());
	}
	return finish();
}

//! True when the request asks for the job of an ASYNC route or cancels it, which then goes through ServeRoute.
bool QuackapiHttpServer::MatchJob(QuackapiRequestRun &run) {
	string id;
	const bool cancels = run.req.method == "DELETE";
	if ((!cancels && run.req.method != "GET" && run.req.method != "HEAD") ||
	    !QuackapiParseJobPath(run.req.path, id, run.job_result_only) || (cancels && run.job_result_only)) {
		return false;
	}
	auto job = make_uniq<QuackapiAsyncJobStatus>();
	try {
		Connection con(*run.db);
		if (!QuackapiFindAsyncJob(con, id, *job)) {
			return false;
		}
	} catch (std::exception &) {
		// No ASYNC route was ever created here.
		return false;
	}
	run.state = &QuackapiState::Get(*run.db);
	run.routes = run.state->LiveRoutes();
	run.streams = run.state->LiveStreams();
	run.match.matched = true;
	auto &route = run.match.OwnRoute();
	route.name = job->route;
	route.method = cancels ? "DELETE" : "GET";
	route.pattern = run.job_result_only ? "/jobs/:id/result" : "/jobs/:id";
	route.handler_sql = "SELECT 1";
	route.require_auth = job->auth_scheme;
	for (auto &live_route : *run.routes) {
		if (live_route.name == job->route) {
			// For the group's middleware.
			route.group_name = live_route.group_name;
			route.require_scope = live_route.require_scope;
			route.auth_optional = live_route.auth_optional;
			route.cors = live_route.cors;
			run.route_cors = live_route.cors;
		}
	}
	run.job = std::move(job);
	return true;
}

//! Health, GraphQL and documentation routes, which need no registered route. True when it answered.
bool QuackapiHttpServer::ServeBuiltInRoute(QuackapiRequestRun &run) {
	auto &req = run.req;
	auto &res = run.res;
	auto &db = run.db;
	auto &route_name = run.route_name;
	auto &route_path = run.route_path;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};

	if (!options.admin.auth.empty() && IsQuackapiAdminPath(req.path)) {
		route_name = "admin page";
		route_path = "/quackapi/admin";
		AnswerQuackapiAdmin(*db, options.admin, req, res);
		finish();
		return true;
	}

	// Built-in health routes (also registered in quackapi_routes() for listing).
	// Liveness: process accepting HTTP. Readiness: DB handle + version + uptime.
	// Exact-path only: the trailing-slash form falls through to normal route
	// matching below, which 307-redirects to the registered "/health"/"/healthz"
	// route (Starlette redirect_slashes policy — see trailing_slash.test.sh).
	// An app's own GET route at the same path wins.
	if (AnswersHealth(req)) {
		if (req.path == "/health") {
			route_name = "health";
			route_path = "/health";
			// Object body (not row-array) — standard k8s/load-balancer shape.
			// A supervisor that asks here restarts the process, and then DuckDB opens the database again.
			if (ValidChecker::IsInvalidated(*db)) {
				SetJson(res, 503, "{\"status\":\"failed\",\"detail\":\"the database has to be opened again\"}");
			} else {
				SetJson(res, 200, "{\"status\":\"ok\"}");
			}
			finish();
			return true;
		}
		if (req.path == "/healthz") {
			route_name = "healthz";
			route_path = "/healthz";
			// Readiness: verify the DB handle can run a trivial query.
			string version = "unknown";
			bool ready = false;
			try {
				Connection con(*db);
				auto resq = con.Query("SELECT version()");
				if (!resq->HasError()) {
					auto chunk = resq->Fetch();
					if (chunk && chunk->size() > 0 && !chunk->GetValue(0, 0).IsNull()) {
						version = chunk->GetValue(0, 0).ToString();
						ready = true;
					}
				}
			} catch (...) {
				ready = false;
			}
			auto uptime_sec =
			    std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started_at).count();
			auto telemetry_status = SnapshotTelemetryStatus();
			auto access_log_overflow_count = AccessLogOverflowCount();
			if (ready) {
				// Surface active outbound HTTP client + reason so operators /
				// readiness probes can confirm batteries applied. auto fallback
				// is never silent: reason=curl_httpfs_unavailable when httplib.
				const string http_client =
				    options.http_client_active.empty() ? string("httplib") : options.http_client_active;
				SetJson(
				    res, 200,
				    StringUtil::Format(
				        "{\"status\":\"ok\",\"version\":\"%s\",\"uptime_sec\":%lld,"
				        "\"request_id_source\":\"%s\",\"http_client\":\"%s\","
				        "\"http_client_reason\":\"%s\",\"access_log_overflow_count\":%llu,"
				        "\"telemetry\":%s}",
				        QuackapiJsonEscape(version), (long long)uptime_sec,
				        QuackapiJsonEscape(options.request_id_source.empty() ? "uuidv7" : options.request_id_source),
				        QuackapiJsonEscape(http_client), QuackapiJsonEscape(options.http_client_reason),
				        (unsigned long long)access_log_overflow_count, TelemetryHealthJson(telemetry_status)));
			} else {
				SetJson(res, 503, "{\"status\":\"not_ready\",\"detail\":\"database handle check failed\"}");
			}
			finish();
			return true;
		}
	}

	if (ServeGraphql(run)) {
		return true;
	}

	// Built-in docs routes (always present while serving; not in quackapi_routes()).
	// FastAPI parity: GET /openapi.json + GET /docs (+ optional /redoc).
	if (options.docs && (req.method == "GET" || req.method == "HEAD")) {
		auto &info = options.api_info;
		if (IsPagePath(req.path, info.openapi_url)) {
			route_name = "openapi";
			route_path = info.openapi_url;
			try {
				// Relative to the page's own address, which behind a proxy is not this server's.
				auto doc = QuackapiOpenApiDocument(*db, options.api_info);
				SetJson(res, 200, doc);
			} catch (std::exception &ex) {
				SetInternalError(options, res, ErrorData(ex).Message());
			} catch (...) {
				SetInternalError(options, res, "openapi generation failed");
			}
			// httplib skips writing the body for HEAD while preserving Content-Length.
			finish();
			return true;
		}
		if (IsPagePath(req.path, info.docs_url)) {
			route_name = "docs";
			route_path = info.docs_url;
			res.status = 200;
			res.set_content(OpenApiDocsHtml(info), "text/html; charset=utf-8");
			finish();
			return true;
		}
		if (IsPagePath(req.path, info.redoc_url)) {
			route_name = "redoc";
			route_path = info.redoc_url;
			res.status = 200;
			res.set_content(OpenApiRedocHtml(info), "text/html; charset=utf-8");
			finish();
			return true;
		}
	}

	// Built-in OPTIONS for docs paths: 204 preflight only when CORS is on;
	// otherwise 405 like FastAPI without CORSMiddleware.
	if (options.docs && req.method == "OPTIONS" && IsDocsPath(req.path, options.api_info)) {
		if (cors_origins.empty()) {
			res.set_header("Allow", "GET, HEAD");
			SetJson(res, 405, "{\"detail\":\"Method Not Allowed\"}");
		} else {
			res.status = 204;
			res.set_header("Allow", "GET, HEAD, OPTIONS");
			res.body.clear();
		}
		finish();
		return true;
	}

	return false;
}

//! The CORS list of the route that a preflight asks about: the one its announced method will reach.
static string PreflightCors(const vector<QuackapiRoute> &routes, const vector<QuackapiStream> &streams,
                            const quackapi_httplib::Request &req) {
	auto method = StringUtil::Upper(req.get_header_value("Access-Control-Request-Method"));
	if (method.empty()) {
		method = "GET";
	}
	vector<std::pair<string, string>> captures;
	auto route = FindMostSpecific(routes, method, req.path, captures);
	auto stream = FindMostSpecific(streams, method, req.path, captures);
	if (!route && !stream && method == "HEAD") {
		route = FindMostSpecific(routes, "GET", req.path, captures);
		stream = FindMostSpecific(streams, "GET", req.path, captures);
	}
	if (stream && (!route || IsMoreSpecific(stream->pattern, route->pattern))) {
		return stream->cors;
	}
	return route ? route->cors : string();
}

//! Finds the route or stream for the request, and answers what needs no handler: a body over the limit,
//! OPTIONS, a WebSocket path, 404 and 405. True when it answered.
bool QuackapiHttpServer::MatchRoute(QuackapiRequestRun &run) {
	auto &req = run.req;
	auto &res = run.res;
	auto &db = run.db;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};

	// Find a route: method + pattern. Collect methods for Allow on 405.
	// HEAD automatically matches GET when no explicit HEAD route exists.
	// Streams (CREATE STREAM) are matched the same way; ordinary routes win
	// when both register the same path+method.
	auto &match = run.match;
	auto &stream_match = run.stream_match;
	bool path_matched_other_method = false;
	vector<string> methods_for_path;
	auto &qa_state = QuackapiState::Get(*db);
	// Live shared views — no per-request deep copy of the full registry.
	auto routes = qa_state.LiveRoutes();
	auto streams = qa_state.LiveStreams();
	run.state = &qa_state;
	run.routes = routes;
	run.streams = streams;
	const QuackapiRoute *best = nullptr;
	for (auto &route : *routes) {
		vector<std::pair<string, string>> captures;
		if (MatchPattern(route.pattern, req.path, captures)) {
			if (!MethodListContains(methods_for_path, route.method)) {
				// Collect unique methods (order: first seen).
				methods_for_path.push_back(route.method);
			}
			if (route.method != req.method) {
				path_matched_other_method = true;
			} else if (!best || !IsMoreSpecific(best->pattern, route.pattern)) {
				best = &route;
				match.path_params = std::move(captures);
			}
		}
	}
	// WS streams answer only upgrade requests (RejectWebSocket / HandleWebSocket).
	bool websocket_path = false;
	for (auto &stream : *streams) {
		vector<std::pair<string, string>> captures;
		if (stream.transport == QuackapiStreamTransport::WS) {
			websocket_path = websocket_path || MatchPattern(stream.pattern, req.path, captures);
			continue;
		}
		if (MatchPattern(stream.pattern, req.path, captures)) {
			if (!MethodListContains(methods_for_path, stream.method)) {
				methods_for_path.push_back(stream.method);
			}
			if (stream.method != req.method) {
				path_matched_other_method = true;
			} else if ((!best || IsMoreSpecific(stream.pattern, best->pattern)) &&
			           (!stream_match.matched || IsMoreSpecific(stream.pattern, stream_match.stream.pattern))) {
				// An ordinary route on the same path wins.
				stream_match.matched = true;
				stream_match.stream = stream;
				stream_match.path_params = std::move(captures);
			}
		}
	}
	if (best && !stream_match.matched) {
		match.matched = true;
		match.route = best;
	}
	path_matched_other_method = path_matched_other_method && !match.matched && !stream_match.matched;
	// Auto-HEAD: if HEAD and no explicit HEAD route, reuse what answers GET.
	if (!match.matched && !stream_match.matched && req.method == "HEAD") {
		auto route = FindMostSpecific(*routes, "GET", req.path, match.path_params);
		auto stream = FindMostSpecific(*streams, "GET", req.path, stream_match.path_params);
		if (stream && (!route || IsMoreSpecific(stream->pattern, route->pattern))) {
			stream_match.matched = true;
			stream_match.stream = *stream;
		} else if (route) {
			match.matched = true;
			match.route = route;
		}
	}
	if (!match.matched && !stream_match.matched && !websocket_path) {
		run.statics = qa_state.LiveStatics();
		for (auto &folder : *run.statics) {
			if (folder.Covers(req.path)) {
				run.static_folder = &folder;
				break;
			}
		}
		if (!run.static_folder && !static_root.directory.empty()) {
			run.static_folder = &static_root;
		}
	}
	QuackapiMount mount;
	// A path with routes for other methods goes there too, so that they can move over one by one. The preflight of
	// such a path is answered here.
	bool mounted = !match.matched && !stream_match.matched && (req.method != "OPTIONS" || methods_for_path.empty()) &&
	               qa_state.FindMount(req.path, mount);
	if (mounted && run.static_folder) {
		// The longer path wins. On the same one, a folder has the files that exist and the mount the rest.
		const auto &folder = *run.static_folder;
		if ((req.method == "GET" || req.method == "HEAD") &&
		    (folder.prefix.size() > mount.path.size() ||
		     (folder.prefix.size() == mount.path.size() && QuackapiStaticHasFile(folder, req.path)))) {
			mounted = false;
		} else {
			run.static_folder = nullptr;
		}
	}
	if (mounted) {
		run.route_cors = mount.cors;
	} else if (match.matched) {
		run.route_cors = match.route->cors;
	} else if (stream_match.matched) {
		run.route_cors = stream_match.stream.cors;
	} else if (req.method == "OPTIONS") {
		run.route_cors = PreflightCors(*routes, *streams, req);
	}
	if (!mounted && !match.matched && !stream_match.matched && run.static_folder && run.route_cors.empty()) {
		run.route_cors = run.static_folder->cors;
	}
	// Synthetic quackapi_request calls arrive with an already-buffered body, so
	// httplib's header-phase limit cannot apply. Keep their behavior aligned with
	// TCP requests before OPTIONS/404 handling, auth, middleware, or SQL work.
	const auto effective_body_limit = static_cast<size_t>(
	    RouteBodyLimit(match.matched ? match.route : nullptr, options,
	                   match.matched && GoesToDisk(*match.route, ContentTypeMedia(CollectHeaders(req)))));
	if (req.body.size() > effective_body_limit) {
		SetJson(res, 413, BodyTooLarge(effective_body_limit));
		finish();
		return true;
	}

	if (mounted) {
		ServeMount(run, mount);
		return true;
	}

	// A folder at the root covers every path, also those that were never meant for it.
	const bool folder_path = run.static_folder && run.static_folder->prefix != "/";
	// OPTIONS: FastAPI without CORSMiddleware returns 405 for unregistered
	// OPTIONS on an otherwise-valid path. With CORS configured we answer
	// preflight with 204 + Allow (+ Access-Control-* via finish()).
	if (req.method == "OPTIONS") {
		if (folder_path && methods_for_path.empty()) {
			methods_for_path.push_back("GET");
		}
		if (!methods_for_path.empty() || path_matched_other_method) {
			if (MethodListContains(methods_for_path, "GET") && !MethodListContains(methods_for_path, "HEAD")) {
				methods_for_path.push_back("HEAD");
			}
			if (!AnswersCors(run.route_cors)) {
				// Match Starlette/FastAPI default: OPTIONS is not allowed.
				res.set_header("Allow", StringUtil::Join(methods_for_path, ", "));
				SetJson(res, 405, "{\"detail\":\"Method Not Allowed\"}");
				finish();
				return true;
			}
			if (!MethodListContains(methods_for_path, "OPTIONS")) {
				methods_for_path.push_back("OPTIONS");
			}
			string allow = StringUtil::Join(methods_for_path, ", ");
			res.status = 204;
			res.set_header("Allow", allow);
			res.body.clear();
			finish();
			return true;
		}
		// Unknown path: 404 (no route to preflight).
		SetJson(res, 404, "{\"detail\":\"Not Found\"}");
		finish();
		return true;
	}

	if (!match.matched && !stream_match.matched && websocket_path) {
		res.set_header("Upgrade", "websocket");
		// For a client that did ask, but for another version (RFC 6455, 4.4).
		res.set_header("Sec-WebSocket-Version", "13");
		SetJson(res, 426, "{\"detail\":\"Upgrade Required: this path is a WebSocket stream, and takes version 13\"}");
		finish();
		return true;
	}

	if (!match.matched && !stream_match.matched) {
		// Starlette redirect_slashes: if the alternate trailing-slash form would
		// match a registered route or stream, 307 to that path (preserve query).
		// Built-in docs paths already accept both forms above.
		if (!path_matched_other_method && methods_for_path.empty() && req.path != "/") {
			string alt_path;
			if (HasTrailingSlash(req.path)) {
				alt_path = StripTrailingSlash(req.path);
			} else {
				alt_path = req.path + "/";
			}
			bool alt_matches = false;
			// Between a folder /contact/ and a route POST /contact, a redirect would go back and forth.
			const bool may_be_file = run.static_folder && (req.method == "GET" || req.method == "HEAD");
			for (auto &route : *routes) {
				vector<std::pair<string, string>> captures;
				if ((may_be_file && route.method != "GET" && route.method != "HEAD") ||
				    !MatchPattern(route.pattern, alt_path, captures)) {
					continue;
				}
				// Any method registration is enough to redirect (Starlette).
				alt_matches = true;
				break;
			}
			if (!alt_matches) {
				for (auto &stream : *streams) {
					vector<std::pair<string, string>> captures;
					if (MatchPattern(stream.pattern, alt_path, captures)) {
						alt_matches = true;
						break;
					}
				}
			}
			if (alt_matches) {
				string location = EncodeLocationPath(alt_path);
				string qs = BuildQueryString(req);
				if (!qs.empty()) {
					location += "?" + qs;
				}
				res.status = 307;
				res.set_header("Location", location);
				res.body.clear();
				finish();
				return true;
			}
		}
		// Routes win, and then files: also over a route for another method on the same path.
		if (run.static_folder && (req.method == "GET" || req.method == "HEAD")) {
			auto &folder = *run.static_folder;
			match.matched = true;
			auto &route = match.OwnRoute();
			route.name = folder.name;
			route.method = "GET";
			route.pattern = (folder.prefix == "/" ? "" : folder.prefix) + "/{path:path}";
			route.require_auth = folder.require_auth;
			route.require_scope = folder.require_scope;
			route.group_name = folder.group_name;
			// Never runs. It lets the checks before a handler treat the folder as a route.
			route.handler_sql = "SELECT 1";
			return false;
		}
		if (folder_path && methods_for_path.empty()) {
			methods_for_path.push_back("GET");
		}
		if (path_matched_other_method || !methods_for_path.empty()) {
			// Ensure HEAD is advertised when GET is registered.
			if (MethodListContains(methods_for_path, "GET") && !MethodListContains(methods_for_path, "HEAD")) {
				methods_for_path.push_back("HEAD");
			}
			// Only advertise OPTIONS when CORS is on (preflight is accepted).
			if (!cors_origins.empty() && !MethodListContains(methods_for_path, "OPTIONS")) {
				methods_for_path.push_back("OPTIONS");
			}
			res.set_header("Allow", StringUtil::Join(methods_for_path, ", "));
			SetJson(res, 405, "{\"detail\":\"Method Not Allowed\"}");
		} else {
			SetJson(res, 404, "{\"detail\":\"Not Found\"}");
		}
		finish();
		return true;
	}

	return false;
}

//! Answers a request that matched a CREATE STREAM. True when it did.
bool QuackapiHttpServer::ServeStream(QuackapiRequestRun &run) {
	auto &req = run.req;
	auto &res = run.res;
	auto &db = run.db;
	auto &request_id = run.request_id;
	auto &route_name = run.route_name;
	auto &route_path = run.route_path;
	auto &trace_id = run.trace_id;
	auto &span_id = run.span_id;
	auto &parent_span_id = run.parent_span_id;
	auto &sampled = run.sampled;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};
	const auto &t0 = run.t0;
	const auto &received_at_micros = run.received_at_micros;
	auto &match = run.match;
	auto &stream_match = run.stream_match;
	auto &after_middleware = run.after_middleware;

	// ---- CREATE STREAM (SSE) path ----
	if (!match.matched && stream_match.matched) {
		route_name = stream_match.stream.name;
		route_path = stream_match.stream.pattern;
		run.live_request.Matched(route_name, route_path);
		auto access = std::make_shared<QuackapiStreamAccess>();
		run.auth_result = &access->auth;
		try {
			auto headers = CollectHeaders(req);
			// Before the credentials are checked: a scheme that changes meanwhile ends the stream.
			access->auth_version = QuackapiState::Get(*db).AuthVersion(stream_match.stream.require_auth);
			access->auth = Authenticate(*db, stream_match.stream.require_auth, req, headers, stream_match.stream.cors,
			                            stream_match.stream.auth_optional);
			if (!QuackapiAuthorize(access->auth, stream_match.stream.require_scope, route_name)) {
				SetAuthError(res, access->auth);
				finish();
				return true;
			}
			access->authenticated = !access->auth.anonymous;
			if (!OpenStream(*db, stream_match.stream, req, stream_match.path_params, request_id, *access, res,
			                run.own_answer)) {
				finish();
				return true;
			}
			run.let_in = true;
			// Until the stream is installed, finish() ends it; afterwards its last event does.
			after_middleware = [this, db, access, &res]() {
				CloseStream(*db, *access, res.status);
				return true;
			};
			bool policy_denied = false;
			string stream_policy_error;
			const auto stream_sql =
			    RewriteHandlerWithPolicies(*db, stream_match.stream.handler_sql, access->authenticated, policy_denied,
			                               stream_policy_error, access->auth.tenant_database);
			if (policy_denied || !stream_policy_error.empty()) {
				SetJson(res, 403, "{\"detail\":\"" + QuackapiPolicyDenied(access->authenticated) + "\"}");
				finish();
				return true;
			}
			// HEAD: headers only — do not install a long-lived provider.
			if (req.method == "HEAD") {
				res.status = 200;
				res.set_header("Content-Type", "text/event-stream");
				res.set_header("Cache-Control", "no-cache");
				res.set_header("X-Accel-Buffering", "no");
				res.body.clear();
				finish();
				return true;
			}

			access->stream = stream_match.stream;
			access->sql = stream_sql;

			// Bind path + query (+ Last-Event-ID → $last_id) before installing provider.
			auto con = make_shared_ptr<Connection>(*db);
			con->context->registered_state->GetOrCreate<QuackapiHttpRequestState>("quackapi.http_request");
			QuackapiQueryDeadline initial_deadline(*con, options.query_timeout_ms);
			run.live_request.Querying(initial_deadline);
			QuackapiSetServingBudget(*con, options.query_timeout_ms, options.max_response_bytes);
			QuackapiSetNesting(*con, options.nesting);
			QuackapiEnterTenant(*con, access->auth.tenant_database);
			auto prepared = con->Prepare(stream_sql);
			if (prepared->HasError()) {
				SetInternalError(options, res, prepared->GetError());
				finish();
				return true;
			}

			auto provided = StreamProvidedParams(req, stream_match.path_params, request_id, trace_id, span_id);
			// A browser that reconnects asks for the same address as before, so the header is the newer of the two.
			string last_event_id;
			if (FindHeaderValue(headers, "Last-Event-ID", last_event_id) && !last_event_id.empty()) {
				provided["last_id"] = last_event_id;
			}

			// Optional last_id: missing → SQL NULL so WHERE id > $last_id works with COALESCE.
			identifier_map_t<BoundParameterData> named_values;
			string err_json;
			if (!BindStreamParams(*prepared, stream_match.stream.pattern, provided, {"last_id"}, access->auth.claims,
			                      named_values, err_json)) {
				SetJson(res, 422, err_json);
				finish();
				return true;
			}

			// Prove the first execute works before committing to chunked transfer.
			auto first_result = prepared->Execute(named_values);
			if (first_result->HasError()) {
				first_result->GetErrorObject().Throw();
			}

			struct SseProviderState {
				shared_ptr<Connection> con;
				string handler_sql;
				identifier_map_t<BoundParameterData> named_values;
				int64_t interval_ms = 0;
				std::chrono::steady_clock::time_point last_write = std::chrono::steady_clock::now();
				//! The id of the last event sent.
				Value last_id;
				unique_ptr<PreparedStatement> prepared;
				unique_ptr<QueryResult> result;
				bool need_execute = false;
				bool closed = false;
				int64_t query_timeout_ms = 30000;
				idx_t max_bytes = 0;
				idx_t sent_bytes = 0;
				int64_t rows_sent = 0;
				std::atomic<idx_t> *session_count = nullptr;
				~SseProviderState() {
					if (session_count)
						session_count->fetch_sub(1);
				}
			};
			auto state = make_shared_ptr<SseProviderState>();
			if (server) {
				if (open_streams.fetch_add(1) >= stream_limit) {
					open_streams.fetch_sub(1);
					SetJson(res, 503, "{\"detail\":\"Too many open streams\"}");
					finish();
					return true;
				}
				state->session_count = &open_streams;
			}
			state->con = con;
			state->handler_sql = stream_sql;
			state->query_timeout_ms = options.query_timeout_ms;
			state->max_bytes = options.max_response_bytes;
			state->named_values = std::move(named_values);
			state->interval_ms = stream_match.stream.interval_ms;
			// Carry the first execution into the provider; never execute side effects twice.
			state->prepared = std::move(prepared);
			state->result = std::move(first_result);

			res.status = 200;
			res.set_header("Cache-Control", "no-cache");
			res.set_header("X-Accel-Buffering", "no");
			// CORS before provider install — headers already on res when provider runs.
			ApplyCorsHeaders(req, res, stream_match.stream.cors);

			res.set_header("X-Request-ID", request_id);
			after_middleware = nullptr;
			StartStreaming(run.live_request);
			res.set_chunked_content_provider(
			    "text/event-stream",
			    [this, state, access](size_t /*offset*/, quackapi_httplib::DataSink &sink) -> bool {
				    if (state->closed || access->Expired() || (server && !is_running.load()) ||
				        QuackapiServingScope::Cancelled()) {
					    sink.done();
					    return true;
				    }
				    try {
					    QuackapiQueryDeadline deadline(*state->con, state->query_timeout_ms);
					    QuackapiServingScope::Querying(deadline);
					    if (state->need_execute) {
						    // Each run is a request of its own: a reload that changes a view and the policy behind it
						    // must not come between the look at one and the use of the other.
						    const QuackapiRequestDefinitions definitions(definition_gate, options.nesting.depth > 0);
						    if (access->Changed(*state->con->context->db)) {
							    sink.done();
							    return true;
						    }
						    BindLastId(state->named_values, state->last_id);
						    state->result = state->prepared->Execute(state->named_values);
						    if (state->result->HasError()) {
							    fprintf(stderr, "quackapi stream execute error: %s\n",
							            state->result->GetError().c_str());
							    state->closed = true;
							    return false;
						    }
						    state->need_execute = false;
					    }

					    auto chunk = state->result->Fetch();
					    if (!chunk || chunk->size() == 0) {
						    state->result.reset();
						    if (state->interval_ms <= 0) {
							    state->closed = true;
							    sink.done();
							    return true;
						    }
						    // Something now and then, although there is no event: proxies close a connection that is
						    // silent, and only sending shows that a client is gone when it could not say so.
						    auto break_silence = [&]() {
							    const auto now = std::chrono::steady_clock::now();
							    if (now - state->last_write < QUACKAPI_SSE_SILENCE) {
								    return true;
							    }
							    state->last_write = now;
							    return sink.write(":\n\n", 3);
						    };
						    if (!break_silence()) {
							    state->closed = true;
							    return false;
						    }
						    // Polling interval: sleep then re-run SELECT (compose cron-style).
						    // Split sleep so disconnect can surface via write fail next loop.
						    auto remaining = state->interval_ms;
						    while (remaining > 0) {
							    auto step = remaining > 100 ? 100 : remaining;
							    std::this_thread::sleep_for(std::chrono::milliseconds(step));
							    remaining -= step;
							    if (QuackapiServingScope::Cancelled()) {
								    return true; // the next call ends the stream
							    }
							    if ((server && !is_running.load()) || !sink.is_writable() || !break_silence()) {
								    state->closed = true;
								    return false;
							    }
							    if (access->Expired()) {
								    return true; // the next call ends the stream
							    }
						    }
						    state->need_execute = true;
						    return true;
					    }

					    vector<idx_t> columns(chunk->ColumnCount());
					    std::iota(columns.begin(), columns.end(), idx_t(0));
					    const auto names = QuackapiNames(state->result->GetNames());
					    const auto id_column = EventIdColumn(names);
					    QuackapiRowWriter writer(QuackapiRowFormat::EVENT, names, state->result->GetTypes(), columns);
					    writer.SetChunk(*chunk);
					    string buf;
					    for (idx_t row = 0; row < chunk->size(); row++) {
						    writer.AppendRow(row, buf);
						    buf += '\n';
						    if (id_column != names.size()) {
							    auto id = chunk->GetValue(id_column, row);
							    state->last_id = id.IsNull() ? state->last_id : id;
						    }
						    if (state->sent_bytes + buf.size() > state->max_bytes) {
							    state->closed = true;
							    return false;
						    }
					    }
					    state->sent_bytes += buf.size();
					    state->last_write = std::chrono::steady_clock::now();
					    state->rows_sent += static_cast<int64_t>(chunk->size());
					    if (!buf.empty() && !sink.write(buf.data(), buf.size())) {
						    state->closed = true;
						    return false;
					    }
					    return true;
				    } catch (std::exception &ex) {
					    fprintf(stderr, "quackapi stream provider exception: %s\n", ErrorData(ex).Message().c_str());
					    state->closed = true;
					    return false;
				    } catch (...) {
					    fprintf(stderr, "quackapi stream provider: unknown exception\n");
					    state->closed = true;
					    return false;
				    }
			    },
			    [this, state, access, req, t0, received_at_micros, request_id, route_name, route_path, trace_id,
			     span_id, parent_span_id, sampled](bool /*success*/) {
				    try {
					    if (state->con) {
						    state->con->Interrupt();
					    }
				    } catch (...) {
				    }
				    state->result.reset();
				    state->prepared.reset();
				    state->closed = true;
				    CloseStream(*state->con->context->db, *access, 200);
				    quackapi_httplib::Response completed;
				    completed.status = 200;
				    completed.set_header("Content-Length", std::to_string(state->sent_bytes));
				    auto elapsed =
				        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
				    EmitAccessLog(MakeRequestRecord(req, completed, request_id, route_name, route_path, elapsed,
				                                    received_at_micros, state->rows_sent, trace_id, span_id,
				                                    parent_span_id, sampled, options));
			    });
			// Do not call finish() again — CORS already applied; provider owns body.
			return true;
		} catch (std::exception &ex) {
			ErrorData error(ex);
			if (!SetHandlerError(options, res, error)) {
				SetInternalError(options, res, error.Message());
			}
			finish();
			return true;
		} catch (...) {
			SetInternalError(options, res, "unknown exception");
			finish();
			return true;
		}
	}

	return false;
}

//! All workers hang, and so do earlier requests of this route. A database that accepts connections and never answers
//! would otherwise take every thread, and with them the routes that don't need it. DuckDB's extensions wait for it
//! where no interrupt reaches them.
bool QuackapiHttpServer::RouteHangs(const string &route_name) {
#ifdef QUACKAPI_EVENT_CONNECTIONS
	auto http_server = static_cast<QuackapiHttplibServer *>(server.get());
	if (!http_server || !http_server->connection_pool || !http_server->connection_pool->HeldUp()) {
		return false;
	}
	return live.QueryRunsLonger(route_name, QuackapiConnectionPool::HELD_UP);
#else
	(void)route_name;
	return false;
#endif
}

//! Runs a matched route: authorization, parameters, the handler and its response.
void QuackapiHttpServer::ServeRoute(QuackapiRequestRun &run) {
	auto &req = run.req;
	auto &res = run.res;
	auto &db = run.db;
	auto &request_id = run.request_id;
	auto &route_name = run.route_name;
	auto &route_path = run.route_path;
	auto &trace_id = run.trace_id;
	auto &span_id = run.span_id;
	auto &rows_out = run.rows_out;
	auto &after_middleware = run.after_middleware;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};
	const auto &t0 = run.t0;
	auto &match = run.match;
	auto &qa_state = *run.state;
	auto &routes = run.routes;
	auto &streams = run.streams;
	if (match.route->cache) {
		run.cache_clock = qa_state.ResponseCache().Clock().Now();
	}

	// CREATE ROUTE … TIMEOUT / WITH (timeout_sec := N): for the handler's SQL see QueryTimeoutMs. This sets the
	// SocketStream select deadlines and SO_RCVTIMEO/SO_SNDTIMEO of the connection while the answer is written.
	if (match.route->timeout_sec > 0) {
		ApplyRouteIoTimeout(static_cast<time_t>(match.route->timeout_sec));
	}

	run.stages.Enter(QuackapiStage::AUTH);
	// ---- AUTH ENFORCEMENT (before prepare/execute) ----
	route_name = match.route->name;
	route_path = match.route->pattern;
	run.live_request.Matched(route_name, route_path);
	if (RouteHangs(route_name)) {
		res.set_header("Retry-After", "5");
		SetJson(res, 503, "{\"detail\":\"This route does not respond at the moment\"}");
		finish();
		return;
	}
	if (!match.route->problem.empty()) {
		SetInternalError(options, res, match.route->problem);
		finish();
		return;
	}
	// Public routes (require_auth empty) pass through unchanged.
	// REST auth uses quackapi_verify_auth; core Quack RPC keeps its own hooks.
	auto headers = CollectHeaders(req);
	QuackapiAuthResult auth_result;
	const bool rate_limited =
	    !options.replay && !options.run_as && match.route->rate_limit_n > 0 && match.route->rate_limit_per_sec > 0;
	const string limit_by = match.route->rate_limit_by.empty() ? string("ip") : match.route->rate_limit_by;
	auto within_rate_limit = [&]() {
		int retry_after = match.route->rate_limit_per_sec;
		if (qa_state.AllowRateLimit(match.route->name,
		                            RateLimitClientKey(*db, req, limit_by, *match.route, auth_result),
		                            match.route->rate_limit_n, match.route->rate_limit_per_sec, retry_after)) {
			return true;
		}
		res.set_header("Retry-After", std::to_string(retry_after));
		SetJson(res, 429, "{\"detail\":\"Rate limit exceeded\"}");
		return false;
	};
	// Checking a password is slow by design, and quick for one that is known to be right. So a guess over the limit is
	// refused before that.
	bool limit_first = false;
	if (rate_limited && limit_by == "ip") {
		QuackapiAuth scheme;
		limit_first = qa_state.GetAuth(match.route->require_auth, scheme) && scheme.kind == QuackapiAuthKind::BASIC;
	}
	if (limit_first && !within_rate_limit()) {
		finish();
		return;
	}
	if (options.replay && options.replay->recorded->signed_in) {
		// The recording has no credentials, only whom they stood for.
		auth_result = QuackapiAcceptRecordedClaims(*db, match.route->require_auth, options.replay->recorded->claims);
	} else if (options.run_as) {
		auth_result = QuackapiAcceptRecordedClaims(*db, match.route->require_auth, *options.run_as);
		auth_result.anonymous = options.run_as->empty();
	} else {
		auth_result =
		    Authenticate(*db, match.route->require_auth, req, headers, match.route->cors, match.route->auth_optional);
	}
	run.auth_result = &auth_result;
	if (rate_limited && !limit_first && !within_rate_limit()) {
		finish();
		return;
	}
	// SQL that calls a route itself needs no scope, and is not charged to a key.
	if (options.run_as ? !auth_result.ok
	                   : !QuackapiAuthorize(auth_result, match.route->require_scope, match.route->name)) {
		SetAuthError(res, auth_result);
		finish();
		return;
	}
	// auth_result.claims is ready for $claims_<k> binding below.

	// ---- ROW ACCESS + MASKING (claims-keyed policies on tables) ----
	// When the handler references a table with RAP/masking bindings, wrap
	// table refs as secure subqueries. Unauthenticated requests fail closed.
	bool authenticated = auth_result.ok && !auth_result.anonymous;
	bool deny_unauth = false;
	string policy_error;
	// A table route applies them when it writes its SQL, below.
	string handler_sql = match.route->table_api
	                         ? match.route->handler_sql
	                         : RewriteHandlerWithPolicies(*db, match.route->handler_sql, authenticated, deny_unauth,
	                                                      policy_error, auth_result.tenant_database);
	// Exec route (`AS $sql`): the bound parameter is the SQL to run. With row
	// access or masking policies bound, the handler cannot be policy-rewritten,
	// so the check above already fails closed (403) before any request SQL runs.
	string exec_param;
	const bool exec_route = QuackapiExecRouteParam(match.route->handler_sql, exec_param);
	// CREATE ROUTE refuses this too, but the scheme may have got its TENANT_CLAIM later.
	if (exec_route && !auth_result.tenant_database.empty()) {
		SetJson(res, 403, "{\"detail\":\"This route cannot keep SQL to one tenant's database\"}");
		finish();
		return;
	}
	if (deny_unauth || !policy_error.empty()) {
		SetJson(res, 403, "{\"detail\":\"" + QuackapiPolicyDenied(authenticated) + "\"}");
		finish();
		return;
	}

	const auto body_media = ContentTypeMedia(headers);
	const bool to_disk = GoesToDisk(*match.route, body_media);
	if (!match.route->table_api) {
		run.policed_sql = handler_sql;
	}
	if (to_disk || req.body_on_demand) {
		run.waited_for_body = true;
		if (!ReceiveBody(run, body_media)) {
			finish();
			return;
		}
	}
	const bool json_body = !match.route->body_blob && !match.route->body_rows && !to_disk &&
	                       (IsJsonMediaType(body_media) ||
	                        (body_media.empty() && !req.body.empty() && (req.body[0] == '{' || req.body[0] == '[')));
	if (json_body && !QuackapiIsValidUtf8(req.body)) {
		SetJson(res, 422, ValidationErrorJsonBody("JSON must be UTF-8 text", "json_invalid"));
		finish();
		return;
	}
	if (json_body && QuackapiJsonNestingExceeds(req.body, QUACKAPI_MAX_JSON_NESTING)) {
		SetJson(res, 422, ValidationErrorJsonBody(NestingMessage(), "json_invalid"));
		finish();
		return;
	}

	// The rest runs as a chain of stages. Each declares what the later ones need and calls the next, so
	// everything stays alive, and is destroyed, in the order it always was. True: the request was answered.
	QuackapiRouteRun route;
	route.headers = &headers;
	route.auth_result = &auth_result;
	route.authenticated = &authenticated;
	route.handler_sql = &handler_sql;
	route.exec_param = &exec_param;
	route.exec_route = &exec_route;
	try {
		if (StartRoute(run, route)) {
			return;
		}
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (!SetHandlerError(options, res, error)) {
			SetInternalError(options, res, error.Message());
		}
	} catch (...) {
		SetInternalError(options, res, "unknown exception");
	}
	finish();
}

bool QuackapiHttpServer::ReceiveBody(QuackapiRequestRun &run, const string &media) {
	auto &req = run.req;
	auto &res = run.res;
	auto &route = *run.match.route;
	if (!GoesToDisk(route, media)) {
		// The route was replaced while the request came in.
		SetJson(res, 503, "{\"detail\":\"The route has changed. Send the request again\"}");
		return false;
	}
	if (QuackapiAuthSignsBody(*run.db, route.require_auth)) {
		// CREATE ROUTE refuses this too, but the scheme may have become one later. What was checked is not the body.
		SetJson(res, 401, "{\"detail\":\"This route cannot check a signature of the body\"}");
		return false;
	}
	const bool form = req.is_multipart_form_data();
	auto refuse = [&](const string &message) {
		SetJson(res, 415, ValidationErrorJsonBody(message, "unsupported_media_type"));
		return false;
	};
	if (route.body_rows) {
		QuackapiBodyFormat format;
		if (!QuackapiFindBodyFormat(route, media, format)) {
			SetUnsupportedBody(res, route);
			return false;
		}
	} else if (!form) {
		idx_t files = 0;
		bool one = true;
		for (auto &param : route.params) {
			files += QuackapiIsFile(param);
			one = one && !(QuackapiIsFile(param) && param.type.id() == LogicalTypeId::LIST);
		}
		if (files != 1 || !one) {
			return refuse("Send the files as multipart/form-data");
		}
		if (media == "application/x-www-form-urlencoded") {
			return refuse(
			    "Send the file as multipart/form-data, or as the whole body with the Content-Type of the file");
		}
	}

	const auto begun = std::chrono::steady_clock::now();
	const auto declared = req.get_header_value_u64("Content-Length");
	const auto max_text = MinValue<int64_t>(RouteBodyLimit(nullptr, options, false),
	                                        NumericCast<int64_t>(RouteBodyLimit(&route, options, true)));
	auto received = make_shared_ptr<QuackapiReceivedBody>(*run.db, route, declared, NumericCast<idx_t>(max_text));
	run.received = received;
	auto stopped = [&]() {
		return run.live_request.Cancelled();
	};
	const bool has_body = req.read_body ? quackapi_httplib::detail::has_framed_body(req) : !req.body.empty();
	bool complete = true;
	bool refused = false;
	// A body of no bytes and no type is no body.
	if (!form && (has_body || req.has_header("Content-Type") || route.body_rows)) {
		// The whole header is kept, so all of it has to be text: bytes that are not UTF-8 may follow the media type.
		const auto sent_type = req.get_header_value("Content-Type");
		complete = received->BeginFile(string(), Value(LogicalType::VARCHAR),
		                               media.empty() || !Value::StringIsValid(sent_type) ? Value(LogicalType::VARCHAR)
		                                                                                 : Value(sent_type));
		refused = !complete;
	}
	if (complete && has_body && req.read_body) {
#ifdef QUACKAPI_EVENT_CONNECTIONS
		QuackapiConnectionPool::CurrentRequestReceives(true);
#endif
		SetPaced(true);
		complete = req.read_body(
		    [&](const quackapi_httplib::FormData &part) {
			    refused = !received->BeginPart(part.name, part.filename, part.content_type);
			    return !refused;
		    },
		    [&](const char *data, size_t size) {
			    if (stopped()) {
				    return false;
			    }
			    refused = !received->Write(data, size);
			    return !refused;
		    });
		SetPaced(false);
#ifdef QUACKAPI_EVENT_CONNECTIONS
		QuackapiConnectionPool::CurrentRequestReceives(false);
#endif
	} else if (complete && has_body && form) {
		// quackapi_request() has read the form already.
		for (auto &entry : req.form.fields) {
			complete = complete && received->BeginPart(entry.first, string(), string()) &&
			           received->Write(entry.second.content.data(), entry.second.content.size());
		}
		for (auto &entry : req.form.files) {
			complete = complete && received->BeginPart(entry.first, entry.second.filename, entry.second.content_type) &&
			           received->Write(entry.second.content.data(), entry.second.content.size());
		}
		refused = !complete;
	} else if (complete && has_body) {
		complete = received->Write(req.body.data(), req.body.size());
		refused = !complete;
	}
	if (complete) {
		complete = received->Finish();
		refused = !complete;
	}
	// The time that the client took is not the handler's.
	run.t0 += std::chrono::steady_clock::now() - begun;
	run.stages.Skip(begun);
	if (complete) {
		return true;
	}
	if (refused) {
		auto &error = received->Error();
		SetJson(res, error.status, "{\"detail\":\"" + QuackapiJsonEscape(error.detail) + "\"}");
	} else if (stopped()) {
		SetJson(res, 503, "{\"detail\":\"Request cancelled\"}");
	} else if (res.status == 413) {
		SetJson(res, 413, BodyTooLarge(req.payload_max_length));
	} else if (res.status == 415) {
		SetJson(res, 415, "{\"detail\":\"Unsupported Media Type\"}");
	} else {
		SetJson(res, 400,
		        form ? "{\"detail\":\"The form could not be read\"}"
		             : "{\"detail\":\"The request could not be read\"}");
	}
	return false;
}

//! Opens the request's connection and deadline and runs the middleware that comes before the handler.
bool QuackapiHttpServer::StartRoute(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	run.stages.Enter(QuackapiStage::SETUP);
	auto &req = run.req;
	auto &res = run.res;
	auto &db = run.db;
	auto &request_id = run.request_id;
	auto &after_middleware = run.after_middleware;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};
	const auto &t0 = run.t0;
	auto &match = run.match;
	auto &auth_result = *route.auth_result;
	auto &authenticated = *route.authenticated;
	{
		// Destroy the connection before leaving the request. Retaining it in TLS
		// can keep the last DatabaseInstance alive until after DuckDB's allocator
		// TLS has been destroyed, causing a shutdown use-after-free.
		// TEMP/SET and prepared plans also remain strictly request-local.
		Connection con(*db);
		con.context->registered_state->GetOrCreate<QuackapiHttpRequestState>("quackapi.http_request")->definitions =
		    QuackapiRequestDefinitions::Current();
		const auto elapsed_ms =
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
		QuackapiQueryDeadline deadline(con, std::max<int64_t>(1, QueryTimeoutMs(run, options) - elapsed_ms));
		run.live_request.Querying(deadline);
		// The socket remains owned by httplib until this handler returns, and guard teardown synchronizes with the
		// watchdog.
		if (WatchesClient(req)) {
			deadline.WatchDisconnect(req.is_connection_closed);
		}
		QuackapiSetServingBudget(con, QueryTimeoutMs(run, options), options.max_response_bytes);
		QuackapiSetNesting(con, options.nesting);
		if (run.received) {
			QuackapiSetReceivedBody(con, run.received);
		}
		auto &middleware_registry = QuackapiMiddlewareRegistry::Get(*db);
		if (middleware_registry.Has(QuackapiMiddlewarePhase::BEFORE, match.route->group_name) ||
		    middleware_registry.Has(QuackapiMiddlewarePhase::AFTER, match.route->group_name)) {
			auto context = std::make_shared<QuackapiMiddlewareContext>();
			DescribeRequest(*context, req, match.path_params, auth_result.claims);
			context->route_name = match.route->name;
			context->group_name = match.route->group_name;
			context->request_id = request_id;
			context->body_blob = match.route->body_blob || match.route->body_rows;
			context->request_body = run.received         ? string()
			                        : context->body_blob ? req.body
			                                             : QuackapiValidUtf8(req.body);
			context->timeout_ms = QueryTimeoutMs(run, options);
			context->elapsed_ms = elapsed_ms;
			if (!ExecuteQuackapiMiddleware(con, *db, QuackapiMiddlewarePhase::BEFORE, context->group_name, *context,
			                               authenticated, auth_result.claims)) {
				AnswerForMiddleware(*context, false, res, run.own_answer);
				finish();
				return true;
			}
			auto claims = auth_result.claims;
			after_middleware = [context, db, authenticated, claims, &run, &res, t0]() {
				context->status = res.status;
				context->response_body = res.body;
				context->elapsed_ms =
				    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
				        .count();
				Connection middleware_connection(*db);
				middleware_connection.context->registered_state->GetOrCreate<QuackapiHttpRequestState>(
				    "quackapi.http_request");
				const bool allowed =
				    ExecuteQuackapiMiddleware(middleware_connection, *db, QuackapiMiddlewarePhase::AFTER,
				                              context->group_name, *context, authenticated, claims);
				AnswerForMiddleware(*context, allowed, res, run.own_answer);
				return allowed;
			};
		}
		run.let_in = true;

		if (run.static_folder) {
			ServeStaticFolder(run);
			return true;
		}
		if (run.job) {
			return ServeJob(run, route);
		}
		// Middleware has run by now, in the shared database.
		QuackapiEnterTenant(con, auth_result.tenant_database);
		string table_read_back;
		route.table_read_back = &table_read_back;
		if (match.route->table_api) {
			vector<std::pair<string, string>> query;
			const auto credential = CredentialParameter(*db, match.route->require_auth);
			for (auto &parameter : req.params) {
				if (credential.empty() || parameter.first != credential) {
					query.emplace_back(parameter.first, parameter.second);
				}
			}
			const auto body_media = ContentTypeMedia(*route.headers);
			auto plan = QuackapiPlanTableRequest(con, *match.route, match.path_params,
			                                     {query, req.body, body_media.empty() || IsJsonMediaType(body_media),
			                                      authenticated, auth_result.claims});
			if (plan.status != 0) {
				SetJson(res, plan.status, std::move(plan.error_body));
				finish();
				return true;
			}
			*route.handler_sql = std::move(plan.sql);
			table_read_back = std::move(plan.read_back_sql);
			auto &params = match.OwnRoute().params;
			params.insert(params.end(), plan.params.begin(), plan.params.end());
			match.path_params.insert(match.path_params.end(), plan.values.begin(), plan.values.end());
		}

		route.con = &con;
		route.deadline = &deadline;
		if (!match.route->idempotency_header.empty()) {
			return ServeIdempotentRoute(run, route);
		}
		return CollectRouteParameters(run, route);
	}
}

//! Sends a file after the same checks as a route: auth and the middleware that comes before the handler.
void QuackapiHttpServer::ServeStaticFolder(QuackapiRequestRun &run) {
	// A download this large may take a slow client minutes, so it gets a thread besides the workers, if one is left.
	static constexpr size_t LONG_DOWNLOAD = 1024 * 1024;
	auto &res = run.res;
	if (run.state->StaticIsClosed(run.static_folder->name)) {
		SetJson(res, 404, "{\"detail\":\"Not Found\"}");
		run.finish_step(run.finish_argument);
		return;
	}
	// A proxy may only share a file that nothing guards.
	const bool everyone =
	    run.static_folder->require_auth.empty() &&
	    !QuackapiMiddlewareRegistry::Get(*run.db).Has(QuackapiMiddlewarePhase::BEFORE, run.static_folder->group_name);
	QuackapiServeStaticFile(*run.static_folder, run.req, res, NumericCast<idx_t>(options.max_response_bytes), !server,
	                        everyone);
	if (res.content_provider_ && res.content_length_ > LONG_DOWNLOAD && run.req.method != "HEAD") {
		if (open_streams.fetch_add(1) < stream_limit) {
			StartStreaming(run.live_request);
			res.content_provider_resource_releaser_ = [this](bool) {
				open_streams.fetch_sub(1);
			};
		} else {
			open_streams.fetch_sub(1);
		}
	}
	run.finish_step(run.finish_argument);
}

static QuackapiKeptAnswer KeepAnswer(const quackapi_httplib::Response &res) {
	QuackapiKeptAnswer answer;
	answer.status = res.status;
	for (auto &header : res.headers) {
		answer.headers.emplace_back(header.first, header.second);
	}
	answer.body = res.body;
	return answer;
}

static void GiveKeptAnswer(quackapi_httplib::Response &res, QuackapiKeptAnswer answer) {
	res.status = answer.status;
	for (auto &header : answer.headers) {
		res.headers.emplace(header.first, header.second);
	}
	res.body = std::move(answer.body);
}

//! GET /jobs/<id> tells how the job is doing, GET /jobs/<id>/result gives the handler's own answer, and
//! DELETE /jobs/<id> cancels the job.
bool QuackapiHttpServer::ServeJob(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	auto &res = run.res;
	auto &job = *run.job;
	if (QuackapiCallerId(*run.db, job.auth_scheme, *route.auth_result, *route.headers, QueryLookup(run.req)) !=
	    job.caller) {
		// The same answer as for a job that does not exist.
		SetJson(res, 404, "{\"detail\":\"Not Found\"}");
	} else if (run.req.method == "DELETE" && !QuackapiCancelAsyncJob(*run.db, job.id)) {
		SetJson(res, 409, "{\"detail\":\"The job has already ended\"}");
	} else {
		if (run.req.method == "DELETE") {
			Connection con(*run.db);
			QuackapiFindAsyncJob(con, string(job.id), job);
		}
		const bool pending = job.state == "queued" || job.state == "running";
		res.set_header("Cache-Control", "no-store");
		if (pending) {
			res.set_header("Retry-After", "1");
		}
		if (!run.job_result_only || pending) {
			SetJson(res, run.job_result_only ? 202 : 200,
			        QuackapiAsyncJobJson(job, NumericCast<idx_t>(options.max_response_bytes) / 2));
		} else if (job.answer.status != 0) {
			GiveKeptAnswer(res, std::move(job.answer));
			run.own_answer = true;
		} else {
			SetInternalError(options, res, job.last_error);
		}
	}
	run.finish_step(run.finish_argument);
	return true;
}

bool QuackapiHttpServer::StopsRetrying(const QuackapiRouteRun &route) const {
	return route.deadline->Expired() || route.deadline->Disconnected() || (server && !is_running.load());
}

//! What makes two requests the same request, apart from their headers.
static string RequestFingerprint(const quackapi_httplib::Request &req, const string &media,
                                 const QuackapiReceivedBody *received) {
	vector<string> parts {req.method, req.target, media, received ? received->Digest() : req.body};
	for (auto &field : req.form.fields) {
		parts.insert(parts.end(), {"field", field.first, field.second.content});
	}
	for (auto &file : req.form.files) {
		parts.insert(parts.end(),
		             {"file", file.first, file.second.filename, file.second.content_type, file.second.content});
	}
	return QuackapiHashParts(parts);
}

//! Runs the handler of a route with IDEMPOTENT once per key. The handler's writes and its answer commit together.
bool QuackapiHttpServer::ServeIdempotentRoute(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	auto &req = run.req;
	auto &res = run.res;
	auto &definition = *run.match.route;
	auto &con = *route.con;
	auto answer_with = [&](int status, const string &detail) {
		SetJson(res, status, "{\"detail\":\"" + QuackapiJsonEscape(detail) + "\"}");
		run.finish_step(run.finish_argument);
		return true;
	};
	const auto &header = definition.idempotency_header;
	const auto count = req.get_header_value_count(header);
	if (count == 0 && !definition.idempotency_required) {
		return CollectRouteParameters(run, route);
	}
	auto client_key = QuackapiTrim(req.get_header_value(header));
	QuackapiAuth scheme;
	if (!route.auth_result->signed_hash.empty() && run.state->GetAuth(definition.require_auth, scheme) &&
	    StringUtil::CIEquals(header, scheme.header)) {
		// One signature can be written in many ways: hex in either case, or a list with more entries. What it signs
		// cannot change, so a repeated message must not get a new key by writing the header differently.
		client_key = route.auth_result->signed_hash;
	}
	if (count != 1 || client_key.empty() || client_key.size() > 255) {
		return answer_with(400, "This request needs one " + header + " header of 1 to 255 characters");
	}
	const auto caller =
	    QuackapiCallerId(*run.db, definition.require_auth, *route.auth_result, *route.headers, QueryLookup(run.req));
	QuackapiIdempotentRequest keyed(*run.state,
	                                QuackapiHashParts({definition.name, definition.method, caller, client_key}),
	                                RequestFingerprint(req, ContentTypeMedia(*route.headers), run.received.get()));
	QuackapiKeptAnswer kept;
	switch (keyed.Begin(con, kept)) {
	case QuackapiKeyStatus::NEW:
		break;
	case QuackapiKeyStatus::ANSWERED:
		GiveKeptAnswer(res, std::move(kept));
		run.own_answer = true;
		res.set_header("Idempotent-Replayed", "true");
		run.finish_step(run.finish_argument);
		return true;
	case QuackapiKeyStatus::OTHER_REQUEST:
		return answer_with(422, "This " + header + " was used for a different request");
	case QuackapiKeyStatus::RUNNING:
		res.set_header("Retry-After", "1");
		return answer_with(409, "The first request with this " + header + " is still running");
	case QuackapiKeyStatus::UNKNOWN_OUTCOME:
		return answer_with(409, "The server stopped while it finished the first request with this " + header +
		                            ". Check whether the change was made before using a new key");
	}

	const auto headers = res.headers;
	const auto status = res.status;
	auto clear_answer = [&]() {
		res.headers = headers;
		res.status = status;
		res.body.clear();
		run.handler_answered = false;
		run.own_answer = false;
	};
	// The handler, its answer and the key are one transaction, so a conflict in any of them undoes all three.
	auto run_and_commit = [&]() -> unique_ptr<QueryResult> {
		clear_answer();
		run.ran.clear();
		run.handler_error = ErrorData();
		QuackapiHandlerTransaction transaction(run, con);
		CollectRouteParameters(run, route);
		if (run.handler_error.HasError()) {
			return make_uniq<QueryResult>(run.handler_error);
		}
		if (!AnswerWillBeSent(run, options)) {
			return nullptr;
		}
		try {
			keyed.Commit(con, *run.db, KeepAnswer(res), definition.idempotency_keep_sec);
			run.committed = true;
			run.state->JobSignal()->Notify();
		} catch (std::exception &ex) {
			ErrorData failed(ex);
			if (!keyed.MayHaveCommitted() && QuackapiIsWriteConflict(failed)) {
				return make_uniq<QueryResult>(std::move(failed));
			}
			clear_answer();
			SetInternalError(options, res, failed.Message());
		}
		return nullptr;
	};
	auto failed = QuackapiExecuteTransaction(con, run.ran, run_and_commit, [&]() { return StopsRetrying(route); });
	if (failed && QuackapiIsWriteConflict(failed->GetErrorObject())) {
		clear_answer();
		SetWriteConflict(res, failed->GetError());
	}
	run.finish_step(run.finish_argument);
	return true;
}

//! Stores the request of an ASYNC route as a job and answers 202.
bool QuackapiHttpServer::SubmitJob(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	auto &res = run.res;
	auto &definition = *run.match.route;
	auto &con = *route.con;
	route.transaction->Rollback();
	QuackapiQueue queue;
	if (!run.state->GetQueue(definition.async_queue, queue)) {
		throw InvalidInputException("Queue \"%s\" of route \"%s\" does not exist", definition.async_queue,
		                            definition.name);
	}
	if (QuackapiQueueIsFull(con, queue, static_cast<idx_t>(options.max_queued_jobs))) {
		res.set_header("Retry-After", "10");
		SetJson(res, 503, "{\"detail\":\"Too many jobs are waiting\"}");
		run.finish_step(run.finish_argument);
		return true;
	}
	QuackapiAsyncJob job;
	job.route = definition.name;
	job.auth_scheme = definition.require_auth;
	job.caller =
	    QuackapiCallerId(*run.db, definition.require_auth, *route.auth_result, *route.headers, QueryLookup(run.req));
	job.authenticated = *route.authenticated;
	job.tenant = route.auth_result->tenant_database;
	job.claims = route.auth_result->claims;
	for (auto &argument : *route.named_values) {
		string claim;
		if (!IsClaimsParam(argument.first.GetIdentifierName(), claim)) {
			job.arguments.emplace_back(argument.first.GetIdentifierName(), argument.second.GetValue());
		}
	}
	job.accept = QuackapiValidUtf8(run.req.get_header_value("Accept"));
	job.keep_sec = definition.async_keep_sec;
	job.priority = definition.async_priority;
	if (run.in_transaction) {
		QuackapiSubmitAsyncJob(con, queue, job);
	} else {
		con.BeginTransaction();
		QuackapiSubmitAsyncJob(con, queue, job);
		con.Commit();
		run.state->JobSignal()->Notify();
	}
	const auto address = "/jobs/" + job.id;
	res.set_header("Location", address);
	SetJson(res, 202, "{\"job_id\":\"" + job.id + "\",\"status\":\"queued\",\"status_url\":\"" + address + "\"}");
	run.handler_answered = true;
	run.finish_step(run.finish_argument);
	return true;
}

QuackapiAsyncOutcome QuackapiHttpServer::RunAsyncJob(const shared_ptr<DatabaseInstance> &db,
                                                     const QuackapiRoute &definition, const QuackapiAsyncJob &job,
                                                     QuackapiJobLease &lease) {
	ScopedQuackapiRequest request_scope;
	QuackapiHandlingScope live_request(live);
	quackapi_httplib::Request req;
	req.method = definition.method;
	req.path = "/jobs/" + job.id;
	if (!job.accept.empty()) {
		req.set_header("Accept", job.accept);
	}
	quackapi_httplib::Response res;
	string request_id = job.id;
	string route_name = definition.name;
	string route_path = definition.pattern;
	string route_cors;
	string trace_id, span_id, parent_span_id;
	bool sampled = false;
	auto started = std::chrono::steady_clock::now();
	QuackapiStageClock stages(started);
	auto execution_path = QuackapiExecutionPath::NONE;
	int64_t rows_out = -1;
	bool own_answer = false;
	std::function<bool()> after_middleware;
	QuackapiRequestRun run {req,
	                        res,
	                        live_request,
	                        started,
	                        Timestamp::GetCurrentTimestamp().value,
	                        request_id,
	                        route_name,
	                        route_path,
	                        route_cors,
	                        trace_id,
	                        span_id,
	                        parent_span_id,
	                        sampled,
	                        stages,
	                        execution_path,
	                        rows_out,
	                        after_middleware,
	                        own_answer,
	                        [](void *) {},
	                        nullptr,
	                        db};
	run.state = &QuackapiState::Get(*db);
	run.match.matched = true;
	run.match.route = &definition;
	// quackapi_cancel_request() takes the job's id.
	live_request.Identify(job.id, definition.method, req.path, string());
	live_request.Matched(route_name, route_path);

	Connection con(*db);
	con.context->registered_state->GetOrCreate<QuackapiHttpRequestState>("quackapi.http_request");
	const auto timeout_ms = definition.async_timeout_sec * 1000;
	run.job_timeout_ms = timeout_ms;
	QuackapiQueryDeadline deadline(con, timeout_ms);
	live_request.Querying(deadline);
	deadline.WatchDisconnect([&lease]() { return lease.Stopped(); });
	QuackapiSetServingBudget(con, timeout_ms, options.max_response_bytes);
	QuackapiSetNesting(con, options.nesting);
	try {
		if (!StringUtil::CIEquals(job.auth_scheme, definition.require_auth)) {
			throw InvalidInputException("the route now has another REQUIRE than when this job was accepted");
		}
		// The scheme may have got its TENANT_CLAIM, or the tenant lost its database, since the request.
		QuackapiAuth scheme;
		if (job.tenant.empty() && run.state->GetAuth(definition.require_auth, scheme) && !scheme.tenant_claim.empty()) {
			throw InvalidInputException("the route now needs a tenant, which this job was not given");
		}
		if (!job.tenant.empty() && !db->GetDatabaseManager().GetDatabase(Identifier(job.tenant))) {
			throw InvalidInputException("the database of this job's tenant is not attached");
		}
		QuackapiEnterTenant(con, job.tenant);
		// Policies are applied now, so a change to one holds for jobs already queued.
		bool deny_unauthenticated = false;
		string policy_error;
		auto handler_sql = RewriteHandlerWithPolicies(*db, definition.handler_sql, job.authenticated,
		                                              deny_unauthenticated, policy_error, job.tenant);
		run.policed_sql = handler_sql;
		if (deny_unauthenticated || !policy_error.empty()) {
			SetJson(res, 403, "{\"detail\":\"" + QuackapiPolicyDenied(job.authenticated) + "\"}");
		} else {
			if (definition.body_blob || !definition.body_type.empty()) {
				for (auto &argument : job.arguments) {
					if (StringUtil::CIEquals(argument.first, "body")) {
						handler_sql = RewriteTypedBodyParameter(handler_sql, argument.second.type().ToString());
					}
				}
			}
			unique_ptr<PreparedStatement> prepared;
			identifier_map_t<idx_t> named_parameters;
			if (QuackapiScript::Is(handler_sql)) {
				named_parameters =
				    QuackapiDescribeScript(con, QuackapiScript::Parse(handler_sql), definition.params).named_parameters;
			} else {
				prepared = con.Prepare(handler_sql);
				if (prepared->HasError()) {
					throw InvalidInputException("%s", prepared->GetError());
				}
				named_parameters = prepared->GetNamedParameterMap();
			}
			identifier_map_t<BoundParameterData> named_values;
			for (auto &entry : named_parameters) {
				const auto &name = entry.first.GetIdentifierName();
				Value value;
				string claim_key;
				if (IsClaimsParam(name, claim_key)) {
					auto claim = job.claims.find(claim_key);
					value = claim == job.claims.end() ? Value() : Value(claim->second);
				} else {
					auto argument = std::find_if(
					    job.arguments.begin(), job.arguments.end(),
					    [&](const std::pair<string, Value> &entry) { return StringUtil::CIEquals(entry.first, name); });
					if (argument != job.arguments.end()) {
						value = argument->second;
					} else if (StringUtil::CIEquals(name, "job_id")) {
						value = Value(job.id);
					} else if (StringUtil::CIEquals(name, "job_attempt")) {
						value = Value::INTEGER(lease.delivery.attempt);
					} else {
						throw InvalidInputException("the route now needs $%s, which this job was not given", name);
					}
				}
				named_values[entry.first] = BoundParameterData(std::move(value));
			}
			QuackapiAuthResult auth_result;
			auth_result.ok = true;
			auth_result.claims = job.claims;
			auth_result.tenant_database = job.tenant;
			bool authenticated = job.authenticated;
			const bool exec_route = false;
			string exec_param, table_read_back;
			case_insensitive_map_t<string> cookies;
			case_insensitive_map_t<std::pair<string, const string *>> bound_raw;
			QuackapiRequestTransaction transaction;
			shared_ptr<const QuackapiHandlerSignature> signature;
			const auto body_format = ResolveBodyFormat(definition, req);
			QuackapiRouteRun route;
			route.auth_result = &auth_result;
			route.authenticated = &authenticated;
			route.handler_sql = &handler_sql;
			route.exec_param = &exec_param;
			route.exec_route = &exec_route;
			route.table_read_back = &table_read_back;
			route.con = &con;
			route.deadline = &deadline;
			route.cookies = &cookies;
			route.transaction = &transaction;
			route.signature = &signature;
			route.prepared = &prepared;
			route.body_format = &body_format;
			route.named_values = &named_values;
			route.bound_raw = &bound_raw;
			// It can run for hours, and no reload has to wait for that.
			QuackapiRequestDefinitions::Current()->LetGo();
			ExecuteRouteHandler(run, route);
		}
	} catch (std::exception &ex) {
		ErrorData error(ex);
		run.handler_answered = false;
		if (!SetHandlerError(options, res, error)) {
			SetInternalError(options, res, error.Message());
		}
	}

	QuackapiAsyncOutcome outcome;
	// An interrupted handler may leave no status at all.
	outcome.failed = run.undone || (!run.handler_answered && (res.status < 200 || res.status >= 400));
	if (outcome.failed) {
		// The answer of a failed attempt has nothing of the handler's own.
		if (live_request.Cancelled()) {
			SetJson(res, 503, "{\"detail\":\"Job cancelled\"}");
		} else if (run.undone && res.body.size() > static_cast<size_t>(options.max_response_bytes)) {
			SetJson(res, 507, "{\"detail\":\"Response exceeds configured byte limit\"}");
		} else if (deadline.Expired() || run.undone) {
			SetJson(res, 504,
			        "{\"detail\":\"Job exceeded its time limit of " + std::to_string(definition.async_timeout_sec) +
			            " seconds\"}");
		} else {
			// A server error or a write conflict may pass. A bad request, or an answer over the limit, will not.
			outcome.retry = (res.status >= 500 && res.status != 501 && res.status != 507) || res.status == 409;
		}
		outcome.error = res.body;
	}
	outcome.answer = KeepAnswer(res);
	return outcome;
}

//! Gathers what the request provides: path, query, header, cookie and body values, by name.
bool QuackapiHttpServer::CollectRouteParameters(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	run.stages.Enter(QuackapiStage::PARAMS);
	auto &req = run.req;
	auto &res = run.res;
	auto &db = run.db;
	auto &request_id = run.request_id;
	auto &trace_id = run.trace_id;
	auto &span_id = run.span_id;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};
	auto &match = run.match;
	auto &qa_state = *run.state;
	auto &headers = *route.headers;
	auto &handler_sql = *route.handler_sql;
	auto &exec_route = *route.exec_route;
	auto &con = *route.con;
	const bool script = QuackapiScript::Is(handler_sql);
	// A background job runs the route's own text later, with the values that are bound here.
	if (!script && !exec_route && !match.route->table_api && match.route->async_queue.empty()) {
		vector<string> uploads;
		bool name_taken = false;
		for (auto &spec : match.route->params) {
			if (spec.type.id() == LogicalTypeId::STRUCT && QuackapiIsUpload(spec) && !QuackapiIsFile(spec)) {
				uploads.push_back(spec.name);
			}
			name_taken = name_taken || StringUtil::StartsWith(StringUtil::Lower(spec.name), "quackapi_upload_");
		}
		if (!uploads.empty() && !name_taken) {
			auto fields = qa_state.HandlerCache().UploadFields(handler_sql, uploads, SplitUploadFields);
			if (!fields->content_of.empty()) {
				route.upload_handler_was_routes = handler_sql == match.route->handler_sql;
				handler_sql = fields->sql;
				route.upload_fields = std::move(fields);
			}
		}
	}
	{
		// Request params: path captures shadow query params of the same name.
		// Body fields (JSON / form / multipart) fill remaining names with loc=body.
		case_insensitive_tree_t<std::pair<string, string>> provided; // name -> (loc, raw)
		case_insensitive_map_t<const string *> uploaded;             // file field -> its bytes, in place of raw
		case_insensitive_tree_t<bool> explicit_json_nulls;           // body field -> true; missing is absent
		case_insensitive_tree_t<string> json_body_values;            // exact JSON tokens for VARIANT binding
		bool json_variant_extension_loaded = false;
		Value validated_typed_body;
		bool has_validated_typed_body = false;
		string media = ContentTypeMedia(headers);
		bool form_ct = IsFormUrlEncodedMediaType(media);
		bool multipart_ct = IsMultipartMediaType(media) || req.is_multipart_form_data();

		auto described =
		    QuackapiMethodHasBody(req.method) ? DescribedBodyFields(*match.route) : case_insensitive_map_t<string>();
		for (auto &spec : match.route->params) {
			// PARAM ... QUERY <name> asks for the query's value.
			if (spec.source != QuackapiParamSource::HEADER && spec.source != QuackapiParamSource::COOKIE) {
				described.erase(spec.external_name);
			}
		}

		case_insensitive_set_t ignored_query;
		// Query string params. When CT is form-urlencoded, httplib merges the body
		// into req.params — re-parse body as body loc and only treat non-body keys
		// from params as query (best-effort: form fields overwrite with body loc).
		// An HMAC signature covers the body and not the query, so a query value never replaces a signed one.
		auto is_signed = [&](const string &name) {
			for (auto &spec : match.route->params) {
				// PARAM ... QUERY <name> asks for the query's value.
				if (spec.source != QuackapiParamSource::HEADER && spec.source != QuackapiParamSource::COOKIE &&
				    StringUtil::CIEquals(spec.external_name, name)) {
					return false;
				}
			}
			return QuackapiAuthSignsBody(*db, match.route->require_auth);
		};
		for (auto &kv : req.params) {
			if (!described.count(kv.first) && !(StringUtil::CIEquals(kv.first, "body") && is_signed(kv.first))) {
				provided[kv.first] = {"query", kv.second};
			} else if (match.route->forbid_extra) {
				ignored_query.insert(kv.first);
			}
		}
		if (!FindParamSpec(match.route->params, "query_string") && !described.count("query_string")) {
			provided["query_string"] = {"server", QueryString(req)};
		}
		for (auto &kv : match.path_params) {
			provided[kv.first] = {"path", kv.second};
		}
		// Server-stamped request id — bindable as $request_id in handler SQL
		// Wins over any client query/path of the same name.
		provided["request_id"] = {"server", request_id};
		provided["trace_id"] = {"server", trace_id};
		provided["span_id"] = {"server", span_id};

		if (!match.route->page_keys.empty()) {
			for (idx_t i = 0; i < match.route->page_keys.size(); i++) {
				provided.erase(QuackapiPageKeyParameter(i));
			}
			auto after = provided.find("after");
			if (after != provided.end() && after->second.second.empty()) {
				// `?after=` asks for the first page.
				provided.erase(after);
			} else if (after != provided.end()) {
				vector<Value> keys;
				bool valid = QuackapiDecodeCursor(after->second.second, match.route->page_keys.size(), keys);
				for (idx_t i = 0; valid && i < keys.size(); i++) {
					auto spec = FindParamSpec(match.route->params, QuackapiPageKeyParameter(i));
					Value value;
					valid = keys[i].IsNull() || (spec && QuackapiTryCast(keys[i], spec->type, value));
				}
				if (!valid) {
					SetJson(res, 422,
					        ValidationErrorJson("query", "after", "Input should be a cursor from a Link header",
					                            "value_error"));
					finish();
					return true;
				}
				for (idx_t i = 0; i < keys.size(); i++) {
					if (!keys[i].IsNull()) {
						provided[QuackapiPageKeyParameter(i)] = {"query", StringValue::Get(keys[i])};
					}
				}
			}
		}

		// ---- HEADER / COOKIE PARAMS (FastAPI Header / Cookie) ----
		// Declared via PARAM <name> HEADER [wire] | COOKIE [wire]. Wire defaults:
		// HEADER: underscore→hyphen (x_token → x-token); COOKIE: param name.
		case_insensitive_map_t<string> cookies;
		bool cookies_parsed = false;
		for (auto &pspec : match.route->params) {
			if (pspec.source == QuackapiParamSource::HEADER) {
				string wire = ParamWireName(pspec);
				string val;
				if (FindHeaderValue(headers, wire, val)) {
					// Header fills only if not already path-bound (path still wins).
					if (provided.find(pspec.name) == provided.end() || provided[pspec.name].first != "path") {
						provided[pspec.name] = {"header", val};
					}
				}
			} else if (pspec.source == QuackapiParamSource::COOKIE) {
				if (!cookies_parsed) {
					string cookie_hdr;
					if (FindHeaderValue(headers, "Cookie", cookie_hdr)) {
						cookies = ParseCookieHeader(cookie_hdr);
					}
					cookies_parsed = true;
				}
				string wire = ParamWireName(pspec);
				auto cit = cookies.find(wire);
				if (cit != cookies.end()) {
					if (provided.find(pspec.name) == provided.end() || provided[pspec.name].first != "path") {
						provided[pspec.name] = {"cookie", cit->second};
					}
				}
			}
		}

		// ---- REQUEST BODY BINDING (POST/PUT/PATCH/DELETE) ----
		// Bind body values before preparing the DuckDB handler.
		bool body_method = ReadsBody(req.method);
		const bool body_type_has_variant =
		    !match.route->body_type.empty() && QuackapiDuckdbTransformHasVariant(match.route->body_type);
		// What this request may reuse from earlier ones: only what was described under this catalog.
		QuackapiCatalogStamp catalog_stamp;
		// Shared by the stamp, the body and a handler that runs directly. Any other handler gets its own.
		QuackapiRequestTransaction transaction;
		if (options.handler_cache && !run.in_transaction && !match.route->body_type.empty()) {
			transaction.Begin(con);
			catalog_stamp = QuackapiHandlerCache::Stamp(con);
		}
		bool has_body_named = false;
		bool needs_json_field_extraction =
		    match.route->forbid_extra && !req.body.empty() && QuackapiTrim(req.body.substr(0, 64))[0] == '{';
		bool needs_body_fields = !match.route->body_schema.empty() || !match.route->body_type.empty();
		{
			// Use DuckDB's lexer so quoted literals/comments cannot create phantom
			// $body/$field request parameters.
			// The names depend on the handler's text alone, so it is read once, not for every request.
			route.names = qa_state.HandlerCache().ParameterNames(
			    script ? QuackapiScript::Body(handler_sql) : handler_sql, DollarNames);
			auto look_for = [&](const string &pname, const QuackapiParamSpec *ps) {
				string ck;
				if (IsClaimsParam(pname, ck)) {
					return;
				}
				auto known = provided.find(pname);
				if (known != provided.end()) {
					if (known->second.first == "query" && !req.body.empty() && is_signed(pname)) {
						// The signed body may have it too.
						needs_body_fields = true;
						needs_json_field_extraction = true;
					}
					return;
				}
				if (IsPathParam(match.route->pattern, pname)) {
					return;
				}
				if (ps && (ps->source == QuackapiParamSource::HEADER || ps->source == QuackapiParamSource::COOKIE)) {
					return;
				}
				if (ps && ps->has_default) {
					// Defaults make the member optional when absent, but a supplied JSON
					// body must still be extracted and override that default.
					// This flag is consumed only inside the JSON-body branch below, so it
					// must not depend on request media detection at scan time.
					needs_json_field_extraction = true;
					return;
				}
				needs_body_fields = true;
				needs_json_field_extraction = true;
			};
			for (auto &pname : route.names->all) {
				if (route.upload_fields && route.upload_fields->content_of.count(pname)) {
					continue;
				}
				auto spec = FindParamSpec(match.route->params, pname);
				if (!spec && StringUtil::CIEquals(pname, "body")) {
					has_body_named = true;
					needs_body_fields = true;
					continue;
				}
				look_for(pname, spec);
			}
			if (!match.route->table_api) {
				// Also those that the handler does not use: they are checked all the same.
				for (auto &spec : match.route->params) {
					look_for(spec.name, &spec);
				}
			}
		}

		// $body is the body as it was sent, also when that has a field called body. A path or query value wins.
		auto provide_whole_body = [&]() {
			if (!has_body_named || req.body.empty()) {
				return false;
			}
			auto existing = provided.find("body");
			if (existing != provided.end() && existing->second.first != "body") {
				return false;
			}
			provided["body"] = {"body", req.body};
			return true;
		};
		if (run.received && !match.route->body_rows && !multipart_ct) {
			// The body is the file, whatever its type.
			media.clear();
		} else if (match.route->body_blob) {
			if (media != "application/octet-stream") {
				SetJson(
				    res, 415,
				    ValidationErrorJsonBody("BODY BLOB requires application/octet-stream", "unsupported_media_type"));
				finish();
				return true;
			}
		} else if (match.route->body_rows) {
			if (!ReadBodyRows(con, *match.route, req, res, media, run.received)) {
				finish();
				return true;
			}
		} else if (body_method) {
			if (IsJsonMediaType(media) || (!options.edge.strict_content_type && media.empty() && !req.body.empty() &&
			                               (req.body[0] == '{' || req.body[0] == '['))) {
				if (req.body.empty() && !needs_body_fields && match.route->body_schema.empty() &&
				    match.route->body_type.empty()) {
					// Empty JSON body with fully-bound query/path params — ignore.
				} else {
					case_insensitive_tree_t<JsonBodyField> body_fields;
					string err_json;
					// A native BODY TYPE bound only through $body can be an object or
					// array. It does not need the flat-field extractor; the native
					// transform below validates the complete payload directly.
					if (needs_json_field_extraction &&
					    !ExtractJsonBodyFields(req.body, described, body_fields, err_json)) {
						SetJson(res, 422, err_json);
						finish();
						return true;
					}
					if (!match.route->body_schema.empty()) {
						if (!ValidateBodySchema(con, match.route->body_schema, req.body, err_json)) {
							SetJson(res, 422, err_json);
							finish();
							return true;
						}
					}
					if (!match.route->body_type.empty()) {
						bool transformed =
						    body_type_has_variant
						        ? TransformVariantTypedBody(con, match.route->body_type, req.body, validated_typed_body,
						                                    err_json)
						        : TransformTypedBody(con, qa_state.HandlerCache(), catalog_stamp,
						                             match.route->body_type, req.body, validated_typed_body, err_json);
						if (!transformed) {
							SetJson(res, 422, err_json);
							finish();
							return true;
						}
						has_validated_typed_body = true;
					}
					// Body fields fill missing names only (path/query win), unless the body is signed.
					for (auto &kv : body_fields) {
						auto existing = provided.find(kv.first);
						if (existing == provided.end() || (existing->second.first == "query" && is_signed(kv.first))) {
							// body_fields is done with after this loop, and a field can be the whole body.
							provided[kv.first] = {"body", std::move(kv.second.value)};
							json_body_values[kv.first] = std::move(kv.second.json_value);
							if (kv.second.explicit_null) {
								explicit_json_nulls[kv.first] = true;
							}
						}
					}
					if (provide_whole_body()) {
						json_body_values["body"] = req.body;
						explicit_json_nulls.erase("body");
					}
				}
			} else if (form_ct || multipart_ct) {
				if (!match.route->body_schema.empty() || !match.route->body_type.empty()) {
					SetJson(res, 422,
					        ValidationErrorJsonBody("BODY SCHEMA and BODY TYPE require JSON", "model_attributes_type"));
					finish();
					return true;
				}
				if (form_ct) {
					case_insensitive_tree_t<string> form_fields;
					ParseFormUrlEncoded(req.body, form_fields);
					for (auto &kv : form_fields) {
						auto existing = provided.find(kv.first);
						if (existing == provided.end() || existing->second.first == "query") {
							provided[kv.first] = {"body", kv.second};
						}
					}
					provide_whole_body();
				} else {
					// Path and query values win. Of two parts with one name it is the last, as for any other form.
					auto takes_part = [&](const string &name) {
						auto existing = provided.find(name);
						return existing == provided.end() || existing->second.first == "body";
					};
					for (auto &kv : req.form.fields) {
						if (takes_part(kv.first)) {
							provided[kv.first] = {"body", kv.second.content};
						}
					}
					for (auto &kv : req.form.files) {
						if (takes_part(kv.first)) {
							if (StringUtil::CIEquals(kv.first, "sql")) {
								provided[kv.first] = {"body", kv.second.content};
							} else {
								// A file can be large, so its bytes stay in the request and are read from there.
								provided[kv.first] = {"body", string()};
								uploaded[kv.first] = &kv.second.content;
							}
						}
					}
					// After all contents, so that a file's name wins over another file in a field called
					// <field>_filename.
					for (auto &kv : req.form.files) {
						string fname_key = kv.first + "_filename";
						provided[fname_key] = {"body", kv.second.filename};
						uploaded.erase(fname_key);
						if (takes_part("filename") && !req.form.has_field("filename")) {
							provided["filename"] = {"body", kv.second.filename};
						}
					}
					provide_whole_body();
				}
			} else if (has_body_named && !needs_json_field_extraction && match.route->body_schema.empty() &&
			           match.route->body_type.empty() && IsTextBodyMediaType(media)) {
				// A route that reads only $body takes a text body of its own kind as it was sent.
				if (!Value::StringIsValid(req.body)) {
					SetJson(res, 422, ValidationErrorJsonBody("The body is not valid UTF-8 text", "string_unicode"));
					finish();
					return true;
				}
				provide_whole_body();
			} else if (media.empty() && !req.body.empty() && needs_body_fields) {
				// A page of another site can send such a request without asking first (CORS), so its body is not read.
				SetJson(res, 422,
				        ValidationErrorJsonBody("The body has no Content-Type. Send it with application/json",
				                                "model_attributes_type"));
				finish();
				return true;
			} else if (!media.empty() && !req.body.empty() && needs_body_fields) {
				// Wrong Content-Type for a body-expecting route (FastAPI model_attributes_type).
				SetJson(res, 422,
				        ValidationErrorJsonBody("Input should be a valid dictionary or object to extract fields from",
				                                "model_attributes_type"));
				finish();
				return true;
			} else if (!match.route->body_schema.empty() || !match.route->body_type.empty()) {
				// BODY SCHEMA / BODY TYPE require JSON.
				SetJson(res, 422,
				        ValidationErrorJsonBody("Input should be a valid dictionary or object to extract fields from",
				                                "model_attributes_type"));
				finish();
				return true;
			}
		}

		// Plan the handler on every request: no SQL-keyed body/plan cache —
		// mutable tables and volatile functions (now/uuid) must re-execute.
		if (has_body_named && match.route->body_blob && !exec_route) {
			handler_sql = RewriteTypedBodyParameter(handler_sql, "BLOB");
		} else if (has_body_named && !match.route->body_type.empty() && !exec_route) {
			string body_sql_type = has_validated_typed_body ? validated_typed_body.type().ToString() : string();
			if (body_sql_type.empty()) {
				string type_error;
				if (!ResolveTypedBodySqlType(con, match.route->body_type, body_sql_type, type_error)) {
					SetInternalError(options, res, "Invalid BODY TYPE declaration: " + type_error);
					finish();
					return true;
				}
			}
			handler_sql = RewriteTypedBodyParameter(handler_sql, body_sql_type);
		}
		route.provided = &provided;
		route.ignored_query = &ignored_query;
		route.uploaded = &uploaded;
		route.explicit_json_nulls = &explicit_json_nulls;
		route.json_body_values = &json_body_values;
		route.json_variant_extension_loaded = &json_variant_extension_loaded;
		route.validated_typed_body = &validated_typed_body;
		route.has_validated_typed_body = &has_validated_typed_body;
		route.media = &media;
		route.cookies = &cookies;
		route.body_method = &body_method;
		route.body_type_has_variant = &body_type_has_variant;
		route.catalog_stamp = &catalog_stamp;
		route.transaction = &transaction;
		return PrepareRouteHandler(run, route);
	}
}

//! Finds the handler's remembered signature, or prepares the handler.
bool QuackapiHttpServer::PrepareRouteHandler(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	run.stages.Enter(QuackapiStage::PREPARE);
	auto &req = run.req;
	auto &res = run.res;
	auto &db = run.db;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};
	auto &match = run.match;
	auto &qa_state = *run.state;
	auto &handler_sql = *route.handler_sql;
	auto &exec_param = *route.exec_param;
	auto &exec_route = *route.exec_route;
	auto &con = *route.con;
	auto &deadline = *route.deadline;
	auto &catalog_stamp = *route.catalog_stamp;
	auto &transaction = *route.transaction;
	{
		// An exec route prepares a stand-in that names its one parameter, so the
		// request's SQL text goes through the same binding and PARAM validation
		// (MIN_LENGTH, DEFAULT, HEADER, …) as any other route parameter.
		// A handler already described under this catalog skips Prepare; its one plan
		// is made at execute, with the request's values.
		// Without declared columns, what a BODY ARROW handler takes depends on the columns of each body.
		const bool cacheable = options.handler_cache && !exec_route && !run.in_transaction &&
		                       (!match.route->body_rows || !match.route->body_columns.empty());
		const string arrow_key = ArrowHandlerKey(*match.route, handler_sql);
		const string &cache_key = arrow_key.empty() ? handler_sql : arrow_key;
		shared_ptr<const QuackapiHandlerSignature> signature;
		if (cacheable) {
			signature = qa_state.HandlerCache().Find(con, cache_key);
			if (!catalog_stamp.valid) {
				if (signature && signature->direct) {
					transaction.Rollback();
					transaction.Begin(con);
				}
				catalog_stamp = QuackapiHandlerCache::Stamp(con);
			}
			if (signature && !(signature->stamp == catalog_stamp)) {
				signature.reset();
			}
		}
		if (!signature || !signature->direct) {
			transaction.Rollback();
		}
		unique_ptr<PreparedStatement> prepared;
		if (!signature && QuackapiScript::Is(handler_sql)) {
			auto described = make_shared_ptr<QuackapiHandlerSignature>();
			auto description = QuackapiDescribeScript(con, QuackapiScript::Parse(handler_sql), match.route->params);
			described->named_parameters = description.named_parameters;
			described->expected_types = description.expected_types;
			signature = std::move(described);
			if (cacheable) {
				qa_state.HandlerCache().Store(con, cache_key, catalog_stamp, description);
			}
		}
		if (!signature) {
			prepared = con.Prepare(exec_route ? "SELECT $" + exec_param : handler_sql);
			// Preparing runs nothing, so a pooled Postgres connection that died while idle only costs another try.
			for (idx_t retry = 0; retry < MAX_LOST_CONNECTION_RETRIES && prepared->HasError() && !deadline.Expired() &&
			                      LostIdlePostgresConnection(prepared->GetError());
			     retry++) {
				prepared = con.Prepare(handler_sql);
			}
		}
		if (prepared) {
			if (prepared->HasError()) {
				if (QuackapiIsWriteConflict(prepared->GetErrorObject())) {
					// Preparing reads the schema of an attached SQLite file, which another transaction can hold.
					SetWriteConflict(res, prepared->GetError());
				} else if (ArrowBodyDoesNotFit(con, *match.route, handler_sql)) {
					SetJson(res, 422,
					        ValidationErrorJsonBody(ValueErrorText(options, prepared->GetError()), "value_error"));
				} else {
					SetInternalError(options, res, prepared->GetError());
				}
				finish();
				return true;
			}
			if (cacheable) {
				qa_state.HandlerCache().Store(con, cache_key, handler_sql, catalog_stamp, *prepared);
				// Only a direct call has its statement stopped by Postgres or MySQL when the time is up, so the first
				// request is one too.
				auto stored = qa_state.HandlerCache().Find(con, cache_key);
				if (stored && stored->postgres_call && stored->stamp == catalog_stamp) {
					signature = std::move(stored);
					prepared.reset();
				}
			}
		}
		const BodyFormat body_format = ResolveBodyFormat(*match.route, req);

		route.signature = &signature;
		route.prepared = &prepared;
		route.body_format = &body_format;
		return BindRouteParameters(run, route);
	}
}

//! The type that DuckDB could not turn a text into, from its message. INVALID when that does not say.
static LogicalType RefusedType(const string &message) {
	static const vector<pair<string, LogicalType>> NAMES = {
	    {"INT8", LogicalType::TINYINT},     {"INT16", LogicalType::SMALLINT},  {"INT32", LogicalType::INTEGER},
	    {"INT64", LogicalType::BIGINT},     {"INT128", LogicalType::HUGEINT},  {"UINT8", LogicalType::UTINYINT},
	    {"UINT16", LogicalType::USMALLINT}, {"UINT32", LogicalType::UINTEGER}, {"UINT64", LogicalType::UBIGINT},
	    {"UINT128", LogicalType::UHUGEINT}, {"BOOL", LogicalType::BOOLEAN},    {"FLOAT", LogicalType::FLOAT},
	    {"DOUBLE", LogicalType::DOUBLE}};
	const auto lower = StringUtil::Lower(message);
	if (StringUtil::Contains(lower, "timestamp field")) {
		return LogicalType::TIMESTAMP;
	}
	if (StringUtil::Contains(lower, "date field")) {
		return LogicalType::DATE;
	}
	if (StringUtil::Contains(lower, "time field")) {
		return LogicalType::TIME;
	}
	for (const string before : {"' to ", "\" to ", "\" to type "}) {
		auto start = message.rfind(before);
		if (start == string::npos) {
			continue;
		}
		start += before.size();
		auto name = message.substr(start, message.find_first_of(" \n!:", start) - start);
		for (auto &entry : NAMES) {
			if (name == entry.first) {
				return entry.second;
			}
		}
		int width, scale;
		if (sscanf(name.c_str(), "DECIMAL(%d,%d)", &width, &scale) == 2 && width >= 1 &&
		    width <= Decimal::MAX_WIDTH_DECIMAL && scale >= 0 && scale <= width) {
			return LogicalType::DECIMAL(NumericCast<uint8_t>(width), NumericCast<uint8_t>(scale));
		}
		if (name == "UUID" || name == "INT128/UUID") {
			return LogicalType::UUID;
		}
	}
	return LogicalType::INVALID;
}

//! What a message says of a value: nothing, that it plays a part, or that it is the value that was refused.
enum class QuackapiMention : uint8_t { NONE, PART, WHOLE };

//! The message quotes the value, or part of it, or has it as a word of its own.
static QuackapiMention MentionOf(const string &message, const string &value) {
	const auto text = QuackapiTrim(value);
	if (text.empty()) {
		const bool quoted =
		    StringUtil::Contains(message, "'" + value + "'") || StringUtil::Contains(message, "\"" + value + "\"");
		return quoted ? QuackapiMention::WHOLE : QuackapiMention::NONE;
	}
	for (const char quote : {'\'', '"'}) {
		const auto open = message.find(quote);
		const auto close = message.rfind(quote);
		if (open == string::npos || close <= open + 1) {
			continue;
		}
		const auto quoted = StringUtil::Lower(message.substr(open + 1, close - open - 1));
		const auto lower = StringUtil::Lower(text);
		if (quoted == lower) {
			return QuackapiMention::WHOLE;
		}
		if (StringUtil::Contains(quoted, lower) || StringUtil::Contains(lower, quoted)) {
			return QuackapiMention::PART;
		}
	}
	for (auto at = message.find(text); at != string::npos; at = message.find(text, at + 1)) {
		const auto end = at + text.size();
		if ((at == 0 || !StringUtil::CharacterIsAlphaNumeric(message[at - 1])) &&
		    (end == message.size() || !StringUtil::CharacterIsAlphaNumeric(message[end]))) {
			return QuackapiMention::PART;
		}
	}
	return QuackapiMention::NONE;
}

//! The parameter whose value made the handler fail, and what is wrong with it. False when the error is about none.
//! The SQL is the author's, so no message shows it.
static bool FindRefusedValue(const ErrorData &error, const QuackapiRoute &route,
                             const case_insensitive_map_t<std::pair<string, const string *>> &bound_raw,
                             bool hide_errors, QuackapiValidationIssue &issue) {
	const auto message = QuackapiWithoutSql(error.Message());
	string name;
	const std::pair<string, const string *> *refused = nullptr;
	for (auto &entry : bound_raw) {
		auto &raw = *entry.second.second;
		if ((!refused || raw.size() > refused->second->size() ||
		     (raw.size() == refused->second->size() && entry.first < name)) &&
		    MentionOf(message, raw) != QuackapiMention::NONE) {
			name = entry.first;
			refused = &entry.second;
		}
	}
	if (!refused) {
		return false;
	}
	auto spec = FindParamSpec(route.params, name);
	if (spec && refused->first != "path" && !spec->external_name.empty()) {
		name = spec->external_name;
	}
	const bool whole_body = !spec && refused->first == "body" && StringUtil::CIEquals(name, "body");
	const auto loc_json = whole_body ? "[\"body\"]" : ValidationLocJson(refused->first, name);
	const bool whole = MentionOf(message, *refused->second) == QuackapiMention::WHOLE;
	const auto type = StringUtil::Contains(message, "Malformed JSON") ? LogicalType::JSON()
	                  : whole                                         ? RefusedType(message)
	                                                                  : LogicalType(LogicalTypeId::INVALID);
	if (type.id() != LogicalTypeId::INVALID) {
		issue = QuackapiTypeIssue(loc_json, type, QuackapiInputKind::TEXT, *refused->second);
	} else if (hide_errors) {
		issue = {loc_json, "Input should be a valid value for this field", "value_error"};
	} else {
		issue = {loc_json, message, "value_error"};
	}
	return true;
}

//! WITH (extra := 'forbid'): one issue for each query parameter and body field that nothing reads.
static void FindExtraInputs(const quackapi_httplib::Request &req, const QuackapiReceivedBody *received,
                            const QuackapiRouteRun &run, const QuackapiRoute &route,
                            const identifier_map_t<idx_t> &named_parameters, const string &credential_parameter,
                            vector<QuackapiValidationIssue> &issues) {
	case_insensitive_set_t read;
	read.insert(credential_parameter);
	bool uses_whole_body = false;
	for (auto &entry : named_parameters) {
		auto &name = entry.first.GetIdentifierName();
		auto spec = FindParamSpec(route.params, name);
		read.insert(spec && spec->source != QuackapiParamSource::HEADER &&
		                    spec->source != QuackapiParamSource::COOKIE && !spec->external_name.empty()
		                ? spec->external_name
		                : name);
		uses_whole_body = uses_whole_body || (!spec && StringUtil::CIEquals(name, "body"));
	}
	// A handler that reads all of $body may use any field of it, unless the route says which fields there are.
	bool declares_fields = false;
	for (auto &spec : route.params) {
		if (spec.source == QuackapiParamSource::HEADER || spec.source == QuackapiParamSource::COOKIE) {
			continue;
		}
		read.insert(ParamWireName(spec));
		declares_fields = declares_fields || (spec.external_name.empty() && !IsPathParam(route.pattern, spec.name));
	}
	bool whole_body = !route.body_schema.empty() || (uses_whole_body && !declares_fields);
	if (*run.has_validated_typed_body && run.validated_typed_body->type().id() == LogicalTypeId::STRUCT) {
		// BODY TYPE says which fields there are.
		whole_body = false;
		for (auto &child : StructType::GetChildTypes(run.validated_typed_body->type())) {
			read.insert(child.first.GetIdentifierName());
		}
	}
	vector<QuackapiValidationIssue> found;
	if (received) {
		for (auto &name : received->UnknownFields()) {
			found.push_back({ValidationLocJson("body", QuackapiValidUtf8(name)), "Extra inputs are not permitted",
			                 "extra_forbidden"});
		}
	}
	for (auto &name : *run.ignored_query) {
		if (!StringUtil::CIEquals(name, credential_parameter)) {
			found.push_back({ValidationLocJson("query", name), "Extra inputs are not permitted", "extra_forbidden"});
		}
	}
	for (auto &entry : *run.provided) {
		auto &name = entry.first;
		auto &source = entry.second.first;
		if (read.count(name) || (source != "query" && source != "body") || (source == "body" && whole_body)) {
			continue;
		}
		// What an upload adds by itself.
		const bool upload_name = StringUtil::CIEquals(name, "filename") || StringUtil::EndsWith(name, "_filename");
		if (source == "body" && upload_name && !req.form.files.empty() && !req.form.has_field(name)) {
			continue;
		}
		found.push_back({ValidationLocJson(source, name), "Extra inputs are not permitted", "extra_forbidden"});
		if (found.size() == QUACKAPI_MAX_BODY_ISSUES) {
			break;
		}
	}
	std::sort(found.begin(), found.end(),
	          [](const QuackapiValidationIssue &left, const QuackapiValidationIssue &right) {
		          return left.loc_json < right.loc_json;
	          });
	issues.insert(issues.end(), found.begin(), found.end());
}

//! Checks each provided value against its parameter and binds it; answers 422 with every issue found.
bool QuackapiHttpServer::BindRouteParameters(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	run.stages.Enter(QuackapiStage::BIND);
	auto &req = run.req;
	auto &res = run.res;
	auto &db = run.db;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};
	auto &match = run.match;
	auto &qa_state = *run.state;
	auto &auth_result = *route.auth_result;
	auto &exec_param = *route.exec_param;
	auto &exec_route = *route.exec_route;
	auto &con = *route.con;
	auto &provided = *route.provided;
	auto &uploaded = *route.uploaded;
	auto &explicit_json_nulls = *route.explicit_json_nulls;
	auto &json_body_values = *route.json_body_values;
	auto &json_variant_extension_loaded = *route.json_variant_extension_loaded;
	auto &validated_typed_body = *route.validated_typed_body;
	auto &has_validated_typed_body = *route.has_validated_typed_body;
	auto &media = *route.media;
	auto &body_method = *route.body_method;
	auto &body_type_has_variant = *route.body_type_has_variant;
	auto &catalog_stamp = *route.catalog_stamp;
	auto &signature = *route.signature;
	auto &prepared = *route.prepared;
	{
		// The database types the columns: cast each provided param to the type
		// the prepared statement expects. Cast failure -> 422, FastAPI-shaped.
		// $claims_* params are server-verified: bind from claims or SQL NULL
		// (never 422 for a missing claim).
		// PARAM … DEFAULT makes a query/path param optional (bind default/NULL).
		const auto expected_types = signature ? signature->expected_types : prepared->GetExpectedParameterTypes();
		const auto &named_parameters = signature ? signature->named_parameters : prepared->GetNamedParameterMap();
		identifier_map_t<BoundParameterData> named_values;
		vector<QuackapiValidationIssue> validation_issues;
		// Track raw strings for execute-time conversion error → param name recovery.
		// name -> (loc, raw). The raw text belongs to `provided` or to the route, which both outlive this.
		case_insensitive_map_t<std::pair<string, const string *>> bound_raw;

		const bool is_form =
		    IsFormUrlEncodedMediaType(media) || IsMultipartMediaType(media) || req.is_multipart_form_data();

		vector<std::reference_wrapper<const string>> names;
		names.reserve(named_parameters.size() + match.route->params.size());
		for (auto &entry : named_parameters) {
			names.push_back(entry.first.GetIdentifierName());
		}
		// A PARAM that the handler does not use is checked like the others, but cannot be bound.
		const auto used_names = names.size();
		if (!match.route->table_api) {
			for (auto &spec : match.route->params) {
				if (named_parameters.find(Identifier(spec.name)) == named_parameters.end()) {
					names.push_back(spec.name);
				}
			}
		}
		for (const string &param_name : names) {
			if (match.route->body_blob && StringUtil::CIEquals(param_name, "body")) {
				// No text cast, UTF-8 check or escape decoding. Reserved binding wins
				// over path/query/header names, including for a zero-byte request.
				named_values[Identifier(param_name)] = BoundParameterData(Value::BLOB_RAW(req.body));
				continue;
			}

			if (route.upload_fields) {
				auto content = route.upload_fields->content_of.find(param_name);
				if (content != route.upload_fields->content_of.end()) {
					// The PARAM itself is checked where it is bound, or after the handler's names.
					auto &upload = *FindParamSpec(match.route->params, content->second);
					named_values[Identifier(param_name)] = BoundParameterData(UploadContent(req, upload));
					continue;
				}
			}

			string claim_key;
			if (IsClaimsParam(param_name, claim_key)) {
				auto cit = auth_result.claims.find(claim_key);
				if (cit == auth_result.claims.end()) {
					// Absent claim → SQL NULL (do NOT 422).
					named_values[Identifier(param_name)] = BoundParameterData(Value());
				} else {
					// Claims bind as VARCHAR; non-string/nested already JSON-encoded.
					named_values[Identifier(param_name)] = BoundParameterData(Value(cit->second));
				}
				continue;
			}

			const QuackapiParamSpec *spec = FindParamSpec(match.route->params, param_name);
			if (!match.route->async_queue.empty() && !spec && QuackapiIsJobParameter(param_name) &&
			    !IsPathParam(match.route->pattern, param_name)) {
				// The worker knows it, and a client cannot choose it.
				continue;
			}
			const bool is_whole_body = !spec && StringUtil::CIEquals(param_name, "body");
			auto type_it = expected_types.find(param_name);
			LogicalType expected = LogicalType::UNKNOWN;
			if (type_it != expected_types.end()) {
				expected = type_it->second;
			}
			// A declared PARAM type is the request contract. DuckDB may surface
			// ANY for a cast parameter (for example $optional::INTEGER), so apply
			// the declaration even when the planner did not report UNKNOWN/VARCHAR.
			expected = QuackapiParamType(spec, expected);
			const bool is_exec_sql = exec_route && StringUtil::CIEquals(param_name, exec_param);
			if (is_exec_sql) {
				// The exec parameter is SQL text, whatever its declaration says.
				expected = LogicalType::VARCHAR;
			}

			if (spec && QuackapiIsUpload(*spec)) {
				Value files;
				QuackapiValidationIssue issue;
				// A file that the handler does not read whole is only checked.
				const bool used = named_parameters.find(Identifier(param_name)) != named_parameters.end();
				const bool with_content = !route.upload_fields || !route.upload_fields->uploads.count(param_name);
				if (!BindUpload(req, run.received.get(), *spec, used ? &files : nullptr, issue, with_content)) {
					validation_issues.push_back(std::move(issue));
				} else if (used) {
					named_values[Identifier(param_name)] = BoundParameterData(std::move(files));
				}
				continue;
			}

			auto it = provided.find(param_name);
			// A declared header or cookie cannot be satisfied by another source.
			if (spec && (spec->source == QuackapiParamSource::HEADER || spec->source == QuackapiParamSource::COOKIE)) {
				const string required_source = spec->source == QuackapiParamSource::HEADER ? "header" : "cookie";
				if (it != provided.end() && it->second.first != required_source) {
					it = provided.end();
				}
			} else if (spec && !spec->external_name.empty() && !IsPathParam(match.route->pattern, param_name)) {
				it = provided.find(spec->external_name);
				if (it != provided.end() && it->second.first != "query") {
					it = provided.end();
				}
			}
			// Default loc for missing errors: path / header / cookie / query.
			string loc_kind = "query";
			if (IsPathParam(match.route->pattern, param_name)) {
				loc_kind = "path";
			} else if (spec && spec->source == QuackapiParamSource::HEADER) {
				loc_kind = "header";
			} else if (spec && spec->source == QuackapiParamSource::COOKIE) {
				loc_kind = "cookie";
			} else if (body_method && (IsJsonMediaType(media) || (media.empty() && !req.body.empty() &&
			                                                      (req.body[0] == '{' || req.body[0] == '[')))) {
				// An undeclared handler parameter is body-bound for JSON requests;
				// preserve that source for missing/type errors rather than reporting
				// an invented query location.
				loc_kind = "body";
			}
			// A browser sends a form's blank input as an empty value. Only text can be meant to be empty.
			if (it != provided.end() && it->second.first == "body" && it->second.second.empty() && spec &&
			    spec->has_default && is_form && expected.id() != LogicalTypeId::VARCHAR && !uploaded.count(it->first)) {
				it = provided.end();
			}
			// An error names the parameter as the client knows it, not by its name in the SQL.
			auto loc_json = [&]() {
				return ValidationLocJson(loc_kind, spec && loc_kind != "path" && !spec->external_name.empty()
				                                       ? spec->external_name
				                                       : param_name);
			};
			// The value stays where it is, in `provided` or in the route's declaration: it can be a whole upload.
			const string *raw_source = nullptr;
			bool from_default = false;
			bool from_file = false;
			bool has_native_variant_default = false;
			Value native_variant;

			if (it == provided.end()) {
				if (spec && spec->has_default) {
					from_default = true;
					if (spec->default_is_null) {
						named_values[Identifier(param_name)] =
						    BoundParameterData(expected.id() == LogicalTypeId::UNKNOWN ? Value() : Value(expected));
						// Constraints on absent optional NULL: skip (FastAPI).
						continue;
					}
					if (expected.id() == LogicalTypeId::VARIANT) {
						raw_source = &spec->default_raw;
						native_variant = spec->default_variant.DefaultCastAs(LogicalType::VARIANT());
						has_native_variant_default = true;
					} else {
						raw_source = &spec->default_raw;
					}
					// Defaults keep the declared source loc for error shape.
				} else {
					validation_issues.push_back(
					    {is_whole_body && body_method ? "[\"body\"]" : loc_json(), "Field required", "missing"});
					continue;
				}
			} else {
				loc_kind = it->second.first;
				if (explicit_json_nulls.find(param_name) != explicit_json_nulls.end()) {
					// A missing field reaches the default branch above. JSON null reaches
					// here; an unconstrained VARIANT includes null in its value domain.
					// null is a JSON value too.
					const bool variant_nullable =
					    (expected.id() == LogicalTypeId::VARIANT || expected.IsJSONType()) &&
					    !(spec && (spec->has_ge || spec->has_gt || spec->has_le || spec->has_lt ||
					               spec->has_min_length || spec->has_max_length));
					bool null_allowed = (loc_kind == "body" && !match.route->body_schema.empty()) ||
					                    (spec && spec->has_default && spec->default_is_null) || variant_nullable;
					if (!null_allowed) {
						validation_issues.push_back(QuackapiTypeIssue(loc_json(), expected, QuackapiInputKind::OTHER));
						continue;
					}
					named_values[Identifier(param_name)] =
					    BoundParameterData(expected.id() == LogicalTypeId::UNKNOWN ? Value() : Value(expected));
					continue;
				}
				auto file = uploaded.find(it->first);
				from_file = file != uploaded.end();
				raw_source = from_file ? file->second : &it->second.second;
			}
			const string &raw = *raw_source;
			// A field of a JSON body can be a number, true or a list, though `raw` is always text.
			auto input_kind = [&]() {
				auto json_it = loc_kind == "body" ? json_body_values.find(param_name) : json_body_values.end();
				// An empty one stands for a string without escapes (see TryExtractFlatJsonObject).
				return json_it == json_body_values.end() ? QuackapiInputKind::TEXT : QuackapiJsonKind(json_it->second);
			};

			if (loc_kind == "body" && has_validated_typed_body && !body_type_has_variant &&
			    !StringUtil::CIEquals(param_name, "body") &&
			    validated_typed_body.type().id() == LogicalTypeId::STRUCT) {
				// BODY TYPE has read this field already, with the type it declares.
				optional_idx position;
				auto &fields = StructType::GetChildTypes(validated_typed_body.type());
				for (idx_t i = 0; i < fields.size(); i++) {
					if (StringUtil::CIEquals(fields[i].first.GetIdentifierName(), param_name)) {
						position = i;
					}
				}
				if (position.IsValid()) {
					if (!spec) {
						named_values[Identifier(param_name)] =
						    BoundParameterData(StructValue::GetChildren(validated_typed_body)[position.GetIndex()]);
						bound_raw[param_name] = {loc_kind, raw_source};
						continue;
					}
					if (spec->type_name.empty()) {
						expected = fields[position.GetIndex()].second;
					}
				}
			}

			if (expected.id() == LogicalTypeId::BLOB && loc_kind == "body" && req.form.has_file(param_name)) {
				// A file's bytes are what they are; the text form of a BLOB has escapes.
				named_values[Identifier(param_name)] = BoundParameterData(Value::BLOB_RAW(raw));
				continue;
			}

			if (expected.id() == LogicalTypeId::LIST && !from_default) {
				const auto wire_name = spec ? ParamWireName(*spec) : param_name;
				auto values = RepeatedParamValues(req, wire_name, loc_kind, IsFormUrlEncodedMediaType(*route.media),
				                                  IsMultipartMediaType(*route.media) || req.is_multipart_form_data());
				// One value may also spell out the whole list: ?ids=[1,2]. Text may start with a bracket of its own.
				if (!values.empty() && (values.size() > 1 || !StringUtil::StartsWith(values[0], "[") ||
				                        ListType::GetChildType(expected).id() == LogicalTypeId::VARCHAR)) {
					Value list;
					if (BindParamList(spec, values, expected, loc_json(), list, validation_issues)) {
						named_values[Identifier(param_name)] = BoundParameterData(std::move(list));
					}
					continue;
				}
			}

			// Client bytes are not guaranteed valid UTF-8 (query/form/header/
			// cookie decoders pass bytes through). DuckDB's Value(string)
			// throws Invalid Input on invalid UTF-8, which would otherwise
			// escape as a 500 with a serialized-exception body. Probe once
			// here so malformed bytes become a 422 on the parameter that
			// carried them.
			auto token = json_body_values.find(param_name);
			// The body as a whole was checked before, but not the JSON that a string in it holds. Empty: such a string.
			const bool checked = token != json_body_values.end() && !token->second.empty() && token->second[0] != '"';
			QuackapiValidationIssue text_issue {loc_json(), "", ""};
			if (!checked && !CheckText(raw, text_issue)) {
				validation_issues.push_back(std::move(text_issue));
				continue;
			}

			// A parameter without a type of its own is bound as text, and `$x::VARCHAR::INTEGER` or a use that the
			// planner could not type may still round it: refuse 1.5 and 1e2 here. The planner's VARCHAR is otherwise to
			// be believed, and any text is a value of a text column.
			if (!is_exec_sql && !from_file && !route.names->text.count(param_name) &&
			    (expected.id() == LogicalTypeId::UNKNOWN ||
			     (expected.id() == LogicalTypeId::VARCHAR && !expected.IsJSONType() &&
			      route.names->text_then_cast.count(param_name))) &&
			    !(spec && !spec->type_name.empty())) {
				// If raw is not a strict integer but DuckDB would accept it as
				// INTEGER (float/scientific/hex-ish), reject so execute-time
				// `$param::INTEGER` cannot round. Plain non-numeric strings
				// ("abc") still reach execute and become 422 with the real name.
				// A value that is only ever read as text, or the contents of a file, may well say "1.5".
				// The 5.0 of a JSON body is a whole number, as in FastAPI.
				if (!raw.empty() && !QuackapiIsWholeNumber(raw) &&
				    !(input_kind() == QuackapiInputKind::NUMBER && QuackapiIsWholeValue(raw))) {
					// Only number-like non-integers (a digit and a non-digit) are rejected, so look
					// for those first: the cast below copies the value, which may be a whole upload.
					// Pure text like "abc" fails the cast anyway and is left for later.
					// A number starts, after any spaces, with a digit, a sign or a point; nothing else
					// casts to INTEGER, which settles most text in one look.
					idx_t first = 0;
					while (first < raw.size() && StringUtil::CharacterIsSpace(raw[first])) {
						first++;
					}
					const bool number_like =
					    first < raw.size() && (StringUtil::CharacterIsDigit(raw[first]) || raw[first] == '-' ||
					                           raw[first] == '+' || raw[first] == '.');
					unsigned digits = 0;
					unsigned others = 0;
					if (number_like) {
						// No early exit, so the compiler checks many bytes at a time.
						for (unsigned char c : raw) {
							const unsigned digit = static_cast<unsigned char>(c - '0') < 10;
							digits |= digit;
							others |= !digit & (c != '-') & (c != '+');
						}
					}
					const bool has_digit = digits != 0;
					const bool has_non_digit = others != 0;
					Value as_int;
					string cerr;
					if (has_digit && has_non_digit &&
					    QuackapiTryCast(Value(raw), LogicalType::INTEGER, as_int, &cerr)) {
						validation_issues.push_back(
						    QuackapiTypeIssue(loc_json(), LogicalType::INTEGER, input_kind(), raw));
						continue;
					}
				}
			}

			// BODY TYPE reuses the complete native transform already validated for
			// this request before binding $body. Individual $field values still bind
			// from extracted JSON text and use their prepared types.
			if (param_name == "body" && !match.route->body_type.empty() &&
			    (expected.id() == LogicalTypeId::STRUCT || expected.id() == LogicalTypeId::LIST ||
			     expected.id() == LogicalTypeId::MAP || (body_type_has_variant && has_validated_typed_body))) {
				Value typed_body = validated_typed_body;
				if (!has_validated_typed_body) {
					string err_json;
					bool transformed =
					    body_type_has_variant
					        ? TransformVariantTypedBody(con, match.route->body_type, raw, typed_body, err_json)
					        : TransformTypedBody(con, qa_state.HandlerCache(), catalog_stamp, match.route->body_type,
					                             raw, typed_body, err_json);
					if (!transformed) {
						SetJson(res, 422, err_json);
						finish();
						return true;
					}
				}
				if (expected.id() != LogicalTypeId::UNKNOWN && typed_body.type() != expected) {
					Value casted;
					string cast_error;
					if (!QuackapiTryCast(typed_body, expected, casted, &cast_error)) {
						SetJson(res, 422,
						        ValidationErrorJson("body", "body", "BODY TYPE does not match handler parameter type",
						                            "value_error"));
						finish();
						return true;
					}
					typed_body = casted;
				}
				named_values[Identifier(param_name)] = BoundParameterData(typed_body);
				continue;
			}

			bool has_native_variant = false;
			if (expected.id() == LogicalTypeId::VARIANT && loc_kind == "body") {
				auto json_it = json_body_values.find(param_name);
				if (json_it != json_body_values.end()) {
					if (!json_variant_extension_loaded) {
						auto load = con.Query("LOAD json");
						if (load->HasError()) {
							validation_issues.push_back({loc_json(), "JSON extension unavailable", "value_error"});
							continue;
						}
						json_variant_extension_loaded = true;
					}
					try {
						// Empty stands for a string without escapes (see TryExtractFlatJsonObject).
						auto json_value = Value(json_it->second.empty() ? "\"" + raw + "\"" : json_it->second)
						                      .CastAs(*con.context, LogicalType::JSON());
						native_variant = QuackapiCastJson(*con.context, json_value, LogicalType::VARIANT(), false);
						has_native_variant = true;
					} catch (std::exception &) {
						validation_issues.push_back({loc_json(), "Input should be valid JSON", "json_invalid"});
						continue;
					}
				}
			}
			if (expected.id() == LogicalTypeId::VARIANT && !has_native_variant) {
				if (has_native_variant_default) {
					has_native_variant = true;
				} else {
					try {
						native_variant = Value(raw).CastAs(*con.context, LogicalType::VARIANT());
						has_native_variant = true;
					} catch (std::exception &) {
						validation_issues.push_back(QuackapiTypeIssue(loc_json(), expected, input_kind(), raw));
						continue;
					}
				}
			}
			Value value;
			if (has_native_variant) {
				value = native_variant;
			} else {
				auto json_it = loc_kind == "body" ? json_body_values.find(param_name) : json_body_values.end();
				const bool in_json = json_it != json_body_values.end();
				// Empty stands for a string without escapes (see TryExtractFlatJsonObject).
				const bool json_string = in_json && (json_it->second.empty() || json_it->second[0] == '"');
				QuackapiValidationIssue issue;
				if (expected.IsJSONType() && in_json && !is_whole_body) {
					// The token itself, so that "12" stays a string and 12 a number.
					value = Value(json_it->second.empty() ? "\"" + raw + "\"" : json_it->second).WithType(expected);
				} else if (expected.IsJSONType() && is_whole_body) {
					// The whole body can be large, and whatever reads it says when it is not JSON.
					value = Value(raw);
				} else if (expected.IsNested() && in_json && !json_string) {
					// Read a nested value as the JSON it is. DuckDB's text form of a list or struct has other escapes.
					if (!QuackapiReadJson(*con.context, std::move(json_it->second), expected, loc_json(), value,
					                      validation_issues)) {
						continue;
					}
				} else if (from_default && !QuackapiCastText(raw, expected, value, issue)) {
					// CREATE ROUTE checks a default, but not one that was saved by an older version.
					if (!QuackapiTryCast(Value(raw), expected, value)) {
						validation_issues.push_back({loc_json(), issue.message, issue.type});
						continue;
					}
				} else if (!from_default) {
					// ?ids=[1,2.5] spells a list out as JSON does.
					vector<QuackapiValidationIssue> nested;
					if (expected.IsNested()) {
						nested = QuackapiNestedIssues(raw, expected, loc_json(), false);
					}
					if (nested.empty() && !QuackapiCastText(raw, expected, value, issue, input_kind())) {
						nested.push_back({loc_json(), issue.message, issue.type});
					}
					if (!nested.empty()) {
						validation_issues.insert(validation_issues.end(), nested.begin(), nested.end());
						continue;
					}
				}
			}

			// GE, MIN_LENGTH, PATTERN and the others. A default is the author's own value, as in FastAPI:
			// DEFAULT '' MIN_LENGTH 3 is an optional search text.
			if (spec && !from_default) {
				const auto issues_before = validation_issues.size();
				string message, error_type;
				if (value.type().id() == LogicalTypeId::LIST || value.type().id() == LogicalTypeId::ARRAY) {
					if (value.type().id() == LogicalTypeId::LIST &&
					    !CheckItemCount(*spec, ListValue::GetChildren(value).size(), message, error_type)) {
						validation_issues.push_back({loc_json(), message, error_type});
					} else {
						CheckElements(*spec, value, loc_json(), validation_issues);
					}
				} else if (!CheckParamConstraints(*spec, raw,
				                                  has_native_variant ? VariantValue::GetValue(native_variant) : value,
				                                  message, error_type, has_native_variant)) {
					validation_issues.push_back({loc_json(), message, error_type});
				}
				if (validation_issues.size() > issues_before) {
					continue;
				}
			}

			named_values[Identifier(param_name)] = BoundParameterData(std::move(value));
			bound_raw[param_name] = {loc_kind, raw_source};
		}
		for (idx_t i = used_names; i < names.size(); i++) {
			named_values.erase(Identifier(names[i].get()));
			bound_raw.erase(names[i].get());
		}
		if (match.route->forbid_extra) {
			FindExtraInputs(req, run.received.get(), route, *match.route, named_parameters,
			                CredentialParameter(*db, match.route->require_auth), validation_issues);
		}
		if (!validation_issues.empty()) {
			// Report them in the order the route declares its parameters, then by name.
			auto position = [&](const QuackapiValidationIssue &issue) {
				idx_t index = 0;
				for (auto &param : match.route->params) {
					auto named = [&](const string &name) {
						return !name.empty() &&
						       StringUtil::Contains(issue.loc_json, ",\"" + QuackapiJsonEscape(name) + "\"");
					};
					if (named(param.name) || named(param.external_name)) {
						break;
					}
					index++;
				}
				return std::make_pair(index, index == match.route->params.size() ? issue.loc_json : string());
			};
			std::stable_sort(validation_issues.begin(), validation_issues.end(),
			                 [&](const QuackapiValidationIssue &left, const QuackapiValidationIssue &right) {
				                 return position(left) < position(right);
			                 });
			SetJson(res, 422, QuackapiValidationErrorsJson(validation_issues));
			finish();
			return true;
		}

		// The SQL route delegates the body value to a dynamic SQL function. Validate
		// it locally first so remote parser/binder failures cannot become 200 []
		// when the delegate reports an empty result instead of an error.
		if (match.route->pattern == "/sql" && !exec_route) {
			auto sql_it = provided.find("sql");
			if (sql_it != provided.end()) {
				string sql_error;
				if (!ValidateRequestSql(con, sql_it->second.second, sql_error)) {
					SetJson(res, 422, ValidationErrorJson("body", "sql", sql_error, "value_error"));
					finish();
					return true;
				}
			}
		}

		route.named_values = &named_values;
		route.bound_raw = &bound_raw;
		if (!match.route->async_queue.empty()) {
			return SubmitJob(run, route);
		}
		return ExecuteRouteHandler(run, route);
	}
}

static void AppendCacheKey(string &key, const string &part) {
	key += std::to_string(part.size());
	key += ':';
	key += part;
}

//! Everything the answer depends on, apart from the data. Values are written with their types, claims included.
static string AnswerCacheKey(const string &tenant, const QuackapiRoute &route, const string &handler_sql,
                             BodyFormat format, const QuackapiCatalogStamp &stamp,
                             const identifier_map_t<BoundParameterData> &values) {
	string key;
	AppendCacheKey(key, tenant);
	AppendCacheKey(key, route.name);
	AppendCacheKey(key, handler_sql);
	key += StringUtil::Format("%d,%d,%d,", static_cast<int>(format), route.status, route.empty_status);
	AppendCacheKey(key, route.response_envelope);
	AppendCacheKey(key, route.empty_body);
	// A view, a macro or a whole database may have been replaced by another of the same name.
	AppendCacheKey(key, stamp.default_database.GetIdentifierName());
	for (auto &version : stamp.versions) {
		key += StringUtil::Format("%llu.%llu,", version.first, version.second);
	}
	vector<std::pair<string, string>> parts;
	for (auto &value : values) {
		MemoryStream stream;
		BinarySerializer::Serialize(value.second.GetValue(), stream);
		parts.emplace_back(StringUtil::Lower(value.first.GetIdentifierName()),
		                   string(const_char_ptr_cast(stream.GetData()), stream.GetPosition()));
	}
	std::sort(parts.begin(), parts.end());
	for (auto &part : parts) {
		AppendCacheKey(key, part.first);
		AppendCacheKey(key, part.second);
	}
	return key;
}

//! Whether the BEFORE middleware may have left something on the request's connection that changes what the handler
//! returns, such as a variable, a setting or a temporary table.
static bool MiddlewareMayChangeSession(Connection &con, DatabaseInstance &db, const string &group) {
	for (auto &middleware : QuackapiMiddlewareRegistry::Get(db).Snapshot(QuackapiMiddlewarePhase::BEFORE, group)) {
		for (auto &statement : con.ExtractStatements(middleware.handler_sql)) {
			switch (statement->type) {
			case StatementType::SELECT_STATEMENT:
			case StatementType::INSERT_STATEMENT:
			case StatementType::UPDATE_STATEMENT:
			case StatementType::DELETE_STATEMENT:
			case StatementType::MERGE_INTO_STATEMENT:
				break;
			default:
				return true;
			}
		}
	}
	return false;
}

static void SetCacheHeaders(quackapi_httplib::Response &res, const QuackapiRoute &route, const string &etag,
                            const char *outcome) {
	if (!res.has_header("ETag")) {
		res.set_header("ETag", etag);
	}
	res.set_header("X-Cache", outcome);
	if (!res.has_header("Cache-Control")) {
		// Browsers and proxies may keep it, but ask each time; the answer to that is a short 304.
		res.set_header("Cache-Control", route.require_auth.empty() ? "no-cache" : "private, no-cache");
	}
}

//! Runs in place of the finish step while a claim is held: keeps the answer the handler gave, then finishes.
static void KeepAnswer(void *argument) {
	auto &run = *static_cast<QuackapiRequestRun *>(argument);
	auto claim = std::move(run.cache_claim);
	run.finish_step = claim->next_step;
	run.finish_argument = claim->next_argument;
	auto &res = run.res;
	// A cookie is for one client only.
	if (res.status >= 200 && res.status < 300 && !res.has_header("Set-Cookie")) {
		auto &answer = claim->answer;
		answer->status = res.status;
		for (auto &header : res.headers) {
			answer->headers.emplace_back(header.first, header.second);
		}
		answer->body = res.body;
		answer->etag = QuackapiMakeETag(res.body);
		// The time counts from now: an answer that takes longer to make than it is kept would never be used.
		answer->created_at = Timestamp::GetCurrentTimestamp();
		answer->created = std::chrono::steady_clock::now();
		if (run.match.route->cache_ttl_ms > 0) {
			answer->expires = answer->created + std::chrono::milliseconds(run.match.route->cache_ttl_ms);
		}
		SetCacheHeaders(res, *run.match.route, answer->etag, "MISS");
		claim->cache.Publish(claim->key, answer, claim->max_bytes);
		claim->published = true;
	} else {
		// A request that was stopped says nothing about what the next one would get.
		claim->not_kept = !QuackapiServingScope::Cancelled() && res.status != 504 &&
		                  !(run.req.is_connection_closed && run.req.remote_port >= 0 && run.req.is_connection_closed());
	}
	claim.reset();
	run.finish_step(run.finish_argument);
}

//! Answers from the response cache, or arranges for the handler's answer to be kept. True: `run.res` is the answer.
bool QuackapiHttpServer::AnswerFromCache(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	auto &res = run.res;
	auto &con = *route.con;
	auto &match = run.match;
	auto &cache = run.state->ResponseCache();
	auto &deadline = *route.deadline;
	const bool has_policy =
	    route.upload_fields ? !route.upload_handler_was_routes : *route.handler_sql != match.route->handler_sql;
	// A policy may read who is allowed what from a table, so its answers never outlive a change.
	const bool until_change = match.route->cache_ttl_ms == 0 || has_policy;

	Value setting;
	int64_t max_bytes = QuackapiResponseCache::DEFAULT_MAX_BYTES;
	if (con.context->TryGetCurrentSetting("quackapi_cache_max_bytes", setting) && !setting.IsNull()) {
		max_bytes = setting.GetValue<int64_t>();
	}
	auto &stamp = *route.catalog_stamp;
	if (!stamp.valid) {
		stamp = QuackapiHandlerCache::Stamp(con);
	}
	if (max_bytes <= 0 || (until_change && !stamp.valid) ||
	    MiddlewareMayChangeSession(con, *run.db, match.route->group_name)) {
		res.set_header("X-Cache", "BYPASS");
		return false;
	}

	auto key = AnswerCacheKey(QuackapiGetTenant(*con.context), *match.route, *route.handler_sql, *route.body_format,
	                          stamp, *route.named_values);
	if (!match.route->page_keys.empty()) {
		// The Link header repeats the query string.
		AppendCacheKey(key, run.req.target);
	}
	const auto started = std::chrono::steady_clock::now();
	bool claimed = false;
	auto answer = cache.FindOrClaim(
	    key,
	    [&]() {
		    // A request made by another one's SQL may be waited for by the very request it would wait for.
		    return options.nesting.depth > 0 || deadline.Expired() || deadline.Disconnected() ||
		           std::chrono::steady_clock::now() - started > QUACKAPI_CACHE_WAIT;
	    },
	    claimed);
	if (answer) {
		res.status = answer->status;
		for (auto &header : answer->headers) {
			res.set_header(header.first, header.second);
		}
		res.body = answer->body;
		SetCacheHeaders(res, *match.route, answer->etag, "HIT");
		res.set_header("Age", std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
		                                         std::chrono::steady_clock::now() - answer->created)
		                                         .count()));
		return true;
	}
	if (!claimed) {
		res.set_header("X-Cache", "MISS");
		return false;
	}

	auto claim = make_uniq<QuackapiCacheClaim>(cache, std::move(key));
	auto &draft = *claim->answer;
	if (until_change) {
		auto reads = QuackapiReadSet::Of(con, *route.handler_sql, *route.named_values);
		if (!reads.complete || !reads.untracked.empty()) {
			claim->not_kept = true;
			res.set_header("X-Cache", "BYPASS");
			return false;
		}
		draft.until_change = true;
		draft.clock = run.cache_clock;
		draft.tables = std::move(reads.tables);
	}
	draft.route = match.route->name;
	claim->max_bytes = NumericCast<idx_t>(max_bytes);
	claim->next_step = run.finish_step;
	claim->next_argument = run.finish_argument;
	run.cache_claim = std::move(claim);
	run.finish_step = KeepAnswer;
	run.finish_argument = &run;
	return false;
}

//! What DuckDB's Query() and Execute() do with a submitted statement, but at rest while DuckDB's threads work for it.
//! Query() and Execute() look for work without a pause then, which costs a whole core for each request whose handler
//! waits for another server.
static unique_ptr<QueryResult> CompleteAtRest(unique_ptr<QueryResult> result) {
	result->Materialize();
	while (!result->HasError()) {
		const auto state = result->ExecuteTask();
		if (IsTerminal(state)) {
			break;
		}
		if (state != QueryResultState::NOT_READY) {
			result->WaitForTask();
		}
	}
	result->Complete();
	return result;
}

//! Runs a handler that changes data, writes the response, and only then commits, so that an answer that cannot be made
//! or sent undoes the change. An error in the result comes from the handler or the commit, and nothing is written.
unique_ptr<QueryResult> QuackapiHttpServer::AnswerThenCommit(QuackapiRequestRun &run, QuackapiRouteRun &route,
                                                             const std::function<unique_ptr<QueryResult>()> &execute) {
	auto &res = run.res;
	run.stages.Enter(QuackapiStage::EXECUTE);
	QuackapiHandlerTransaction transaction(run, *route.con);
	auto result = execute();
	if (result->HasError()) {
		return result;
	}
	unique_ptr<QuackapiDirectResult> direct;
	route.result = &result;
	route.direct = &direct;
	const auto headers = res.headers;
	WriteRouteResponse(run, route);
	if (AnswerWillBeSent(run, options)) {
		try {
			route.con->Commit();
			run.committed = true;
		} catch (std::exception &ex) {
			// Another run may still succeed, so the response has to be as it was.
			res.headers = headers;
			res.body.clear();
			run.handler_answered = false;
			run.own_answer = false;
			return make_uniq<QueryResult>(ErrorData(ex));
		}
	} else {
		run.undone = run.handler_answered;
	}
	route.answered = true;
	return result;
}

static bool AnswerBadRows(QuackapiRequestRun &run, const QuackapiServeOptions &options) {
	auto &route = *run.match.route;
	if (!run.received || !route.body_rows || run.live_request.Cancelled() || TimeIsUp(run, options)) {
		return false;
	}
	try {
		QuackapiBodyFormat format;
		if (!QuackapiFindBodyFormat(route, ContentTypeMedia(CollectHeaders(run.req)), format)) {
			return false;
		}
		// The request's own connection may be in a failed transaction.
		Connection con(*run.db);
		if (run.auth_result) {
			QuackapiEnterTenant(con, run.auth_result->tenant_database);
		}
		const auto elapsed =
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - run.t0).count();
		QuackapiQueryDeadline deadline(con, std::max<int64_t>(1, QueryTimeoutMs(run, options) - elapsed));
		run.live_request.Querying(deadline);
		const auto columns = QuackapiParseBodyColumns(route.body_columns);
		QuackapiFileBody body(run.received->Files()[0], format);
		auto issues = body.Open(con, columns, NumericCast<idx_t>(run.req.payload_max_length));
		if (issues.empty()) {
			issues = body.FindBadRows(con, columns);
		}
		if (issues.empty()) {
			return false;
		}
		SetJson(run.res, 422, QuackapiValidationErrorsJson(issues));
		return true;
	} catch (std::exception &) {
		return false;
	}
}

//! Whether `run.policed_sql` lacks a policy that holds by now. A client decides how long it takes to send its body, and
//! a reload goes on without a request that has run for a second: a view of the handler can then read other tables than
//! when the policies were applied.
static bool PoliciesHaveChanged(const QuackapiRequestRun &run, const QuackapiRouteRun &route) {
	if (run.policed_sql.empty() || (!run.waited_for_body && !QuackapiRequestDefinitions::CatalogMoved())) {
		return false;
	}
	const QuackapiLiveDefinitions live;
	bool denied = false;
	string error;
	return RewriteHandlerWithPolicies(*run.db, run.match.route->handler_sql, *route.authenticated, denied, error,
	                                  route.auth_result->tenant_database) != run.policed_sql ||
	       denied || !error.empty();
}

//! Runs the handler.
bool QuackapiHttpServer::ExecuteRouteHandler(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	run.stages.Enter(QuackapiStage::EXECUTE);
	if (PoliciesHaveChanged(run, route)) {
		SetJson(run.res, 503, "{\"detail\":\"The API has changed. Send the request again\"}");
		run.finish_step(run.finish_argument);
		return true;
	}
	auto &req = run.req;
	auto &res = run.res;
	auto &rows_out = run.rows_out;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};
	auto &match = run.match;
	auto &handler_sql = *route.handler_sql;
	auto &exec_param = *route.exec_param;
	auto &exec_route = *route.exec_route;
	auto &con = *route.con;
	auto &deadline = *route.deadline;
	auto &signature = *route.signature;
	auto &prepared = *route.prepared;
	auto &body_format = *route.body_format;
	auto &named_values = *route.named_values;
	auto &bound_raw = *route.bound_raw;
	auto &transaction = *route.transaction;
	{
		auto stop_retrying = [&]() {
			return StopsRetrying(route);
		};
		auto run_handler = [&](bool changes_data, const std::function<unique_ptr<QueryResult>()> &execute) {
			if (!changes_data || run.in_transaction) {
				// A conflict has already spoiled a transaction of the caller, so a second run in it would only fail
				// again.
				return QuackapiExecuteHandler(con, handler_sql, named_values, execute,
				                              [&]() { return run.in_transaction || stop_retrying(); });
			}
			return QuackapiExecuteHandler(
			    con, handler_sql, named_values, [&]() { return AnswerThenCommit(run, route, execute); }, stop_retrying);
		};
		unique_ptr<QueryResult> result;
		// The error says Postgres never got past BEGIN. DuckDB may have run other parts of the handler by then,
		// so only repeat one that has no other parts, or a method HTTP lets anyone repeat.
		const auto attempted = QuackapiKeptConnections::Clock::now();
		auto repeat_when_lost = [&](bool repeatable, const std::function<void()> &attempt) {
			for (idx_t retry = 0; retry < MAX_LOST_CONNECTION_RETRIES && repeatable && result && result->HasError() &&
			                      !stop_retrying() && LostIdlePostgresConnection(result->GetError());
			     retry++) {
				attempt();
			}
			// A column was renamed or dropped in the other database. DuckDB remembers its tables as they were.
			if (repeatable && result && result->HasError() && !stop_retrying() &&
			    StringUtil::Contains(result->GetError(), "Failed to prepare") &&
			    StringUtil::Contains(result->GetError(), "does not exist") &&
			    run.state->KeptConnections().ForgetTables(*run.db, attempted)) {
				attempt();
			}
		};
		const bool may_repeat = !run.in_transaction && (req.method == "GET" || req.method == "HEAD");
		unique_ptr<QuackapiDirectResult> direct;
		if (match.route->cache && AnswerFromCache(run, route)) {
			finish();
			return true;
		}
		if (match.route->stream && server && !exec_route) {
			// The rows are read on a connection of their own, because they outlive this call.
			transaction.Rollback();
			bool answered = false;
			auto stream_rows = [&]() {
				try {
					StreamRouteRows(run, route);
					answered = true;
					result.reset();
				} catch (std::exception &ex) {
					result = make_uniq<QueryResult>(ErrorData(ex));
				}
			};
			stream_rows();
			repeat_when_lost(may_repeat, stream_rows);
			if (answered) {
				return true;
			}
		} else if (exec_route) {
			// The request's SQL is client input: any statement failure is a 422
			// on the parameter that carried it, and later statements never run.
			auto sql_it = bound_raw.find(exec_param);
			if (sql_it == bound_raw.end()) {
				SetJson(res, 422,
				        ValidationErrorJson(ReadsBody(req.method) ? "body" : "query", exec_param, "Field required",
				                            "missing"));
				finish();
				return true;
			}
			run.execution_path = QuackapiExecutionPath::REQUEST_SQL;
			if (IsPlainExecRoute(*match.route, body_format)) {
				// The same code quackapi_selfdispatch() runs, so a receipt reads the same either way.
				auto response = QuackapiExecSql(
				    con, *sql_it->second.second, NumericCast<idx_t>(options.max_response_bytes), deadline,
				    sql_it->second.first, exec_param, [&deadline]() { return deadline.Disconnected(); });
				rows_out = NumericCast<int64_t>(response.rows);
				ApplyExecResponse(res, std::move(response));
				if (AcceptPicksFormat(*match.route)) {
					QuackapiAddVary(res, "Accept");
				}
				finish();
				return true;
			}
			string exec_error;
			const bool exec_ok = ExecuteRequestSql(con, *sql_it->second.second, result, exec_error, [&deadline]() {
				return deadline.Expired() || deadline.Disconnected();
			});
			if (!exec_ok) {
				if (deadline.Expired()) {
					SetJson(res, 504, "{\"detail\":\"Query execution deadline exceeded\"}");
				} else {
					SetJson(res, 422, ValidationErrorJson(sql_it->second.first, exec_param, exec_error, "value_error"));
				}
				finish();
				return true;
			}
		} else if (QuackapiScript::Is(handler_sql)) {
			transaction.Rollback();
			run.execution_path = QuackapiExecutionPath::PLANNED;
			auto script = QuackapiScript::Parse(handler_sql);
			auto run_script = [&]() {
				result =
				    run_handler(script.changes_data, [&]() { return QuackapiRunScript(con, script, named_values); });
			};
			run_script();
			repeat_when_lost(may_repeat, run_script);
		} else if (!route.table_read_back->empty()) {
			run.execution_path = QuackapiExecutionPath::PLANNED;
			result = run_handler(true, [&]() {
				return QuackapiRunTableWrite(con, handler_sql, *route.table_read_back, named_values,
				                             route.auth_result->claims);
			});
		} else if (signature) {
			auto execute = [&]() {
				QueryParameters parameters;
				parameters.statement_args = named_values;
				return CompleteAtRest(con.context->Submit(signature->statement->Copy(), parameters));
			};
			auto plan_and_run = [&]() {
				run.execution_path = QuackapiExecutionPath::PLANNED;
				result = run_handler(QuackapiChangesData(*signature->statement), execute);
			};
			// The columnar formats serialize a whole query result.
			if (signature->direct && body_format != BodyFormat::ARROW && body_format != BodyFormat::PARQUET) {
				bool applicable = true;
				direct = QuackapiDirectSelect::TryRun(con, *signature->statement, named_values, applicable);
				if (!applicable) {
					signature->direct = false;
				}
				if (direct && direct->error.HasError()) {
					result = make_uniq<QueryResult>(std::move(direct->error));
					direct.reset();
				}
			}
			if (direct) {
				run.execution_path =
				    direct->IsLookup() ? QuackapiExecutionPath::INDEX_LOOKUP : QuackapiExecutionPath::DIRECT;
				transaction.Commit();
			} else {
				transaction.Rollback();
			}
			if (signature->postgres_call) {
				run.execution_path = QuackapiExecutionPath::POSTGRES;
				result =
				    signature->postgres_call->TryExecute(con, named_values, &run.state->KeptConnections(), &open_files);
				if (!result && (deadline.Expired() || deadline.Disconnected())) {
					result = make_uniq<QueryResult>(ErrorData(InterruptException()));
				}
			}
			if (!result && !direct) {
				plan_and_run();
			}
			repeat_when_lost(!direct && (signature->postgres_call || may_repeat), plan_and_run);
			if (result && result->HasError() && !QuackapiIsWriteConflict(result->GetErrorObject()) &&
			    !deadline.Expired() && !deadline.Disconnected()) {
				// Planning and execution now fail in one place. A handler that cannot be
				// planned without values either is broken, whatever the client sent.
				auto recheck = con.Prepare(handler_sql);
				if (recheck->HasError()) {
					if (AnswerBadRows(run, options)) {
						// Nothing left to do.
					} else if (ArrowBodyDoesNotFit(con, *match.route, handler_sql)) {
						SetJson(res, 422,
						        ValidationErrorJsonBody(ValueErrorText(options, recheck->GetError()), "value_error"));
					} else {
						SetInternalError(options, res, recheck->GetError());
					}
					finish();
					return true;
				}
			}
		} else {
			run.execution_path = QuackapiExecutionPath::REPLANNED;
			auto run_prepared = [&]() {
				result = run_handler(QuackapiChangesData(handler_sql), [&]() -> unique_ptr<QueryResult> {
					return CompleteAtRest(prepared->Submit(named_values));
				});
			};
			run_prepared();
			repeat_when_lost(may_repeat, [&]() {
				// Prepared again, because its tables may have changed.
				auto again = con.Prepare(handler_sql);
				if (again->HasError()) {
					result = make_uniq<QueryResult>(again->GetErrorObject());
					return;
				}
				prepared = std::move(again);
				run_prepared();
			});
		}
		if (route.answered) {
			finish();
			return true;
		}
		if (run.in_transaction) {
			run.ran = {{handler_sql, named_values}};
			if (result && result->HasError()) {
				run.handler_error = result->GetErrorObject();
			}
		}
		if (result && result->HasError()) {
			// Preserve the status mapping while returning DuckDB's diagnostic so clients can fix bad input.
			// - Conversion errors → 422 with recovered param name (not "_")
			// - LIMIT/OFFSET negative → empty 200 [] (FastAPI unconstrained int)
			// - Other binder/invalid-input from values → 422
			// - Another transaction wrote the same rows first → 409
			// - True handler bugs → 500 with DuckDB's diagnostic
			auto err = result->GetError();
			auto err_lower = StringUtil::Lower(err);
			bool conversion = StringUtil::Contains(err_lower, "conversion error") ||
			                  StringUtil::Contains(err_lower, "could not convert string");
			bool limit_neg = StringUtil::Contains(err_lower, "limit/offset cannot be negative") ||
			                 StringUtil::Contains(err_lower, "limit cannot be negative") ||
			                 StringUtil::Contains(err_lower, "offset cannot be negative");

			int table_status = 0;
			string table_error;
			const bool write_conflict = QuackapiIsWriteConflict(result->GetErrorObject());
			// With hide_errors a constraint is for SetHandlerError, which has words of its own for it.
			const bool table_error_shown =
			    !options.edge.hide_errors || result->GetErrorType() != ExceptionType::CONSTRAINT;
			if (match.route->table_api && !write_conflict && table_error_shown &&
			    QuackapiTableError(*result, table_status, table_error)) {
				SetJson(res, table_status, std::move(table_error));
			} else if (write_conflict) {
				if (!run.in_transaction) {
					SetWriteConflict(res, err);
				}
			} else if (SetHandlerError(options, res, result->GetErrorObject()) || AnswerBadRows(run, options)) {
				// Nothing left to do.
			} else if (limit_neg) {
				// FastAPI returns [] for limit=-1 without ge constraint; never 500.
				fprintf(stderr, "quackapi: client limit/offset negative → []: %s\n", err.c_str());
				SetJson(res, 200, "[]");
			} else if ((conversion || StringUtil::Contains(err, "Arrow map contains ")) && match.route->body_rows) {
				// The parameters were converted before the handler ran, so this is a value in the body. DuckDB does
				// not call a map with a key twice a conversion error.
				fprintf(stderr, "quackapi: body conversion at execute: %s\n", err.c_str());
				SetJson(res, 422, ValidationErrorJsonBody(ValueErrorText(options, err), "value_error"));
			} else if (conversion || StringUtil::Contains(err_lower, "invalid input") ||
			           StringUtil::Contains(err_lower, "binder error") ||
			           StringUtil::Contains(err_lower, "out of range")) {
				QuackapiValidationIssue issue;
				if (FindRefusedValue(result->GetErrorObject(), *match.route, bound_raw, options.edge.hide_errors,
				                     issue)) {
					fprintf(stderr, "quackapi: client input refused at execute: %s\n", err.c_str());
					SetJson(res, 422, QuackapiValidationErrorsJson({issue}));
				} else {
					// No value of the client is part of the failure, so it is the handler's own.
					SetInternalError(options, res, err);
				}
			} else {
				SetInternalError(options, res, err);
			}
			finish();
			return true;
		}

		route.result = &result;
		route.direct = &direct;
		return WriteRouteResponse(run, route);
	}
}

//! Answers a WITH (stream := true) route while DuckDB is still producing its rows. Throws when the handler fails
//! before the first of them.
void QuackapiHttpServer::StreamRouteRows(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	auto &res = run.res;
	auto &match = run.match;
	run.execution_path = QuackapiExecutionPath::PLANNED;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};
	if (open_streams.fetch_add(1) >= stream_limit) {
		open_streams.fetch_sub(1);
		SetJson(res, 503, "{\"detail\":\"Too many open streams\"}");
		finish();
		return;
	}
	// Leaves with the last copy of the content provider, or right here when there is none.
	shared_ptr<void> place(nullptr, [this](void *) { open_streams.fetch_sub(1); });
	// Its own connection, because the rows outlive this call.
	auto stream_con = make_shared_ptr<Connection>(*run.db);
	stream_con->context->registered_state->GetOrCreate<QuackapiHttpRequestState>("quackapi.http_request");
	QuackapiSetServingBudget(*stream_con, QueryTimeoutMs(run, options), options.max_response_bytes);
	QuackapiSetNesting(*stream_con, options.nesting);
	QuackapiEnterTenant(*stream_con, QuackapiGetTenant(*route.con->context));
	if (match.route->body_rows) {
		QuackapiCopyRequestBody(*route.con, *stream_con);
	}
	if (run.received) {
		QuackapiSetReceivedBody(*stream_con, run.received);
	}
	string first;
	shared_ptr<QuackapiRowStream> rows;
	bool more;
	bool bodyless = false;
	{
		QuackapiQueryDeadline first_rows(*stream_con, QueryTimeoutMs(run, options));
		run.live_request.Querying(first_rows);
		if (*route.body_format == BodyFormat::ARROW) {
			rows = make_shared_ptr<QuackapiArrowStream>(stream_con, *route.handler_sql, *route.named_values);
		} else if (*route.body_format == BodyFormat::JSON) {
			rows = make_shared_ptr<QuackapiJsonStream>(stream_con, *route.handler_sql, *route.named_values);
		} else {
			const auto format = *route.body_format == BodyFormat::CSV   ? QuackapiRowFormat::CSV
			                    : *route.body_format == BodyFormat::SSE ? QuackapiRowFormat::EVENT
			                                                            : QuackapiRowFormat::JSON_OBJECT;
			rows = make_shared_ptr<QuackapiTextStream>(stream_con, *route.handler_sql, *route.named_values, format);
		}
		if (!match.route->returns.empty() &&
		    !QuackapiAnswersReturns(match.route->returns, {rows->Names(), rows->Types()})) {
			throw InvalidInputException("Route %s no longer answers the columns its RETURNS declares",
			                            match.route->name);
		}
		rows->SetCheck([returns = match.route->returns, columns = rows->Control().DataColumns()](DataChunk &chunk) {
			QuackapiCheckNotNull(returns, columns, chunk);
		});
		more = rows->Next(first);
		const auto status = rows->Control().Status(match.route->status);
		if (rows->Control().DataColumns().empty() || status == 204 || status == 304) {
			// An answer without a body. The handler still runs to its end, for what it writes.
			while (more) {
				first.clear();
				more = rows->Next(first);
			}
			bodyless = true;
		}
	}
	run.rows_out = NumericCast<int64_t>(rows->RowCount());
	if (rows->RowCount() == 0 && match.route->empty_status != 0) {
		SetJson(res, match.route->empty_status, EmptyResultBody(*match.route));
		finish();
		return;
	}
	res.status = rows->Control().Status(match.route->status);
	for (auto &header : rows->Control().Headers()) {
		res.set_header(header.first, header.second);
	}
	if (bodyless) {
		run.handler_answered = true;
		run.own_answer = rows->Control().Status(0) != 0;
		finish();
		return;
	}
	if (*route.body_format == BodyFormat::SSE) {
		if (!res.has_header("Cache-Control")) {
			res.set_header("Cache-Control", "no-cache");
		}
		// Tells nginx to pass each event on at once.
		if (!res.has_header("X-Accel-Buffering")) {
			res.set_header("X-Accel-Buffering", "no");
		}
	}
	if (AcceptPicksFormat(*match.route)) {
		QuackapiAddVary(res, "Accept");
	}
	SendInPieces(run, std::move(rows), std::move(place), std::move(first), more);
}

//! Sends `first`, and then what `source` makes for as long as there is `more`, without holding the whole answer. The
//! caller has set the status and headers and made the first piece, so that a failure up to there gets an answer of its
//! own. `place` is let go once the answer has been sent or dropped.
void QuackapiHttpServer::SendInPieces(QuackapiRequestRun &run, shared_ptr<QuackapiBodySource> source,
                                      shared_ptr<void> place, string first, bool more) {
	auto &req = run.req;
	auto &res = run.res;
	auto &after_middleware = run.after_middleware;
	const auto t0 = run.t0;
	const auto received_at_micros = run.received_at_micros;
	const auto request_id = run.request_id;
	const auto route_name = run.route_name;
	const auto route_path = run.route_path;
	const auto trace_id = run.trace_id;
	const auto span_id = run.span_id;
	const auto parent_span_id = run.parent_span_id;
	const auto sampled = run.sampled;
	// The handler runs until the last row is sent, so the rest of the request belongs to the stage it is in.
	auto stages = run.stages;
	const auto execution_path = run.execution_path;
	if (after_middleware) {
		// The last moment at which it can still add headers. It sees no body.
		auto run_after = std::move(after_middleware);
		after_middleware = nullptr;
		if (!run_after()) {
			run.finish_step(run.finish_argument);
			return;
		}
	}
	ApplyCorsHeaders(req, res, run.route_cors);
	res.set_header("X-Request-ID", request_id);
	shared_ptr<StreamCompressor> compressor;
	// set_chunked_content_provider adds the header, whether or not the handler has set it.
	const string content_type =
	    res.has_header("Content-Type") ? res.get_header_value("Content-Type") : source->ContentType();
	res.headers.erase("Content-Type");
	// How long the answer will be is not known while there is more of it.
	// Events are small and have to arrive at once, and some proxies hold back compressed ones.
	if (compression != QuackapiCompressionMode::OFF && (more || first.size() >= compression_min_bytes) &&
	    content_type != "text/event-stream" && !res.has_header("Content-Encoding")) {
		QuackapiAddVary(res, "Accept-Encoding");
		auto encoding = NegotiateContentEncoding(req, compression);
		if (encoding != NegotiatedEncoding::IDENTITY) {
			compressor = make_shared_ptr<StreamCompressor>(encoding);
			res.set_header("Content-Encoding", compressor->Name());
			WeakenValidators(res);
		}
	}
	StartStreaming(run.live_request);
	auto sent_bytes = make_shared_ptr<idx_t>(0);
	auto made_bytes = make_shared_ptr<idx_t>(first.size());
	const auto status = res.status;
	res.set_chunked_content_provider(
	    content_type,
	    [this, source, compressor, sent_bytes, made_bytes, place, received = run.received, piece = std::move(first),
	     more, query_timeout_ms = QueryTimeoutMs(run, options),
	     watched = options.cancel_on_disconnect ? quackapi_tls_sock : INVALID_SOCKET](
	        size_t, quackapi_httplib::DataSink &sink) mutable -> bool {
		    // Returning false drops the connection without the closing chunk, so that a client can tell a
		    // failed answer from a complete one.
		    // A stopping server finishes what it has begun, until the drain time is over and cancels it.
		    if (QuackapiServingScope::Cancelled()) {
			    return false;
		    }
		    try {
			    if (piece.empty() && more) {
				    unique_ptr<QuackapiQueryDeadline> deadline;
				    if (auto connection = source->RunsOn()) {
					    deadline = make_uniq<QuackapiQueryDeadline>(*connection, query_timeout_ms);
					    QuackapiServingScope::Querying(*deadline);
					    if (watched != INVALID_SOCKET) {
						    deadline->WatchDisconnect(
						        [watched]() { return !quackapi_httplib::detail::is_socket_alive(watched); });
					    }
				    }
				    more = source->Next(piece);
				    *made_bytes += piece.size();
			    }
			    if (!more && received) {
				    // The handler has run to its end.
				    received->Commit();
			    }
			    if (compressor && (!piece.empty() || !more)) {
				    piece = compressor->Add(piece, !more);
			    }
		    } catch (std::exception &ex) {
			    fprintf(stderr, "quackapi: streamed answer failed: %s\n", ErrorData(ex).Message().c_str());
			    return false;
		    }
		    if (!piece.empty() && !sink.write(piece.data(), piece.size())) {
			    return false;
		    }
		    *sent_bytes += piece.size();
		    piece.clear();
		    if (!more) {
			    sink.done();
		    }
		    return true;
	    },
	    [this, source, sent_bytes, made_bytes, status, req, t0, received_at_micros, request_id, route_name, route_path,
	     trace_id, span_id, parent_span_id, sampled, stages, execution_path, received = run.received](bool) mutable {
		    if (*made_bytes >= LARGE_REQUEST_BYTES) {
			    // At its end, because an endless stream of small events would keep all other memory waiting.
			    QuackapiNoteLargeRequest();
		    }
		    quackapi_httplib::Response completed;
		    completed.status = status;
		    completed.set_header("Content-Length", std::to_string(*sent_bytes));
		    const auto now = std::chrono::steady_clock::now();
		    auto elapsed = std::chrono::duration<double, std::milli>(now - t0).count();
		    auto record = MakeRequestRecord(req, completed, request_id, route_name, route_path, elapsed,
		                                    received_at_micros, NumericCast<int64_t>(source->RowCount()), trace_id,
		                                    span_id, parent_span_id, sampled, options);
		    if (received) {
			    record.bytes_in = NumericCast<int64_t>(received->Bytes());
		    }
		    record.stages = stages.Stop(now);
		    record.execution_path = execution_path;
		    EmitAccessLog(std::move(record));
	    });
}

//! Writes the result as the response: status, headers, cookies and the body in the route's format.
bool QuackapiHttpServer::WriteRouteResponse(QuackapiRequestRun &run, QuackapiRouteRun &route) {
	auto &req = run.req;
	run.stages.Enter(QuackapiStage::ENCODE);
	auto &res = run.res;
	auto &rows_out = run.rows_out;
	auto finish = [&run]() {
		run.finish_step(run.finish_argument);
	};
	auto &match = run.match;
	auto &exec_route = *route.exec_route;
	auto &con = *route.con;
	auto &deadline = *route.deadline;
	auto &cookies = *route.cookies;
	auto &body_format = *route.body_format;
	auto &result = *route.result;
	auto &direct = *route.direct;
	{
		auto names = QuackapiNames(direct ? direct->names : result->GetNames());
		const auto &types = direct ? direct->types : result->GetTypes();
		if (!match.route->returns.empty() && !QuackapiAnswersReturns(match.route->returns, {names, types})) {
			SetInternalError(options, res,
			                 "Route " + match.route->name + " no longer answers the columns its RETURNS declares");
			finish();
			return true;
		}
		// Columns that shape the answer (location, set_cookie, response_status, response_headers) stay out of the body.
		// The columns of a table are data, whatever they are called.
		QuackapiControlColumns control(match.route->table_api ? vector<string>(names.size()) : names);
		auto &data_cols = control.DataColumns();
		// Last step of every answer below: the status and headers the rows asked for.
		auto apply_control = [&]() {
			run.handler_answered = true;
			run.own_answer = control.Status(0) != 0;
			for (auto &header : control.Headers()) {
				if (StringUtil::CIEquals(header.first, "content-type")) {
					res.headers.erase("Content-Type");
				}
				res.set_header(header.first, header.second);
			}
		};

		vector<string> data_names;
		for (auto c : data_cols) {
			data_names.push_back(names[c]);
		}
		auto mode =
		    match.route->table_api || body_format == BodyFormat::SSE ? ResponseMode::JSON : ResponseModeFor(data_names);
		const bool object_envelope =
		    StringUtil::Lower(match.route->response_envelope.empty() ? "array" : match.route->response_envelope) ==
		    "object";
		vector<idx_t> page_columns;
		idx_t page_rows = 0;
		if (!match.route->page_keys.empty()) {
			page_rows = NumericCast<idx_t>(route.named_values->at(Identifier("limit")).GetValue().GetValue<int64_t>());
			for (auto &key : match.route->page_keys) {
				for (idx_t col = 0; col < names.size(); col++) {
					if (StringUtil::CIEquals(names[col], key.column)) {
						page_columns.push_back(col);
					}
				}
			}
			if (page_columns.size() != match.route->page_keys.size()) {
				SetInternalError(options, res, "The handler no longer returns the columns of PAGINATE BY");
				finish();
				return true;
			}
		}
		QuackapiPageCut page(std::move(page_columns), page_rows);
		auto name_next_page = [&]() {
			if (!page.NextCursor().empty()) {
				res.set_header("Link", QuackapiNextPageLink(req.target, page.NextCursor()));
			}
		};
		// A page or a text is sent as it is, whatever Accept says.
		const bool negotiated = AcceptPicksFormat(*match.route);
		if (negotiated && mode == ResponseMode::JSON) {
			QuackapiAddVary(res, "Accept");
		}
		if (body_format == BodyFormat::ARROW && mode == ResponseMode::JSON && !data_cols.empty()) {
			idx_t row_count = 0;
			auto visit = [&](DataChunk &chunk) {
				page.Cut(chunk);
				QuackapiCheckNotNull(match.route->returns, data_cols, chunk);
				for (idx_t row = 0; control.Any() && row < chunk.size(); row++) {
					control.Read(chunk, row);
				}
			};
			string body;
			try {
				body = SerializeResultArrow(con, *result, names, data_cols,
				                            NumericCast<idx_t>(options.max_response_bytes), row_count, visit);
			} catch (const ResponseTooLarge &) {
				SetJson(res, 507, "{\"detail\":\"Response exceeds configured byte limit\"}");
				finish();
				return true;
			}
			rows_out = static_cast<int64_t>(row_count);
			name_next_page();
			if (row_count == 0 && match.route->empty_status != 0) {
				SetJson(res, match.route->empty_status, EmptyResultBody(*match.route));
			} else {
				res.status = control.Status(match.route->status);
				res.set_content(std::move(body), "application/vnd.apache.arrow.stream");
			}
			apply_control();
			finish();
			return true;
		}

		if (body_format == BodyFormat::PARQUET && !(negotiated && mode != ResponseMode::JSON) && !data_cols.empty()) {
			ParquetResponseData parquet;
			try {
				parquet = SerializeResultParquet(
				    con, *result, names, result->GetTypes(), control, page,
				    NumericCast<idx_t>(options.max_response_bytes),
				    [&deadline]() { return deadline.Expired() || deadline.Disconnected(); },
				    [&](DataChunk &chunk) { QuackapiCheckNotNull(match.route->returns, data_cols, chunk); });
			} catch (const ResponseTooLarge &) {
				SetJson(res, 507, "{\"detail\":\"Response exceeds configured byte limit\"}");
				finish();
				return true;
			} catch (const ParquetRequestStopped &) {
				if (deadline.Expired()) {
					SetJson(res, 504, "{\"detail\":\"Query execution deadline exceeded\"}");
				}
				finish();
				return true;
			} catch (const std::exception &ex) {
				if (deadline.Expired()) {
					SetJson(res, 504, "{\"detail\":\"Query execution deadline exceeded\"}");
				} else if (!deadline.Disconnected() && !SetHandlerError(options, res, ErrorData(ex))) {
					SetInternalError(options, res, ErrorData(ex).Message());
				}
				finish();
				return true;
			}
			rows_out = NumericCast<int64_t>(parquet.row_count);
			name_next_page();
			if (parquet.row_count == 0 && match.route->empty_status != 0) {
				SetJson(res, match.route->empty_status, EmptyResultBody(*match.route));
			} else {
				res.status = control.Status(match.route->status);
				res.set_content(std::move(parquet.body), "application/vnd.apache.parquet");
			}
			apply_control();
			finish();
			return true;
		}

		// Encode the body as native chunks are fetched; only FORMAT binary keeps row Values.
		const bool binary = body_format == BodyFormat::BINARY;
		const bool json_array = body_format == BodyFormat::JSON && mode == ResponseMode::JSON && !object_envelope;
		auto row_format = QuackapiRowFormat::JSON_OBJECT;
		if (mode != ResponseMode::JSON) {
			row_format = QuackapiRowFormat::TEXT;
		} else if (body_format == BodyFormat::CSV) {
			row_format = QuackapiRowFormat::CSV;
		} else if (body_format == BodyFormat::SSE) {
			row_format = QuackapiRowFormat::EVENT;
		}
		const bool line_per_row =
		    mode == ResponseMode::JSON &&
		    (body_format == BodyFormat::CSV || body_format == BodyFormat::NDJSON || body_format == BodyFormat::SSE);
		QuackapiRowWriter writer(row_format, names, types, data_cols);
		vector<vector<Value>> rows;
		string body;
		if (json_array) {
			body = "[";
		} else if (row_format == QuackapiRowFormat::CSV) {
			writer.AppendCsvHeader(body);
			body += '\n';
		}
		idx_t row_count = 0;
		idx_t binary_bytes = 0;
		while (true) {
			unique_ptr<DataChunk> fetched;
			optional_ptr<DataChunk> chunk;
			if (direct) {
				chunk = direct->Next();
			} else {
				fetched = result->Fetch();
				chunk = fetched.get();
			}
			if (!chunk || chunk->size() == 0) {
				break;
			}
			QuackapiCheckNotNull(match.route->returns, data_cols, *chunk);
			if (!binary && !data_cols.empty()) {
				writer.SetChunk(*chunk);
			}
			const auto taken = page.Take(*chunk);
			for (idx_t row = 0; row < taken; row++) {
				if (binary) {
					vector<Value> cols;
					for (idx_t col = 0; col < chunk->ColumnCount(); col++) {
						cols.push_back(chunk->GetValue(col, row));
						binary_bytes += cols[col].type().id() == LogicalTypeId::BLOB && !cols[col].IsNull()
						                    ? cols[col].GetValueUnsafe<string>().size()
						                    : cols[col].ToString().size();
					}
					rows.push_back(std::move(cols));
				} else if (!data_cols.empty()) {
					if (json_array && row_count != 0) {
						body += ',';
					}
					writer.AppendRow(row, body);
					if (line_per_row) {
						body += '\n';
					}
				}
				// The closing bracket of a JSON array counts towards the limit too.
				if (std::max<idx_t>(binary_bytes, body.size() + (json_array ? 1 : 0)) >
				    static_cast<idx_t>(options.max_response_bytes)) {
					SetJson(res, 507, "{\"detail\":\"Response exceeds configured byte limit\"}");
					finish();
					return true;
				}
				if (control.Any()) {
					control.Read(*chunk, row);
				}
				row_count++;
			}
		}
		rows_out = static_cast<int64_t>(row_count);
		name_next_page();

		// 0-row EMPTY STATUS: override success STATUS (any FORMAT / html/text).
		if (row_count == 0 && match.route->empty_status != 0) {
			SetJson(res, match.route->empty_status, EmptyResultBody(*match.route));
			apply_control();
			finish();
			return true;
		}

		// No data columns: empty body (redirect / cookie-only responses).
		if (data_cols.empty() && exec_route && !control.Any()) {
			// A final SET / PRAGMA / BEGIN returns no columns at all; answer the
			// same empty JSON array a zero-row SELECT gets, not an empty body.
			SetJson(res, match.route->status, "[]");
			finish();
			return true;
		}
		if (data_cols.empty()) {
			res.status = control.Status(match.route->status);
			res.body.clear();
			apply_control();
			// Drop Content-Type when there is no body.
			finish();
			return true;
		}

		// Explicit binary mode returns exactly one BLOB without string or base64 encoding.
		if (body_format == BodyFormat::BINARY) {
			idx_t body_col = names.size(), type_col = names.size();
			for (auto col : data_cols) {
				if (StringUtil::CIEquals(names[col], "body"))
					body_col = col;
				else if (StringUtil::CIEquals(names[col], "content_type"))
					type_col = col;
			}
			if (rows.size() != 1 || body_col == names.size() || rows[0][body_col].IsNull() ||
			    types[body_col].id() != LogicalTypeId::BLOB || data_cols.size() != (type_col == names.size() ? 1 : 2)) {
				SetJson(res, 500,
				        "{\"detail\":\"FORMAT binary requires one row with a BLOB body and optional content_type\"}");
				finish();
				return true;
			}
			string content_type = "application/octet-stream";
			if (type_col != names.size() && !rows[0][type_col].IsNull()) {
				content_type = rows[0][type_col].ToString();
				bool invalid_content_type = content_type.empty();
				for (unsigned char ch : content_type) {
					if (ch < 0x20 || ch == 0x7f)
						invalid_content_type = true;
				}
				if (invalid_content_type) {
					SetJson(res, 500, "{\"detail\":\"Invalid binary content_type\"}");
					finish();
					return true;
				}
			}
			res.status = control.Status(match.route->status);
			res.set_content(rows[0][body_col].GetValueUnsafe<string>(), content_type);
			apply_control();
			finish();
			return true;
		}

		// HTML/TEXT mode: a single data column named `html`/`text` serves its raw
		// string value (e.g. SELECT tera_render(...) AS html). Multiple rows are
		// concatenated in order, so a query returning fragments streams a page.
		// Column-name modes win over FORMAT / Accept.
		if (mode != ResponseMode::JSON) {
			res.status = control.Status(match.route->status);
			res.set_content(std::move(body), ResponseModeContentType(mode));
			apply_control();
			// Keep body so Content-Length is correct; httplib omits the body for HEAD.
			finish();
			return true;
		}

		// Serialize rows: json array | json object | ndjson | csv | parquet | arrow.
		const char *content_type = "application/json";
		if (body_format == BodyFormat::NDJSON) {
			content_type = "application/x-ndjson";
		} else if (body_format == BodyFormat::CSV) {
			content_type = "text/csv; charset=utf-8";
		} else if (body_format == BodyFormat::SSE) {
			content_type = "text/event-stream";
			res.set_header("Cache-Control", "no-cache");
		} else if (body_format == BodyFormat::PARQUET) {
			body.clear(); // Non-empty Parquet results are handled from native chunks above.
			content_type = "application/vnd.apache.parquet";
		} else if (object_envelope) {
			if (row_count > 1) {
				SetJson(res, 500,
				        "{\"detail\":\"ENVELOPE object requires exactly one row, got " + std::to_string(row_count) +
				            "\"}");
				finish();
				return true;
			}
			if (row_count == 0) {
				// No EMPTY STATUS → JSON null (array default remains []).
				body = "null";
			}
			SetJson(res, control.Status(match.route->status), std::move(body));
			apply_control();
			finish();
			return true;
		} else {
			body += ']';
			SetJson(res, control.Status(match.route->status), std::move(body));
			apply_control();
			finish();
			return true;
		}
		res.status = control.Status(match.route->status);
		res.set_content(std::move(body), content_type);
		apply_control();
		// Keep body so Content-Length is correct; httplib omits the body for HEAD.
		return false;
	}
}

void QuackapiHttpServer::ListenThread(QuackapiHttpServer *server) {
	// Never let an exception escape a listener thread — that would terminate
	// the host process.
	try {
		server->server->listen_after_bind();
		return;
	} catch (const std::exception &ex) {
		fprintf(stderr, "quackapi: port %d takes no more connections: %s\n", server->port, ex.what());
	} catch (...) {
		fprintf(stderr, "quackapi: port %d takes no more connections\n", server->port);
	}
	server->is_running.store(false);
	// Better a refused connection than one that nobody answers.
	server->server->stop();
}

void QuackapiHttpServer::StopAccepting() {
	// load/store: is_running is touched by ctor, listener, and stop threads.
	// In-process (no TCP) servers never set is_running / have no Server object.
	is_running.store(false);
	if (server) {
		// Also when the listener has failed: the port is free after this.
		server->stop();
	}
	// At once as well: the caller of quackapi_stop() may detach the database or remove the file next.
	open_files.Close();
	// At once, not when Close() joins them: the process may exit right after quackapi_stop().
	if (job_runner) {
		job_runner->RequestStop();
	}
	if (reloader) {
		reloader->RequestStop();
	}
	std::lock_guard<std::mutex> guard(mount_health_mutex);
	mount_health.reset();
}

void QuackapiHttpServer::Drain() {
	if (options.drain_timeout_sec < 0 && !cancel_requests) {
		return;
	}
	const auto deadline =
	    std::chrono::steady_clock::now() + std::chrono::seconds(MaxValue<int32_t>(options.drain_timeout_sec, 0));
	while (!live.ActiveRequests().empty()) {
		if (std::chrono::steady_clock::now() >= deadline) {
			// Again on every turn: a request may be between two queries. The query timeout still ends all of them.
			live.CancelAll();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
}

void QuackapiHttpServer::Close() {
	StopAccepting();
	if (job_runner) {
		job_runner->Stop();
	}
	reloader.reset();
	for (auto &thread : listen_threads) {
		if (thread.joinable()) {
			thread.join();
		}
	}
}

QuackapiHttpServer::~QuackapiHttpServer() {
	try {
		Close();
		for (auto &sink : telemetry_sinks) {
			sink->Flush();
		}
		if (trace_sink) {
			trace_sink->Flush();
		}
	} catch (std::exception &) {
	}
}

QuackapiHandlerPath QuackapiDescribeHandler(DatabaseInstance &db, const QuackapiRoute &route) {
	using Path = QuackapiExecutionPath;
	string parameter;
	if (QuackapiExecRouteParam(route.handler_sql, parameter)) {
		return {Path::REQUEST_SQL, "Each request brings its own SQL in $" + parameter + "."};
	}
	if (route.table_api && QuackapiTableRouteWrites(*route.table_api)) {
		return {Path::PLANNED, "DuckDB plans it once per request, because it changes data."};
	}
	if (QuackapiScript::Is(route.handler_sql)) {
		return {Path::PLANNED, "DuckDB plans each of its statements when that one's turn comes."};
	}
	if (route.body_rows && route.body_columns.empty()) {
		return {Path::REPLANNED,
		        "DuckDB plans it twice per request, because its columns are those of the request body."};
	}
	string error;
	try {
		Connection con(db);
		QuackapiEnterExampleTenant(con, route.require_auth);
		if (route.body_rows) {
			QuackapiSetRequestBody(con, route, nullptr);
		}
		bool denied = false;
		auto sql = RewriteHandlerWithPolicies(db, route.handler_sql, !route.require_auth.empty(), denied, error,
		                                      QuackapiGetTenant(*con.context));
		if (denied || !error.empty()) {
			return {Path::NONE, "Answers 403: " + (error.empty() ? string("a protected table needs a login") : error)};
		}
		if (std::any_of(route.params.begin(), route.params.end(), QuackapiIsUpload)) {
			return {Path::REPLANNED, "DuckDB plans it twice per request, because it takes files."};
		}
		QuackapiQueryDeadline deadline(con, 5000);
		if (route.body_blob) {
			sql = RewriteTypedBodyParameter(sql, "BLOB");
		} else if (!route.body_type.empty()) {
			string type;
			if (!ResolveTypedBodySqlType(con, route.body_type, type, error)) {
				return {Path::NONE, "Answers 500: " + error};
			}
			sql = RewriteTypedBodyParameter(sql, type);
		}
		auto &cache = QuackapiState::Get(db).HandlerCache();
		const auto stamp = QuackapiHandlerCache::Stamp(con);
		const auto arrow_key = ArrowHandlerKey(route, sql);
		const auto &key = arrow_key.empty() ? sql : arrow_key;
		auto signature = cache.Find(con, key);
		if (!signature || !(signature->stamp == stamp)) {
			auto prepared = con.Prepare(sql);
			if (prepared->HasError()) {
				return {Path::NONE, "Answers 500: " + prepared->GetError()};
			}
			auto obstacle = cache.Store(con, key, sql, stamp, *prepared);
			if (obstacle) {
				return {Path::REPLANNED, string("DuckDB plans it twice per request, because ") + obstacle + "."};
			}
			signature = cache.Find(con, key);
		}
		if (route.stream) {
			return {Path::PLANNED, "DuckDB plans it once per request, because it streams its rows."};
		}
		if (signature && signature->postgres_call) {
			return {Path::POSTGRES, "One postgres_query call, sent without planning a DuckDB query."};
		}
		if (route.response_format == "arrow" || route.response_format == "parquet") {
			return {Path::PLANNED, "DuckDB plans it once per request, because FORMAT " + route.response_format +
			                           " needs a whole query result."};
		}
		bool reads_table = false;
		string obstacle = "another definition replaced it just now";
		if (signature) {
			obstacle =
			    QuackapiDirectSelect::Describe(con, *signature->statement, signature->expected_types, reads_table);
		}
		if (!obstacle.empty()) {
			return {Path::PLANNED, "DuckDB plans it once per request, because " + obstacle + "."};
		}
		if (reads_table) {
			return {Path::INDEX_LOOKUP, "Finds its rows through an index, without DuckDB's optimizer."};
		}
		return {Path::DIRECT, "Reads no table, so it is computed without running a query."};
	} catch (std::exception &ex) {
		return {Path::NONE, "Answers 500: " + ErrorData(ex).Message()};
	}
}

bool QuackapiPortIsAccepting(const string &host, int port, int connect_timeout_ms) {
	if (port < 1 || port > 65535 || host.empty()) {
		return false;
	}
	if (connect_timeout_ms < 0) {
		connect_timeout_ms = 0;
	}
	const time_t sec = static_cast<time_t>(connect_timeout_ms / 1000);
	const time_t usec = static_cast<time_t>((connect_timeout_ms % 1000) * 1000);
	try {
		quackapi_httplib::Client cli(host, port);
		cli.set_connection_timeout(sec, usec);
		cli.set_read_timeout(1, 0);
		cli.set_write_timeout(1, 0);
		cli.set_tcp_nodelay(true);
		// Any completed HTTP exchange (including 404) means the listener accepts.
		auto res = cli.Get("/");
		auto err = res.error();
		return err == quackapi_httplib::Error::Success || err == quackapi_httplib::Error::Read ||
		       err == quackapi_httplib::Error::Write;
	} catch (...) {
		return false;
	}
}

} // namespace duckdb
