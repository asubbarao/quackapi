#include "quackapi_returns.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/prepared_statement.hpp"

#include "quackapi_answer.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_param.hpp"
#include "quackapi_script.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

bool TypeKnown(const LogicalType &type) {
	return type.id() != LogicalTypeId::UNKNOWN && type.id() != LogicalTypeId::ANY &&
	       type.id() != LogicalTypeId::SQLNULL && type.id() != LogicalTypeId::INVALID;
}

string Names(const vector<string> &names) {
	return names.empty() ? "none" : StringUtil::Join(names, ", ");
}

} // namespace

string QuackapiParseReturns(string &rest, vector<QuackapiReturnColumn> &returns) {
	const string expected = "RETURNS expects the columns of the answer, such as RETURNS (id INTEGER, name VARCHAR)";
	QuackapiConsumeKeyword(rest, "TABLE");
	string list;
	if (!returns.empty()) {
		return "RETURNS specified more than once";
	}
	if (!QuackapiConsumeParens(rest, list) || list.empty()) {
		return expected;
	}
	while (true) {
		QuackapiReturnColumn column;
		if (!QuackapiConsumeIdentifier(list, column.name)) {
			return expected;
		}
		column.type_name = QuackapiTakeParamType(list);
		if (column.type_name.empty()) {
			return "RETURNS: column " + column.name + " needs a type";
		}
		if (QuackapiConsumeKeyword(list, "NOT")) {
			if (!QuackapiConsumeKeyword(list, "NULL")) {
				return "RETURNS: expected NOT NULL after the type of column " + column.name;
			}
			column.not_null = true;
		}
		for (auto &other : returns) {
			if (StringUtil::CIEquals(other.name, column.name)) {
				return "RETURNS names column " + column.name + " twice";
			}
		}
		if (QuackapiControlColumns::IsControl(column.name)) {
			return "RETURNS: " + column.name + " shapes the answer and is not part of it, so leave it out";
		}
		returns.push_back(std::move(column));
		if (list.empty()) {
			return string();
		}
		if (list[0] != ',') {
			return expected;
		}
		list = QuackapiTrim(list.substr(1));
	}
}

void QuackapiResolveReturns(ClientContext &context, vector<QuackapiReturnColumn> &returns) {
	for (auto &column : returns) {
		try {
			column.type = TransformStringToLogicalType(column.type_name, context);
		} catch (std::exception &ex) {
			throw InvalidInputException("RETURNS: unknown type \"%s\" of column %s: %s", column.type_name, column.name,
			                            ErrorData(ex).RawMessage());
		}
	}
}

QuackapiAnswerColumns QuackapiDescribeAnswer(Connection &con, const QuackapiRoute &route, PreparedStatement &prepared) {
	QuackapiAnswerColumns columns {QuackapiNames(prepared.GetNames()), prepared.GetTypes()};
	if (columns.names.size() != 1 || columns.names[0] != "unknown") {
		return columns;
	}
	// DuckDB cannot type the columns while a parameter has no type, so give it a NULL of the type it will have.
	const auto expected_types = prepared.GetExpectedParameterTypes();
	auto params = route.params;
	if (!route.body_blob && !route.body_type.empty()) {
		params = QuackapiDeclaredParams(con, route);
	}
	auto typed = con.Prepare(QuackapiReplaceParameters(route.handler_sql, [&](const string &name) {
		LogicalType type = LogicalType::VARCHAR;
		auto expected = expected_types.find(name);
		if (expected != expected_types.end() && TypeKnown(expected->second)) {
			type = expected->second;
		}
		for (auto &param : params) {
			if (StringUtil::CIEquals(param.name, name)) {
				type = QuackapiParamType(&param, type);
			}
		}
		if (route.body_blob && StringUtil::CIEquals(name, "body")) {
			type = LogicalType::BLOB;
		}
		return "CAST(NULL AS " + type.ToString() + ")";
	}));
	if (!typed->HasError()) {
		columns.names = QuackapiNames(typed->GetNames());
		columns.types = typed->GetTypes();
	}
	return columns;
}

void QuackapiCheckReturns(QuackapiRoute &route, const QuackapiAnswerColumns &columns) {
	if (route.returns.empty()) {
		return;
	}
	// Names first, for a message of their own.
	vector<string> declared;
	for (auto &column : route.returns) {
		declared.push_back(column.name);
		column.open = true;
	}
	const QuackapiControlColumns control(columns.names);
	auto &answered = control.DataColumns();
	if (!QuackapiAnswersReturns(route.returns, columns)) {
		vector<string> names;
		for (auto index : answered) {
			names.push_back(columns.names[index]);
		}
		throw InvalidInputException("Route \"%s\" declares RETURNS (%s), but its handler answers: %s", route.name,
		                            Names(declared), Names(names));
	}
	for (idx_t i = 0; i < answered.size(); i++) {
		auto &column = route.returns[i];
		auto &type = columns.types[answered[i]];
		column.open = !TypeKnown(type);
		if (!column.open && type != column.type) {
			throw InvalidInputException(
			    "Route \"%s\" declares column %s as %s, but its handler answers %s. Change one of them, or cast the "
			    "column: %s::%s",
			    route.name, column.name, column.type.ToString(), type.ToString(), column.name, column.type.ToString());
		}
	}
}

bool QuackapiAnswersReturns(const vector<QuackapiReturnColumn> &returns, const QuackapiAnswerColumns &columns) {
	const QuackapiControlColumns control(columns.names);
	auto &answered = control.DataColumns();
	if (answered.size() != returns.size()) {
		return false;
	}
	for (idx_t i = 0; i < returns.size(); i++) {
		auto &type = columns.types[answered[i]];
		if (!StringUtil::CIEquals(returns[i].name, columns.names[answered[i]]) ||
		    (!returns[i].open && TypeKnown(type) && type != returns[i].type)) {
			return false;
		}
	}
	return true;
}

void QuackapiCheckNotNull(const vector<QuackapiReturnColumn> &returns, const vector<idx_t> &columns, DataChunk &chunk) {
	for (idx_t i = 0; i < returns.size(); i++) {
		if (!returns[i].not_null) {
			continue;
		}
		UnifiedVectorFormat format;
		chunk.data[columns[i]].ToUnifiedFormat(format);
		if (format.validity.CannotHaveNull()) {
			continue;
		}
		for (idx_t row = 0; row < chunk.size(); row++) {
			if (!format.validity.RowIsValid(format.sel->get_index(row))) {
				throw InvalidInputException("The answer has a NULL in column %s, which RETURNS declares NOT NULL",
				                            returns[i].name);
			}
		}
	}
}

} // namespace duckdb
