#include "quackapi_middleware.hpp"
#include "quackapi_answer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_policy.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

bool IsMiddlewareName(const string &name) {
	if (name.empty() || name.size() > 128) {
		return false;
	}
	for (auto c : name) {
		bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
		bool digit = c >= '0' && c <= '9';
		if (!alpha && !digit && c != '_' && c != '-') {
			return false;
		}
	}
	return true;
}

//! CREATE [OR REPLACE] MIDDLEWARE / DROP MIDDLEWARE.
struct MiddlewareStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_middleware";

	bool drop = false;
	bool or_replace = false;
	QuackapiMiddleware middleware;

	string ToString() const {
		return (drop ? "DROP MIDDLEWARE " : "CREATE MIDDLEWARE ") + middleware.name;
	}
	string Apply(ClientContext &context);
};

//! Grammar:
//!   CREATE [OR REPLACE] MIDDLEWARE <name> BEFORE | AFTER [ALL] [GROUP <name>] AS <sql>
//!   DROP MIDDLEWARE <name>
ParserExtensionParseResult MiddlewareDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	MiddlewareStatement statement;
	auto &middleware = statement.middleware;
	if (QuackapiConsumePrefix(rest, "DROP MIDDLEWARE")) {
		auto error = QuackapiConsumeLastName(rest, "DROP MIDDLEWARE", middleware.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		statement.drop = true;
		return QuackapiStatement<MiddlewareStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiConsumeCreate(rest, "MIDDLEWARE", statement.or_replace)) {
		// Not ours; leave normal DuckDB parsing/error reporting intact.
		return ParserExtensionParseResult();
	}

	auto error = QuackapiConsumeName(rest, "CREATE MIDDLEWARE", middleware.name);
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	if (!IsMiddlewareName(middleware.name)) {
		return ParserExtensionParseResult("Middleware name must use [A-Za-z0-9_-] and be at most 128 bytes");
	}
	if (QuackapiConsumeKeyword(rest, "BEFORE")) {
		middleware.phase = QuackapiMiddlewarePhase::BEFORE;
	} else if (QuackapiConsumeKeyword(rest, "AFTER")) {
		middleware.phase =
		    QuackapiConsumeKeyword(rest, "ALL") ? QuackapiMiddlewarePhase::AFTER_ALL : QuackapiMiddlewarePhase::AFTER;
	} else {
		return ParserExtensionParseResult("MIDDLEWARE phase must be BEFORE or AFTER");
	}
	if (QuackapiConsumeKeyword(rest, "GROUP")) {
		error = QuackapiConsumeName(rest, "GROUP", middleware.group_name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
	}
	if (!QuackapiConsumeKeyword(rest, "AS")) {
		return ParserExtensionParseResult("CREATE MIDDLEWARE <name> BEFORE | AFTER [ALL] [GROUP <name>] AS <sql>");
	}
	if (rest.empty()) {
		return ParserExtensionParseResult("MIDDLEWARE AS requires SQL");
	}
	if (rest.size() > QUACKAPI_MIDDLEWARE_MAX_SQL_BYTES) {
		return ParserExtensionParseResult("MIDDLEWARE SQL exceeds the 16 KiB definition limit");
	}
	middleware.handler_sql = rest;
	return QuackapiStatement<MiddlewareStatement>::Parsed(std::move(statement));
}

bool IsClaimsParameter(const string &name, string &claim_key) {
	auto lower = StringUtil::Lower(name);
	if (!StringUtil::StartsWith(lower, "claims_") || name.size() == 7) {
		return false;
	}
	claim_key = name.substr(7);
	return true;
}

bool IsValidHttpStatus(int32_t status) {
	return status >= 200 && status <= 599;
}

bool IsForbiddenResponseHeader(const string &name) {
	auto lower = StringUtil::Lower(name);
	return lower == "connection" || lower == "content-length" || lower == "keep-alive" ||
	       lower == "proxy-authenticate" || lower == "proxy-authorization" || lower == "te" || lower == "trailer" ||
	       lower == "transfer-encoding" || lower == "upgrade";
}

//! The client is not told why, so stderr has to say it.
void SetMiddlewareFailure(QuackapiMiddlewareContext &context, const string &name, const string &reason,
                          int32_t status = 500) {
	fprintf(stderr, "quackapi: middleware \"%s\" failed: %s\n", name.c_str(), reason.c_str());
	context.status = status;
	context.response_body =
	    status == 408 ? "{\"detail\":\"Request timed out\"}" : "{\"detail\":\"Middleware execution failed\"}";
	context.middleware_failed = true;
}

//! False when these are not the columns of a middleware.
bool GetMiddlewareResultColumns(const vector<Identifier> &names, const vector<LogicalType> &types, idx_t &allow_col,
                                idx_t &status_col, idx_t &body_col, idx_t &header_name_col, idx_t &header_value_col) {
	auto invalid = names.size();
	allow_col = status_col = body_col = header_name_col = header_value_col = invalid;
	for (idx_t col = 0; col < names.size(); col++) {
		auto lower = StringUtil::Lower(names[col].GetIdentifierName());
		idx_t *slot = nullptr;
		if (lower == "allow") {
			slot = &allow_col;
		} else if (lower == "status") {
			slot = &status_col;
		} else if (lower == "body") {
			slot = &body_col;
		} else if (lower == "header_name") {
			slot = &header_name_col;
		} else if (lower == "header_value") {
			slot = &header_value_col;
		}
		if (slot) {
			if (*slot != invalid) {
				return false; // duplicate control column, even with casing variation
			}
			*slot = col;
		}
	}
	if (allow_col == invalid || allow_col >= types.size() || types[allow_col].id() != LogicalTypeId::BOOLEAN) {
		return false;
	}
	if ((status_col != invalid && (status_col >= types.size() || types[status_col].id() != LogicalTypeId::INTEGER)) ||
	    (body_col != invalid && (body_col >= types.size() || types[body_col].id() != LogicalTypeId::VARCHAR)) ||
	    (header_name_col != invalid &&
	     (header_name_col >= types.size() || types[header_name_col].id() != LogicalTypeId::VARCHAR)) ||
	    (header_value_col != invalid &&
	     (header_value_col >= types.size() || types[header_value_col].id() != LogicalTypeId::VARCHAR))) {
		return false;
	}
	return (header_name_col == invalid) == (header_value_col == invalid);
}

//! The type of the request value a middleware reads as $name. INVALID when there is no such value.
LogicalType RequestValueType(const string &name) {
	string claim_key;
	static const case_insensitive_set_t TEXT = {"request_id",   "method",     "path",         "route",
	                                            "group",        "client_ip",  "auth_subject", "path_json",
	                                            "headers_json", "query_json", "body"};
	if (IsClaimsParameter(name, claim_key) || TEXT.find(name) != TEXT.end()) {
		return LogicalType::VARCHAR;
	}
	if (StringUtil::CIEquals(name, "status")) {
		return LogicalType::INTEGER;
	}
	return StringUtil::CIEquals(name, "elapsed_ms") ? LogicalType::BIGINT : LogicalType::INVALID;
}

string MiddlewareStatement::Apply(ClientContext &context) {
	auto &registry = QuackapiMiddlewareRegistry::Get(*context.db);
	if (drop) {
		if (!registry.Drop(middleware.name)) {
			throw InvalidInputException("Middleware \"%s\" does not exist", middleware.name);
		}
		return StringUtil::Format("Dropped middleware %s", middleware.name);
	}
	if (!middleware.group_name.empty()) {
		// The name as the group has it. A middleware on a misspelled group would never run.
		QuackapiGroup group;
		if (!QuackapiState::Get(*context.db).GetGroup(middleware.group_name, group)) {
			throw InvalidInputException("Group \"%s\" does not exist", middleware.group_name);
		}
		middleware.group_name = group.name;
	}
	QuackapiCheckConnection check(*context.db);
	auto &con = *check;
	auto problem = QuackapiMiddlewareProblem(con, middleware.handler_sql);
	if (!problem.empty()) {
		throw InvalidInputException("Invalid handler SQL for middleware \"%s\": %s", middleware.name, problem);
	}
	registry.Add(middleware, or_replace);
	return StringUtil::Format("Middleware %s: %s%s", middleware.name, QuackapiMiddlewarePhaseName(middleware.phase),
	                          middleware.group_name.empty() ? "" : " GROUP " + middleware.group_name);
}

} // namespace

