#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/typedefs.hpp"
#include "duckdb/common/vector.hpp"

#include <stdexcept>
#include <utility>

namespace duckdb {

//===--------------------------------------------------------------------===//
// GraphQL documents (spec of September 2025, sections 2 and 6): operations and fragments, not schema definitions.
//===--------------------------------------------------------------------===//

//! A position in the document, from 1. Line 0 means no position.
struct GraphqlLocation {
	uint32_t line = 0;
	uint32_t column = 0;
};

//! An error a client gets to see, in the shape of the spec's "errors" entries.
struct GraphqlError {
	string message;
	GraphqlLocation location;
	//! Response path as a JSON array. Empty for an error that no field caused.
	string path;
	//! extensions.code
	string code;

	string ToJson() const;
};

//! The item with this name, or null.
template <class T>
const T *GraphqlFind(const vector<T> &items, const string &name) {
	for (auto &item : items) {
		if (item.name == name) {
			return &item;
		}
	}
	return nullptr;
}

//! Ends the request with these errors.
class GraphqlException : public std::runtime_error {
public:
	explicit GraphqlException(vector<GraphqlError> errors_p)
	    : std::runtime_error(errors_p[0].message), errors(std::move(errors_p)) {
	}
	GraphqlException(string message, GraphqlLocation location, string code)
	    : GraphqlException(vector<GraphqlError> {{std::move(message), location, string(), std::move(code)}}) {
	}
	vector<GraphqlError> errors;
};

constexpr const char *GRAPHQL_PARSE_FAILED = "GRAPHQL_PARSE_FAILED";
constexpr const char *GRAPHQL_VALIDATION_FAILED = "GRAPHQL_VALIDATION_FAILED";
constexpr const char *GRAPHQL_BAD_USER_INPUT = "BAD_USER_INPUT";
constexpr const char *GRAPHQL_FORBIDDEN = "FORBIDDEN";
constexpr const char *GRAPHQL_UNAUTHENTICATED = "UNAUTHENTICATED";
constexpr const char *GRAPHQL_NOT_FOUND = "NOT_FOUND";
constexpr const char *GRAPHQL_RATE_LIMITED = "RATE_LIMITED";
constexpr const char *GRAPHQL_CONFLICT = "CONFLICT";
constexpr const char *GRAPHQL_TOO_COMPLEX = "QUERY_TOO_COMPLEX";
constexpr const char *GRAPHQL_TIMEOUT = "TIMEOUT";
constexpr const char *GRAPHQL_EXECUTION_FAILED = "EXECUTION_FAILED";

//! `Name`, `[Type]`, each with an optional `!`.
struct GraphqlTypeRef {
	string name;
	bool non_null = false;
	//! The item type of a list; empty for a named type.
	vector<GraphqlTypeRef> item;

	static GraphqlTypeRef Named(string name, bool non_null = false);
	static GraphqlTypeRef List(GraphqlTypeRef item, bool non_null = false);
	bool IsList() const {
		return !item.empty();
	}
	const string &BaseName() const {
		return IsList() ? item[0].BaseName() : name;
	}
	GraphqlTypeRef Nullable() const {
		auto copy = *this;
		copy.non_null = false;
		return copy;
	}
	string ToString() const;
};

enum class GraphqlValueKind : uint8_t { VARIABLE, INT, FLOAT, STRING, BOOLEAN, NULL_VALUE, ENUM, LIST, OBJECT };

//! A literal of the document, or a value out of the request's JSON variables.
struct GraphqlValue {
	GraphqlValueKind kind = GraphqlValueKind::NULL_VALUE;
	//! The variable's name, the number as written, the string's content, true/false, or the enum value.
	string text;
	vector<GraphqlValue> items;
	vector<std::pair<string, GraphqlValue>> fields;
	GraphqlLocation location;
	//! JSON has no enum values: there a string stands for one.
	bool from_json = false;

	bool IsNull() const {
		return kind == GraphqlValueKind::NULL_VALUE;
	}
	//! As GraphQL text, for messages and to compare two values.
	string ToString() const;
	string ToJson() const;
};

//! The value under this name, or null.
const GraphqlValue *GraphqlFindValue(const vector<std::pair<string, GraphqlValue>> &values, const string &name);

struct GraphqlArgument {
	string name;
	GraphqlValue value;
	GraphqlLocation location;
};

struct GraphqlDirective {
	string name;
	vector<GraphqlArgument> arguments;
	GraphqlLocation location;
};

enum class GraphqlSelectionKind : uint8_t { FIELD, FRAGMENT_SPREAD, INLINE_FRAGMENT };

struct GraphqlSelection {
	GraphqlSelectionKind kind = GraphqlSelectionKind::FIELD;
	string alias;
	//! The field, or the fragment that is spread.
	string name;
	//! An inline fragment's type; may be empty.
	string type_condition;
	vector<GraphqlArgument> arguments;
	vector<GraphqlDirective> directives;
	bool has_selections = false;
	vector<GraphqlSelection> selections;
	GraphqlLocation location;

	const string &ResponseKey() const {
		return alias.empty() ? name : alias;
	}
};

struct GraphqlVariable {
	string name;
	GraphqlTypeRef type;
	bool has_default = false;
	GraphqlValue default_value;
	vector<GraphqlDirective> directives;
	GraphqlLocation location;
};

//! An operation or a fragment definition.
struct GraphqlDefinition {
	//! "query", "mutation", "subscription" or "fragment".
	string kind;
	string name;
	//! A fragment's type.
	string type_condition;
	vector<GraphqlVariable> variables;
	vector<GraphqlDirective> directives;
	vector<GraphqlSelection> selections;
	GraphqlLocation location;
};

struct GraphqlDocument {
	vector<GraphqlDefinition> operations;
	vector<GraphqlDefinition> fragments;
};

//! Throws GraphqlException for text that is not a GraphQL document.
GraphqlDocument GraphqlParse(const string &text);
//! `[Int!]!`; for types the schema itself is written with.
GraphqlTypeRef GraphqlParseType(const string &text);

//! /[_A-Za-z][_0-9A-Za-z]*/
bool GraphqlIsName(const string &text);

//! `text` as a JSON string.
string GraphqlQuoteJson(const string &text);

} // namespace duckdb
