#include "quackapi_http_fetch.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_queue.hpp"
#include "quackapi_lane.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_listing.hpp"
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
#include <ctime>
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
	out.status = HTTPUtil::ToStatusCode(response.status);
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
	return out;
}

constexpr const char *BODY_TOO_LARGE = "response body exceeds quackapi_max_response_bytes";

//! The largest answer that a call made by this query may bring back.
idx_t MaxResponseBytes(ClientContext &context) {
	int64_t serving_timeout = 0, response_limit = 0;
	if (!QuackapiGetServingBudget(context, serving_timeout, response_limit)) {
		response_limit = QuackapiPositiveSetting(context, "quackapi_max_response_bytes", 16 * 1024 * 1024);
	}
	return NumericCast<idx_t>(response_limit);
}

//! Send `request` on a pooled plain-HTTP client for `origin`, then return the
//! client to the pool. The client is only recycled when the transport stayed
//! healthy — a broken socket must not be handed to the next request.
QuackapiHttpFetchResult SendPooled(const string &origin, quackapi_httplib::Request request) {
	for (auto &header : request.headers) {
		// httplib refuses these too, but only after waiting for an answer to what it did not send.
		if (!quackapi_httplib::detail::fields::is_field_valid(header.first, header.second)) {
			QuackapiHttpFetchResult out;
			out.request_error = quackapi_httplib::to_string(quackapi_httplib::Error::InvalidHeaders);
			return out;
		}
	}
	// Counted as it arrives and after decompression: a small answer can unpack to a huge one.
	const auto max_bytes = outbound_context ? MaxResponseBytes(*outbound_context) : CPPHTTPLIB_PAYLOAD_MAX_LENGTH;
	string body;
	bool too_large = false;
	quackapi_httplib::Response head;
	request.response_handler = [&](const quackapi_httplib::Response &response) {
		head.status = response.status;
		head.reason = response.reason;
		head.headers = response.headers;
		return true;
	};
	request.content_receiver = [&](const char *data, size_t size, size_t, size_t) {
		too_large = size > max_bytes - body.size();
		if (!too_large) {
			body.append(data, size);
		}
		return !too_large;
	};
	unique_ptr<quackapi_httplib::Client> client;
	bool reused = false;
	{
		auto &pool = ConnectionPool::Get();
		std::lock_guard<std::mutex> guard(pool.lock);
		auto &host = PoolHost(pool, origin);
		if (!host.plain_idle.empty()) {
			client = std::move(host.plain_idle.back().client);
			host.plain_idle.pop_back();
			host.reused++;
			reused = true;
		} else {
			host.dialed++;
		}
	}
	if (!client) {
		client = DialPlain(origin);
	}
	// Reset on every checkout: a previous request's short deadline must not leak.
	const auto timeout_ms = QuackapiRemainingTimeoutMillis(OUTBOUND_TIMEOUT_SECONDS * 1000);
	client->set_max_timeout(static_cast<time_t>(timeout_ms));
	client->set_read_timeout(static_cast<time_t>(timeout_ms / 1000), static_cast<time_t>((timeout_ms % 1000) * 1000));
	client->set_write_timeout(static_cast<time_t>(timeout_ms / 1000), static_cast<time_t>((timeout_ms % 1000) * 1000));
	const auto connect_ms = std::min<int64_t>(timeout_ms, OUTBOUND_CONNECT_TIMEOUT_SECONDS * 1000);
	client->set_connection_timeout(static_cast<time_t>(connect_ms / 1000),
	                               static_cast<time_t>((connect_ms % 1000) * 1000));

	QuackapiHttpFetchResult result;
	bool healthy = false;
	try {
		unique_ptr<QuackapiCancellationGuard> cancellation;
		if (outbound_context) {
			cancellation = make_uniq<QuackapiCancellationGuard>(*outbound_context, [&client]() { client->stop(); });
		}
		request.start_time_ = std::chrono::steady_clock::now(); // the time limit counts from here
		auto res = client->send(request);
		healthy =
		    res.error() == quackapi_httplib::Error::Success && !(outbound_context && outbound_context->IsInterrupted());
		result = too_large ? FromHttplibResponse(head) : FromHttplibResult(res);
		if (too_large) {
			result.request_error = BODY_TOO_LARGE;
		} else {
			result.body = std::move(body);
		}
	} catch (...) {
		// Drop the client on the floor; a half-written socket is not reusable.
		throw;
	}
	result.reused_connection = reused;

	if (healthy) {
		auto &pool = ConnectionPool::Get();
		std::lock_guard<std::mutex> guard(pool.lock);
		auto &host = PoolHost(pool, origin);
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
QuackapiHttpFetchResult WithUtilClient(DatabaseInstance &db, const string &url, BUILD &&build) {
	auto &http_util = HTTPUtil::Get(db);
	string origin, path;
	SplitURL(url, origin, path);
	const auto key = http_util.GetName() + "|" + origin;

	unique_ptr<HTTPClient> client;
	bool reused = false;
	{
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

	auto params = http_util.InitializeParameters(db, url);
	params->keep_alive = true;
	const auto timeout_ms = QuackapiRemainingTimeoutMillis(OUTBOUND_TIMEOUT_SECONDS * 1000);
	params->timeout = timeout_ms / 1000;
	params->timeout_usec = (timeout_ms % 1000) * 1000;
	auto result = build(http_util, *params, client);
	result.reused_connection = reused;

	if (client && result.request_error.empty()) {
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

QuackapiHttpFetchResult QuackapiHttpFetch::PostPlain(const string &url, const string &body, const string &content_type,
                                                     const unordered_map<string, string> &extra_headers) {
	// The vendored httplib implements POST, so plain HTTP needs no companion
	// extension at all — unlike the HTTPUtil path in Post().
	string origin, path;
	SplitURL(url, origin, path);
	quackapi_httplib::Request request;
	request.method = "POST";
	request.path = path;
	request.headers = ToHttplibHeaders(extra_headers);
	request.set_header("Content-Type", content_type.empty() ? "application/octet-stream" : content_type);
	request.body = body;
	return SendPooled(origin, std::move(request));
}

QuackapiHttpFetchResult QuackapiHttpFetch::Post(DatabaseInstance &db, const string &url, const string &body,
                                                const string &content_type,
                                                const unordered_map<string, string> &extra_headers) {
	string fetch_url, url_error;
	if (!NormalizeFetchURL(url, "quackapi_post", fetch_url, url_error)) {
		QuackapiHttpFetchResult out;
		out.request_error = url_error;
		return out;
	}
	if (!IsSupportedScheme(fetch_url)) {
		QuackapiHttpFetchResult out;
		out.request_error = "quackapi_post url must use http:// or https://";
		return out;
	}
	if (content_type.find_first_of("\r\n") != string::npos) {
		// httplib would leave it out and send text/plain.
		QuackapiHttpFetchResult out;
		out.request_error = "quackapi_post content_type must not have a line break in it";
		return out;
	}
	if (IsPlainHTTP(fetch_url)) {
		return PostPlain(fetch_url, body, content_type, extra_headers);
	}

	// Built-In HTTPLibClient does not implement POST (http_util.cpp). Surface a
	// clear error pointing operators at curl_httpfs / httpfs rather than a raw
	// NotImplementedException deep in the client.
	auto &util = HTTPUtil::Get(db);
	const auto util_name = util.GetName();
	if (util_name == "Built-In") {
		throw InvalidConfigurationException(
		    "quackapi outbound POST over https requires an HTTP client with full method support. "
		    "LOAD curl_httpfs (recommended) or LOAD httpfs, then retry. Active HTTPUtil is '%s'.",
		    util_name);
	}

	return WithUtilClient(db, fetch_url, [&](HTTPUtil &http_util, HTTPParams &params, unique_ptr<HTTPClient> &client) {
		HTTPHeaders headers(db);
		if (!content_type.empty()) {
			headers.Insert("Content-Type", content_type);
		}
		InsertExtraHeaders(headers, extra_headers);
		PostRequestInfo request(fetch_url, headers, params, const_data_ptr_cast(body.data()), body.size());
		request.try_request = true;
		return FromResponse(http_util.Request(request, client));
	});
}

QuackapiHttpFetchResult QuackapiHttpFetch::Get(DatabaseInstance &db, const string &url,
                                               const unordered_map<string, string> &extra_headers) {
	string fetch_url, url_error;
	if (!NormalizeFetchURL(url, "quackapi_get", fetch_url, url_error)) {
		QuackapiHttpFetchResult out;
		out.request_error = url_error;
		return out;
	}
	if (!IsSupportedScheme(fetch_url)) {
		QuackapiHttpFetchResult out;
		out.request_error = "quackapi_get url must use http:// or https://";
		return out;
	}
	if (IsPlainHTTP(fetch_url)) {
		// The vendored httplib implements GET, so plain HTTP needs no companion
		// extension at all — unlike the HTTPUtil path below.
		string origin;
		quackapi_httplib::Request request;
		request.method = "GET";
		SplitURL(fetch_url, origin, request.path);
		request.headers = ToHttplibHeaders(extra_headers);
		return SendPooled(origin, std::move(request));
	}

	// The vendored httplib is built without OpenSSL, so the Built-In client
	// cannot do TLS. Surface a clear error pointing operators at curl_httpfs /
	// httpfs rather than a raw connect failure deep in the client.
	auto &util = HTTPUtil::Get(db);
	const auto util_name = util.GetName();
	if (util_name == "Built-In") {
		throw InvalidConfigurationException(
		    "quackapi outbound GET over https requires an HTTP client with TLS support. "
		    "LOAD curl_httpfs (recommended) or LOAD httpfs, then retry. Active HTTPUtil is '%s'.",
		    util_name);
	}

	return WithUtilClient(db, fetch_url, [&](HTTPUtil &http_util, HTTPParams &params, unique_ptr<HTTPClient> &client) {
		HTTPHeaders headers(db);
		InsertExtraHeaders(headers, extra_headers);
		GetRequestInfo request(fetch_url, headers, params, nullptr, nullptr);
		request.try_request = true;
		return FromResponse(http_util.Request(request, client));
	});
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
	auto params = http_util.InitializeParameters(db, fetch_url);
	params->timeout = timeout_ms / 1000;
	params->timeout_usec = (timeout_ms % 1000) * 1000;
	params->retries = 0;
	params->keep_alive = false;
	params->follow_location = false;
	// httpfs checks certificates only when asked to; never inherit that setting here.
	params->override_verify_ssl = true;
	params->verify_ssl = true;
	HTTPHeaders headers(db);
	InsertExtraHeaders(headers, extra_headers);
	unique_ptr<HTTPClient> client;
	if (form) {
		headers.Insert("Content-Type", form_type);
		PostRequestInfo request(fetch_url, headers, *params, const_data_ptr_cast(form->data()), form->size());
		request.try_request = true;
		out = FromResponse(http_util.Request(request, client));
	} else {
		GetRequestInfo request(fetch_url, headers, *params, nullptr, nullptr);
		request.try_request = true;
		out = FromResponse(http_util.Request(request, client));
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
		if (kv.size() != 2 || kv[0].IsNull()) {
			continue;
		}
		out[kv[0].ToString()] = kv[1].IsNull() ? string() : kv[1].ToString();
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
	auto deadline = QuackapiContextDeadline(context);
	Value setting;
	if (call_timeout_ms > 0 ||
	    (context.TryGetCurrentSetting("quackapi_http_timeout_ms", setting) && !setting.IsNull())) {
		const auto timeout_ms = call_timeout_ms > 0 ? call_timeout_ms : setting.GetValue<int64_t>();
		if (timeout_ms <= 0) {
			throw InvalidInputException("quackapi_http_timeout_ms must be > 0");
		}
		deadline = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms));
	}
	return deadline;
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

//! One quackapi_get or quackapi_post call, from either the scalar or the table form.
struct OutboundRequest {
	bool is_post = false;
	string url;
	string body;
	string content_type = "application/json";
	ResponseFormat response_format = ResponseFormat::RAW;
	unordered_map<string, string> headers;
	int64_t timeout_ms = 0;
	//! For one that waits for no lane: its timeout_ms counts from the start of the query's step, not of its own.
	std::chrono::steady_clock::time_point call_deadline;
	//! The lane that it has to take a turn in, if any.
	lane_gate_t lane;
	//! The lane that hears of a refusal: `lane`, or the one that the caller is in.
	lane_gate_t refusals;

	void TakeLane(ClientContext &context, const Value &name) {
		call_deadline = OutboundDeadline(context, timeout_ms);
		auto held = QuackapiGetLanes(context);
		if (!name.IsNull()) {
			refusals = QuackapiState::Get(*context.db).Lanes().Get(name.GetValue<string>());
			// One that the caller is in already has no second turn to give, if it runs one at a time.
			if (std::find(held.begin(), held.end(), refusals) == held.end()) {
				lane = refusals;
			}
		} else if (!held.empty()) {
			refusals = held.back();
		}
	}

	//! A Content-Type among the headers counts when there is no content_type argument. It is sent once either way.
	void TakeContentType(bool given) {
		for (auto it = headers.begin(); it != headers.end();) {
			if (!StringUtil::CIEquals(it->first, "content-type")) {
				++it;
				continue;
			}
			if (!given) {
				content_type = it->second;
			}
			it = headers.erase(it);
		}
	}

	//! Sends it, and sends it again when the other server says to come back later and the lane allows that. Each time
	//! has the whole timeout_ms; waiting in between ends at the caller's deadline.
	QuackapiHttpFetchResult Perform(ClientContext &context, DatabaseInstance &db) const {
		const auto started_at = Timestamp::GetCurrentTimestamp();
		const auto began = std::chrono::steady_clock::now();
		int32_t attempts = 0;
		while (true) {
			attempts++;
			const auto deadline = lane || attempts > 1 ? OutboundDeadline(context, timeout_ms) : call_deadline;
			ScopedOutboundDeadline scoped(deadline);
			auto response = is_post ? QuackapiHttpFetch::Post(db, url, body, content_type, headers)
			                        : QuackapiHttpFetch::Get(db, url, headers);
			std::chrono::steady_clock::time_point come_back;
			if (!refusals || !IsRefusal(response, come_back) ||
			    !WaitForAnother(context, come_back, attempts <= refusals->Limits().retry_refused)) {
				DecodePostResponse(context, db, response, response_format, deadline);
				const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - began;
				response.SetTiming(started_at, elapsed.count(), attempts);
				return response;
			}
		}
	}

private:
	//! 429, or 503 with a Retry-After. `come_back` is when the other server wants the next call.
	static bool IsRefusal(const QuackapiHttpFetchResult &response, std::chrono::steady_clock::time_point &come_back) {
		const auto status = static_cast<int>(response.status);
		const bool says_when = response.headers.HasHeader("Retry-After");
		if (status != 429 && !(status == 503 && says_when)) {
			return false;
		}
		int64_t seconds = 1;
		if (says_when) {
			const auto text = QuackapiTrim(response.headers.GetHeaderValue("Retry-After"));
			int32_t whole = 0;
			if (QuackapiParseWholeNumber(text, whole)) {
				seconds = whole;
			} else {
				const auto date = static_cast<int64_t>(quackapi_httplib::detail::parse_http_date(text));
				if (date > 0) {
					seconds = date - static_cast<int64_t>(std::time(nullptr));
				}
			}
		}
		// A server that asks for longer than a day is not believed, so that it cannot stop a lane for good.
		seconds = std::min<int64_t>(std::max<int64_t>(seconds, 0), 86400);
		come_back = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		return true;
	}

	//! Tells the lane, and waits until it can be sent again. False when that will not be.
	bool WaitForAnother(ClientContext &context, std::chrono::steady_clock::time_point come_back, bool again) const {
		refusals->Refused(come_back);
		const auto deadline = QuackapiContextDeadline(context);
		if (!again || come_back >= deadline) {
			return false;
		}
		std::chrono::steady_clock::time_point look_again;
		while (!refusals->TryStartAgain(look_again)) {
			context.BlockingInterruptCheck();
			if (std::chrono::steady_clock::now() >= deadline) {
				return false;
			}
			refusals->WaitForChange(std::min(look_again, deadline));
		}
		return true;
	}
};

//! The timeout_ms argument. NULL means no limit of its own, which callers pass on as 0.
int64_t CallTimeoutMs(const Value &timeout) {
	if (timeout.IsNull()) {
		return 0;
	}
	const auto timeout_ms = timeout.GetValue<int64_t>();
	if (timeout_ms <= 0) {
		throw InvalidInputException("timeout_ms must be > 0");
	}
	return timeout_ms;
}

//! The last three arguments are always response_format, timeout_ms and lane; the positional ones are
//! (url, body[, content_type[, headers]]) for POST and (url[, headers]) for GET.
template <bool IS_POST>
void FetchScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	auto &db = *context.db;
	const auto count = args.size();
	result.SetVectorType(VectorType::FLAT_VECTOR);

	vector<bool> skip(count, false);
	vector<OutboundRequest> requests(count);
	vector<lane_gate_t> lanes(count);
	const auto positional_count = args.ColumnCount() - 3;
	// A NULL in any POST argument skips the row. For GET only a NULL url does: NULL headers mean no extras.
	const idx_t required_count = IS_POST ? positional_count : 1;
	const idx_t headers_column = IS_POST ? 3 : 1;
	for (idx_t i = 0; i < count; i++) {
		for (idx_t col = 0; col < required_count && !skip[i]; col++) {
			skip[i] = args.data[col].GetValue(i).IsNull();
		}
		if (skip[i]) {
			continue;
		}
		auto &request = requests[i];
		request.is_post = IS_POST;
		auto response_format = args.data[positional_count].GetValue(i);
		request.response_format = ParseResponseFormat(response_format.IsNull() ? "raw" : response_format.ToString());
		request.timeout_ms = CallTimeoutMs(args.data[positional_count + 1].GetValue(i));
		request.TakeLane(context, args.data[positional_count + 2].GetValue(i));
		lanes[i] = request.lane;
		request.url = args.data[0].GetValue(i).ToString();
		if (IS_POST) {
			request.body = args.data[1].GetValue(i).ToString();
			if (positional_count > 2) {
				request.content_type = args.data[2].GetValue(i).ToString();
			}
		}
		if (positional_count > headers_column) {
			request.headers = HeadersFromValue(args.data[headers_column].GetValue(i));
		}
		if (IS_POST) {
			request.TakeContentType(positional_count > 2);
		}
		ApplyResponseAccept(request.headers, request.response_format);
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
	const auto max_bytes = MaxResponseBytes(context);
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
	Value lane;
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
			if (request.lane && !QuackapiWaitForTurn(
			                        request.lane, deadline, [&]() { return context.IsInterrupted(); }, turn)) {
				state.receipt = NotSent(*request.lane);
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

//! Adds one scalar overload with the shared response_format and timeout_ms options.
void AddFetchOverload(ScalarFunctionSet &set, vector<LogicalType> arguments, scalar_function_t function) {
	ScalarFunction overload(set.name, std::move(arguments), QuackapiReceiptType(), std::move(function));
	// VOLATILE on every overload, deliberately. Without it DuckDB constant-folds
	// a call whose arguments are all literals — `FROM range(1000)` around a fetch
	// with a fixed URL executes ONE request and copies the answer 1000 times.
	// That is wrong for a function with side effects and it silently invalidates
	// any benchmark built on it.
	overload.SetVolatile();
	overload.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	overload.GetSignature().AddKeywordOnly("response_format", LogicalType::VARCHAR, Value("raw"));
	overload.GetSignature().AddKeywordOnly("timeout_ms", LogicalType::BIGINT, Value(LogicalType::BIGINT));
	overload.GetSignature().AddKeywordOnly("lane", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	set.AddFunction(overload);
}

template <bool IS_POST>
unique_ptr<FunctionData> FetchTableBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                        vector<Identifier> &names) {
	for (auto &argument : input.inputs) {
		if (argument.IsNull()) {
			throw InvalidInputException(IS_POST ? "quackapi_post table arguments must be non-NULL"
			                                    : "quackapi_get table argument must be non-NULL");
		}
	}
	auto option = [&](const char *name) -> Value {
		auto entry = input.named_parameters.find(name);
		return entry == input.named_parameters.end() ? Value() : entry->second;
	};
	auto bind = make_uniq<FetchTableBindData>();
	auto &request = bind->request;
	request.is_post = IS_POST;
	request.url = input.inputs[0].GetValue<string>();
	if (IS_POST) {
		request.body = input.inputs[1].GetValue<string>();
		const Value content_type = option("content_type");
		if (!content_type.IsNull()) {
			request.content_type = content_type.GetValue<string>();
		}
	}
	const Value headers = option("headers");
	if (!headers.IsNull()) {
		request.headers = HeadersFromValue(headers);
	}
	if (IS_POST) {
		request.TakeContentType(!option("content_type").IsNull());
	}
	const Value response_format = option("response_format");
	if (!response_format.IsNull()) {
		request.response_format = ParseResponseFormat(response_format.GetValue<string>());
	}
	ApplyResponseAccept(request.headers, request.response_format);
	request.timeout_ms = CallTimeoutMs(option("timeout_ms"));
	bind->lane = option("lane");
	ReceiptColumns(types, names);
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> FetchTableInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<FetchTableBindData>();
	auto state = make_uniq<FetchTableGlobalState>();
	state->request = bind.request;
	state->request.TakeLane(context, bind.lane);
	return std::move(state);
}

//! Adds the options both table forms take.
void AddFetchOptions(TableFunction &function, const LogicalType &header_type) {
	AddNamedParameter(function, "headers", header_type);
	AddNamedParameter(function, "response_format", LogicalType::VARCHAR);
	AddNamedParameter(function, "timeout_ms", LogicalType::BIGINT);
	AddNamedParameter(function, "lane", LogicalType::VARCHAR);
}

} // namespace

void RegisterQuackapiHttpFetchFunctions(ExtensionLoader &loader) {
	const auto header_type = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);

	ScalarFunctionSet post_set("quackapi_post");
	AddFetchOverload(post_set, {LogicalType::VARCHAR, LogicalType::VARCHAR}, FetchScalar<true>);
	AddFetchOverload(post_set, {LogicalType::VARCHAR, LogicalType::JSON()}, FetchScalar<true>);
	AddFetchOverload(post_set, {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, FetchScalar<true>);
	AddFetchOverload(post_set, {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, header_type},
	                 FetchScalar<true>);
	RegisterFallible(loader, post_set);

	// GET parity with POST: same receipt, same knobs, no body parameter —
	// a GET with a body is refused by having no way to supply one.
	ScalarFunctionSet get_set("quackapi_get");
	AddFetchOverload(get_set, {LogicalType::VARCHAR}, FetchScalar<false>);
	AddFetchOverload(get_set, {LogicalType::VARCHAR, header_type}, FetchScalar<false>);
	RegisterFallible(loader, get_set);

	// Table forms yield the SQL pipeline while DuckDB's async pool performs the
	// request. Scalar overloads keep their existing receipt and row-alignment contract.
	TableFunction post_table("quackapi_post", {LogicalType::VARCHAR, LogicalType::VARCHAR}, AsyncReceiptExec,
	                         FetchTableBind<true>, FetchTableInit);
	AddFetchOptions(post_table, header_type);
	AddNamedParameter(post_table, "content_type", LogicalType::VARCHAR);
	QuackapiRegister(loader, post_table);

	TableFunction get_table("quackapi_get", {LogicalType::VARCHAR}, AsyncReceiptExec, FetchTableBind<false>,
	                        FetchTableInit);
	AddFetchOptions(get_table, header_type);
	QuackapiRegister(loader, get_table);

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
