#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/parser/sql_statement.hpp"

#include <atomic>
#include <mutex>

namespace duckdb {
class Connection;
class Expression;
class PreparedStatement;

//! The catalogs a handler was described against. DDL, ATTACH or DETACH changes it.
struct QuackapiCatalogStamp {
	//! False when a change could go unnoticed, so nothing described under it may be reused.
	bool valid = false;
	Identifier default_database;
	//! (catalog oid, catalog version), sorted.
	vector<std::pair<idx_t, idx_t>> versions;

	bool operator==(const QuackapiCatalogStamp &other) const {
		return valid && other.valid && default_database == other.default_database && versions == other.versions;
	}
};

//! What binding a request needs to know about a handler: its parsed text and its parameters.
//! Holds no plan, connection or catalog reference, so it can neither carry one request's state
//! into another nor keep the database alive.
struct QuackapiHandlerSignature {
	unique_ptr<SQLStatement> statement;
	identifier_map_t<idx_t> named_parameters;
	case_insensitive_map_t<LogicalType> expected_types;
	QuackapiCatalogStamp stamp;
	//! Whether QuackapiDirectSelect may run the statement. Cleared once binding rules it out.
	mutable std::atomic<bool> direct {false};
};

//! Handler signatures by SQL text.
//!
//! Without one, a request plans its handler twice: Prepare plans it to learn the parameter types,
//! and Execute plans it again with the values, because DuckDB never reuses the plan of a prepared
//! statement that reads a table. With one, the request plans once, with its values bound.
class QuackapiHandlerCache {
public:
	static constexpr idx_t MAX_ENTRIES = 1024;

	static QuackapiCatalogStamp Stamp(Connection &con);

	shared_ptr<const QuackapiHandlerSignature> Find(const string &sql, const QuackapiCatalogStamp &stamp);
	//! Remember `sql`, prepared after `stamp` was taken. Ignores a handler that is unsafe to describe once.
	void Store(Connection &con, const string &sql, const QuackapiCatalogStamp &stamp,
	           const PreparedStatement &prepared);

	//! json_transform_strict bound to a BODY TYPE, with the request body as its one input column.
	//! Binding parses every type name in the declaration with DuckDB's SQL parser, so it is done
	//! once per declaration, not per request. Throws what binding throws.
	shared_ptr<const Expression> BodyTransform(Connection &con, const string &body_type,
	                                           const QuackapiCatalogStamp &stamp);

private:
	std::mutex mutex;
	unordered_map<string, shared_ptr<const QuackapiHandlerSignature>> entries;
	//! A BODY TYPE may name a user-defined type, so these depend on the catalog too.
	unordered_map<string, std::pair<QuackapiCatalogStamp, shared_ptr<const Expression>>> body_transforms;
};

} // namespace duckdb
