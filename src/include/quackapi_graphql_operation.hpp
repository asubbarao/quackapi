#pragma once

#include "quackapi_graphql_schema.hpp"

namespace duckdb {

struct GraphqlLimits {
	//! Levels of nested fields. Introspection has a limit of its own.
	idx_t max_depth = 10;
	//! Rows a query could answer with, counting every list at its limit.
	idx_t max_rows = 100000;
	//! Whether __schema and __type answer.
	bool introspection = true;
};

//! One field to answer: fragments expanded, @skip and @include applied, equal response keys merged.
struct GraphqlSelected {
	string key;
	const GraphqlField *field = nullptr;
	//! Name of the type the field belongs to.
	string parent;
	//! Coerced to the argument's type, variables replaced and defaults filled in. One that was not sent is missing.
	vector<std::pair<string, GraphqlValue>> arguments;
	vector<GraphqlSelected> selections;
	GraphqlLocation location;

	const GraphqlValue *Argument(const string &name) const {
		return GraphqlFindValue(arguments, name);
	}
};

struct GraphqlOperation {
	bool is_mutation = false;
	vector<GraphqlSelected> fields;
};

//! Validate the document against the schema (section 5 of the spec), pick the operation, and coerce its variables.
//! `variables` is an object value. Throws GraphqlException with everything that is wrong.
GraphqlOperation GraphqlPrepareOperation(const GraphqlSchema &schema, const GraphqlDocument &document,
                                         const string &operation_name, const GraphqlValue &variables,
                                         const GraphqlLimits &limits);

} // namespace duckdb
