#include "quackapi_table_routes.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "yyjson.hpp"

#include "quackapi_answer.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_policy.hpp"
#include "quackapi_state.hpp"
#include "quackapi_table_shape.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_type_issue.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"
#include "quackapi_write_conflict.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

namespace {

constexpr const char *POLICY_DENIED = "A row access or masking policy denies this write";

bool IsPagingName(const string &name) {
	return name == "limit" || name == "offset" || name == "sort" || name == "after";
}

//! `column` or `column__operator`. A column whose own name reads like a filter wins.
const QuackapiTableColumn *ParseFilter(const QuackapiTableShape &shape, const string &name,
                                       QuackapiFilterOperator &op) {
	op = QuackapiFilterOperator::EQ;
	auto column = shape.Find(name);
	if (!column) {
		auto split = name.rfind("__");
		if (split == string::npos) {
			return nullptr;
		}
		column = shape.Find(name.substr(0, split));
		auto suffix = name.substr(split + 2);
		bool known = false;
		for (auto &filter : QuackapiFilters()) {
			if (suffix == filter.suffix) {
				op = filter.op;
				known = true;
			}
		}
		if (!known) {
			return nullptr;
		}
	}
	return column && QuackapiAllowsFilter(column->type, op) ? column : nullptr;
}

string Location(const char *place, const string &name) {
	return "[\"" + string(place) + "\",\"" + QuackapiJsonEscape(name) + "\"]";
}

string Detail(const string &message) {
	return "{\"detail\":\"" + QuackapiJsonEscape(message) + "\"}";
}

//! Declared as VARCHAR, so that text which happens to look like a number is left alone.
void AddParameters(QuackapiTablePlan &plan, const QuackapiTableParameters &parameters) {
	for (auto &value : parameters.Values()) {
		QuackapiParamSpec spec;
		spec.name = value.first;
		spec.type_name = "VARCHAR";
		plan.params.push_back(std::move(spec));
		plan.values.push_back(value);
	}
}

//! What tells two keys apart. Unique indexes compare bytes, but `=` follows the collation of a text column, or
//! default_collation, and could then find several rows.
string KeyColumn(ClientContext &context, const QuackapiTableShape &shape, const QuackapiTableApi &api) {
	auto name = QuackapiQuoteIdentifier(api.key);
	auto key = shape.FindKey(api.key);
	if (!key || key->type.id() != LogicalTypeId::VARCHAR || key->type.IsJSONType()) {
		return name;
	}
	Value collation;
	const bool collated =
	    !StringType::GetCollation(key->type).empty() ||
	    (context.TryGetCurrentSetting("default_collation", collation) && !collation.ToString().empty());
	return collated ? name + " COLLATE \"binary\"" : name;
}

//! Two keys that the collation makes equal need an order too.
string KeyOrder(ClientContext &context, const QuackapiTableShape &shape, const QuackapiTableApi &api) {
	auto name = QuackapiQuoteIdentifier(api.key);
	auto column = KeyColumn(context, shape, api);
	return column == name ? name : name + ", " + column;
}

string KeyCondition(ClientContext &context, const QuackapiTableShape &shape, const QuackapiTableApi &api) {
	auto &parameter = api.key_parameter.empty() ? api.key : api.key_parameter;
	const bool plain = std::all_of(parameter.begin(), parameter.end(),
	                               [](char c) { return StringUtil::CharacterIsAlphaNumeric(c) || c == '_'; }) &&
	                   !StringUtil::CharacterIsDigit(parameter[0]);
	return KeyColumn(context, shape, api) + " = $" + (plain ? parameter : QuackapiQuoteIdentifier(parameter));
}

//! Whether "the rows after this key" names each of the others once. Nothing says it of a view.
bool CanPageByKey(const QuackapiTableShape &shape, const QuackapiTableColumn *key) {
	return key && QuackapiHasOrder(key->type) && (shape.is_view || shape.key_is_unique);
}

string SelectByKey(ClientContext &context, const QuackapiTableShape &shape, const QuackapiTableApi &api) {
	return "SELECT * FROM " + QuackapiQuoteIdentifier(api.table) + " WHERE " + KeyCondition(context, shape, api);
}

void PlanList(ClientContext &context, const QuackapiTableApi &api, const QuackapiTableShape &shape,
              const QuackapiTableRequest &request, QuackapiTablePlan &plan, vector<QuackapiValidationIssue> &issues) {
	QuackapiTableParameters parameters(api.key);
	auto key = shape.FindKey(api.key);
	vector<string> conditions;
	vector<string> order;
	bool sorted_by_key = false;
	bool key_descending = false;
	auto add_issue = [&](const string &name, const QuackapiValueProblem &problem) {
		issues.push_back({Location("query", name), problem.message, problem.type});
	};

	for (auto &entry : request.query) {
		if (entry.first != "sort") {
			continue;
		}
		for (auto &item : StringUtil::Split(entry.second, ',')) {
			const bool descending = item[0] == '-';
			auto name = descending ? item.substr(1) : item;
			auto column = shape.Find(name);
			if (!column || !QuackapiIsComparable(column->type)) {
				add_issue("sort", {"Cannot sort by \"" + name + "\"", "value_error"});
				continue;
			}
			if (column == key && !sorted_by_key) {
				sorted_by_key = true;
				key_descending = descending;
			}
			order.push_back(QuackapiQuoteIdentifier(name) + (descending ? " DESC" : ""));
		}
	}
	const bool key_order = order.empty() || (order.size() == 1 && sorted_by_key);
	const auto key_name = QuackapiQuoteIdentifier(api.key);
	const auto key_column = KeyColumn(context, shape, api);
	const bool collated = key_column != key_name;
	if (!sorted_by_key) {
		order.push_back(KeyOrder(context, shape, api));
	} else if (collated) {
		order.push_back(key_column + (key_descending ? " DESC" : ""));
	}

	for (auto &entry : request.query) {
		auto &name = entry.first;
		auto &text = entry.second;
		if (name == "after" && key && QuackapiHasOrder(key->type)) {
			auto problem = QuackapiCheckValue(context, key->type, text);
			if (!CanPageByKey(shape, key)) {
				problem = {"after needs a key without duplicates, and \"" + key->name +
				               "\" is not a primary key or unique; page with offset",
				           "value_error"};
			} else if (!key_order) {
				problem = {"after pages by the key; sort by the key alone, or page with offset", "value_error"};
			}
			if (!problem.message.empty()) {
				add_issue(name, problem);
				continue;
			}
			const string beyond = key_descending ? " < " : " > ";
			const auto last = parameters.AddTyped(key->type, text);
			auto condition = key_name + beyond + last;
			if (collated) {
				condition += " OR (" + key_name + " = " + last + " AND " + key_column + beyond + last + ")";
			}
			if (!shape.is_view && !key->not_null) {
				// A unique column may still hold NULLs, and they sort last.
				condition += " OR " + key_name + " IS NULL";
			}
			conditions.push_back("(" + condition + ")");
			continue;
		}
		if (IsPagingName(name) && name != "after") {
			continue;
		}
		QuackapiFilterOperator op;
		auto column = name == "after" ? nullptr : ParseFilter(shape, name, op);
		if (!column) {
			add_issue(name, {"Unknown query parameter", "extra_forbidden"});
			continue;
		}
		auto values = op == QuackapiFilterOperator::IN ? StringUtil::Split(text, ',') : vector<string> {text};
		auto problem = QuackapiCheckFilter(context, *column, op, values);
		if (!problem.message.empty()) {
			add_issue(name, problem);
			continue;
		}
		conditions.push_back(QuackapiFilterSql(*column, op, values, parameters));
	}
	AddParameters(plan, parameters);
	plan.sql = "SELECT * FROM " + QuackapiQuoteIdentifier(api.table) +
	           (conditions.empty() ? string() : " WHERE " + StringUtil::Join(conditions, " AND ")) + " ORDER BY " +
	           StringUtil::Join(order, ", ") + " LIMIT $limit OFFSET $offset";
}

struct BodyField {
	bool is_null = false;
	//! What a cast to the column's type reads, by way of JSON when `is_json` is set.
	string text;
	bool is_json = false;
	bool kind_matches = true;
	QuackapiInputKind kind = QuackapiInputKind::OTHER;
};

string WriteJson(yyjson_val *value) {
	size_t size = 0;
	std::unique_ptr<char, decltype(&free)> text(
	    yyjson_val_write_opts(value, YYJSON_WRITE_NOFLAG, nullptr, &size, nullptr), free);
	if (!text) {
		throw InvalidInputException("Could not read a JSON value");
	}
	return string(text.get(), size);
}

BodyField ReadBodyField(yyjson_val *value, const LogicalType &type) {
	BodyField field;
	field.kind = yyjson_is_str(value)   ? QuackapiInputKind::TEXT
	             : yyjson_is_raw(value) ? QuackapiInputKind::NUMBER
	                                    : QuackapiInputKind::OTHER;
	if (yyjson_is_null(value)) {
		field.is_null = true;
		return field;
	}
	if (QuackapiIsJsonShaped(type)) {
		field.is_json = true;
		field.text = WriteJson(value);
		if (type.id() == LogicalTypeId::LIST || type.id() == LogicalTypeId::ARRAY ||
		    type.id() == LogicalTypeId::TUPLE) {
			field.kind_matches = yyjson_is_arr(value);
		} else if (type.IsNested() && type.id() != LogicalTypeId::VARIANT) {
			field.kind_matches = yyjson_is_obj(value);
		}
		return field;
	}
	if (yyjson_is_str(value)) {
		field.text = string(yyjson_get_str(value), yyjson_get_len(value));
		field.kind_matches = type.id() != LogicalTypeId::BOOLEAN;
	} else if (yyjson_is_raw(value)) {
		// The number as the client wrote it, so a DECIMAL or HUGEINT keeps every digit.
		field.text = string(yyjson_get_raw(value), yyjson_get_len(value));
		// A cast makes a number too large for a DOUBLE infinite, which JSON cannot answer with.
		const bool is_float = type.id() == LogicalTypeId::FLOAT || type.id() == LogicalTypeId::DOUBLE;
		field.kind_matches = (type.IsNumeric() || QuackapiIsWholeNumber(type)) &&
		                     (!is_float || std::isfinite(std::strtod(field.text.c_str(), nullptr)));
	} else {
		field.text = yyjson_is_true(value) ? "true" : "false";
		field.kind_matches = type.id() == LogicalTypeId::BOOLEAN;
	}
	return field;
}

//! What a write sets: the SQL value for each column, in table order.
using Assignments = vector<std::pair<const QuackapiTableColumn *, string>>;

//! Reads the body as fields of the table. A create or replace needs every field without a default.
Assignments ReadBody(ClientContext &context, const QuackapiTableApi &api, const QuackapiTableShape &shape,
                     const vector<std::pair<string, string>> &path_params, const QuackapiTableRequest &request,
                     QuackapiTableParameters &parameters, vector<QuackapiValidationIssue> &issues) {
	Assignments assignments;
	std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> document(
	    request.json_body ? yyjson_read(request.body.data(), request.body.size(), YYJSON_READ_NUMBER_AS_RAW) : nullptr,
	    yyjson_doc_free);
	if (request.json_body && !document) {
		issues.push_back({"[\"body\"]", "JSON decode error", "json_invalid"});
		return assignments;
	}
	auto root = document ? yyjson_doc_get_root(document.get()) : nullptr;
	if (!yyjson_is_obj(root)) {
		issues.push_back({"[\"body\"]", "Input should be a valid dictionary or object to extract fields from",
		                  "model_attributes_type"});
		return assignments;
	}

	unordered_map<string, yyjson_val *> members;
	size_t index, count;
	yyjson_val *member_name, *member;
	yyjson_obj_foreach(root, index, count, member_name, member) {
		if (issues.size() >= QUACKAPI_MAX_BODY_ISSUES) {
			return assignments;
		}
		string name(yyjson_get_str(member_name), yyjson_get_len(member_name));
		auto column = shape.Find(name);
		if (!column) {
			issues.push_back({Location("body", name), "Extra inputs are not permitted", "extra_forbidden"});
		} else if (column->generated) {
			issues.push_back({Location("body", name), "Generated column cannot be written", "extra_forbidden"});
		} else if (!members.emplace(name, member).second) {
			issues.push_back({Location("body", name), "Field given more than once", "value_error"});
		}
	}

	const bool create = api.operation == QuackapiTableOperation::CREATE;
	const bool replace = api.operation == QuackapiTableOperation::REPLACE;
	auto key = shape.FindKey(api.key);
	for (auto &column : shape.columns) {
		if (column.generated) {
			continue;
		}
		const bool is_key = &column == key;
		auto location = Location("body", column.name);
		auto found = members.find(column.name);
		if (found == members.end()) {
			if (is_key && !create) {
				continue;
			}
			if ((create || replace) && (column.not_null || is_key) && !column.has_default) {
				issues.push_back({location, "Field required", "missing"});
			} else if (replace) {
				assignments.emplace_back(&column, "DEFAULT");
			}
			continue;
		}
		auto field = ReadBodyField(found->second, column.type);
		if (field.is_null) {
			if (column.not_null || is_key) {
				issues.push_back(QuackapiTypeIssue(location, column.type, field.kind));
			} else {
				assignments.emplace_back(&column, "NULL");
			}
			continue;
		}
		if (!field.kind_matches) {
			issues.push_back(QuackapiTypeIssue(location, column.type, field.kind, field.text));
			continue;
		}
		if (!QuackapiReadStored(context, column.type, field.text, field.kind, field.is_json, location, issues)) {
			continue;
		}
		if (is_key && !create) {
			for (auto &path_param : path_params) {
				if (!StringUtil::CIEquals(path_param.first, api.key) || !Value::StringIsValid(path_param.second)) {
					continue;
				}
				// A path that is not a valid key is reported where the path is bound.
				auto in_path = Value(QuackapiCastableText(column.type, path_param.second))
				                   .TryCastAs(context, column.type, nullptr, true);
				auto in_body = Value(field.text).TryCastAs(context, column.type, nullptr, true);
				if (in_path && in_body && *in_path != *in_body) {
					issues.push_back({location, "The key cannot be changed; it must match the path", "value_error"});
				}
			}
			continue;
		}
		assignments.emplace_back(&column, parameters.AddStored(column.type, field.text, field.is_json));
	}
	return assignments;
}

string DenyUnless(const string &condition, const string &value) {
	return "CASE WHEN " + condition + " THEN " + value + " ELSE error('" + POLICY_DENIED + "') END";
}

constexpr const char *CLAIMS_PREFIX = "claims_";

void ReplaceClaims(unique_ptr<ParsedExpression> &expression, ClientContext &context,
                   const unordered_map<string, string> &claims) {
	if (expression->GetExpressionClass() == ExpressionClass::PARAMETER) {
		auto name = expression->Cast<ParameterExpression>().Identifier().GetIdentifierName();
		if (!StringUtil::StartsWith(StringUtil::Lower(name), CLAIMS_PREFIX)) {
			return;
		}
		auto claim = claims.find(name.substr(string(CLAIMS_PREFIX).size()));
		auto variable = "quackapi_" + name;
		ClientConfig::GetConfig(context).SetUserVariable(variable, claim == claims.end() ? Value(LogicalType::VARCHAR)
		                                                                                 : Value(claim->second));
		vector<unique_ptr<ParsedExpression>> arguments;
		arguments.push_back(ConstantExpression::String(variable));
		expression = make_uniq<FunctionExpression>(Identifier("getvariable"), std::move(arguments));
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    *expression, [&](unique_ptr<ParsedExpression> &child) { ReplaceClaims(child, context, claims); });
}

//! DuckDB takes no parameters in RETURNING. There the policy reads $claims_* from variables of the request's own
//! connection, so that a claim's value still never becomes SQL.
string ReturningExpression(const string &sql, ClientContext &context, const unordered_map<string, string> &claims) {
	auto expression = Parser::GetBuiltinParser().ParseSingleExpression(sql);
	ReplaceClaims(expression, context, claims);
	return "(" + expression->ToString() + ")";
}

//! The row to write must be one the policy lets the caller see, and it comes back masked as a read would show it.
//! RETURNING sees the new row, defaults included, and an error in it undoes the statement.
string Returning(ClientContext &context, const QuackapiTableShape &shape, const QuackapiTablePolicy &policy,
                 const unordered_map<string, string> &claims) {
	if (!policy.bound) {
		return " RETURNING *";
	}
	string result;
	for (auto &column : shape.columns) {
		auto name = QuackapiQuoteIdentifier(column.name);
		auto value = name;
		for (auto &mask : policy.masks) {
			if (StringUtil::CIEquals(mask.first, column.name)) {
				value = ReturningExpression(mask.second, context, claims);
			}
		}
		if (result.empty() && !policy.row_filter.empty()) {
			value = DenyUnless(ReturningExpression(policy.row_filter, context, claims), value);
		}
		result += (result.empty() ? " RETURNING " : ", ") + value + " AS " + name;
	}
	return result;
}

//! The row a write may touch: the one with this key, if the caller can see it. Overwriting a column that a mask hides
//! from the caller fails, so a masked value that was read is never written back over the real one. A key that a mask
//! hides finds no row, as when reading: trying keys would show which ones exist.
string WriteCondition(ClientContext &context, const QuackapiTableApi &api, const QuackapiTableShape &shape,
                      const QuackapiTablePolicy &policy, const Assignments &assignments) {
	auto condition = KeyCondition(context, shape, api);
	if (!policy.row_filter.empty()) {
		condition += " AND (" + policy.row_filter + ")";
	}
	string unmasked;
	for (auto &mask : policy.masks) {
		// Compared as text, because a mask may answer '***' for a column that is not text.
		auto is_visible =
		    "(" + mask.second + ")::VARCHAR IS NOT DISTINCT FROM " + QuackapiQuoteIdentifier(mask.first) + "::VARCHAR";
		if (StringUtil::CIEquals(mask.first, api.key)) {
			condition += " AND " + is_visible;
		}
		for (auto &assignment : assignments) {
			if (StringUtil::CIEquals(mask.first, assignment.first->name)) {
				unmasked += (unmasked.empty() ? "" : " AND ") + is_visible;
			}
		}
	}
	if (unmasked.empty()) {
		return condition;
	}
	// The outer CASE keeps the error away from every other row, whatever order the conditions run in.
	return condition + " AND CASE WHEN " + condition + " THEN " + DenyUnless(unmasked, "true") + " ELSE false END";
}

string WriteSql(ClientContext &context, const QuackapiTableApi &api, const QuackapiTableShape &shape,
                const QuackapiTablePolicy &policy, const Assignments &assignments,
                const unordered_map<string, string> &claims) {
	auto table = QuackapiQuoteIdentifier(api.table);
	if (api.operation == QuackapiTableOperation::REMOVE) {
		return "DELETE FROM " + table + " WHERE " + WriteCondition(context, api, shape, policy, assignments) +
		       " RETURNING " + QuackapiQuoteIdentifier(api.key);
	}
	vector<string> names, values, pairs;
	for (auto &assignment : assignments) {
		names.push_back(QuackapiQuoteIdentifier(assignment.first->name));
		values.push_back(assignment.second);
		pairs.push_back(names.back() + " = " + assignment.second);
	}
	if (api.operation == QuackapiTableOperation::CREATE) {
		auto row = names.empty()
		               ? " DEFAULT VALUES"
		               : " (" + StringUtil::Join(names, ", ") + ") VALUES (" + StringUtil::Join(values, ", ") + ")";
		return "INSERT INTO " + table + row + Returning(context, shape, policy, claims);
	}
	return "UPDATE " + table + " SET " + StringUtil::Join(pairs, ", ") + " WHERE " +
	       WriteCondition(context, api, shape, policy, assignments) +
	       (shape.is_referenced ? string() : Returning(context, shape, policy, claims));
}

//! What quackapi_routes() shows for a write, and what CREATE prepares to prove that the table takes such a write.
string ExampleWriteSql(ClientContext &context, const QuackapiTableApi &api, const QuackapiTableShape &shape,
                       unordered_map<string, string> &parameter_columns) {
	QuackapiTableParameters parameters(api.key);
	Assignments assignments;
	auto key = shape.FindKey(api.key);
	for (auto &column : shape.columns) {
		if (!column.generated && (&column != key || api.operation == QuackapiTableOperation::CREATE)) {
			assignments.emplace_back(&column,
			                         parameters.AddStored(column.type, string(), QuackapiIsJsonShaped(column.type)));
			parameter_columns[parameters.Values().back().first] = column.name;
		}
	}
	if (assignments.empty() && api.operation != QuackapiTableOperation::REMOVE) {
		return SelectByKey(context, shape, api);
	}
	return WriteSql(context, api, shape, QuackapiTablePolicy(), assignments, {});
}

bool TakesBody(QuackapiTableOperation operation) {
	return operation == QuackapiTableOperation::CREATE || operation == QuackapiTableOperation::REPLACE ||
	       operation == QuackapiTableOperation::UPDATE;
}

QuackapiParamSpec PagingParam(const char *name, const char *type, const char *default_value, int32_t minimum) {
	QuackapiParamSpec spec;
	spec.name = name;
	spec.type_name = type;
	spec.has_default = true;
	spec.default_raw = default_value;
	spec.has_ge = true;
	spec.ge = Value::INTEGER(minimum);
	return spec;
}

TriggerEventType WriteEvent(QuackapiTableOperation operation) {
	switch (operation) {
	case QuackapiTableOperation::CREATE:
		return TriggerEventType::INSERT_EVENT;
	case QuackapiTableOperation::REMOVE:
		return TriggerEventType::DELETE_EVENT;
	default:
		return TriggerEventType::UPDATE_EVENT;
	}
}

QuackapiTablePlan PolicyDenied(bool authenticated) {
	QuackapiTablePlan plan;
	plan.status = 403;
	plan.error_body = Detail(QuackapiPolicyDenied(authenticated));
	return plan;
}

} // namespace

