#include "quackapi_graphql_schema.hpp"

#include <algorithm>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"

#include "quackapi_policy.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_yyjson.hpp"
#include "yyjson.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

namespace {

constexpr idx_t LARGEST_PAGE = 1000;

using TypeRef = GraphqlTypeRef;

//! SQL allows any text as a name, GraphQL only /[_A-Za-z][_0-9A-Za-z]*/ and keeps names starting with __ for itself.
string ToGraphqlName(const string &name) {
	string result;
	for (auto c : name) {
		result += StringUtil::CharacterIsAlpha(c) || StringUtil::CharacterIsDigit(c) ? c : '_';
	}
	while (StringUtil::StartsWith(result, "__")) {
		result.erase(0, 1);
	}
	if (result.empty() || StringUtil::CharacterIsDigit(result[0])) {
		result.insert(0, "_");
	}
	return result;
}

//! Hands out names that are unique within one type, or among the types. A taken name gets a trailing underscore.
class Names {
public:
	string Take(string name) {
		while (!used.insert(name).second) {
			name += "_";
		}
		return name;
	}
	bool IsFree(const string &name) const {
		return used.count(name) == 0;
	}

private:
	unordered_set<string> used;
};

//! The introspection types of the spec (section 4), as "name(argument: Type = default): Type".
struct IntrospectionType {
	const char *name;
	vector<const char *> fields;
};

const vector<IntrospectionType> &IntrospectionTypes() {
	static const vector<IntrospectionType> types = {
	    {"__Schema",
	     {"description: String", "types: [__Type!]!", "queryType: __Type!", "mutationType: __Type",
	      "subscriptionType: __Type", "directives: [__Directive!]!"}},
	    {"__Type",
	     {"kind: __TypeKind!", "name: String", "description: String", "specifiedByURL: String",
	      "fields(includeDeprecated: Boolean = false): [__Field!]", "interfaces: [__Type!]", "possibleTypes: [__Type!]",
	      "enumValues(includeDeprecated: Boolean = false): [__EnumValue!]",
	      "inputFields(includeDeprecated: Boolean = false): [__InputValue!]", "ofType: __Type", "isOneOf: Boolean"}},
	    {"__Field",
	     {"name: String!", "description: String", "args(includeDeprecated: Boolean = false): [__InputValue!]!",
	      "type: __Type!", "isDeprecated: Boolean!", "deprecationReason: String"}},
	    {"__InputValue",
	     {"name: String!", "description: String", "type: __Type!", "defaultValue: String", "isDeprecated: Boolean!",
	      "deprecationReason: String"}},
	    {"__EnumValue",
	     {"name: String!", "description: String", "isDeprecated: Boolean!", "deprecationReason: String"}},
	    {"__Directive",
	     {"name: String!", "description: String", "isRepeatable: Boolean!", "locations: [__DirectiveLocation!]!",
	      "args(includeDeprecated: Boolean = false): [__InputValue!]!"}}};
	return types;
}

struct ScalarDescription {
	const char *name;
	const char *description;
};

//! The spec's own scalars have no description here; every client knows them.
const ScalarDescription SCALARS[] = {
    {"Int", ""},
    {"Float", ""},
    {"String", ""},
    {"Boolean", ""},
    {"BigInt", "A whole number of any size, answered as a JSON number. Send it as a string when your client would "
               "round it."},
    {"Decimal", "An exact decimal number, answered as a JSON number. Send it as a string to keep every digit."},
    {"Date", "A date, as YYYY-MM-DD."},
    {"Time", "A time of day, as HH:MM:SS with an optional fraction."},
    {"Timestamp", "A date and time, as YYYY-MM-DD HH:MM:SS with an optional fraction and offset."},
    {"UUID", "A UUID."},
    {"JSON", "Any JSON value."}};

const char *ScalarFor(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		return "Boolean";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
		return "Int";
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::BIGNUM:
		return "BigInt";
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		return "Float";
	case LogicalTypeId::DECIMAL:
		return "Decimal";
	case LogicalTypeId::DATE:
		return "Date";
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIME_TZ:
		return "Time";
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return "Timestamp";
	case LogicalTypeId::UUID:
		return "UUID";
	default:
		return QuackapiIsJsonShaped(type) ? "JSON" : "String";
	}
}

bool IsSummable(const LogicalType &type) {
	return type.IsNumeric();
}

string JoinColumnNames(const GraphqlTable &table, const vector<idx_t> &columns) {
	string result;
	for (auto column : columns) {
		result += (result.empty() ? "" : "_") + table.shape.columns[column].name;
	}
	return result;
}

//! author_id -> author, authorId -> author. Empty when the column is not named that way.
string WithoutIdSuffix(const string &column) {
	for (auto suffix : {"_id", "Id", "_ID"}) {
		if (StringUtil::EndsWith(column, suffix) && column.size() > string(suffix).size()) {
			return column.substr(0, column.size() - string(suffix).size());
		}
	}
	return string();
}

} // namespace

idx_t GraphqlMaxPageSize(idx_t page_size) {
	return MaxValue(page_size, LARGEST_PAGE);
}

class GraphqlSchemaBuilder {
public:
	GraphqlSchemaBuilder(ClientContext &context_p, const GraphqlEndpoint &endpoint_p, GraphqlSchema &schema_p)
	    : context(context_p), endpoint(endpoint_p), schema(schema_p) {
	}

