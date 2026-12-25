#include "quackapi_graphql_execute.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/query_result.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_policy.hpp"
#include "quackapi_row_writer.hpp"
#include "quackapi_table_routes.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_write_conflict.hpp"
#include "yyjson.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

namespace {

//! Every table a query reads costs a scan, however few rows it answers with: a list, an aggregate, a relation, or a
//! relation inside a filter.
constexpr idx_t MAX_TABLE_READS = 100;
constexpr idx_t MAX_CONDITIONS = 1000;
constexpr idx_t MAX_MUTATIONS = 100;
//! Each is as much work as a request.
constexpr idx_t MAX_ROUTE_CALLS = 20;

using Shape = QuackapiJsonShape;
using JsonDocument = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;

//! Numbers stay as written, so that a DECIMAL keeps every digit.
JsonDocument ReadJson(const string &text) {
	return {yyjson_read(text.data(), text.size(), YYJSON_READ_NUMBER_AS_RAW), yyjson_doc_free};
}

string WriteJson(yyjson_val *value) {
	size_t size = 0;
	std::unique_ptr<char, decltype(&free)> text(yyjson_val_write(value, YYJSON_WRITE_NOFLAG, &size), free);
	return text ? string(text.get(), size) : string("null");
}

//! A SQL expression and how its value is written.
struct Part {
	string sql;
	Shape shape;
};

//! The parameter with the key of the row to write. No column or claim of that name can get in its way.
constexpr const char *KEY_PARAMETER = "quackapi_key";

string JsonPath(const vector<string> &path) {
	string json = "[";
	for (auto &key : path) {
		json += (json.size() > 1 ? "," : "") + GraphqlQuoteJson(key);
	}
	return json + "]";
}

string Position(const char *prefix, idx_t number) {
	return prefix + std::to_string(number);
}

bool HasJsonInside(const LogicalType &type) {
	return TypeVisitor::Contains(type, [](const LogicalType &part) {
		return part.IsJSONType() || part.id() == LogicalTypeId::MAP || part.id() == LogicalTypeId::ARRAY ||
		       part.id() == LogicalTypeId::UNION;
	});
}

//! Writes the SQL for the fields of an operation: one statement in which every list, however deep, is a CTE that reads
//! its table once.
//!
//!   WITH r0 AS (the rows of the first list, with the columns the query needs),
//!        r1 AS (the rows of a relation: WHERE foreign_key IN (SELECT key FROM r0)),
//!        a1 AS (SELECT foreign_key, list(struct) FROM r1 GROUP BY foreign_key)
//!   SELECT (SELECT list(struct) FROM r0 LEFT JOIN a1 ON ...) AS f0, ...
//!
//! Only names out of the catalog and numbers get into the text. Every value a client sent is a parameter.
class QueryPlanner {
public:
	QueryPlanner(ClientContext &context_p, const GraphqlSchema &schema_p, const GraphqlExecution &execution_p)
	    : context(context_p), schema(schema_p), execution(execution_p) {
	}

	QuackapiTableParameters parameters;

	//! `key` stands in for the arguments of the field, to read the row a mutation wrote.
	Part Root(const GraphqlSelected &selected, const GraphqlValue *key = nullptr) {
		path.push_back(selected.key);
		Part part;
		switch (selected.field->kind) {
		case GraphqlFieldKind::ROWS:
			part = RootRows(selected);
			break;
		case GraphqlFieldKind::AGGREGATE:
			part = RootAggregate(selected);
			break;
		case GraphqlFieldKind::GROUPS:
			part = RootGroups(selected);
			break;
		default:
			part = RootRow(selected, key);
			break;
		}
		path.pop_back();
		return part;
	}

	string Statement(const vector<string> &fields) const {
		string sql;
		for (idx_t i = 0; i < ctes.size(); i++) {
			sql += (i ? ",\n" : "WITH ") + ctes[i];
		}
		sql += "\nSELECT ";
		for (idx_t i = 0; i < fields.size(); i++) {
			sql += (i ? ",\n" : "") + fields[i] + " AS " + Position("f", i);
		}
		return sql;
	}

private:
	//! The rows of one table that belong to one place in the query.
	struct Rows {
		Rows(idx_t id, idx_t table_p) : name(Position("_quackapi_r", id)), table(table_p) {
		}
		string name;
		idx_t table;
		//! Columns the CTE has, each once.
		vector<string> columns;
		//! What the relations below join.
		string joins;

		void Need(const string &column) {
			if (std::find(columns.begin(), columns.end(), column) == columns.end()) {
				columns.push_back(column);
			}
		}
	};

	[[noreturn]] void Fail(const string &message, GraphqlLocation location, const char *code = GRAPHQL_BAD_USER_INPUT) {
		throw GraphqlException({{message, location, JsonPath(path), code}});
	}

	const GraphqlTable &Table(idx_t table) const {
		return schema.tables[table];
	}

	string Quoted(idx_t table, idx_t column) const {
		return QuackapiQuoteIdentifier(Table(table).shape.columns[column].name);
	}

	//! The table under the name conditions refer to it by. A mask can answer with another type than the column's, and
	//! the schema promises the column's.
	string From(idx_t table, const string &alias, GraphqlLocation location) {
		if (++table_reads > MAX_TABLE_READS) {
			Fail("One request may read " + std::to_string(MAX_TABLE_READS) +
			         " lists, aggregates and relations, counting those in filters.",
			     location, GRAPHQL_TOO_COMPLEX);
		}
		auto &shape = Table(table).shape;
		string masked;
		for (auto &column : shape.columns) {
			if (column.masked) {
				auto name = QuackapiQuoteIdentifier(column.name);
				masked += (masked.empty() ? "" : ", ") + ("TRY_CAST(" + name + " AS ") + column.type.ToString() +
				          ") AS " + name;
			}
		}
		auto source = shape.sql_name;
		if (!masked.empty()) {
			source = "(SELECT * REPLACE (" + masked + ") FROM " + source + ")";
		}
		return " FROM " + source + " AS " + alias;
	}

