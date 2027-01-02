#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/parser/sql_statement.hpp"

#include "quackapi_postgres_call.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>

namespace duckdb {
class Connection;
class Expression;
class PreparedStatement;
struct QuackapiScriptDescription;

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
	//! When the handler must be described again even though the stamp still matches. Only a handler that reads an
	//! attached Postgres database expires: that catalog has no version to compare.
	std::chrono::steady_clock::time_point expires = std::chrono::steady_clock::time_point::max();
	//! Set when the handler is a single postgres_query call, which needs no plan at all.
	shared_ptr<const QuackapiPostgresCall> postgres_call;
	//! Whether QuackapiDirectSelect may run the statement. Cleared once binding rules it out.
	mutable std::atomic<bool> direct {false};
};

//! The $names in a handler's text.
struct QuackapiHandlerNames {
	//! In order, and as often as they stand there, outside literals and comments.
	vector<string> all;
	//! The names whose every use reads text, as in $q::VARCHAR. Any text is a valid value for these.
	case_insensitive_set_t text;
	//! The names cast to text and then to something else, as in $q::VARCHAR::INTEGER.
	case_insensitive_set_t text_then_cast;
};

//! A handler whose uses of an uploaded file's content, as in `$file.content`, each read a parameter of their own.
//!
//! Bound whole, a file is a STRUCT value, and DuckDB copies all of a constant STRUCT for every field that a
//! statement reads from it: twice when it binds the field and once when it folds the constant. For a 1 MB file
//! that was four copies of the file per request, a fifth of the request. With the content apart, the STRUCT is
//! bound with no content and is small.
struct QuackapiUploadFields {
	//! The handler with the new parameters. Empty when it has none.
	string sql;
	//! By new parameter: the PARAM of type UPLOAD whose content it is.
	case_insensitive_map_t<string> content_of;
	//! Those PARAMs.
	case_insensitive_set_t uploads;
};

//! Handler signatures by SQL text, with the declared columns of a BODY ARROW route in front.
//!
//! Without one, a request plans its handler twice: Prepare plans it to learn the parameter types,
//! and Execute plans it again with the values, because DuckDB never reuses the plan of a prepared
//! statement that reads a table. With one, the request plans once, with its values bound.
class QuackapiHandlerCache {
public:
	static constexpr idx_t MAX_ENTRIES = 1024;
	//! How long the parameter types of a handler over Postgres tables are trusted. A column whose type changed in
	//! that time still gets the right comparison: the request's SQL is planned against the current table, which
	//! casts the value once more.
	static constexpr std::chrono::seconds POSTGRES_LIFETIME = std::chrono::seconds(1);

	static QuackapiCatalogStamp Stamp(Connection &con);

	//! What was last remembered under `key`: the handler's SQL, with whatever else its description depends on. Use it
	//! only if its stamp equals the current one.
	shared_ptr<const QuackapiHandlerSignature> Find(Connection &con, const string &key);
	//! Remember `sql`, prepared after `stamp` was taken. Returns why not when it is unsafe to describe once, or null.
	const char *Store(Connection &con, const string &key, const string &sql, const QuackapiCatalogStamp &stamp,
	                  const PreparedStatement &prepared);
	//! Remember a handler of several statements.
	void Store(Connection &con, const string &key, const QuackapiCatalogStamp &stamp,
	           const QuackapiScriptDescription &description);

	//! json_transform_strict bound to a BODY TYPE, with the request body as its one input column.
	//! Binding parses every type name in the declaration with DuckDB's SQL parser, so it is done
	//! once per declaration, not per request. Throws what binding throws.
	shared_ptr<const Expression> BodyTransform(Connection &con, const string &body_type,
	                                           const QuackapiCatalogStamp &stamp);

	//! What `scan` makes of `sql`, kept so that a handler's text is read once and not for every request. `scan`
	//! must depend on the text alone.
	shared_ptr<const QuackapiHandlerNames> ParameterNames(const string &sql,
	                                                      QuackapiHandlerNames (*scan)(const string &));

	//! What `split` makes of `sql` for the PARAMs of type UPLOAD called `uploads`, kept like ParameterNames.
	shared_ptr<const QuackapiUploadFields> UploadFields(const string &sql, const vector<string> &uploads,
	                                                    QuackapiUploadFields (*split)(const string &,
	                                                                                  const vector<string> &));

private:
	//! What `known` has for `key`, or else what `make` makes.
	template <class T>
	shared_ptr<const T> Remember(unordered_map<string, shared_ptr<const T>> &known, const string &key,
	                             const std::function<T()> &make);
	void Insert(const string &key, shared_ptr<const QuackapiHandlerSignature> signature);

	std::mutex mutex;
	unordered_map<string, shared_ptr<const QuackapiHandlerSignature>> entries;
	unordered_map<string, shared_ptr<const QuackapiHandlerNames>> parameter_names;
	unordered_map<string, shared_ptr<const QuackapiUploadFields>> upload_fields;
	//! A BODY TYPE may name a user-defined type, so these depend on the catalog too.
	unordered_map<string, std::pair<QuackapiCatalogStamp, shared_ptr<const Expression>>> body_transforms;
};

} // namespace duckdb