string QuackapiMiddlewareProblem(Connection &con, const string &handler_sql) {
	auto prepared = con.Prepare(handler_sql);
	if (prepared->HasError()) {
		return prepared->GetError();
	}
	// With the types of the values that a request brings, which decide the types of the answer.
	string unknown;
	auto typed = QuackapiReplaceParameters(handler_sql, [&](const string &name) {
		auto type = RequestValueType(name);
		if (type.id() == LogicalTypeId::INVALID) {
			unknown = unknown.empty() ? name : unknown;
			return "$" + name;
		}
		return "CAST(NULL AS " + type.ToString() + ")";
	});
	if (!unknown.empty()) {
		return "it reads $" + unknown +
		       ", which no request brings. There are $method, $path, $route, $group, $client_ip, $request_id, "
		       "$auth_subject, $path_json, $headers_json, $query_json, $body, $status, $elapsed_ms and $claims_*";
	}
	prepared = con.Prepare(typed);
	if (prepared->HasError() || prepared->GetStatementProperties().return_type != StatementReturnType::QUERY_RESULT) {
		// SQL that needs a value where NULL cannot be, or that returns no rows, which lets the request pass.
		return string();
	}
	idx_t allow, status, body, header_name, header_value;
	if (GetMiddlewareResultColumns(prepared->GetNames(), prepared->GetTypes(), allow, status, body, header_name,
	                               header_value)) {
		return string();
	}
	if (StringUtil::Contains(StringUtil::Lower(handler_sql), "error(") ||
	    StringUtil::Contains(StringUtil::Lower(handler_sql), "error (")) {
		// SELECT quackapi_error(403, 'Closed') WHERE ... refuses the request or answers with no rows.
		return string();
	}
	return "it has to answer with a BOOLEAN column allow, and may add status INTEGER, body VARCHAR, or header_name and "
	       "header_value VARCHAR";
}

