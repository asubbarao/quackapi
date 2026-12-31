#include "quackapi_run.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/interrupt.hpp"

#include "quackapi_lane.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_process.hpp"
#include "quackapi_row_stream.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
// A library has no `environ` there.
#include <crt_externs.h>
#define environ (*_NSGetEnviron())
#else
extern char **environ;
#endif
#endif

namespace duckdb {

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char *PROGRAMS_SETTING = "quackapi_run_programs";
//! Lines that wait for the client before the program has to.
constexpr idx_t MAX_WAITING_BYTES = 1024 * 1024;

//===--------------------------------------------------------------------===//
// Which programs may run
//===--------------------------------------------------------------------===//

string FileName(const string &path) {
	return path.substr(path.rfind('/') + 1);
}

#ifndef _WIN32
bool IsProgram(const string &path) {
	struct stat info;
	return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && access(path.c_str(), X_OK) == 0;
}

//! The absolute path that a name stands for from now on, whatever PATH and the working directory are later.
string ResolveProgram(const string &name) {
	if (name.find('\0') != string::npos) {
		throw InvalidInputException("%s: a name must not hold a NUL byte", PROGRAMS_SETTING);
	}
	if (name.find('/') != string::npos) {
		if (name[0] != '/') {
			throw InvalidInputException("%s: write '%s' as an absolute path, or as a name without '/'",
			                            PROGRAMS_SETTING, name);
		}
		if (!IsProgram(name)) {
			throw InvalidInputException("%s: '%s' is not a program that this process may run", PROGRAMS_SETTING, name);
		}
		return name;
	}
	const auto path = std::getenv("PATH");
	for (auto &directory : StringUtil::Split(path ? path : "", ':')) {
		// An empty entry and '.' mean the working directory.
		if (!name.empty() && !directory.empty() && directory[0] == '/' && IsProgram(directory + "/" + name)) {
			return directory + "/" + name;
		}
	}
	throw InvalidInputException("%s: there is no program '%s' in PATH", PROGRAMS_SETTING, name);
}
#endif

struct ProgramsSetting : public ExtensionOptionInfo {
	void OnSet(ClientContext &context, SetScope, Value &value, bool) const override {
		int64_t timeout_ms = 0;
		int64_t max_bytes = 0;
		if (QuackapiGetServingBudget(context, timeout_ms, max_bytes)) {
			throw PermissionException("A request cannot change %s", PROGRAMS_SETTING);
		}
		if (value.IsNull()) {
			throw InvalidInputException("%s must not be NULL. RESET GLOBAL %s allows no programs", PROGRAMS_SETTING,
			                            PROGRAMS_SETTING);
		}
		auto &names = ListValue::GetChildren(value);
		if (names.empty()) {
			return;
		}
#ifdef _WIN32
		throw NotImplementedException("quackapi_run is not supported on Windows");
#else
		if (!Settings::Get<EnableExternalAccessSetting>(context)) {
			throw PermissionException("%s cannot allow programs while enable_external_access is false",
			                          PROGRAMS_SETTING);
		}
		vector<Value> paths;
		std::map<string, string> by_name;
		for (auto &name : names) {
			if (name.IsNull()) {
				throw InvalidInputException("%s: a name must not be NULL", PROGRAMS_SETTING);
			}
			auto path = ResolveProgram(StringValue::Get(name));
			auto &known = by_name[FileName(path)];
			if (known == path) {
				continue;
			}
			if (!known.empty()) {
				throw InvalidInputException("%s: '%s' and '%s' have the same name", PROGRAMS_SETTING, known, path);
			}
			known = path;
			paths.emplace_back(path);
		}
		value = Value::LIST(LogicalType::VARCHAR, std::move(paths));
#endif
	}
};

//! The path of the program that `name` stands for. Throws when the operator has not allowed it.
string AllowedProgram(ClientContext &context, const string &name) {
#ifdef _WIN32
	throw NotImplementedException("quackapi_run is not supported on Windows");
#endif
	if (!Settings::Get<EnableExternalAccessSetting>(context)) {
		throw PermissionException("quackapi_run is not allowed while enable_external_access is false");
	}
	Value programs;
	if (context.TryGetCurrentSetting(PROGRAMS_SETTING, programs) && !programs.IsNull()) {
		for (auto &program : ListValue::GetChildren(programs)) {
			auto &path = StringValue::Get(program);
			if (path == name || FileName(path) == name) {
				return path;
			}
		}
	}
	// The error can reach a client, so it names no path.
	const auto shown = QuackapiValidUtf8(FileName(name));
	throw PermissionException("quackapi_run may not start '%s'. Whoever operates this server can allow it: "
	                          "SET GLOBAL %s = ['%s']",
	                          shown, PROGRAMS_SETTING, StringUtil::Replace(shown, "'", "''"));
}

//===--------------------------------------------------------------------===//
// One call
//===--------------------------------------------------------------------===//

//! The server's own variables can hold secrets, so a program gets only what says where and in what language it runs.
bool IsPassedOn(const string &variable) {
	for (auto name : {"PATH", "HOME", "USER", "LOGNAME", "LANG", "LANGUAGE", "TZ", "TMPDIR"}) {
		if (variable == name) {
			return true;
		}
	}
	return StringUtil::StartsWith(variable, "LC_");
}

//! Variables that make any program, or any script, run code from elsewhere. With them, the list of programs would mean
//! nothing to whoever can write files.
bool LoadsCode(const string &variable) {
	return StringUtil::StartsWith(variable, "LD_") || StringUtil::StartsWith(variable, "DYLD_") ||
	       variable == "GCONV_PATH" || variable == "BASH_ENV" || variable == "PATH";
}

struct RunCall {
	QuackapiProgram program;
	//! Why it cannot be started, for values that may come from a client.
	string problem;
	//! 0: none of its own.
	int64_t timeout_ms = 0;
	//! Where it takes a turn before it starts, if anywhere.
	std::shared_ptr<QuackapiLaneGate> lane;