bool QuackapiTableRouteWrites(const QuackapiTableApi &api) {
	return api.operation != QuackapiTableOperation::LIST && api.operation != QuackapiTableOperation::GET;
}

string QuackapiTableWriteSql(ClientContext &context, const QuackapiTableApi &api,
                             unordered_map<string, string> &parameter_columns) {
	return ExampleWriteSql(context, api, QuackapiReadTable(context, api.table, api.key), parameter_columns);
}

bool QuackapiTableWriteAllowed(DatabaseInstance &db, const QuackapiTableApi &api, bool authenticated,
                               const string &tenant_database) {
	QuackapiTablePolicy policy;
	return QuackapiGetTableWritePolicy(db, api.table, WriteEvent(api.operation), authenticated, tenant_database,
	                                   policy);
}

vector<QuackapiRoute> QuackapiMakeTableRoutes(Connection &con, const string &table, const string &base_path,
                                              const string &key, const vector<QuackapiTableOperation> &writes) {
	QuackapiTableShape shape;
	try {
		con.context->RunFunctionInTransaction([&]() { shape = QuackapiReadTable(*con.context, table, key); });
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (error.Type() == ExceptionType::CATALOG) {
			throw InvalidInputException("CREATE API FOR TABLE: there is no table \"%s\" in the schema main of the "
			                            "database in use",
			                            table);
		}
		throw InvalidInputException("Invalid handler SQL for API table \"%s\": %s", table, error.Message());
	}
	auto key_column = shape.FindKey(key);
	if (!key_column) {
		throw InvalidInputException(
		    "CREATE API FOR TABLE: \"%s\" has no column \"%s\"; name its key with KEY '<column>'", table, key);
	}
	if (!writes.empty() && shape.is_view) {
		throw InvalidInputException("CREATE API FOR TABLE: \"%s\" is a view, which cannot be WRITABLE", table);
	}
	if (!writes.empty() && !shape.key_is_unique) {
		throw InvalidInputException("CREATE API FOR TABLE: a WRITABLE API changes one row at a time, so \"%s\" must be "
		                            "the primary key or have a unique index of its own",
		                            key);
	}

	vector<QuackapiTableOperation> operations {QuackapiTableOperation::LIST, QuackapiTableOperation::GET};
	operations.insert(operations.end(), writes.begin(), writes.end());
	vector<QuackapiRoute> routes;
	for (auto operation : operations) {
		auto api = make_shared_ptr<QuackapiTableApi>();
		api->table = table;
		api->key = key;
		api->operation = operation;
		QuackapiRoute route;
		route.method = "GET";
		route.pattern = base_path + "/:" + key;
		if (!writes.empty()) {
			route.response_envelope = "object";
			route.empty_status = 404;
		}
		if (QuackapiIsText(key_column->type)) {
			// Declared, so that a text key which looks like a number is left alone.
			QuackapiParamSpec spec;
			spec.name = key;
			spec.type_name = "VARCHAR";
			route.params.push_back(std::move(spec));
		}
		switch (operation) {
		case QuackapiTableOperation::LIST: {
			route.name = table + "_list";
			route.pattern = base_path;
			route.response_envelope = "array";
			route.empty_status = 0;
			route.handler_sql = "SELECT * FROM " + QuackapiQuoteIdentifier(table) + " ORDER BY " +
			                    KeyOrder(*con.context, shape, *api) + " LIMIT $limit OFFSET $offset";
			auto limit = PagingParam("limit", "INTEGER", "100", 1);
			limit.has_le = true;
			limit.le = Value::INTEGER(1000);
			route.params = {std::move(limit), PagingParam("offset", "BIGINT", "0", 0)};
			break;
		}
		case QuackapiTableOperation::GET:
			route.name = table + "_get";
			route.handler_sql = SelectByKey(*con.context, shape, *api);
			break;
		case QuackapiTableOperation::CREATE:
			route.name = table + "_create";
			route.method = "POST";
			route.pattern = base_path;
			route.status = 201;
			route.empty_status = 0;
			route.params.clear();
			break;
		case QuackapiTableOperation::REPLACE:
			route.name = table + "_replace";
			route.method = "PUT";
			break;
		case QuackapiTableOperation::UPDATE:
			route.name = table + "_update";
			route.method = "PATCH";
			break;
		case QuackapiTableOperation::REMOVE:
			route.name = table + "_delete";
			route.method = "DELETE";
			route.status = 204;
			break;
		}
		if (route.handler_sql.empty()) {
			unordered_map<string, string> parameter_columns;
			route.handler_sql = ExampleWriteSql(*con.context, *api, shape, parameter_columns);
		}
		// Before the registry changes, so that a table which cannot serve the API leaves no routes behind.
		auto prepared = con.Prepare(route.handler_sql);
		if (prepared->HasError()) {
			throw InvalidInputException("Invalid handler SQL for API table \"%s\": %s", table, prepared->GetError());
		}
		route.table_api = std::move(api);
		routes.push_back(std::move(route));
	}
	return routes;
}

