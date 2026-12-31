#include "quackapi_http_fetch.hpp"
#include "quackapi_http_retry.hpp"
#include "quackapi_queue.hpp"
#include "quackapi_lane.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_public_address.hpp"
#include "quackapi_util.hpp"
#include "quackapi_server.hpp"
#include "quackapi_query_log.hpp"
#include "quackapi_stack.hpp"
#include "quackapi_state.hpp"
#include "quackapi_tenant.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <thread>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/http_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_file_opener.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/callback_async_task.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parallel/task.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/function/table/arrow/arrow_duck_schema.hpp"

#include "duckdb.h"
#include "nanoarrow/nanoarrow_ipc.h"

#include "httplib.hpp"
#include "utf8proc_wrapper.hpp"

namespace duckdb {

namespace {

enum class ResponseFormat : uint8_t { RAW, ARROW, PARQUET };

ResponseFormat ParseResponseFormat(const string &format) {
	if (format.empty() || StringUtil::Lower(format) == "raw") {
		return ResponseFormat::RAW;
	}
	if (StringUtil::Lower(format) == "arrow") {
		return ResponseFormat::ARROW;
	}
	if (StringUtil::Lower(format) == "parquet") {
		return ResponseFormat::PARQUET;
	}
	throw InvalidInputException("response_format must be raw, arrow, or parquet");
}

string ExpectedResponseType(ResponseFormat format) {
	return format == ResponseFormat::ARROW ? "application/vnd.apache.arrow.stream" : "application/vnd.apache.parquet";
}

bool AcceptsResponseType(const string &accept, const string &expected) {
	int specificity = -1;
	double accepted_quality = 0;
	for (const auto &range : StringUtil::Split(StringUtil::Lower(accept), ',')) {
		auto parts = StringUtil::Split(range, ';');
		if (parts.empty())
			continue;
		auto media = QuackapiTrim(parts[0]);
		const int match = media == expected ? 2 : media == "application/*" ? 1 : media == "*/*" ? 0 : -1;
		if (match < specificity || match < 0)
			continue;
		double quality = 1;
		for (idx_t i = 1; i < parts.size(); i++) {
			auto parameter = StringUtil::Split(parts[i], '=');
			if (parameter.size() != 2 || QuackapiTrim(parameter[0]) != "q")
				continue;
			try {
				auto value = QuackapiTrim(parameter[1]);
				size_t consumed;
				quality = std::stod(value, &consumed);
				if (consumed != value.size() || !(quality >= 0 && quality <= 1))
					quality = 0;
			} catch (const std::exception &) {
				quality = 0;
			}
		}
		accepted_quality = match > specificity ? quality : std::max(accepted_quality, quality);
		specificity = match;
	}
	return accepted_quality > 0;
}

void ApplyResponseAccept(unordered_map<string, string> &headers, ResponseFormat format) {
	if (format == ResponseFormat::RAW) {
		return;
	}
	const auto expected = ExpectedResponseType(format);
	string accept;
	bool has_accept = false;
	for (const auto &header : headers) {
		if (StringUtil::Lower(header.first) == "accept") {
			if (has_accept)
				accept += ",";
			accept += header.second;
			has_accept = true;
		}
	}
	if (has_accept && !AcceptsResponseType(accept, expected)) {
		throw InvalidInputException("response_format conflicts with the supplied Accept header");
	}
	for (auto it = headers.begin(); it != headers.end();) {
		if (StringUtil::Lower(it->first) == "accept")
			it = headers.erase(it);
		else
			++it;
	}
	headers["Accept"] = expected;
}

bool HasResponseType(const HTTPHeaders &headers, ResponseFormat format) {
	const auto expected = ExpectedResponseType(format);
	for (auto &header : headers) {
		if (StringUtil::Lower(header.first) == "content-type") {
			auto parts = StringUtil::Split(header.second, ';');
			return !parts.empty() && QuackapiTrim(StringUtil::Lower(parts[0])) == expected;
		}
	}
	return false;
}

vector<string> ArrowColumnNames(const ArrowSchema &schema) {
	vector<string> names;
	for (int64_t i = 0; i < schema.n_children; i++) {
		auto child = schema.children[i];
		names.emplace_back(child && child->name ? child->name : "column_" + to_string(i + 1));
	}
	return names;
}

void CheckTypedDecodeDeadline(ClientContext &context, std::chrono::steady_clock::time_point deadline) {
	context.BlockingInterruptCheck();
	if (std::chrono::steady_clock::now() >= deadline) {
		throw InvalidInputException("typed response decoding exceeded the request deadline");
	}
}

QuackapiTypedResult TypedRowsFromArrowBody(ClientContext &context, DatabaseInstance &db, const string &body,
                                           idx_t max_bytes, std::chrono::steady_clock::time_point deadline) {
	ArrowBuffer buffer;
	ArrowBufferInit(&buffer);
	auto buffer_error = ArrowBufferAppend(&buffer, reinterpret_cast<const uint8_t *>(body.data()), body.size());
	if (buffer_error != NANOARROW_OK) {
		ArrowBufferReset(&buffer);
		throw InvalidInputException("could not buffer Arrow IPC response");
	}
	ArrowIpcInputStream input {};
	auto input_error = ArrowIpcInputStreamInitBuffer(&input, &buffer);
	if (input_error != NANOARROW_OK) {
		ArrowBufferReset(&buffer);
		throw InvalidInputException("could not initialize Arrow IPC input");
	}
	ArrowArrayStream stream {};
	ArrowIpcArrayStreamReaderOptions options {};
	options.field_index = -1;
	options.validation_level = NANOARROW_VALIDATION_LEVEL_FULL;
	options.use_shared_buffers = 0;
	auto stream_error = ArrowIpcArrayStreamReaderInit(&stream, &input, &options);
	if (stream_error != NANOARROW_OK) {
		if (input.release) {
			input.release(&input);
		}
		throw InvalidInputException("invalid Arrow IPC response");
	}
	auto stream_guard =
	    unique_ptr<ArrowArrayStream, std::function<void(ArrowArrayStream *)>>(&stream, [](ArrowArrayStream *s) {
		    if (s->release)
			    s->release(s);
	    });
	ArrowSchema schema {};
	if (stream.get_schema(&stream, &schema) != 0) {
		throw InvalidInputException("could not read Arrow IPC schema");
	}
	auto schema_guard = unique_ptr<ArrowSchema, std::function<void(ArrowSchema *)>>(&schema, [](ArrowSchema *s) {
		if (s->release)
			s->release(s);
	});
	auto names = ArrowColumnNames(schema);
	Connection connection(db);
	const auto c_connection = reinterpret_cast<duckdb_connection>(&connection);
	duckdb_arrow_converted_schema converted = nullptr;
	auto schema_error = duckdb_schema_from_arrow(c_connection, &schema, &converted);
	if (schema_error) {
		string message = duckdb_error_data_message(schema_error) ? duckdb_error_data_message(schema_error)
		                                                         : "schema conversion failed";
		duckdb_destroy_error_data(&schema_error);
		throw InvalidInputException("Arrow schema conversion failed: %s", message);
	}
	auto converted_guard =
	    unique_ptr<duckdb_arrow_converted_schema, std::function<void(duckdb_arrow_converted_schema *)>>(
	        &converted, [](duckdb_arrow_converted_schema *s) {
		        if (*s)
			        duckdb_destroy_arrow_converted_schema(s);
	        });
	auto converted_schema = reinterpret_cast<ArrowTableSchema *>(converted);
	QuackapiTypedRowCollector collector(names, converted_schema->GetTypes(), max_bytes);
	for (;;) {
		CheckTypedDecodeDeadline(context, deadline);
		ArrowArray array {};
		if (stream.get_next(&stream, &array) != 0) {
			if (array.release)
				array.release(&array);
			throw InvalidInputException("could not decode Arrow IPC record batch");
		}
		if (!array.release) {
			break;
		}
		duckdb_data_chunk native_chunk = nullptr;
		auto array_error = duckdb_data_chunk_from_arrow(c_connection, &array, converted, &native_chunk);
		if (array_error) {
			string message = duckdb_error_data_message(array_error) ? duckdb_error_data_message(array_error)
			                                                        : "array conversion failed";
			duckdb_destroy_error_data(&array_error);
			if (array.release)
				array.release(&array);
			throw InvalidInputException("Arrow array conversion failed: %s", message);
		}
		auto chunk_guard = unique_ptr<duckdb_data_chunk, std::function<void(duckdb_data_chunk *)>>(
		    &native_chunk, [](duckdb_data_chunk *c) {
			    if (*c)
				    duckdb_destroy_data_chunk(c);
		    });
		auto &chunk = *reinterpret_cast<DataChunk *>(native_chunk);
		for (idx_t row = 0; row < chunk.size(); row++) {
			if ((row & 255) == 0)
				CheckTypedDecodeDeadline(context, deadline);
			vector<Value> values;
			values.reserve(chunk.ColumnCount());
			for (idx_t col = 0; col < chunk.ColumnCount(); col++) {
				values.emplace_back(chunk.GetValue(col, row));
			}
			collector.AppendRow(std::move(values));
		}
	}
	return collector.Finish();
}

string ParquetTempPath(FileSystem &fs) {
	string directory;
#if defined(_WIN32) || defined(WIN32)
	const char *temp = std::getenv("TEMP");
	if (!temp || !temp[0])
		temp = std::getenv("TMP");
	directory = (temp && temp[0]) ? string(temp) : string(".");
#else
	const char *temp = std::getenv("TMPDIR");
	directory = (temp && temp[0]) ? string(temp) : string("/tmp");
#endif
	auto uid = StringUtil::Replace(UUID::ToString(UUIDv7::GenerateRandomUUID()), "-", "");
	return StringUtil::Replace(fs.JoinPath(directory, "quackapi_post_" + uid + ".parquet"), "\\", "/");
}

QuackapiTypedResult TypedRowsFromParquetBody(ClientContext &context, const string &body, idx_t max_bytes,
                                             std::chrono::steady_clock::time_point deadline) {
	if (body.size() > max_bytes) {
		throw InvalidInputException("Parquet response exceeds quackapi_max_response_bytes");
	}
	Connection connection(*context.db);
	QuackapiQueryDeadline query_deadline(connection, deadline, &context);
	auto &fs = FileSystem::GetFileSystem(*connection.context);
	auto path = ParquetTempPath(fs);
	struct Cleanup {
		FileSystem &fs;
		string path;
		~Cleanup() {
			fs.TryRemoveFile(path);
		}
	} cleanup {fs, path};
	auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	if (!body.empty()) {
		const auto written = file->Write(const_cast<char *>(body.data()), body.size());
		if (written != NumericCast<int64_t>(body.size())) {
			throw IOException("short write while staging Parquet response for native decode");
		}
	}
	file->Close();
	auto result = connection.Submit("SELECT * FROM read_parquet('" + StringUtil::Replace(path, "'", "''") + "')");
	if (!result) {
		throw InvalidInputException("Parquet response decode failed: no result");
	}
	QueryResultStream<ChunkFormat> stream(std::move(result));
	CheckTypedDecodeDeadline(context, deadline);
	auto chunk = stream.Fetch();
	QuackapiTypedRowCollector collector(QuackapiNames(stream.GetNames()), stream.GetTypes(), max_bytes);
	while (chunk) {
		CheckTypedDecodeDeadline(context, deadline);
		collector.AppendChunk(*chunk);
		chunk = stream.Fetch();
	}
	return collector.Finish();
}

thread_local ClientContext *outbound_context = nullptr;
struct ScopedOutboundContext {
	explicit ScopedOutboundContext(ClientContext &context) : previous(outbound_context) {
		outbound_context = &context;
	}
	~ScopedOutboundContext() {
		outbound_context = previous;
	}
	ClientContext *previous;
};

constexpr idx_t MAX_IDLE_PER_HOST = 64;
constexpr idx_t MAX_IDLE_TOTAL = 256;
constexpr idx_t MAX_POOL_HOSTS = 256;
constexpr auto IDLE_POOL_TTL = std::chrono::minutes(5);
// Concurrency cap when one chunk carries many independent calls. Kept at or below
// MAX_IDLE_PER_HOST so a fan-out cannot dial more sockets than the pool will keep,
// which would turn every burst into a churn of one-shot connections.
constexpr idx_t MAX_OUTBOUND_FANOUT = 32;
// Read/write: LLM upstreams are slow; the caller cancels. Connect stays short so
// a dead peer (or CI loopback after stop) fails fast instead of parking a worker.
constexpr time_t OUTBOUND_TIMEOUT_SECONDS = 600;
constexpr time_t OUTBOUND_CONNECT_TIMEOUT_SECONDS = 5;
constexpr int64_t MAX_RETRIES = 10;

void InsertExtraHeaders(HTTPHeaders &headers, const unordered_map<string, string> &extra) {
	for (auto &kv : extra) {
		headers.Insert(kv.first, kv.second);
	}
}

QuackapiHttpFetchResult FromResponse(unique_ptr<HTTPResponse> response) {
	QuackapiHttpFetchResult out;
	if (!response) {
		out.request_error = "null HTTP response";
		return out;
	}
	out.status = response->status;
	out.body = std::move(response->body);
	out.reason = std::move(response->reason);
	out.success = response->Success();
	out.request_error = response->GetRequestError();
	out.connection_failed = !out.request_error.empty();
	out.headers = std::move(response->headers);
	return out;
}

//===--------------------------------------------------------------------===//
// Connection pool
//===--------------------------------------------------------------------===//
// Free-list per proto_host_port. Acquire pops (or dials); Release pushes back.
// A pool rather than one shared client per host on purpose: httplib::Client
// serialises requests on its socket, so a single shared client would trade the
// handshake cost for a concurrency ceiling of 1. N idle clients give both reuse
// and parallelism — the same shape as httpx's pool on the FastAPI side.

struct PooledPlain {
	unique_ptr<quackapi_httplib::Client> client;
};

struct PooledUtil {
	unique_ptr<HTTPClient> client;
};

struct HostPool {
	vector<PooledPlain> plain_idle;
	vector<PooledUtil> util_idle;
	idx_t dialed = 0;
	idx_t reused = 0;
	std::chrono::steady_clock::time_point last_used = std::chrono::steady_clock::now();
};

struct ConnectionPool {
	static ConnectionPool &Get() {
		// Keep clients and their synchronization primitives alive through process teardown.
		static auto *instance = new ConnectionPool();
		return *instance;
	}