	void CountRows(idx_t rows, const GraphqlSelected &selected) {
		counted_rows += rows;
		if (counted_rows > execution.limits.max_rows) {
			Fail("This query could answer with more than " + std::to_string(execution.limits.max_rows) +
			         " rows, counting every list at its limit. Give " + GraphqlQuoteJson(selected.field->name) +
			         " or the lists around it a smaller limit.",
			     selected.location, GRAPHQL_TOO_COMPLEX);
		}
	}

	//===--------------------------------------------------------------------===//
	// Conditions
	//===--------------------------------------------------------------------===//

	string Join(const vector<string> &conditions, const char *separator, const char *empty) const {
		return conditions.empty() ? empty : "(" + StringUtil::Join(conditions, separator) + ")";
	}

	void CountCondition(GraphqlLocation location) {
		if (++conditions_used > MAX_CONDITIONS) {
			Fail("One request may use " + std::to_string(MAX_CONDITIONS) + " conditions.", location,
			     GRAPHQL_TOO_COMPLEX);
		}
	}

	//! A value of `<table>_filter` as SQL. The table is in scope as `alias`, and is the innermost one, so its columns
	//! need no prefix.
	string Condition(const GraphqlValue &filter, const string &type_name, idx_t table, idx_t alias) {
		auto &type = schema.Get(type_name);
		vector<string> conditions;
		for (auto &field : filter.fields) {
			auto &input = *type.FindInput(field.first);
			if (field.second.IsNull()) {
				continue;
			}
			CountCondition(field.second.location);
			auto &input_type = input.type.BaseName();
			if (input.column != DConstants::INVALID_INDEX) {
				AddColumnConditions(field.second, schema.Get(input_type), table, input.column, conditions);
			} else if (input.relation != DConstants::INVALID_INDEX) {
				auto &relation = schema.relations[input.relation];
				const auto inner = alias + 1;
				string match;
				for (idx_t i = 0; i < relation.columns.size(); i++) {
					match += (i ? " AND " : "") + Alias(inner) + "." +
					         Quoted(relation.target, relation.target_columns[i]) + " = " + Alias(alias) + "." +
					         Quoted(table, relation.columns[i]);
				}
				auto from = From(relation.target, Alias(inner), field.second.location);
				conditions.push_back("EXISTS (SELECT 1" + from + " WHERE " + match + " AND " +
				                     Condition(field.second, input_type, relation.target, inner) + ")");
			} else if (input.type.IsList()) {
				vector<string> alternatives;
				for (auto &item : field.second.items) {
					CountCondition(item.location);
					alternatives.push_back(Condition(item, input_type, table, alias));
				}
				conditions.push_back(field.first == "OR" ? Join(alternatives, " OR ", "false")
				                                         : Join(alternatives, " AND ", "true"));
			} else {
				// A comparison with NULL is neither true nor false, and does not hold either way.
				conditions.push_back("(" + Condition(field.second, input_type, table, alias) + ") IS NOT TRUE");
			}
		}
		return Join(conditions, " AND ", "true");
	}

	void AddColumnConditions(const GraphqlValue &filter, const GraphqlType &type, idx_t table, idx_t column_index,
	                         vector<string> &conditions) {
		auto &column = Table(table).shape.columns[column_index];
		for (auto &entry : filter.fields) {
			auto &input = *type.FindInput(entry.first);
			CountCondition(entry.second.location);
			vector<string> values;
			bool has_null = entry.second.IsNull();
			if (entry.second.kind == GraphqlValueKind::LIST) {
				for (auto &item : entry.second.items) {
					values.push_back(item.text);
				}
				if (values.empty()) {
					conditions.push_back("false");
					continue;
				}
			} else {
				values.push_back(entry.second.text);
			}
			if (has_null) {
				Fail(GraphqlQuoteJson(column.name) + " cannot be compared with null. Use isnull instead.",
				     entry.second.location);
			}
			auto problem = QuackapiCheckFilter(context, column, input.filter, values);
			if (!problem.message.empty()) {
				Fail(problem.message + ", to compare with " + GraphqlQuoteJson(column.name) + ".",
				     entry.second.location);
			}
			conditions.push_back(QuackapiFilterSql(column, input.filter, values, parameters));
		}
	}

	static string Alias(idx_t number) {
		return Position("_quackapi_t", number);
	}

	string Where(const GraphqlSelected &selected, idx_t table) {
		auto filter = selected.Argument("where");
		if (!filter || filter->IsNull()) {
			return "true";
		}
		for (auto &argument : selected.field->arguments) {
			if (argument.name == "where") {
				return Condition(*filter, argument.type.name, table, 0);
			}
		}
		return "true";
	}

	string EqualsKey(idx_t table, idx_t column_index, const GraphqlValue &value) {
		auto &column = Table(table).shape.columns[column_index];
		auto problem = QuackapiCheckValue(context, column.type, value.text);
		if (!problem.message.empty()) {
			Fail(problem.message + ", for " + GraphqlQuoteJson(column.name) + ".", value.location);
		}
		return QuackapiFilterSql(column, QuackapiFilterOperator::EQ, {value.text}, parameters);
	}

	//===--------------------------------------------------------------------===//
	// Order and paging
	//===--------------------------------------------------------------------===//

	static string Direction(const GraphqlValue &direction) {
		return (direction.text == "desc" ? " DESC" : " ASC") + string(" NULLS LAST");
	}

	struct Order {
		string sql;
		//! What `after` adds to the condition.
		string after = "true";
	};

