#pragma once

#include "duckdb/common/string.hpp"
#include "yyjson.hpp"

#include <memory>

namespace duckdb {

using QuackapiJsonDocument = std::unique_ptr<duckdb_yyjson::yyjson_doc, decltype(&duckdb_yyjson::yyjson_doc_free)>;

//! Parse `text`, keeping each number as it was written. Null when it is not JSON.
QuackapiJsonDocument QuackapiReadJson(const string &text);

//! `value` as JSON text; "null" for no value.
string QuackapiWriteJson(duckdb_yyjson::yyjson_val *value);

//! The text of a JSON string; empty for anything else.
string QuackapiJsonString(duckdb_yyjson::yyjson_val *value);

} // namespace duckdb
