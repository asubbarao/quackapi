//! quackapi_replay(): sends recorded requests to the current routes and reports the answers that changed.

#include <algorithm>
#include <chrono>

#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/binder.hpp"
#include "yyjson.hpp"

#include "quackapi_dependencies.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_recording.hpp"
#include "quackapi_server.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

namespace {

//===--------------------------------------------------------------------===//
// Comparing two answers
//===--------------------------------------------------------------------===//

using JsonDocument = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;

JsonDocument ReadJson(const string &text) {
	return JsonDocument(yyjson_read(text.data(), text.size(), YYJSON_READ_NUMBER_AS_RAW), yyjson_doc_free);
}

string JsonText(yyjson_val *value) {
	size_t size = 0;
	std::unique_ptr<char, decltype(&free)> text(yyjson_val_write(value, YYJSON_WRITE_NOFLAG, &size), free);
	return text ? string(text.get(), size) : string();
}

string ShortJson(yyjson_val *value) {
	constexpr idx_t MAX_LENGTH = 60;
	auto text = JsonText(value);
	if (text.size() <= MAX_LENGTH) {
		return text;
	}
	// Not in the middle of a character.
	idx_t end = MAX_LENGTH;
	while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
		end--;
	}
	return text.substr(0, end) + "...";
}

class AnswerComparison {
public:
	explicit AnswerComparison(const case_insensitive_set_t &ignore_p) : ignore(ignore_p) {
	}

	void Compare(yyjson_val *before, yyjson_val *after, const string &path) {
		if (yyjson_is_str(before) && StringUtil::Contains(yyjson_get_str(before), QUACKAPI_LEFT_OUT)) {
			// What stood here was never recorded.
			return;
		}
		if (yyjson_is_obj(before) && yyjson_is_obj(after)) {
			CompareObjects(before, after, path);
		} else if (yyjson_is_arr(before) && yyjson_is_arr(after)) {
			const auto old_size = yyjson_arr_size(before);
			const auto new_size = yyjson_arr_size(after);
			if (old_size != new_size) {
				Add(path + " has " + std::to_string(new_size) + " items, was " + std::to_string(old_size));
				return;
			}
			size_t index, count;
			yyjson_val *old_item;
			yyjson_arr_foreach(before, index, count, old_item) {
				Compare(old_item, yyjson_arr_get(after, index), path + "[" + std::to_string(index) + "]");
			}
		} else if (JsonText(before) != JsonText(after)) {
			Add(path + " is " + ShortJson(after) + ", was " + ShortJson(before));
		}
	}

	bool Same() const {
		return found == 0;
	}
	string Describe() const {
		return StringUtil::Join(differences, "; ") +
		       (found > differences.size() ? "; and " + std::to_string(found - differences.size()) + " more" : "");
	}

private:
	void CompareObjects(yyjson_val *before, yyjson_val *after, const string &path) {
		size_t index, count;
		yyjson_val *key, *value;
		yyjson_obj_foreach(before, index, count, key, value) {
			const string name(yyjson_get_str(key), yyjson_get_len(key));
			if (ignore.count(name)) {
				continue;
			}
			auto other = yyjson_obj_getn(after, name.data(), name.size());
			if (other) {
				Compare(value, other, path + "." + name);
			} else {
				Add(path + "." + name + " is gone");
			}
		}
		yyjson_obj_foreach(after, index, count, key, value) {
			const string name(yyjson_get_str(key), yyjson_get_len(key));
			if (!ignore.count(name) && !yyjson_obj_getn(before, name.data(), name.size())) {
				Add(path + "." + name + " is new");
			}
		}
	}

	void Add(string difference) {
		constexpr idx_t MAX_DESCRIBED = 5;
		if (++found <= MAX_DESCRIBED) {
			differences.push_back(std::move(difference));
		}
	}

	const case_insensitive_set_t &ignore;
	vector<string> differences;
	idx_t found = 0;
};