	//! Ends with the primary key, so that rows which are equal otherwise still have one order.
	Order OrderOf(const GraphqlSelected &selected, idx_t table) {
		auto &key = Table(table).key;
		vector<string> order;
		unordered_set<idx_t> ordered;
		bool descending = false;
		auto sent = selected.Argument("order_by");
		if (sent) {
			auto &type = schema.Get(ArgumentType(selected, "order_by"));
			for (auto &item : sent->items) {
				for (auto &entry : item.fields) {
					auto column = type.FindInput(entry.first)->column;
					if (entry.second.IsNull() || !ordered.insert(column).second) {
						continue;
					}
					order.push_back(Quoted(table, column) + Direction(entry.second));
					descending = entry.second.text == "desc";
				}
			}
		}
		Order result;
		auto after = selected.Argument("after");
		if (after && !after->IsNull()) {
			if (!ordered.empty() && (ordered.size() > 1 || !ordered.count(key[0]))) {
				Fail("\"after\" pages by the key. Order by " +
				         GraphqlQuoteJson(Table(table).shape.columns[key[0]].name) + " alone, or page with offset.",
				     after->location);
			}
			auto &column = Table(table).shape.columns[key[0]];
			auto problem = QuackapiCheckValue(context, column.type, after->text);
			if (!problem.message.empty()) {
				Fail(problem.message + ", for \"after\".", after->location);
			}
			auto op = descending ? QuackapiFilterOperator::LT : QuackapiFilterOperator::GT;
			result.after = QuackapiFilterSql(column, op, {after->text}, parameters);
		}
		for (auto column : key) {
			if (!ordered.count(column)) {
				order.push_back(Quoted(table, column) + " ASC NULLS LAST");
			}
		}
		result.sql = StringUtil::Join(order, ", ");
		return result;
	}

	static const string &ArgumentType(const GraphqlSelected &selected, const char *name) {
		static const string NONE;
		for (auto &argument : selected.field->arguments) {
			if (argument.name == name) {
				return argument.type.BaseName();
			}
		}
		return NONE;
	}

	idx_t PagingNumber(const GraphqlSelected &selected, const char *name, idx_t otherwise, idx_t maximum) {
		auto value = selected.Argument(name);
		if (!value || value->IsNull()) {
			return otherwise;
		}
		auto number = std::strtoll(value->text.c_str(), nullptr, 10);
		if (number < 0 || static_cast<idx_t>(number) > maximum) {
			Fail(GraphqlQuoteJson(name) + " must be between 0 and " + std::to_string(maximum) + ".", value->location);
		}
		return static_cast<idx_t>(number);
	}

	idx_t Limit(const GraphqlSelected &selected) {
		return PagingNumber(selected, "limit", execution.page_size, GraphqlMaxPageSize(execution.page_size));
	}

	idx_t Offset(const GraphqlSelected &selected) {
		return PagingNumber(selected, "offset", 0, NumericLimits<int32_t>::Maximum());
	}

	//===--------------------------------------------------------------------===//
	// Rows
	//===--------------------------------------------------------------------===//

	//! A place for the CTE. Its text is known only once everything below has said which columns it needs.
	idx_t Reserve() {
		ctes.emplace_back();
		return ctes.size() - 1;
	}

	static string Cte(const string &name, const string &sql) {
		return name + " AS MATERIALIZED (" + sql + ")";
	}

	string Column(Rows &rows, idx_t column) {
		auto alias = Position("c", column);
		rows.Need(Quoted(rows.table, column) + " AS " + alias);
		return rows.name + "." + alias;
	}

	//! A column as it is answered.
	Part ColumnPart(Rows &rows, idx_t column) {
		Part part;
		if (!HasJsonInside(Table(rows.table).shape.columns[column].type)) {
			part.sql = Column(rows, column);
			return part;
		}
		auto alias = Position("j", column);
		rows.Need("CAST(to_json(" + Quoted(rows.table, column) + ") AS VARCHAR) AS " + alias);
		part.sql = rows.name + "." + alias;
		part.shape.kind = Shape::Kind::RAW_JSON;
		return part;
	}

	static Part TypeName(const GraphqlSelected &selected) {
		Part part;
		part.sql = "'" + selected.parent + "'";
		return part;
	}

	//! One STRUCT with a field for each of the parts.
	static Part Pack(const vector<GraphqlSelected> &selections, vector<Part> parts) {
		Part result;
		result.shape.kind = Shape::Kind::OBJECT;
		if (parts.empty()) {
			// @skip can leave nothing of a selection. A STRUCT needs a field, though none is written.
			result.sql = "struct_pack(c0 := true)";
			return result;
		}
		for (idx_t i = 0; i < parts.size(); i++) {
			result.sql += (i ? ", " : "struct_pack(") + Position("c", i) + " := " + parts[i].sql;
			result.shape.fields.emplace_back(selections[i].key, std::move(parts[i].shape));
		}
		result.sql += ")";
		return result;
	}

	//! The object for one row. `count` is how many rows there can be.
	Part RowObject(const GraphqlSelected &selected, Rows &rows, idx_t count) {
		vector<Part> parts;
		for (auto &field : selected.selections) {
			path.push_back(field.key);
			switch (field.field->kind) {
			case GraphqlFieldKind::TYPENAME:
				parts.push_back(TypeName(field));
				break;
			case GraphqlFieldKind::COLUMN:
				parts.push_back(ColumnPart(rows, field.field->index));
				break;
			case GraphqlFieldKind::RELATION_AGGREGATE:
				parts.push_back(RelationAggregate(field, rows, count));
				break;
			default:
				parts.push_back(RelationRows(field, rows, count));
				break;
			}
			path.pop_back();
		}
		return Pack(selected.selections, std::move(parts));
	}

	Part RootRows(const GraphqlSelected &selected) {
		Rows rows(next_id++, selected.field->index);
		const auto cte = Reserve();
		const auto limit = Limit(selected);
		const auto offset = Offset(selected);
		CountRows(limit, selected);
		auto from = From(rows.table, Alias(0), selected.location);
		auto condition = Where(selected, rows.table);
		auto order = OrderOf(selected, rows.table);
		auto part = RowObject(selected, rows, limit);
		// Columns under their own names inside, because the order is about those.
		ctes[cte] = Cte(rows.name, "SELECT " + ColumnList(rows) + "row_number() OVER () AS _quackapi_n FROM (SELECT *" +
		                               from + " WHERE " + condition + " AND " + order.after +
		                               (order.sql.empty() ? string() : " ORDER BY " + order.sql) + " LIMIT " +
		                               std::to_string(limit) + " OFFSET " + std::to_string(offset) + ")");
		part.sql = "(SELECT list(" + part.sql + " ORDER BY " + rows.name + "._quackapi_n) FROM " + rows.name +
		           rows.joins + ")";
		part.shape.null_text = "[]";
		return part;
	}

