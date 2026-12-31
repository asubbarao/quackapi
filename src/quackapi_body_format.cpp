#include "quackapi_body_format.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "quackapi_arrow.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_state.hpp"
#include "quackapi_type_issue.hpp"
#include "quackapi_upload.hpp"
#include "quackapi_util.hpp"
#include "quackapi_yyjson.hpp"

#include <algorithm>
#include <cstring>

namespace duckdb {

namespace {

struct FormatInfo {
	QuackapiBodyFormat format;
	const char *name;
	//! The first one is the one to document.
	vector<const char *> media;
};

const vector<FormatInfo> &Formats() {
	static const vector<FormatInfo> formats {
	    {QuackapiBodyFormat::ARROW, "ARROW", {QUACKAPI_ARROW_STREAM_TYPE}},
	    {QuackapiBodyFormat::CSV, "CSV", {"text/csv", "application/csv"}},
	    {QuackapiBodyFormat::NDJSON,
	     "NDJSON",
	     {"application/x-ndjson", "application/ndjson", "application/jsonl", "application/x-jsonlines",
	      "application/jsonlines"}},
	    {QuackapiBodyFormat::PARQUET,
	     "PARQUET",
	     {"application/vnd.apache.parquet", "application/x-parquet", "application/parquet"}}};
	return formats;
}

const FormatInfo &Info(QuackapiBodyFormat format) {
	return Formats()[static_cast<idx_t>(format)];
}

constexpr idx_t MAX_ISSUES = 10;
//! The first line of a CSV file, with the names of its columns.
constexpr idx_t MAX_HEADER_BYTES = idx_t(1) << 20;
//! What DuckDB reads as one object at most.
constexpr idx_t MAX_LINE_BYTES = idx_t(16) << 20;

string At(idx_t line, const string &column = string()) {
	return "[\"body\"," + std::to_string(line) + (column.empty() ? "" : ",\"" + QuackapiJsonEscape(column) + "\"") +
	       "]";
}

QuackapiValidationIssue Whole(const string &message, const string &type) {
	return {"[\"body\"]", message, type};
}

//! The declared columns that the body does not have, and those that it has twice.
vector<QuackapiValidationIssue> CheckNames(const vector<QuackapiBodyColumn> &columns, const vector<string> &names) {
	vector<QuackapiValidationIssue> issues;
	for (auto &column : columns) {
		const auto count = std::count_if(names.begin(), names.end(),
		                                 [&](const string &name) { return StringUtil::CIEquals(name, column.name); });
		const auto loc = "[\"body\",\"" + QuackapiJsonEscape(column.name) + "\"]";
		if (count == 0) {
			issues.push_back({loc, "Field required", "missing"});
		} else if (count > 1) {
			issues.push_back({loc, "The body has more than one column of this name", "value_error"});
		}
	}
	return issues;
}

LogicalType TypeOf(Connection &connection, const QuackapiBodyColumn &column) {
	auto prepared = connection.Prepare("SELECT NULL::" + column.type);
	return prepared->HasError() ? LogicalType::VARCHAR : prepared->GetTypes()[0];
}

string CountColumns(const vector<QuackapiBodyColumn> &columns) {
	string sql = "SELECT ";
	for (idx_t i = 0; i < columns.size(); i++) {
		sql += (i ? ", count(" : "count(") + QuackapiQuoteIdentifier(columns[i].name) + ")";
	}
	return sql;
}

void StopWhenInterrupted(const ErrorData &error) {
	if (error.Type() == ExceptionType::INTERRUPT || error.Type() == ExceptionType::FATAL) {
		error.Throw();
	}
}

//! Reads the file in pieces, until `next` returns false.
void ReadPieces(const string &path, const std::function<bool(const char *, idx_t)> &next) {
	auto fs = FileSystem::CreateLocal();
	auto handle = fs->OpenFile(path, FileOpenFlags::FILE_FLAGS_READ);
	vector<char> buffer(idx_t(1) << 18);
	while (true) {
		const auto count = handle->Read(buffer.data(), buffer.size());
		if (count <= 0 || !next(buffer.data(), NumericCast<idx_t>(count))) {
			return;
		}
	}
}

//! The number after `before` in a message, or 0.
idx_t NumberAfter(const string &message, const string &before) {
	const auto at = message.find(before);
	idx_t number = 0;
	for (idx_t i = at == string::npos ? message.size() : at + before.size();
	     i < message.size() && StringUtil::CharacterIsDigit(message[i]) && number < NumericLimits<uint32_t>::Maximum();
	     i++) {
		number = number * 10 + static_cast<idx_t>(message[i] - '0');
	}
	return number;
}

} // namespace

//===--------------------------------------------------------------------===//
// Names
//===--------------------------------------------------------------------===//

bool QuackapiConsumeBodyFormats(string &rest, vector<QuackapiBodyFormat> &formats, string &error) {
	auto next = [&]() {
		for (auto &info : Formats()) {
			const string name = info.name;
			// The columns, or a comma, may follow without a space.
			if (StringUtil::StartsWith(StringUtil::Upper(rest), name) &&
			    (rest.size() == name.size() ||
			     !(StringUtil::CharacterIsAlphaNumeric(rest[name.size()]) || rest[name.size()] == '_'))) {
				rest = QuackapiTrim(rest.substr(name.size()));
				if (std::find(formats.begin(), formats.end(), info.format) != formats.end()) {
					error = "BODY " + name + " specified more than once";
				}
				formats.push_back(info.format);
				return true;
			}
		}
		return false;
	};
	if (!next()) {
		return false;
	}
	while (error.empty() && StringUtil::StartsWith(rest, ",")) {
		rest = QuackapiTrim(rest.substr(1));
		if (!next()) {
			error = "BODY: expected ARROW, CSV, NDJSON or PARQUET after the comma";
		}
	}
	return true;
}

string QuackapiWriteBodyFormats(const vector<QuackapiBodyFormat> &formats) {
	return StringUtil::Join(formats, ", ", [](QuackapiBodyFormat format) { return string(Info(format).name); });
}

vector<QuackapiBodyFormat> QuackapiBodyFormats(const QuackapiRoute &route) {
	vector<QuackapiBodyFormat> formats;
	auto text = route.body_formats;
	string error;
	if (route.body_rows && !QuackapiConsumeBodyFormats(text, formats, error)) {
		// Saved before there were others.
		formats.push_back(QuackapiBodyFormat::ARROW);
	}
	return formats;
}

const char *QuackapiBodyMediaType(QuackapiBodyFormat format) {
	return Info(format).media[0];
}

string QuackapiBodyClause(const QuackapiRoute &route) {
	return "BODY " + QuackapiWriteBodyFormats(QuackapiBodyFormats(route));
}

bool QuackapiFindBodyFormat(const QuackapiRoute &route, const string &media, QuackapiBodyFormat &format) {
	for (auto candidate : QuackapiBodyFormats(route)) {
		auto &types = Info(candidate).media;
		if (candidate == QuackapiBodyFormat::ARROW ? QuackapiIsArrowMediaType(media)
		                                           : std::any_of(types.begin(), types.end(), [&](const char *type) {
			                                             return StringUtil::CIEquals(media, type);
		                                             })) {
			format = candidate;
			return true;
		}
	}
	return false;
}

bool QuackapiBodyNeedsFile(const QuackapiRoute &route) {
	if (!route.body_rows || route.body_formats.empty()) {
		return false;
	}
	const auto formats = QuackapiBodyFormats(route);
	return std::any_of(formats.begin(), formats.end(),
	                   [](QuackapiBodyFormat format) { return format != QuackapiBodyFormat::ARROW; });
}

//===--------------------------------------------------------------------===//
// Before the rows
//===--------------------------------------------------------------------===//

QuackapiFileBody::QuackapiFileBody(shared_ptr<QuackapiReceivedFile> file_p, QuackapiBodyFormat format_p)
    : file(std::move(file_p)), format(format_p) {
}

vector<QuackapiValidationIssue> QuackapiFileBody::Open(Connection &connection,
                                                       const vector<QuackapiBodyColumn> &columns, idx_t max_values) {
	switch (format) {
	case QuackapiBodyFormat::CSV:
		return OpenCsv(columns);
	case QuackapiBodyFormat::NDJSON:
		return OpenNdjson();
	default:
		return OpenParquet(connection, columns, max_values);
	}
}

//! Reads the first record of a CSV file (RFC 4180). False when it has no end within the limit.
static bool ReadCsvHeader(const string &path, vector<string> &names) {
	string name;
	bool quoted = false;
	bool quote_ended = false;
	bool done = false;
	bool any = false;
	idx_t read = 0;
	ReadPieces(path, [&](const char *data, idx_t size) {
		for (idx_t i = 0; i < size && !done; i++) {
			const char c = data[i];
			if (quoted) {
				if (c == '"') {
					quoted = false;
					quote_ended = true;
				} else {
					name += c;
				}
				continue;
			}
			if (c == '"' && (name.empty() || quote_ended || name == "\xEF\xBB\xBF")) {
				if (quote_ended) {
					// Two quotes stand for one.
					name += c;
				} else if (!name.empty()) {
					name.clear();
				}
				quoted = true;
				quote_ended = false;
				any = true;
				continue;
			}
			if (c == '\n' || c == '\r') {
				done = true;
			} else if (c == ',') {
				names.push_back(std::move(name));
				name.clear();
				any = true;
			} else {
				name += c;
				any = true;
			}
			quote_ended = false;
		}
		read += size;
		return !done && read < MAX_HEADER_BYTES;
	});
	if (quoted || (!done && read >= MAX_HEADER_BYTES)) {
		return false;
	}
	if (any) {
		names.push_back(std::move(name));
		if (StringUtil::StartsWith(names[0], "\xEF\xBB\xBF")) {
			names[0].erase(0, 3);
		}
	}
	return true;
}

vector<QuackapiValidationIssue> QuackapiFileBody::OpenCsv(const vector<QuackapiBodyColumn> &columns) {
	if (!ReadCsvHeader(file->path, header)) {
		return {Whole("The first line of the CSV data could not be read", "csv_invalid")};
	}
	if (header.empty()) {
		return {Whole("The CSV data has no first line with the names of its columns", "csv_invalid")};
	}
	return CheckNames(columns, header);
}

//! Values nested too deeply would overflow the stack of what reads them later.
vector<QuackapiValidationIssue> QuackapiFileBody::OpenNdjson() {
	vector<QuackapiValidationIssue> issues;
	idx_t line = 1;
	idx_t depth = 0;
	bool in_string = false;
	bool escaped = false;
	ReadPieces(file->path, [&](const char *data, idx_t size) {
		for (idx_t i = 0; i < size; i++) {
			const char c = data[i];
			if (c == '\n') {
				line++;
				depth = 0;
				in_string = false;
				escaped = false;
			} else if (in_string) {
				if (escaped) {
					escaped = false;
				} else if (c == '\\') {
					escaped = true;
				} else if (c == '"') {
					in_string = false;
				}
			} else if (c == '"') {
				in_string = true;
			} else if (c == '{' || c == '[') {
				if (++depth > QUACKAPI_MAX_JSON_NESTING) {
					issues.push_back(
					    {At(line),
					     "JSON is nested more than " + std::to_string(QUACKAPI_MAX_JSON_NESTING) + " levels deep",
					     "json_invalid"});
					return false;
				}
			} else if ((c == '}' || c == ']') && depth > 0) {
				depth--;
			}
		}
		return true;
	});
	return issues;
}

vector<QuackapiValidationIssue>
QuackapiFileBody::OpenParquet(Connection &connection, const vector<QuackapiBodyColumn> &columns, idx_t max_values) {
	auto invalid = [](const ErrorData &error) {
		StopWhenInterrupted(error);
		return vector<QuackapiValidationIssue> {Whole("The body is not valid Parquet data", "parquet_invalid")};
	};
	auto scan = connection.Prepare("SELECT * FROM " + ScanSql(columns));
	if (scan->HasError()) {
		return invalid(scan->GetErrorObject());
	}
	auto names = QuackapiNames(scan->GetNames());
	auto issues = CheckNames(columns, names);
	if (!issues.empty()) {
		return issues;
	}
	// A few bytes can stand for any number of equal values, so the size of the file does not bound the rows.
	auto count = connection.Query("SELECT coalesce(sum(row_group_num_rows), 0)::HUGEINT FROM parquet_metadata(" +
	                              QuackapiQuoteLiteral(file->path) + ") WHERE column_id = 0");
	if (count->HasError()) {
		return invalid(count->GetErrorObject());
	}
	auto chunk = count->Fetch();
	const auto rows = chunk && chunk->size() > 0 ? chunk->GetValue(0, 0).GetValue<hugeint_t>() : hugeint_t(0);
	if (rows > hugeint_t(NumericCast<int64_t>(max_values / MaxValue<idx_t>(columns.size(), 1)))) {
		return {Whole("The body holds more values than the limit of " + std::to_string(max_values) + " bytes allows",
		              "too_long")};
	}
	return {};
}

//===--------------------------------------------------------------------===//
// The rows
//===--------------------------------------------------------------------===//

string QuackapiFileBody::ScanSql(const vector<QuackapiBodyColumn> &columns) const {
	const auto path = QuackapiQuoteLiteral(file->path);
	auto entry = [](const string &name, const string &type) {
		return QuackapiQuoteLiteral(name) + ": " + QuackapiQuoteLiteral(type);
	};
	vector<string> types;
	switch (format) {
	case QuackapiBodyFormat::CSV:
		for (idx_t i = 0; i < header.size(); i++) {
			auto column = std::find_if(columns.begin(), columns.end(), [&](const QuackapiBodyColumn &column) {
				return StringUtil::CIEquals(column.name, header[i]);
			});
			if (column != columns.end()) {
				types.push_back(entry(column->name, column->type));
				continue;
			}
			// Two columns that nobody asked for may have the same name, or none.
			auto unused = "unused_" + std::to_string(i);
			while (std::any_of(columns.begin(), columns.end(), [&](const QuackapiBodyColumn &column) {
				return StringUtil::CIEquals(column.name, unused);
			})) {
				unused += "_";
			}
			types.push_back(entry(unused, "VARCHAR"));
		}
		return "read_csv(" + path + ", columns = {" + StringUtil::Join(types, ", ") +
		       "}, header = true, auto_detect = false, delim = ',', quote = '\"', escape = '\"', strict_mode = true, "
		       "compression = 'none', hive_partitioning = false)";
	case QuackapiBodyFormat::NDJSON:
		for (auto &column : columns) {
			types.push_back(entry(column.name, column.type));
		}
		return "read_json(" + path + ", columns = {" + StringUtil::Join(types, ", ") +
		       "}, format = 'newline_delimited', compression = 'none', hive_partitioning = false)";
	default:
		return "read_parquet(" + path + ", hive_partitioning = false)";
	}
}

vector<QuackapiValidationIssue> QuackapiFileBody::FindBadRows(Connection &connection,
                                                              const vector<QuackapiBodyColumn> &columns) const {
	switch (format) {
	case QuackapiBodyFormat::CSV:
		return BadCsvRows(connection, columns);
	case QuackapiBodyFormat::NDJSON:
		return BadNdjsonRows(connection, columns);
	default:
		return BadParquetRows(connection, columns);
	}
}

vector<QuackapiValidationIssue> QuackapiFileBody::BadCsvRows(Connection &connection,
                                                             const vector<QuackapiBodyColumn> &columns) const {
	auto scan = ScanSql(columns);
	scan.insert(scan.size() - 1, ", store_rejects = true, rejects_limit = 1000");
	auto read = connection.Query(CountColumns(columns) + " FROM " + scan);
	if (read->HasError()) {
		StopWhenInterrupted(read->GetErrorObject());
		const auto line = NumberAfter(read->GetError(), "CSV Error on Line: ");
		return {line == 0 ? Whole("The CSV data could not be read", "csv_invalid")
		                  : QuackapiValidationIssue {At(line), "The line could not be read", "csv_invalid"}};
	}
	auto rejects = connection.Query("SELECT line::BIGINT, column_name, error_type::VARCHAR, error_message FROM "
	                                "reject_errors ORDER BY line, column_idx LIMIT " +
	                                std::to_string(MAX_ISSUES));
	if (rejects->HasError()) {
		StopWhenInterrupted(rejects->GetErrorObject());
		return {};
	}
	vector<QuackapiValidationIssue> issues;
	while (auto chunk = rejects->Fetch()) {
		if (chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			const auto line = NumericCast<idx_t>(chunk->GetValue(0, row).GetValue<int64_t>());
			const auto name = chunk->GetValue(1, row).IsNull() ? string() : chunk->GetValue(1, row).ToString();
			const auto kind = chunk->GetValue(2, row).ToString();
			if (kind == "CAST") {
				auto column = std::find_if(columns.begin(), columns.end(),
				                           [&](const QuackapiBodyColumn &column) { return column.name == name; });
				const auto text = chunk->GetValue(3, row).ToString();
				const auto from = text.find("Could not convert string \"");
				const auto to = text.rfind("\" to '");
				const auto start = from + strlen("Could not convert string \"");
				issues.push_back(QuackapiTypeIssue(
				    At(line, name), column == columns.end() ? LogicalType::VARCHAR : TypeOf(connection, *column),
				    QuackapiInputKind::TEXT,
				    from != string::npos && to != string::npos && to > start ? text.substr(start, to - start)
				                                                             : string()));
				continue;
			}
			const string message = kind == "MISSING COLUMNS"    ? "The line has fewer fields than the first line"
			                       : kind == "TOO MANY COLUMNS" ? "The line has more fields than the first line"
			                       : kind == "UNQUOTED VALUE"
			                           ? "A quoted value has no closing quote or goes on after it"
			                       : kind == "LINE SIZE OVER MAXIMUM"        ? "The line is too long"
			                       : StringUtil::StartsWith(kind, "INVALID") ? "The line is not valid UTF-8 text"
			                                                                 : "The line could not be read";
			issues.push_back({At(line), message, "csv_invalid"});
		}
	}
	return issues;
}

//! Calls `next` with each line and its number, until it returns false. False when a line is too long.
static bool ReadLines(const string &path, const std::function<bool(const string &, idx_t)> &next) {
	string line;
	idx_t number = 1;
	bool fits = true;
	bool more = true;
	ReadPieces(path, [&](const char *data, idx_t size) {
		const char *end = data + size;
		while (data < end) {
			auto line_end = static_cast<const char *>(memchr(data, '\n', NumericCast<idx_t>(end - data)));
			line.append(data, NumericCast<idx_t>((line_end ? line_end : end) - data));
			fits = line.size() <= MAX_LINE_BYTES;
			if (!fits || !line_end) {
				return fits;
			}
			more = next(line, number++);
			if (!more) {
				return false;
			}
			line.clear();
			data = line_end + 1;
		}
		return true;
	});
	if (fits && more && !line.empty()) {
		next(line, number);
	}
	return fits;
}

vector<QuackapiValidationIssue> QuackapiFileBody::BadNdjsonRows(Connection &connection,
                                                                const vector<QuackapiBodyColumn> &columns) const {
	auto read = connection.Query(CountColumns(columns) + " FROM " + ScanSql(columns));
	if (!read->HasError()) {
		return {};
	}
	StopWhenInterrupted(read->GetErrorObject());
	// DuckDB names the line. What is wrong with it is read again from the line itself.
	// Not for a line that is no JSON: there its number can be one too high.
	auto number = NumberAfter(read->GetError(), " in line ");
	const bool malformed =
	    number == 0 || StringUtil::StartsWith(read->GetError(), "Invalid Input Error: Malformed JSON");
	QuackapiJsonDocument document(nullptr, duckdb_yyjson::yyjson_doc_free);
	bool found_line = false;
	const bool fits = ReadLines(file->path, [&](const string &line, idx_t at) {
		if (line.find_first_not_of(" \t\r") == string::npos || (!malformed && at < number)) {
			return true;
		}
		if (at % 1024 == 0) {
			connection.context->BlockingInterruptCheck();
		}
		document = QuackapiReadJson(line);
		found_line = !malformed || !document;
		if (found_line) {
			number = at;
		}
		return !found_line;
	});
	if (!found_line) {
		return {Whole(fits ? "The body is not valid NDJSON data"
		                   : "A line is longer than " + std::to_string(MAX_LINE_BYTES) + " bytes",
		              "json_invalid")};
	}
	auto object = document ? duckdb_yyjson::yyjson_doc_get_root(document.get()) : nullptr;
	if (!duckdb_yyjson::yyjson_is_obj(object)) {
		return {{At(number), object ? "Input should be a JSON object" : "The line is not valid JSON",
		         object ? "model_attributes_type" : "json_invalid"}};
	}
	vector<QuackapiValidationIssue> issues;
	for (auto &column : columns) {
		auto value = duckdb_yyjson::yyjson_obj_getn(object, column.name.data(), column.name.size());
		if (!value) {
			continue;
		}
		auto found =
		    QuackapiNestedIssues(QuackapiWriteJson(value), TypeOf(connection, column), At(number, column.name), false);
		issues.insert(issues.end(), found.begin(), found.end());
	}
	if (issues.size() > MAX_ISSUES) {
		issues.resize(MAX_ISSUES);
	}
	for (auto &column : columns) {
		auto value = duckdb_yyjson::yyjson_obj_getn(object, column.name.data(), column.name.size());
		if (!value || !issues.empty()) {
			continue;
		}
		// Such as true for a DATE.
		const auto name = "{\"" + QuackapiJsonEscape(column.name) + "\":";
		auto fits_alone = connection.Query(
		    "SELECT json_transform_strict(" + QuackapiQuoteLiteral(name + QuackapiWriteJson(value) + "}") + ", " +
		    QuackapiQuoteLiteral(name + "\"" + QuackapiJsonEscape(column.type) + "\"}") + ")");
		if (fits_alone->HasError()) {
			StopWhenInterrupted(fits_alone->GetErrorObject());
			issues.push_back({At(number, column.name), "Input should be a valid " + column.type, "value_error"});
		}
	}
	if (issues.empty()) {
		issues.push_back({At(number), "The line does not fit the declared columns", "value_error"});
	}
	return issues;
}

vector<QuackapiValidationIssue> QuackapiFileBody::BadParquetRows(Connection &connection,
                                                                 const vector<QuackapiBodyColumn> &columns) const {
	auto scan = ScanSql(columns);
	scan.insert(scan.size() - 1, ", file_row_number = true");
	vector<QuackapiValidationIssue> issues;
	for (auto &column : columns) {
		const auto name = QuackapiQuoteIdentifier(column.name);
		auto bad = connection.Query("SELECT file_row_number + 1, " + name + "::VARCHAR FROM " + scan + " WHERE " +
		                            name + " IS NOT NULL AND TRY_CAST(" + name + " AS " + column.type +
		                            ") IS NULL ORDER BY file_row_number LIMIT 1");
		if (bad->HasError()) {
			StopWhenInterrupted(bad->GetErrorObject());
			if (bad->GetErrorType() == ExceptionType::BINDER || bad->GetErrorType() == ExceptionType::NOT_IMPLEMENTED) {
				issues.push_back({"[\"body\",\"" + QuackapiJsonEscape(column.name) + "\"]",
				                  "The column cannot be read as " + column.type, "value_error"});
				continue;
			}
			return {Whole("The body is not valid Parquet data", "parquet_invalid")};
		}
		auto chunk = bad->Fetch();
		if (chunk && chunk->size() > 0) {
			issues.push_back(QuackapiTypeIssue(
			    At(NumericCast<idx_t>(chunk->GetValue(0, 0).GetValue<int64_t>()), column.name),
			    TypeOf(connection, column), QuackapiInputKind::TEXT, chunk->GetValue(1, 0).ToString()));
		}
	}
	return issues;
}

} // namespace duckdb
