#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"
#include "yyjson.hpp"

#include <memory>

namespace duckdb {

using QuackapiJsonDocument = std::unique_ptr<duckdb_yyjson::yyjson_doc, decltype(&duckdb_yyjson::yyjson_doc_free)>;

//! Parse `text`, keeping each number as it was written. Null when it is not JSON.
QuackapiJsonDocument QuackapiReadJson(const string &text);

//! `value` as JSON text; "null" for no value.
string QuackapiWriteJson(duckdb_yyjson::yyjson_val *value);

//! A document that is being changed as JSON text. False when it cannot be written.
bool QuackapiWriteJson(duckdb_yyjson::yyjson_mut_doc *document, string &result);

//! The text of a JSON string; empty for anything else.
string QuackapiJsonString(duckdb_yyjson::yyjson_val *value);
string QuackapiJsonString(duckdb_yyjson::yyjson_mut_val *value);
//! Makes `value` a JSON string with a copy of `text`.
void QuackapiSetJsonString(duckdb_yyjson::yyjson_mut_doc *document, duckdb_yyjson::yyjson_mut_val *value,
                           const string &text);

//! The schemas of a JSON Schema document that `schema` refers to or combines, so that they describe the same value.
vector<duckdb_yyjson::yyjson_val *> QuackapiSchemasInPlace(duckdb_yyjson::yyjson_doc *document,
                                                           duckdb_yyjson::yyjson_val *schema);

//! Whether checking a value against this JSON Schema could come back to the same schema for the same value, and so
//! never end: {"anyOf": [{"$ref": "#"}]}. A schema that refers to itself for a part of the value is fine.
bool QuackapiSchemaNeverEnds(const string &schema);

} // namespace duckdb