	void Build() {
		for (auto name : {"Query", "Mutation", "Subscription", "ID"}) {
			type_names.Take(name);
		}
		for (auto &scalar : SCALARS) {
			type_names.Take(scalar.name);
		}
		ReadTables();
		ReadRelations();
		GraphqlType query;
		query.name = "Query";
		query.kind = GraphqlTypeKind::OBJECT;
		GraphqlType mutation;
		mutation.name = "Mutation";
		mutation.kind = GraphqlTypeKind::OBJECT;
		mutation.description = "All fields of one mutation are applied together, or none of them.";
		// Root fields named after a table come first, so that no generated name takes their place.
		Names query_names;
		vector<string> row_fields;
		for (auto &type_name : table_types) {
			row_fields.push_back(query_names.Take(type_name));
		}
		Names mutation_names;
		schema.types.resize(2);
		for (idx_t i = 0; i < schema.routes.size(); i++) {
			const bool reads = schema.routes[i].call.route.method == "GET";
			AddRouteField(i, reads ? query_names : mutation_names, reads ? query : mutation);
		}
		for (idx_t i = 0; i < schema.tables.size(); i++) {
			AddTableTypes(i);
			AddQueryFields(i, row_fields[i], query_names, query);
			AddMutationFields(i, mutation_names, mutation);
		}
		schema.has_mutations = !mutation.fields.empty();
		if (query.fields.empty()) {
			query.fields.push_back(
			    Field("_empty", TypeRef::Named(Scalar("String"), true), GraphqlFieldKind::TYPENAME, 0));
			query.fields[0].description = "This API only has mutations, and GraphQL wants at least one field here.";
		}
		schema.types[0] = std::move(query);
		schema.types[1] = std::move(mutation);
		if (!schema.has_mutations) {
			schema.types.erase(schema.types.begin() + 1);
		}
		Scalar("Boolean");
		Scalar("String");
		AddIntrospection();
		for (idx_t i = 0; i < schema.types.size(); i++) {
			schema.type_index[schema.types[i].name] = i;
		}
	}

private:
	void ReadTables() {
		unordered_set<string> seen;
		for (auto &entry : endpoint.tables) {
			GraphqlTable table;
			if (entry.is_route || !QuackapiTryReadTable(context, entry.name, string(), table.shape) ||
			    !seen.insert(table.shape.sql_name).second) {
				continue;
			}
			QuackapiTablePolicy policy;
			if (!QuackapiGetTableReadPolicy(*context.db, table.shape.name, endpoint.authenticated,
			                                QuackapiGetTenant(context), policy)) {
				continue;
			}
			for (auto &mask : policy.masks) {
				auto column = table.shape.IndexOf(mask.first);
				if (column != DConstants::INVALID_INDEX) {
					table.shape.columns[column].masked = true;
				}
			}
			table.name = table.shape.name;
			for (auto &column : table.shape.primary_key) {
				table.key.push_back(table.shape.IndexOf(column));
			}
			schema.tables.push_back(std::move(table));
			writes.push_back(entry.writes);
		}
		for (auto &table : schema.tables) {
			table_types.push_back(type_names.Take(ToGraphqlName(table.name)));
		}
		fields.resize(schema.tables.size());
		relation_names.resize(schema.tables.size());
		for (idx_t i = 0; i < schema.tables.size(); i++) {
			for (auto &column : schema.tables[i].shape.columns) {
				column_names[i].push_back(fields[i].Take(ToGraphqlName(column.name)));
			}
		}
	}

	idx_t FindTable(const string &sql_name) const {
		for (idx_t i = 0; i < schema.tables.size(); i++) {
			// A foreign key keeps the spelling it was declared with.
			if (StringUtil::CIEquals(schema.tables[i].shape.sql_name, sql_name)) {
				return i;
			}
		}
		return DConstants::INVALID_INDEX;
	}

	idx_t FindTableByName(const string &name) const {
		for (idx_t i = 0; i < schema.tables.size(); i++) {
			if (StringUtil::CIEquals(schema.tables[i].name, name)) {
				return i;
			}
		}
		return DConstants::INVALID_INDEX;
	}

	static bool FindColumns(const GraphqlTable &table, const vector<string> &names, vector<idx_t> &result) {
		for (auto &name : names) {
			result.push_back(table.shape.IndexOf(name));
			if (result.back() == DConstants::INVALID_INDEX) {
				return false;
			}
		}
		return !names.empty();
	}

	//! A mask can make different values the same, so a masked column no longer tells rows apart.
	static bool AnyMasked(const GraphqlTable &table, const vector<idx_t> &columns) {
		return std::any_of(columns.begin(), columns.end(),
		                   [&](idx_t column) { return table.shape.columns[column].masked; });
	}

	static bool IsUnique(const GraphqlTable &table, const vector<idx_t> &columns) {
		for (auto &unique : table.shape.unique_columns) {
			vector<idx_t> indexes;
			FindColumns(table, unique, indexes);
			// Rows that agree on more columns than a key has still agree on the key.
			if (!AnyMasked(table, indexes) && std::all_of(indexes.begin(), indexes.end(), [&](idx_t index) {
				    return std::find(columns.begin(), columns.end(), index) != columns.end();
			    })) {
				return true;
			}
		}
		return false;
	}

	void AddRelation(idx_t table, vector<idx_t> columns, idx_t target, vector<idx_t> target_columns, bool to_many,
	                 const string &name) {
		GraphqlRelation relation;
		relation.table = table;
		relation.columns = std::move(columns);
		relation.target = target;
		relation.target_columns = std::move(target_columns);
		relation.target_is_unique = IsUnique(schema.tables[target], relation.target_columns);
		relation.to_many = to_many && !relation.target_is_unique;
		relation_names[table].emplace_back(fields[table].Take(name), schema.relations.size());
		schema.relations.push_back(std::move(relation));
	}

	bool HasRelation(idx_t table, const vector<idx_t> &columns, idx_t target,
	                 const vector<idx_t> &target_columns) const {
		for (auto &relation : schema.relations) {
			if (relation.table == table && relation.columns == columns && relation.target == target &&
			    relation.target_columns == target_columns) {
				return true;
			}
		}
		return false;
	}

	string RelationName(idx_t table, const string &name, const string &columns) const {
		auto result = ToGraphqlName(name);
		return fields[table].IsFree(result) ? result : ToGraphqlName(name + "_by_" + columns);
	}

