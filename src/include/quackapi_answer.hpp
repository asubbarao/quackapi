#pragma once

#include <utility>

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class DataChunk;
class ErrorData;
class ExtensionLoader;

//! Response mode inferred from the single output column's name — the database
//! names the payload. `html` -> text/html, `text` -> text/plain; anything else
//! serializes as row data (json / ndjson / csv / parquet / arrow via FORMAT + Accept).
enum class ResponseMode { JSON, HTML, TEXT };

//! {"detail": "..."}, as FastAPI answers a refusal.
string QuackapiDetailBody(const string &detail);

ResponseMode ResponseModeFor(const vector<string> &names);
//! The same for those of `names` that are data columns.
ResponseMode ResponseModeFor(const vector<string> &names, const vector<idx_t> &data_columns);
const char *ResponseModeContentType(ResponseMode mode);

//! The answer a failed handler asked for, or that its failure stands for.
struct QuackapiErrorAnswer {
	int status = 0;
	string body;
	vector<std::pair<string, string>> headers;
};

//! Throws what quackapi_error(status, detail) throws.
[[noreturn]] void QuackapiThrowAnswer(int status, const string &detail);

//! True when the error came from quackapi_error(), or from a constraint the request's data broke:
//! 409 for a duplicate or a missing/referenced row, 422 for NOT NULL and CHECK. `hide_message` keeps the database's
//! words about a constraint out of the answer; what quackapi_error() says is always meant for the client.
bool QuackapiAnswerForError(const ErrorData &error, QuackapiErrorAnswer &answer, bool hide_message = false);

//! The result columns that shape the answer instead of appearing in it:
//! location, set_cookie, response_status and response_headers.
class QuackapiControlColumns {
public:
	explicit QuackapiControlColumns(const vector<string> &names);
	static bool IsControl(const string &name);

	bool Any() const {
		return any;
	}
	const vector<idx_t> &DataColumns() const {
		return data_columns;
	}
	//! Takes over what this row says. The first location, status and headers win; cookies add up.
	void Read(const DataChunk &chunk, idx_t row);
	int Status(int route_status) const {
		return status ? status : route_status;
	}
	const vector<std::pair<string, string>> &Headers() const {
		return headers;
	}

private:
	idx_t location_col;
	//! A cookie, or a list of them, per column and row
	vector<idx_t> set_cookie_cols;
	idx_t status_col;
	idx_t headers_col;
	bool any = false;
	bool has_location = false;
	bool has_headers = false;
	int status = 0;
	vector<idx_t> data_columns;
	vector<std::pair<string, string>> headers;
};

//! quackapi_error(status, detail [, headers]): FastAPI's HTTPException, for SQL.
void RegisterQuackapiErrorFunction(ExtensionLoader &loader);

} // namespace duckdb