	std::mutex lock;
	unordered_map<string, HostPool> hosts;
};

// The caller holds pool.lock. Eviction also bounds metadata for one-off hosts.
HostPool &PoolHost(ConnectionPool &pool, const string &key) {
	const auto now = std::chrono::steady_clock::now();
	for (auto it = pool.hosts.begin(); it != pool.hosts.end();) {
		if (now - it->second.last_used > IDLE_POOL_TTL)
			it = pool.hosts.erase(it);
		else
			++it;
	}
	if (pool.hosts.find(key) == pool.hosts.end() && pool.hosts.size() >= MAX_POOL_HOSTS) {
		auto oldest = pool.hosts.begin();
		for (auto it = pool.hosts.begin(); it != pool.hosts.end(); ++it) {
			if (it->second.last_used < oldest->second.last_used)
				oldest = it;
		}
		pool.hosts.erase(oldest);
	}
	auto &host = pool.hosts[key];
	host.last_used = now;
	return host;
}

idx_t TotalIdleClients(const ConnectionPool &pool) {
	idx_t count = 0;
	for (const auto &entry : pool.hosts)
		count += entry.second.plain_idle.size() + entry.second.util_idle.size();
	return count;
}

//! Split "http://host:port/a/b?c" into origin + path. Mirrors HTTPUtil::DecomposeURL.
void SplitURL(const string &url, string &origin, string &path) {
	HTTPUtil::DecomposeURL(url, path, origin);
	if (path.empty()) {
		path = "/";
	}
}

bool IsPlainHTTP(const string &url) {
	return StringUtil::StartsWith(StringUtil::Lower(url), "http://");
}

//! Normalize a fetch URL before dispatch. Lowercases the scheme (RFC 3986:
//! schemes are case-insensitive, but the plain/https split and the URL parsers
//! below only recognize lowercase "http://", so "HTTP://host/..." used to be
//! misrouted into the https path and fail to connect), and drops the fragment
//! (RFC 9110: a fragment is never sent to the origin — it used to leak into the
//! request path, so /ping#frag 404'd). Rejects userinfo (http://user:pass@host):
//! the vendored client has no userinfo support and it used to surface as an
//! INTERNAL null-deref error with a stack trace; say so plainly instead.
//! Returns false with `error` set when the URL is rejected.
bool NormalizeFetchURL(const string &url, const string &caller, string &normalized, string &error) {
	normalized = url;
	const auto sep = normalized.find("://");
	string rest = sep == string::npos ? normalized : normalized.substr(sep + 3);
	// Fragment first: anything from '#' on is client-side only.
	const auto hash = rest.find('#');
	if (hash != string::npos) {
		rest.erase(hash);
	}
	// Userinfo: '@' in the authority (before the first '/' or '?').
	if (sep != string::npos) {
		const auto auth_end = rest.find_first_of("/?");
		if (rest.empty() || auth_end == 0) {
			error = caller + " url has no host";
			return false;
		}
		if (rest.substr(0, auth_end).find('@') != string::npos) {
			error = caller + " url must not contain userinfo (user:pass@host); pass credentials via an "
			                 "Authorization header instead";
			return false;
		}
		// An address without a path means "/", but DecomposeURL refuses it.
		if (auth_end == string::npos) {
			rest += "/";
		} else if (rest[auth_end] == '?') {
			rest.insert(auth_end, "/");
		}
	}
	// Lowercase the scheme only; path and query stay case-sensitive.
	if (sep != string::npos) {
		normalized = StringUtil::Lower(normalized.substr(0, sep)) + "://" + rest;
	} else {
		normalized = rest;
	}
	return true;
}

//! Only http:// and https:// are fetchable. Anything else (a bare host, ftp://,
//! a typo) used to fall through to the https path and fail with a misleading
//! "LOAD curl_httpfs for TLS" error; reject it with a plain scheme error instead.
bool IsSupportedScheme(const string &url) {
	const auto lower = StringUtil::Lower(url);
	return StringUtil::StartsWith(lower, "http://") || StringUtil::StartsWith(lower, "https://");
}

unique_ptr<quackapi_httplib::Client> DialPlain(const string &origin) {
	auto client = make_uniq<quackapi_httplib::Client>(origin);
	client->set_keep_alive(true);
	// Same Nagle/delayed-ACK deadlock the server side hit (quackapi_server.cpp:917),
	// just on the other end of the socket: without this a small POST body waits on
	// the peer's delayed ACK before the request is even complete.
	client->set_tcp_nodelay(true);
	client->set_follow_location(true);
	client->set_decompress(true);
	client->set_read_timeout(OUTBOUND_TIMEOUT_SECONDS, 0);
	client->set_write_timeout(OUTBOUND_TIMEOUT_SECONDS, 0);
	client->set_connection_timeout(OUTBOUND_CONNECT_TIMEOUT_SECONDS, 0);
	return client;
}

quackapi_httplib::Headers ToHttplibHeaders(const unordered_map<string, string> &extra) {
	quackapi_httplib::Headers headers;
	for (auto &kv : extra) {
		headers.emplace(kv.first, kv.second);
	}
	return headers;
}

QuackapiHttpFetchResult FromHttplibResponse(const quackapi_httplib::Response &response) {
	QuackapiHttpFetchResult out;
	out.status = static_cast<HTTPStatusCode>(response.status); // also one that DuckDB has no name for, such as 999
	out.body = response.body;
	out.reason = response.reason;
	out.success = response.status >= 200 && response.status < 400;
	for (auto &entry : response.headers) {
		out.headers.Insert(entry.first, entry.second);
	}
	return out;
}

QuackapiHttpFetchResult FromHttplibResult(const quackapi_httplib::Result &res) {
	if (res.error() == quackapi_httplib::Error::Success) {
		return FromHttplibResponse(res.value());
	}
	QuackapiHttpFetchResult out;
	out.request_error = quackapi_httplib::to_string(res.error());
	switch (res.error()) {
	case quackapi_httplib::Error::Connection:
	case quackapi_httplib::Error::ConnectionTimeout:
	case quackapi_httplib::Error::ConnectionClosed:
	case quackapi_httplib::Error::Read:
	case quackapi_httplib::Error::Write:
		out.connection_failed = true;
		break;
	default:
		break;
	}
	return out;
}

constexpr const char *BODY_TOO_LARGE = "response body exceeds quackapi_max_response_bytes";
constexpr const char *HTTPS_ADVICE = "Send it to a proxy next to quackapi over http://, which passes it on over https";

void SetTimeouts(quackapi_httplib::Client &client, int64_t total_ms, int64_t idle_ms) {
	client.set_max_timeout(static_cast<time_t>(total_ms));
	client.set_read_timeout(static_cast<time_t>(idle_ms / 1000), static_cast<time_t>((idle_ms % 1000) * 1000));
	client.set_write_timeout(static_cast<time_t>(idle_ms / 1000), static_cast<time_t>((idle_ms % 1000) * 1000));
	const auto connect_ms = std::min<int64_t>(idle_ms, OUTBOUND_CONNECT_TIMEOUT_SECONDS * 1000);
	client.set_connection_timeout(static_cast<time_t>(connect_ms / 1000),
	                              static_cast<time_t>((connect_ms % 1000) * 1000));
}

//! Looks up where a public_only request goes. Returns an error, or "".
string RequirePublic(const QuackapiHttpRequest &request, QuackapiAddress &address, string &ip) {
	string error;
	bool refused;
	if (QuackapiParseAddress(request.url, request.caller + " url with public_only", address, error)) {
		QuackapiResolveAddress(address.host, false, ip, refused, error);
	}
	return error;
}

//! The request with its url checked and normalized, or an error.
string Normalize(QuackapiHttpRequest &request) {
	string url, error;
	if (!NormalizeFetchURL(request.url, request.caller, url, error)) {
		return error;
	}
	if (!IsSupportedScheme(url)) {
		return request.caller + " url must use http:// or https://";
	}
	if (request.content_type.find_first_of("\r\n") != string::npos) {
		// httplib would leave it out and send text/plain.
		return request.caller + " content_type must not have a line break in it";
	}
	if (request.content_type.empty() && !request.body.empty()) {
		request.content_type = "application/octet-stream";
	}
	for (auto it = request.headers.begin(); it != request.headers.end();) {
		// httplib refuses these only after waiting for an answer, and httpfs sends a line break as it is.
		if (!quackapi_httplib::detail::fields::is_field_valid(it->first, it->second)) {
			return quackapi_httplib::to_string(quackapi_httplib::Error::InvalidHeaders);
		}
		// They describe the body as it is sent. Others would make a part of it the next request.
		const bool framing =
		    StringUtil::CIEquals(it->first, "content-length") || StringUtil::CIEquals(it->first, "transfer-encoding");
		it = framing ? request.headers.erase(it) : std::next(it);
	}
	request.url = std::move(url);
	return string();
}

QuackapiHttpFetchResult Failed(string error) {
	QuackapiHttpFetchResult out;
	out.request_error = std::move(error);
	return out;
}

//! Send a normalized request on a pooled plain-HTTP client, then return the
//! client to the pool. The client is only recycled when the transport stayed
//! healthy — a broken socket must not be handed to the next request.
QuackapiHttpFetchResult ExchangePooled(const QuackapiHttpRequest &call, const QuackapiPlainExchange &exchange) {
	string origin, pool_key, ip;
	QuackapiAddress address;
	quackapi_httplib::Request request;
	request.method = call.method;
	if (call.public_only) {
		auto error = RequirePublic(call, address, ip);
		if (!error.empty()) {
			return Failed(error);
		}
		const bool v6 = address.host.find(':') != string::npos;
		origin = "http://" + (v6 ? "[" + address.host + "]" : address.host) + ":" + std::to_string(address.port);
		request.path = address.path;
		// A connection to one address is never used for another that the name later stands for.
		pool_key = origin + " (" + ip + ")";
	} else {
		SplitURL(call.url, origin, request.path);
		pool_key = origin;
	}
	request.headers = ToHttplibHeaders(call.headers);
	if (!call.content_type.empty()) {
		request.set_header("Content-Type", call.content_type);
	}
	request.body = call.body;
	bool broken_off = false;
	quackapi_httplib::Response head;
	request.response_handler = [&](const quackapi_httplib::Response &response) {
		head.status = response.status;
		head.reason = response.reason;
		head.headers = response.headers;
		broken_off = exchange.head && !exchange.head(response.status);
		return !broken_off;
	};
	request.content_receiver = [&](const char *data, size_t size, size_t, size_t) {
		broken_off = !exchange.body(data, size);
		return !broken_off;
	};
	unique_ptr<quackapi_httplib::Client> client;
	bool reused = false;
	{
		auto &pool = ConnectionPool::Get();
		std::lock_guard<std::mutex> guard(pool.lock);
		auto &host = PoolHost(pool, pool_key);
		if (!host.plain_idle.empty()) {
			client = std::move(host.plain_idle.back().client);
			host.plain_idle.pop_back();
			// Something to read, or the end: the other server closed it, or sent more than its answer, which would be
			// taken for the next one.
			reused = client->socket() != INVALID_SOCKET &&
			         quackapi_httplib::detail::select_read(client->socket(), 0, 0) == 0;
			if (!reused) {
				client.reset();
			}
		}
		if (reused) {
			host.reused++;
		} else {
			host.dialed++;
		}
	}
	if (!client) {
		client = DialPlain(origin);
		if (call.public_only) {
			client->set_hostname_addr_map({{address.host, ip}});
			client->set_follow_location(false);
		}
	}
	// On every checkout: a previous request's short deadline must not leak.
	SetTimeouts(*client, exchange.total_ms, exchange.idle_ms);

	// When this throws, the client goes too; a half-written socket is not reusable.
	QuackapiHttpFetchResult result;
	bool healthy = false;
	{
		struct Stoppable {
			const std::function<void(std::function<void()>)> &tell;
			~Stoppable() {
				if (tell) {
					tell(nullptr);
				}
			}
		} stoppable {exchange.on_stoppable};
		if (exchange.on_stoppable) {
			exchange.on_stoppable([&client]() { client->stop(); });
		}
		request.start_time_ = std::chrono::steady_clock::now(); // the time limit counts from here
		auto res = client->send(request);
		healthy = res.error() == quackapi_httplib::Error::Success;
		result = broken_off ? FromHttplibResponse(head) : FromHttplibResult(res);
	}
	result.reused_connection = reused;

	if (healthy) {
		auto &pool = ConnectionPool::Get();
		std::lock_guard<std::mutex> guard(pool.lock);
		auto &host = PoolHost(pool, pool_key);
		if (host.plain_idle.size() < MAX_IDLE_PER_HOST && TotalIdleClients(pool) < MAX_IDLE_TOTAL) {
			host.plain_idle.push_back(PooledPlain {std::move(client)});
		}
	}
	return result;
}

//! Same checkout/return dance for the HTTPUtil path (https, or a loaded
//! curl_httpfs the operator wants used). The two-argument HTTPUtil::Request
//! reuses the client we pass instead of constructing a throwaway one.
template <class BUILD>
QuackapiHttpFetchResult WithUtilClient(DatabaseInstance &db, const QuackapiHttpRequest &call, BUILD &&build) {
	auto &http_util = HTTPUtil::Get(db);
	string origin, path;
	SplitURL(call.url, origin, path);
	const auto key = http_util.GetName() + "|" + origin;

	unique_ptr<HTTPClient> client;
	bool reused = false;
	if (!call.public_only) {
		auto &pool = ConnectionPool::Get();
		std::lock_guard<std::mutex> guard(pool.lock);
		auto &host = PoolHost(pool, key);
		if (!host.util_idle.empty()) {
			client = std::move(host.util_idle.back().client);
			host.util_idle.pop_back();
			host.reused++;
			reused = true;
		} else {
			host.dialed++;
		}
	}

	const auto timeout_ms = QuackapiRemainingTimeoutMillis(OUTBOUND_TIMEOUT_SECONDS * 1000);
	auto params = call.public_only ? QuackapiCheckedHttpParams(db, http_util, call.url, timeout_ms)
	                               : http_util.InitializeParameters(db, call.url);
	params->keep_alive = !call.public_only;
	params->follow_location = false;
	// curl_httpfs and httpfs read whole seconds only, and 0 as no limit.
	params->timeout = (timeout_ms + 999) / 1000;
	params->timeout_usec = 0;
	// Our own tries end with the query. Those of DuckDB's client cannot be interrupted.
	params->retries = 0;
	auto result = build(http_util, *params, client);
	result.reused_connection = reused;

	if (client && result.request_error.empty() && !call.public_only) {
		auto &pool = ConnectionPool::Get();
		std::lock_guard<std::mutex> guard(pool.lock);
		auto &host = PoolHost(pool, key);
		if (host.util_idle.size() < MAX_IDLE_PER_HOST && TotalIdleClients(pool) < MAX_IDLE_TOTAL) {
			host.util_idle.push_back(PooledUtil {std::move(client)});
		}
	}
	return result;
}

} // namespace

//===--------------------------------------------------------------------===//
// Public API
//===--------------------------------------------------------------------===//

QuackapiHttpFetchResult QuackapiExchangePlain(const QuackapiHttpRequest &request,
                                              const QuackapiPlainExchange &exchange) {
	auto call = request;
	auto error = Normalize(call);
	if (error.empty() && !IsPlainHTTP(call.url)) {
		error = call.caller + " url must use http://";
	}
	return error.empty() ? ExchangePooled(call, exchange) : Failed(error);
}

QuackapiHttpFetchResult QuackapiHttpFetch::SendPlain(const QuackapiHttpRequest &request) {
	// Counted as it arrives and after decompression: a small answer can unpack to a huge one.
	const auto max_bytes =
	    outbound_context ? QuackapiMaxResponseBytes(*outbound_context) : CPPHTTPLIB_PAYLOAD_MAX_LENGTH;
	string body;
	bool too_large = false;
	QuackapiPlainExchange exchange;
	exchange.body = [&](const char *data, size_t size) {
		too_large = size > max_bytes - body.size();
		if (!too_large) {
			body.append(data, size);
		}
		return !too_large;
	};
	unique_ptr<QuackapiCancellationGuard> cancellation;
	if (outbound_context) {
		exchange.on_stoppable = [&](std::function<void()> stop) {
			cancellation = stop ? make_uniq<QuackapiCancellationGuard>(*outbound_context, std::move(stop)) : nullptr;
		};
	}
	exchange.total_ms = exchange.idle_ms = QuackapiRemainingTimeoutMillis(OUTBOUND_TIMEOUT_SECONDS * 1000);
	auto result = QuackapiExchangePlain(request, exchange);
	if (too_large) {
		result.request_error = BODY_TOO_LARGE;
	} else {
		result.body = std::move(body);
	}
	return result;
}

//! Turns `call` into the one that `answer` redirects to. False when it does not redirect.
static bool FollowRedirect(QuackapiHttpRequest &call, const QuackapiHttpFetchResult &answer) {
	namespace http = quackapi_httplib::detail;
	const auto status = static_cast<int>(answer.status);
	const bool redirect = (status >= 301 && status <= 303) || status == 307 || status == 308;
	http::UrlComponents from, to;
	if (!redirect || !answer.headers.HasHeader("Location") || !http::parse_url(call.url, from) ||
	    !http::parse_redirect_target(answer.headers.GetHeaderValue("Location"), from.path + from.query, to)) {
		return false;
	}
	if (to.host.empty()) {
		to.host = from.host;
		to.port = from.port;
	}
	auto origin = [&](const http::UrlComponents &url) {
		const auto scheme = url.scheme.empty() ? from.scheme : url.scheme;
		const auto host = url.host.find(':') == string::npos ? url.host : "[" + url.host + "]";
		return scheme + "://" + host + ":" + (!url.port.empty() ? url.port : scheme == "https" ? "443" : "80");
	};
	if (!StringUtil::CIEquals(origin(from), origin(to))) {
		for (auto it = call.headers.begin(); it != call.headers.end();) {
			it = http::is_for_any_host(it->first) ? std::next(it) : call.headers.erase(it);
		}
	}
	if ((status == 303 && call.method != "HEAD") || (status < 303 && call.method == "POST")) {
		call.method = "GET";
		call.body.clear();
		call.content_type.clear();
	}
	call.url = origin(to) + to.path + to.query;
	return true;
}

static QuackapiHttpFetchResult SendTls(DatabaseInstance &db, const QuackapiHttpRequest &call);

QuackapiHttpFetchResult QuackapiHttpFetch::Send(DatabaseInstance &db, const QuackapiHttpRequest &request) {
	auto call = request;
	// httplib follows redirects on its own. DuckDB's client would take the caller's keys along to any other host.
	for (idx_t redirects = 0;; redirects++) {
		const auto error = Normalize(call);
		if (!error.empty()) {
			return Failed(error);
		}
		if (IsPlainHTTP(call.url)) {
			return SendPlain(call);
		}
		auto result = SendTls(db, call);
		if (call.public_only || redirects == CPPHTTPLIB_REDIRECT_MAX_COUNT || !FollowRedirect(call, result)) {
			return result;
		}
		// The limit of each https call is rounded up to a second.
		if (std::chrono::steady_clock::now() >= QuackapiCurrentDeadline()) {
			return Failed("Timeout was reached");
		}
	}
}

static QuackapiHttpFetchResult SendTls(DatabaseInstance &db, const QuackapiHttpRequest &call) {
	// The Built-In client has no TLS and only GET (http_util.cpp). Point at curl_httpfs /
	// httpfs rather than fail deep in the client.
	const auto util_name = HTTPUtil::Get(db).GetName();
	if (util_name == "Built-In") {
		throw InvalidConfigurationException(
		    "quackapi outbound %s over https requires an HTTP client with full method support and TLS. "
		    "LOAD curl_httpfs (recommended) or LOAD httpfs, then retry. Active HTTPUtil is '%s'.",
		    call.method, util_name);
	}
	if (call.method == "PATCH") {
		return Failed("DuckDB's HTTP client cannot send PATCH over https. " + string(HTTPS_ADVICE));
	}
	if (!call.body.empty() && call.method != "POST" && call.method != "PUT") {
		return Failed("DuckDB's HTTP client cannot send a body with " + call.method + " over https. " +
		              string(HTTPS_ADVICE));
	}
	if (call.public_only) {
		// The client looks the name up again. An internal service that a changed answer points to still gets nothing:
		// it would have to present a valid certificate for the public host first.
		QuackapiAddress address;
		string ip;
		const auto error = RequirePublic(call, address, ip);
		if (!error.empty()) {
			return Failed(error);
		}
	}

	return WithUtilClient(db, call, [&](HTTPUtil &http_util, HTTPParams &params, unique_ptr<HTTPClient> &client) {
		HTTPHeaders headers(db);
		if (!call.content_type.empty()) {
			headers.Insert("Content-Type", call.content_type);
		}
		InsertExtraHeaders(headers, call.headers);
		auto send = [&](BaseRequest &info) {
			info.try_request = true;
			return FromResponse(http_util.Request(info, client));
		};
		const auto body = const_data_ptr_cast(call.body.data());
		if (call.method == "POST") {
			PostRequestInfo info(call.url, headers, params, body, call.body.size());
			return send(info);
		}
		if (call.method == "PUT") {
			PutRequestInfo info(call.url, headers, params, body, call.body.size(), call.content_type);
			return send(info);
		}
		if (call.method == "DELETE") {
			DeleteRequestInfo info(call.url, headers, params);
			return send(info);
		}
		if (call.method == "HEAD") {
			HeadRequestInfo info(call.url, headers, params);
			return send(info);
		}
		if (call.method == "OPTIONS") {
			OptionsRequestInfo info(call.url, headers, params);
			return send(info);
		}
		GetRequestInfo info(call.url, headers, params, nullptr, nullptr);
		return send(info);
	});
}

namespace {

//! The database's settings, with the check of certificates on.
class CheckingOpener : public DatabaseFileOpener {
public:
	explicit CheckingOpener(DatabaseInstance &db) : DatabaseFileOpener(db) {
	}
	SettingLookupResult TryGetCurrentSetting(const Identifier &key, Value &result) override {
		auto found = DatabaseFileOpener::TryGetCurrentSetting(key, result);
		auto &name = key.GetIdentifierName();
		if (found && (name == "enable_server_cert_verification" || name == "enable_curl_server_cert_verification")) {
			result = Value::BOOLEAN(true);
			checks = true;
		}
		return found;
	}
	SettingLookupResult TryGetCurrentSetting(const Identifier &key, Value &result, FileOpenerInfo &) override {
		return TryGetCurrentSetting(key, result);
	}

