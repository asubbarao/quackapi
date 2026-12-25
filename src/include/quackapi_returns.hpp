#pragma once

#include "quackapi_state.hpp"

namespace duckdb {

class ClientContext;
class Connection;
class DataChunk;
class PreparedStatement;

//! The columns of an answer, control columns included.
struct QuackapiAnswerColumns {
	vector<string> names;
	vector<LogicalType> types;
};

//! `[TABLE] (<column> <type> [NOT NULL], ...)` after RETURNS. Returns an error, or an empty string.
string QuackapiParseReturns(string &rest, vector<QuackapiReturnColumn> &returns);
//! Looks up each column's type.
void QuackapiResolveReturns(ClientContext &context, vector<QuackapiReturnColumn> &returns);
//! The columns of a handler of one statement. A column whose type only a request can tell is UNKNOWN.
QuackapiAnswerColumns QuackapiDescribeAnswer(Connection &con, const QuackapiRoute &route, PreparedStatement &prepared);
//! Throws unless the handler answers what the route's RETURNS declares. Notes the columns whose type it cannot check.
void QuackapiCheckReturns(QuackapiRoute &route, const QuackapiAnswerColumns &columns);
//! False when a request's answer has other columns or types than declared, as after a change to a table.
bool QuackapiAnswersReturns(const vector<QuackapiReturnColumn> &returns, const QuackapiAnswerColumns &columns);
//! Throws when one of these rows has no value in a column that RETURNS declares NOT NULL. `columns` are the places of
//! the declared columns in the chunk.
void QuackapiCheckNotNull(const vector<QuackapiReturnColumn> &returns, const vector<idx_t> &columns, DataChunk &chunk);

} // namespace duckdb