//! The same items in another order.
bool SameItems(yyjson_val *before, yyjson_val *after) {
	if (!yyjson_is_arr(before) || !yyjson_is_arr(after) || yyjson_arr_size(before) != yyjson_arr_size(after)) {
		return false;
	}
	auto sorted = [](yyjson_val *array) {
		vector<string> items;
		size_t index, count;
		yyjson_val *item;
		yyjson_arr_foreach(array, index, count, item) {
			items.push_back(JsonText(item));
		}
		std::sort(items.begin(), items.end());
		return items;
	};
	return sorted(before) == sorted(after);
}

struct Verdict {
	string outcome;
	string detail;
};

//===--------------------------------------------------------------------===//
// quackapi_replay()
//===--------------------------------------------------------------------===//

struct ReplayBindData : public TableFunctionData {
	//! Empty: what is recorded in memory.
	string source;
	bool writes = false;
	case_insensitive_set_t ignore;
	case_insensitive_set_t trusted_functions;
};

//! A copy of the default database under another name, for as long as this lives.
class DatabaseCopy {
public:
	explicit DatabaseCopy(DatabaseInstance &db) : con(db) {
		static std::atomic<idx_t> next_copy {1};
		name = "quackapi_replay_" + std::to_string(next_copy++);
		original = DatabaseManager::GetDefaultDatabase(*con.context).GetIdentifierName();
		const auto quoted = SQLQuotedIdentifier::ToString(name);
		Run("ATTACH ':memory:' AS " + quoted);
		try {
			Run("COPY FROM DATABASE " + SQLQuotedIdentifier::ToString(original) + " TO " + quoted);
		} catch (...) {
			con.Query("DETACH " + quoted);
			throw;
		}
	}
	~DatabaseCopy() {
		con.Query("DETACH " + SQLQuotedIdentifier::ToString(name));
	}

	string name;
	string original;

private:
	void Run(const string &sql) {
		auto result = con.Query(sql);
		if (result->HasError()) {
			throw InvalidInputException("quackapi_replay could not copy the database: %s", result->GetError());
		}
	}

	Connection con;
};

//! Whether a route may run, decided once per route.
struct RouteDecision {
	bool run = false;
	string outcome;
	string detail;
	//! Safe to send twice.
	bool repeatable = false;
};

struct ReplayState : public GlobalTableFunctionState {
	vector<QuackapiRecordedRequest> requests;
	idx_t offset = 0;
	unique_ptr<DatabaseCopy> copy;
	unordered_map<string, RouteDecision> decisions;
	QuackapiNesting nesting;
};

unique_ptr<FunctionData> ReplayBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                    vector<Identifier> &names) {
	auto bind_data = make_uniq<ReplayBindData>();
	if (!input.inputs.empty()) {
		if (input.inputs[0].IsNull()) {
			throw InvalidInputException("quackapi_replay: the recording must be the name of a table, view or file");
		}
		bind_data->source = input.inputs[0].ToString();
	}
	for (auto &parameter : input.named_parameters) {
		if (parameter.second.IsNull()) {
			continue;
		}
		const auto name = StringUtil::Lower(parameter.first.GetIdentifierName());
		if (name == "writes") {
			bind_data->writes = parameter.second.GetValue<bool>();
			continue;
		}
		auto &set = name == "ignore" ? bind_data->ignore : bind_data->trusted_functions;
		for (auto &entry : ListValue::GetChildren(parameter.second)) {
			if (!entry.IsNull()) {
				set.insert(entry.ToString());
			}
		}
	}
	const vector<std::pair<const char *, LogicalType>> columns {{"id", LogicalType::BIGINT},
	                                                            {"route", LogicalType::VARCHAR},
	                                                            {"method", LogicalType::VARCHAR},
	                                                            {"path", LogicalType::VARCHAR},
	                                                            {"outcome", LogicalType::VARCHAR},
	                                                            {"detail", LogicalType::VARCHAR},
	                                                            {"recorded_status", LogicalType::INTEGER},
	                                                            {"status", LogicalType::INTEGER},
	                                                            {"recorded_ms", LogicalType::DOUBLE},
	                                                            {"duration_ms", LogicalType::DOUBLE}};
	for (auto &column : columns) {
		names.emplace_back(column.first);
		return_types.push_back(column.second);
	}
	return std::move(bind_data);
}

