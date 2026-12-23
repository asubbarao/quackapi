#pragma once

#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/unordered_set.hpp"

#include "quackapi_graphql_language.hpp"
#include "quackapi_route_call.hpp"
#include "quackapi_state.hpp"
#include "quackapi_table_shape.hpp"

namespace duckdb {

class Connection;

//===--------------------------------------------------------------------===//
// The GraphQL schema of one endpoint, made from its tables' columns, keys and foreign keys, and from its routes.
//===--------------------------------------------------------------------===//

enum class GraphqlTypeKind : uint8_t { SCALAR, OBJECT, ENUM, INPUT_OBJECT };

//! What a field of an object type answers with.
enum class GraphqlFieldKind : uint8_t {
	//! A column of the row. `index` is the column.
	COLUMN,
	//! The row or rows another table has for this one. `index` is the relation.
	RELATION,
	//! An aggregate over those rows. `index` is the relation.
	RELATION_AGGREGATE,
	//! Fields of Query and Mutation. `index` is the table.
	ROWS,
	ROW_BY_KEY,
	AGGREGATE,
	GROUPS,
	CREATE,
	UPDATE,
	REMOVE,
	//! What a CREATE ROUTE answers with. `index` is the route.
	ROUTE,
	//! A column of its rows. `index` is the place in the route's columns.
	ROUTE_COLUMN,
	//! Fields of an aggregate. The function's own fields are AGGREGATE_COLUMN.
	COUNT,
	GROUP_KEY,
	AGGREGATE_FUNCTION,
	AGGREGATE_COLUMN,
	//! __schema, __type and everything below them.
	INTROSPECTION,
	TYPENAME
};

struct GraphqlInput {
	string name;
	GraphqlTypeRef type;
	string description;
	//! As a GraphQL literal. Empty for none.
	string default_value;
	//! The column a filter, sort, key or body field is about.
	idx_t column = DConstants::INVALID_INDEX;
	//! The relation a filter follows.
	idx_t relation = DConstants::INVALID_INDEX;
	//! Of an operator inside a column's filter.
	QuackapiFilterOperator filter = QuackapiFilterOperator::EQ;
};

struct GraphqlField {
	string name;
	GraphqlTypeRef type;
	string description;
	vector<GraphqlInput> arguments;
	GraphqlFieldKind kind = GraphqlFieldKind::COLUMN;
	idx_t index = DConstants::INVALID_INDEX;
	//! SQL aggregate of an AGGREGATE_FUNCTION field.
	string function;
};

struct GraphqlEnumValue {
	string name;
	//! A column, when the enum lists columns.
	idx_t column = DConstants::INVALID_INDEX;
};

struct GraphqlType {
	string name;
	GraphqlTypeKind kind = GraphqlTypeKind::SCALAR;
	string description;
	vector<GraphqlField> fields;
	vector<GraphqlInput> inputs;
	vector<GraphqlEnumValue> values;

	const GraphqlField *FindField(const string &field) const;
	const GraphqlInput *FindInput(const string &input) const;
};

struct GraphqlRelation {
	idx_t table;
	vector<idx_t> columns;
	idx_t target;
	vector<idx_t> target_columns;
	bool to_many;
	//! At most one row of the target matches, by a constraint.
	bool target_is_unique;
};

struct GraphqlTable {
	//! As the catalog spells it.
	string name;
	QuackapiTableShape shape;
	//! Columns of the primary key; empty when there is none.
	vector<idx_t> key;
};

struct GraphqlRoute {
	QuackapiRouteCall call;
	//! What its answer calls the fields of its row type.
	vector<string> columns;
};

struct GraphqlDirectiveDefinition {
	string name;
	string description;
	vector<string> locations;
	vector<GraphqlInput> arguments;
};

class GraphqlSchema {
public:
	//! Query, then Mutation when a table is writable, then the rest in the order they were made.
	vector<GraphqlType> types;
	vector<GraphqlTable> tables;
	vector<GraphqlRelation> relations;
	vector<GraphqlRoute> routes;
	//! What `routes` was made from, kept so that its address stands for it.
	shared_ptr<const vector<QuackapiRoute>> live_routes;
	vector<GraphqlDirectiveDefinition> directives;
	//! Fields every query may use besides those of Query: __schema and __type.
	vector<GraphqlField> meta_fields;
	bool has_mutations = false;

	const GraphqlType *Find(const string &name) const;
	const GraphqlType &Get(const string &name) const;
	const GraphqlType *Root(const string &operation) const;
	//! A field of the type, __typename included, and the introspection fields on Query.
	const GraphqlField *FindField(const GraphqlType &type, const string &name) const;
	//! The schema in GraphQL's schema definition language.
	string ToSdl() const;

private:
	friend class GraphqlSchemaBuilder;
	unordered_map<string, idx_t> type_index;
};

//! What one endpoint exposes.
struct GraphqlEndpoint {
	vector<QuackapiGraphqlTable> tables;
	vector<QuackapiGraphqlRelation> relations;
	//! Rows of a list that has no `limit`.
	idx_t page_size = 100;
	//! Tables with a policy are shown only to callers who proved who they are.
	bool authenticated = false;
	//! Every route of the server; `tables` names the ones shown.
	shared_ptr<const vector<QuackapiRoute>> live_routes;
};

//! Runs in its own transaction. Tables that no longer exist are left out.
shared_ptr<const GraphqlSchema> GraphqlBuildSchema(Connection &con, const GraphqlEndpoint &endpoint);

//! The largest `limit` a list accepts.
idx_t GraphqlMaxPageSize(idx_t page_size);

} // namespace duckdb
