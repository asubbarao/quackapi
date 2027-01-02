#define DUCKDB_EXTENSION_MAIN

#include "quackapi_extension.hpp"
#include "quackapi_answer.hpp"
#include "quackapi_arrow.hpp"
#include "quackapi_query_log.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_error_handler.hpp"
#include "quackapi_mount.hpp"
#include "quackapi_openapi_client.hpp"
#include "quackapi_password.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <mutex>
#include <thread>
#include <type_traits>

#include "duckdb/common/exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/main/profiler/gathered_metrics.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include <chrono>
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/logging/log_type.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/main/settings.hpp"

#include "quackapi_api_keys.hpp"
#include "quackapi_auth.hpp"
#include "quackapi_background_scan.hpp"
#include "quackapi_ddl.hpp"
#include "quackapi_dependencies.hpp"
#include "quackapi_recording.hpp"
#include "quackapi_from_x.hpp"
#include "quackapi_graphql.hpp"
#include "quackapi_http_fetch.hpp"
#include "quackapi_jobs.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_route_call.hpp"
#include "quackapi_run.hpp"
#include "quackapi_lane.hpp"
#include "quackapi_selfdispatch.hpp"
#include "quackapi_queue.hpp"
#include "quackapi_policy.hpp"
#include "quackapi_saved.hpp"
#include "quackapi_server.hpp"
#include "quackapi_shell_exit.hpp"
#include "quackapi_state.hpp"
#include "quackapi_stream.hpp"
#include "quackapi_login.hpp"
#include "quackapi_oauth.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_table_api.hpp"
#include "quackapi_trace.hpp"
#include "quackapi_untyped_parameters.hpp"
#include "quackapi_util.hpp"
#include "quackapi_webhook.hpp"

namespace duckdb {

// DuckDB CLI also sets ClientContext::interrupted on SIGINT — both are honored.
//! How many stop signals (SIGTERM, and SIGINT when we own the handler) came while a query was waiting for a server.
//! A count and not a flag, so that every waiting query sees each of them.
static std::atomic<uint64_t> quackapi_stop_signals {0};
//! The last stop signal was SIGTERM: the whole process is asked to end, not one query.
static std::atomic<bool> quackapi_signal_terminate {false};

//! Takes the stop signals while a query waits for a server, and gives them back after the last one: a program that
//! embeds DuckDB must still end when it is told to.
class QuackapiSignalScope {
public:
#ifdef _WIN32
	QuackapiSignalScope() : seen(quackapi_stop_signals) {
	}
#else
	QuackapiSignalScope() : seen(quackapi_stop_signals) {
		std::lock_guard<std::mutex> guard(Mutex());
		if (waiting++ == 0) {
			Take(SIGINT, previous_int);
			Take(SIGTERM, previous_term);
		}
	}
	~QuackapiSignalScope() {
		std::lock_guard<std::mutex> guard(Mutex());
		if (--waiting == 0) {
			GiveBack(SIGINT, previous_int);
			GiveBack(SIGTERM, previous_term);
		}
	}
	QuackapiSignalScope(const QuackapiSignalScope &) = delete;
	QuackapiSignalScope &operator=(const QuackapiSignalScope &) = delete;
#endif

	bool Signalled() const {
		return quackapi_stop_signals != seen;
	}

private:
	const uint64_t seen;

#ifndef _WIN32
	static std::mutex &Mutex() {
		static auto &mutex = *new std::mutex;
		return mutex;
	}
	static bool IsOurs(const struct sigaction &action) {
		return (action.sa_flags & SA_SIGINFO) && action.sa_sigaction == Handle;
	}
	//! With sigaction and not signal, which loses the flags of the previous handler. Python for one relies on them.
	static void Take(int sig, struct sigaction &previous) {
		struct sigaction current;
		sigaction(sig, nullptr, &current);
		if (IsOurs(current)) {
			// Someone else put it back after the last wait. `previous` is still what it was.
			return;
		}
		previous = current;
		struct sigaction ours = current;
		ours.sa_sigaction = Handle;
		ours.sa_flags = (current.sa_flags & (SA_ONSTACK | SA_RESTART)) | SA_SIGINFO;
		sigaction(sig, &ours, nullptr);
	}
	static void GiveBack(int sig, const struct sigaction &previous) {
		struct sigaction current;
		sigaction(sig, nullptr, &current);
		if (IsOurs(current)) {
			sigaction(sig, &previous, nullptr);
		}
		// Otherwise someone else took the signal in the meantime and keeps it.
	}
	static void Handle(int sig, siginfo_t *info, void *place) {
		quackapi_signal_terminate.store(sig == SIGTERM);
		quackapi_stop_signals++;
		// The previous handler may have been put in place during an earlier wait, and call this one.
		if (chaining.exchange(true)) {
			return;
		}
		const auto &previous = sig == SIGINT ? previous_int : previous_term;
		if (previous.sa_flags & SA_SIGINFO) {
			previous.sa_sigaction(sig, info, place);
		} else if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN) {
			previous.sa_handler(sig);
		} else if (previous.sa_handler == SIG_DFL && waiting == 0) {
			// Nothing waits for it here any more.
			std::signal(sig, SIG_DFL);
			raise(sig);
		}
		chaining = false;
	}

	static std::atomic<int> waiting;
	static std::atomic<bool> chaining;
	static struct sigaction previous_int;
	static struct sigaction previous_term;
#endif
};

#ifndef _WIN32
std::atomic<int> QuackapiSignalScope::waiting {0};
std::atomic<bool> QuackapiSignalScope::chaining {false};
struct sigaction QuackapiSignalScope::previous_int {};
struct sigaction QuackapiSignalScope::previous_term {};
#endif

bool QuackapiInsideRequest(ClientContext &context) {
	auto submission = context.registered_state->Get<QuackapiSqlSubmissionState>("quackapi.sql_submission");
	return context.registered_state->Get<QuackapiHttpRequestState>("quackapi.http_request") || QuackapiInRequest() ||
	       (submission && submission->id != DConstants::INVALID_INDEX);
}

//! Waits until a server that this query started is gone, or SIGINT/SIGTERM, or an interrupt of the query, which stop
//! it.
class QuackapiServerWait {
public:
	//! Before the server starts: from then on it can be stopped.
	QuackapiServerWait(ClientContext &context, int32_t port)
	    : port(port), inside_request(QuackapiInsideRequest(context)),
	      stopped_before(QuackapiState::Get(*context.db).CountStoppedServers()) {
	}

