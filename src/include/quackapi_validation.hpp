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

//! Deepest JSON request body a handler sees. DuckDB converts JSON to VARIANT by recursion, about 550 bytes of stack a
//! level in a release build, so an unbounded body overflows the stack and ends the process. This fits the 512 KB
//! thread stack of macOS with room to spare.
constexpr idx_t QUACKAPI_MAX_JSON_NESTING = 256;

//! True when objects and arrays in json are nested deeper than max_depth. Text that is not JSON is measured the same
//! way.
bool QuackapiJsonNestingExceeds(const string &json, idx_t max_depth);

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
