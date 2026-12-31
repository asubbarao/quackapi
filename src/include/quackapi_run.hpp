#pragma once

namespace duckdb {

class ExtensionLoader;

//! quackapi_run, quackapi_run_lines, and the setting that names the programs they may start.
void RegisterQuackapiRunFunctions(ExtensionLoader &loader);

} // namespace duckdb