	void Read(ClientContext &context, const Value &args, const Value &input, const Value &timeout,
	          const Value &directory, const Value &environment, const Value &lane_name) {
		lane = QuackapiUseLane(context, lane_name).turn;
		auto &children = ListValue::GetChildren(args);
		if (children.empty() || children[0].IsNull()) {
			throw InvalidInputException("quackapi_run needs the name of a program as its first argument");
		}
		program.path = AllowedProgram(context, StringValue::Get(children[0]));
		for (idx_t i = 0; i < children.size(); i++) {
			if (children[i].IsNull()) {
				problem = "could not start: args[" + std::to_string(i + 1) + "] is NULL";
				return;
			}
			program.args.push_back(StringValue::Get(children[i]));
			// The program would see the text end there.
			if (program.args.back().find('\0') != string::npos) {
				problem = "could not start: args[" + std::to_string(i + 1) + "] has a NUL byte";
				return;
			}
		}
		if (!input.IsNull()) {
			if (input.type().id() != LogicalTypeId::VARCHAR && input.type().id() != LogicalTypeId::BLOB) {
				throw InvalidInputException("stdin must be VARCHAR or BLOB, not %s", input.type().ToString());
			}
			program.input = StringValue::Get(input);
		}
		if (!timeout.IsNull()) {
			timeout_ms = timeout.GetValue<int64_t>();
			if (timeout_ms <= 0) {
				throw InvalidInputException("timeout_ms must be > 0");
			}
		}
		if (!directory.IsNull()) {
			program.directory = StringValue::Get(directory);
			if (program.directory.empty() || program.directory.find('\0') != string::npos) {
				problem = "could not start: cwd is empty or has a NUL byte";
				return;
			}
		}
		ReadEnvironment(environment);
	}

private:
	void ReadEnvironment(const Value &given) {
		std::map<string, string> variables;
#ifndef _WIN32
		for (auto entry = environ; entry && *entry; entry++) {
			const string text(*entry);
			const auto equals = text.find('=');
			if (equals != string::npos && IsPassedOn(text.substr(0, equals))) {
				variables[text.substr(0, equals)] = text.substr(equals + 1);
			}
		}
#endif
		if (!given.IsNull()) {
			for (auto &entry : MapValue::GetChildren(given)) {
				auto &pair = StructValue::GetChildren(entry);
				const auto name = StringValue::Get(pair[0]);
				if (name.empty() || name.find('=') != string::npos || name.find('\0') != string::npos) {
					throw InvalidInputException("env: a name must not be empty or hold '=' or a NUL byte");
				}
				if (LoadsCode(name)) {
					throw PermissionException("env cannot set %s, which decides what code a program runs. Set it for "
					                          "the server, or in a script that quackapi_run starts",
					                          name);
				}
				if (pair[1].IsNull()) {
					variables.erase(name);
					continue;
				}
				variables[name] = StringValue::Get(pair[1]);
				if (variables[name].find('\0') != string::npos) {
					problem = "could not start: env has a NUL byte";
				}
			}
		}
		for (auto &variable : variables) {
			program.environment.push_back(variable.first + "=" + variable.second);
		}
	}
};

idx_t MaxOutputBytes(ClientContext &context) {
	int64_t timeout_ms = 0;
	int64_t max_bytes = 0;
	Value setting;
	if (!QuackapiGetServingBudget(context, timeout_ms, max_bytes)) {
		context.TryGetCurrentSetting("quackapi_max_response_bytes", setting);
		max_bytes = setting.GetValue<int64_t>();
	}
	if (max_bytes <= 0) {
		throw InvalidInputException("quackapi_max_response_bytes must be > 0");
	}
	return NumericCast<idx_t>(max_bytes);
}

//! Why a program was ended before it was done.
enum class RunEnd : uint8_t { NONE, TIMEOUT, OUTPUT_TOO_LARGE, QUERY_ENDED };

//! Runs one call to its end. `output` returns false for more than it may hold. Throws nothing for what the program
//! does.
struct RunOutcome {
	RunEnd end = RunEnd::NONE;
	int exit_code = -1;
	string error;
	double duration_ms = 0;
};

RunOutcome RunProgram(ClientContext &context, const RunCall &call, Clock::time_point query_deadline,
                      const std::atomic<bool> *abandoned, const std::function<bool(bool, const char *, size_t)> &output,
                      const std::function<bool()> &has_room) {
	RunOutcome outcome;
	if (!call.problem.empty()) {
		outcome.error = call.problem;
		return outcome;
	}
	const auto query_ended = [&]() {
		return context.IsInterrupted() || Clock::now() >= query_deadline || (abandoned && *abandoned);
	};
	QuackapiLaneTurn turn;
	if (call.lane && !QuackapiWaitForTurn(call.lane, query_deadline, query_ended, turn)) {
		outcome.end = RunEnd::QUERY_ENDED;
		return outcome;
	}
	const auto started = Clock::now();
	auto deadline = Clock::time_point::max();
	if (call.timeout_ms > 0 && call.timeout_ms < std::chrono::milliseconds(std::chrono::hours(24 * 365)).count()) {
		deadline = started + std::chrono::milliseconds(call.timeout_ms);
	}
	QuackapiProcess process;
	outcome.error = process.Start(call.program);
	if (!outcome.error.empty()) {
		return outcome;
	}
	QuackapiProcess::Watch watch;
	watch.stop = [&]() {
		if (outcome.end == RunEnd::NONE) {
			if (query_ended()) {
				outcome.end = RunEnd::QUERY_ENDED;
			} else if (Clock::now() >= deadline) {
				outcome.end = RunEnd::TIMEOUT;
			}
		}
		return outcome.end != RunEnd::NONE;
	};
	watch.output = [&](bool is_stderr, const char *data, size_t size) {
		if (outcome.end == RunEnd::NONE && !output(is_stderr, data, size)) {
			outcome.end = RunEnd::OUTPUT_TOO_LARGE;
		}
	};
	watch.has_room = has_room;
	process.Run(call.program.input, watch);
	if (outcome.end == RunEnd::NONE) {
		outcome.exit_code = process.ExitCode();
		if (outcome.exit_code < 0) {
			outcome.error = "it ended, but its exit code is not known because this process ignores SIGCHLD";
		}
	} else if (outcome.end == RunEnd::TIMEOUT) {
		outcome.error = StringUtil::Format("timed out after %lld ms", static_cast<long long>(call.timeout_ms));
	}
	outcome.duration_ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
	return outcome;
}

LogicalType ReceiptType() {
	return LogicalType::STRUCT({{"exit_code", LogicalType::INTEGER},
	                            {"stdout", LogicalType::VARCHAR},
	                            {"stdout_blob", LogicalType::BLOB},
	                            {"stderr", LogicalType::VARCHAR},
	                            {"duration_ms", LogicalType::DOUBLE},
	                            {"error", LogicalType::VARCHAR}});
}

//! The receipt of quackapi_run, in the order of ReceiptType().
vector<Value> RunToReceipt(ClientContext &context, const RunCall &call, Clock::time_point query_deadline,
                           const std::atomic<bool> *abandoned, idx_t max_bytes) {
	string out;
	string err;
	auto outcome = RunProgram(
	    context, call, query_deadline, abandoned,
	    [&](bool is_stderr, const char *data, size_t size) {
		    if (out.size() + err.size() + size > max_bytes) {
			    return false;
		    }
		    (is_stderr ? err : out).append(data, size);
		    return true;
	    },
	    []() { return true; });
	if (outcome.end == RunEnd::QUERY_ENDED) {
		throw InterruptException();
	}
	if (outcome.end == RunEnd::OUTPUT_TOO_LARGE) {
		outcome.error = "output is larger than quackapi_max_response_bytes";
	}
	// Half of an output must not pass for all of it.
	const bool complete = outcome.end == RunEnd::NONE && outcome.exit_code >= 0;
	return {complete ? Value::INTEGER(outcome.exit_code) : Value(LogicalType::INTEGER),
	        complete && QuackapiIsValidUtf8(out) ? Value(out) : Value(LogicalType::VARCHAR),
	        complete ? Value::BLOB_RAW(out) : Value(LogicalType::BLOB),
	        Value(QuackapiValidUtf8(std::move(err))),
	        Value::DOUBLE(outcome.duration_ms),
	        QuackapiTextOrNull(outcome.error)};
}

//! One program after another. A handler has one row, and more at once would let one query start thousands.
void RunScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	const auto max_bytes = MaxOutputBytes(context);
	const auto deadline = QuackapiContextDeadline(context);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t i = 0; i < args.size(); i++) {
		context.BlockingInterruptCheck();
		const auto arguments = args.data[0].GetValue(i);
		if (arguments.IsNull()) {
			result.SetValue(i, Value(ReceiptType()));
			continue;
		}
		RunCall call;
		call.Read(context, arguments, args.data[1].GetValue(i), args.data[2].GetValue(i), args.data[3].GetValue(i),
		          args.data[4].GetValue(i), args.data[5].GetValue(i));
		result.SetValue(i, Value::STRUCT(ReceiptType(), RunToReceipt(context, call, deadline, nullptr, max_bytes)));
	}
}

