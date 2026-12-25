#pragma once

#include "quackapi_validation.hpp"

namespace duckdb {

//! How a client wrote a value: "5" and ?n=5 are text, 5 is a number, and the rest is null, true, a list or an object.
enum class QuackapiInputKind : uint8_t { TEXT, NUMBER, OTHER };

//! The kind of a JSON value, from its first character.
QuackapiInputKind QuackapiJsonKind(const string &json);

//! What is wrong with a value that is not one of `type`, with the error type and the message that Pydantic 2 gives for
//! its own type of that kind. This is the only place that names them. `text` is the value as the client wrote it.
QuackapiValidationIssue QuackapiTypeIssue(const string &loc_json, const LogicalType &type, QuackapiInputKind kind,
                                          const string &text = string());

//! For text that is not valid UTF-8.
QuackapiValidationIssue QuackapiUnicodeIssue(const string &loc_json);

//! For a list with too few or too many items.
QuackapiValidationIssue QuackapiItemCountIssue(const string &loc_json, bool too_short, idx_t limit, idx_t count);

} // namespace duckdb
