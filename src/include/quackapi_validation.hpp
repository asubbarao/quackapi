#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"

namespace duckdb {

class ExtensionLoader;

class ClientContext;

//! A large body that is wrong throughout gets an answer of a readable size.
constexpr idx_t QUACKAPI_MAX_BODY_ISSUES = 100;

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
//! DuckDB converts JSON to VARIANT and runs json_contains by recursion, and the stack overflows on deeply nested text.
//! A request's JSON is checked before it is bound, but a handler can also find JSON in bytes: a BODY BLOB, an Arrow
//! column, a file. So the cast and the function refuse more than QUACKAPI_MAX_JSON_NESTING levels themselves.
void RegisterQuackapiNestingLimit(ExtensionLoader &loader);

//! Client bytes as text a Value can hold: each byte that is not part of valid UTF-8 becomes '?'. For copies
//! that describe a request (access log, middleware); a value a handler asked for is rejected instead.
string QuackapiValidUtf8(string text);
bool QuackapiIsValidUtf8(const string &text);

//! Cast json (type JSON, or a type that holds JSON) to type, throwing when it does not fit. Use this and not
//! Value::CastAs: DuckDB keeps the strings of a JSON cast in the cast's own state, which Value::CastAs frees before
//! it reads the result.
Value QuackapiCastJson(ClientContext &context, const Value &json, const LogicalType &type, bool strict);

//! Finds every value inside `json` that does not fit `type`, each at its own place: ["body","items",2,"qty"].
//! `loc_json` is where `json` itself is. With `fields_required`, a STRUCT field that is absent is an issue too.
//! Finds nothing in text that is not JSON, or where DuckDB objects to something else: report the whole value then.
vector<QuackapiValidationIssue> QuackapiNestedIssues(const string &json, const LogicalType &type,
                                                     const string &loc_json, bool fields_required);

//! What a rewrite does with the fields of a STRUCT.
enum class QuackapiJsonFields : uint8_t {
	//! Leaves them all, so that the cast still refuses one that the STRUCT does not have.
	KEEP,
	//! Removes those the STRUCT does not have.
	DROP_UNKNOWN,
	//! Also gives an absent field the value null.
	FILL
};

//! Rewrites `json` to the shape of `type`: the fields of each STRUCT by their declared names, and text as
//! QuackapiNormalizeText leaves it. False when nothing had to change, or the text is not JSON.
bool QuackapiFitJson(string &json, const LogicalType &type, QuackapiJsonFields fields);

//! DuckDB's JSON cast rounds a fraction to a whole number and drops the time of a DATE and the offset of a TIMESTAMP.
//! Reports such values, or rewrites `json` so that nothing is lost. Costs one look at the text when there are none.
bool QuackapiCheckJsonValues(string &json, const LogicalType &type, const string &loc_json, QuackapiJsonFields fields,
                             vector<QuackapiValidationIssue> &issues);

//! A nested value of a JSON body as `type`. A STRUCT may leave out fields, which are then NULL, and have others, which
//! are ignored. When it is false, `issues` names every part that is wrong.
bool QuackapiReadJson(ClientContext &context, string json, const LogicalType &type, const string &loc_json, Value &out,
                      vector<QuackapiValidationIssue> &issues);

//! True when a DuckDB json_transform declaration contains a VARIANT leaf.
bool QuackapiDuckdbTransformHasVariant(const string &body_type);

//! Replace VARIANT leaves in a json_transform declaration with JSON so the
//! native JSON transformer can preserve other declared types such as DECIMAL.
bool QuackapiDuckdbTransformVariantLeavesAsJson(const string &body_type, string &normalized_body_type);

//! Restore only declaration-marked VARIANT leaves in an intermediate type.
bool QuackapiDuckdbTransformRestoreVariantLeaves(const LogicalType &intermediate_type, const string &body_type,
                                                 LogicalType &result_type);

} // namespace duckdb