//===--------------------------------------------------------------------===//
// Table functions
//===--------------------------------------------------------------------===//

struct RunBindData : public TableFunctionData {
	Value args;
	Value input;
	Value timeout;
	Value directory;
	Value environment;
	Value lane;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<RunBindData>(*this);
	}
	RunCall Call(ClientContext &context) const {
		RunCall call;
		call.Read(context, args, input, timeout, directory, environment, lane);
		return call;
	}
};

unique_ptr<RunBindData> ReadCall(TableFunctionBindInput &input) {
	auto bind = make_uniq<RunBindData>();
	bind->args = input.inputs[0];
	if (bind->args.IsNull()) {
		throw InvalidInputException("the arguments of quackapi_run must not be NULL");
	}
	auto option = [&](const char *name) {
		auto entry = input.named_parameters.find(name);
		return entry == input.named_parameters.end() ? Value() : entry->second;
	};
	bind->input = option("stdin");
	bind->timeout = option("timeout_ms");
	bind->directory = option("cwd");
	bind->environment = option("env");
	bind->lane = option("lane");
	return bind;
}

//! Runs a program on a thread of its own, because one that waits would take a DuckDB thread from all other queries.
//! The scan is parked until there is something to read.
class BackgroundRun : public GlobalTableFunctionState {
public:
	~BackgroundRun() override {
		D_ASSERT(!thread.joinable());
	}