	void Wait(ClientContext &context) {
		auto &state = QuackapiState::Get(*context.db);
		auto &valid = ValidChecker::Get(*context.db);
		string broken;
		while (state.HasServerOnPort(port)) {
			if (valid.IsInvalidated()) {
				// For example after a full disk. DuckDB refuses every query until the file is opened again, so all that
				// a server still can do is make room for the next one.
				broken = valid.InvalidatedMessage();
				state.StopAllServers();
				break;
			}
			if (context.IsInterrupted() || signals.Signalled()) {
				const bool terminate = signals.Signalled() && quackapi_signal_terminate.load();
				if (port <= 0 || (terminate && !inside_request)) {
					state.StopAllServers();
				} else {
					state.StopServer(port);
				}
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		// The caller may end the process as soon as this query returns. A worker still inside a request would then run
		// in a database and shell that are being torn down. A request that serves cannot wait for the server it is
		// running on.
		state.WaitForStoppedServers(inside_request ? port : 0, inside_request ? stopped_before : 0);
		if (!broken.empty()) {
			throw IOException("quackapi stopped, because DuckDB has to open the database again: %s", broken);
		}
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
	}

	bool Signalled() const {
		return signals.Signalled();
	}

private:
	const QuackapiSignalScope signals;
	const int32_t port;
	const bool inside_request;
	//! A request may have stopped the server it runs on, and started another one on the same port.
	const idx_t stopped_before;
};

//! Waits for the servers of `block := true` when the query that started them has ended and its transaction is gone. An
//! open transaction would keep DuckDB from cleaning up after updates and from writing the log into the database file.
//! Not in QueryEnd(): what is thrown here becomes the error of the query, and there it would not.
class QuackapiWaitAfterCommit : public ClientContextState {
public:
	static constexpr const char *KEY = "quackapi.wait_after_commit";

	void Add(unique_ptr<QuackapiServerWait> wait) {
		std::lock_guard<std::mutex> guard(mutex);
		waits.push_back(std::move(wait));
	}
	void TransactionCommit(MetaTransaction &, ClientContext &context) override {
		for (auto &wait : Take()) {
			wait->Wait(context);
		}
	}
	//! Also when the client did not read the result to its end.
	void TransactionRollback(MetaTransaction &, ClientContext &context, optional_ptr<ErrorData> error) override {
		for (auto &wait : Take()) {
			// A query that failed for another reason leaves its server running and does not wait for it.
			if (!error || error->Type() == ExceptionType::INTERRUPT || wait->Signalled()) {
				wait->Wait(context);
			}
		}
	}

private:
	vector<unique_ptr<QuackapiServerWait>> Take() {
		vector<unique_ptr<QuackapiServerWait>> taken;
		std::lock_guard<std::mutex> guard(mutex);
		taken.swap(waits);
		return taken;
	}

	std::mutex mutex;
	vector<unique_ptr<QuackapiServerWait>> waits;
};

//! What a table function of this file does while the scan is parked.
class QuackapiBackgroundWait : public QuackapiBackgroundScan {
public:
	~QuackapiBackgroundWait() override {
		Stop();
	}
	//! False when the scan has to return and will be called again, with `work` done by then.
	template <class WORK>
	bool Do(ClientContext &context, TableFunctionInput &input, WORK work) {
		if (!started) {
			started = true;
			Start(std::move(work));
		}
		return Ready(context, input);
	}
	static unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
		return make_uniq<QuackapiBackgroundWait>();
	}

private:
	bool started = false;
};

//===--------------------------------------------------------------------===//
// quackapi_serve([port[, host]]) — start serving registered routes
//===--------------------------------------------------------------------===//

struct ServeBindData : public TableFunctionData {
	QuackapiServeOptions limits;
	string host = "127.0.0.1";
	int32_t port = 8000;
	string static_dir;
	//! Empty (default) = CORS off. Pass '*' or a comma-separated origin list.
	string cors_origins;
	//! Empty = not provided by operator. Named param wins over SET quackapi_memory_limit.
	string memory_limit;
	//! Batteries defaults — all correct-by-default for servers; overridable.
	string log_level = "info";
	string access_log = "true";
	bool enable_logging = false;
	bool health_routes = true;
	string threads;
	bool preserve_insertion_order = false;
	bool preserve_insertion_order_explicit = false;
	bool enable_http_metadata_cache = true;
	int32_t worker_threads = 0;
	int32_t keep_alive_max_count = static_cast<int32_t>(QUACKAPI_DEFAULT_KEEP_ALIVE_MAX);
	int32_t keep_alive_timeout_sec = static_cast<int32_t>(QUACKAPI_DEFAULT_KEEP_ALIVE_TIMEOUT_SEC);
	int32_t read_timeout_sec = static_cast<int32_t>(QUACKAPI_DEFAULT_IO_TIMEOUT_SEC);
	int32_t write_timeout_sec = static_cast<int32_t>(QUACKAPI_DEFAULT_IO_TIMEOUT_SEC);
	//! Response compression policy (auto|gzip|zstd|off). Default auto.
	string compression = "auto";
	//! Min body size in bytes before compression. Default 1024.
	idx_t compression_min_bytes = 1024;
	//! Outbound HTTP client preference: auto|curl|httplib (default auto).
	string http_client = "auto";
	//! When true, hold the query open after listen_url until stop / SIGINT / SIGTERM.
	//! Default false — serve still returns immediately (backward compatible).
	bool block = false;
	//! Register the definitions saved in the database file before listening.
	bool restore = false;
	//! With block=true in an explicit transaction: the second Exec waits.
	shared_ptr<QuackapiServerWait> wait;
	bool finished = false;
	int64_t request_ring = 10000;
};

static void ParseAccessLogString(const string &raw, bool &enabled, string &table) {
	auto value = StringUtil::Lower(raw);
	if (value == "true") {
		enabled = true;
		table.clear();
	} else if (value == "false") {
		enabled = false;
		table.clear();
	} else if (!raw.empty()) {
		enabled = true;
		table = raw;
	} else {
		throw InvalidInputException("quackapi_serve: access_log must be true, false, or a table name");
	}
}

static string AccessLogValueString(const Value &value) {
	if (value.IsNull()) {
		throw InvalidInputException("quackapi_serve: access_log must not be NULL");
	}
	if (value.type().id() == LogicalTypeId::VARCHAR) {
		return value.GetValue<string>();
	}
	return value.ToString();
}

//! Resolve a named option before its matching setting, keeping the option's native type.
template <class T>
static T BindOptionValue(ClientContext &context, TableFunctionBindInput &input, const string &name,
                         const string &setting_name, T fallback, bool empty_setting_is_default = false) {
	auto named = input.named_parameters.find(Identifier(name));
	if (named != input.named_parameters.end()) {
		if (named->second.IsNull()) {
			throw InvalidInputException("%s must not be NULL", name);
		}
		return named->second.GetValue<T>();
	}
	Value setting;
	if (!context.TryGetCurrentSetting(Identifier(setting_name), setting) || setting.IsNull()) {
		return fallback;
	}
	auto value = setting.GetValue<T>();
	if constexpr (std::is_same<T, string>::value) {
		if (empty_setting_is_default && value.empty()) {
			return fallback;
		}
	}
	return value;
}

//! Reads a named parameter into `target`, which keeps its value when the call does not name it. True when it does.
//! NULL is refused: DuckDB ends the session with an internal error when a NULL is read as a number or a BOOLEAN.
template <class T>
static bool ReadNamed(const TableFunctionBindInput &input, const char *name, T &target) {
	auto entry = input.named_parameters.find(name);
	if (entry == input.named_parameters.end()) {
		return false;
	}
	if (entry->second.IsNull()) {
		throw InvalidInputException("%s must not be NULL", name);
	}
	target = entry->second.GetValue<T>();
	return true;
}

//! The port a call names first.
static int32_t ReadPort(const TableFunctionBindInput &input, const char *function) {
	const auto port = input.inputs[0].IsNull() ? 0 : input.inputs[0].GetValue<int32_t>();
	if (port < 1 || port > 65535) {
		throw InvalidInputException("%s: port must be between 1 and 65535", function);
	}
	return port;
}

//! Options about origins, hosts, HTTPS and what answers give away. quackapi_request takes them too, for tests.
static void AddEdgeParameters(TableFunction &function) {
	for (auto name : {"cors_methods", "cors_headers", "cors_expose_headers", "trusted_hosts"}) {
		AddNamedParameter(function, name, LogicalType::VARCHAR);
	}
	for (auto name : {"cors_credentials", "https_redirect", "security_headers", "hide_errors", "strict_content_type"}) {
		AddNamedParameter(function, name, LogicalType::BOOLEAN);
	}
	AddNamedParameter(function, "cors_origins", LogicalType::VARCHAR);
	AddNamedParameter(function, "cors_max_age", LogicalType::BIGINT);
}

static void BindEdgeOptions(TableFunctionBindInput &input, const string &cors_origins, QuackapiEdgeOptions &edge) {
	ReadNamed(input, "cors_methods", edge.cors_methods);
	ReadNamed(input, "cors_headers", edge.cors_headers);
	ReadNamed(input, "cors_expose_headers", edge.cors_expose_headers);
	ReadNamed(input, "cors_credentials", edge.cors_credentials);
	ReadNamed(input, "cors_max_age", edge.cors_max_age_sec);
	ReadNamed(input, "trusted_hosts", edge.trusted_hosts);
	ReadNamed(input, "https_redirect", edge.https_redirect);
	ReadNamed(input, "security_headers", edge.security_headers);
	ReadNamed(input, "hide_errors", edge.hide_errors);
	ReadNamed(input, "strict_content_type", edge.strict_content_type);
	QuackapiCheckEdgeOptions(edge, cors_origins);
}

static void AddDocsParameters(TableFunction &function) {
	AddNamedParameter(function, "docs", LogicalType::BOOLEAN);
	for (auto name : {"api_title", "api_version", "api_description", "openapi", "docs_url", "redoc_url", "openapi_url",
	                  "docs_assets", "swagger_ui_parameters"}) {
		AddNamedParameter(function, name, LogicalType::VARCHAR);
	}
}

static void BindDocsOptions(TableFunctionBindInput &input, QuackapiServeOptions &options) {
	auto docs = input.named_parameters.find("docs");
	if (docs != input.named_parameters.end() && !docs->second.IsNull()) {
		options.docs = docs->second.GetValue<bool>();
	}
	auto &info = options.api_info;
	auto read = [&](const string &name, string &target) {
		auto entry = input.named_parameters.find(Identifier(name));
		if (entry != input.named_parameters.end() && !entry->second.IsNull()) {
			target = entry->second.GetValue<string>();
		}
	};
	read("api_title", info.title);
	read("api_version", info.version);
	read("api_description", info.description);
	read("openapi", info.openapi);
	read("swagger_ui_parameters", info.swagger_ui_parameters);
	for (auto json : {&info.openapi, &info.swagger_ui_parameters}) {
		if (!json->empty() && !QuackapiIsJsonObject(*json)) {
			throw InvalidInputException("%s must be a JSON object",
			                            json == &info.openapi ? "openapi" : "swagger_ui_parameters");
		}
	}
	read("docs_assets", info.docs_assets);
	StringUtil::RTrim(info.docs_assets, "/");
	read("docs_url", info.docs_url);
	read("redoc_url", info.redoc_url);
	read("openapi_url", info.openapi_url);
	for (auto url : {&info.docs_url, &info.redoc_url, &info.openapi_url}) {
		if (url->empty()) {
			continue;
		}
		if ((*url)[0] != '/' || url->size() < 2 || url->back() == '/') {
			throw InvalidInputException(
			    "docs_url, redoc_url and openapi_url are paths such as '/docs', or '' for none");
		}
	}
	if (info.openapi_url.empty()) {
		// Both pages read the document.
		info.docs_url.clear();
		info.redoc_url.clear();
	}
}

static void BindResourceLimits(ClientContext &context, TableFunctionBindInput &input, QuackapiServeOptions &opts) {
	auto read = [&](const string &name, int64_t fallback, int64_t maximum) {
		int64_t value = BindOptionValue<int64_t>(context, input, name, "quackapi_" + name, fallback);
		if (value <= 0 || value > maximum) {
			throw InvalidInputException("%s must be between 1 and %lld", name, maximum);
		}
		return value;
	};
	opts.query_timeout_ms = read("query_timeout_ms", 30000, 86400000);
	opts.max_response_bytes = read("max_response_bytes", 16 * 1024 * 1024, 1024LL * 1024 * 1024);
	opts.max_request_bytes =
	    read("max_request_bytes", static_cast<int64_t>(QUACKAPI_PAYLOAD_MAX_LENGTH), QUACKAPI_MAX_PAYLOAD_MAX_LENGTH);
	opts.max_pending_requests =
	    static_cast<int32_t>(read("max_pending_requests", QUACKAPI_DEFAULT_MAX_PENDING_REQUESTS, 100000));
	opts.max_streams = static_cast<int32_t>(read("max_streams", 1000, 100000));
	opts.max_queued_jobs = static_cast<int32_t>(read("max_queued_jobs", 10000, 10000000));
	opts.job_workers = BindOptionValue<int32_t>(context, input, "job_workers", "quackapi_job_workers", 2);
	if (opts.job_workers < 0 || opts.job_workers > 64) {
		throw InvalidInputException("job_workers must be between 0 and 64");
	}
	opts.slow_request_ms = read("slow_request_ms", 1000, 86400000);
	auto error_format = StringUtil::Lower(
	    BindOptionValue<string>(context, input, "error_format", "quackapi_error_format", "detail", true));
	if (error_format != "detail" && error_format != "problem") {
		throw InvalidInputException("error_format must be 'detail' or 'problem'");
	}
	opts.api_info.problem_errors = error_format == "problem";
}

static void BindAccessLogPrivacy(ClientContext &context, TableFunctionBindInput &input, QuackapiServeOptions &opts) {
	opts.log_headers = BindOptionValue<string>(context, input, "log_headers", "quackapi_log_headers", opts.log_headers);
	opts.log_query = BindOptionValue<bool>(context, input, "log_query", "quackapi_log_query", opts.log_query);
}

//! Named parameters only: the headers can hold a collector's credentials, and anyone can read a setting.
static void BindTraceOptions(TableFunctionBindInput &input, QuackapiTraceOptions &trace) {
	for (auto &parameter : input.named_parameters) {
		auto name = StringUtil::Lower(parameter.first.GetIdentifierName());
		auto &value = parameter.second;
		if (name != "otlp_endpoint" && name != "otlp_headers" && name != "trace_sample" && name != "service_name" &&
		    name != "service_version") {
			continue;
		}
		if (value.IsNull()) {
			throw InvalidInputException("quackapi_serve: %s must not be NULL", name);
		}
		if (name == "otlp_endpoint") {
			trace.endpoint = QuackapiTraceUrl(value.GetValue<string>());
		} else if (name == "otlp_headers") {
			for (auto &entry : MapValue::GetChildren(value)) {
				auto &pair = StructValue::GetChildren(entry);
				if (pair[1].IsNull()) {
					throw InvalidInputException("quackapi_serve: otlp_headers has a NULL value");
				}
				trace.headers[pair[0].GetValue<string>()] = pair[1].GetValue<string>();
			}
		} else if (name == "trace_sample") {
			trace.sample_rate = value.GetValue<double>();
			if (!(trace.sample_rate >= 0 && trace.sample_rate <= 1)) {
				throw InvalidInputException("quackapi_serve: trace_sample must be between 0 and 1");
			}
		} else if (name == "service_version") {
			trace.service_version = value.GetValue<string>();
		} else {
			trace.service_name = value.GetValue<string>();
		}
	}
	if (trace.endpoint.empty() && !trace.headers.empty()) {
		throw InvalidInputException("quackapi_serve: otlp_headers needs an otlp_endpoint");
	}
}

static unique_ptr<FunctionData> ServeBind(ClientContext &context, TableFunctionBindInput &input,
                                          vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind_data = make_uniq<ServeBindData>();
	BindResourceLimits(context, input, bind_data->limits);
	BindAccessLogPrivacy(context, input, bind_data->limits);
	if (!input.inputs.empty()) {
		bind_data->port = ReadPort(input, "quackapi_serve");
	}
	ReadNamed(input, "host", bind_data->host);
	ReadNamed(input, "static_dir", bind_data->static_dir);
	bind_data->cors_origins = BindOptionValue<string>(context, input, "cors_origins", "quackapi_cors_origins", "");
	BindEdgeOptions(input, bind_data->cors_origins, bind_data->limits.edge);
	// memory_limit named param wins; else fall back to SET quackapi_memory_limit.
	// Empty means "not provided" — ApplyQuackapiServerDefaults leaves memory_limit alone.
	bind_data->memory_limit = BindOptionValue<string>(context, input, "memory_limit", "quackapi_memory_limit", "");
	// log_level named param wins; else SET quackapi_log_level.
	bind_data->log_level = BindOptionValue<string>(context, input, "log_level", "quackapi_log_level", "info", true);
	// request_ring named param wins; else SET quackapi_request_ring.
	bind_data->request_ring = BindOptionValue<int64_t>(context, input, "request_ring", "quackapi_request_ring", 10000);
	// The ring is allocated up front at serve time, so bound it to keep a typo from exhausting memory.
	if (bind_data->request_ring < 0 || bind_data->request_ring > 1000000) {
		throw InvalidInputException("quackapi_serve: request_ring must be between 0 and 1000000");
	}
	BindTraceOptions(input, bind_data->limits.trace);
	ReadNamed(input, "server_timing", bind_data->limits.server_timing);
	auto access_entry = input.named_parameters.find("access_log");
	if (access_entry != input.named_parameters.end()) {
		bind_data->access_log = AccessLogValueString(access_entry->second);
		bool enabled;
		string table;
		ParseAccessLogString(bind_data->access_log, enabled, table);
	}
	bind_data->limits.enable_logging_explicit = ReadNamed(input, "enable_logging", bind_data->enable_logging);
	ReadNamed(input, "health_routes", bind_data->health_routes);
	auto threads_entry = input.named_parameters.find("threads");
	if (threads_entry != input.named_parameters.end()) {
		// Accept INTEGER or VARCHAR.
		bind_data->threads = threads_entry->second.type().id() == LogicalTypeId::VARCHAR
		                         ? threads_entry->second.GetValue<string>()
		                         : threads_entry->second.ToString();
	}
	bind_data->preserve_insertion_order_explicit =
	    ReadNamed(input, "preserve_insertion_order", bind_data->preserve_insertion_order);
	ReadNamed(input, "enable_http_metadata_cache", bind_data->enable_http_metadata_cache);
	ReadNamed(input, "worker_threads", bind_data->worker_threads);
	ReadNamed(input, "keep_alive_max_count", bind_data->keep_alive_max_count);
	ReadNamed(input, "keep_alive_timeout_sec", bind_data->keep_alive_timeout_sec);
	ReadNamed(input, "read_timeout_sec", bind_data->read_timeout_sec);
	ReadNamed(input, "write_timeout_sec", bind_data->write_timeout_sec);
	for (auto &setting : {std::make_pair("worker_threads", bind_data->worker_threads),
	                      std::make_pair("keep_alive_max_count", bind_data->keep_alive_max_count),
	                      std::make_pair("keep_alive_timeout_sec", bind_data->keep_alive_timeout_sec),
	                      std::make_pair("read_timeout_sec", bind_data->read_timeout_sec),
	                      std::make_pair("write_timeout_sec", bind_data->write_timeout_sec)}) {
		if (setting.second < 0) {
			throw InvalidInputException("quackapi_serve: %s must not be negative", setting.first);
		}
	}
	auto comp_entry = input.named_parameters.find("compression");
	if (comp_entry != input.named_parameters.end() && !comp_entry->second.IsNull() &&
	    comp_entry->second.type().id() == LogicalTypeId::BOOLEAN) {
		// Preserve the pre-enum boolean API: true means auto, false means off.
		bind_data->compression = comp_entry->second.GetValue<bool>() ? "auto" : "off";
	} else {
		bind_data->compression = BindOptionValue<string>(context, input, "compression", "quackapi_compression", "auto");
	}
	// Keep legacy options recognizable, but never silently change their backend.
	string legacy_pg_dsn;
	auto pg_dsn_entry = input.named_parameters.find("pg_dsn");
	if (pg_dsn_entry != input.named_parameters.end() && !pg_dsn_entry->second.IsNull()) {
		legacy_pg_dsn = pg_dsn_entry->second.GetValue<string>();
	} else {
		Value setting;
		if (context.TryGetCurrentSetting("quackapi_pg_dsn", setting) && !setting.IsNull())
			legacy_pg_dsn = setting.GetValue<string>();
	}
	if (!legacy_pg_dsn.empty())
		throw InvalidInputException(
		    "pg_dsn was removed; use DuckDB ATTACH ... (TYPE postgres) and reference the attached catalog");
	auto min_bytes =
	    BindOptionValue<int64_t>(context, input, "compression_min_bytes", "quackapi_compression_min_bytes", 1024);
	if (min_bytes < 0) {
		throw InvalidInputException("quackapi_serve: compression_min_bytes must be >= 0");
	}
	bind_data->compression_min_bytes = static_cast<idx_t>(min_bytes);
	bind_data->http_client =
	    BindOptionValue<string>(context, input, "http_client", "quackapi_http_client", "auto", true);
	ReadNamed(input, "cancel_on_disconnect", bind_data->limits.cancel_on_disconnect);
	ReadNamed(input, "reuse_port", bind_data->limits.reuse_port);
	auto proxies_entry = input.named_parameters.find("trusted_proxies");
	if (proxies_entry != input.named_parameters.end()) {
		bind_data->limits.trusted_proxies = ParseQuackapiTrustedProxies(proxies_entry->second);
	}
	auto drain_entry = input.named_parameters.find("drain_timeout_sec");
	if (drain_entry != input.named_parameters.end()) {
		if (drain_entry->second.IsNull() || drain_entry->second.GetValue<int32_t>() < 0) {
			throw InvalidInputException("quackapi_serve: drain_timeout_sec must be >= 0");
		}
		bind_data->limits.drain_timeout_sec = drain_entry->second.GetValue<int32_t>();
	}
	const std::pair<const char *, string *> admin_options[] = {{"admin_auth", &bind_data->limits.admin.auth},
	                                                           {"admin_claim", &bind_data->limits.admin.claim}};
	for (auto &option : admin_options) {
		auto entry = input.named_parameters.find(option.first);
		if (entry == input.named_parameters.end()) {
			continue;
		}
		*option.second = entry->second.IsNull() ? string() : entry->second.GetValue<string>();
		if (option.second->empty()) {
			throw InvalidInputException("quackapi_serve: %s must not be empty. Leave it out for no admin page",
			                            option.first);
		}
	}
	BindDocsOptions(input, bind_data->limits);
	ReadNamed(input, "handler_cache", bind_data->limits.handler_cache);
	ReadNamed(input, "block", bind_data->block);
	ReadNamed(input, "restore", bind_data->restore);
	auto reload = input.named_parameters.find("reload");
	if (reload != input.named_parameters.end()) {
		bind_data->limits.reload.files = QuackapiReadFileNames("quackapi_serve: reload", reload->second);
		if (bind_data->restore) {
			throw InvalidInputException("quackapi_serve: the definitions come from the file with reload, and from the "
			                            "database with restore. Choose one");
		}
	}
	// Last, so that a call refused above changes nothing. ServeExec would be too late: it runs on a worker this
	// resizes.
	if (!bind_data->threads.empty()) {
		ApplyQuackapiServeThreads(context, bind_data->threads);
	}
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("listen_url");
	return std::move(bind_data);
}

static void ServeExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<ServeBindData>();
	if (bind_data.finished) {
		return;
	}
	if (bind_data.wait) {
		auto &scan = data_p.global_state->Cast<QuackapiBackgroundWait>();
		auto wait = bind_data.wait;
		if (scan.Do(context, data_p, [&context, wait]() { wait->Wait(context); })) {
			bind_data.finished = true;
			bind_data.wait.reset();
			data_p.async_result = AsyncResultType::FINISHED;
		}
		return;
	}
	if (bind_data.restore) {
		for (auto &restored : QuackapiRestoreSaved(*context.db)) {
			if (!restored.problem.empty()) {
				fprintf(stderr, "quackapi: restored %s \"%s\", but %s\n", restored.kind.c_str(), restored.name.c_str(),
				        restored.problem.c_str());
			}
		}
	} else if (QuackapiHasUnusedSaved(*context.db)) {
		fprintf(stderr, "quackapi: this database file has saved definitions that are not in use. List them with "
		                "FROM quackapi_saved(), and serve them with quackapi_serve(restore := true)\n");
	}
	// Batteries-included serve options (all ON / server-optimal by default).
	QuackapiServeOptions opts = bind_data.limits;
	if (!opts.reload.files.empty()) {
		opts.reload.loaded = QuackapiLoadForServer(context, opts.reload.files);
	}
	CheckQuackapiAdminOptions(*context.db, opts.admin);
	opts.static_dir = bind_data.static_dir;
	opts.cors_origins = bind_data.cors_origins;
	opts.memory_limit = bind_data.memory_limit;
	opts.log_level = ParseQuackapiLogLevel(bind_data.log_level);
	opts.request_ring = bind_data.request_ring;
	ParseAccessLogString(bind_data.access_log, opts.access_log, opts.access_log_table);
	opts.enable_logging = bind_data.enable_logging;
	opts.health_routes = bind_data.health_routes;
	opts.threads = bind_data.threads;
	opts.preserve_insertion_order = bind_data.preserve_insertion_order;
	opts.preserve_insertion_order_explicit = bind_data.preserve_insertion_order_explicit;
	opts.enable_http_metadata_cache = bind_data.enable_http_metadata_cache;
	opts.worker_threads = bind_data.worker_threads;
	opts.keep_alive_max_count = bind_data.keep_alive_max_count;
	opts.keep_alive_timeout_sec = bind_data.keep_alive_timeout_sec;
	opts.read_timeout_sec = bind_data.read_timeout_sec;
	opts.write_timeout_sec = bind_data.write_timeout_sec;
	opts.http_client = bind_data.http_client;

