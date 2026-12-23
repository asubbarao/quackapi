#pragma once

#include "duckdb.hpp"

#include "quackapi_state.hpp"

namespace duckdb {

class ExtensionLoader;

//! What an error handler can read, by parameter name.
struct QuackapiFailedRequest {
	int status;
	//! `detail` of the answer it replaces: the text, or JSON when it is not a text.
	string detail;
	string method;
	string path;
	string route;
	string request_id;
	string accept;
};

struct QuackapiErrorPage {
	int status;
	string body;
	string content_type;
	vector<std::pair<string, string>> headers;
};

//! Answers a failed request with the handler for its status, if there is one: FastAPI's exception_handler. False
//! leaves the answer as it is, also when the handler returns no row or fails itself. It works in the database of
//! `tenant`, the caller's, unless that is empty.
bool QuackapiHandleError(DatabaseInstance &db, const QuackapiFailedRequest &request, int64_t timeout_ms,
                         int64_t max_response_bytes, const string &tenant, QuackapiErrorPage &page);

//! The text of `detail` in an error body, or the whole body when it has none.
string QuackapiErrorDetail(const string &body);

//! CREATE [OR REPLACE] ERROR HANDLER FOR <status> | 4XX | 5XX | ANY / DROP ERROR HANDLER FOR ...
ParserExtension ErrorHandlerDdlParserExtension();
void RegisterQuackapiErrorHandlerFunctions(ExtensionLoader &loader);

} // namespace duckdb