string QuackapiMiddlewarePhaseName(QuackapiMiddlewarePhase phase) {
	return phase == QuackapiMiddlewarePhase::BEFORE  ? "BEFORE"
	       : phase == QuackapiMiddlewarePhase::AFTER ? "AFTER"
	                                                 : "AFTER ALL";
}

QuackapiMiddlewareRegistry &QuackapiMiddlewareRegistry::Get(DatabaseInstance &db) {
	if (auto staging = QuackapiStaging::Current(db)) {
		return *staging->copy.middlewares;
	}
	auto state = db.GetObjectCache().GetOrCreate<QuackapiMiddlewareRegistry>(CACHE_KEY);
	if (!state) {
		throw InternalException("quackapi: failed to create middleware registry");
	}
	return *state;
}

void QuackapiMiddlewareRegistry::Add(const QuackapiMiddleware &middleware, bool or_replace) {
	std::lock_guard<std::mutex> lock(mutex);
	const bool exists = std::any_of(middlewares.begin(), middlewares.end(), [&](const QuackapiMiddleware &other) {
		return QuackapiSameName(other.name, middleware.name);
	});
	or_replace = QuackapiMayReplace(typeid(QuackapiMiddleware), middleware.name, exists, or_replace);
	for (auto it = middlewares.begin(); it != middlewares.end(); ++it) {
		if (QuackapiSameName(it->name, middleware.name)) {
			if (!or_replace) {
				throw InvalidInputException("Middleware \"%s\" already exists — use CREATE OR REPLACE MIDDLEWARE",
				                            middleware.name);
			}
			auto replacement = middleware;
			replacement.name = it->name;
			replacement.registration_order = it->registration_order;
			*it = std::move(replacement);
			return;
		}
	}
	if (middlewares.size() >= QUACKAPI_MIDDLEWARE_MAX_DEFINITIONS) {
		throw InvalidInputException("Middleware registry limit is %llu definitions",
		                            (unsigned long long)QUACKAPI_MIDDLEWARE_MAX_DEFINITIONS);
	}
	auto added = middleware;
	added.registration_order = next_registration_order++;
	middlewares.push_back(std::move(added));
}

bool QuackapiMiddlewareRegistry::Drop(const string &name) {
	std::lock_guard<std::mutex> lock(mutex);
	for (auto it = middlewares.begin(); it != middlewares.end(); ++it) {
		if (StringUtil::CIEquals(it->name, name)) {
			middlewares.erase(it);
			return true;
		}
	}
	return false;
}

static bool RunsIn(const QuackapiMiddleware &middleware, QuackapiMiddlewarePhase phase) {
	return middleware.phase == phase ||
	       (phase == QuackapiMiddlewarePhase::AFTER && middleware.phase == QuackapiMiddlewarePhase::AFTER_ALL);
}