	//! The client has read one of these settings.
	bool checks = false;
};

} // namespace

unique_ptr<HTTPParams> QuackapiCheckedHttpParams(DatabaseInstance &db, HTTPUtil &http_util, const string &url,
                                                 int64_t timeout_ms) {
	CheckingOpener opener(db);
	FileOpenerInfo info;
	info.file_path = url;
	auto params = http_util.InitializeParameters(&opener, &info);
	if (!opener.checks) {
		// httpfs refuses every request after this, so only for a client without those settings.
		params->override_verify_ssl = true;
		params->verify_ssl = true;
	}
	// curl_httpfs and httpfs read whole seconds only, and 0 as no limit.
	params->timeout = NumericCast<uint64_t>(MaxValue<int64_t>(1, (timeout_ms + 999) / 1000));
	params->timeout_usec = 0;
	params->retries = 0;
	params->keep_alive = false;
	params->follow_location = false;
	return params;
}

QuackapiHttpFetchResult QuackapiHttpFetch::Trusted(DatabaseInstance &db, const string &url, const string *form,
                                                   const unordered_map<string, string> &extra_headers,
                                                   int64_t timeout_ms, idx_t max_bytes) {
	QuackapiHttpFetchResult out;
	string fetch_url;
	if (!NormalizeFetchURL(url, "quackapi", fetch_url, out.request_error)) {
		return out;
	}
	if (!IsSupportedScheme(fetch_url)) {
		out.request_error = "the address must use http:// or https://";
		return out;
	}
	const char *too_large = "the response is too large";
	const char *form_type = "application/x-www-form-urlencoded";
	if (IsPlainHTTP(fetch_url)) {
		string origin, path, body;
		SplitURL(fetch_url, origin, path);
		auto client = DialPlain(origin);
		client->set_follow_location(false);
		client->set_keep_alive(false);
		client->set_max_timeout(static_cast<time_t>(timeout_ms));
		client->set_connection_timeout(static_cast<time_t>(timeout_ms / 1000), (timeout_ms % 1000) * 1000);
		quackapi_httplib::Request request;
		request.method = form ? "POST" : "GET";
		request.start_time_ = std::chrono::steady_clock::now(); // the time limit counts from here
		request.path = path;
		for (auto &header : extra_headers) {
			request.set_header(header.first, header.second);
		}
		if (form) {
			request.set_header("Content-Type", form_type);
			request.body = *form;
		}
		request.content_receiver = [&](const char *data, size_t size, size_t, size_t) {
			body.append(data, size);
			return body.size() <= max_bytes;
		};
		auto response = client->send(request);
		if (body.size() > max_bytes) {
			out.request_error = too_large;
			return out;
		}
		out = FromHttplibResult(response);
		out.body = std::move(body);
		return out;
	}

	auto &http_util = HTTPUtil::Get(db);
	if (http_util.GetName() == "Built-In") {
		out.request_error = "https needs an HTTP client with TLS: LOAD httpfs or curl_httpfs";
		return out;
	}
	auto params = QuackapiCheckedHttpParams(db, http_util, fetch_url, timeout_ms);
	HTTPHeaders headers(db);
	InsertExtraHeaders(headers, extra_headers);
	unique_ptr<HTTPClient> client;
	if (form) {
		headers.Insert("Content-Type", form_type);
		PostRequestInfo request(fetch_url, headers, *params, const_data_ptr_cast(form->data()), form->size());
		request.try_request = true;
		out = FromResponse(http_util.Request(request, client));
	} else {
		// Read here, because the client would first take an endless answer into memory, or wait for a slow one.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
		string body;
		bool late = false;
		GetRequestInfo request(
		    fetch_url, headers, *params, [](const HTTPResponse &) { return true; },
		    [&](const_data_ptr_t data, idx_t size) {
			    body.append(const_char_ptr_cast(data), size);
			    late = std::chrono::steady_clock::now() > deadline;
			    return body.size() <= max_bytes && !late;
		    });
		request.try_request = true;
		out = FromResponse(http_util.Request(request, client));
		if (!body.empty()) {
			out.body = std::move(body);
		}
		if (late) {
			out.request_error = "the answer took too long";
		}
	}
	if (out.body.size() > max_bytes) {
		out.body.clear();
		out.request_error = too_large;
	}
	return out;
}

vector<QuackapiHttpPoolStats> QuackapiHttpFetch::PoolStats() {
	vector<QuackapiHttpPoolStats> out;
	auto &pool = ConnectionPool::Get();
	std::lock_guard<std::mutex> guard(pool.lock);
	for (auto &entry : pool.hosts) {
		QuackapiHttpPoolStats stats;
		stats.host = entry.first;
		stats.idle = entry.second.plain_idle.size() + entry.second.util_idle.size();
		stats.dialed = entry.second.dialed;
		stats.reused = entry.second.reused;
		out.push_back(std::move(stats));
	}
	return out;
}

void QuackapiHttpFetch::ResetPool() {
	// Drop idle keep-alive sockets *before* httplib Server join. Stop paths
	// detach ~QuackapiHttpServer; if pooled clients still hold the peer open,
	// worker join can block until read timeout (600s) and CI process exit hangs
	// with no log upload (Windows runner "lost communication").
	auto &pool = ConnectionPool::Get();
	std::lock_guard<std::mutex> guard(pool.lock);
	for (auto &entry : pool.hosts) {
		for (auto &plain : entry.second.plain_idle) {
			if (plain.client) {
				plain.client->stop();
			}
		}
		// HTTPUtil clients: unique_ptr reset is enough (no keep-alive join path
		// into our inbound Server).
		entry.second.plain_idle.clear();
		entry.second.util_idle.clear();
	}
	pool.hosts.clear();
}

//===--------------------------------------------------------------------===//
// SQL surface
//===--------------------------------------------------------------------===//

LogicalType QuackapiReceiptType() {
	child_list_t<LogicalType> children;
	children.emplace_back("status", LogicalType::INTEGER);
	children.emplace_back("reason", LogicalType::VARCHAR);
	children.emplace_back("body", LogicalType::VARCHAR);
	children.emplace_back("headers", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	children.emplace_back("error", LogicalType::VARCHAR);
	children.emplace_back("reused_connection", LogicalType::BOOLEAN);
	children.emplace_back("body_blob", LogicalType::BLOB);
	child_list_t<LogicalType> column_fields;
	column_fields.emplace_back("name", LogicalType::VARCHAR);
	column_fields.emplace_back("type", LogicalType::TYPE());
	children.emplace_back("columns", LogicalType::LIST(LogicalType::STRUCT(std::move(column_fields))));
	children.emplace_back("rows", LogicalType::LIST(LogicalType::VARIANT()));
	children.emplace_back("started_at", LogicalType::TIMESTAMP_TZ);
	children.emplace_back("elapsed_ms", LogicalType::DOUBLE);
	children.emplace_back("attempts", LogicalType::INTEGER);
	return LogicalType::STRUCT(std::move(children));
}

Value QuackapiReceiptValue(const QuackapiHttpFetchResult &result) {
	vector<Value> header_keys;
	vector<Value> header_values;
	for (auto &entry : result.headers) {
		// The other server's bytes, which need not be UTF-8.
		header_keys.emplace_back(QuackapiValidUtf8(entry.first));
		header_values.emplace_back(QuackapiValidUtf8(entry.second));
	}
	child_list_t<Value> children;
	children.emplace_back("status", Value::INTEGER(static_cast<int32_t>(result.status)));
	children.emplace_back("reason", Value(QuackapiValidUtf8(result.reason)));
	children.emplace_back("body", Utf8Proc::IsValid(result.body.data(), result.body.size())
	                                  ? Value(result.body)
	                                  : Value(LogicalType::VARCHAR));
	children.emplace_back("headers", Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(header_keys),
	                                            std::move(header_values)));
	children.emplace_back("error",
	                      result.request_error.empty() ? Value(LogicalType::VARCHAR) : Value(result.request_error));
	children.emplace_back("reused_connection", Value::BOOLEAN(result.reused_connection));
	children.emplace_back("body_blob", Value::BLOB_RAW(result.body));
	children.emplace_back("columns", result.typed_result.columns);
	children.emplace_back("rows", result.typed_result.rows);
	children.emplace_back("started_at", result.was_started ? Value::TIMESTAMPTZ(timestamp_tz_t(result.started_at))
	                                                       : Value(LogicalType::TIMESTAMP_TZ));
	children.emplace_back("elapsed_ms",
	                      result.was_started ? Value::DOUBLE(result.elapsed_ms) : Value(LogicalType::DOUBLE));
	children.emplace_back("attempts", Value::INTEGER(result.attempts));
	return Value::STRUCT(std::move(children));
}

int64_t QuackapiPositiveSetting(ClientContext &context, const string &name, int64_t fallback) {
	Value setting;
	if (!context.TryGetCurrentSetting(Identifier(name), setting) || setting.IsNull()) {
		return fallback;
	}
	const auto value = setting.GetValue<int64_t>();
	if (value <= 0) {
		throw InvalidInputException("%s must be > 0", name);
	}
	return value;
}

int64_t QuackapiNonNegativeSetting(ClientContext &context, const string &name, int64_t fallback) {
	Value setting;
	if (!context.TryGetCurrentSetting(Identifier(name), setting) || setting.IsNull()) {
		return fallback;
	}
	const auto value = setting.GetValue<int64_t>();
	if (value < 0) {
		throw InvalidInputException("%s must be >= 0", name);
	}
	return value;
}

namespace {

//! MAP(VARCHAR, VARCHAR) argument → header map. NULL / missing = no extras.
unordered_map<string, string> HeadersFromValue(const Value &value) {
	unordered_map<string, string> out;
	if (value.IsNull()) {
		return out;
	}
	auto &entries = MapValue::GetChildren(value);
	for (auto &entry : entries) {
		auto &kv = StructValue::GetChildren(entry);
		// A header without a value is not sent, so that 'Bearer ' || $token can be left out.
		if (kv.size() != 2 || kv[0].IsNull() || kv[1].IsNull()) {
			continue;
		}
		out[kv[0].ToString()] = kv[1].ToString();
	}
	return out;
}

using lane_gate_t = std::shared_ptr<QuackapiLaneGate>;

QuackapiHttpFetchResult NotSent(const QuackapiLaneGate &gate) {
	QuackapiHttpFetchResult receipt;
	receipt.request_error = "Not sent: lane \"" + gate.Limits().name + "\" had no free turn before the deadline";
	return receipt;
}

//! The caller's deadline, tightened by the session's quackapi_http_timeout_ms. Outside a served
//! request there is no other deadline, so this is what stops a call to a peer that went silent.
//! The deadline is read from the connection too: a call evaluated on a DuckDB worker thread
//! (a parallel scan) never sees the request thread's deadline.
std::chrono::steady_clock::time_point OutboundDeadline(ClientContext &context, int64_t call_timeout_ms = 0) {
	// A sum that is past the end of the clock would be in the past.
	const auto timeout_ms = std::min<int64_t>(
	    call_timeout_ms > 0 ? call_timeout_ms : QuackapiHttpTimeoutMs(context, Value()), 1000LL * 86400 * 365);
	return std::min(QuackapiContextDeadline(context),
	                std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms));
}

//! Restores the calling thread's deadline when an inline request returns or throws.
struct ScopedOutboundDeadline {
	explicit ScopedOutboundDeadline(std::chrono::steady_clock::time_point deadline)
	    : previous(QuackapiCurrentDeadline()) {
		QuackapiSetCurrentDeadline(deadline);
	}
	explicit ScopedOutboundDeadline(ClientContext &context) : ScopedOutboundDeadline(OutboundDeadline(context)) {
	}
	~ScopedOutboundDeadline() {
		QuackapiSetCurrentDeadline(previous);
	}
	std::chrono::steady_clock::time_point previous;
};

//! Scalar callbacks cannot yield a pipeline. Their compatibility adapter uses
//! the engine's async pool and participates in its drain instead of owning OS threads.
class OutboundExecutorTask : public BaseExecutorTask {
public:
	OutboundExecutorTask(TaskExecutor &executor, std::function<void()> work)
	    : BaseExecutorTask(executor), work(std::move(work)) {
	}
	void ExecuteTask() override {
		work();
	}
	string TaskType() const override {
		return "QuackapiOutbound";
	}

private:
	std::function<void()> work;
};

//! Issue one independent outbound call per row of a chunk, CONCURRENTLY.
//!
//! Why this exists: these are scalar functions, so a chunk can carry up to
//! STANDARD_VECTOR_SIZE independent requests. Run serially, N calls against an
//! upstream with latency L cost N*L while the machine idles and the connection
//! pool sits unused. The pool already tolerates concurrent checkout (every path
//! takes ConnectionPool::lock), so fanning out is the whole fix.
//!
//! `perform(i)` must be safe to call from any thread. Exceptions are captured per
//! row rather than allowed to escape: WithPlainClient deliberately rethrows on a
//! half-written socket. Native tasks return failures as receipts rather than
//! cancelling unrelated rows. Argument validation that
//! must still raise to the caller therefore happens BEFORE the fan-out.
//!
//! The single-request case — what a route handler doing one upstream call per
//! request looks like — stays fully inline. No thread is created for it.
//!
//! `lanes` has the lane of each row, or is empty. `perform` gets the turn that was taken for the row. A row whose turn
//! never came is answered with "Not sent".
template <class PERFORM>
void FanOutRequests(ClientContext &context, const vector<bool> &skip, const vector<lane_gate_t> &lanes,
                    vector<QuackapiHttpFetchResult> &out, PERFORM &&perform) {
	context.BlockingInterruptCheck();
	const auto deadline = QuackapiContextDeadline(context);
	ScopedOutboundDeadline scoped(deadline);
	auto run_one = [&](idx_t i) {
		ScopedOutboundDeadline scoped_row(deadline);
		ScopedOutboundContext context_scope(context);
		try {
			out[i] = perform(i);
		} catch (std::exception &e) {
			out[i].request_error = ErrorData(e).RawMessage();
		} catch (...) {
			out[i].request_error = "unknown error during outbound HTTP request";
		}
	};

	std::mutex line_mutex;
	QuackapiLaneLine line;
	idx_t active = 0;
	for (idx_t i = 0; i < skip.size(); i++) {
		if (!skip[i]) {
			line.Add(i, lanes.empty() ? nullptr : lanes[i]);
			active++;
		}
	}
	auto run_all = [&]() {
		for (;;) {
			context.BlockingInterruptCheck();
			idx_t row;
			QuackapiLaneTurn turn;
			std::chrono::steady_clock::time_point look_again;
			bool found;
			{
				std::lock_guard<std::mutex> guard(line_mutex);
				if (line.Empty()) {
					return;
				}
				found = line.Next(row, turn, look_again);
				if (!found && std::chrono::steady_clock::now() >= deadline) {
					for (auto &rest : line.TakeRest()) {
						out[rest.first] = NotSent(*rest.second);
					}
					return;
				}
			}
			if (found) {
				run_one(row);
			} else {
				std::this_thread::sleep_until(
				    std::min(look_again, std::chrono::steady_clock::now() + std::chrono::milliseconds(5)));
			}
		}
	};
	if (active <= 1) {
		run_all();
		context.BlockingInterruptCheck();
		return;
	}

	const idx_t n_tasks = active < MAX_OUTBOUND_FANOUT ? active : MAX_OUTBOUND_FANOUT;
	std::mutex running_mutex;
	std::condition_variable ended;
	idx_t running = 0;
	TaskExecutor executor(context, TaskSchedulerType::ASYNC);
	// This thread is one of them.
	for (idx_t t = 1; t < n_tasks; t++) {
		executor.ScheduleTask(make_uniq<OutboundExecutorTask>(executor, [&]() {
			struct Running {
				std::mutex &mutex;
				std::condition_variable &ended;
				idx_t &count;
				Running(std::mutex &mutex_p, std::condition_variable &ended_p, idx_t &count_p)
				    : mutex(mutex_p), ended(ended_p), count(count_p) {
					std::lock_guard<std::mutex> guard(mutex);
					count++;
				}
				~Running() {
					std::lock_guard<std::mutex> guard(mutex);
					count--;
					ended.notify_all();
				}
			} scope(running_mutex, ended, running);
			run_all();
		}));
	}
	std::exception_ptr failure;
	try {
		run_all();
	} catch (...) {
		failure = std::current_exception();
	}
	{
		// No row is left, so a task that starts now ends at once. WorkOnTasks() would burn a core until the last
		// answer.
		std::unique_lock<std::mutex> guard(running_mutex);
		ended.wait(guard, [&]() { return running == 0; });
	}
	executor.WorkOnTasks();
	if (failure) {
		std::rethrow_exception(failure);
	}
	context.BlockingInterruptCheck();
}

void DecodePostResponse(ClientContext &context, DatabaseInstance &db, QuackapiHttpFetchResult &response,
                        ResponseFormat format, std::chrono::steady_clock::time_point deadline);

//! One call, from either the scalar or the table form.
struct OutboundRequest : public QuackapiHttpRequest {
	ResponseFormat response_format = ResponseFormat::RAW;
	//! 0: no limit of its own.
	int64_t timeout_ms = 0;
	Value lane_name;
	//! Set by Prepare().
	QuackapiLaneUse lane;
	//! For a call without a lane: its timeout_ms counts from the start of the query's step and covers its retries.
	std::chrono::steady_clock::time_point call_deadline;

