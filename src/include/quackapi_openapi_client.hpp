#pragma once

#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

//! quackapi_openapi_macros: SQL that calls the operations of another service's OpenAPI document.
void RegisterQuackapiOpenApiClient(ExtensionLoader &loader);

} // namespace duckdb