	//! Relations someone declared come first and keep their names; one that repeats a foreign key replaces it.
	void ReadRelations() {
		for (auto &declared : endpoint.relations) {
			auto table = FindTableByName(declared.table);
			auto target = FindTableByName(declared.target);
			vector<idx_t> columns, target_columns;
			if (table == DConstants::INVALID_INDEX || target == DConstants::INVALID_INDEX ||
			    !FindColumns(schema.tables[table], declared.columns, columns) ||
			    !FindColumns(schema.tables[target], declared.target_columns, target_columns)) {
				continue;
			}
			AddRelation(table, columns, target, target_columns, false, declared.name);
			if (!declared.inverse.empty()) {
				AddRelation(target, target_columns, table, columns, true, declared.inverse);
			}
		}
		struct Key {
			idx_t table, target;
			vector<idx_t> columns, target_columns;
		};
		vector<Key> keys;
		for (idx_t i = 0; i < schema.tables.size(); i++) {
			for (auto &foreign_key : schema.tables[i].shape.foreign_keys) {
				Key key;
				key.table = i;
				key.target = FindTable(foreign_key.table);
				if (key.target != DConstants::INVALID_INDEX &&
				    FindColumns(schema.tables[i], foreign_key.columns, key.columns) &&
				    FindColumns(schema.tables[key.target], foreign_key.referenced_columns, key.target_columns)) {
					keys.push_back(std::move(key));
				}
			}
		}
		for (auto &key : keys) {
			auto &table = schema.tables[key.table];
			auto &target = schema.tables[key.target];
			auto column_text = JoinColumnNames(table, key.columns);
			if (!HasRelation(key.table, key.columns, key.target, key.target_columns)) {
				auto name = key.columns.size() == 1 ? WithoutIdSuffix(column_text) : string();
				AddRelation(key.table, key.columns, key.target, key.target_columns, false,
				            RelationName(key.table, name.empty() ? target.name : name, column_text));
			}
			if (!HasRelation(key.target, key.target_columns, key.table, key.columns)) {
				const auto same_pair = std::count_if(keys.begin(), keys.end(), [&](const Key &other) {
					return other.table == key.table && other.target == key.target;
				});
				AddRelation(key.target, key.target_columns, key.table, key.columns, true,
				            same_pair > 1 ? ToGraphqlName(table.name + "_by_" + column_text)
				                          : RelationName(key.target, table.name, column_text));
			}
		}
	}

	//===--------------------------------------------------------------------===//
	// Types
	//===--------------------------------------------------------------------===//

	GraphqlType &AddType(GraphqlTypeKind kind, const string &name, const string &description = string()) {
		GraphqlType type;
		type.kind = kind;
		type.name = name;
		type.description = description;
		schema.types.push_back(std::move(type));
		return schema.types.back();
	}

	string Scalar(const string &name) {
		if (made.insert(name).second) {
			for (auto &scalar : SCALARS) {
				if (name == scalar.name) {
					AddType(GraphqlTypeKind::SCALAR, name, scalar.description);
				}
			}
		}
		return name;
	}

	//! A named ENUM is one type for all columns that use it. Without a name it is called after its column.
	string EnumType(const LogicalType &type, const string &table_type, const string &column_name) {
		vector<string> values;
		for (idx_t i = 0; i < duckdb::EnumType::GetSize(type); i++) {
			values.push_back(duckdb::EnumType::GetString(type, i).GetString());
		}
		return EnumType(type.HasAlias() ? type.GetAlias() : table_type + "_" + column_name, values);
	}

	//! String when a value is not a name in GraphQL.
	string EnumType(const string &name, const vector<string> &values) {
		string key = name + ":";
		for (auto &value : values) {
			if (!GraphqlIsName(value) || StringUtil::StartsWith(value, "__") || value == "true" || value == "false" ||
			    value == "null") {
				return Scalar("String");
			}
			key += value + ",";
		}
		if (values.empty()) {
			return Scalar("String");
		}
		auto found = enums.find(key);
		if (found != enums.end()) {
			return found->second;
		}
		auto type_name = type_names.Take(ToGraphqlName(name));
		auto &result = AddType(GraphqlTypeKind::ENUM, type_name);
		for (auto &value : values) {
			GraphqlEnumValue enum_value;
			enum_value.name = value;
			result.values.push_back(std::move(enum_value));
		}
		enums[key] = type_name;
		return type_name;
	}

	string ScalarOrEnum(const LogicalType &type, idx_t table, idx_t column) {
		return type.id() == LogicalTypeId::ENUM ? EnumType(type, table_types[table], column_names[table][column])
		                                        : Scalar(ScalarFor(type));
	}

	TypeRef ColumnType(idx_t table, idx_t column, bool non_null) {
		auto &type = schema.tables[table].shape.columns[column].type;
		if (type.id() == LogicalTypeId::LIST && !QuackapiIsJsonShaped(ListType::GetChildType(type))) {
			return TypeRef::List(TypeRef::Named(ScalarOrEnum(ListType::GetChildType(type), table, column)), non_null);
		}
		return TypeRef::Named(ScalarOrEnum(type, table, column), non_null);
	}

	static GraphqlInput Input(const string &name, TypeRef type, const string &description = string()) {
		GraphqlInput input;
		input.name = name;
		input.type = std::move(type);
		input.description = description;
		return input;
	}

	//! The operators a column can be filtered with. Columns that answer with the same type share them.
	string FilterType(idx_t table, idx_t column) {
		auto &type = schema.tables[table].shape.columns[column].type;
		auto value_type = ColumnType(table, column, false);
		string key = value_type.ToString();
		for (auto &filter : QuackapiFilters()) {
			key += QuackapiAllowsFilter(type, filter.op) ? "1" : "0";
		}
		auto found = filters.find(key);
		if (found != filters.end()) {
			return found->second;
		}
		const bool is_list = value_type.IsList();
		auto name = type_names.Take(value_type.BaseName() + (is_list ? "ListFilter" : "Filter"));
		GraphqlType result;
		result.name = name;
		result.kind = GraphqlTypeKind::INPUT_OBJECT;
		for (auto &filter : QuackapiFilters()) {
			if (!QuackapiAllowsFilter(type, filter.op)) {
				continue;
			}
			auto operand = value_type;
			string description = "Rows " + string(filter.op == QuackapiFilterOperator::ISNULL ? "where it is " : "") +
			                     filter.description;
			if (filter.op == QuackapiFilterOperator::IN) {
				operand.non_null = true;
				operand = TypeRef::List(std::move(operand));
				description = "Rows equal to one of these values (at most 100)";
			} else if (filter.op == QuackapiFilterOperator::ISNULL) {
				operand = TypeRef::Named(Scalar("Boolean"));
			}
			auto input = Input(filter.suffix, std::move(operand), description);
			input.filter = filter.op;
			result.inputs.push_back(std::move(input));
		}
		schema.types.push_back(std::move(result));
		filters[key] = name;
		return name;
	}

	string OrderDirection() {
		if (direction.empty()) {
			direction = type_names.Take("OrderDirection");
			auto &type = AddType(GraphqlTypeKind::ENUM, direction, "Rows without a value come last either way.");
			for (auto name : {"asc", "desc"}) {
				GraphqlEnumValue value;
				value.name = name;
				type.values.push_back(std::move(value));
			}
		}
		return direction;
	}

