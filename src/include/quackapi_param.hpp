#pragma once

#include "quackapi_state.hpp"
#include "quackapi_type_issue.hpp"
#include "quackapi_validation.hpp"

namespace duckdb {

class ClientContext;

//! True for the words that may follow a PARAM's name and are therefore never its type.
bool QuackapiIsParamKeyword(const string &word);

//! Takes the type off the front of `rest`: any DuckDB type, such as DATE, DECIMAL(10,2), VARCHAR[] or an ENUM's name.
//! Leaves `rest` alone and returns an empty string when there is none.
string QuackapiTakeParamType(string &rest);

//! Looks up each PARAM's type and compiles its pattern, so that a mistake fails the CREATE ROUTE.
void QuackapiResolveParams(ClientContext &context, vector<QuackapiParamSpec> &params);

//! The type to bind and document a parameter as: the declared one, or what the handler's SQL implies.
LogicalType QuackapiParamType(const QuackapiParamSpec *spec, const LogicalType &inferred);

//! PARAM photo UPLOAD, PARAM photos UPLOAD[]: files of a multipart form, each a STRUCT with its name, type, size and
//! bytes. Also PARAM video FILE and FILE[], which are kept on disk and have a path in place of the bytes.
bool QuackapiIsUpload(const QuackapiParamSpec &spec);
//! PARAM video FILE, PARAM videos FILE[].
bool QuackapiIsFile(const QuackapiParamSpec &spec);

//! For CREATE only: refuses what no request could ever satisfy, a DEFAULT that is not a value of the parameter's type
//! and a numeric limit on a type that has no numbers.
void QuackapiCheckParams(const vector<QuackapiParamSpec> &params);

bool QuackapiMatchesPattern(const QuackapiParamSpec &spec, const string &text);

//! Rewrites text from a client that DuckDB's cast to `type` does not read, or would change without a word: the offset
//! of a TIMESTAMP is applied, so that it stays the same moment in UTC, a TIMETZ may end in Z, and a BOOLEAN may be the
//! "on" that a browser sends for a ticked checkbox. False, with the message and type of `issue` set, for a DECIMAL with
//! more decimal places than the type has and for a DATE with a time of day.
bool QuackapiNormalizeText(const LogicalType &type, string &text, QuackapiValidationIssue &issue);

//! Only an optional minus and digits: no fraction, exponent, hexadecimal, plus sign or space.
bool QuackapiIsWholeNumber(const string &text);

//! A number without a fraction, however it is written: also 5.0 and 1e2, which JSON has no other type for.
bool QuackapiIsWholeValue(const string &number);

//! Text from a client, valid UTF-8, as a value of `type`. A whole number is written in digits only: DuckDB would round
//! 1.5. When it is false, `issue` has the message and the type; the caller knows the place, and `kind` when the text
//! was something else in the client's JSON.
bool QuackapiCastText(const string &text, const LogicalType &type, Value &out, QuackapiValidationIssue &issue,
                      QuackapiInputKind kind = QuackapiInputKind::TEXT);

} // namespace duckdb