	static string ColumnList(const Rows &rows) {
		string list;
		for (auto &column : rows.columns) {
			list += column + ", ";
		}
		return list;
	}

	Part RootRow(const GraphqlSelected &selected, const GraphqlValue *key) {
		Rows rows(next_id++, selected.field->index);
		const auto cte = Reserve();
		CountRows(1, selected);
		auto from = From(rows.table, Alias(0), selected.location);
		vector<string> conditions;
		if (key) {
			conditions.push_back(EqualsKey(rows.table, Table(rows.table).key[0], *key));
		} else {
			for (auto &argument : selected.field->arguments) {
				if (argument.column != DConstants::INVALID_INDEX) {
					conditions.push_back(EqualsKey(rows.table, argument.column, *selected.Argument(argument.name)));
				}
			}
		}
		auto part = RowObject(selected, rows, 1);
		ctes[cte] = Cte(rows.name, "SELECT " + ColumnList(rows) + "true AS found" + from + " WHERE " +
		                               StringUtil::Join(conditions, " AND "));
		part.sql = "(SELECT " + part.sql + " FROM " + rows.name + rows.joins + ")";
		return part;
	}

	//! Makes the CTE with a value for each key the parent rows refer to, and joins it to them. Returns the value.
	string JoinToParent(Rows &parent, const GraphqlRelation &relation, const string &values_name,
	                    const string &values_sql) {
		string match;
		for (idx_t i = 0; i < relation.columns.size(); i++) {
			match += (i ? " AND " : "") + (values_name + "." + Position("k", i)) + " = " +
			         Column(parent, relation.columns[i]);
		}
		ctes.push_back(Cte(values_name, values_sql));
		parent.joins += " LEFT JOIN " + values_name + " ON " + match;
		return values_name + ".v";
	}

	//! True for the target's rows that belong to one of the parent rows.
	string BelongsTo(Rows &parent, const GraphqlRelation &relation) {
		string targets, columns;
		for (idx_t i = 0; i < relation.columns.size(); i++) {
			targets += (i ? ", " : "") + Quoted(relation.target, relation.target_columns[i]);
			Column(parent, relation.columns[i]);
			columns += (i ? ", " : "") + Position("c", relation.columns[i]);
		}
		return "(" + targets + ") IN (SELECT " + (relation.columns.size() > 1 ? "(" + columns + ")" : columns) +
		       " FROM " + parent.name + ")";
	}

	Part RelationRows(const GraphqlSelected &selected, Rows &parent, idx_t count) {
		auto &relation = schema.relations[selected.field->index];
		Rows rows(next_id++, relation.target);
		auto values_name = StringUtil::Replace(rows.name, "_r", "_v");
		const auto belongs = BelongsTo(parent, relation);
		const auto cte = Reserve();
		string keys, group;
		for (idx_t i = 0; i < relation.target_columns.size(); i++) {
			keys += Column(rows, relation.target_columns[i]) + " AS " + Position("k", i) + ", ";
			group += (i ? ", " : "") + Quoted(rows.table, relation.target_columns[i]);
		}
		auto from = From(rows.table, Alias(0), selected.location);
		string condition = belongs;
		string pick;
		idx_t limit = 1;
		if (relation.to_many) {
			limit = Limit(selected);
			const auto offset = Offset(selected);
			CountRows(count * limit, selected);
			condition += " AND " + Where(selected, rows.table);
			auto order = OrderOf(selected, rows.table);
			condition += " AND " + order.after;
			pick = "row_number() OVER (PARTITION BY " + group +
			       (order.sql.empty() ? string() : " ORDER BY " + order.sql) + ") AS _quackapi_n" + from + " WHERE " +
			       condition + " QUALIFY _quackapi_n > " + std::to_string(offset) +
			       " AND _quackapi_n <= " + std::to_string(offset + limit);
		} else {
			CountRows(count, selected);
			pick = "true AS found" + from + " WHERE " + condition;
			if (!relation.target_is_unique) {
				// Declared without a constraint. Several rows can match, and the field answers with one.
				auto order = OrderOf(selected, rows.table).sql;
				pick += " QUALIFY row_number() OVER (PARTITION BY " + group +
				        (order.empty() ? string() : " ORDER BY " + order) + ") = 1";
			}
		}
		auto part = RowObject(selected, rows, count * limit);
		ctes[cte] = Cte(rows.name, "SELECT " + ColumnList(rows) + pick);
		auto value = relation.to_many ? "list(" + part.sql + " ORDER BY " + rows.name + "._quackapi_n)" : part.sql;
		part.sql = JoinToParent(parent, relation, values_name,
		                        "SELECT " + keys + value + " AS v FROM " + rows.name + rows.joins +
		                            (relation.to_many ? " GROUP BY ALL" : ""));
		part.shape.null_text = relation.to_many ? "[]" : "null";
		return part;
	}

	//===--------------------------------------------------------------------===//
	// Aggregates
	//===--------------------------------------------------------------------===//

	static string Call(const string &function, const string &column) {
		return function == "count_distinct" ? "count(DISTINCT " + column + ")" : function + "(" + column + ")";
	}

	//! One field of an aggregate. `empty` becomes its answer when there are no rows.
	Part AggregatePart(const GraphqlSelected &field, idx_t table, string &empty) {
		if (field.field->kind == GraphqlFieldKind::TYPENAME) {
			empty = GraphqlQuoteJson(field.parent);
			return TypeName(field);
		}
		if (field.field->kind == GraphqlFieldKind::COUNT) {
			empty = "0";
			Part part;
			part.sql = "count(*)";
			return part;
		}
		vector<Part> parts;
		empty = "{";
		for (auto &column : field.selections) {
			empty += (parts.empty() ? "" : ",") + GraphqlQuoteJson(column.key) + ":";
			if (column.field->kind == GraphqlFieldKind::TYPENAME) {
				empty += GraphqlQuoteJson(column.parent);
				parts.push_back(TypeName(column));
				continue;
			}
			empty += field.field->function == "count_distinct" ? "0" : "null";
			Part part;
			part.sql = Call(field.field->function, Quoted(table, column.field->index));
			parts.push_back(std::move(part));
		}
		empty += "}";
		return Pack(field.selections, std::move(parts));
	}

