#pragma once

#include "quackapi_validation.hpp"

#include <functional>

namespace duckdb {

//! Converts JSON text to a type. Returns why it can't, or an empty string.
using QuackapiJsonConvert = std::function<string(const string &json, const LogicalType &type)>;

//! Find the first part of `body` that `convert` can't turn into `type`. Only for a body that already failed: it
//! converts parts of the body again to narrow the failure down. False when the body does convert.
bool QuackapiFindBodyError(const QuackapiJsonConvert &convert, const string &body, const LogicalType &type,
                           QuackapiValidationIssue &error);

} // namespace duckdb