	//! True when there are results or the program has ended. False when the scan has to return and will be called
	//! again.
	bool Ready(ClientContext &context, TableFunctionInput &input) {
		std::unique_lock<std::mutex> guard(mutex);
		if (!HasResults() && !ended) {
			if (input.interrupt_state && input.results_execution_mode == AsyncResultsExecutionMode::TASK_EXECUTOR) {
				waiting = make_uniq<InterruptState>(*input.interrupt_state);
				input.async_result = AsyncResultType::BLOCKED;
				return false;
			}
			changed.wait(guard, [&]() { return HasResults() || ended; });
		}
		guard.unlock();
		context.BlockingInterruptCheck();
		if (failure.HasError()) {
			failure.Throw();
		}
		return true;
	}

protected:
	template <class WORK>
	void Start(WORK work) {
		thread = std::thread([this, work]() {
			ErrorData error;
			try {
				work();
			} catch (std::exception &ex) {
				error = ErrorData(ex);
			}
			std::unique_lock<std::mutex> guard(mutex);
			failure = std::move(error);
			ended = true;
			Notify(guard);
		});
	}
	//! For destructors: what the thread uses belongs to the subclass.
	void Stop() {
		abandoned = true;
		if (thread.joinable()) {
			thread.join();
		}
	}
	//! Lets the scan go on. Lets go of the lock.
	void Notify(std::unique_lock<std::mutex> &guard) {
		auto scan = std::move(waiting);
		changed.notify_all();
		guard.unlock();
		if (scan) {
			scan->Callback();
		}
	}
	virtual bool HasResults() const {
		return false;
	}

