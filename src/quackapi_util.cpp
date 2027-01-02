#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/write_stream.hpp"
#include "duckdb/parser/parser.hpp"

#include "quackapi_answer.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace duckdb {

namespace {

LogicalType TypedColumnsType() {
	child_list_t<LogicalType> fields;
	fields.emplace_back("name", LogicalType::VARCHAR);
	fields.emplace_back("type", LogicalType::TYPE());
	return LogicalType::LIST(LogicalType::STRUCT(std::move(fields)));
}

Value TypedResultForBudget(const Value &rows, const Value &columns) {
	child_list_t<LogicalType> fields;
	fields.emplace_back("columns", TypedColumnsType());
	fields.emplace_back("rows", LogicalType::LIST(LogicalType::VARIANT()));
	return Value::STRUCT(LogicalType::STRUCT(std::move(fields)), vector<Value> {columns, rows});
}

idx_t SaturatingAdd(idx_t lhs, idx_t rhs) {
	const auto max_value = NumericLimits<idx_t>::Maximum();
	return rhs > max_value - lhs ? max_value : lhs + rhs;
}

class TypedRowsCountStream : public WriteStream {
public:
	idx_t bytes = 0;
	void WriteData(const_data_ptr_t, idx_t size) override {
		bytes = SaturatingAdd(bytes, size);
	}
};

Value TypedColumnsValue(const LogicalType &row_type) {
	auto column_type = ListType::GetChildType(TypedColumnsType());
	vector<Value> column_values;
	const auto &fields = StructType::GetChildTypes(row_type);
	column_values.reserve(fields.size());
	for (const auto &column : fields) {
		column_values.emplace_back(Value::STRUCT(
		    column_type, vector<Value> {Value(column.first.GetIdentifierName()), Value::TYPE(column.second)}));
	}
	return Value::LIST(column_type, std::move(column_values));
}

idx_t NativeSerializedBytes(const Value &value) {
	TypedRowsCountStream counter;
	BinarySerializer::Serialize(value, counter);
	return counter.bytes;
}

} // namespace

LogicalType QuackapiTypesAsText(const LogicalType &type) {
	return TypeVisitor::VisitReplace(type, [](const LogicalType &child) {
		return child.id() == LogicalTypeId::TYPE ? LogicalType::VARCHAR : child;
	});
}

QuackapiTypedResult::QuackapiTypedResult()
    : rows(Value(LogicalType::LIST(LogicalType::VARIANT()))), columns(Value(TypedColumnsType())) {
}

QuackapiTypedRowCollector::QuackapiTypedRowCollector(vector<string> names_p, vector<LogicalType> types_p,
                                                     idx_t max_bytes_p)
    : column_count(names_p.size()), max_bytes(max_bytes_p) {
	if (column_count != types_p.size()) {
		throw InvalidInputException("typed row names and types have different sizes");
	}
	QueryResult::DeduplicateColumns(names_p);
	child_list_t<LogicalType> children;
	for (idx_t i = 0; i < column_count; i++) {
		children.emplace_back(std::move(names_p[i]), std::move(types_p[i]));
	}
	row_type = LogicalType::STRUCT(std::move(children));
	variant_row_type = QuackapiTypesAsText(row_type);
	auto empty_rows = Value::LIST(LogicalType::VARIANT(), vector<Value>());
	empty_rows_bytes = NativeSerializedBytes(empty_rows);
	empty_result_bytes = NativeSerializedBytes(TypedResultForBudget(empty_rows, TypedColumnsValue(row_type)));
}