bool QuackapiMiddlewareRegistry::Has(QuackapiMiddlewarePhase phase, const string &group_name) {
	const bool result = HasNow(phase, group_name);
	auto old = QuackapiRequestDefinitions::Old(*this);
	return old ? old->HasNow(phase, group_name) : result;
}

bool QuackapiMiddlewareRegistry::HasNow(QuackapiMiddlewarePhase phase, const string &group_name) {
	std::lock_guard<std::mutex> lock(mutex);
	return std::any_of(middlewares.begin(), middlewares.end(), [&](const QuackapiMiddleware &middleware) {
		return RunsIn(middleware, phase) &&
		       (middleware.group_name.empty() || StringUtil::CIEquals(middleware.group_name, group_name));
	});
}

vector<QuackapiMiddleware> QuackapiMiddlewareRegistry::Snapshot(QuackapiMiddlewarePhase phase,
                                                                const string &group_name) {
	auto result = SnapshotNow(phase, group_name);
	auto old = QuackapiRequestDefinitions::Old(*this);
	return old ? old->SnapshotNow(phase, group_name) : result;
}

void QuackapiMiddlewareRegistry::CopyDefinitions(QuackapiMiddlewareRegistry &from) {
	std::scoped_lock locks(mutex, from.mutex);
	middlewares = from.middlewares;
	next_registration_order = from.next_registration_order;
}

vector<QuackapiMiddleware> QuackapiMiddlewareRegistry::SnapshotNow(QuackapiMiddlewarePhase phase,
                                                                   const string &group_name) {
	std::lock_guard<std::mutex> lock(mutex);
	vector<QuackapiMiddleware> result;
	result.reserve(middlewares.size());
	auto append_scope = [&](bool global) {
		for (auto &middleware : middlewares) {
			if (RunsIn(middleware, phase) &&
			    (global ? middleware.group_name.empty() : StringUtil::CIEquals(middleware.group_name, group_name))) {
				result.push_back(middleware);
			}
		}
	};
	if (phase == QuackapiMiddlewarePhase::BEFORE) {
		append_scope(true);
		if (!group_name.empty()) {
			append_scope(false);
		}
	} else {
		if (!group_name.empty()) {
			append_scope(false);
		}
		append_scope(true);
	}
	return result;
}

vector<QuackapiMiddleware> QuackapiMiddlewareRegistry::SnapshotAll() {
	std::lock_guard<std::mutex> lock(mutex);
	return middlewares;
}

//! What the request gives a middleware for the parameter `name`. False when it gives nothing under that name.
static bool GetMiddlewareParameter(const string &name, const QuackapiMiddlewareContext &context,
                                   const unordered_map<string, string> &claims, Value &value) {
	auto lower = StringUtil::Lower(name);
	string claim_key;
	if (IsClaimsParameter(name, claim_key)) {
		auto claim = claims.find(claim_key);
		value = claim == claims.end() ? Value() : Value(claim->second);
	} else if (lower == "request_id") {
		value = Value(context.request_id);
	} else if (lower == "method") {
		value = Value(context.method);
	} else if (lower == "path") {
		value = Value(context.path);
	} else if (lower == "route") {
		value = QuackapiTextOrNull(context.route_name);
	} else if (lower == "group") {
		value = QuackapiTextOrNull(context.group_name);
	} else if (lower == "client_ip") {
		value = QuackapiTextOrNull(context.client_ip);
	} else if (lower == "auth_subject") {
		value = QuackapiTextOrNull(context.auth_subject);
	} else if (lower == "headers_json") {
		value = Value(context.headers_json);
	} else if (lower == "query_json") {
		value = Value(context.query_json);
	} else if (lower == "path_json") {
		value = Value(context.path_json);
	} else if (lower == "body") {
		value = context.body_blob ? Value::BLOB_RAW(context.request_body) : Value(context.request_body);
	} else if (lower == "status") {
		value = context.status == 0 ? Value() : Value::INTEGER(context.status);
	} else if (lower == "elapsed_ms") {
		value = Value::BIGINT(context.elapsed_ms);
	} else {
		return false;
	}
	return true;
}

//! What the rows of a middleware say about the request. No rows change nothing.
struct MiddlewareVerdict {
	bool blocked = false;
	int32_t status = 403;
	string body;
	bool own_body = false;
	vector<std::pair<string, string>> headers;
};

