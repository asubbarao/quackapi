#pragma once

#include "duckdb/function/function_set.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

//! Registers a function with what `duckdb_functions()` says about it: a description, the names of its positional
//! parameters, an example and a category. Every function of Quackapi is registered through these, and described in
//! quackapi_function_docs.cpp.
void QuackapiRegister(ExtensionLoader &loader, ScalarFunctionSet functions);
void QuackapiRegister(ExtensionLoader &loader, TableFunctionSet functions);
void QuackapiRegister(ExtensionLoader &loader, ScalarFunction function);
void QuackapiRegister(ExtensionLoader &loader, TableFunction function);

//! The same for scalar functions that can fail while they run. DuckDB 2.0 reports an exception from any other scalar
//! as an INTERNAL error.
void RegisterFallible(ExtensionLoader &loader, ScalarFunctionSet functions);
void RegisterFallible(ExtensionLoader &loader, ScalarFunction function);

} // namespace duckdb
