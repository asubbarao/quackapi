#include "quackapi_http_fetch.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/interrupt.hpp"

#include "quackapi_http_retry.hpp"
#include "quackapi_lane.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_row_stream.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"

namespace duckdb {

namespace {

//! What the reading thread may be ahead of the query.
constexpr idx_t MAX_QUEUED_BYTES = 1024 * 1024;

//! A line, or one server-sent event. What is not there is NULL.
struct Piece {
	Value text = Value(LogicalType::VARCHAR);
	Value event = Value(LogicalType::VARCHAR);
	Value id = Value(LogicalType::VARCHAR);
	int status = 0;
	Value error = Value(LogicalType::VARCHAR);
	//! What it holds in memory, roughly. Empty lines and events with only a name count too.
	idx_t bytes = sizeof(Piece);
};

Value Text(string text) {
	return Value(QuackapiValidUtf8(std::move(text)));
}

//! Cuts the bytes of a 2xx answer into lines, and these into events when asked to.
class PieceReader {
public:
	PieceReader(bool events_p, idx_t max_bytes_p) : events(events_p), max_bytes(max_bytes_p) {
	}

	//! False when a line or an event is larger than the limit.
	bool Read(const char *data, size_t size, const std::function<void(Piece)> &found) {
		for (size_t i = 0; i < size; i++) {
			const char c = data[i];
			const bool second_half = c == '\n' && after_return;
			after_return = c == '\r';
			if (second_half) {
				continue;
			}
			if (c == '\n' || c == '\r') {
				EndLine(found);
			} else if (line.size() + event_data.size() >= max_bytes) {
				return false;
			} else {
				line += c;
			}
		}
		return true;
	}

	//! Text after the last line break is a line too. An event without its empty line is not an event.
	void End(const std::function<void(Piece)> &found) {
		if (!events && !line.empty()) {
			EndLine(found);
		}
	}

private:
	void EndLine(const std::function<void(Piece)> &found) {
		auto text = std::move(line);
		line.clear();
		if (first_line && StringUtil::StartsWith(text, "\xEF\xBB\xBF")) {
			text.erase(0, 3);
		}
		first_line = false;
		if (!events) {
			Piece piece;
			piece.bytes += text.size();
			piece.text = Text(std::move(text));
			found(std::move(piece));
			return;
		}
		// https://html.spec.whatwg.org/multipage/server-sent-events.html#event-stream-interpretation
		if (text.empty()) {
			if (has_data) {
				event_data.pop_back();
				event.bytes += event_data.size();
				event.text = Text(std::move(event_data));
				found(std::move(event));
			}
			event = Piece();
			event_data.clear();
			has_data = false;
			return;
		}
		const auto colon = text.find(':');
		const auto field = text.substr(0, colon);
		auto value = colon == string::npos ? string() : text.substr(colon + 1);
		if (!value.empty() && value[0] == ' ') {
			value.erase(0, 1);
		}
		if (field == "data") {
			event_data += value + "\n";
			has_data = true;
		} else if (field == "event" && !value.empty()) {
			event.bytes += value.size();
			event.event = Text(std::move(value));
		} else if (field == "id" && value.find('\0') == string::npos) {
			event.bytes += value.size();
			event.id = Text(std::move(value));
		}
	}

	const bool events;
	const idx_t max_bytes;
	string line;
	bool after_return = false;
	bool first_line = true;
	Piece event;
	string event_data;
	bool has_data = false;
};

struct StreamRequest : public QuackapiHttpRequest {
	Value timeout_ms;
	Value lane;
};

//! One call whose answer a thread of its own reads. A stream lasts as long as the other server wants, and DuckDB has
//! few threads: a query that waits here leaves them to others.
class Upstream {
public:
	Upstream(ClientContext &context, StreamRequest request_p, bool events_p)
	    : request(std::move(request_p)), lane(QuackapiUseLane(context, request.lane)), events(events_p),
	      idle_ms(QuackapiHttpTimeoutMs(context, request.timeout_ms)), max_bytes(QuackapiMaxResponseBytes(context)),
	      deadline(QuackapiContextDeadline(context)) {
		if (!StringUtil::StartsWith(StringUtil::Lower(request.url), "http://")) {
			throw InvalidInputException(
			    "%s reads http:// addresses only: DuckDB's HTTP client for https gives an answer when it is complete. "
			    "Put a proxy next to quackapi that takes http:// and passes it on over https",
			    request.caller);
		}
		thread = std::thread([this]() { Run(); });
		interrupted = make_uniq<QuackapiCancellationGuard>(context, [this]() { Wake(); });
	}