	// Apply DuckDB SETs / logging / resource guards (overridable, never unsafe).
	// Outbound client: auto prefers curl_httpfs (loud fallback); curl requires it.
	ApplyQuackapiServerDefaults(context, opts);
	// Compose request_id source: community tsid if LOADable, else core uuidv7.
	ProbeQuackapiRequestIdSource(*context.db, opts);
	// Auto-register /health + /healthz into the route registry (listed by routes()).
	RegisterQuackapiHealthRoutes(*context.db, opts);

	// REST listener — justified by absence of a quack path-registration hook
	// (see /tmp/quackapi_onquack/ARCHITECTURE.md). Lifecycle mirrors
	// HttpQuackServer / QuackStorageExtensionInfo::CreateServer.
	{
		auto compression = StringUtil::Lower(bind_data.compression);
		StringUtil::Trim(compression);
		if (compression == "off" || compression == "false") {
			opts.compression = QuackapiCompressionMode::OFF;
		} else if (compression == "gzip") {
			opts.compression = QuackapiCompressionMode::GZIP;
		} else if (compression == "zstd") {
			opts.compression = QuackapiCompressionMode::ZSTD;
		} else if (compression == "auto" || compression == "true") {
			opts.compression = QuackapiCompressionMode::AUTO;
		} else {
			throw InvalidInputException("quackapi_serve: compression must be one of off, gzip, zstd, auto");
		}
	}
	opts.compression_min_bytes = bind_data.compression_min_bytes;
	auto &state = QuackapiState::Get(*context.db);
	// Before the hooks, whose stop half would otherwise undo what the running server needs.
	string serving_host;
	if (state.GetServerHost(bind_data.port, serving_host) && serving_host == bind_data.host) {
		throw InvalidInputException("quackapi already serving on %s:%d", bind_data.host, bind_data.port);
	}
	QuackapiStopWithShell(context);
	auto wait = bind_data.block ? make_uniq<QuackapiServerWait>(context, bind_data.port) : nullptr;
	QuackapiRunStartHooks(context, bind_data.host, bind_data.port);
	try {
		state.StartServer(*context.db, bind_data.host, bind_data.port, opts);
	} catch (...) {
		// What the start hooks set up is not needed after all.
		QuackapiRunStopHooks(*context.db, bind_data.host, bind_data.port);
		throw;
	}
	const auto listen_url = StringUtil::Format("http://%s:%d", bind_data.host, bind_data.port);
	if (opts.log_level >= QuackapiLogLevel::INFO) {
		fprintf(stderr, "quackapi: serving on %s (http_client %s; log_level := 'debug' lists every setting)\n",
		        listen_url.c_str(), opts.http_client_active.c_str());
	}
	output.SetValue(0, 0, Value(listen_url));
	output.SetChildCardinality(1);
	if (wait && !context.transaction.IsAutoCommit()) {
		// The transaction ends with the caller's COMMIT, and this query has to wait before that.
		bind_data.wait = std::move(wait);
		return;
	}
	bind_data.finished = true;
	if (wait) {
		context.registered_state->GetOrCreate<QuackapiWaitAfterCommit>(QuackapiWaitAfterCommit::KEY)
		    ->Add(std::move(wait));
	}
}

