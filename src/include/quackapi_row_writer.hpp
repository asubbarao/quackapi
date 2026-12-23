#pragma once

#include "duckdb.hpp"

namespace duckdb {

//! Render one DuckDB Value as JSON. The JSON type follows the column type.
string QuackapiValueToJson(const Value &value);

//! Body text a result row turns into.
enum class QuackapiRowFormat : uint8_t {
	//! {"a":1,"b":"x"}, without a separator; the caller adds "," or a newline
	JSON_OBJECT,
	//! 1,x, without the line break; nested values are JSON text
	CSV,
	//! The raw text of every selected column; NULL adds nothing
	TEXT,
	//! A server-sent event without the empty line that ends it: the columns sse_event, sse_id (or id), sse_retry and
	//! sse_comment fill the fields of those names, and `data` is a JSON object of the others, or the text of sse_data
	EVENT
};

struct QuackapiColumnWriter;

//! How a value turns into JSON when its type alone does not say it. Without one, a STRUCT's own field names are used.
struct QuackapiJsonShape {
	enum class Kind : uint8_t {
		//! By the value's type.
		VALUE,
		//! The value's text is JSON already.
		RAW_JSON,
		//! A STRUCT, or a LIST of them, written as an object with these names for its first fields.
		OBJECT
	};
	Kind kind = Kind::VALUE;
	vector<std::pair<string, QuackapiJsonShape>> fields;
	//! Written for NULL.
	string null_text = "null";
};

//! Append one value as JSON in the given shape.
void QuackapiAppendJson(const Vector &input, idx_t count, idx_t row, const QuackapiJsonShape &shape, string &out);

//! Appends result rows straight from DuckDB's column vectors to the response body, with no Value
//! or string per cell. The text is the same as QuackapiValueToJson / Value::ToString produce.
class QuackapiRowWriter {
public:
	QuackapiRowWriter(QuackapiRowFormat format, const vector<string> &names, const vector<LogicalType> &types,
	                  const vector<idx_t> &columns);
	~QuackapiRowWriter();

	//! Read the next rows from this chunk, which must outlive the AppendRow calls.
	void SetChunk(DataChunk &chunk);
	void AppendRow(idx_t row, string &out);
	void AppendCsvHeader(string &out) const;

private:
	QuackapiRowFormat format;
	vector<idx_t> columns;
	//! What precedes each JSON value: {"name": or ,"name":
	vector<string> json_prefixes;
	string csv_header;
	vector<unique_ptr<QuackapiColumnWriter>> writers;
	string scratch;

	struct EventField {
		idx_t column;
		unique_ptr<QuackapiColumnWriter> writer;
		bool json;
	};
	void AddEventField(const string &name, idx_t column, const LogicalType &type);
	//! The text of one field of this row's event, NULL when it has none.
	optional_ptr<const string> EventText(const char *name, idx_t row);
	void AppendEvent(idx_t row, string &out);
	//! By lower-case column name.
	unordered_map<string, EventField> event_fields;
};

} // namespace duckdb