	~Upstream() {
		interrupted.reset();
		{
			std::unique_lock<std::mutex> guard(mutex);
			stopping = true;
			changed.notify_all();
			// More than once: a client that is stopped before it has a connection still makes one.
			while (!finished) {
				if (stop) {
					stop();
				}
				changed.wait_for(guard, std::chrono::milliseconds(10));
			}
		}
		thread.join();
	}

	//! Moves the pieces that have arrived into `output`. False when there are none and none will come.
	bool Take(DataChunk &output) {
		std::lock_guard<std::mutex> guard(mutex);
		idx_t row = 0;
		for (; row < STANDARD_VECTOR_SIZE && !pieces.empty(); row++) {
			auto &piece = pieces.front();
			idx_t column = 0;
			output.data[column++].SetValue(row, piece.text);
			if (events) {
				output.data[column++].SetValue(row, piece.event);
				output.data[column++].SetValue(row, piece.id);
			}
			output.data[column++].SetValue(row, Value::INTEGER(piece.status));
			output.data[column++].SetValue(row, piece.error);
			queued_bytes -= piece.bytes;
			pieces.pop_front();
		}
		output.SetChildCardinality(row);
		changed.notify_all();
		return row > 0 || !finished;
	}

	//! Has the waiter called back as soon as there is something to take. False when there is already.
	bool Park(const InterruptState &waiter_p) {
		std::lock_guard<std::mutex> guard(mutex);
		if (!pieces.empty() || finished) {
			return false;
		}
		waiter = waiter_p;
		parked = true;
		return true;
	}

	//! For a caller that cannot be called back. Returns after a moment in any case.
	void Wait() {
		std::unique_lock<std::mutex> guard(mutex);
		changed.wait_for(guard, std::chrono::milliseconds(20), [&]() { return !pieces.empty() || finished; });
	}

private:
	void Wake() {
		InterruptState waiting;
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (!parked) {
				return;
			}
			parked = false;
			waiting = std::move(waiter);
		}
		waiting.Callback();
	}

	void Add(Piece piece) {
		{
			std::unique_lock<std::mutex> guard(mutex);
			queued_bytes += piece.bytes;
			pieces.push_back(std::move(piece));
			changed.notify_all();
		}
		Wake();
	}

	void Run() {
		try {
			ReadAnswer();
		} catch (const std::exception &ex) {
			Piece piece;
			piece.error = Text(ErrorData(ex).RawMessage());
			Add(std::move(piece));
		}
		{
			std::lock_guard<std::mutex> guard(mutex);
			finished = true;
			changed.notify_all();
		}
		Wake();
	}

	void ReadAnswer() {
		const auto stopped = [&]() {
			return IsStopping();
		};
		QuackapiLaneTurn turn;
		if (lane.turn && !QuackapiWaitForTurn(lane.turn, deadline, stopped, turn)) {
			throw InvalidInputException("Not sent: lane \"%s\" had no free turn before the deadline",
			                            lane.turn->Limits().name);
		}
		QuackapiRetries tries(request, lane.lane, deadline);
		while (true) {
			int status = 0;
			string refusal;
			bool too_large = false;
			PieceReader reader(events, max_bytes);
			auto found = [&](Piece piece) {
				piece.status = status;
				Add(std::move(piece));
			};
			auto is_success = [&]() {
				return status >= 200 && status < 300;
			};
			QuackapiPlainExchange exchange;
			exchange.idle_ms = idle_ms;
			exchange.head = [&](int answered) {
				status = answered;
				return true;
			};
			exchange.body = [&](const char *data, size_t size) {
				if (is_success()) {
					too_large = !reader.Read(data, size, found);
				} else {
					too_large = size > max_bytes - refusal.size();
					refusal.append(data, too_large ? 0 : size);
				}
				return !too_large && WaitForRoom();
			};
			exchange.on_stoppable = [&](std::function<void()> stop_p) {
				std::lock_guard<std::mutex> guard(mutex);
				stop = std::move(stop_p);
			};
			auto result = QuackapiExchangePlain(request, exchange);
			if (IsStopping()) {
				return;
			}
			if (result.request_error.empty() && status == 0) {
				status = static_cast<int>(result.status); // an answer without a body
			}
			if (!is_success()) {
				result.status = static_cast<HTTPStatusCode>(status);
				if (tries.WaitForNext(result, stopped)) {
					continue;
				}
			}
			Piece last;
			if (too_large) {
				last.error = Value(string(is_success() ? events ? "an event" : "a line" : "the response body") +
				                   " exceeds quackapi_max_response_bytes");
			} else if (!result.request_error.empty()) {
				last.error = Text(result.request_error);
			} else if (is_success()) {
				reader.End(found);
				return;
			}
			if (!is_success() && status != 0) {
				last.text = Text(std::move(refusal));
			}
			found(std::move(last));
			return;
		}
	}

