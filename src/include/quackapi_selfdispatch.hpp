//===----------------------------------------------------------------------===//
// quackapi_selfdispatch.hpp
//
// quackapi_selfdispatch(sql) and quackapi_selfdispatch([sql, ...]): SQL that runs SQL text on new connections to this
// database, and gives back one receipt for each text.
//===----------------------------------------------------------------------===//
#pragma once

#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

void RegisterQuackapiSelfdispatch(ExtensionLoader &loader);

} // namespace duckdb