	Part AggregateObject(const GraphqlSelected &selected, idx_t table) {
		vector<Part> parts;
		string empty = "{";
		for (auto &field : selected.selections) {
			string empty_field;
			parts.push_back(AggregatePart(field, table, empty_field));
			empty += (empty.size() > 1 ? "," : "") + GraphqlQuoteJson(field.key) + ":" + empty_field;
		}
		auto part = Pack(selected.selections, std::move(parts));
		part.shape.null_text = empty + "}";
		return part;
	}

	Part RootAggregate(const GraphqlSelected &selected) {
		const auto table = selected.field->index;
		CountRows(1, selected);
		auto part = AggregateObject(selected, table);
		auto from = From(table, Alias(0), selected.location);
		// HAVING makes it one row even when no aggregate is selected, only __typename.
		part.sql = "(SELECT " + part.sql + from + " WHERE " + Where(selected, table) + " HAVING count(*) >= 0)";
		return part;
	}

	Part RelationAggregate(const GraphqlSelected &selected, Rows &parent, idx_t count) {
		auto &relation = schema.relations[selected.field->index];
		CountRows(count, selected);
		string keys, group;
		for (idx_t i = 0; i < relation.target_columns.size(); i++) {
			auto column = Quoted(relation.target, relation.target_columns[i]);
			keys += column + " AS " + Position("k", i) + ", ";
			group += (i ? ", " : "") + column;
		}
		auto part = AggregateObject(selected, relation.target);
		auto from = From(relation.target, Alias(0), selected.location);
		auto condition = BelongsTo(parent, relation) + " AND " + Where(selected, relation.target);
		part.sql =
		    JoinToParent(parent, relation, Position("_quackapi_a", next_id++),
		                 "SELECT " + keys + part.sql + " AS v" + from + " WHERE " + condition + " GROUP BY " + group);
		return part;
	}

	//===--------------------------------------------------------------------===//
	// Groups
	//===--------------------------------------------------------------------===//

	string GroupOrder(const GraphqlSelected &selected, idx_t table, const vector<idx_t> &by) {
		vector<string> order;
		unordered_set<string> used;
		// Sorting by the same thing again changes nothing.
		auto add = [&](const string &value, const string &direction) {
			if (used.insert(value).second) {
				order.push_back(value + direction);
			}
		};
		auto sent = selected.Argument("order_by");
		if (sent) {
			auto &type = schema.Get(ArgumentType(selected, "order_by"));
			auto &group = schema.Get(selected.field->type.BaseName());
			for (auto &item : sent->items) {
				for (auto &entry : item.fields) {
					if (entry.second.IsNull()) {
						continue;
					}
					if (entry.second.kind != GraphqlValueKind::OBJECT) {
						add("count(*)", Direction(entry.second));
						continue;
					}
					auto &columns = schema.Get(type.FindInput(entry.first)->type.name);
					auto &function = group.FindField(entry.first)->function;
					for (auto &direction : entry.second.fields) {
						auto column = columns.FindInput(direction.first)->column;
						if (direction.second.IsNull()) {
							continue;
						}
						if (function.empty() && std::find(by.begin(), by.end(), column) == by.end()) {
							Fail("Groups can be ordered by a column only when it is in \"by\".",
							     direction.second.location);
						}
						auto name = Quoted(table, column);
						add(function.empty() ? name : Call(function, name), Direction(direction.second));
					}
				}
			}
		}
		for (auto column : by) {
			add(Quoted(table, column), " ASC NULLS LAST");
		}
		return StringUtil::Join(order, ", ");
	}

	Part RootGroups(const GraphqlSelected &selected) {
		const auto table = selected.field->index;
		vector<idx_t> by;
		auto &columns = schema.Get(ArgumentType(selected, "by"));
		for (auto &item : selected.Argument("by")->items) {
			for (auto &value : columns.values) {
				if (value.name == item.text && std::find(by.begin(), by.end(), value.column) == by.end()) {
					by.push_back(value.column);
				}
			}
		}
		if (by.empty()) {
			Fail("\"by\" needs at least one column.", selected.location);
		}
		const auto limit = Limit(selected);
		const auto offset = Offset(selected);
		CountRows(limit, selected);
		vector<Part> parts;
		for (auto &field : selected.selections) {
			if (field.field->kind != GraphqlFieldKind::GROUP_KEY) {
				string empty;
				parts.push_back(AggregatePart(field, table, empty));
				continue;
			}
			vector<Part> key_parts;
			for (auto &column : field.selections) {
				if (column.field->kind == GraphqlFieldKind::TYPENAME) {
					key_parts.push_back(TypeName(column));
					continue;
				}
				const bool is_grouped = std::find(by.begin(), by.end(), column.field->index) != by.end();
				Part part;
				part.sql = is_grouped ? Quoted(table, column.field->index) : "NULL";
				key_parts.push_back(std::move(part));
			}
			parts.push_back(Pack(field.selections, std::move(key_parts)));
		}
		auto part = Pack(selected.selections, std::move(parts));
		string group;
		for (auto column : by) {
			group += (group.empty() ? "" : ", ") + Quoted(table, column);
		}
		auto from = From(table, Alias(0), selected.location);
		auto condition = Where(selected, table);
		part.sql = "(SELECT list(v ORDER BY _quackapi_n) FROM (SELECT " + part.sql +
		           " AS v, row_number() OVER (ORDER BY " + GroupOrder(selected, table, by) + ") AS _quackapi_n" + from +
		           " WHERE " + condition + " GROUP BY " + group + " QUALIFY _quackapi_n > " + std::to_string(offset) +
		           " AND _quackapi_n <= " + std::to_string(offset + limit) + "))";
		part.shape.null_text = "[]";
		return part;
	}