	void Prepare(ClientContext &context) {
		lane = QuackapiUseLane(context, lane_name);
		call_deadline = OutboundDeadline(context, timeout_ms);
	}

	//! In a lane each try has the whole timeout_ms, and what it waits in between ends at the caller's deadline.
	QuackapiHttpFetchResult Perform(ClientContext &context, DatabaseInstance &db) const {
		const auto started_at = Timestamp::GetCurrentTimestamp();
		const auto began = std::chrono::steady_clock::now();
		QuackapiRetries tries(*this, lane.lane, lane.lane ? QuackapiContextDeadline(context) : call_deadline);
		while (true) {
			const auto deadline = lane.lane ? OutboundDeadline(context, timeout_ms) : call_deadline;
			ScopedOutboundDeadline scoped(deadline);
			auto response = QuackapiHttpFetch::Send(db, *this);
			if (tries.WaitForNext(response, [&]() { return context.IsInterrupted(); })) {
				continue;
			}
			context.BlockingInterruptCheck();
			DecodePostResponse(context, db, response, response_format, deadline);
			const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - began;
			response.SetTiming(started_at, elapsed.count(), tries.Sent());
			return response;
		}
	}
};

//! The options that every form takes, in the order in which the scalars declare them.
const vector<pair<const char *, LogicalType>> &FetchOptions() {
	static const vector<pair<const char *, LogicalType>> options = {
	    {"response_format", LogicalType::VARCHAR}, {"timeout_ms", LogicalType::BIGINT},
	    {"retries", LogicalType::BIGINT},          {"retry_unsafe", LogicalType::BOOLEAN},
	    {"public_only", LogicalType::BOOLEAN},     {"lane", LogicalType::VARCHAR}};
	return options;
}

using fetch_argument_t = std::function<Value(const char *name)>;

enum class FetchFunction : uint8_t { GET, POST, FETCH };

const char *FunctionName(FetchFunction function) {
	return function == FetchFunction::GET    ? "quackapi_get"
	       : function == FetchFunction::POST ? "quackapi_post"
	                                         : "quackapi_fetch";
}

//! `argument` gives NULL for one that the call left out.
OutboundRequest ReadRequest(FetchFunction function, const fetch_argument_t &argument) {
	OutboundRequest request;
	request.caller = FunctionName(function);
	request.url = argument("url").ToString();
	auto content_type = argument("content_type");
	if (function == FetchFunction::FETCH) {
		request.method = QuackapiReadMethod(argument("method").ToString());
		QuackapiReadBody(argument("body"), request);
	} else if (function == FetchFunction::POST) {
		request.method = "POST";
		request.body = argument("body").ToString();
		request.content_type = "application/json";
	}
	if (function != FetchFunction::GET) {
		QuackapiReadHeaders(argument("headers"), content_type, request);
	} else {
		request.headers = HeadersFromValue(argument("headers"));
	}
	auto format = argument("response_format");
	request.response_format = ParseResponseFormat(format.IsNull() ? "raw" : format.ToString());
	ApplyResponseAccept(request.headers, request.response_format);
	const auto timeout = argument("timeout_ms");
	request.timeout_ms = timeout.IsNull() ? 0 : timeout.GetValue<int64_t>();
	if (!timeout.IsNull() && request.timeout_ms <= 0) {
		throw InvalidInputException("timeout_ms must be > 0");
	}
	QuackapiReadSendOptions(argument, request);
	request.lane_name = argument("lane");
	return request;
}

//! The names of the arguments before the options: those of quackapi_get and quackapi_post as far as they are given.
vector<const char *> LeadingArguments(FetchFunction function, idx_t count) {
	vector<const char *> names;
	switch (function) {
	case FetchFunction::GET:
		names = {"url", "headers"};
		break;
	case FetchFunction::POST:
		names = {"url", "body", "content_type", "headers"};
		break;
	case FetchFunction::FETCH:
		names = {"method", "url", "body", "headers", "content_type"};
		break;
	}
	names.resize(count);
	return names;
}

template <FetchFunction FUNCTION>
void FetchScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	auto &db = *context.db;
	const auto count = args.size();
	result.SetVectorType(VectorType::FLAT_VECTOR);