//! The table or view with this name, found as the caller's own SQL would find it; otherwise a file.
string SourceSql(ClientContext &context, const string &source) {
	QualifiedName name;
	string error;
	if (QualifiedName::TryParse(source, name, error)) {
		CatalogEntryRetriever retriever(context);
		auto entry =
		    retriever.GetEntry(EntryLookupInfo(CatalogType::TABLE_ENTRY, Binder::BindTableName(retriever, name)),
		                       OnEntryNotFound::RETURN_NULL);
		if (entry && entry->ParentCatalog().IsTemporaryCatalog()) {
			throw InvalidInputException(
			    "quackapi_replay cannot read the temporary table %s: save the recording to a regular table or a file",
			    source);
		}
		if (entry) {
			return entry->ParentSchema().GetQualifiedName(entry->name).ToString();
		}
	}
	return "'" + StringUtil::Replace(source, "'", "''") + "'";
}

string TextOf(const Value &value) {
	return value.IsNull() ? string() : value.ToString();
}

void ReadMap(const Value &map, unordered_map<string, string> &result) {
	if (map.IsNull()) {
		return;
	}
	for (auto &entry : MapValue::GetChildren(map)) {
		auto &pair = StructValue::GetChildren(entry);
		result[TextOf(pair[0])] = TextOf(pair[1]);
	}
}

vector<QuackapiRecordedRequest> ReadRecording(ClientContext &context, const string &source) {
	Connection con(*context.db);
	auto result =
	    con.Query("SELECT id::BIGINT, request_id::VARCHAR, route::VARCHAR, method::VARCHAR, path::VARCHAR, "
	              "query::VARCHAR, headers::MAP(VARCHAR, VARCHAR), body::VARCHAR, signed_in::BOOLEAN, "
	              "claims::MAP(VARCHAR, VARCHAR), status::INTEGER, answer_type::VARCHAR, answer::VARCHAR, "
	              "answer_sha256::VARCHAR, location::VARCHAR, duration_ms::DOUBLE, left_out::VARCHAR[] FROM " +
	              SourceSql(context, source) + " ORDER BY id");
	if (result->HasError()) {
		throw InvalidInputException("quackapi_replay could not read the recording \"%s\": %s", source,
		                            result->GetError());
	}
	vector<QuackapiRecordedRequest> requests;
	while (auto chunk = result->Fetch()) {
		if (chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			auto value = [&](idx_t column) {
				return chunk->GetValue(column, row);
			};
			QuackapiRecordedRequest request;
			request.id = value(0).IsNull() ? 0 : value(0).GetValue<int64_t>();
			request.request_id = TextOf(value(1));
			request.route = TextOf(value(2));
			request.method = TextOf(value(3));
			request.path = TextOf(value(4));
			request.query = TextOf(value(5));
			ReadMap(value(6), request.headers);
			request.body = TextOf(value(7));
			request.signed_in = !value(8).IsNull() && value(8).GetValue<bool>();
			ReadMap(value(9), request.claims);
			request.status = value(10).IsNull() ? 0 : value(10).GetValue<int32_t>();
			request.answer_type = TextOf(value(11));
			request.has_answer = !value(12).IsNull();
			request.answer = TextOf(value(12));
			request.answer_sha256 = TextOf(value(13));
			request.location = TextOf(value(14));
			request.duration_ms = value(15).IsNull() ? 0 : value(15).GetValue<double>();
			const auto left_out = value(16);
			if (!left_out.IsNull()) {
				for (auto &entry : ListValue::GetChildren(left_out)) {
					request.left_out.push_back(TextOf(entry));
				}
			}
			requests.push_back(std::move(request));
		}
	}
	return requests;
}

unique_ptr<GlobalTableFunctionState> ReplayInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind_data = input.bind_data->Cast<ReplayBindData>();
	auto state = make_uniq<ReplayState>();
	const auto nesting = QuackapiGetNesting(context);
	if (nesting.AtLimit()) {
		throw InvalidInputException("quackapi_replay nested past quackapi_max_nesting_depth (%lld)", nesting.max_depth);
	}
	state->nesting = nesting.Inner();
	state->requests = bind_data.source.empty() ? QuackapiState::Get(*context.db).Recorder().Snapshot()
	                                           : ReadRecording(context, bind_data.source);
	if (bind_data.writes && !state->requests.empty()) {
		state->copy = make_uniq<DatabaseCopy>(*context.db);
	}
	return std::move(state);
}

