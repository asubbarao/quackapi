#include "quackapi_error_handler.hpp"

#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/prepared_statement.hpp"

#include "quackapi_answer.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_policy.hpp"
#include "quackapi_query_log.hpp"
#include "quackapi_row_writer.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "yyjson.hpp"

#include <cstdio>

namespace duckdb {

namespace {

using namespace duckdb_yyjson; // NOLINT

//! The value of one of the parameters a handler may use. False for any other name.
bool RequestValue(const QuackapiFailedRequest &request, const string &name, Value &value) {
	auto lower = StringUtil::Lower(name);
	if (lower == "status") {
		value = Value::INTEGER(request.status);
	} else if (lower == "detail") {
		value = Value(request.detail);
	} else if (lower == "method") {
		value = Value(request.method);
	} else if (lower == "path") {
		value = Value(request.path);
	} else if (lower == "route") {
		value = request.route.empty() ? Value(LogicalType::VARCHAR) : Value(request.route);
	} else if (lower == "request_id") {
		value = Value(request.request_id);
	} else if (lower == "accept") {
		value = Value(request.accept);
	} else {
		return false;
	}
	return true;
}

//! The handler's rows as an answer. False when there are none.
bool ReadPage(QueryResult &result, int64_t max_response_bytes, QuackapiErrorPage &page) {
	const auto names = QuackapiNames(result.GetNames());
	QuackapiControlColumns control(names);
	auto &columns = control.DataColumns();
	const auto only = columns.size() == 1 ? StringUtil::Lower(names[columns[0]]) : string();
	const bool text = only == "html" || only == "text";
	QuackapiRowWriter writer(text ? QuackapiRowFormat::TEXT : QuackapiRowFormat::JSON_OBJECT, names, result.GetTypes(),
	                         columns);
	page.body.clear();
	bool any = false;
	while (true) {
		auto chunk = result.Fetch();
		if (result.HasError()) {
			result.GetErrorObject().Throw();
		}
		if (!chunk || chunk->size() == 0) {
			break;
		}
		writer.SetChunk(*chunk);
		for (idx_t row = 0; row < chunk->size(); row++) {
			if (any && !text) {
				throw InvalidInputException("it returned more than one row");
			}
			any = true;
			control.Read(*chunk, row);
			if (!columns.empty()) {
				writer.AppendRow(row, page.body);
			}
			if (page.body.size() > static_cast<idx_t>(max_response_bytes)) {
				throw InvalidInputException("its answer exceeds max_response_bytes");
			}
		}
	}
	page.status = control.Status(page.status);
	page.headers = control.Headers();
	page.content_type = only == "html"   ? "text/html; charset=utf-8"
	                    : only == "text" ? "text/plain; charset=utf-8"
	                                     : "application/json";
	return any;
}

struct ErrorHandlerStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_error_handler";

	bool drop = false;
	bool or_replace = false;
	QuackapiErrorHandler handler;

	string ToString() const {
		return (drop ? "DROP" : "CREATE") + string(" ERROR HANDLER FOR ") + handler.name;
	}
	string Apply(ClientContext &context);
};

//! FOR 404 | 4XX | 5XX | ANY
string ParseFor(string &rest, string &name) {
	if (QuackapiConsumeKeyword(rest, "FOR")) {
		name = StringUtil::Upper(QuackapiConsumeToken(rest));
		// DuckDB's tokenizer reads 4XX as a number and a name.
		if ((name == "4" || name == "5") && QuackapiConsumeKeyword(rest, "XX")) {
			name += "XX";
		}
		const bool number = name.size() == 3 && (name[0] == '4' || name[0] == '5') &&
		                    StringUtil::CharacterIsDigit(name[1]) && StringUtil::CharacterIsDigit(name[2]);
		if (number || name == "4XX" || name == "5XX" || name == "ANY") {
			return "";
		}
	}
	return "ERROR HANDLER expects FOR <status from 400 to 599>, FOR 4XX, FOR 5XX or FOR ANY";
}

//! Grammar:
//!   CREATE [OR REPLACE] ERROR HANDLER FOR <status> | 4XX | 5XX | ANY AS SELECT ...;
//!   DROP ERROR HANDLER FOR <status> | 4XX | 5XX | ANY;
ParserExtensionParseResult ErrorHandlerParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	ErrorHandlerStatement statement;
	auto &handler = statement.handler;
	statement.drop = QuackapiConsumePrefix(rest, "DROP ERROR HANDLER");
	if (!statement.drop && !QuackapiConsumeCreate(rest, "ERROR HANDLER", statement.or_replace)) {
		return ParserExtensionParseResult();
	}
	auto error = ParseFor(rest, handler.name);
	if (error.empty() && statement.drop && !rest.empty()) {
		error = "Unexpected tokens after DROP ERROR HANDLER FOR " + handler.name;
	}
	if (error.empty() && !statement.drop) {
		if (!QuackapiConsumeKeyword(rest, "AS") || rest.empty()) {
			error = "Expected AS <select> after ERROR HANDLER FOR " + handler.name;
		}
		handler.handler_sql = rest;
	}
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	return QuackapiStatement<ErrorHandlerStatement>::Parsed(std::move(statement));
}

string ErrorHandlerStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (drop) {
		if (!state.Drop<QuackapiErrorHandler>(handler.name)) {
			throw InvalidInputException("There is no error handler for %s", handler.name);
		}
		return "Dropped error handler for " + handler.name;
	}
	QuackapiCheckConnection check(*context.db);
	auto prepared = (*check).Prepare(handler.handler_sql);
	if (prepared->HasError()) {
		throw InvalidInputException("Invalid SQL for the %s error handler: %s", handler.name, prepared->GetError());
	}
	if (prepared->GetStatementType() != StatementType::SELECT_STATEMENT) {
		throw InvalidInputException("An error handler is one SELECT");
	}
	for (auto &parameter : prepared->GetNamedParameterMap()) {
		Value ignored;
		if (!RequestValue(QuackapiFailedRequest(), parameter.first.GetIdentifierName(), ignored)) {
			throw InvalidInputException("An error handler knows $status, $detail, $method, $path, $route, $request_id "
			                            "and $accept, not $%s",
			                            parameter.first.GetIdentifierName());
		}
	}
	state.Add(handler, or_replace);
	return "Error handler for " + handler.name;
}

} // namespace

bool QuackapiHandleError(DatabaseInstance &db, const QuackapiFailedRequest &request, int64_t timeout_ms,
                         int64_t max_response_bytes, const string &tenant, QuackapiErrorPage &page) {
	QuackapiErrorHandler handler;
	if (!QuackapiState::Get(db).FindErrorHandler(request.status, handler)) {
		return false;
	}
	try {
		bool denied = false;
		string policy_error;
		// Whoever failed to get an answer has not proven who they are.
		const auto sql = RewriteHandlerWithPolicies(db, handler.handler_sql, false, denied, policy_error, tenant);
		if (denied || !policy_error.empty()) {
			throw InvalidInputException("a row access or masking policy denies what it reads");
		}
		Connection con(db);
		con.context->registered_state->GetOrCreate<QuackapiHttpRequestState>("quackapi.http_request");
		QuackapiEnterTenant(con, tenant);
		QuackapiQueryDeadline deadline(con, std::max<int64_t>(1, timeout_ms));
		auto prepared = con.Prepare(sql);
		if (prepared->HasError()) {
			prepared->GetErrorObject().Throw();
		}
		identifier_map_t<BoundParameterData> values;
		for (auto &parameter : prepared->GetNamedParameterMap()) {
			Value value;
			RequestValue(request, parameter.first.GetIdentifierName(), value);
			values.emplace(parameter.first, BoundParameterData(value));
		}
		auto result = prepared->Execute(values);
		if (result->HasError()) {
			result->GetErrorObject().Throw();
		}
		page.status = request.status;
		return ReadPage(*result, max_response_bytes, page);
	} catch (std::exception &ex) {
		fprintf(stderr, "quackapi: the error handler for %s failed: %s\n", handler.name.c_str(),
		        ErrorData(ex).RawMessage().c_str());
		return false;
	}
}

string QuackapiErrorDetail(const string &body) {
	string result = body;
	auto doc = yyjson_read(body.data(), body.size(), 0);
	auto detail = yyjson_obj_get(yyjson_doc_get_root(doc), "detail");
	if (yyjson_is_str(detail)) {
		result = string(yyjson_get_str(detail), yyjson_get_len(detail));
	} else if (detail) {
		size_t length = 0;
		auto text = yyjson_val_write(detail, 0, &length);
		if (text) {
			result = string(text, length);
			free(text);
		}
	}
	yyjson_doc_free(doc);
	return result;
}

ParserExtension ErrorHandlerDdlParserExtension() {
	return QuackapiStatement<ErrorHandlerStatement>::Extension<ErrorHandlerParse>();
}

void RegisterQuackapiErrorHandlerFunctions(ExtensionLoader &loader) {
	QuackapiRegister(loader, QuackapiListing<QuackapiErrorHandler>::Function(
	                             "quackapi_error_handlers", {},
	                             {{"status", LogicalType::VARCHAR}, {"handler", LogicalType::VARCHAR}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             return QuackapiState::Get(*context.db).Snapshot<QuackapiErrorHandler>();
	                             },
	                             [](const QuackapiErrorHandler &handler) -> vector<Value> {
		                             return {Value(handler.name), Value(handler.handler_sql)};
	                             }));
}

} // namespace duckdb
