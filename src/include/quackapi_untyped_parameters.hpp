#pragma once

namespace duckdb {

class DatabaseInstance;

//! In SELECT {'q': $x}, upper($x) the first $x has no type when the statement is prepared without values. DuckDB gives
//! the parameter the type of the second one and then runs the plan as it is; the untyped value inside the struct
//! raises an INTERNAL error, which invalidates the whole database. DuckDB plans such a statement again when the first
//! typed use comes before the untyped one, but not in this order. This makes it do so in any order, for every
//! statement that is prepared: handlers, streams, middleware, hooks, error handlers and users' own PREPARE.
void RegisterQuackapiUntypedParameters(DatabaseInstance &db);

} // namespace duckdb