RouteDecision Refuse(string detail) {
	RouteDecision decision;
	decision.outcome = "skipped";
	decision.detail = std::move(detail);
	return decision;
}

RouteDecision DecideHandler(const ReplayBindData &bind_data, ReplayState &state, Connection &requests,
                            const QuackapiHandler &handler) {
	const auto subject = handler.kind == "middleware" ? "middleware " + handler.name + " " : string();
	string sql;
	string error;
	QuackapiHandlerPlan plan;
	if (QuackapiRequestSql(requests, handler, true, sql, error)) {
		requests.context->RunFunctionInTransaction(
		    [&]() { plan = QuackapiPlanHandler(*requests.context, handler, sql); });
	} else {
		plan.status = QuackapiPlanStatus::BROKEN;
		plan.detail = error;
	}
	if (plan.status == QuackapiPlanStatus::BROKEN) {
		RouteDecision decision;
		decision.outcome = "broken";
		decision.detail = subject + plan.detail;
		return decision;
	}
	if (plan.status == QuackapiPlanStatus::UNKNOWN) {
		return Refuse(subject + plan.detail);
	}
	for (auto &function : plan.outside_functions) {
		if (!bind_data.trusted_functions.count(function)) {
			return Refuse(subject + "calls " + function +
			              ", which may do more than read: add it to trust_functions if it does not");
		}
	}
	if (plan.leaves_database) {
		return Refuse(subject + "changes more than tables, which a copy of the database would not contain");
	}
	if (!plan.read_only && !state.copy) {
		return Refuse(subject + "writes: use writes := true to run it on a copy of the database");
	}
	if (state.copy) {
		for (auto &database : plan.modified_databases) {
			if (!StringUtil::CIEquals(database, state.copy->name)) {
				return Refuse(subject + "writes to " + database + ", which is not in the copy");
			}
		}
		for (auto &dependency : plan.dependencies) {
			if (StringUtil::CIEquals(dependency.database_name, state.copy->original)) {
				return Refuse(subject + "names the database " + state.copy->original + " and would not use the copy");
			}
		}
	}
	RouteDecision decision;
	decision.run = true;
	// Trusted or not, a function that DuckDB cannot vouch for is called once.
	decision.repeatable = plan.read_only && plan.outside_functions.empty();
	return decision;
}

//! The route and every middleware around it.
RouteDecision Decide(const ReplayBindData &bind_data, ReplayState &state, DatabaseInstance &db,
                     const QuackapiRoute &route) {
	if (!route.async_queue.empty()) {
		return Refuse("ASYNC: it would queue the job again");
	}
	if (!route.idempotency_header.empty()) {
		return Refuse("IDEMPOTENT: it would answer from, or add to, the answers kept for clients");
	}
	Connection requests(db);
	RouteDecision decision;
	decision.run = true;
	decision.repeatable = true;
	for (auto &handler : QuackapiRegisteredHandlers(db)) {
		const bool applies = handler.kind == "route" ? handler.name == route.name
		                                             : handler.kind == "middleware" &&
		                                                   (handler.group_name.empty() ||
		                                                    StringUtil::CIEquals(handler.group_name, route.group_name));
		if (!applies) {
			continue;
		}
		auto part = DecideHandler(bind_data, state, requests, handler);
		if (!part.run) {
			return part;
		}
		decision.repeatable = decision.repeatable && part.repeatable;
	}
	return decision;
}

//! Why the request cannot be sent as it was, or "".
string MissingInput(const QuackapiRecordedRequest &request) {
	vector<string> missing;
	for (auto &entry : request.left_out) {
		for (auto part : {"query ", "body ", "path ", "parameter "}) {
			if (StringUtil::StartsWith(entry, part)) {
				missing.push_back(entry);
			}
		}
	}
	return missing.empty() ? string() : "recorded without its secrets: " + StringUtil::Join(missing, ", ");
}