//! Reads the rows of a middleware. Returns what is wrong with them, or an empty string.
static string ReadMiddlewareVerdict(QueryResult &result, MiddlewareVerdict &verdict) {
	idx_t allow_col = 0, status_col = 0, body_col = 0, header_name_col = 0, header_value_col = 0;
	const auto column_count = result.GetNames().size();
	idx_t row_count = 0;
	while (true) {
		auto chunk = result.Fetch();
		if (!chunk || chunk->size() == 0) {
			return string();
		}
		if (row_count == 0 && !GetMiddlewareResultColumns(result.GetNames(), result.GetTypes(), allow_col, status_col,
		                                                  body_col, header_name_col, header_value_col)) {
			return "its columns are not those of a middleware: allow, and perhaps status, body, header_name and "
			       "header_value";
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			if (++row_count > QUACKAPI_MIDDLEWARE_MAX_RESULT_ROWS) {
				return "it answered more than " + std::to_string(QUACKAPI_MIDDLEWARE_MAX_RESULT_ROWS) + " rows";
			}
			auto allow = chunk->GetValue(allow_col, row);
			if (allow.IsNull()) {
				return "allow is NULL";
			}
			auto status = status_col < column_count ? chunk->GetValue(status_col, row) : Value();
			auto body = body_col < column_count ? chunk->GetValue(body_col, row) : Value();
			if (allow.GetValue<bool>() && (!status.IsNull() || !body.IsNull())) {
				return "status and body are only for allow = false";
			}
			if (header_name_col < column_count) {
				auto header_name = chunk->GetValue(header_name_col, row);
				auto header_value = chunk->GetValue(header_value_col, row);
				if (header_name.IsNull() != header_value.IsNull()) {
					return "header_name and header_value have to be NULL together";
				}
				if (!header_name.IsNull()) {
					auto name = header_name.ToString();
					auto value = header_value.ToString();
					if (!QuackapiIsSafeResponseHeader(name, value)) {
						return "it may not set the response header \"" + name + "\" to this value";
					}
					verdict.headers.emplace_back(std::move(name), std::move(value));
				}
			}
			if (allow.GetValue<bool>()) {
				continue;
			}
			auto status_value = status.IsNull() ? 403 : status.GetValue<int32_t>();
			auto body_value =
			    body.IsNull() ? string("{\"detail\":\"Request rejected by middleware\"}") : body.ToString();
			if (!IsValidHttpStatus(status_value)) {
				return "status " + std::to_string(status_value) + " is not an HTTP status";
			}
			if (body_value.size() > QUACKAPI_MIDDLEWARE_MAX_BODY_BYTES) {
				return "body is too long";
			}
			if (verdict.blocked && (verdict.status != status_value || verdict.body != body_value)) {
				return "two rows refuse the request with different answers";
			}
			verdict.blocked = true;
			verdict.own_body = !body.IsNull();
			verdict.status = status_value;
			verdict.body = std::move(body_value);
		}
	}
}