	//! Types about one table. Names are fixed before any type is made, because tables refer to each other.
	struct TableNames {
		string filter, order, columns, aggregate, group, group_key, group_order;
	};

	const TableNames &NamesOf(idx_t table) {
		auto found = table_names.find(table);
		if (found != table_names.end()) {
			return found->second;
		}
		auto &base = table_types[table];
		TableNames names;
		names.filter = type_names.Take(base + "_filter");
		names.order = type_names.Take(base + "_order");
		names.columns = type_names.Take(base + "_column");
		names.aggregate = type_names.Take(base + "_aggregate");
		names.group = type_names.Take(base + "_group");
		names.group_key = type_names.Take(base + "_group_key");
		names.group_order = type_names.Take(base + "_group_order");
		return table_names.emplace(table, std::move(names)).first->second;
	}

	vector<GraphqlInput> ListArguments(idx_t table) {
		auto &names = NamesOf(table);
		vector<GraphqlInput> arguments;
		arguments.push_back(Input("where", TypeRef::Named(names.filter)));
		if (HasSortableColumn(table)) {
			arguments.push_back(Input("order_by", TypeRef::List(TypeRef::Named(names.order, true)),
			                          "Several columns sort in the order given."));
		}
		AddPaging(arguments);
		auto &key = schema.tables[table].key;
		if (key.size() == 1 && QuackapiHasOrder(schema.tables[table].shape.columns[key[0]].type)) {
			auto after = Input("after", ColumnType(table, key[0], false),
			                   "Rows after the one with this " + schema.tables[table].shape.columns[key[0]].name +
			                       ", to page without offset. Only with rows ordered by it.");
			after.column = key[0];
			arguments.push_back(std::move(after));
		}
		return arguments;
	}

	void AddPaging(vector<GraphqlInput> &arguments) {
		auto limit = Input("limit", TypeRef::Named(Scalar("Int")),
		                   "At most " + std::to_string(GraphqlMaxPageSize(endpoint.page_size)) + ".");
		limit.default_value = std::to_string(endpoint.page_size);
		arguments.push_back(std::move(limit));
		auto offset = Input("offset", TypeRef::Named(Scalar("Int")));
		offset.default_value = "0";
		arguments.push_back(std::move(offset));
	}

	bool HasSortableColumn(idx_t table) const {
		auto &columns = schema.tables[table].shape.columns;
		return std::any_of(columns.begin(), columns.end(),
		                   [](const QuackapiTableColumn &column) { return QuackapiIsComparable(column.type); });
	}

	static GraphqlField Field(const string &name, TypeRef type, GraphqlFieldKind kind,
	                          idx_t index = DConstants::INVALID_INDEX) {
		GraphqlField field;
		field.name = name;
		field.type = std::move(type);
		field.kind = kind;
		field.index = index;
		return field;
	}

	void AddTableTypes(idx_t table) {
		AddRowType(table);
		AddFilterType(table);
		AddOrderTypes(table);
		AddAggregateTypes(table);
	}

	void AddRowType(idx_t table) {
		auto &shape = schema.tables[table].shape;
		GraphqlType type;
		type.name = table_types[table];
		type.kind = GraphqlTypeKind::OBJECT;
		type.description = shape.comment;
		for (idx_t i = 0; i < shape.columns.size(); i++) {
			// A mask can answer NULL for a column that never holds one.
			auto field = Field(column_names[table][i], ColumnType(table, i, false), GraphqlFieldKind::COLUMN, i);
			field.type.non_null = shape.columns[i].not_null && !shape.columns[i].masked;
			field.description = shape.columns[i].comment;
			type.fields.push_back(std::move(field));
		}
		for (auto &entry : relation_names[table]) {
			auto &relation = schema.relations[entry.second];
			auto &target_type = table_types[relation.target];
			if (!relation.to_many) {
				type.fields.push_back(
				    Field(entry.first, TypeRef::Named(target_type), GraphqlFieldKind::RELATION, entry.second));
				continue;
			}
			auto rows = Field(entry.first, TypeRef::List(TypeRef::Named(target_type, true), true),
			                  GraphqlFieldKind::RELATION, entry.second);
			rows.arguments = ListArguments(relation.target);
			type.fields.push_back(std::move(rows));
			auto &names = NamesOf(relation.target);
			auto aggregate =
			    Field(fields[table].Take(entry.first + "_aggregate"), TypeRef::Named(names.aggregate, true),
			          GraphqlFieldKind::RELATION_AGGREGATE, entry.second);
			aggregate.arguments.push_back(Input("where", TypeRef::Named(names.filter)));
			type.fields.push_back(std::move(aggregate));
		}
		schema.types.push_back(std::move(type));
	}

	void AddFilterType(idx_t table) {
		auto &names = NamesOf(table);
		Names used;
		GraphqlType type;
		type.name = names.filter;
		type.kind = GraphqlTypeKind::INPUT_OBJECT;
		type.description = "Every condition given has to hold.";
		auto self = TypeRef::Named(names.filter, true);
		type.inputs.push_back(Input(used.Take("AND"), TypeRef::List(self), "All of these hold."));
		type.inputs.push_back(Input(used.Take("OR"), TypeRef::List(self), "At least one of these holds."));
		type.inputs.push_back(Input(used.Take("NOT"), self.Nullable(), "This does not hold."));
		for (idx_t i = 0; i < column_names[table].size(); i++) {
			auto input = Input(used.Take(column_names[table][i]), TypeRef::Named(FilterType(table, i)));
			input.column = i;
			type.inputs.push_back(std::move(input));
		}
		for (auto &entry : relation_names[table]) {
			auto &relation = schema.relations[entry.second];
			auto input = Input(used.Take(entry.first), TypeRef::Named(NamesOf(relation.target).filter),
			                   relation.to_many ? "At least one of the related rows matches."
			                                    : "There is a related row, and it matches.");
			input.relation = entry.second;
			type.inputs.push_back(std::move(input));
		}
		schema.types.push_back(std::move(type));
	}

