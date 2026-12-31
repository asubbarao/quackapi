#include "quackapi_row_stream.hpp"

#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/task_scheduler.hpp"

#include "quackapi_util.hpp"

#include <atomic>
#include <chrono>
#include <thread>

namespace duckdb {

static const char *const ROW_STREAM_KEY = "quackapi.row_stream";

//! On the connection of a streamed answer, which runs nothing else.
struct QuackapiRowStreamState : public ClientContextState {
	std::atomic<bool> at_once {false};
};

void QuackapiSendRowsAtOnce(ClientContext &context) {
	auto state = context.registered_state->Get<QuackapiRowStreamState>(ROW_STREAM_KEY);
	if (state) {
		state->at_once = true;
		// Joins and filters would hold a few rows back to send more at a time.
		ClientConfig::GetConfig(context).user_settings.SetUserSetting(EnableCachingOperatorsSetting::SettingIndex,
		                                                              Value::BOOLEAN(false));
	}
}

bool QuackapiRunsRowStream(ClientContext &context) {
	return context.registered_state->Get<QuackapiRowStreamState>(ROW_STREAM_KEY) != nullptr;
}

static shared_ptr<QuackapiRowStreamState> StreamState(ClientContext &context, bool at_once) {
	auto state = context.registered_state->GetOrCreate<QuackapiRowStreamState>(ROW_STREAM_KEY);
	if (at_once) {
		QuackapiSendRowsAtOnce(context);
	}
	return state;
}

QuackapiRowStream::QuackapiRowStream(shared_ptr<Connection> connection_p, const string &sql,
                                     identifier_map_t<BoundParameterData> &values, bool at_once)
    : connection(std::move(connection_p)), state(StreamState(*connection->context, at_once)),
      rows(connection->Submit(sql, values)), names(QuackapiNames(rows.GetNames())), control(names) {
}

QuackapiRowStream::~QuackapiRowStream() {
	connection->Interrupt();
}

bool QuackapiRowStream::SendsRowsAtOnce() const {
	return state->at_once;
}

vector<string> QuackapiRowStream::DataNames() const {
	vector<string> result;
	for (auto col : control.DataColumns()) {
		result.push_back(names[col]);
	}
	return result;
}

unique_ptr<DataChunk> QuackapiRowStream::Fetch() {
	// Fetch() helps to run the query, and comes back only after many chunks or the end. When DuckDB has threads of its
	// own for that, this one can look for rows meanwhile.
	if (!state->at_once) {
		return rows.Fetch();
	}
	auto &scheduler = TaskScheduler::GetScheduler(*connection->context);
	const bool alone = scheduler.NumberOfThreads() <= 1;
	static constexpr std::chrono::milliseconds PAUSE {2};
	static constexpr std::chrono::milliseconds PATIENCE {200};
	auto all_busy_since = std::chrono::steady_clock::now();
	while (true) {
		unique_ptr<DataChunk> chunk;
		const auto state = rows.TryFetch(chunk);
		if (chunk || IsTerminal(state)) {
			return chunk;
		}
		const auto now = std::chrono::steady_clock::now();
		if (scheduler.GetNumberOfTasks() == 0) {
			all_busy_since = now;
		}
		if (alone || now - all_busy_since > PATIENCE) {
			// No thread is free, so this one has to work itself. One step at a time, because a step can make a row.
			const auto worked = rows.ExecuteTask();
			if (worked != QueryResultState::BLOCKED && worked != QueryResultState::NO_TASKS_AVAILABLE) {
				continue;
			}
		}
		std::this_thread::sleep_for(PAUSE);
	}
}

bool QuackapiRowStream::Next(string &out) {
	while (true) {
		auto chunk = Fetch();
		if (rows.HasError()) {
			rows.GetErrorObject().Throw();
		}
		const bool first = !started;
		if (first) {
			started = true;
			Begin(out);
		}
		if (!chunk || chunk->size() == 0) {
			End(out);
			return false;
		}
		for (idx_t row = 0; first && control.Any() && row < chunk->size(); row++) {
			control.Read(*chunk, row);
		}
		if (check) {
			check(*chunk);
		}
		row_count += chunk->size();
		Write(*chunk, out);
		if (!out.empty()) {
			return true;
		}
	}
}

QuackapiTextStream::QuackapiTextStream(shared_ptr<Connection> connection, const string &sql,
                                       identifier_map_t<BoundParameterData> &values, QuackapiRowFormat format_p)
    : QuackapiRowStream(std::move(connection), sql, values, format_p == QuackapiRowFormat::EVENT), format(format_p),
      writer(format, names, rows.GetTypes(), Control().DataColumns()) {
}

const char *QuackapiTextStream::ContentType() const {
	return format == QuackapiRowFormat::CSV     ? "text/csv; charset=utf-8"
	       : format == QuackapiRowFormat::EVENT ? "text/event-stream"
	                                            : "application/x-ndjson";
}

void QuackapiTextStream::Begin(string &out) {
	if (format == QuackapiRowFormat::CSV) {
		writer.AppendCsvHeader(out);
		out += '\n';
	}
}

void QuackapiTextStream::Write(DataChunk &chunk, string &out) {
	writer.SetChunk(chunk);
	for (idx_t row = 0; row < chunk.size(); row++) {
		writer.AppendRow(row, out);
		out += '\n';
	}
}

QuackapiJsonStream::QuackapiJsonStream(shared_ptr<Connection> connection, const string &sql,
                                       identifier_map_t<BoundParameterData> &values)
    : QuackapiRowStream(std::move(connection), sql, values), mode(ResponseModeFor(DataNames())),
      writer(mode == ResponseMode::JSON ? QuackapiRowFormat::JSON_OBJECT : QuackapiRowFormat::TEXT, names,
             rows.GetTypes(), Control().DataColumns()) {
}

const char *QuackapiJsonStream::ContentType() const {
	return ResponseModeContentType(mode);
}

void QuackapiJsonStream::Begin(string &out) {
	if (mode == ResponseMode::JSON) {
		out += '[';
	}
}

void QuackapiJsonStream::Write(DataChunk &chunk, string &out) {
	writer.SetChunk(chunk);
	for (idx_t row = 0; row < chunk.size(); row++) {
		if (any && mode == ResponseMode::JSON) {
			out += ',';
		}
		any = true;
		writer.AppendRow(row, out);
	}
}

void QuackapiJsonStream::End(string &out) {
	if (mode == ResponseMode::JSON) {
		out += ']';
	}
}

QuackapiArrowStream::QuackapiArrowStream(shared_ptr<Connection> connection, const string &sql,
                                         identifier_map_t<BoundParameterData> &values)
    : QuackapiRowStream(std::move(connection), sql, values),
      writer(*RunsOn()->context, names, rows.GetTypes(), Control().DataColumns()) {
}

} // namespace duckdb