	auto names = LeadingArguments(FUNCTION, args.ColumnCount() - FetchOptions().size());
	// A NULL in any POST argument skips the row. For the others only a NULL url or method does: they take NULL headers
	// or a NULL body as none.
	const idx_t required = FUNCTION == FetchFunction::POST ? names.size() : FUNCTION == FetchFunction::GET ? 1 : 2;
	for (auto &option : FetchOptions()) {
		names.push_back(option.first);
	}
	vector<bool> skip(count, false);
	vector<OutboundRequest> requests(count);
	vector<lane_gate_t> lanes(count);
	for (idx_t i = 0; i < count; i++) {
		for (idx_t col = 0; col < required && !skip[i]; col++) {
			skip[i] = args.data[col].GetValue(i).IsNull();
		}
		if (skip[i]) {
			continue;
		}
		requests[i] = ReadRequest(FUNCTION, [&](const char *name) {
			for (idx_t col = 0; col < names.size(); col++) {
				if (StringUtil::Equals(names[col], name)) {
					return args.data[col].GetValue(i);
				}
			}
			return Value();
		});
		requests[i].Prepare(context);
		lanes[i] = requests[i].lane.turn;
	}

	vector<QuackapiHttpFetchResult> out(count);
	FanOutRequests(context, skip, lanes, out, [&](idx_t i) { return requests[i].Perform(context, db); });