	//! An input with one direction for each of the columns.
	void AddDirections(const string &name, idx_t table, bool (*accepts)(const LogicalType &)) {
		GraphqlType type;
		type.name = name;
		type.kind = GraphqlTypeKind::INPUT_OBJECT;
		auto &columns = schema.tables[table].shape.columns;
		for (idx_t i = 0; i < columns.size(); i++) {
			if (accepts(columns[i].type)) {
				auto input = Input(column_names[table][i], TypeRef::Named(OrderDirection()));
				input.column = i;
				type.inputs.push_back(std::move(input));
			}
		}
		schema.types.push_back(std::move(type));
	}

	void AddOrderTypes(idx_t table) {
		if (HasSortableColumn(table)) {
			AddDirections(NamesOf(table).order, table, QuackapiIsComparable);
		}
	}

	struct AggregateFunction {
		const char *name;
		const char *sql;
		const char *description;
		bool (*accepts)(const LogicalType &);
		//! Null when the answer has the column's own type.
		const char *(*answer)(const LogicalType &);
	};

	static const vector<AggregateFunction> &AggregateFunctions() {
		static const vector<AggregateFunction> functions = {
		    {"sum", "sum", "", IsSummable,
		     [](const LogicalType &type) {
			     return type.IsIntegral() ? "BigInt" : type.id() == LogicalTypeId::DECIMAL ? "Decimal" : "Float";
		     }},
		    {"avg", "avg", "", IsSummable,
		     [](const LogicalType &) {
			     return "Float";
		     }},
		    {"min", "min", "", QuackapiHasOrder, nullptr},
		    {"max", "max", "", QuackapiHasOrder, nullptr},
		    {"count_distinct", "count_distinct", "How many different values, without NULL.", QuackapiIsComparable,
		     [](const LogicalType &) {
			     return "BigInt";
		     }}};
		return functions;
	}

	void AddAggregateTypes(idx_t table) {
		auto &names = NamesOf(table);
		auto &base = table_types[table];
		auto &columns = schema.tables[table].shape.columns;
		vector<GraphqlField> aggregate_fields;
		aggregate_fields.push_back(
		    Field("count", TypeRef::Named(Scalar("BigInt"), true), GraphqlFieldKind::COUNT, table));
		GraphqlType group_order;
		group_order.name = names.group_order;
		group_order.kind = GraphqlTypeKind::INPUT_OBJECT;
		if (HasSortableColumn(table)) {
			group_order.inputs.push_back(Input("key", TypeRef::Named(names.order), "Only columns in `by`."));
		}
		group_order.inputs.push_back(Input("count", TypeRef::Named(OrderDirection())));
		for (auto &function : AggregateFunctions()) {
			GraphqlType type;
			type.kind = GraphqlTypeKind::OBJECT;
			for (idx_t i = 0; i < columns.size(); i++) {
				if (!function.accepts(columns[i].type)) {
					continue;
				}
				auto answer = function.answer ? TypeRef::Named(Scalar(function.answer(columns[i].type)))
				                              : ColumnType(table, i, false);
				type.fields.push_back(
				    Field(column_names[table][i], std::move(answer), GraphqlFieldKind::AGGREGATE_COLUMN, i));
			}
			if (type.fields.empty()) {
				continue;
			}
			type.name = type_names.Take(base + "_" + function.name);
			auto field =
			    Field(function.name, TypeRef::Named(type.name, true), GraphqlFieldKind::AGGREGATE_FUNCTION, table);
			field.function = function.sql;
			field.description = function.description;
			aggregate_fields.push_back(std::move(field));
			schema.types.push_back(std::move(type));
			auto order = type_names.Take(base + "_" + function.name + "_order");
			AddDirections(order, table, function.accepts);
			group_order.inputs.push_back(Input(function.name, TypeRef::Named(order)));
		}
		auto &aggregate = AddType(GraphqlTypeKind::OBJECT, names.aggregate);
		aggregate.fields = aggregate_fields;
		if (!HasSortableColumn(table)) {
			return;
		}
		GraphqlType column_enum;
		column_enum.name = names.columns;
		column_enum.kind = GraphqlTypeKind::ENUM;
		GraphqlType group_key;
		group_key.name = names.group_key;
		group_key.kind = GraphqlTypeKind::OBJECT;
		group_key.description = "The values the rows of a group share. Null for a column that is not in `by`.";
		for (idx_t i = 0; i < columns.size(); i++) {
			auto &name = column_names[table][i];
			if (!QuackapiIsComparable(columns[i].type) || name == "true" || name == "false" || name == "null") {
				continue;
			}
			GraphqlEnumValue value;
			value.name = name;
			value.column = i;
			column_enum.values.push_back(std::move(value));
			group_key.fields.push_back(Field(name, ColumnType(table, i, false), GraphqlFieldKind::COLUMN, i));
		}
		auto &group = AddType(GraphqlTypeKind::OBJECT, names.group);
		group.fields.push_back(Field("key", TypeRef::Named(names.group_key, true), GraphqlFieldKind::GROUP_KEY, table));
		group.fields.insert(group.fields.end(), aggregate_fields.begin(), aggregate_fields.end());
		schema.types.push_back(std::move(column_enum));
		schema.types.push_back(std::move(group_key));
		schema.types.push_back(std::move(group_order));
	}

	//===--------------------------------------------------------------------===//
	// Query and Mutation
	//===--------------------------------------------------------------------===//

	vector<GraphqlInput> KeyArguments(idx_t table) {
		vector<GraphqlInput> arguments;
		for (auto column : schema.tables[table].key) {
			auto argument = Input(column_names[table][column], ColumnType(table, column, true));
			argument.column = column;
			arguments.push_back(std::move(argument));
		}
		return arguments;
	}