//===--------------------------------------------------------------------===//
// quackapi_stop([port]) — stop one server or all
//===--------------------------------------------------------------------===//

struct StopBindData : public TableFunctionData {
	bool wait = false;
	int32_t port = 0; // 0 = all
	bool wait_for_hooks = false;
	bool waiting = false;
	string message;
	bool finished = false;
};

static unique_ptr<FunctionData> StopBind(ClientContext &, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind_data = make_uniq<StopBindData>();
	auto wait = input.named_parameters.find("wait");
	if (wait != input.named_parameters.end()) {
		if (wait->second.IsNull())
			throw InvalidInputException("wait must be true or false");
		bind_data->wait = wait->second.GetValue<bool>();
	}
	if (bind_data->wait && !input.inputs.empty())
		throw InvalidInputException("Blocking shutdown drains all servers; omit port");
	if (!input.inputs.empty()) {
		if (input.inputs[0].IsNull()) {
			throw InvalidInputException("quackapi_stop: port must not be NULL. Leave it out to stop every server");
		}
		bind_data->port = input.inputs[0].GetValue<int32_t>();
	}
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("status");
	return std::move(bind_data);
}

static string StopServers(ClientContext &context, const StopBindData &bind_data, bool wait_for_hooks) {
	auto &state = QuackapiState::Get(*context.db);
	string message;
	if (bind_data.wait) {
		state.Shutdown();
		message = "Drained all quackapi servers and native SQL calls";
	} else if (bind_data.port == 0) {
		state.StopAllServers();
		message = "Stopped all quackapi servers";
	} else if (state.StopServer(bind_data.port)) {
		message = StringUtil::Format("Stopped quackapi server on port %d", bind_data.port);
	} else {
		message = StringUtil::Format("No quackapi server on port %d", bind_data.port);
	}
	// Connections that wait for a next request go back to their pools. A server that is still running takes new ones.
	state.KeptConnections().CloseAll(context);
	if (wait_for_hooks) {
		state.WaitForStoppedServers(bind_data.port);
	}
	return message;
}

