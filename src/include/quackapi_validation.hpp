#pragma once

#include "duckdb/common/types.hpp"

namespace duckdb {

//! One FastAPI-compatible request-validation issue. loc_json is deliberately a
//! JSON array so body paths may contain array indexes as numbers.
struct QuackapiValidationIssue {
	string loc_json;
	string message;
	string type;
};

//! Serialize one or many request-validation issues as FastAPI's 422 detail
//! envelope. The caller supplies a complete, JSON-safe location array.
string QuackapiValidationErrorsJson(const vector<QuackapiValidationIssue> &issues);

//! Convert a JSON Pointer (RFC 6901) reported by a validator into a FastAPI
//! body location, e.g. /items/0/sku -> ["body","items",0,"sku"]. json_body is
//! the validated request payload and distinguishes a numeric object key from
//! an array index.
string QuackapiValidationBodyPointerLoc(const string &pointer, const string &json_body);

//! Finds every value inside `json` that does not fit `type`, each at its own place: ["body","items",2,"qty"].
//! `loc_json` is where `json` itself is. With `fields_required`, a STRUCT field that is absent is an issue too.
//! Finds nothing in text that is not JSON, or where DuckDB objects to something else: report the whole value then.
vector<QuackapiValidationIssue> QuackapiNestedIssues(const string &json, const LogicalType &type,
                                                     const string &loc_json, bool fields_required);

//! Convert DuckDB's json_transform structure syntax into the compatible
//! OpenAPI schema fragment. The declaration remains the runtime source of
//! truth; this only projects its native STRUCT/LIST/scalar shape for clients.
string QuackapiDuckdbTransformToOpenApi(const string &body_type);

//! True when a DuckDB json_transform declaration contains a VARIANT leaf.
bool QuackapiDuckdbTransformHasVariant(const string &body_type);

//! Replace VARIANT leaves in a json_transform declaration with JSON so the
//! native JSON transformer can preserve other declared types such as DECIMAL.
bool QuackapiDuckdbTransformVariantLeavesAsJson(const string &body_type, string &normalized_body_type);

//! Restore only declaration-marked VARIANT leaves in an intermediate type.
bool QuackapiDuckdbTransformRestoreVariantLeaves(const LogicalType &intermediate_type, const string &body_type,
                                                 LogicalType &result_type);

} // namespace duckdb