	void AddQueryFields(idx_t table, const string &row_field, Names &used, GraphqlType &query) {
		auto &type_name = table_types[table];
		auto &names = NamesOf(table);
		auto &key = schema.tables[table].key;
		auto rows =
		    Field(row_field, TypeRef::List(TypeRef::Named(type_name, true), true), GraphqlFieldKind::ROWS, table);
		rows.arguments = ListArguments(table);
		rows.description = schema.tables[table].shape.comment;
		query.fields.push_back(std::move(rows));
		if (!key.empty() && !AnyMasked(schema.tables[table], key)) {
			auto row = Field(used.Take(ToGraphqlName(type_name + "_by_" + JoinColumnNames(schema.tables[table], key))),
			                 TypeRef::Named(type_name), GraphqlFieldKind::ROW_BY_KEY, table);
			row.arguments = KeyArguments(table);
			query.fields.push_back(std::move(row));
		}
		auto aggregate = Field(used.Take(type_name + "_aggregate"), TypeRef::Named(names.aggregate, true),
		                       GraphqlFieldKind::AGGREGATE, table);
		aggregate.arguments.push_back(Input("where", TypeRef::Named(names.filter)));
		query.fields.push_back(std::move(aggregate));
		if (HasSortableColumn(table)) {
			auto groups =
			    Field(used.Take(type_name + "_groups"), TypeRef::List(TypeRef::Named(names.group, true), true),
			          GraphqlFieldKind::GROUPS, table);
			groups.arguments.push_back(
			    Input("by", TypeRef::List(TypeRef::Named(names.columns, true), true), "The columns to group by."));
			groups.arguments.push_back(Input("where", TypeRef::Named(names.filter)));
			groups.arguments.push_back(Input("order_by", TypeRef::List(TypeRef::Named(names.group_order, true)),
			                                 "By the columns in `by` unless given."));
			AddPaging(groups.arguments);
			query.fields.push_back(std::move(groups));
		}
	}

	//===--------------------------------------------------------------------===//
	// Routes
	//===--------------------------------------------------------------------===//

	//! What a schema that also allows null is about. Every value here can be null.
	static yyjson_val *WithoutNull(yyjson_val *json) {
		size_t index, count;
		yyjson_val *variant;
		yyjson_arr_foreach(yyjson_obj_get(json, "anyOf"), index, count, variant) {
			if (!yyjson_equals_str(yyjson_obj_get(variant, "type"), "null")) {
				return variant;
			}
		}
		return json;
	}

	//! The `type` of a JSON Schema, also of one like {"type":["integer","null"]}.
	static string TypeKeyword(yyjson_val *json) {
		auto type = yyjson_obj_get(json, "type");
		if (yyjson_is_str(type)) {
			return yyjson_get_str(type);
		}
		size_t index, count;
		yyjson_val *name;
		yyjson_arr_foreach(type, index, count, name) {
			if (!yyjson_equals_str(name, "null")) {
				return yyjson_is_str(name) ? yyjson_get_str(name) : "";
			}
		}
		return string();
	}

	//! The type a JSON Schema describes, as an argument or as a column. JSON for what has no better one. `name` is for
	//! an enum without one of its own.
	TypeRef TypeOfJsonSchema(yyjson_val *json, const string &name) {
		json = WithoutNull(json);
		if (TypeKeyword(json) == "array") {
			auto items = yyjson_obj_get(json, "items");
			const auto type = TypeKeyword(WithoutNull(items));
			if (!type.empty() && type != "array" && type != "object") {
				return TypeRef::List(TypeRef::Named(ScalarOfJsonSchema(items, name), !AllowsNull(items)));
			}
		}
		return TypeRef::Named(ScalarOfJsonSchema(json, name));
	}

	static bool AllowsNull(yyjson_val *json) {
		size_t index, count;
		yyjson_val *type;
		yyjson_arr_foreach(yyjson_obj_get(json, "type"), index, count, type) {
			if (yyjson_equals_str(type, "null")) {
				return true;
			}
		}
		return WithoutNull(json) != json;
	}

	string ScalarOfJsonSchema(yyjson_val *json, const string &name) {
		json = WithoutNull(json);
		auto format_value = yyjson_obj_get(json, "format");
		const string format = yyjson_is_str(format_value) ? yyjson_get_str(format_value) : "";
		const auto type = TypeKeyword(json);
		auto choices = yyjson_obj_get(json, "enum");
		if (type == "string" && choices) {
			vector<string> values;
			size_t index, count;
			yyjson_val *value;
			yyjson_arr_foreach(choices, index, count, value) {
				if (!yyjson_is_null(value)) {
					values.push_back(QuackapiJsonString(value));
				}
			}
			const auto title = QuackapiJsonString(yyjson_obj_get(json, "title"));
			return EnumType(title.empty() ? name : title, values);
		}
		if (type == "integer") {
			return Scalar(format == "int64" ? "BigInt" : "Int");
		}
		if (type == "number") {
			return Scalar(format.empty() ? "Decimal" : "Float");
		}
		if (type == "string") {
			return Scalar(format == "date"        ? "Date"
			              : format == "time"      ? "Time"
			              : format == "date-time" ? "Timestamp"
			              : format == "uuid"      ? "UUID"
			                                      : "String");
		}
		return Scalar(type == "boolean" ? "Boolean" : "JSON");
	}

	TypeRef RouteAnswer(idx_t index, yyjson_val *json) {
		json = WithoutNull(json);
		if (TypeKeyword(json) == "array") {
			auto item = RouteAnswer(index, yyjson_obj_get(json, "items"));
			item.non_null = true;
			return TypeRef::List(std::move(item));
		}
		auto &route = schema.routes[index];
		auto properties = yyjson_obj_get(json, "properties");
		if (yyjson_obj_size(properties) == 0) {
			// A route without columns has nothing to describe, and one that cannot be prepared yet could answer
			// anything.
			return TypeRef::Named(Scalar(TypeKeyword(json) == "string" ? "String" : "JSON"));
		}
		GraphqlType type;
		type.name = type_names.Take(ToGraphqlName(route.call.route.name + "_row"));
		type.kind = GraphqlTypeKind::OBJECT;
		type.description = "A row of the route " + route.call.route.name + ".";
		Names names;
		size_t position, count;
		yyjson_val *key, *value;
		yyjson_obj_foreach(properties, position, count, key, value) {
			route.columns.emplace_back(yyjson_get_str(key), yyjson_get_len(key));
			type.fields.push_back(Field(names.Take(ToGraphqlName(route.columns.back())),
			                            TypeOfJsonSchema(value, route.call.route.name + "_" + route.columns.back()),
			                            GraphqlFieldKind::ROUTE_COLUMN, route.columns.size() - 1));
		}
		auto result = TypeRef::Named(type.name);
		schema.types.push_back(std::move(type));
		return result;
	}