	ClientContext &context;
	const GraphqlSchema &schema;
	const GraphqlExecution &execution;
	vector<string> ctes;
	vector<string> path;
	idx_t next_id = 0;
	idx_t table_reads = 0;
	idx_t counted_rows = 0;
	idx_t conditions_used = 0;
};

class OperationRunner {
public:
	OperationRunner(Connection &con_p, const GraphqlSchema &schema_p, GraphqlExecution &execution_p)
	    : con(con_p), schema(schema_p), execution(execution_p) {
	}

	string Query(const vector<GraphqlSelected> &fields) {
		CheckRouteCalls(fields);
		vector<string> answers(fields.size());
		vector<Part> parts;
		vector<idx_t> positions;
		QuackapiTableParameters parameters;
		string sql;
		con.context->RunFunctionInTransaction([&]() {
			QueryPlanner planner(*con.context, schema, execution);
			vector<string> expressions;
			for (idx_t i = 0; i < fields.size(); i++) {
				auto &field = fields[i];
				if (field.field->kind == GraphqlFieldKind::TYPENAME) {
					answers[i] = GraphqlQuoteJson(field.parent);
				} else if (field.field->kind == GraphqlFieldKind::INTROSPECTION) {
					answers[i] = GraphqlIntrospect(schema, field, execution.max_response_bytes);
				} else if (field.field->kind != GraphqlFieldKind::ROUTE) {
					positions.push_back(i);
					parts.push_back(planner.Root(field));
					expressions.push_back(parts.back().sql);
				}
			}
			sql = planner.Statement(expressions);
			parameters = planner.parameters;
		});
		if (!parts.empty()) {
			auto result = Run(sql, parameters);
			if (result->HasError()) {
				Fail(*result, string());
			}
			auto chunk = result->Fetch();
			for (idx_t i = 0; i < parts.size(); i++) {
				QuackapiAppendJson(chunk->data[i], chunk->size(), 0, parts[i].shape, answers[positions[i]]);
			}
		}
		for (idx_t i = 0; i < fields.size(); i++) {
			if (fields[i].field->kind == GraphqlFieldKind::ROUTE) {
				answers[i] = CallRoute(fields[i]);
			}
		}
		return Object(fields, answers);
	}

	string Mutate(const vector<GraphqlSelected> &fields) {
		if (fields.size() > MAX_MUTATIONS) {
			throw GraphqlException("One request may have " + std::to_string(MAX_MUTATIONS) + " mutation fields.",
			                       fields[MAX_MUTATIONS].location, GRAPHQL_TOO_COMPLEX);
		}
		vector<string> answers;
		if (CheckRouteCalls(fields)) {
			for (auto &field : fields) {
				const bool is_route = field.field->kind == GraphqlFieldKind::ROUTE;
				if (!is_route && field.field->kind != GraphqlFieldKind::TYPENAME) {
					throw GraphqlException(
					    "A route saves its own changes, so " + GraphqlQuoteJson(field.key) +
					        " could not be undone together with it. Send the two in separate requests.",
					    field.location, GRAPHQL_BAD_USER_INPUT);
				}
				answers.push_back(is_route ? CallRoute(field) : GraphqlQuoteJson(field.parent));
			}
			return Object(fields, answers);
		}
		con.context->RunFunctionInTransaction([&]() {
			// Everything the mutations read counts together, and is refused before the first of them writes.
			QueryPlanner planner(*con.context, schema, execution);
			for (auto &field : fields) {
				if (field.field->kind != GraphqlFieldKind::TYPENAME) {
					planner.Root(field);
				}
			}
		});
		string data;
		string failed_path;
		vector<QuackapiRanStatement> ran;
		auto run_all = [&]() -> unique_ptr<QueryResult> {
			answers.clear();
			ran.clear();
			con.BeginTransaction();
			try {
				for (auto &field : fields) {
					failed_path = JsonPath({field.key});
					answers.emplace_back();
					auto error = RunMutation(field, ran, answers.back());
					if (error) {
						con.Rollback();
						return error;
					}
				}
			} catch (...) {
				con.Rollback();
				throw;
			}
			try {
				// Before the commit, because an answer that is too large has to undo the writes.
				data = Object(fields, answers);
			} catch (...) {
				con.Rollback();
				throw;
			}
			return con.Query("COMMIT");
		};
		auto result = QuackapiExecuteTransaction(con, ran, run_all, execution.stop);
		if (result->HasError()) {
			Fail(*result, failed_path);
		}
		return data;
	}

private:
	string Object(const vector<GraphqlSelected> &fields, const vector<string> &answers) const {
		string data = "{";
		for (idx_t i = 0; i < fields.size(); i++) {
			data += (i ? "," : "") + GraphqlQuoteJson(fields[i].key) + ":" + answers[i];
			if (data.size() > execution.max_response_bytes) {
				throw GraphqlException("The answer is larger than this server allows. Ask for fewer rows or fields.",
				                       GraphqlLocation(), GRAPHQL_TOO_COMPLEX);
			}
		}
		return data + "}";
	}

	//===--------------------------------------------------------------------===//
	// Routes
	//===--------------------------------------------------------------------===//

	//! Whether any field is a route.
	static bool CheckRouteCalls(const vector<GraphqlSelected> &fields) {
		idx_t calls = 0;
		for (auto &field : fields) {
			if (field.field->kind == GraphqlFieldKind::ROUTE && ++calls > MAX_ROUTE_CALLS) {
				throw GraphqlException("One request may call " + std::to_string(MAX_ROUTE_CALLS) + " routes.",
				                       field.location, GRAPHQL_TOO_COMPLEX);
			}
		}
		return calls > 0;
	}

