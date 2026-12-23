#pragma once

#include "quackapi_state.hpp"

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
//! bytes.
bool QuackapiIsUpload(const QuackapiParamSpec &spec);

bool QuackapiMatchesPattern(const QuackapiParamSpec &spec, const string &text);

//! What a value of this type should have looked like, for a 422.
string QuackapiTypeMessage(const LogicalType &type);

} // namespace duckdb