	for (idx_t i = 0; i < count; i++) {
		result.SetValue(i, skip[i] ? Value(QuackapiReceiptType()) : QuackapiReceiptValue(out[i]));
	}
}

void DecodePostResponse(ClientContext &context, DatabaseInstance &db, QuackapiHttpFetchResult &response,
                        ResponseFormat format, std::chrono::steady_clock::time_point deadline) {
	if (!response.request_error.empty()) {
		return;
	}
	const auto max_bytes = QuackapiMaxResponseBytes(context);
	if (response.body.size() > max_bytes) {
		response.request_error = BODY_TOO_LARGE;
		response.body.clear();
		return;
	}
	if (static_cast<int>(response.status) < 200 || static_cast<int>(response.status) >= 300) {
		return;
	}
	// 204 No Content carries no body by definition (RFC 9110 §15.3.5): a typed
	// decode would fail on the empty body ("could not read Arrow IPC schema")
	// or on the absent Content-Type. There is no schema to decode — leave rows
	// unset with no error; status 204 already says the response was empty.
	if (static_cast<int>(response.status) == 204) {
		return;
	}
	try {
		if (format == ResponseFormat::RAW) {
			return;
		}
		if (!HasResponseType(response.headers, format)) {
			throw InvalidInputException("response Content-Type does not match response_format");
		}
		QuackapiTypedResult typed_result;
		if (format == ResponseFormat::ARROW) {
			typed_result = TypedRowsFromArrowBody(context, db, response.body, max_bytes, deadline);
		} else {
			try {
				typed_result = TypedRowsFromParquetBody(context, response.body, max_bytes, deadline);
			} catch (const InterruptException &) {
				throw;
			} catch (const std::exception &) {
				// Native errors may include staging paths and generated SQL.
				CheckTypedDecodeDeadline(context, deadline);
				response.request_error = "Parquet response decode failed";
				return;
			}
		}
		CheckTypedDecodeDeadline(context, deadline);
		response.typed_result = std::move(typed_result);
	} catch (const InterruptException &) {
		throw;
	} catch (const std::exception &e) {
		response.request_error = ErrorData(e).RawMessage();
	}
}