	string CallRoute(const GraphqlSelected &field) {
		auto &route = schema.routes[field.field->index];
		auto fail = [&](const string &message, const char *code) {
			execution.errors.push_back({message, field.location, JsonPath({field.key}), code});
			return string("null");
		};
		if (execution.stop()) {
			return fail("The query took longer than this server allows.", GRAPHQL_TIMEOUT);
		}
		string body = "{";
		for (auto &argument : field.field->arguments) {
			auto value = field.Argument(argument.name);
			if (value) {
				body += (body.size() > 1 ? "," : "") + GraphqlQuoteJson(route.call.arguments[argument.column].name) +
				        ":" + value->ToJson();
			}
		}
		body += "}";
		auto arguments = ReadJson(body);
		auto answer = execution.call_route(route.call, yyjson_doc_get_root(arguments.get()));
		if (!answer.error.empty()) {
			return fail(answer.error, GRAPHQL_BAD_USER_INPUT);
		}
		auto &type = field.field->type;
		if (route.call.route.empty_status != 0 && answer.status == route.call.route.empty_status) {
			return type.IsList() ? "[]" : "null";
		}
		if (answer.status < 200 || answer.status >= 300) {
			return fail(RouteProblem(answer), RouteErrorCode(answer.status));
		}
		if (answer.body.empty()) {
			return "null";
		}
		if (type.BaseName() == "String") {
			return GraphqlQuoteJson(answer.body);
		}
		auto json = ReadJson(answer.body);
		if (!json) {
			return type.BaseName() == "JSON" ? GraphqlQuoteJson(answer.body)
			                                 : fail("The route did not answer with JSON.", GRAPHQL_EXECUTION_FAILED);
		}
		string result;
		AppendRouteRows(yyjson_doc_get_root(json.get()), field, route, result);
		return result;
	}

	//! The part of a route's answer that was asked for.
	void AppendRouteRows(yyjson_val *json, const GraphqlSelected &field, const GraphqlRoute &route, string &out) const {
		size_t index, count;
		yyjson_val *item;
		if (field.selections.empty()) {
			out += WriteJson(json);
			return;
		}
		if (yyjson_is_arr(json)) {
			out += "[";
			yyjson_arr_foreach(json, index, count, item) {
				out += index ? "," : "";
				AppendRouteRows(item, field, route, out);
			}
			out += "]";
			return;
		}
		if (!yyjson_is_obj(json)) {
			out += "null";
			return;
		}
		out += "{";
		bool first = true;
		for (auto &selected : field.selections) {
			out += (first ? "" : ",") + GraphqlQuoteJson(selected.key) + ":";
			first = false;
			if (selected.field->kind == GraphqlFieldKind::TYPENAME) {
				out += GraphqlQuoteJson(selected.parent);
				continue;
			}
			auto &column = route.columns[selected.field->index];
			auto value = yyjson_obj_getn(json, column.data(), column.size());
			out += value ? WriteJson(value) : "null";
		}
		out += "}";
	}

	//! What a refusal says: its "detail", which is a text or a list of problems.
	static string RouteProblem(const GraphqlRouteAnswer &answer) {
		auto json = ReadJson(answer.body);
		auto detail = yyjson_obj_get(yyjson_doc_get_root(json.get()), "detail");
		if (yyjson_is_str(detail)) {
			return string(yyjson_get_str(detail), yyjson_get_len(detail));
		}
		string message;
		size_t index, count;
		yyjson_val *issue;
		yyjson_arr_foreach(detail, index, count, issue) {
			auto text = yyjson_obj_get(issue, "msg");
			if (yyjson_is_str(text)) {
				message += (message.empty() ? "" : "; ") + string(yyjson_get_str(text)) + " at " +
				           WriteJson(yyjson_obj_get(issue, "loc"));
			}
		}
		return message.empty() ? "The route answered with HTTP " + std::to_string(answer.status) + "." : message + ".";
	}

	static const char *RouteErrorCode(int status) {
		switch (status) {
		case 400:
		case 422:
			return GRAPHQL_BAD_USER_INPUT;
		case 401:
			return GRAPHQL_UNAUTHENTICATED;
		case 403:
			return GRAPHQL_FORBIDDEN;
		case 404:
			return GRAPHQL_NOT_FOUND;
		case 409:
			return GRAPHQL_CONFLICT;
		case 429:
			return GRAPHQL_RATE_LIMITED;
		case 504:
			return GRAPHQL_TIMEOUT;
		default:
			return GRAPHQL_EXECUTION_FAILED;
		}
	}

	[[noreturn]] static void Forbidden(const string &path) {
		throw GraphqlException({{"A table policy denies this.", GraphqlLocation(), path, GRAPHQL_FORBIDDEN}});
	}

	[[noreturn]] void Fail(QueryResult &result, const string &path) const {
		if (execution.stop()) {
			throw GraphqlException(
			    {{"The query took longer than this server allows.", GraphqlLocation(), path, GRAPHQL_TIMEOUT}});
		}
		int status = 0;
		string body;
		if (QuackapiTableError(result, status, body)) {
			if (status == 403) {
				Forbidden(path);
			}
			auto message = result.GetError();
			const string prefix = "Constraint Error: ";
			if (StringUtil::StartsWith(message, prefix)) {
				message = message.substr(prefix.size());
			}
			throw GraphqlException(
			    {{message, GraphqlLocation(), path, status == 409 ? GRAPHQL_CONFLICT : GRAPHQL_BAD_USER_INPUT}});
		}
		if (QuackapiIsWriteConflict(result.GetErrorObject())) {
			throw GraphqlException({{result.GetError(), GraphqlLocation(), path, GRAPHQL_CONFLICT}});
		}
		if (execution.hide_errors) {
			fprintf(stderr, "quackapi: internal error: %s\n", result.GetError().c_str());
		}
		throw GraphqlException({{execution.hide_errors ? "Internal Server Error" : result.GetError(), GraphqlLocation(),
		                         path, GRAPHQL_EXECUTION_FAILED}});
	}

	//! Run a read, with the policies of every table in it applied.
	unique_ptr<QueryResult> Run(const string &sql, const QuackapiTableParameters &parameters) {
		bool deny = false;
		string policy_error;
		auto secured = RewriteHandlerWithPolicies(*con.context->db, sql, execution.authenticated, deny, policy_error,
		                                          QuackapiGetTenant(*con.context));
		if (deny || !policy_error.empty()) {
			Forbidden(string());
		}
		identifier_map_t<BoundParameterData> values;
		for (auto &value : parameters.Values()) {
			values.emplace(Identifier(value.first), BoundParameterData(Value(value.second)));
		}
		return QuackapiRunWithParameters(con, secured, values, execution.claims);
	}