	std::mutex mutex;
	std::atomic<bool> abandoned {false};

private:
	std::condition_variable changed;
	unique_ptr<InterruptState> waiting;
	bool ended = false;
	//! Set before `ended`, and not changed after.
	ErrorData failure;
	std::thread thread;
};

class ReceiptRun : public BackgroundRun {
public:
	ReceiptRun(ClientContext &context, RunCall call_p) : call(std::move(call_p)) {
		const auto max_bytes = MaxOutputBytes(context);
		const auto deadline = QuackapiContextDeadline(context);
		Start([this, &context, max_bytes, deadline]() {
			receipt = RunToReceipt(context, call, deadline, &abandoned, max_bytes);
		});
	}
	~ReceiptRun() override {
		Stop();
	}

	RunCall call;
	vector<Value> receipt;
	bool sent = false;
};

struct OutputLine {
	const char *stream;
	//! NULL only for the end of a program that ended by itself.
	Value text;
	Value exit_code = Value(LogicalType::INTEGER);
};

class LinesRun : public BackgroundRun {
public:
	LinesRun(ClientContext &context, RunCall call_p) : call(std::move(call_p)) {
		const auto max_bytes = MaxOutputBytes(context);
		// Not QuackapiContextDeadline(): a streamed answer has one for each piece, which interrupts the query.
		const auto deadline = QueryDeadline(context);
		Start([this, &context, max_bytes, deadline]() { Produce(context, max_bytes, deadline); });
	}
	~LinesRun() override {
		Stop();
	}

