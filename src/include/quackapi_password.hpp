#pragma once

namespace duckdb {

class ExtensionLoader;

//! quackapi_hash_password(password) and quackapi_verify_password(password, hash).
void RegisterQuackapiPasswordFunctions(ExtensionLoader &loader);

} // namespace duckdb