void QuackapiTypedRowCollector::AppendRow(vector<Value> values) {
	if (values.size() != column_count) {
		throw InvalidInputException("typed row has %s values for %s columns", to_string(values.size()),
		                            to_string(column_count));
	}
	for (auto &value : values) {
		// A VARIANT cannot hold a TYPE, such as in the `columns` of a receipt, so it holds its text.
		if (TypeVisitor::Contains(value.type(), LogicalTypeId::TYPE)) {
			value = value.DefaultCastAs(QuackapiTypesAsText(value.type()));
		}
	}
	auto row = Value::STRUCT(variant_row_type, std::move(values)).DefaultCastAs(LogicalType::VARIANT());
	// The full response is a fixed schema wrapper around LIST<VARIANT>. Native serialization
	// of a singleton list minus an empty list gives this row's exact additive payload: both
	// list headers encode counts 1 and 0 in one byte. Adjust the wrapper baseline only for the
	// list count varint width, measured through the same native codec.
	auto singleton_rows = Value::LIST(LogicalType::VARIANT(), vector<Value> {row});
	auto singleton_bytes = NativeSerializedBytes(singleton_rows);
	if (singleton_bytes < empty_rows_bytes) {
		throw InternalException("native typed row serialization produced a negative row size");
	}
	auto row_delta = singleton_bytes - empty_rows_bytes;
	auto next_count = rows.size() + 1;
	auto zero_count_bytes = NativeSerializedBytes(Value::UBIGINT(0));
	auto next_count_bytes = NativeSerializedBytes(Value::UBIGINT(NumericCast<uint64_t>(next_count)));
	if (next_count_bytes < zero_count_bytes) {
		throw InternalException("native typed list count serialization decreased in size");
	}
	auto predicted_bytes = SaturatingAdd(empty_result_bytes, row_payload_bytes);
	predicted_bytes = SaturatingAdd(predicted_bytes, row_delta);
	predicted_bytes = SaturatingAdd(predicted_bytes, next_count_bytes - zero_count_bytes);
	if (predicted_bytes > max_bytes) {
		throw QuackapiTypedRowsTooLarge("native typed rows and schema exceed quackapi_max_response_bytes");
	}
	row_payload_bytes = SaturatingAdd(row_payload_bytes, row_delta);
	rows.emplace_back(std::move(row));
}

void QuackapiTypedRowCollector::AppendChunk(const DataChunk &chunk) {
	if (chunk.ColumnCount() != column_count) {
		throw InvalidInputException("typed row chunk does not match the result schema");
	}
	for (idx_t row = 0; row < chunk.size(); row++) {
		vector<Value> values;
		values.reserve(chunk.ColumnCount());
		for (idx_t col = 0; col < chunk.ColumnCount(); col++) {
			values.emplace_back(chunk.GetValue(col, row));
		}
		AppendRow(std::move(values));
	}
}

QuackapiTypedResult QuackapiTypedRowCollector::Finish() {
	QuackapiTypedResult result;
	result.rows = Value::LIST(LogicalType::VARIANT(), std::move(rows));
	result.columns = TypedColumnsValue(row_type);
	if (NativeSerializedBytes(TypedResultForBudget(result.rows, result.columns)) > max_bytes) {
		throw QuackapiTypedRowsTooLarge("native typed rows and schema exceed quackapi_max_response_bytes");
	}
	return result;
}

string QuackapiMediaType(const string &content_type) {
	return StringUtil::Lower(QuackapiTrim(content_type.substr(0, content_type.find(';'))));
}

bool QuackapiIsJsonMediaType(const string &media) {
	return media == "application/json" || StringUtil::EndsWith(media, "+json");
}

string QuackapiTrim(const string &input) {
	idx_t begin = 0;
	idx_t end = input.size();
	while (begin < end && StringUtil::CharacterIsSpace(input[begin])) {
		begin++;
	}
	while (end > begin && (StringUtil::CharacterIsSpace(input[end - 1]) || input[end - 1] == ';')) {
		end--;
	}
	return input.substr(begin, end - begin);
}

bool QuackapiExecRouteParam(const string &handler_sql, string &param_name) {
	auto handler = QuackapiTrim(handler_sql);
	if (handler.empty() || handler[0] != '$') {
		return false;
	}
	auto name = handler.substr(1);
	if (!QuackapiIsParameterName(name) || StringUtil::StartsWith(StringUtil::Lower(name), "claims_")) {
		return false;
	}
	param_name = name;
	return true;
}

// No space where SQL writes none, so the clause grammar sees `f(x)`, `t.c`, `x::int`, `VARCHAR[]`, `$sql`.
static bool JoinsWithoutSpace(const string &previous, const string &next) {
	if (previous == "(" || previous == "[" || previous == "." || previous == "::" || previous == "$") {
		return true;
	}
	return next == ")" || next == "]" || next == "," || next == "." || next == "::";
}