	//! Always nullable: a route can refuse its caller, and the rest of the query should still be answered.
	void AddRouteField(idx_t index, Names &used, GraphqlType &root) {
		auto &call = schema.routes[index].call;
		auto answer = ReadSchema(call.answer_schema);
		auto field = Field(used.Take(ToGraphqlName(call.route.name)),
		                   RouteAnswer(index, yyjson_doc_get_root(answer.get())), GraphqlFieldKind::ROUTE, index);
		field.description = call.route.docs.description.empty() ? call.route.docs.summary : call.route.docs.description;
		Names names;
		for (idx_t i = 0; i < call.arguments.size(); i++) {
			auto &argument = call.arguments[i];
			auto json = ReadSchema(argument.schema);
			auto type = TypeOfJsonSchema(yyjson_doc_get_root(json.get()), call.route.name + "_" + argument.name);
			type.non_null = argument.required;
			auto input = Input(names.Take(ToGraphqlName(argument.name)), std::move(type));
			auto description = yyjson_obj_get(yyjson_doc_get_root(json.get()), "description");
			if (yyjson_is_str(description)) {
				input.description = yyjson_get_str(description);
			}
			input.column = i;
			field.arguments.push_back(std::move(input));
		}
		root.fields.push_back(std::move(field));
	}

	static std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> ReadSchema(const string &json) {
		return {yyjson_read(json.data(), json.size(), YYJSON_READ_NOFLAG), yyjson_doc_free};
	}

	bool Allows(idx_t table, QuackapiTableOperation operation) const {
		return std::find(writes[table].begin(), writes[table].end(), operation) != writes[table].end();
	}

	//! The columns a client may send. An update takes any of them; a create needs those without a default.
	TypeRef BodyType(idx_t table, const char *suffix, bool create) {
		auto &shape = schema.tables[table].shape;
		GraphqlType type;
		type.name = type_names.Take(table_types[table] + suffix);
		type.kind = GraphqlTypeKind::INPUT_OBJECT;
		for (idx_t i = 0; i < shape.columns.size(); i++) {
			auto &column = shape.columns[i];
			const bool is_key = schema.tables[table].key[0] == i;
			if (column.generated || (is_key && !create)) {
				continue;
			}
			auto input = Input(column_names[table][i],
			                   ColumnType(table, i, create && column.not_null && !column.has_default), column.comment);
			input.column = i;
			type.inputs.push_back(std::move(input));
		}
		if (type.inputs.empty()) {
			return TypeRef();
		}
		auto result = TypeRef::Named(type.name, true);
		schema.types.push_back(std::move(type));
		return result;
	}

	void AddMutationFields(idx_t table, Names &used, GraphqlType &mutation) {
		auto &type_name = table_types[table];
		// The table API writes one row at a time, by a key of one column that the caller can see.
		auto &key = schema.tables[table].key;
		if (key.size() != 1 || AnyMasked(schema.tables[table], key)) {
			return;
		}
		auto add = [&](const char *verb, GraphqlFieldKind kind, bool with_key, TypeRef input, const char *description) {
			auto field = Field(used.Take(string(verb) + "_" + type_name), TypeRef::Named(type_name), kind, table);
			field.type.non_null = kind == GraphqlFieldKind::CREATE;
			field.description = description;
			Names arguments;
			if (with_key) {
				field.arguments = KeyArguments(table);
				arguments.Take(field.arguments[0].name);
			}
			if (!input.name.empty()) {
				field.arguments.push_back(Input(arguments.Take("input"), std::move(input)));
			}
			mutation.fields.push_back(std::move(field));
		};
		if (Allows(table, QuackapiTableOperation::CREATE)) {
			add("create", GraphqlFieldKind::CREATE, false, BodyType(table, "_create_input", true),
			    "Adds a row and answers with it.");
		}
		if (Allows(table, QuackapiTableOperation::UPDATE)) {
			auto input = BodyType(table, "_update_input", false);
			if (!input.name.empty()) {
				add("update", GraphqlFieldKind::UPDATE, true, std::move(input),
				    "Changes only the columns sent. Null when no row has this key.");
			}
		}
		if (Allows(table, QuackapiTableOperation::REMOVE)) {
			add("delete", GraphqlFieldKind::REMOVE, true, TypeRef(),
			    "Answers with the row as it was. Null when no row has this key.");
		}
	}

	//===--------------------------------------------------------------------===//
	// Introspection
	//===--------------------------------------------------------------------===//

	//! "name(argument: Type = default): Type"
	static GraphqlField ParseField(const string &text) {
		GraphqlField field;
		field.kind = GraphqlFieldKind::INTROSPECTION;
		auto name_end = text.find_first_of("(:");
		field.name = text.substr(0, name_end);
		auto type_start = name_end;
		if (text[name_end] == '(') {
			type_start = text.find(')') + 1;
			auto argument = text.substr(name_end + 1, type_start - name_end - 2);
			auto colon = argument.find(':');
			auto equals = argument.find('=');
			auto input = Input(argument.substr(0, colon), TypeRef());
			auto type =
			    equals == string::npos ? argument.substr(colon + 1) : argument.substr(colon + 1, equals - colon - 1);
			input.type = GraphqlParseType(type);
			if (equals != string::npos) {
				input.default_value = QuackapiTrim(argument.substr(equals + 1));
			}
			field.arguments.push_back(std::move(input));
		}
		field.type = GraphqlParseType(text.substr(type_start + 1));
		return field;
	}

	void AddIntrospection() {
		for (auto &entry : IntrospectionTypes()) {
			auto &type = AddType(GraphqlTypeKind::OBJECT, entry.name);
			for (auto text : entry.fields) {
				type.fields.push_back(ParseField(text));
			}
		}
		auto add_enum = [&](const char *name, const vector<const char *> &values) {
			auto &type = AddType(GraphqlTypeKind::ENUM, name);
			for (auto text : values) {
				GraphqlEnumValue value;
				value.name = text;
				type.values.push_back(std::move(value));
			}
		};
		add_enum("__TypeKind", {"SCALAR", "OBJECT", "INTERFACE", "UNION", "ENUM", "INPUT_OBJECT", "LIST", "NON_NULL"});
		add_enum("__DirectiveLocation", {"QUERY", "MUTATION", "SUBSCRIPTION", "FIELD", "FRAGMENT_DEFINITION",
		                                 "FRAGMENT_SPREAD", "INLINE_FRAGMENT", "VARIABLE_DEFINITION", "SCHEMA",
		                                 "SCALAR", "OBJECT", "FIELD_DEFINITION", "ARGUMENT_DEFINITION", "INTERFACE",
		                                 "UNION", "ENUM", "ENUM_VALUE", "INPUT_OBJECT", "INPUT_FIELD_DEFINITION"});
		schema.meta_fields.push_back(ParseField("__schema: __Schema!"));
		schema.meta_fields.push_back(ParseField("__type(name: String!): __Type"));
		for (auto name : {"include", "skip"}) {
			GraphqlDirectiveDefinition directive;
			directive.name = name;
			directive.description =
			    string(name) == "skip" ? "Leaves this out when `if` is true." : "Leaves this out unless `if` is true.";
			directive.locations = {"FIELD", "FRAGMENT_SPREAD", "INLINE_FRAGMENT"};
			directive.arguments.push_back(Input("if", TypeRef::Named("Boolean", true)));
			schema.directives.push_back(std::move(directive));
		}
	}