QuackapiTablePlan QuackapiPlanTableRequest(Connection &con, const QuackapiRoute &route,
                                           const vector<std::pair<string, string>> &path_params,
                                           const QuackapiTableRequest &request) {
	auto &api = *route.table_api;
	auto &db = *con.context->db;
	QuackapiTablePlan plan;
	const bool is_read = !QuackapiTableRouteWrites(api);
	QuackapiTablePolicy policy;
	if (!is_read && !QuackapiGetTableWritePolicy(db, api.table, WriteEvent(api.operation), request.authenticated,
	                                             QuackapiGetTenant(*con.context), policy)) {
		return PolicyDenied(request.authenticated);
	}
	plan.sql = route.handler_sql;
	bool needs_columns = !is_read;
	for (auto &entry : request.query) {
		needs_columns = needs_columns || (api.operation == QuackapiTableOperation::LIST && entry.first != "limit" &&
		                                  entry.first != "offset");
	}
	bool rewrite = is_read;
	if (needs_columns) {
		if (TakesBody(api.operation) && !db.ExtensionIsLoaded("json")) {
			auto load = con.Query("LOAD json");
			if (load->HasError()) {
				throw InvalidInputException("Writing to a table API requires the json extension: %s", load->GetError());
			}
		}
		vector<QuackapiValidationIssue> issues;
		con.context->RunFunctionInTransaction([&]() {
			auto &context = *con.context;
			auto shape = QuackapiReadTable(context, api.table, api.key);
			if (is_read) {
				PlanList(context, api, shape, request, plan, issues);
				return;
			}
			Assignments assignments;
			if (TakesBody(api.operation)) {
				QuackapiTableParameters parameters(api.key);
				assignments = ReadBody(context, api, shape, path_params, request, parameters, issues);
				AddParameters(plan, parameters);
				if (assignments.empty() && api.operation != QuackapiTableOperation::CREATE) {
					// Nothing to change: answer with the row as it is.
					plan.sql = SelectByKey(context, shape, api);
					rewrite = true;
					return;
				}
			}
			plan.sql = WriteSql(context, api, shape, policy, assignments, request.claims);
			if (shape.is_referenced &&
			    (api.operation == QuackapiTableOperation::REPLACE || api.operation == QuackapiTableOperation::UPDATE)) {
				plan.read_back_sql = SelectByKey(context, shape, api);
			}
		});
		if (!issues.empty()) {
			plan.status = 422;
			plan.error_body = QuackapiValidationErrorsJson(issues);
			plan.issues = std::move(issues);
			return plan;
		}
	}
	if (rewrite || !plan.read_back_sql.empty()) {
		bool deny = false;
		string policy_error;
		auto &read_sql = rewrite ? plan.sql : plan.read_back_sql;
		read_sql = RewriteHandlerWithPolicies(db, read_sql, request.authenticated, deny, policy_error,
		                                      QuackapiGetTenant(*con.context));
		if (deny || !policy_error.empty()) {
			return PolicyDenied(request.authenticated);
		}
	}
	return plan;
}