static bool IsStatementEnd(TokenType type) {
	return type == TokenType::TERMINATOR || type == TokenType::END_OF_INPUT ||
	       type == TokenType::END_OF_INPUT_AUTOCOMPLETE;
}

bool QuackapiTokensToSql(const vector<SimpleToken> &tokens, idx_t &statement_tokens, string &sql, string &error) {
	sql.clear();
	vector<idx_t> starts;
	idx_t count = 0;
	while (count < tokens.size() && !IsStatementEnd(tokens[count].type)) {
		auto &token = tokens[count];
		if (count > 0) {
			auto &previous = tokens[count - 1];
			// A string after a string is concatenated only across a newline, which the token view does not
			// carry - rebuilding either way could change what the statement means.
			if (previous.type == TokenType::STRING_LITERAL && token.type == TokenType::STRING_LITERAL &&
			    StringUtil::StartsWith(token.text, "'")) {
				error = "quackapi cannot rebuild adjacent string literals " + previous.text + " " + token.text +
				        " - join them with || or put them in one literal";
				return false;
			}
			if (!JoinsWithoutSpace(previous.text, token.text)) {
				sql += " ";
			}
		}
		starts.push_back(sql.size());
		sql += token.text;
		count++;
	}
	// The rebuilt text must tokenize back into exactly these tokens, or a literal or operator moved.
	auto retokenized = Parser::Tokenize(sql);
	bool same = retokenized.size() == starts.size();
	for (idx_t i = 0; same && i < starts.size(); i++) {
		same = retokenized[i].start == starts[i];
	}
	if (!same) {
		error = "quackapi could not rebuild the statement from its tokens without changing them: " + sql;
		return false;
	}
	statement_tokens = count;
	return true;
}

ParserExtensionParseResult QuackapiParseTokens(ParserExtensionInfo *info, const vector<SimpleToken> &tokens,
                                               quackapi_string_parse_t parse) {
	idx_t statement_tokens = 0;
	string sql;
	string error;
	if (!QuackapiTokensToSql(tokens, statement_tokens, sql, error)) {
		// Only claim the failure if the statement is one of ours.
		auto probe = parse(info, sql);
		if (probe.type == ParserExtensionResultType::DISPLAY_ORIGINAL_ERROR) {
			return ParserExtensionParseResult();
		}
		ParserExtensionParseResult result(error);
		result.consumed_tokens = -1;
		return result;
	}
	auto result = parse(info, sql);
	switch (result.type) {
	case ParserExtensionResultType::PARSE_SUCCESSFUL:
		// claim the terminator too, as a statement does
		result.consumed_tokens = NumericCast<int64_t>(MinValue<idx_t>(statement_tokens + 1, tokens.size()));
		break;
	case ParserExtensionResultType::DISPLAY_EXTENSION_ERROR:
		result.consumed_tokens = -1;
		break;
	default:
		result.consumed_tokens = 0;
		break;
	}
	return result;
}

string QuackapiJoinGroupPrefix(const string &prefix, const string &path) {
	if (prefix.empty() || prefix[0] != '/') {
		throw InvalidInputException("Group prefix must start with '/'");
	}
	string p = prefix;
	while (p.size() > 1 && p.back() == '/') {
		p.pop_back();
	}
	string r = path;
	if (r.empty()) {
		return p;
	}
	if (r[0] != '/') {
		r = "/" + r;
	}
	if (r == p || StringUtil::StartsWith(r, p + "/")) {
		throw InvalidInputException(
		    "Route path \"%s\" already starts with group prefix \"%s\" — omit the prefix or drop GROUP", path, prefix);
	}
	return p + r;
}

string QuackapiJsonEscape(const string &input) {
	string result;
	result.reserve(input.size() + 2);
	for (unsigned char c : input) {
		switch (c) {
		case '"':
			result += "\\\"";
			break;
		case '\\':
			result += "\\\\";
			break;
		case '\b':
			result += "\\b";
			break;
		case '\f':
			result += "\\f";
			break;
		case '\n':
			result += "\\n";
			break;
		case '\r':
			result += "\\r";
			break;
		case '\t':
			result += "\\t";
			break;
		default:
			if (c < 0x20) {
				char buf[8];
				snprintf(buf, sizeof(buf), "\\u%04x", c);
				result += buf;
			} else {
				result += static_cast<char>(c);
			}
		}
	}
	return result;
}