	ClientContext &context;
	const GraphqlEndpoint &endpoint;
	GraphqlSchema &schema;
	Names type_names;
	//! By table.
	vector<vector<QuackapiTableOperation>> writes;
	vector<string> table_types;
	vector<Names> fields;
	unordered_map<idx_t, vector<string>> column_names;
	vector<vector<std::pair<string, idx_t>>> relation_names;
	unordered_map<idx_t, TableNames> table_names;
	unordered_set<string> made;
	unordered_map<string, string> enums;
	unordered_map<string, string> filters;
	string direction;
};

const GraphqlField *GraphqlType::FindField(const string &field) const {
	for (auto &entry : fields) {
		if (entry.name == field) {
			return &entry;
		}
	}
	return nullptr;
}

const GraphqlInput *GraphqlType::FindInput(const string &input) const {
	for (auto &entry : inputs) {
		if (entry.name == input) {
			return &entry;
		}
	}
	return nullptr;
}

const GraphqlType *GraphqlSchema::Find(const string &name) const {
	auto found = type_index.find(name);
	return found == type_index.end() ? nullptr : &types[found->second];
}

const GraphqlType &GraphqlSchema::Get(const string &name) const {
	auto type = Find(name);
	if (!type) {
		throw InternalException("GraphQL schema has no type \"%s\"", name);
	}
	return *type;
}

const GraphqlType *GraphqlSchema::Root(const string &operation) const {
	return operation == "query" ? &types[0] : operation == "mutation" && has_mutations ? &types[1] : nullptr;
}

const GraphqlField *GraphqlSchema::FindField(const GraphqlType &type, const string &name) const {
	static const GraphqlField TYPENAME = [] {
		GraphqlField field;
		field.name = "__typename";
		field.type = TypeRef::Named("String", true);
		field.kind = GraphqlFieldKind::TYPENAME;
		return field;
	}();
	if (name == TYPENAME.name) {
		return &TYPENAME;
	}
	if (&type == &types[0]) {
		for (auto &field : meta_fields) {
			if (field.name == name) {
				return &field;
			}
		}
	}
	return type.FindField(name);
}

static string SdlDescription(const string &description, const string &indent) {
	if (description.empty()) {
		return string();
	}
	// On lines of its own, where a quote at its end cannot run into the closing ones.
	const auto quotes = indent + "\"\"\"\n";
	auto text = StringUtil::Replace(description, "\"\"\"", "\\\"\"\"");
	return quotes + indent + StringUtil::Replace(text, "\n", "\n" + indent) + "\n" + quotes;
}

static string SdlInput(const GraphqlInput &input) {
	return input.name + ": " + input.type.ToString() + (input.default_value.empty() ? "" : " = " + input.default_value);
}

static string SdlArguments(const vector<GraphqlInput> &arguments) {
	const bool described = std::any_of(arguments.begin(), arguments.end(),
	                                   [](const GraphqlInput &argument) { return !argument.description.empty(); });
	string sdl;
	for (auto &argument : arguments) {
		if (described) {
			sdl += "\n" + SdlDescription(argument.description, "    ") + "    " + SdlInput(argument);
		} else {
			sdl += (sdl.empty() ? "" : ", ") + SdlInput(argument);
		}
	}
	return sdl.empty() ? sdl : "(" + sdl + (described ? "\n  )" : ")");
}

string GraphqlSchema::ToSdl() const {
	string sdl;
	for (auto &type : types) {
		if (StringUtil::StartsWith(type.name, "__") || type.name == "Int" || type.name == "Float" ||
		    type.name == "String" || type.name == "Boolean") {
			continue;
		}
		sdl += (sdl.empty() ? "" : "\n") + SdlDescription(type.description, "");
		switch (type.kind) {
		case GraphqlTypeKind::SCALAR:
			sdl += "scalar " + type.name + "\n";
			continue;
		case GraphqlTypeKind::OBJECT:
			sdl += "type " + type.name + " {\n";
			for (auto &field : type.fields) {
				sdl += SdlDescription(field.description, "  ") + "  " + field.name + SdlArguments(field.arguments) +
				       ": " + field.type.ToString() + "\n";
			}
			break;
		case GraphqlTypeKind::ENUM:
			sdl += "enum " + type.name + " {\n";
			for (auto &value : type.values) {
				sdl += "  " + value.name + "\n";
			}
			break;
		case GraphqlTypeKind::INPUT_OBJECT:
			sdl += "input " + type.name + " {\n";
			for (auto &input : type.inputs) {
				sdl += SdlDescription(input.description, "  ") + "  " + SdlInput(input) + "\n";
			}
			break;
		}
		sdl += "}\n";
	}
	return sdl;
}

shared_ptr<const GraphqlSchema> GraphqlBuildSchema(Connection &con, const GraphqlEndpoint &endpoint) {
	auto schema = make_shared_ptr<GraphqlSchema>();
	schema->live_routes = endpoint.live_routes;
	unordered_set<string> seen;
	for (auto &entry : endpoint.tables) {
		for (auto &route : *endpoint.live_routes) {
			if (entry.is_route && StringUtil::CIEquals(route.name, entry.name) &&
			    QuackapiRouteCallError(route, "").empty() && seen.insert(route.name).second) {
				schema->routes.push_back({QuackapiDescribeRoute(*con.context->db, route), {}});
			}
		}
	}
	con.context->RunFunctionInTransaction([&]() { GraphqlSchemaBuilder(*con.context, endpoint, *schema).Build(); });
	return schema;
}

} // namespace duckdb