	//! False when nobody reads any more.
	bool WaitForRoom() {
		std::unique_lock<std::mutex> guard(mutex);
		changed.wait(guard, [&]() { return stopping || queued_bytes < MAX_QUEUED_BYTES; });
		return !stopping;
	}

	bool IsStopping() {
		std::lock_guard<std::mutex> guard(mutex);
		return stopping;
	}

	const StreamRequest request;
	const QuackapiLaneUse lane;
	const bool events;
	const int64_t idle_ms;
	const idx_t max_bytes;
	const std::chrono::steady_clock::time_point deadline;

	std::mutex mutex;
	std::condition_variable changed;
	std::deque<Piece> pieces;
	idx_t queued_bytes = 0;
	bool finished = false;
	bool stopping = false;
	std::function<void()> stop;
	bool parked = false;
	InterruptState waiter;
	unique_ptr<QuackapiCancellationGuard> interrupted;
	std::thread thread;
};

constexpr const char *ARGUMENTS[] = {"method", "url", "body", "headers"};
constexpr idx_t ARGUMENT_COUNT = 4;

const vector<pair<const char *, LogicalType>> &StreamOptions() {
	static const vector<pair<const char *, LogicalType>> options = {
	    {"content_type", LogicalType::VARCHAR}, {"timeout_ms", LogicalType::BIGINT},   {"retries", LogicalType::BIGINT},
	    {"retry_unsafe", LogicalType::BOOLEAN}, {"public_only", LogicalType::BOOLEAN}, {"lane", LogicalType::VARCHAR}};
	return options;
}

struct StreamBindData : public TableFunctionData {
	bool events = false;
	//! Not with arguments that come from other tables, which are read row by row.
	unique_ptr<StreamRequest> request;
	//! Which argument each column is, for those.
	vector<string> columns;
	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<StreamBindData>();
		copy->events = events;
		copy->request = request ? make_uniq<StreamRequest>(*request) : nullptr;
		copy->columns = columns;
		return std::move(copy);
	}
};

const char *FunctionName(bool events) {
	return events ? "quackapi_fetch_events" : "quackapi_fetch_lines";
}

StreamRequest ReadRequest(bool events, const std::function<Value(const char *name)> &argument) {
	StreamRequest request;
	request.caller = FunctionName(events);
	const auto method = argument("method");
	const auto url = argument("url");
	if (method.IsNull() || url.IsNull()) {
		throw InvalidInputException("%s arguments method and url must be non-NULL", request.caller);
	}
	request.method = QuackapiReadMethod(method.ToString());
	request.url = url.ToString();
	QuackapiReadBody(argument("body"), request);
	auto headers = argument("headers");
	if (!headers.IsNull()) {
		if (headers.type().id() != LogicalTypeId::MAP) {
			throw InvalidInputException("headers must be a MAP, not %s", headers.type().ToString());
		}
		headers = headers.DefaultCastAs(LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	}
	QuackapiReadHeaders(headers, argument("content_type"), request);
	QuackapiReadSendOptions(argument, request);
	request.timeout_ms = argument("timeout_ms");
	request.lane = argument("lane");
	return request;
}

//! When an argument comes from a table, DuckDB gives the named ones as further columns. What is not one of our names is
//! next in order.
vector<string> ArgumentColumns(bool events, const vector<Identifier> &names) {
	vector<string> columns;
	idx_t next = 0;
	for (idx_t i = 0; i < names.size(); i++) {
		const auto &name = names[i].GetIdentifierName();
		string column;
		for (idx_t known = 2; known < ARGUMENT_COUNT && i >= 2; known++) {
			column = StringUtil::CIEquals(name, ARGUMENTS[known]) ? ARGUMENTS[known] : column;
		}
		for (auto &option : StreamOptions()) {
			column = i >= 2 && StringUtil::CIEquals(name, option.first) ? option.first : column;
		}
		if (next < ARGUMENT_COUNT && (column.empty() || column == ARGUMENTS[next])) {
			column = ARGUMENTS[next++];
		}
		if (column.empty() || std::find(columns.begin(), columns.end(), column) != columns.end()) {
			throw BinderException("%s takes method, url, body and headers in this order, and each once. Give the "
			                      "others by name",
			                      FunctionName(events));
		}
		columns.push_back(std::move(column));
	}
	return columns;
}

template <bool EVENTS>
unique_ptr<FunctionData> StreamBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                    vector<Identifier> &names) {
	QuackapiSendRowsAtOnce(context);
	auto bind = make_uniq<StreamBindData>();
	bind->events = EVENTS;
	if (input.inputs.size() > ARGUMENT_COUNT) {
		throw BinderException("%s takes method, url, body and headers. Give the others by name", FunctionName(EVENTS));
	}
	if (input.inputs.empty()) {
		bind->columns = ArgumentColumns(EVENTS, input.input_table_names);
	} else {
		auto argument = [&](const char *name) {
			for (idx_t i = 0; i < ARGUMENT_COUNT && i < input.inputs.size(); i++) {
				if (StringUtil::Equals(ARGUMENTS[i], name)) {
					return input.inputs[i];
				}
			}
			auto entry = input.named_parameters.find(name);
			return entry == input.named_parameters.end() ? Value() : entry->second;
		};
		bind->request = make_uniq<StreamRequest>(ReadRequest(EVENTS, argument));
		QuackapiHttpTimeoutMs(context, bind->request->timeout_ms); // checks it
	}
	auto add = [&](const char *name, const LogicalType &type) {
		names.emplace_back(name);
		types.push_back(type);
	};
	add(EVENTS ? "data" : "line", LogicalType::VARCHAR);
	if (EVENTS) {
		add("event", LogicalType::VARCHAR);
		add("id", LogicalType::VARCHAR);
	}
	add("status", LogicalType::INTEGER);
	add("error", LogicalType::VARCHAR);
	return std::move(bind);
}