struct FetchTableBindData : public TableFunctionData {
	OutboundRequest request;
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<FetchTableBindData>(*this);
	}
};

struct FetchTableGlobalState : public GlobalTableFunctionState {
	QuackapiHttpFetchResult receipt;
	OutboundRequest request;
	bool ready = false;
	bool finished = false;
};

void AsyncReceiptExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	context.BlockingInterruptCheck();
	auto &state = data_p.global_state->Cast<FetchTableGlobalState>();
	if (state.finished) {
		data_p.async_result = AsyncResultType::FINISHED;
		return;
	}
	// A resumed scan arrives only after the previously scheduled step finished.
	while (!state.ready) {
		vector<unique_ptr<AsyncTask>> tasks;
		tasks.push_back(make_uniq<CallbackAsyncTask>([&state, &context]() {
			auto &request = state.request;
			const auto deadline = QuackapiContextDeadline(context);
			ScopedOutboundDeadline scoped(deadline);
			ScopedOutboundContext context_scope(context);
			QuackapiLaneTurn turn;
			if (request.lane.turn &&
			    !QuackapiWaitForTurn(
			        request.lane.turn, deadline, [&]() { return context.IsInterrupted(); }, turn)) {
				state.receipt = NotSent(*request.lane.turn);
			} else {
				state.receipt = request.Perform(context, *context.db);
			}
			state.ready = true;
		}));
		auto pending = AsyncResult::FromTasks(std::move(tasks), TaskSchedulerType::ASYNC);
		if (data_p.HandleBlocked(pending)) {
			return;
		}
	}
	context.BlockingInterruptCheck();
	auto value = QuackapiReceiptValue(state.receipt);
	auto &children = StructValue::GetChildren(value);
	for (idx_t col = 0; col < children.size(); col++) {
		output.data[col].SetValue(0, children[col]);
	}
	output.SetChildCardinality(1);
	state.finished = true;
	data_p.async_result = AsyncResultType::HAVE_MORE_OUTPUT;
}

void ReceiptColumns(vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result_type = QuackapiReceiptType();
	for (auto &child : StructType::GetChildTypes(result_type)) {
		names.push_back(child.first);
		return_types.push_back(child.second);
	}
}