string QuackapiQuoteJson(const string &text) {
	return "\"" + QuackapiJsonEscape(text) + "\"";
}

string QuackapiSingleSlashes(const string &path) {
	string result;
	for (auto c : path) {
		if (c != '/' || result.empty() || result.back() != '/') {
			result += c;
		}
	}
	return result;
}

bool QuackapiHasDotSegment(const string &path) {
	const auto framed = "/" + StringUtil::Replace(path, "\\", "/") + "/";
	return StringUtil::Contains(framed, "/../") || StringUtil::Contains(framed, "/./");
}

vector<string> QuackapiSplitPath(const string &path) {
	vector<string> segments;
	// By hand, because every request does this and StringUtil::Split goes through a stream.
	idx_t start = 0;
	while (start < path.size()) {
		const auto end = std::min(path.find('/', start), path.size());
		if (end > start) {
			segments.push_back(path.substr(start, end - start));
		}
		start = end + 1;
	}
	return segments;
}

bool QuackapiIsWholeNumber(const LogicalType &type) {
	return type.IsIntegral() || type.id() == LogicalTypeId::BIGNUM;
}

bool QuackapiMethodHasBody(const string &method) {
	return method == "POST" || method == "PUT" || method == "PATCH";
}

unique_ptr<QueryResult> QuackapiChecked(unique_ptr<QueryResult> result) {
	if (result->HasError()) {
		result->ThrowError();
	}
	return result;
}

vector<vector<Value>> QuackapiRows(QueryResult &result) {
	vector<vector<Value>> rows(result.RowCount());
	for (idx_t row = 0; row < rows.size(); row++) {
		for (idx_t column = 0; column < result.ColumnCount(); column++) {
			rows[row].push_back(result.Collection().GetValue(column, row));
		}
	}
	return rows;
}

void QuackapiCallPerRow(DataChunk &args, ExpressionState &state, Vector &result, idx_t required,
                        Value (*call)(DatabaseInstance &db, const vector<Value> &arguments)) {
	auto &db = *state.GetContext().db;
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		state.GetContext().InterruptCheck();
		vector<Value> arguments;
		bool missing = false;
		for (idx_t column = 0; column < args.ColumnCount(); column++) {
			arguments.push_back(args.data[column].GetValue(row));
			missing = missing || (column < required && arguments.back().IsNull());
		}
		result.SetValue(row, missing ? Value(result.GetType()) : call(db, arguments));
	}
}

Value QuackapiTextOrNull(const string &text) {
	return text.empty() ? Value(LogicalType::VARCHAR) : Value(text);
}

Value QuackapiTextList(const vector<string> &texts) {
	return Value::LIST(LogicalType::VARCHAR, vector<Value>(texts.begin(), texts.end()));
}

Value QuackapiTextMap(const vector<std::pair<string, string>> &pairs) {
	vector<Value> keys, values;
	for (auto &pair : pairs) {
		keys.emplace_back(QuackapiValidUtf8(pair.first));
		values.emplace_back(QuackapiValidUtf8(pair.second));
	}
	return Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(keys), std::move(values));
}

string QuackapiWithoutConnection(string error) {
	for (auto marker : {"Unable to connect to Postgres at ", "Failed to connect to MySQL database with parameters "}) {
		auto start = error.find(marker);
		if (start == string::npos) {
			continue;
		}
		start += strlen(marker);
		if (error.compare(start, 8, "(hidden)") == 0) {
			continue;
		}
		// A password can hold a quote, so up to the last place that can be the end of the string.
		const auto end = error.rfind("\": ");
		error.replace(start, end == string::npos || end < start ? string::npos : end + 1 - start, "(hidden)");
	}
	return error;
}

string QuackapiWithoutSql(const string &message) {
	auto result = QuackapiWithoutConnection(message.substr(0, message.find("\nLINE ")));
	StringUtil::RTrim(result);
	// The extensions for other databases quote what they sent: Failed to execute query "SELECT ...": no such table.
	const auto query = result.find(" query \"");
	const auto end = result.rfind("\": ");
	if (query != string::npos && end != string::npos && end > query) {
		result.erase(query + 6, end + 1 - (query + 6));
	}
	return result;
}

