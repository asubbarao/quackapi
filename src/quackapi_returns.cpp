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

vector<string> DataNames(const vector<string> &names) {
	vector<string> result;
	for (auto &name : names) {
		if (!QuackapiControlColumns::IsControl(name)) {
			result.push_back(name);
		}
	}
	return result;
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
	if (!QuackapiAnswersReturns(route.returns, columns)) {
		throw InvalidInputException("Route \"%s\" declares RETURNS (%s), but its handler answers: %s", route.name,
		                            Names(declared), Names(DataNames(columns.names)));
	}
	idx_t next = 0;
	for (idx_t i = 0; i < columns.names.size(); i++) {
		if (QuackapiControlColumns::IsControl(columns.names[i])) {
			continue;
		}
		auto &column = route.returns[next++];
		column.open = !TypeKnown(columns.types[i]);
		if (!column.open && columns.types[i] != column.type) {
			throw InvalidInputException(
			    "Route \"%s\" declares column %s as %s, but its handler answers %s. Change one of them, or cast the "
			    "column: %s::%s",
			    route.name, column.name, column.type.ToString(), columns.types[i].ToString(), column.name,
			    column.type.ToString());
		}
	}
}

bool QuackapiAnswersReturns(const vector<QuackapiReturnColumn> &returns, const QuackapiAnswerColumns &columns) {
	idx_t next = 0;
	for (idx_t i = 0; i < columns.names.size(); i++) {
		if (QuackapiControlColumns::IsControl(columns.names[i])) {
			continue;
		}
		if (next >= returns.size() || !StringUtil::CIEquals(returns[next].name, columns.names[i]) ||
		    (!returns[next].open && TypeKnown(columns.types[i]) && columns.types[i] != returns[next].type)) {
			return false;
		}
		next++;
	}
	return next == returns.size();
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
