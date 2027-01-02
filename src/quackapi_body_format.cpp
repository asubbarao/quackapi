#include "quackapi_body_format.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "quackapi_arrow.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_state.hpp"
#include "quackapi_type_issue.hpp"
#include "quackapi_upload.hpp"
#include "quackapi_util.hpp"
#include "quackapi_yyjson.hpp"

#include <algorithm>
#include <cstring>
#include <map>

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
//! As in Arrow data. DuckDB sets memory aside for each one, however little of the file it is.
constexpr idx_t MAX_FILE_COLUMNS = 4096;
//! What DuckDB reads as one object at most.
constexpr idx_t MAX_LINE_BYTES = idx_t(16) << 20;

string At(idx_t line, const string &column = string()) {
	return "[\"body\"," + std::to_string(line) + (column.empty() ? "" : ",\"" + QuackapiJsonEscape(column) + "\"") +
	       "]";
}

QuackapiValidationIssue Whole(const string &message, const string &type) {
	return {"[\"body\"]", message, type};
}

QuackapiValidationIssue TooManyColumns() {
	return Whole("The body has more than " + std::to_string(MAX_FILE_COLUMNS) + " columns", "too_long");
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

//! The lines of these rows, given in ascending order and counted from 1. Neither the first line nor those that DuckDB
//! skipped are rows, and with several columns, an empty one is none either.
static vector<idx_t> LinesOfRows(const string &path, bool empty_is_row, const vector<idx_t> &skipped,
                                 const vector<idx_t> &rows) {
	vector<idx_t> lines;
	auto next_skipped = skipped.begin();
	idx_t line = 1;
	idx_t row = 0;
	bool empty = true;
	bool quoted = false;
	bool quote_ended = false;
	bool field_begins = true;
	char previous = 0;
	auto end_line = [&]() {
		const bool skip = next_skipped != skipped.end() && *next_skipped == line;
		if (skip) {
			++next_skipped;
		} else if (line > 1 && (!empty || empty_is_row) && ++row == rows[lines.size()]) {
			lines.push_back(line);
		}
		line++;
		empty = true;
		field_begins = true;
	};
	ReadPieces(path, [&](const char *data, idx_t size) {
		for (idx_t i = 0; i < size && lines.size() < rows.size(); i++) {
			const char c = data[i];
			if (quoted) {
				quoted = c != '"';
				quote_ended = !quoted;
				previous = c;
				continue;
			}
			if (c == '"' && (field_begins || quote_ended)) {
				// Two quotes stand for one, so the value goes on.
				quoted = true;
				empty = false;
				field_begins = false;
			} else if (c == '\r' || (c == '\n' && previous != '\r')) {
				end_line();
			} else if (c != '\n') {
				empty = false;
				field_begins = c == ',';
			}
			quote_ended = false;
			previous = c;
		}
		return lines.size() < rows.size();
	});
	if (lines.size() < rows.size()) {
		// The last line may have no end.
		end_line();
	}
	return lines;
}

vector<QuackapiValidationIssue> QuackapiFileBody::OpenCsv(const vector<QuackapiBodyColumn> &columns) {
	if (!ReadCsvHeader(file->path, header)) {
		return {Whole("The first line of the CSV data could not be read", "csv_invalid")};
	}
	if (header.empty()) {
		return {Whole("The CSV data has no first line with the names of its columns", "csv_invalid")};
	}
	if (header.size() > MAX_FILE_COLUMNS) {
		return {TooManyColumns()};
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

//! A database of its own that reads one Parquet file. DuckDB trusts what such a file says about itself in many places:
//! a negative size there is an INTERNAL error, after which the database refuses everything until it is opened again.
class ParquetProbe {
public:
	explicit ParquetProbe(Connection &connection) {
		auto &main = DBConfig::GetConfig(*connection.context);
		DBConfig config;
		config.options.load_extensions = false;
		config.options.use_temporary_directory = false;
		config.options.maximum_memory = main.options.maximum_memory;
		config.options.maximum_threads = 1;
		config.options.async_threads = 1;
		use = &connection;
		const bool linked =
		    std::any_of(main.linked_extensions.begin(), main.linked_extensions.end(),
		                [](const LinkedExtension &entry) { return entry.load && entry.name == "parquet"; });
		if (!linked) {
			// It was loaded from a file.
			return;
		}
		database = make_uniq<DuckDB>(nullptr, &config);
		for (auto &entry : main.linked_extensions) {
			if (entry.load && (entry.name == "parquet" || entry.name == "core_functions")) {
				entry.load(*database);
			}
		}
		own = make_uniq<Connection>(*database);
		deadline = make_uniq<QuackapiQueryDeadline>(*own, QuackapiContextDeadline(*connection.context),
		                                            connection.context.get(), false);
		use = own.get();
	}
	Connection &Get() {
		return *use;
	}

private:
	unique_ptr<DuckDB> database;
	unique_ptr<Connection> own;
	unique_ptr<QuackapiQueryDeadline> deadline;
	Connection *use;
};

vector<QuackapiValidationIssue>
QuackapiFileBody::OpenParquet(Connection &connection, const vector<QuackapiBodyColumn> &columns, idx_t max_values) {
	auto invalid = [](const ErrorData &error) {
		StopWhenInterrupted(error);
		if (error.Type() == ExceptionType::OUT_OF_MEMORY) {
			// Nothing else runs in the probe, so it is the file that asks for more than memory_limit.
			return vector<QuackapiValidationIssue> {
			    Whole("Reading the body needs more memory than the server has", "too_long")};
		}
		return vector<QuackapiValidationIssue> {Whole("The body is not valid Parquet data", "parquet_invalid")};
	};
	ParquetProbe probe(connection);
	auto &reader = probe.Get();
	auto scan = reader.Prepare("SELECT * FROM " + ScanSql(columns));
	if (scan->HasError()) {
		return invalid(scan->GetErrorObject());
	}
	auto names = QuackapiNames(scan->GetNames());
	if (names.size() > MAX_FILE_COLUMNS) {
		return {TooManyColumns()};
	}
	auto issues = CheckNames(columns, names);
	if (!issues.empty()) {
		return issues;
	}
	// A few bytes can stand for any number of equal values, in rows or in the lists of one row, so the size of the file
	// does not bound them.
	auto counts =
	    reader.Query("SELECT row_group_num_rows, column_id, num_values, path_in_schema FROM parquet_metadata(" +
	                 QuackapiQuoteLiteral(file->path) + ")");
	hugeint_t rows(0);
	hugeint_t values(0);
	while (!counts->HasError()) {
		auto chunk = counts->Fetch();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			const auto group_rows = chunk->GetValue(0, row).GetValue<int64_t>();
			const auto chunk_values = chunk->GetValue(2, row).GetValue<int64_t>();
			if (group_rows < 0 || chunk_values < 0) {
				return {Whole("The body is not valid Parquet data", "parquet_invalid")};
			}
			if (chunk->GetValue(1, row).GetValue<int64_t>() == 0) {
				rows += hugeint_t(group_rows);
			}
			const auto path = chunk->GetValue(3, row).ToString();
			if (std::any_of(columns.begin(), columns.end(), [&](const QuackapiBodyColumn &column) {
				    // What a column holds inside comes after its name and a comma.
				    const auto length = column.name.size();
				    return StringUtil::CIEquals(path.substr(0, length), column.name) &&
				           (path.size() == length || path[length] == ',');
			    })) {
				values += hugeint_t(chunk_values);
			}
		}
	}
	if (counts->HasError()) {
		return invalid(counts->GetErrorObject());
	}
	const hugeint_t limit(NumericCast<int64_t>(max_values));
	if (rows * hugeint_t(NumericCast<int64_t>(columns.size())) > limit || values > limit) {
		return {Whole("The body holds more values than the limit of " + std::to_string(max_values) + " bytes allows",
		              "too_long")};
	}
	// What the pages hold is known only when they are read.
	auto read = reader.Query(
	    "SELECT count(*) FILTER (WHERE hash(" +
	    StringUtil::Join(columns, ", ",
	                     [](const QuackapiBodyColumn &column) { return QuackapiQuoteIdentifier(column.name); }) +
	    ") = 0) FROM " + ScanSql(columns));
	return read->HasError() ? invalid(read->GetErrorObject()) : vector<QuackapiValidationIssue>();
}

//===--------------------------------------------------------------------===//
// The rows
//===--------------------------------------------------------------------===//

//! DuckDB's CSV reader reads out of bounds when it converts a list or STRUCT with a wrong value in it. Such columns,
//! and those of a type that is not DuckDB's own, are read as text, and quackapi_body() converts them.
static bool CsvReaderMayConvert(const string &type) {
	if (StringUtil::Contains(type, "[")) {
		return false;
	}
	switch (TransformStringToLogicalTypeId(QuackapiTrim(type.substr(0, type.find('('))))) {
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::LIST:
	case LogicalTypeId::MAP:
	case LogicalTypeId::ARRAY:
	case LogicalTypeId::UNION:
	case LogicalTypeId::UNBOUND:
		return false;
	default:
		return true;
	}
}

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
				types.push_back(entry(column->name, CsvReaderMayConvert(column->type) ? column->type : "VARCHAR"));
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

string QuackapiFileBody::SourceSql(const vector<QuackapiBodyColumn> &columns) const {
	vector<string> texts;
	if (format == QuackapiBodyFormat::CSV) {
		for (auto &column : columns) {
			if (!CsvReaderMayConvert(column.type)) {
				// The optimizer moves the cast of a column into the CSV reader, also when the column comes through an
				// expression that it can simplify.
				const auto name = QuackapiQuoteIdentifier(column.name);
				texts.push_back("CASE WHEN " + name + " IS NOT NULL THEN concat(" + name + ") END AS " + name);
			}
		}
	}
	const auto scan = ScanSql(columns);
	return texts.empty() ? scan : "(SELECT * REPLACE (" + StringUtil::Join(texts, ", ") + ") FROM " + scan + ")";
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
	auto read = connection.Query(CountColumns(columns) + " FROM " + ScanSql(columns));
	if (!read->HasError() && std::all_of(columns.begin(), columns.end(), [](const QuackapiBodyColumn &column) {
		    return CsvReaderMayConvert(column.type);
	    })) {
		return {};
	}
	const bool readable = !read->HasError();
	if (!readable) {
		StopWhenInterrupted(read->GetErrorObject());
	}
	const auto first_line = readable ? 0 : NumberAfter(read->GetError(), "CSV Error on Line: ");
	// All as text. DuckDB reads values that it never wrote when it has to skip lines and convert their values too.
	auto texts = columns;
	for (auto &column : texts) {
		column.type = "VARCHAR";
	}
	auto scan = ScanSql(texts);
	scan.insert(scan.size() - 1, ", store_rejects = true, rejects_limit = 1000");
	string find_column = "CASE";
	string find_text = "CASE";
	for (idx_t i = 0; i < columns.size(); i++) {
		const auto name = QuackapiQuoteIdentifier(columns[i].name);
		// TRY_CAST would make only the wrong field of a STRUCT NULL.
		const auto when =
		    " WHEN " + name + " IS NOT NULL AND TRY(CAST(" + name + " AS " + columns[i].type + ")) IS NULL THEN ";
		find_column += when + std::to_string(i);
		find_text += when + name;
	}
	auto values = connection.Query("SELECT * FROM (SELECT row_number() OVER () AS position, " + find_column +
	                               " END AS bad, " + find_text + " END AS text FROM " + scan +
	                               ") WHERE bad IS NOT NULL ORDER BY position LIMIT " + std::to_string(MAX_ISSUES));
	if (values->HasError()) {
		StopWhenInterrupted(values->GetErrorObject());
		return {first_line == 0
		            ? Whole("The CSV data could not be read", "csv_invalid")
		            : QuackapiValidationIssue {At(first_line), "The line could not be read", "csv_invalid"}};
	}
	auto rejects = connection.Query("SELECT line::BIGINT, any_value(error_type::VARCHAR ORDER BY column_idx) FROM "
	                                "reject_errors GROUP BY line ORDER BY line");
	if (rejects->HasError()) {
		StopWhenInterrupted(rejects->GetErrorObject());
		return {};
	}
	std::map<idx_t, QuackapiValidationIssue> found;
	while (auto chunk = rejects->Fetch()) {
		if (chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			const auto line = NumericCast<idx_t>(chunk->GetValue(0, row).GetValue<int64_t>());
			const auto kind = chunk->GetValue(1, row).ToString();
			const string message = kind == "MISSING COLUMNS"    ? "The line has fewer fields than the first line"
			                       : kind == "TOO MANY COLUMNS" ? "The line has more fields than the first line"
			                       : kind == "UNQUOTED VALUE"
			                           ? "A quoted value has no closing quote or goes on after it"
			                       : kind == "LINE SIZE OVER MAXIMUM"        ? "The line is too long"
			                       : StringUtil::StartsWith(kind, "INVALID") ? "The line is not valid UTF-8 text"
			                                                                 : "The line could not be read";
			found[line] = {At(line), message, "csv_invalid"};
		}
	}
	vector<idx_t> skipped;
	for (auto &entry : found) {
		skipped.push_back(entry.first);
	}
	vector<idx_t> rows;
	vector<QuackapiValidationIssue> wrong;
	while (auto chunk = values->Fetch()) {
		if (chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			rows.push_back(NumericCast<idx_t>(chunk->GetValue(0, row).GetValue<int64_t>()));
			auto &column = columns[NumericCast<idx_t>(chunk->GetValue(1, row).GetValue<int64_t>())];
			// Its line is not known yet.
			wrong.push_back(QuackapiTypeIssue(column.name, TypeOf(connection, column), QuackapiInputKind::TEXT,
			                                  chunk->GetValue(2, row).ToString()));
		}
	}
	if (!rows.empty()) {
		const auto lines = LinesOfRows(file->path, header.size() == 1, skipped, rows);
		for (idx_t i = 0; i < lines.size(); i++) {
			wrong[i].loc_json = At(lines[i], wrong[i].loc_json);
			found[lines[i]] = std::move(wrong[i]);
		}
	}
	vector<QuackapiValidationIssue> issues;
	for (auto &entry : found) {
		if (issues.size() < MAX_ISSUES) {
			issues.push_back(std::move(entry.second));
		}
	}
	if (issues.empty() && !readable) {
		issues.push_back(first_line == 0
		                     ? Whole("The CSV data could not be read", "csv_invalid")
		                     : QuackapiValidationIssue {At(first_line), "The line could not be read", "csv_invalid"});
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
		                            name + " IS NOT NULL AND TRY(CAST(" + name + " AS " + column.type +
		                            ")) IS NULL ORDER BY file_row_number LIMIT 1");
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