//! Adds one scalar overload with the shared options.
void AddFetchOverload(ScalarFunctionSet &set, FunctionSignature signature, scalar_function_t function) {
	ScalarFunction overload(set.name, {}, QuackapiReceiptType(), std::move(function));
	signature.SetReturnType(QuackapiReceiptType());
	// VOLATILE on every overload, deliberately. Without it DuckDB constant-folds
	// a call whose arguments are all literals — `FROM range(1000)` around a fetch
	// with a fixed URL executes ONE request and copies the answer 1000 times.
	// That is wrong for a function with side effects and it silently invalidates
	// any benchmark built on it.
	for (auto &option : FetchOptions()) {
		signature.AddKeywordOnly(option.first, option.second, Value(option.second));
	}
	overload.GetSignature() = std::move(signature);
	overload.SetVolatile();
	overload.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	set.AddFunction(overload);
}

FunctionSignature Arguments(vector<LogicalType> types) {
	return FunctionSignature(std::move(types), LogicalType::SQLNULL);
}

template <FetchFunction FUNCTION>
unique_ptr<FunctionData> FetchTableBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                        vector<Identifier> &names) {
	const auto leading = LeadingArguments(FUNCTION, input.inputs.size());
	const idx_t required = FUNCTION == FetchFunction::GET ? 1 : 2;
	for (idx_t i = 0; i < required; i++) {
		if (input.inputs[i].IsNull()) {
			throw InvalidInputException("%s table argument %s must be non-NULL", FunctionName(FUNCTION), leading[i]);
		}
	}
	auto bind = make_uniq<FetchTableBindData>();
	bind->request = ReadRequest(FUNCTION, [&](const char *name) {
		for (idx_t i = 0; i < leading.size(); i++) {
			if (StringUtil::Equals(leading[i], name)) {
				return input.inputs[i];
			}
		}
		auto entry = input.named_parameters.find(name);
		return entry == input.named_parameters.end() ? Value() : entry->second;
	});
	ReceiptColumns(types, names);
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> FetchTableInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<FetchTableBindData>();
	auto state = make_uniq<FetchTableGlobalState>();
	state->request = bind.request;
	state->request.Prepare(context);
	return std::move(state);
}

TableFunction FetchTable(const char *name, FunctionSignature signature, table_function_bind_t bind) {
	TableFunction function(name, {}, AsyncReceiptExec, bind, FetchTableInit);
	function.GetSignature() = std::move(signature);
	for (auto &option : FetchOptions()) {
		AddNamedParameter(function, option.first, option.second);
	}
	return function;
}

} // namespace

string QuackapiReadMethod(const string &method) {
	const auto upper = StringUtil::Upper(method);
	for (auto known : {"GET", "HEAD", "OPTIONS", "POST", "PUT", "PATCH", "DELETE"}) {
		if (upper == known) {
			return upper;
		}
	}
	throw InvalidInputException("method must be GET, HEAD, OPTIONS, POST, PUT, PATCH or DELETE");
}

void QuackapiReadBody(const Value &body, QuackapiHttpRequest &request) {
	if (body.IsNull()) {
		return;
	}
	const bool blob = body.type().id() == LogicalTypeId::BLOB;
	if (!blob && body.type().id() != LogicalTypeId::VARCHAR) {
		throw InvalidInputException("body must be VARCHAR, JSON or BLOB, not %s. For JSON write to_json(...)",
		                            body.type().ToString());
	}
	request.body = StringValue::Get(body);
	request.content_type = blob ? "application/octet-stream" : "application/json";
}

void QuackapiReadHeaders(const Value &headers, const Value &content_type, QuackapiHttpRequest &request) {
	if (!content_type.IsNull()) {
		request.content_type = content_type.ToString();
	}
	request.headers = HeadersFromValue(headers);
	for (auto it = request.headers.begin(); it != request.headers.end();) {
		if (!StringUtil::CIEquals(it->first, "content-type")) {
			++it;
			continue;
		}
		if (content_type.IsNull()) {
			request.content_type = it->second;
		}
		it = request.headers.erase(it);
	}
}

void QuackapiReadSendOptions(const std::function<Value(const char *name)> &option, QuackapiHttpRequest &request) {
	const auto flag = [&](const char *name) {
		const auto value = option(name);
		return !value.IsNull() && value.GetValue<bool>();
	};
	request.public_only = flag("public_only");
	request.retry_unsafe = flag("retry_unsafe");
	const auto retries = option("retries");
	request.retries = retries.IsNull() ? -1 : retries.GetValue<int64_t>();
	if (!retries.IsNull() && (request.retries < 0 || request.retries > MAX_RETRIES)) {
		throw InvalidInputException("retries must be between 0 and %d", MAX_RETRIES);
	}
	if (request.retries > 0 && !request.retry_unsafe && !QuackapiMayRepeat(request)) {
		throw InvalidInputException("retries with %s can do the work twice. Send an Idempotency-Key header that the "
		                            "other server knows, or set retry_unsafe := true",
		                            request.method);
	}
}

idx_t QuackapiMaxResponseBytes(ClientContext &context) {
	int64_t serving_timeout = 0, response_limit = 0;
	if (!QuackapiGetServingBudget(context, serving_timeout, response_limit)) {
		response_limit = QuackapiPositiveSetting(context, "quackapi_max_response_bytes", 16 * 1024 * 1024);
	}
	return NumericCast<idx_t>(response_limit);
}

int64_t QuackapiHttpTimeoutMs(ClientContext &context, const Value &timeout_ms) {
	if (timeout_ms.IsNull()) {
		return QuackapiPositiveSetting(context, "quackapi_http_timeout_ms", OUTBOUND_TIMEOUT_SECONDS * 1000);
	}
	const auto milliseconds = timeout_ms.GetValue<int64_t>();
	if (milliseconds <= 0) {
		throw InvalidInputException("timeout_ms must be > 0");
	}
	return milliseconds;
}

void RegisterQuackapiHttpFetchFunctions(ExtensionLoader &loader) {
	const auto header_type = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);

	ScalarFunctionSet post_set("quackapi_post");
	const auto post = FetchScalar<FetchFunction::POST>;
	AddFetchOverload(post_set, Arguments({LogicalType::VARCHAR, LogicalType::VARCHAR}), post);
	AddFetchOverload(post_set, Arguments({LogicalType::VARCHAR, LogicalType::JSON()}), post);
	AddFetchOverload(post_set, Arguments({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}), post);
	AddFetchOverload(post_set,
	                 Arguments({LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, header_type}), post);
	RegisterFallible(loader, post_set);

	// GET parity with POST: same receipt, same knobs, no body parameter —
	// a GET with a body is refused by having no way to supply one.
	ScalarFunctionSet get_set("quackapi_get");
	AddFetchOverload(get_set, Arguments({LogicalType::VARCHAR}), FetchScalar<FetchFunction::GET>);
	AddFetchOverload(get_set, Arguments({LogicalType::VARCHAR, header_type}), FetchScalar<FetchFunction::GET>);
	RegisterFallible(loader, get_set);

	auto fetch_arguments = Arguments({});
	fetch_arguments.AddParameter("method", LogicalType::VARCHAR)
	    .AddParameter("url", LogicalType::VARCHAR)
	    .AddParameter("body", LogicalType::ANY, Value())
	    .AddParameter("headers", header_type, Value(header_type))
	    .AddParameter("content_type", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	ScalarFunctionSet fetch_set("quackapi_fetch");
	AddFetchOverload(fetch_set, fetch_arguments, FetchScalar<FetchFunction::FETCH>);
	RegisterFallible(loader, fetch_set);

	// Table forms yield the SQL pipeline while DuckDB's async pool performs the
	// request. Scalar overloads keep their existing receipt and row-alignment contract.
	auto post_table = FetchTable("quackapi_post", Arguments({LogicalType::VARCHAR, LogicalType::VARCHAR}),
	                             FetchTableBind<FetchFunction::POST>);
	AddNamedParameter(post_table, "headers", header_type);
	AddNamedParameter(post_table, "content_type", LogicalType::VARCHAR);
	QuackapiRegister(loader, post_table);

	auto get_table = FetchTable("quackapi_get", Arguments({LogicalType::VARCHAR}), FetchTableBind<FetchFunction::GET>);
	AddNamedParameter(get_table, "headers", header_type);
	QuackapiRegister(loader, get_table);

	QuackapiRegister(loader, FetchTable("quackapi_fetch", fetch_arguments, FetchTableBind<FetchFunction::FETCH>));
	RegisterQuackapiHttpStreamFunctions(loader);
	QuackapiRegister(loader, QuackapiListing<QuackapiHttpPoolStats>::Function(
	                             "quackapi_http_pool", {},
	                             {{"host", LogicalType::VARCHAR},
	                              {"idle", LogicalType::BIGINT},
	                              {"dialed", LogicalType::BIGINT},
	                              {"reused", LogicalType::BIGINT}},
	                             [](ClientContext &, const vector<Value> &) { return QuackapiHttpFetch::PoolStats(); },
	                             [](const QuackapiHttpPoolStats &host) -> vector<Value> {
		                             return {Value(host.host), Value::BIGINT(NumericCast<int64_t>(host.idle)),
		                                     Value::BIGINT(NumericCast<int64_t>(host.dialed)),
		                                     Value::BIGINT(NumericCast<int64_t>(host.reused))};
	                             }));
}

} // namespace duckdb
