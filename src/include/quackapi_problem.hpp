#pragma once

#include "duckdb/common/string.hpp"

namespace duckdb {

//! Turns the body of an error, `{"detail": ...}`, into problem details (RFC 9457) for error_format := 'problem'.
//! A text becomes `detail`; the issues of a 422 become `errors`; the members of an object join the problem, so that
//! quackapi_error(402, {'type': ..., 'balance': 30}) can fill in its own. Returns false and leaves any other body.
bool QuackapiProblemDetails(int status, const string &title, const string &path, string &body);

} // namespace duckdb