static void StopExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<StopBindData>();
	if (bind_data.finished) {
		data_p.async_result = AsyncResultType::FINISHED;
		return;
	}
	if (!bind_data.waiting) {
		const bool inside_request = QuackapiInsideRequest(context);
		if (bind_data.wait && inside_request) {
			throw InvalidInputException("Blocking shutdown must run outside HTTP and self-dispatch");
		}
		// The caller may close the database next, and the stop hooks need it. A request cannot wait for its own server.
		auto hooks = QuackapiState::Get(*context.db).SnapshotHooks();
		bind_data.wait_for_hooks =
		    !inside_request &&
		    std::any_of(hooks.begin(), hooks.end(), [](const QuackapiHook &hook) { return hook.on_stop; });
		bind_data.waiting = bind_data.wait || bind_data.wait_for_hooks;
	}
	if (!bind_data.waiting) {
		bind_data.message = StopServers(context, bind_data, false);
	} else if (!data_p.global_state->Cast<QuackapiBackgroundWait>().Do(context, data_p, [&context, &bind_data]() {
		           bind_data.message = StopServers(context, bind_data, bind_data.wait_for_hooks);
	           })) {
		return;
	}
	output.SetValue(0, 0, Value(bind_data.message));
	output.SetChildCardinality(1);
	bind_data.finished = true;
	data_p.async_result = AsyncResultType::HAVE_MORE_OUTPUT;
}

//===--------------------------------------------------------------------===//
// quackapi_wait(port [, timeout_ms], host := …) — block until port accepts
// Replaces sleep/lsof/curl readiness loops. Returns one row: ready, listen_url.
//===--------------------------------------------------------------------===//

struct WaitBindData : public TableFunctionData {
	int32_t port = 0;
	//! Negative = wait forever (until accepting or interrupt).
	int64_t timeout_ms = -1;
	string host = "127.0.0.1";
	bool ready = false;
	bool finished = false;
};

static unique_ptr<FunctionData> WaitBind(ClientContext &, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.empty()) {
		throw InvalidInputException("quackapi_wait(port [, timeout_ms]) requires a port");
	}
	auto bind_data = make_uniq<WaitBindData>();
	bind_data->port = ReadPort(input, "quackapi_wait");
	if (input.inputs.size() >= 2 && !input.inputs[1].IsNull()) {
		bind_data->timeout_ms = input.inputs[1].GetValue<int64_t>();
	}
	auto host_entry = input.named_parameters.find("host");
	if (host_entry != input.named_parameters.end() && !host_entry->second.IsNull()) {
		bind_data->host = host_entry->second.GetValue<string>();
	}
	auto timeout_entry = input.named_parameters.find("timeout_ms");
	if (timeout_entry != input.named_parameters.end() && !timeout_entry->second.IsNull()) {
		bind_data->timeout_ms = timeout_entry->second.GetValue<int64_t>();
	}
	return_types.emplace_back(LogicalType::BOOLEAN);
	names.emplace_back("ready");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("listen_url");
	return std::move(bind_data);
}

static void WaitForPort(ClientContext &context, WaitBindData &bind_data) {
	const QuackapiSignalScope signals;
	// Prefer the in-process host when this DB already started the server.
	string registered_host;
	if (QuackapiState::Get(*context.db).GetServerHost(bind_data.port, registered_host) && !registered_host.empty()) {
		bind_data.host = registered_host;
	}
	const auto deadline = bind_data.timeout_ms < 0
	                          ? std::chrono::steady_clock::time_point::max()
	                          : std::chrono::steady_clock::now() + std::chrono::milliseconds(bind_data.timeout_ms);
	while (!signals.Signalled()) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		bind_data.ready = QuackapiPortIsAccepting(bind_data.host, bind_data.port);
		if (bind_data.ready || std::chrono::steady_clock::now() >= deadline) {
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(25));
	}
}

static void WaitExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<WaitBindData>();
	if (bind_data.finished) {
		data_p.async_result = AsyncResultType::FINISHED;
		return;
	}
	if (!data_p.global_state->Cast<QuackapiBackgroundWait>().Do(
	        context, data_p, [&context, &bind_data]() { WaitForPort(context, bind_data); })) {
		return;
	}
	output.SetValue(0, 0, Value::BOOLEAN(bind_data.ready));
	output.SetValue(
	    1, 0, bind_data.ready ? Value(StringUtil::Format("http://%s:%d", bind_data.host, bind_data.port)) : Value());
	output.SetChildCardinality(1);
	bind_data.finished = true;
	data_p.async_result = AsyncResultType::HAVE_MORE_OUTPUT;
}

//===--------------------------------------------------------------------===//
// quackapi_request(method, path [, body] [, headers := MAP]) — TestClient
// No TCP. Same handler path as serve. Community SQLLogic style.
//===--------------------------------------------------------------------===//

struct RequestBindData : public TableFunctionData {
	QuackapiServeOptions limits;
	string method;
	string path;
	string body;
	unordered_map<string, string> req_headers;
	//! Empty (default) keeps in-process requests quiet. Otherwise true, false, or a table name.
	string access_log;
	string log_level = "info";
	bool finished = false;
};

static unique_ptr<FunctionData> RequestBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() < 2 || input.inputs.size() > 3) {
		throw InvalidInputException(
		    "quackapi_request(method, path [, body] [, headers := MAP] [, pg_dsn := VARCHAR]) expects 2 or 3 "
		    "positional args");
	}
	auto bind_data = make_uniq<RequestBindData>();
	BindResourceLimits(context, input, bind_data->limits);
	BindAccessLogPrivacy(context, input, bind_data->limits);
	auto cors = input.named_parameters.find("cors_origins");
	if (cors != input.named_parameters.end() && !cors->second.IsNull()) {
		bind_data->limits.cors_origins = cors->second.GetValue<string>();
	}
	BindEdgeOptions(input, bind_data->limits.cors_origins, bind_data->limits.edge);
	BindDocsOptions(input, bind_data->limits);
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw InvalidInputException("quackapi_request: method and path must be non-NULL");
	}
	bind_data->method = input.inputs[0].ToString();
	bind_data->path = input.inputs[1].ToString();
	if (input.inputs.size() >= 3 && !input.inputs[2].IsNull()) {
		// Exact bytes for both VARCHAR and BLOB bodies (ToString would escape a BLOB).
		bind_data->body = StringValue::Get(input.inputs[2]);
	}
	auto header_it = input.named_parameters.find("headers");
	if (header_it != input.named_parameters.end() && !header_it->second.IsNull()) {
		// MAP is LIST of STRUCT{key, value}
		for (auto &child : MapValue::GetChildren(header_it->second)) {
			auto &kv = StructValue::GetChildren(child);
			if (kv.size() >= 2 && !kv[0].IsNull() && !kv[1].IsNull()) {
				bind_data->req_headers[kv[0].ToString()] = kv[1].ToString();
			}
		}
	}
	string legacy_pg_dsn;
	auto pg_dsn_it = input.named_parameters.find("pg_dsn");
	if (pg_dsn_it != input.named_parameters.end() && !pg_dsn_it->second.IsNull()) {
		legacy_pg_dsn = pg_dsn_it->second.GetValue<string>();
	} else {
		Value setting;
		if (context.TryGetCurrentSetting("quackapi_pg_dsn", setting) && !setting.IsNull())
			legacy_pg_dsn = setting.GetValue<string>();
	}
	if (!legacy_pg_dsn.empty())
		throw InvalidInputException(
		    "pg_dsn was removed; use DuckDB ATTACH ... (TYPE postgres) and reference the attached catalog");
	auto access_entry = input.named_parameters.find("access_log");
	if (access_entry != input.named_parameters.end()) {
		bind_data->access_log = AccessLogValueString(access_entry->second);
		bool enabled;
		string table;
		ParseAccessLogString(bind_data->access_log, enabled, table);
	}
	bind_data->log_level = BindOptionValue<string>(context, input, "log_level", "quackapi_log_level", "info", true);
	// body is BLOB so parquet/arrow (and any non-UTF8) round-trip without
	// "Invalid unicode" on Value(string). JSON/text clients: decode(body).
	return_types.emplace_back(LogicalType::INTEGER);
	return_types.emplace_back(LogicalType::BLOB);
	return_types.emplace_back(LogicalType::VARCHAR);
	return_types.emplace_back(LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	names.emplace_back("status");
	names.emplace_back("body");
	names.emplace_back("content_type");
	names.emplace_back("headers");
	return std::move(bind_data);
}

static void RequestExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<RequestBindData>();
	if (bind_data.finished) {
		return;
	}
	int status = 0;
	string body;
	string content_type;
	unordered_map<string, string> resp_headers;
	const auto nesting = QuackapiGetNesting(context);
	QuackapiServeOptions opts = bind_data.limits;
	opts.nesting = nesting.Inner();
	opts.log_level = ParseQuackapiLogLevel(bind_data.log_level);
	opts.access_log = false;
	if (!bind_data.access_log.empty()) {
		ParseAccessLogString(bind_data.access_log, opts.access_log, opts.access_log_table);
	}
	if (nesting.AtLimit()) {
		status = 508;
		content_type = "application/json";
		body = StringUtil::Format("{\"detail\":\"quackapi_request nested past quackapi_max_nesting_depth (%lld)\"}",
		                          nesting.max_depth);
	} else {
		QuackapiInProcessRequest(*context.db, bind_data.method, bind_data.path, bind_data.body, status, body,
		                         content_type, &bind_data.req_headers, &resp_headers, &opts);
	}
	output.SetValue(0, 0, Value::INTEGER(status));
	output.SetValue(1, 0, Value::BLOB(const_data_ptr_cast(body.data()), body.size()));
	output.SetValue(2, 0, Value(content_type));
	vector<Value> hk;
	vector<Value> hv;
	hk.reserve(resp_headers.size());
	hv.reserve(resp_headers.size());
	for (auto &kv : resp_headers) {
		hk.emplace_back(kv.first);
		hv.emplace_back(kv.second);
	}
	output.SetValue(3, 0, Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, hk, hv));
	output.SetChildCardinality(1);
	bind_data.finished = true;
}