unique_ptr<QueryResult> QuackapiRunWithParameters(Connection &con, const string &sql,
                                                  const identifier_map_t<BoundParameterData> &values,
                                                  const unordered_map<string, string> &claims) {
	auto statements = con.ExtractStatements(sql);
	identifier_map_t<BoundParameterData> arguments;
	for (auto &entry : statements[0]->named_param_map) {
		auto &name = entry.first.GetIdentifierName();
		auto value = values.find(entry.first);
		if (value != values.end()) {
			arguments.emplace(entry.first, value->second);
		} else if (StringUtil::StartsWith(StringUtil::Lower(name), CLAIMS_PREFIX)) {
			auto claim = claims.find(name.substr(string(CLAIMS_PREFIX).size()));
			arguments.emplace(entry.first, BoundParameterData(claim == claims.end() ? Value() : Value(claim->second)));
		}
	}
	QueryParameters parameters;
	parameters.statement_args = arguments;
	return con.context->Query(std::move(statements[0]), parameters);
}

unique_ptr<QueryResult> QuackapiRunTableWrite(Connection &con, const string &sql, const string &read_back_sql,
                                              const identifier_map_t<BoundParameterData> &values,
                                              const unordered_map<string, string> &claims) {
	auto written = QuackapiRunWithParameters(con, sql, values, claims);
	if (written->HasError() || read_back_sql.empty()) {
		return written;
	}
	auto chunk = written->Fetch();
	const bool found = chunk && chunk->size() > 0 && chunk->GetValue(0, 0).GetValue<int64_t>() > 0;
	auto row = QuackapiRunWithParameters(con, read_back_sql, values, claims);
	// Counting also finishes the read, so nothing of it is left to run after COMMIT.
	if (!row->HasError() && found && row->RowCount() == 0) {
		return make_uniq<QueryResult>(ErrorData(ExceptionType::PERMISSION, POLICY_DENIED));
	}
	return row;
}

