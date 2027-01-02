#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

#include "quackapi_type_issue.hpp"

namespace duckdb {

class ClientContext;

//===--------------------------------------------------------------------===//
// What an API made from a table knows about it, and the filters its clients may use. CREATE API FOR TABLE and GraphQL
// share this, so that both accept the same values and compare them the same way.
//===--------------------------------------------------------------------===//

struct QuackapiTableColumn {
	string name;
	LogicalType type;
	string comment;
	bool generated = false;
	bool not_null = false;
	bool has_default = false;
	//! A masking policy decides what the caller sees.
	bool masked = false;
};

struct QuackapiForeignKey {
	vector<string> columns;
	//! `sql_name` of the table referred to.
	string table;
	vector<string> referenced_columns;
};

struct QuackapiTableShape {
	//! As the catalog spells it.
	string name;
	//! "database"."schema"."table"
	string sql_name;
	string comment;
	bool is_view = false;
	bool key_is_unique = false;
	//! A foreign key in another table refers to this one.
	bool is_referenced = false;
	vector<QuackapiTableColumn> columns;
	vector<string> primary_key;
	//! The columns of each primary key and unique constraint.
	vector<vector<string>> unique_columns;
	vector<QuackapiForeignKey> foreign_keys;

	const QuackapiTableColumn *Find(const string &name) const;
	//! Column names are case-insensitive in SQL, and KEY is written in SQL.
	const QuackapiTableColumn *FindKey(const string &key) const;
	//! Position of the column, ignoring case, or DConstants::INVALID_INDEX.
	idx_t IndexOf(const string &name) const;
};

//! Read a table or view. `key` is the column the API finds rows by. Must run inside a transaction; throws when there is
//! no such table.
QuackapiTableShape QuackapiReadTable(ClientContext &context, const string &table_name, const string &key);
//! The same, but false when there is no such table.
bool QuackapiTryReadTable(ClientContext &context, const string &table_name, const string &key,
                          QuackapiTableShape &shape);

bool QuackapiIsJsonShaped(const LogicalType &type);
bool QuackapiIsText(const LogicalType &type);
bool QuackapiHasOrder(const LogicalType &type);
//! Columns that can be compared with a value a client sent, and sorted by.
bool QuackapiIsComparable(const LogicalType &type);

enum class QuackapiFilterOperator : uint8_t { EQ, NE, GT, GTE, LT, LTE, IN, CONTAINS, ICONTAINS, STARTSWITH, ISNULL };

struct QuackapiFilterName {
	QuackapiFilterOperator op;
	const char *suffix;
	const char *description;
};

const vector<QuackapiFilterName> &QuackapiFilters();
bool QuackapiAllowsFilter(const LogicalType &type, QuackapiFilterOperator op);

//! The problem with a value for a column, or an empty `message`.
struct QuackapiValueProblem {
	string message;
	string type;
};

//! `text` is what a cast to the type reads. With `is_json`, it is cast to JSON first. `kind` is what the client wrote.
QuackapiValueProblem QuackapiCheckValue(ClientContext &context, const LogicalType &type, const string &text,
                                        bool is_json = false, QuackapiInputKind kind = QuackapiInputKind::TEXT);
//! Text that DuckDB casts to the type as the client meant it: a TIMESTAMP with an offset becomes UTC, for example.
string QuackapiCastableText(const LogicalType &type, const string &text);
//! Checks a value that a column will store and rewrites `text` so that the cast loses nothing of it. Unlike a value to
//! compare with, one that does not fit, such as a DATE with a time, is an issue.
bool QuackapiReadStored(ClientContext &context, const LogicalType &type, string &text, QuackapiInputKind kind,
                        bool is_json, const string &loc_json, vector<QuackapiValidationIssue> &issues);
//! `values` holds one value, or for IN the whole list.
QuackapiValueProblem QuackapiCheckFilter(ClientContext &context, const QuackapiTableColumn &column,
                                         QuackapiFilterOperator op, const vector<string> &values);

//! Collects the parameters of a statement. Every one is bound as text, and the SQL says what it is cast to.
class QuackapiTableParameters {
public:
	//! `reserved` is a parameter name the statement uses for something else.
	explicit QuackapiTableParameters(string reserved_p = string()) : reserved(std::move(reserved_p)) {
	}

	string Add(const string &text);
	//! For comparing with a column of this type.
	string AddTyped(const LogicalType &type, const string &text);
	//! For storing in a column of this type; the write itself casts to it.
	string AddStored(const LogicalType &type, const string &text, bool is_json);

	//! (name, value) in the order they were added.
	const vector<std::pair<string, string>> &Values() const {
		return values;
	}

private:
	string reserved;
	vector<std::pair<string, string>> values;
};

//! The condition as SQL over the column's quoted name.
string QuackapiFilterSql(const QuackapiTableColumn &column, QuackapiFilterOperator op, const vector<string> &values,
                         QuackapiTableParameters &parameters);

} // namespace duckdb
