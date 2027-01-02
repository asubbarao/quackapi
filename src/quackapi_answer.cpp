#include "quackapi_answer.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "quackapi_middleware.hpp"
#include "quackapi_row_writer.hpp"
#include "quackapi_util.hpp"

#include <cstring>

namespace duckdb {

namespace {

constexpr const char *STATUS_KEY = "quackapi_status";
constexpr const char *BODY_KEY = "quackapi_body";
//! An error keeps its details in an unordered map, so header names carry their position.
constexpr const char *HEADER_KEY = "quackapi_header_";

//! httplib drops a header with a line break without a word, so a sign-in would lose its cookie.
string OneLine(const char *column, const Value &value) {
	auto text = value.ToString();
	if (text.find_first_of("\r\n") != string::npos) {
		throw InvalidInputException("quackapi: the column %s must not have a line break in it", column);
	}
	return text;
}

//! A list gives the header once for each element. NULL leaves it out.
void AddHeader(const string &name, const Value &value, vector<std::pair<string, string>> &headers) {
	if (value.IsNull()) {
		return;
	}
	const auto type = value.type().id();
	if (type == LogicalTypeId::LIST || type == LogicalTypeId::ARRAY) {
		for (auto &element :
		     type == LogicalTypeId::LIST ? ListValue::GetChildren(value) : ArrayValue::GetChildren(value)) {
			AddHeader(name, element, headers);
		}
		return;
	}
	auto text = value.ToString();
	if (value.type().IsNested() || !QuackapiIsSafeResponseHeader(name, text)) {
		throw InvalidInputException("quackapi: a handler cannot set the response header \"%s\" to this value", name);
	}
	headers.emplace_back(name, std::move(text));
}

//! Name and value pairs of a MAP or a STRUCT.
vector<std::pair<string, string>> HeaderPairs(const Value &value) {
	vector<std::pair<string, string>> pairs;
	if (value.IsNull()) {
		return pairs;
	}
	if (value.type().id() == LogicalTypeId::MAP) {
		for (auto &entry : MapValue::GetChildren(value)) {
			auto &fields = StructValue::GetChildren(entry);
			AddHeader(fields[0].ToString(), fields[1], pairs);
		}
		return pairs;
	}
	if (value.type().id() == LogicalTypeId::STRUCT) {
		auto &fields = StructValue::GetChildren(value);
		for (idx_t i = 0; i < fields.size(); i++) {
			AddHeader(StructType::GetChildName(value.type(), i).GetIdentifierName(), fields[i], pairs);
		}
		return pairs;
	}
	throw InvalidInputException("quackapi: response headers must be a MAP or a STRUCT, not %s",
	                            value.type().ToString());
}

void QuackapiErrorFunction(DataChunk &args, ExpressionState &, Vector &) {
	if (args.size() == 0) {
		return;
	}
	auto status = args.GetValue(0, 0);
	if (status.IsNull() || status.GetValue<int32_t>() < 400 || status.GetValue<int32_t>() > 599) {
		throw InvalidInputException("quackapi_error expects a status from 400 to 599, got %s", status.ToString());
	}
	auto detail = args.GetValue(1, 0);
	unordered_map<string, string> extra;
	extra[STATUS_KEY] = status.ToString();
	extra[BODY_KEY] = "{\"detail\":" + QuackapiValueToJson(detail) + "}";
	if (args.ColumnCount() > 2) {
		idx_t position = 0;
		for (auto &header : HeaderPairs(args.GetValue(2, 0))) {
			extra[HEADER_KEY + std::to_string(position++)] = header.first + ":" + header.second;
		}
	}
	throw InvalidInputException(extra, "HTTP " + status.ToString() + ": " + detail.ToString());
}

string FieldBody(const string &column, const string &message, const string &type) {
	string loc = "\"body\"";
	if (!column.empty()) {
		loc += ",\"" + QuackapiJsonEscape(column) + "\"";
	}
	return "{\"detail\":[{\"loc\":[" + loc + "],\"msg\":\"" + QuackapiJsonEscape(message) + "\",\"type\":\"" + type +
	       "\"}]}";
}

} // namespace

string QuackapiDetailBody(const string &detail) {
	return "{\"detail\":\"" + QuackapiJsonEscape(detail) + "\"}";
}

void QuackapiThrowAnswer(int status, const string &detail) {
	unordered_map<string, string> extra;
	extra[STATUS_KEY] = std::to_string(status);
	extra[BODY_KEY] = QuackapiDetailBody(detail);
	throw InvalidInputException(extra, "HTTP " + std::to_string(status) + ": " + detail);
}

//! Whether the message says that a column may not be NULL, and which one.
static bool IsMissingValue(const string &message, const string &lower, bool constraint, string &column) {
	if (StringUtil::StartsWith(lower, "not null constraint failed: ") ||
	    (constraint && StringUtil::Contains(lower, "not null constraint failed"))) {
		// DuckDB and SQLite: "NOT NULL constraint failed: table.column", where a name that is also a keyword has
		// quotes.
		if (message.back() == '"') {
			auto start = message.rfind(".\"");
			column = start == string::npos ? string() : message.substr(start + 2, message.size() - start - 3);
			column = StringUtil::Replace(column, "\"\"", "\"");
		} else {
			auto dot = message.rfind('.');
			column = dot == string::npos ? string() : message.substr(dot + 1);
		}
		return true;
	}
	// Postgres, then the two of MySQL.
	static constexpr const char *AROUND_NAME[][2] = {{"null value in column \"", "\" of relation \""},
	                                                 {": column '", "' cannot be null"},
	                                                 {": field '", "' doesn't have a default value"}};
	for (auto &around : AROUND_NAME) {
		const auto before = lower.find(around[0]);
		const auto start = before + strlen(around[0]);
		const auto end = before == string::npos ? string::npos : lower.find(around[1], start);
		if (end != string::npos) {
			column = message.substr(start, end - start);
			return true;
		}
	}
	return false;
}

bool QuackapiAnswerForError(const ErrorData &error, QuackapiErrorAnswer &answer, bool hide_message) {
	auto &extra = error.ExtraInfo();
	auto status = extra.find(STATUS_KEY);
	if (status != extra.end()) {
		answer.status = std::stoi(status->second);
		answer.body = extra.at(BODY_KEY);
		for (idx_t position = 0;; position++) {
			auto header = extra.find(HEADER_KEY + std::to_string(position));
			if (header == extra.end()) {
				break;
			}
			auto colon = header->second.find(':');
			answer.headers.emplace_back(header->second.substr(0, colon), header->second.substr(colon + 1));
		}
		return true;
	}

	// DuckDB raises a constraint error; those of Postgres, MySQL and SQLite come back as text from their extensions.
	const auto message = QuackapiWithoutSql(error.RawMessage());
	auto lower = StringUtil::Lower(message);
	const bool constraint = error.Type() == ExceptionType::CONSTRAINT;
	if ((constraint && (StringUtil::Contains(lower, "duplicate key") || StringUtil::Contains(lower, "foreign key"))) ||
	    StringUtil::Contains(lower, "violates unique constraint") ||
	    StringUtil::Contains(lower, "violates foreign key constraint") ||
	    StringUtil::Contains(lower, "violates exclusion constraint") ||
	    (StringUtil::Contains(lower, ": duplicate entry '") && StringUtil::Contains(lower, "' for key '")) ||
	    StringUtil::Contains(lower, " row: a foreign key constraint fails (") ||
	    StringUtil::StartsWith(lower, "unique constraint failed: ")) {
		answer.status = 409;
		// DuckDB's last sentence sends the reader to its own documentation.
		const auto hint = message.find(" If this is an unexpected constraint violation");
		if (hide_message) {
			answer.body = QuackapiDetailBody("This conflicts with data that is already there");
		} else if (hint == string::npos || !StringUtil::Contains(lower, "still referenced")) {
			answer.body = QuackapiDetailBody(message);
		} else {
			answer.body =
			    QuackapiDetailBody(message.substr(0, hint) +
			                       " DuckDB refuses UPDATE ... RETURNING on such a row too: leave out RETURNING and "
			                       "SELECT the row in the next statement");
		}
		return true;
	}
	string column;
	if (IsMissingValue(message, lower, constraint, column)) {
		answer.status = 422;
		answer.body = FieldBody(column, hide_message ? "Input should not be null" : message, "not_null");
		return true;
	}
	if ((constraint && StringUtil::Contains(lower, "check constraint failed")) ||
	    StringUtil::Contains(lower, "violates check constraint") ||
	    (StringUtil::Contains(lower, ": check constraint '") && StringUtil::Contains(lower, "' is violated")) ||
	    StringUtil::StartsWith(lower, "check constraint failed: ")) {
		answer.status = 422;
		answer.body = FieldBody(string(), hide_message ? "A value is not allowed" : message, "value_error");
		return true;
	}
	return false;
}

bool QuackapiControlColumns::IsControl(const string &name) {
	auto lower = StringUtil::Lower(name);
	return lower == "location" || lower == "set_cookie" || lower == "set-cookie" || lower == "response_status" ||
	       lower == "response_headers";
}

ResponseMode ResponseModeFor(const vector<string> &names) {
	if (names.size() != 1) {
		return ResponseMode::JSON;
	}
	auto lower = StringUtil::Lower(names[0]);
	if (lower == "html") {
		return ResponseMode::HTML;
	}
	if (lower == "text") {
		return ResponseMode::TEXT;
	}
	return ResponseMode::JSON;
}

ResponseMode ResponseModeFor(const vector<string> &names, const vector<idx_t> &data_columns) {
	return data_columns.size() == 1 ? ResponseModeFor({names[data_columns[0]]}) : ResponseMode::JSON;
}

const char *ResponseModeContentType(ResponseMode mode) {
	switch (mode) {
	case ResponseMode::HTML:
		return "text/html; charset=utf-8";
	case ResponseMode::TEXT:
		return "text/plain; charset=utf-8";
	default:
		return "application/json";
	}
}

QuackapiControlColumns::QuackapiControlColumns(const vector<string> &names)
    : location_col(names.size()), status_col(names.size()), headers_col(names.size()) {
	for (idx_t col = 0; col < names.size(); col++) {
		if (!IsControl(names[col])) {
			data_columns.push_back(col);
			continue;
		}
		any = true;
		auto lower = StringUtil::Lower(names[col]);
		if (lower == "location") {
			location_col = col;
		} else if (lower == "response_status") {
			status_col = col;
		} else if (lower == "response_headers") {
			headers_col = col;
		} else {
			set_cookie_cols.push_back(col);
		}
	}
}

void QuackapiControlColumns::Read(const DataChunk &chunk, idx_t row) {
	const auto count = chunk.ColumnCount();
	if (location_col < count && !has_location) {
		auto value = chunk.GetValue(location_col, row);
		if (!value.IsNull() && !value.ToString().empty()) {
			headers.emplace_back("Location", QuackapiEscapeAddress(OneLine("location", value)));
			has_location = true;
		}
	}
	for (auto col : set_cookie_cols) {
		if (col < count) {
			AddHeader("Set-Cookie", chunk.GetValue(col, row), headers);
		}
	}
	if (status_col < count && status == 0) {
		auto value = chunk.GetValue(status_col, row);
		if (!value.IsNull()) {
			auto number = value.DefaultTryCastAs(LogicalType::INTEGER);
			if (!number || number->GetValue<int32_t>() < 200 || number->GetValue<int32_t>() > 599) {
				throw InvalidInputException("quackapi: response_status must be from 200 to 599, got %s",
				                            value.ToString());
			}
			status = number->GetValue<int32_t>();
		}
	}
	if (headers_col < count && !has_headers) {
		auto value = chunk.GetValue(headers_col, row);
		has_headers = !value.IsNull();
		for (auto &header : HeaderPairs(value)) {
			headers.push_back(std::move(header));
		}
	}
}

void RegisterQuackapiErrorFunction(ExtensionLoader &loader) {
	ScalarFunctionSet set("quackapi_error");
	for (auto &arguments : {vector<LogicalType> {LogicalType::INTEGER, LogicalType::ANY},
	                        vector<LogicalType> {LogicalType::INTEGER, LogicalType::ANY, LogicalType::ANY}}) {
		// SQLNULL, so that it fits in any CASE or coalesce().
		ScalarFunction function(arguments, LogicalType::SQLNULL, QuackapiErrorFunction);
		function.SetVolatile();
		function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
		set.AddFunction(function);
	}
	RegisterFallible(loader, set);
}

} // namespace duckdb