	//! The next lines, as many as fit into `output`. None when all have been sent.
	void Fill(DataChunk &output) {
		std::lock_guard<std::mutex> guard(mutex);
		idx_t row = 0;
		for (; row < STANDARD_VECTOR_SIZE && !lines.empty(); row++) {
			auto &line = lines.front();
			output.data[0].SetValue(row, Value::BIGINT(++sent));
			output.data[1].SetValue(row, Value(line.stream));
			output.data[2].SetValue(row, line.text);
			output.data[3].SetValue(row, line.exit_code);
			waiting_bytes -= Size(line);
			lines.pop_front();
		}
		output.SetChildCardinality(row);
	}

protected:
	bool HasResults() const override {
		return !lines.empty();
	}

private:
	//! What max_execution_time says, which nothing else enforces while the scan is parked.
	static Clock::time_point QueryDeadline(ClientContext &context) {
		using std::chrono::milliseconds;
		const auto last = std::chrono::duration_cast<milliseconds>(Clock::time_point::max().time_since_epoch()).count();
		if (!context.query_deadline.IsValid() || context.query_deadline.GetIndex() >= NumericCast<idx_t>(last)) {
			return Clock::time_point::max();
		}
		return Clock::time_point(milliseconds(NumericCast<int64_t>(context.query_deadline.GetIndex())));
	}

	//! A line without text takes memory too.
	static idx_t Size(const OutputLine &line) {
		return sizeof(OutputLine) + (line.text.IsNull() ? 0 : StringValue::Get(line.text).size());
	}

	void Add(vector<OutputLine> added) {
		if (added.empty()) {
			return;
		}
		std::unique_lock<std::mutex> guard(mutex);
		for (auto &line : added) {
			waiting_bytes += Size(line);
			lines.push_back(std::move(line));
		}
		Notify(guard);
	}

	static OutputLine Line(bool is_stderr, string text) {
		if (!text.empty() && text.back() == '\r') {
			text.pop_back();
		}
		return {is_stderr ? "stderr" : "stdout", Value(QuackapiValidUtf8(std::move(text)))};
	}

	void Produce(ClientContext &context, idx_t max_bytes, Clock::time_point deadline) {
		//! What came after the last line end of stdout and of stderr.
		string rest[2];
		auto outcome = RunProgram(
		    context, call, deadline, &abandoned,
		    [&](bool is_stderr, const char *data, size_t size) {
			    auto &text = rest[is_stderr];
			    vector<OutputLine> added;
			    const auto end = data + size;
			    while (data < end) {
				    const auto line_end = std::find(data, end, '\n');
				    if (text.size() + static_cast<size_t>(line_end - data) > max_bytes) {
					    return false;
				    }
				    text.append(data, line_end);
				    if (line_end == end) {
					    break;
				    }
				    added.push_back(Line(is_stderr, std::move(text)));
				    text.clear();
				    data = line_end + 1;
			    }
			    Add(std::move(added));
			    return true;
		    },
		    [&]() {
			    std::lock_guard<std::mutex> guard(mutex);
			    return waiting_bytes < MAX_WAITING_BYTES;
		    });
		if (outcome.end == RunEnd::QUERY_ENDED) {
			throw InterruptException();
		}
		if (outcome.end == RunEnd::OUTPUT_TOO_LARGE) {
			outcome.error = "a line is longer than quackapi_max_response_bytes";
		}
		vector<OutputLine> last;
		for (bool is_stderr : {false, true}) {
			if (!rest[is_stderr].empty() && outcome.end != RunEnd::OUTPUT_TOO_LARGE) {
				last.push_back(Line(is_stderr, std::move(rest[is_stderr])));
			}
		}
		last.push_back({"exit", QuackapiTextOrNull(outcome.error),
		                outcome.exit_code < 0 ? Value(LogicalType::INTEGER) : Value::INTEGER(outcome.exit_code)});
		Add(std::move(last));
	}

