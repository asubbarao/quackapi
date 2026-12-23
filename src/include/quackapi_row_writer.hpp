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
	TEXT
};

struct QuackapiColumnWriter;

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
};

} // namespace duckdb
