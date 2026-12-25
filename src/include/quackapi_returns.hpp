#pragma once

#include "quackapi_state.hpp"

namespace duckdb {

class ClientContext;
class Connection;
class PreparedStatement;

//! The columns of an answer, control columns included.
struct QuackapiAnswerColumns {
	vector<string> names;
	vector<LogicalType> types;
};

//! `[TABLE] (<column> <type>, ...)` after RETURNS. Returns an error, or an empty string.
string QuackapiParseReturns(string &rest, vector<QuackapiReturnColumn> &returns);
//! Looks up each column's type.
void QuackapiResolveReturns(ClientContext &context, vector<QuackapiReturnColumn> &returns);
//! The columns of a handler of one statement. A column whose type only a request can tell is UNKNOWN.
QuackapiAnswerColumns QuackapiDescribeAnswer(Connection &con, const QuackapiRoute &route, PreparedStatement &prepared);
//! Throws unless the handler answers what the route's RETURNS declares. Notes the columns whose type it cannot check.
void QuackapiCheckReturns(QuackapiRoute &route, const QuackapiAnswerColumns &columns);
//! False when a request's answer has other columns or types than declared, as after a change to a table.
bool QuackapiAnswersReturns(const vector<QuackapiReturnColumn> &returns, const QuackapiAnswerColumns &columns);

} // namespace duckdb