bool QuackapiPathCapture(const string &segment, string &name, bool &rest) {
	rest = false;
	if (!segment.empty() && segment[0] == ':') {
		name = segment.substr(1);
		return true;
	}
	if (segment.size() < 2 || segment.front() != '{' || segment.back() != '}') {
		return false;
	}
	name = segment.substr(1, segment.size() - 2);
	const string suffix = ":path";
	if (name.size() > suffix.size() && StringUtil::EndsWith(name, suffix)) {
		name.resize(name.size() - suffix.size());
		rest = true;
	}
	return true;
}

bool QuackapiIsParameterName(const string &name) {
	for (auto c : name) {
		if (!StringUtil::CharacterIsAlphaNumeric(c) && c != '_') {
			return false;
		}
	}
	return !name.empty() && !StringUtil::CharacterIsDigit(name[0]);
}

//! What to write instead of a capture with a type, as other frameworks have it.
static string TypedCaptureMessage(const string &name) {
	static const case_insensitive_map_t<string> TYPES = {
	    {"int", "INTEGER"}, {"float", "DOUBLE"}, {"str", "VARCHAR"}, {"uuid", "UUID"}};
	const auto colon = name.find(':');
	const auto type = TYPES.find(name.substr(colon + 1));
	const auto bare = name.substr(0, colon);
	return "{" + name + "} is not supported: write {" + bare + "} and PARAM " + bare + " " +
	       (type == TYPES.end() ? "with a DuckDB type" : type->second);
}

bool QuackapiCheckPath(const string &pattern) {
	if (pattern.find_first_of("?#") != string::npos) {
		throw InvalidInputException("A path ends before '?' and '#'; the handler reads a query parameter as $name: %s",
		                            pattern);
	}
	case_insensitive_set_t names;
	bool rest = false;
	for (auto &segment : StringUtil::Split(pattern, '/')) {
		if (segment.empty()) {
			continue;
		}
		if (rest) {
			throw InvalidInputException("{name:path} takes the rest of the path, so it must come last: %s", pattern);
		}
		string name;
		if (!QuackapiPathCapture(segment, name, rest)) {
			if (segment.find_first_of("{}") != string::npos) {
				throw InvalidInputException("A path parameter is a whole segment, as in /items/{id} or /items/:id: %s",
				                            pattern);
			}
			continue;
		}
		const auto colon = name.find(':');
		if (colon != string::npos && QuackapiIsParameterName(name.substr(0, colon))) {
			throw InvalidInputException("%s", TypedCaptureMessage(name));
		}
		if (!QuackapiIsParameterName(name)) {
			throw InvalidInputException("A path parameter is a whole segment with a name of letters, digits and _, as "
			                            "in /items/{id} or /items/:id: %s",
			                            pattern);
		}
		if (!names.insert(name).second) {
			throw InvalidInputException("The path has two parameters called {%s}: %s", name, pattern);
		}
	}
	return !names.empty();
}

vector<string> QuackapiNames(const vector<Identifier> &names) {
	vector<string> result;
	result.reserve(names.size());
	for (auto &identifier : names) {
		auto &name = identifier.GetIdentifierName();
		auto unique = name;
		// "a" and "A" are two keys in JSON, so both keep their name. A control column is not part of the answer.
		for (idx_t i = 1; std::find(result.begin(), result.end(), unique) != result.end(); i++) {
			if (QuackapiControlColumns::IsControl(name)) {
				break;
			}
			unique = name + "_" + std::to_string(i);
		}
		result.push_back(std::move(unique));
	}
	return result;
}

string QuackapiEscapeAddress(const string &address) {
	string result;
	for (auto c : address) {
		const auto byte = static_cast<unsigned char>(c);
		if (byte <= 0x20 || byte >= 0x7f || strchr("\"<>\\^`{|}", c)) {
			result += StringUtil::Format("%%%02X", static_cast<int>(byte));
		} else {
			result += c;
		}
	}
	return result;
}

} // namespace duckdb