//! Runs one middleware. False when the request ends here, with its answer in `context`.
static bool RunMiddleware(Connection &connection, DatabaseInstance &db, const QuackapiMiddleware &definition,
                          QuackapiMiddlewareContext &context, bool authenticated,
                          const unordered_map<string, string> &claims) {
	auto fail = [&](const string &reason, int32_t status = 500) {
		SetMiddlewareFailure(context, definition.name, reason, status);
		return false;
	};
	constexpr const char *timed_out = "it ran out of time";
	bool deny_unauthenticated = false;
	string policy_error;
	auto handler_sql = RewriteHandlerWithPolicies(db, definition.handler_sql, authenticated, deny_unauthenticated,
	                                              policy_error, string());
	if (deny_unauthenticated) {
		context.status = 401;
		context.response_body = "{\"detail\":\"Not authenticated\"}";
		return false;
	}
	if (!policy_error.empty()) {
		return fail(policy_error);
	}
	if (context.body_blob) {
		// Untyped $body cannot resolve overloads such as octet_length(BLOB|BIT).
		handler_sql = QuackapiRewriteTypedBody(handler_sql, "BLOB");
	}
	auto prepared = connection.Prepare(handler_sql);
	if (prepared->HasError()) {
		return fail(prepared->GetError());
	}

	identifier_map_t<BoundParameterData> values;
	for (auto &entry : prepared->GetNamedParameterMap()) {
		auto &name = entry.first.GetIdentifierName();
		Value value;
		if (!GetMiddlewareParameter(name, context, claims, value)) {
			// A middleware cannot draw a value from the HTTP request by naming
			// an arbitrary parameter. This avoids accidental secret exposure.
			return fail("$" + name + " is not a value that a middleware can read");
		}
		values[Identifier(name)] = BoundParameterData(std::move(value));
	}

	// Existing request deadlines win. When middleware is called outside a
	// server request, still impose the finite default selected in context.
	auto timeout_ms = QuackapiRemainingTimeoutMillis(context.timeout_ms > 0 ? context.timeout_ms : 30000);
	if (timeout_ms <= 0) {
		return fail(timed_out, 408);
	}
	QuackapiQueryDeadline deadline(connection, timeout_ms);
	auto result = prepared->Execute(values);
	QuackapiErrorAnswer answer;
	if (result->HasError() && !deadline.Expired() && QuackapiAnswerForError(result->GetErrorObject(), answer)) {
		// quackapi_error() in a middleware refuses the request, like allow = false.
		context.status = answer.status;
		context.response_body = std::move(answer.body);
		context.response_headers.insert(context.response_headers.end(), answer.headers.begin(), answer.headers.end());
		return false;
	}
	if (result->HasError() || deadline.Expired()) {
		return deadline.Expired() ? fail(timed_out, 408) : fail(result->GetError());
	}
	if (result->GetStatementProperties().return_type != StatementReturnType::QUERY_RESULT) {
		// An INSERT without RETURNING: its one row is a count, not an answer.
		return true;
	}
	MiddlewareVerdict verdict;
	auto problem = ReadMiddlewareVerdict(*result, verdict);
	if (!problem.empty()) {
		return fail(problem);
	}
	if (deadline.Expired()) {
		return fail(timed_out, 408);
	}
	context.response_headers.insert(context.response_headers.end(), verdict.headers.begin(), verdict.headers.end());
	if (verdict.blocked) {
		context.status = verdict.status;
		context.response_body = std::move(verdict.body);
		context.own_body = verdict.own_body;
		return false;
	}
	return true;
}

bool ExecuteQuackapiMiddleware(Connection &connection, DatabaseInstance &db, QuackapiMiddlewarePhase phase,
                               const string &group_name, QuackapiMiddlewareContext &context, bool authenticated,
                               const unordered_map<string, string> &claims) {
	string running;
	auto fail = [&](const string &reason) {
		SetMiddlewareFailure(context, running, reason);
		return false;
	};
	try {
		for (auto &definition : QuackapiMiddlewareRegistry::Get(db).Snapshot(phase, group_name)) {
			running = definition.name;
			if (!RunMiddleware(connection, db, definition, context, authenticated, claims)) {
				return false;
			}
		}
		return true;
	} catch (std::exception &ex) {
		return fail(ErrorData(ex).Message());
	} catch (...) {
		return fail("unknown error");
	}
}

bool QuackapiIsSafeResponseHeader(const string &name, const string &value) {
	if (name.empty() || name.size() > 256 || value.size() > QUACKAPI_MIDDLEWARE_MAX_HEADER_BYTES ||
	    name.size() + value.size() > QUACKAPI_MIDDLEWARE_MAX_HEADER_BYTES || IsForbiddenResponseHeader(name)) {
		return false;
	}
	return QuackapiIsHttpToken(name) && value.find('\r') == string::npos && value.find('\n') == string::npos;
}

ParserExtension MiddlewareDdlParserExtension() {
	return QuackapiStatement<MiddlewareStatement>::Extension<MiddlewareDdlParse>();
}

TableFunction GetQuackapiMiddlewaresFunction() {
	return QuackapiListing<QuackapiMiddleware>::Function(
	    "quackapi_middlewares", {},
	    {{"name", LogicalType::VARCHAR},
	     {"phase", LogicalType::VARCHAR},
	     {"group_name", LogicalType::VARCHAR},
	     {"handler_sql", LogicalType::VARCHAR},
	     {"registration_order", LogicalType::UBIGINT}},
	    [](ClientContext &context, const vector<Value> &) {
		    return QuackapiMiddlewareRegistry::Get(*context.db).SnapshotAll();
	    },
	    [](const QuackapiMiddleware &middleware) -> vector<Value> {
		    return {Value(middleware.name), Value(QuackapiMiddlewarePhaseName(middleware.phase)),
		            Value(middleware.group_name), Value(middleware.handler_sql),
		            Value::UBIGINT(middleware.registration_order)};
	    });
}

} // namespace duckdb