	//! Read the row a mutation is about, with everything the client selected below it. Returns the error, if any.
	unique_ptr<QueryResult> ReadRow(const GraphqlSelected &field, const GraphqlValue &key, string &answer) {
		Part part;
		QuackapiTableParameters parameters;
		string sql;
		con.context->RunFunctionInTransaction([&]() {
			QueryPlanner planner(*con.context, schema, execution);
			part = planner.Root(field, &key);
			sql = planner.Statement({part.sql});
			parameters = planner.parameters;
		});
		auto result = Run(sql, parameters);
		if (result->HasError()) {
			return result;
		}
		auto chunk = result->Fetch();
		answer.clear();
		QuackapiAppendJson(chunk->data[0], chunk->size(), 0, part.shape, answer);
		return nullptr;
	}

	unique_ptr<QueryResult> RunMutation(const GraphqlSelected &field, vector<QuackapiRanStatement> &ran,
	                                    string &answer) {
		if (field.field->kind == GraphqlFieldKind::TYPENAME) {
			answer = GraphqlQuoteJson(field.parent);
			return nullptr;
		}
		answer = "null";
		const auto kind = field.field->kind;
		auto &table = schema.tables[field.field->index];
		auto &key_column = table.shape.columns[table.key[0]];
		GraphqlValue key;
		if (kind != GraphqlFieldKind::CREATE) {
			key = *field.Argument(field.field->arguments[0].name);
		}
		if (kind == GraphqlFieldKind::REMOVE) {
			auto error = ReadRow(field, key, answer);
			if (error || answer == "null") {
				return error;
			}
		}
		auto written = Write(field, table, key_column, key, ran);
		if (written->HasError()) {
			return written;
		}
		auto chunk = written->Fetch();
		if (!chunk || chunk->size() == 0) {
			answer = "null";
			return nullptr;
		}
		if (kind == GraphqlFieldKind::REMOVE) {
			return nullptr;
		}
		if (kind == GraphqlFieldKind::CREATE) {
			auto &names = written->GetNames();
			for (idx_t i = 0; i < names.size(); i++) {
				if (StringUtil::CIEquals(names[i].GetIdentifierName(), key_column.name)) {
					key.kind = GraphqlValueKind::STRING;
					key.text = chunk->GetValue(i, 0).ToString();
				}
			}
		}
		// Whatever is left of the write has to finish before the next statement.
		written.reset();
		return ReadRow(field, key, answer);
	}

	unique_ptr<QueryResult> Write(const GraphqlSelected &field, const GraphqlTable &table,
	                              const QuackapiTableColumn &key_column, const GraphqlValue &key,
	                              vector<QuackapiRanStatement> &ran) {
		QuackapiRoute route;
		auto api = make_shared_ptr<QuackapiTableApi>();
		api->table = table.name;
		api->key = key_column.name;
		api->key_parameter = KEY_PARAMETER;
		api->operation = field.field->kind == GraphqlFieldKind::CREATE   ? QuackapiTableOperation::CREATE
		                 : field.field->kind == GraphqlFieldKind::UPDATE ? QuackapiTableOperation::UPDATE
		                                                                 : QuackapiTableOperation::REMOVE;
		route.table_api = std::move(api);
		auto body = Body(field, table);
		vector<std::pair<string, string>> path_params;
		identifier_map_t<BoundParameterData> values;
		if (field.field->kind != GraphqlFieldKind::CREATE) {
			path_params.emplace_back(key_column.name, key.text);
			values.emplace(Identifier(KEY_PARAMETER), BoundParameterData(KeyValue(field, key_column, key)));
		}
		auto plan = QuackapiPlanTableRequest(con, route, path_params,
		                                     {{}, body, true, execution.authenticated, execution.claims});
		if (plan.status == 403) {
			Forbidden(JsonPath({field.key}));
		}
		if (plan.status != 0) {
			vector<GraphqlError> errors;
			for (auto &issue : plan.issues) {
				errors.push_back({issue.message + " at " + issue.loc_json + ".", field.location, JsonPath({field.key}),
				                  GRAPHQL_BAD_USER_INPUT});
			}
			throw GraphqlException(std::move(errors));
		}
		for (auto &value : plan.values) {
			values.emplace(Identifier(value.first), BoundParameterData(Value(value.second)));
		}
		ran.push_back({plan.sql, values});
		return QuackapiRunTableWrite(con, plan.sql, plan.read_back_sql, values, execution.claims);
	}

	Value KeyValue(const GraphqlSelected &field, const QuackapiTableColumn &column, const GraphqlValue &key) {
		Value value;
		con.context->RunFunctionInTransaction([&]() {
			auto problem = QuackapiCheckValue(*con.context, column.type, key.text);
			if (!problem.message.empty()) {
				throw GraphqlException({{problem.message + ", for " + GraphqlQuoteJson(column.name) + ".", key.location,
				                         JsonPath({field.key}), GRAPHQL_BAD_USER_INPUT}});
			}
			value = Value(QuackapiCastableText(column.type, key.text)).CastAs(*con.context, column.type);
		});
		return value;
	}

	//! The `input` argument as the JSON body the table API reads, under the columns' own names.
	string Body(const GraphqlSelected &field, const GraphqlTable &table) const {
		string body = "{";
		for (auto &argument : field.field->arguments) {
			if (argument.column != DConstants::INVALID_INDEX) {
				continue;
			}
			auto &type = schema.Get(argument.type.name);
			for (auto &entry : field.Argument(argument.name)->fields) {
				auto &column = table.shape.columns[type.FindInput(entry.first)->column];
				body += (body.size() > 1 ? "," : "") + GraphqlQuoteJson(column.name) + ":" + entry.second.ToJson();
			}
		}
		return body + "}";
	}

	Connection &con;
	const GraphqlSchema &schema;
	GraphqlExecution &execution;
};

} // namespace

string GraphqlExecute(Connection &con, const GraphqlSchema &schema, const GraphqlOperation &operation,
                      GraphqlExecution &execution) {
	OperationRunner runner(con, schema, execution);
	return operation.is_mutation ? runner.Mutate(operation.fields) : runner.Query(operation.fields);
}

} // namespace duckdb