struct Answer {
	int status = 0;
	string type;
	string body;
	string location;
	double duration_ms = 0;
};

Answer Send(DatabaseInstance &db, const QuackapiNesting &nesting, QuackapiReplayedRequest &replayed) {
	constexpr double SLOWER_ALLOWED = 10;
	constexpr int64_t MIN_TIMEOUT_MS = 30000;
	constexpr int64_t MAX_ANSWER_BYTES = 1024 * 1024 * 1024;
	QuackapiServeOptions options;
	options.access_log = false;
	options.request_ring = 0;
	options.handler_cache = false;
	options.compression = QuackapiCompressionMode::OFF;
	options.nesting = nesting;
	options.replay = &replayed;
	options.max_request_bytes = QUACKAPI_MAX_PAYLOAD_MAX_LENGTH;
	// The server may have been started with larger limits than the default ones.
	options.max_response_bytes = MAX_ANSWER_BYTES;
	options.query_timeout_ms =
	    std::max(MIN_TIMEOUT_MS, static_cast<int64_t>(replayed.recorded->duration_ms * SLOWER_ALLOWED));
	Answer answer;
	const auto started = std::chrono::steady_clock::now();
	QuackapiSendRecorded(db, options, answer.status, answer.type, answer.body, answer.location);
	answer.duration_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
	return answer;
}

Verdict CompareAnswers(const ReplayBindData &bind_data, const QuackapiRecordedRequest &recorded, const Answer &answer) {
	if (answer.status != recorded.status) {
		return {"changed", "status is " + std::to_string(answer.status) + ", was " + std::to_string(recorded.status)};
	}
	if (answer.type != recorded.answer_type) {
		return {"changed", "content type is " + answer.type + ", was " + recorded.answer_type};
	}
	if (answer.location != recorded.location && !StringUtil::Contains(recorded.location, QUACKAPI_LEFT_OUT) &&
	    !StringUtil::Contains(recorded.location, "%5Bleft")) {
		return {"changed", "location is " + answer.location + ", was " + recorded.location};
	}
	if (recorded.answer_sha256.empty()) {
		return {"same", "only the status was compared: the answer held a secret and was not recorded"};
	}
	// The same secrets go out of the new answer, also those that the recording was told about by name.
	vector<string> secrets;
	for (auto &entry : recorded.left_out) {
		if (StringUtil::StartsWith(entry, "answer ")) {
			secrets.push_back(entry.substr(string("answer ").size()));
		}
	}
	QuackapiRedactor redactor(secrets);
	string body;
	if (!QuackapiRedactAnswer(redactor, answer.type, answer.body, body)) {
		return {"changed", "the answer now holds a secret"};
	}
	if (QuackapiAnswerHash(body) == recorded.answer_sha256) {
		return {"same", ""};
	}
	if (!recorded.has_answer) {
		return {"changed", "the answer differs; it was too large to record, so there are no details"};
	}
	auto before = ReadJson(recorded.answer);
	auto after = ReadJson(body);
	if (!before || !after) {
		return {"changed", "the text differs"};
	}
	auto old_root = yyjson_doc_get_root(before.get());
	auto new_root = yyjson_doc_get_root(after.get());
	AnswerComparison comparison(bind_data.ignore);
	comparison.Compare(old_root, new_root, "$");
	if (comparison.Same()) {
		return {"same", ""};
	}
	if (SameItems(old_root, new_root)) {
		return {"reordered", "the same rows in another order"};
	}
	return {"changed", comparison.Describe()};
}