//===--------------------------------------------------------------------===//
// quackapi_routes() — inspect the route registry
//===--------------------------------------------------------------------===//

struct ListedRoute {
	QuackapiRoute route;
	QuackapiHandlerPath handler;
};

static vector<ListedRoute> ListRoutes(ClientContext &context, const QuackapiListingCall &call) {
	// Working out how a handler runs plans it, so only do that for a query that looks.
	constexpr idx_t EXECUTION_PATH = 16;
	const bool describe = call.Reads(EXECUTION_PATH) || call.Reads(EXECUTION_PATH + 1);
	vector<ListedRoute> result;
	for (auto &route : QuackapiState::Get(*context.db).SnapshotRoutes()) {
		QuackapiHandlerPath handler;
		if (describe) {
			handler = QuackapiDescribeHandler(*context.db, route);
		}
		result.push_back({std::move(route), std::move(handler)});
	}
	return result;
}

static TableFunction RoutesFunction() {
	return QuackapiListing<ListedRoute, QuackapiListingCall>::Function(
	    "quackapi_routes", {},
	    {{"name", LogicalType::VARCHAR},
	     {"method", LogicalType::VARCHAR},
	     {"pattern", LogicalType::VARCHAR},
	     {"status", LogicalType::INTEGER},
	     {"handler", LogicalType::VARCHAR},
	     {"require_auth", LogicalType::VARCHAR},
	     {"group_name", LogicalType::VARCHAR},
	     {"tags", LogicalType::VARCHAR},
	     {"format", LogicalType::VARCHAR},
	     {"envelope", LogicalType::VARCHAR},
	     {"empty_status", LogicalType::INTEGER},
	     {"timeout_sec", LogicalType::INTEGER},
	     {"schedule", LogicalType::VARCHAR},
	     {"max_request_bytes", LogicalType::BIGINT},
	     {"mcp_tool", LogicalType::VARCHAR},
	     {"require_scope", LogicalType::VARCHAR},
	     {"execution_path", LogicalType::VARCHAR},
	     {"execution_path_reason", LogicalType::VARCHAR},
	     {"auth_optional", LogicalType::BOOLEAN}},
	    ListRoutes, [](const ListedRoute &entry) -> vector<Value> {
		    auto &route = entry.route;
		    auto path = QuackapiExecutionPathName(entry.handler.path);
		    return {Value(route.name),
		            Value(route.method),
		            Value(route.pattern),
		            Value::INTEGER(route.status),
		            Value(route.handler_sql),
		            Value(route.require_auth),
		            Value(route.group_name),
		            Value(route.docs.tags),
		            Value(route.response_format.empty() ? "json" : route.response_format),
		            Value(route.response_envelope.empty() ? "array" : route.response_envelope),
		            Value::INTEGER(route.empty_status),
		            Value::INTEGER(route.timeout_sec),
		            route.schedule.empty() ? Value() : Value(route.schedule),
		            route.max_request_bytes > 0 ? Value::BIGINT(route.max_request_bytes) : Value(),
		            route.mcp_description.empty() ? Value() : Value(route.mcp_description),
		            Value(route.require_scope),
		            path ? Value(path) : Value(),
		            Value(entry.handler.reason),
		            Value::BOOLEAN(route.auth_optional)};
	    });
}

//! Defined in quackapi_live_functions.cpp: servers, active requests, route stats, cancel.
void RegisterQuackapiLiveFunctions(ExtensionLoader &loader);
//! Defined in quackapi_telemetry_functions.cpp: finished requests, their spans, and where they are sent.
void RegisterQuackapiTelemetryFunctions(ExtensionLoader &loader);
//! Defined in quackapi_metrics.cpp: quackapi_metrics() and quackapi_metrics_text().
void RegisterQuackapiMetricsFunctions(ExtensionLoader &loader);

//===--------------------------------------------------------------------===//
// Load
//===--------------------------------------------------------------------===//

class QuackapiStatementMetrics : public ClientContextState {
public:
	void QueryBegin(ClientContext &context) override {
		asked_by = std::this_thread::get_id();
		LoggingContext logging_context(LogContextScope::CONNECTION);
		logging_context.connection_id = context.GetConnectionId();
		logging_context.transaction_id = context.transaction.ActiveTransaction().global_transaction_id;
		logging_context.query_id = context.transaction.GetActiveQuery();
		logger = LogManager::Get(context).CreateLogger(logging_context, true);
		if (!logger->ShouldLog(MetricsLogType::NAME, MetricsLogType::LEVEL)) {
			logger.reset();
			return;
		}
		sql = context.GetCurrentQuery();
		auto submission = context.registered_state->Get<QuackapiSqlSubmissionState>("quackapi.sql_submission");
		if (submission && submission->id == DConstants::INVALID_INDEX)
			submission.reset();
		submission_id = submission ? submission->id : DConstants::INVALID_INDEX;
		origin = submission ? submission->origin : string();
		parent_query_id = submission ? submission->parent_query_id : DConstants::INVALID_INDEX;
		parent_connection_id = submission ? submission->parent_connection_id : DConstants::INVALID_INDEX;
		started_at = Timestamp::GetCurrentTimestamp();
		started = std::chrono::steady_clock::now();
	}
	void QueryEnd(ClientContext &, optional_ptr<ErrorData> error) override {
		if (!logger)
			return;
		auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
		MetricTiming timing;
		timing.Add(0, started_at, Timestamp::GetCurrentTimestamp());
		logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
		                 MetricsLogType::ConstructLogMessage("statement.total_time", Value::DOUBLE(elapsed), &timing));
		logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
		                 MetricsLogType::ConstructLogMessage("statement.sql", Value(sql)));
		logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
		                 MetricsLogType::ConstructLogMessage("statement.success", Value::BOOLEAN(!error)));
		if (error)
			logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
			                 MetricsLogType::ConstructLogMessage(
			                     "statement.error", error ? Value(error->Message()) : Value(LogicalType::VARCHAR)));
		if (submission_id != DConstants::INVALID_INDEX) {
			logger->WriteLog(
			    MetricsLogType::NAME, MetricsLogType::LEVEL,
			    MetricsLogType::ConstructLogMessage("statement.submission_id", Value::UBIGINT(submission_id)));
			logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
			                 MetricsLogType::ConstructLogMessage("statement.origin", Value(origin)));
		}
		if (parent_query_id != DConstants::INVALID_INDEX) {
			logger->WriteLog(
			    MetricsLogType::NAME, MetricsLogType::LEVEL,
			    MetricsLogType::ConstructLogMessage("statement.parent_query_id", Value::UBIGINT(parent_query_id)));
			logger->WriteLog(MetricsLogType::NAME, MetricsLogType::LEVEL,
			                 MetricsLogType::ConstructLogMessage("statement.parent_connection_id",
			                                                     Value::UBIGINT(parent_connection_id)));
		}
		logger->Flush();
		logger.reset();
		sql.clear();
	}

	//! The thread that asked for the query that runs.
	std::atomic<std::thread::id> asked_by;

private:
	shared_ptr<Logger> logger;
	idx_t submission_id = DConstants::INVALID_INDEX;
	idx_t parent_query_id = DConstants::INVALID_INDEX;
	idx_t parent_connection_id = DConstants::INVALID_INDEX;
	string origin;
	string sql;
	timestamp_t started_at;
	std::chrono::steady_clock::time_point started;
};

bool QuackapiAskedForQuery(ClientContext &context) {
	auto state = context.registered_state->Get<QuackapiStatementMetrics>("quackapi.statement_metrics");
	return !state || state->asked_by.load() == std::this_thread::get_id();
}

class QuackapiQueryMetrics : public ExtensionCallback {
public:
	void OnConnectionOpened(ClientContext &context) override {
		context.registered_state->GetOrCreate<QuackapiStatementMetrics>("quackapi.statement_metrics");
		if (QuackapiReplayDatabase::Active()) {
			ClientData::Get(context).catalog_search_path = QuackapiReplayDatabase::SearchPath(context);
		}
	}
};

