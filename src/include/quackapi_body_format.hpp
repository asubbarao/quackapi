#pragma once

#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

#include "quackapi_validation.hpp"

namespace duckdb {

class Connection;
struct QuackapiBodyColumn;
struct QuackapiReceivedFile;
struct QuackapiRoute;

//! What quackapi_body() can read. ARROW is decoded in memory; the others are read from a file on disk.
enum class QuackapiBodyFormat : uint8_t { ARROW, CSV, NDJSON, PARQUET };

//! Takes `ARROW` or a list such as `CSV, NDJSON` off the front of `rest`. False when it starts with no format.
//! `error` says what is wrong with a list that does.
bool QuackapiConsumeBodyFormats(string &rest, vector<QuackapiBodyFormat> &formats, string &error);
//! As QuackapiRoute::body_formats holds them.
string QuackapiWriteBodyFormats(const vector<QuackapiBodyFormat> &formats);
//! The formats of a route with body_rows.
vector<QuackapiBodyFormat> QuackapiBodyFormats(const QuackapiRoute &route);
//! The media type that the documentation names for a format.
const char *QuackapiBodyMediaType(QuackapiBodyFormat format);
//! BODY ARROW, BODY CSV, NDJSON and so on, for messages.
string QuackapiBodyClause(const QuackapiRoute &route);
//! False when the route does not take a body of this media type.
bool QuackapiFindBodyFormat(const QuackapiRoute &route, const string &media, QuackapiBodyFormat &format);
//! Whether one of the route's formats is read from a file.
bool QuackapiBodyNeedsFile(const QuackapiRoute &route);

//! A CSV, NDJSON or Parquet body that quackapi_body() reads.
class QuackapiFileBody {
public:
	QuackapiFileBody(shared_ptr<QuackapiReceivedFile> file, QuackapiBodyFormat format);

	//! Reads what stands before the rows, and says what is wrong with it. A body may hold no more than `max_values`
	//! values.
	vector<QuackapiValidationIssue> Open(Connection &connection, const vector<QuackapiBodyColumn> &columns,
	                                     idx_t max_values);
	//! The table function that reads the rows, as SQL.
	string ScanSql(const vector<QuackapiBodyColumn> &columns) const;
	//! The same for quackapi_body(), which casts each column to its type.
	string SourceSql(const vector<QuackapiBodyColumn> &columns) const;
	//! Reads everything again to find the rows that are not what `columns` say. Empty when nothing is wrong with them.
	//! Throws when it is interrupted.
	vector<QuackapiValidationIssue> FindBadRows(Connection &connection,
	                                            const vector<QuackapiBodyColumn> &columns) const;

private:
	vector<QuackapiValidationIssue> OpenCsv(const vector<QuackapiBodyColumn> &columns);
	vector<QuackapiValidationIssue> OpenNdjson();
	vector<QuackapiValidationIssue> OpenParquet(Connection &connection, const vector<QuackapiBodyColumn> &columns,
	                                            idx_t max_values);
	vector<QuackapiValidationIssue> BadCsvRows(Connection &connection, const vector<QuackapiBodyColumn> &columns) const;
	vector<QuackapiValidationIssue> BadNdjsonRows(Connection &connection,
	                                              const vector<QuackapiBodyColumn> &columns) const;
	vector<QuackapiValidationIssue> BadParquetRows(Connection &connection,
	                                               const vector<QuackapiBodyColumn> &columns) const;

	const shared_ptr<QuackapiReceivedFile> file;
	const QuackapiBodyFormat format;
	//! The columns of a CSV file as its header names them.
	vector<string> header;
};

} // namespace duckdb