void ReplayOne(DatabaseInstance &db, const ReplayBindData &bind_data, ReplayState &state,
               const QuackapiRecordedRequest &recorded, DataChunk &output, idx_t row) {
	Verdict verdict;
	Answer answer;
	const auto missing = MissingInput(recorded);
	if (!missing.empty()) {
		verdict = {"skipped", missing};
	} else {
		// Every connection that the request opens starts in the copy.
		QuackapiReplayDatabase in_copy(state.copy ? state.copy->name : string());
		RouteDecision decision;
		QuackapiReplayedRequest replayed;
		replayed.recorded = &recorded;
		replayed.may_run = [&](const QuackapiRoute &route) {
			// By its SQL as well: a route can be replaced while the replay runs.
			const auto key = route.name + '\0' + route.handler_sql;
			auto known = state.decisions.find(key);
			if (known == state.decisions.end()) {
				known = state.decisions.emplace(key, Decide(bind_data, state, db, route)).first;
			}
			decision = known->second;
			return decision.run;
		};
		answer = Send(db, state.nesting, replayed);
		if (replayed.refused) {
			verdict = {decision.outcome.empty() ? "skipped" : decision.outcome,
			           decision.detail.empty() ? "is a stream now" : decision.detail};
			answer = Answer();
		} else {
			verdict = CompareAnswers(bind_data, recorded, answer);
			if (verdict.outcome == "changed" && decision.repeatable) {
				// An answer with the time or a random number in it differs from itself as well.
				auto again = Send(db, state.nesting, replayed);
				if (again.status == answer.status && again.body != answer.body) {
					verdict.outcome = "unstable";
					verdict.detail = "answers differently each time: " + verdict.detail;
				}
			}
		}
	}
	auto optional = [](bool present, Value value) {
		return present ? std::move(value) : Value(value.type());
	};
	const bool sent = answer.status != 0;
	output.SetValue(0, row, Value::BIGINT(recorded.id));
	output.SetValue(1, row, Value(recorded.route));
	output.SetValue(2, row, Value(recorded.method));
	output.SetValue(3, row, Value(recorded.path + (recorded.query.empty() ? "" : "?" + recorded.query)));
	output.SetValue(4, row, Value(verdict.outcome));
	output.SetValue(5, row, optional(!verdict.detail.empty(), Value(verdict.detail)));
	output.SetValue(6, row, Value::INTEGER(recorded.status));
	output.SetValue(7, row, optional(sent, Value::INTEGER(answer.status)));
	output.SetValue(8, row, Value::DOUBLE(recorded.duration_ms));
	output.SetValue(9, row, optional(sent, Value::DOUBLE(answer.duration_ms)));
}

void ReplayExec(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind_data = input.bind_data->Cast<ReplayBindData>();
	auto &state = input.global_state->Cast<ReplayState>();
	idx_t count = 0;
	while (state.offset < state.requests.size() && count < STANDARD_VECTOR_SIZE) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		ReplayOne(*context.db, bind_data, state, state.requests[state.offset++], output, count++);
	}
	output.SetChildCardinality(count);
}

thread_local string replay_database;

} // namespace

QuackapiReplayDatabase::QuackapiReplayDatabase(string name) : previous(std::move(replay_database)) {
	replay_database = std::move(name);
}

QuackapiReplayDatabase::~QuackapiReplayDatabase() {
	replay_database = std::move(previous);
}

bool QuackapiReplayDatabase::Active() {
	return !replay_database.empty();
}

unique_ptr<CatalogSearchPath> QuackapiReplayDatabase::SearchPath(ClientContext &context) {
	auto path = make_uniq<CatalogSearchPath>(context);
	if (Active()) {
		path->Set(CatalogSearchEntry(Identifier(replay_database), Identifier("main")),
		          CatalogSetPathType::SET_DIRECTLY);
	}
	return path;
}

void RegisterQuackapiReplayFunction(ExtensionLoader &loader) {
	TableFunction from_source("quackapi_replay", {LogicalType::VARCHAR}, ReplayExec, ReplayBind, ReplayInit);
	AddNamedParameter(from_source, "writes", LogicalType::BOOLEAN);
	AddNamedParameter(from_source, "ignore", LogicalType::LIST(LogicalType::VARCHAR));
	AddNamedParameter(from_source, "trust_functions", LogicalType::LIST(LogicalType::VARCHAR));
	TableFunctionSet functions("quackapi_replay");
	functions.AddFunction(WithoutPositionalArguments(from_source));
	functions.AddFunction(from_source);
	QuackapiRegister(loader, functions);
}

} // namespace duckdb