static void LoadInternal(ExtensionLoader &loader) {
	// SET quackapi_cors_origins = '*' | 'https://app.example,https://admin.example'
	// Default empty = CORS off. Serve-time cors_origins := '…' overrides this SET.
	auto &db = loader.GetDatabaseInstance();
	ExtensionCallbackManager::Get(db).Register(make_shared_ptr<QuackapiQueryMetrics>());
	for (auto &context : ConnectionManager::Get(db).GetConnectionList()) {
		context->registered_state->GetOrCreate<QuackapiStatementMetrics>("quackapi.statement_metrics");
	}
	auto &config = DBConfig::GetConfig(db);
	config.AddExtensionOption("quackapi_cors_origins",
	                          "CORS allowed origins for quackapi_serve (* or comma-separated list). "
	                          "Empty (default) disables CORS. Overridden by cors_origins named parameter.",
	                          LogicalType::VARCHAR, Value(""));
	// SET quackapi_memory_limit = '4GB' | '512MB' | …
	// Empty (default) = leave DuckDB memory_limit alone. Serve-time memory_limit := '…' wins.
	config.AddExtensionOption("quackapi_memory_limit",
	                          "Memory limit applied by quackapi_serve (e.g. '4GB', '512MB'). "
	                          "Empty (default): leave DuckDB memory_limit alone. "
	                          "Overridden by memory_limit named parameter.",
	                          LogicalType::VARCHAR, Value(""));
	// SET quackapi_log_level = 'info' | 'debug' | 'warn' | 'error' | 'silent'
	// Default info — informative access + DuckDB logs, not silent.
	config.AddExtensionOption("quackapi_log_level",
	                          "Log verbosity for quackapi_serve: silent|error|warn|info|debug. "
	                          "Default info. Overridden by log_level named parameter.",
	                          LogicalType::VARCHAR, Value("info"));
	config.AddExtensionOption("quackapi_slow_request_ms",
	                          "Requests at or above this duration are logged at warn level. "
	                          "Default 1000ms. Overridden by slow_request_ms named parameter.",
	                          LogicalType::BIGINT, Value::BIGINT(1000));
	config.AddExtensionOption("quackapi_request_ring",
	                          "Number of recent TCP requests retained by quackapi_requests(). "
	                          "Default 10000; zero disables the in-memory ring. Overridden by request_ring named "
	                          "parameter.",
	                          LogicalType::BIGINT, Value::BIGINT(10000));
	config.AddExtensionOption("quackapi_log_headers",
	                          "Comma-separated request-header allowlist for access-log maps; empty (default) "
	                          "avoids retaining headers. Overridden by log_headers named parameter.",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption("quackapi_log_query",
	                          "Preserve a redacted raw query string in access logs; default false. Overridden by "
	                          "log_query named parameter.",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false));
	// SET quackapi_compression = 'auto'|'gzip'|'zstd'|'off'.
	// Default auto. Legacy true/false values map to auto/off.
	config.AddExtensionOption("quackapi_compression",
	                          "Response compression mode on quackapi_serve: auto, gzip, zstd or off. "
	                          "Default auto (zstd preferred, then gzip). Overridden by "
	                          "compression named parameter.",
	                          LogicalType::VARCHAR, Value("auto"));
	// SET quackapi_compression_min_bytes = N — skip compression under this size.
	config.AddExtensionOption("quackapi_compression_min_bytes",
	                          "Minimum response body size (bytes) before compression. "
	                          "Default 1024. Overridden by compression_min_bytes named parameter.",
	                          LogicalType::BIGINT, Value::BIGINT(1024));
	// SET quackapi_http_client = 'auto' | 'curl' | 'httplib'
	// Default auto: INSTALL+LOAD curl_httpfs; fall back to httplib with loud reason.
	// curl: REQUIRE curl_httpfs — fail serve if INSTALL/LOAD fails (no silent fallback).
	// httplib: force stock client. Serve-time http_client := '…' wins.
	// Inbound server remains httplib regardless.
	config.AddExtensionOption("quackapi_http_client",
	                          "Outbound HTTP client for httpfs/route fetches: auto|curl|httplib. "
	                          "Default auto prefers curl_httpfs (pool, HTTP/2, async) and falls back "
	                          "to httplib with http_client_reason on /healthz when unavailable. "
	                          "curl fails serve if curl_httpfs cannot INSTALL/LOAD. Overridden by "
	                          "http_client named parameter. Does not change the inbound HTTP server.",
	                          LogicalType::VARCHAR, Value("auto"));
	// Retain the legacy setting solely to produce an explicit migration error.
	config.AddExtensionOption("quackapi_pg_dsn", "Removed; attach PostgreSQL through DuckDB's postgres extension",
	                          LogicalType::VARCHAR, Value(""));

	config.AddExtensionOption("quackapi_query_timeout_ms", "Maximum query execution time in milliseconds",
	                          LogicalType::BIGINT, Value::BIGINT(30000));
	config.AddExtensionOption("quackapi_http_timeout_ms", "Maximum time for one call to another server in milliseconds",
	                          LogicalType::BIGINT, Value::BIGINT(600000));
	config.AddExtensionOption("quackapi_max_response_bytes", "Maximum uncompressed response bytes", LogicalType::BIGINT,
	                          Value::BIGINT(16 * 1024 * 1024));
	config.AddExtensionOption(
	    "quackapi_error_format",
	    "Body of error answers: 'detail' for {\"detail\": ...} as FastAPI writes it, or 'problem' "
	    "for application/problem+json (RFC 9457). Overridden by error_format named parameter",
	    LogicalType::VARCHAR, Value("detail"));
	config.AddExtensionOption("quackapi_cache_max_bytes",
	                          "Memory for the answers of routes with a CACHE clause; the longest unused go first. "
	                          "0 turns the cache off",
	                          LogicalType::BIGINT, Value::BIGINT(QuackapiResponseCache::DEFAULT_MAX_BYTES));
	config.AddExtensionOption("quackapi_max_request_bytes", "Hard maximum HTTP request body bytes for quackapi_serve",
	                          LogicalType::BIGINT, Value::BIGINT(QUACKAPI_PAYLOAD_MAX_LENGTH));
	config.AddExtensionOption("quackapi_max_pending_requests", "Maximum open HTTP connections beyond one per worker",
	                          LogicalType::BIGINT, Value::BIGINT(QUACKAPI_DEFAULT_MAX_PENDING_REQUESTS));
	config.AddExtensionOption("quackapi_keep_database_sessions",
	                          "Let a handler that is one postgres_query, mysql_query or sqlite_query call use the "
	                          "connection or the open file of an earlier request as it is, without a reset in between",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("quackapi_max_streams", "Maximum open SSE streams, WebSockets and streamed answers",
	                          LogicalType::BIGINT, Value::BIGINT(1000));
	config.AddExtensionOption("quackapi_max_queued_jobs", "Maximum jobs waiting in the queue of an ASYNC route",
	                          LogicalType::BIGINT, Value::BIGINT(10000));
	config.AddExtensionOption("quackapi_job_workers",
	                          "Jobs of ASYNC routes that run at once (0: no background work in this server)",
	                          LogicalType::INTEGER, Value::INTEGER(2));
	config.AddExtensionOption(
	    "quackapi_selfdispatch_max_threads",
	    "quackapi_selfdispatch tasks admitted to DuckDB's native scheduler at once; past it, rows run "
	    "one at a time on the calling thread (0: always)",
	    LogicalType::BIGINT, Value::BIGINT(256));
	config.AddExtensionOption("quackapi_max_nesting_depth",
	                          "How many quackapi_selfdispatch and quackapi_request calls may nest inside one another; "
	                          "a deeper dispatch returns a 422 receipt and a deeper request a 508 response",
	                          LogicalType::BIGINT, Value::BIGINT(32));
	// quackapi_serve() / quackapi_serve(port) with batteries-included options.
	// All logging / health / server SETs ON by default; every knob overridable.
	// Also carries compression + compression_min_bytes + http_client.
	TableFunctionSet serve_set("quackapi_serve");
	TableFunction serve("quackapi_serve", {LogicalType::INTEGER}, ServeExec, ServeBind, QuackapiBackgroundWait::Init);
	AddNamedParameter(serve, "host", LogicalType::VARCHAR);
	AddNamedParameter(serve, "static_dir", LogicalType::VARCHAR);
	AddEdgeParameters(serve);
	AddNamedParameter(serve, "error_format", LogicalType::VARCHAR);
	AddNamedParameter(serve, "memory_limit", LogicalType::VARCHAR);
	AddNamedParameter(serve, "log_level", LogicalType::VARCHAR);
	AddNamedParameter(serve, "slow_request_ms", LogicalType::BIGINT);
	AddNamedParameter(serve, "request_ring", LogicalType::BIGINT);
	AddNamedParameter(serve, "log_headers", LogicalType::VARCHAR);
	AddNamedParameter(serve, "log_query", LogicalType::BOOLEAN);
	AddNamedParameter(serve, "access_log", LogicalType::ANY);
	AddNamedParameter(serve, "enable_logging", LogicalType::BOOLEAN);
	AddNamedParameter(serve, "health_routes", LogicalType::BOOLEAN);
	AddNamedParameter(serve, "threads", LogicalType::VARCHAR);
	AddNamedParameter(serve, "preserve_insertion_order", LogicalType::BOOLEAN);
	AddNamedParameter(serve, "enable_http_metadata_cache", LogicalType::BOOLEAN);
	AddNamedParameter(serve, "worker_threads", LogicalType::INTEGER);
	AddNamedParameter(serve, "keep_alive_max_count", LogicalType::INTEGER);
	AddNamedParameter(serve, "keep_alive_timeout_sec", LogicalType::INTEGER);
	AddNamedParameter(serve, "read_timeout_sec", LogicalType::INTEGER);
	AddNamedParameter(serve, "drain_timeout_sec", LogicalType::INTEGER);
	AddNamedParameter(serve, "write_timeout_sec", LogicalType::INTEGER);
	AddNamedParameter(serve, "compression", LogicalType::ANY);
	AddNamedParameter(serve, "compression_min_bytes", LogicalType::BIGINT);
	AddNamedParameter(serve, "http_client", LogicalType::VARCHAR);
	AddNamedParameter(serve, "pg_dsn", LogicalType::VARCHAR);
	AddNamedParameter(serve, "block", LogicalType::BOOLEAN);
	AddNamedParameter(serve, "restore", LogicalType::BOOLEAN);
	AddNamedParameter(serve, "reload", LogicalType::ANY);
	AddNamedParameter(serve, "reuse_port", LogicalType::BOOLEAN);
	AddNamedParameter(serve, "trusted_proxies", LogicalType::VARCHAR);
	AddNamedParameter(serve, "admin_auth", LogicalType::VARCHAR);
	AddNamedParameter(serve, "admin_claim", LogicalType::VARCHAR);
	AddNamedParameter(serve, "cancel_on_disconnect", LogicalType::BOOLEAN);
	AddNamedParameter(serve, "handler_cache", LogicalType::BOOLEAN);
	AddDocsParameters(serve);
	AddNamedParameter(serve, "query_timeout_ms", LogicalType::BIGINT);
	AddNamedParameter(serve, "max_response_bytes", LogicalType::BIGINT);
	AddNamedParameter(serve, "max_request_bytes", LogicalType::BIGINT);
	AddNamedParameter(serve, "max_pending_requests", LogicalType::BIGINT);
	AddNamedParameter(serve, "max_streams", LogicalType::BIGINT);
	AddNamedParameter(serve, "otlp_endpoint", LogicalType::VARCHAR);
	AddNamedParameter(serve, "otlp_headers", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	AddNamedParameter(serve, "trace_sample", LogicalType::DOUBLE);
	AddNamedParameter(serve, "service_name", LogicalType::VARCHAR);
	AddNamedParameter(serve, "service_version", LogicalType::VARCHAR);
	AddNamedParameter(serve, "server_timing", LogicalType::BOOLEAN);
	AddNamedParameter(serve, "job_workers", LogicalType::INTEGER);
	AddNamedParameter(serve, "max_queued_jobs", LogicalType::BIGINT);
	serve_set.AddFunction(serve);
	serve_set.AddFunction(WithoutPositionalArguments(serve));
	QuackapiRegister(loader, serve_set);

	// quackapi_stop() / quackapi_stop(port)
	TableFunctionSet stop_set("quackapi_stop");
	TableFunction stop("quackapi_stop", {LogicalType::INTEGER}, StopExec, StopBind, QuackapiBackgroundWait::Init);
	AddNamedParameter(stop, "wait", LogicalType::BOOLEAN);
	stop_set.AddFunction(stop);
	stop_set.AddFunction(WithoutPositionalArguments(stop));
	QuackapiRegister(loader, stop_set);

	// quackapi_wait(port) / quackapi_wait(port, timeout_ms) — readiness probe
	TableFunctionSet wait_set("quackapi_wait");
	TableFunction wait1("quackapi_wait", {LogicalType::INTEGER}, WaitExec, WaitBind, QuackapiBackgroundWait::Init);
	AddNamedParameter(wait1, "host", LogicalType::VARCHAR);
	AddNamedParameter(wait1, "timeout_ms", LogicalType::BIGINT);
	wait_set.AddFunction(wait1);
	wait_set.AddFunction(WithPositionalArguments(wait1, {LogicalType::INTEGER, LogicalType::BIGINT}));
	QuackapiRegister(loader, wait_set);

	// quackapi_request — SQLLogic TestClient (no TCP, no .sh).
	TableFunctionSet request_set("quackapi_request");
	TableFunction request2("quackapi_request", {LogicalType::VARCHAR, LogicalType::VARCHAR}, RequestExec, RequestBind);
	AddNamedParameter(request2, "headers", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	AddNamedParameter(request2, "access_log", LogicalType::ANY);
	AddEdgeParameters(request2);
	AddDocsParameters(request2);
	AddNamedParameter(request2, "log_level", LogicalType::VARCHAR);
	AddNamedParameter(request2, "slow_request_ms", LogicalType::BIGINT);
	AddNamedParameter(request2, "log_headers", LogicalType::VARCHAR);
	AddNamedParameter(request2, "log_query", LogicalType::BOOLEAN);
	AddNamedParameter(request2, "pg_dsn", LogicalType::VARCHAR);
	AddNamedParameter(request2, "query_timeout_ms", LogicalType::BIGINT);
	AddNamedParameter(request2, "max_response_bytes", LogicalType::BIGINT);
	AddNamedParameter(request2, "error_format", LogicalType::VARCHAR);
	request_set.AddFunction(request2);
	request_set.AddFunction(
	    WithPositionalArguments(request2, {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}));
	// Raw bytes for BODY BLOB routes, e.g. quackapi_request('PUT', path, (SELECT content FROM read_blob(f))).
	request_set.AddFunction(
	    WithPositionalArguments(request2, {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BLOB}));
	QuackapiRegister(loader, request_set);

	QuackapiRegister(loader, RoutesFunction());
	RegisterQuackapiLiveFunctions(loader);
	RegisterQuackapiCacheFunctions(loader);
	RegisterQuackapiTelemetryFunctions(loader);
	RegisterQuackapiMetricsFunctions(loader);
	RegisterQuackapiDependencyFunctions(loader);
	RegisterQuackapiReload(loader);
	RegisterQuackapiRecordingFunctions(loader);
	RegisterQuackapiReplayFunction(loader);
	QuackapiRegister(loader, GetQuackapiGroupsFunction());
	RegisterQuackapiErrorHandlerFunctions(loader);
	RegisterQuackapiMountFunctions(loader);
	QuackapiRegister(loader, GetQuackapiStaticsFunction());
	QuackapiRegister(loader, GetQuackapiHooksFunction());
	// Definitions kept in the database file: quackapi_save / _restore / _saved / _forget.
	RegisterQuackapiSavedFunctions(loader);

	// Auth inspection + API key management (secrets/hashes never exposed).
	QuackapiRegister(loader, GetQuackapiAuthsFunction());
	RegisterQuackapiApiKeyFunctions(loader);

	// Row-access + masking policy inspection (claims-keyed, not DB roles).
	QuackapiRegister(loader, GetQuackapiPoliciesFunction());

	// REST route auth verifier (independent of core quack RPC callbacks).
	RegisterQuackapiVerifyAuthFunction(loader);
	RegisterQuackapiLogin(loader);
	RegisterQuackapiOAuth(loader);
	RegisterQuackapiTenant(loader);
	RegisterQuackapiUntypedParameters(loader.GetDatabaseInstance());
	RegisterQuackapiPolicyGuard(loader);

	// CREATE STREAM + quackapi_streams() (SSE and WebSocket push).
	RegisterQuackapiStreamFunctions(loader);
	RegisterQuackapiBodyFunction(loader);
	RegisterQuackapiKeepFileFunction(loader);
	RegisterQuackapiNestingLimit(loader);

	// Outbound HTTP with a connection pool that survives ACROSS requests:
	// quackapi_post / quackapi_http_pool. See the header of
	// quackapi_http_fetch.hpp for why the un-pooled path costs ~27ms a call.
	RegisterQuackapiHttpFetchFunctions(loader);
	RegisterQuackapiRunFunctions(loader);
	RegisterQuackapiOpenApiClient(loader);
	RegisterQuackapiSelfdispatch(loader);

	// Durable broker-less job queue (CREATE QUEUE + enqueue/dequeue/ack/nack).
	// Backing store is the plain quackapi_jobs table; worker = compose cronjob.
	RegisterQuackapiQueueFunctions(loader);
	RegisterQuackapiLaneFunctions(loader);
	RegisterQuackapiWebhookFunctions(loader);
	RegisterQuackapiJobFunctions(loader);
	RegisterQuackapiQueueRunFunctions(loader);
	RegisterQuackapiRunRoute(loader);
	RegisterQuackapiErrorFunction(loader);
	RegisterQuackapiPasswordFunctions(loader);
	QuackapiRegister(loader, GetQuackapiMiddlewaresFunction());

	// quack_from_{fastapi,rails,express,gin}[+_models]: sitting_duck extractors
	// that turn a real web-app source tree into route/model IR rows.
	RegisterQuackapiFromXFunctions(loader);

	// Listings and settings of CREATE GRAPHQL ….
	RegisterQuackapiGraphql(loader);

	// CREATE ROUTE / GROUP / AUTH / QUEUE / POLICY / STREAM / API FOR TABLE /
	// GRAPHQL FOR TABLE / GRAPHQL ROUTE — all first-class nouns registered.
	ExtensionCallbackManager::Get(db).Register(RouteDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(GroupDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(ErrorHandlerDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(MountDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(StaticDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(HookDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(AuthDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(LoginDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(TableApiDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(QueueDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(LaneDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(WebhookDdlParserExtension());
	ExtensionCallbackManager::Get(db).Register(MiddlewareDdlParserExtension());
	// CREATE ROW ACCESS / MASKING POLICY + ALTER TABLE policy bind
	ExtensionCallbackManager::Get(db).Register(PolicyDdlParserExtension());
	// CREATE STREAM (SSE)
	ExtensionCallbackManager::Get(db).Register(StreamDdlParserExtension());
	// CREATE / DROP GRAPHQL FOR TABLE (+ DROP GRAPHQL ALL), GRAPHQL ROUTE, GRAPHQL RELATION
	ExtensionCallbackManager::Get(db).Register(GraphqlDdlParserExtension());
}

void QuackapiExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string QuackapiExtension::Name() {
	return "quackapi";
}

std::string QuackapiExtension::Version() const {
#ifdef EXT_VERSION_QUACKAPI
	return EXT_VERSION_QUACKAPI;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(quackapi, loader) {
	duckdb::LoadInternal(loader);
}
}