	RunCall call;
	std::deque<OutputLine> lines;
	idx_t waiting_bytes = 0;
	int64_t sent = 0;
};

template <class RUN>
unique_ptr<GlobalTableFunctionState> StartRun(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<RUN>(context, input.bind_data->Cast<RunBindData>().Call(context));
}

void AddOptions(TableFunction &function) {
	AddNamedParameter(function, "stdin", LogicalType::ANY);
	AddNamedParameter(function, "timeout_ms", LogicalType::BIGINT);
	AddNamedParameter(function, "cwd", LogicalType::VARCHAR);
	AddNamedParameter(function, "env", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	AddNamedParameter(function, "lane", LogicalType::VARCHAR);
}

} // namespace

void RegisterQuackapiRunFunctions(ExtensionLoader &loader) {
	const auto args_type = LogicalType::LIST(LogicalType::VARCHAR);

	ExtensionOption programs;
	programs.description = "Programs that quackapi_run and quackapi_run_lines may start: names, which are looked up in "
	                       "PATH once, now, or absolute paths. Empty (default): none";
	programs.type = args_type;
	programs.default_value = Value::LIST(LogicalType::VARCHAR, vector<Value>());
	programs.default_scope = SetScope::GLOBAL;
	programs.supports_session = false;
	programs.info = make_shared_ptr<ProgramsSetting>();
	DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption(PROGRAMS_SETTING, std::move(programs));

	ScalarFunction run("quackapi_run", {args_type}, ReceiptType(), RunScalar);
	run.SetVolatile();
	run.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	run.GetSignature().AddKeywordOnly("stdin", LogicalType::ANY, Value());
	run.GetSignature().AddKeywordOnly("timeout_ms", LogicalType::BIGINT, Value(LogicalType::BIGINT));
	run.GetSignature().AddKeywordOnly("cwd", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	const auto env_type = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);
	run.GetSignature().AddKeywordOnly("env", env_type, Value(env_type));
	run.GetSignature().AddKeywordOnly("lane", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	RegisterFallible(loader, run);

	TableFunction run_table(
	    "quackapi_run", {args_type},
	    [](ClientContext &context, TableFunctionInput &input, DataChunk &output) {
		    auto &state = input.global_state->Cast<ReceiptRun>();
		    if (state.sent || !state.Ready(context, input)) {
			    return;
		    }
		    for (idx_t i = 0; i < state.receipt.size(); i++) {
			    output.data[i].SetValue(0, state.receipt[i]);
		    }
		    output.SetChildCardinality(1);
		    state.sent = true;
	    },
	    [](ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
	       vector<Identifier> &names) -> unique_ptr<FunctionData> {
		    const auto receipt = ReceiptType();
		    for (auto &column : StructType::GetChildTypes(receipt)) {
			    names.push_back(column.first);
			    types.push_back(column.second);
		    }
		    return ReadCall(input);
	    },
	    StartRun<ReceiptRun>);
	AddOptions(run_table);
	QuackapiRegister(loader, run_table);

	TableFunction run_lines(
	    "quackapi_run_lines", {args_type},
	    [](ClientContext &context, TableFunctionInput &input, DataChunk &output) {
		    auto &state = input.global_state->Cast<LinesRun>();
		    if (state.Ready(context, input)) {
			    state.Fill(output);
		    }
	    },
	    [](ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
	       vector<Identifier> &names) -> unique_ptr<FunctionData> {
		    QuackapiSendRowsAtOnce(context);
		    names = {"line", "stream", "text", "exit_code"};
		    types = {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER};
		    return ReadCall(input);
	    },
	    StartRun<LinesRun>);
	AddOptions(run_lines);
	QuackapiRegister(loader, run_lines);
}

} // namespace duckdb