struct StreamGlobalState : public GlobalTableFunctionState {
	unique_ptr<Upstream> upstream;
};

unique_ptr<GlobalTableFunctionState> StreamInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<StreamGlobalState>();
}

void StreamScan(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	context.BlockingInterruptCheck();
	auto &bind = data.bind_data->Cast<StreamBindData>();
	auto &upstream = data.global_state->Cast<StreamGlobalState>().upstream;
	if (!upstream) {
		upstream = make_uniq<Upstream>(context, *bind.request, bind.events);
	}
	while (true) {
		const bool more = upstream->Take(output);
		if (output.size() > 0 || !more) {
			data.async_result = more ? AsyncResultType::HAVE_MORE_OUTPUT : AsyncResultType::FINISHED;
			return;
		}
		if (data.interrupt_state && data.results_execution_mode == AsyncResultsExecutionMode::TASK_EXECUTOR) {
			if (upstream->Park(*data.interrupt_state)) {
				data.async_result = AsyncResultType::BLOCKED;
				return;
			}
		} else {
			upstream->Wait();
		}
		context.BlockingInterruptCheck();
	}
}

//! With arguments from other tables or a subquery. Such an operator cannot be called back, so it holds its thread.
struct StreamLocalState : public LocalTableFunctionState {
	idx_t row = 0;
	unique_ptr<Upstream> upstream;
};

unique_ptr<LocalTableFunctionState> StreamInitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                    GlobalTableFunctionState *) {
	return make_uniq<StreamLocalState>();
}

OperatorResultType StreamPerRow(ExecutionContext &context, TableFunctionInput &data, DataChunk &input,
                                DataChunk &output) {
	auto &bind = data.bind_data->Cast<StreamBindData>();
	auto &state = data.local_state->Cast<StreamLocalState>();
	while (state.row < input.size()) {
		context.client.BlockingInterruptCheck();
		if (!state.upstream) {
			auto request = ReadRequest(bind.events, [&](const char *name) {
				for (idx_t i = 0; i < bind.columns.size(); i++) {
					if (bind.columns[i] == name) {
						return input.data[i].GetValue(state.row);
					}
				}
				return Value();
			});
			state.upstream = make_uniq<Upstream>(context.client, std::move(request), bind.events);
		}
		if (!state.upstream->Take(output)) {
			state.upstream.reset();
			state.row++;
		} else if (output.size() > 0) {
			return OperatorResultType::HAVE_MORE_OUTPUT;
		} else {
			state.upstream->Wait();
		}
	}
	state.row = 0;
	return OperatorResultType::NEED_MORE_INPUT;
}

template <bool EVENTS>
void RegisterStream(ExtensionLoader &loader, const char *name) {
	TableFunction function(name, {}, StreamScan, StreamBind<EVENTS>, StreamInit, StreamInitLocal);
	function.in_out_function = StreamPerRow;
	function.GetSignature()
	    .AddParameter("method", LogicalType::VARCHAR)
	    .AddParameter("url", LogicalType::VARCHAR)
	    .AddParameter("body", LogicalType::ANY, Value())
	    .AddParameter("headers", LogicalType::ANY, Value())
	    .AddArgs("others", LogicalType::ANY);
	for (auto &option : StreamOptions()) {
		AddNamedParameter(function, option.first, option.second);
	}
	QuackapiRegister(loader, function);
}

} // namespace

void RegisterQuackapiHttpStreamFunctions(ExtensionLoader &loader) {
	RegisterStream<false>(loader, "quackapi_fetch_lines");
	RegisterStream<true>(loader, "quackapi_fetch_events");
}

} // namespace duckdb