bool QuackapiTableError(QueryResult &result, int &status, string &body) {
	auto error = QuackapiWithoutSql(result.GetError());
	if (StringUtil::Contains(error, POLICY_DENIED)) {
		status = 403;
		body = Detail(POLICY_DENIED);
		return true;
	}
	if (result.GetErrorType() != ExceptionType::CONSTRAINT) {
		return false;
	}
	// The same answer as for a route that writes the row itself.
	QuackapiErrorAnswer answer;
	if (QuackapiAnswerForError(result.GetErrorObject(), answer)) {
		status = answer.status;
		body = std::move(answer.body);
	} else {
		status = 409;
		body = Detail(result.GetErrorObject().RawMessage());
	}
	return true;
}

QuackapiTableDescription QuackapiDescribeTableRoute(Connection &con, const QuackapiTableApi &api) {
	QuackapiTableShape shape;
	con.context->RunFunctionInTransaction([&]() { shape = QuackapiReadTable(*con.context, api.table, api.key); });
	QuackapiTableDescription description;
	auto key = shape.FindKey(api.key);
	for (auto &column : shape.columns) {
		QuackapiTableField field;
		field.name = column.name;
		field.type = column.type;
		field.nullable = !column.not_null && &column != key;
		description.columns.push_back(field);
		if (TakesBody(api.operation) && !column.generated) {
			const bool path_has_key = &column == key && api.operation != QuackapiTableOperation::CREATE;
			field.required = !field.nullable && !column.has_default && !path_has_key &&
			                 api.operation != QuackapiTableOperation::UPDATE;
			if (path_has_key) {
				field.description = "Optional; must match the path";
			}
			description.body.push_back(field);
		}
		if (api.operation != QuackapiTableOperation::LIST) {
			continue;
		}
		for (auto &filter : QuackapiFilters()) {
			if (!QuackapiAllowsFilter(column.type, filter.op)) {
				continue;
			}
			QuackapiTableField parameter;
			parameter.name = column.name;
			if (filter.op != QuackapiFilterOperator::EQ || IsPagingName(column.name)) {
				parameter.name += "__" + string(filter.suffix);
			}
			parameter.type = filter.op == QuackapiFilterOperator::ISNULL ? LogicalType::BOOLEAN
			                 : filter.op == QuackapiFilterOperator::IN   ? LogicalType::VARCHAR
			                                                             : column.type;
			parameter.description = "Rows with " + column.name + " " + filter.description;
			description.query.push_back(std::move(parameter));
		}
	}
	if (api.operation == QuackapiTableOperation::LIST) {
		QuackapiTableField sort;
		sort.name = "sort";
		sort.type = LogicalType::VARCHAR;
		sort.description = "Comma-separated columns; - before a name sorts it descending";
		description.query.push_back(std::move(sort));
		if (CanPageByKey(shape, key)) {
			QuackapiTableField after;
			after.name = "after";
			after.type = key->type;
			after.description = "Rows after the one with this " + key->name + ", to page without offset";
			description.query.push_back(std::move(after));
		}
	}
	return description;
}

} // namespace duckdb
