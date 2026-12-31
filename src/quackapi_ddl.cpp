#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/literal.hpp"

#include "quackapi_body_format.hpp"
#include "quackapi_api_keys.hpp"
#include "quackapi_arrow.hpp"
#include "quackapi_auth.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_ddl.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_idempotency.hpp"
#include "quackapi_jobs.hpp"
#include "quackapi_mcp.hpp"
#include "quackapi_edge.hpp"
#include "quackapi_param.hpp"
#include "quackapi_returns.hpp"
#include "quackapi_script.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"
#include "quackapi_yyjson.hpp"

namespace duckdb {

namespace {

//! CREATE [OR REPLACE] ROUTE / DROP ROUTE.
struct RouteStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_route";

	bool drop = false;
	bool or_replace = false;
	QuackapiRoute route;

	string ToString() const {
		return (drop ? "DROP ROUTE " : "CREATE ROUTE ") + route.name;
	}
	string Apply(ClientContext &context);
};

bool IsHttpMethod(const string &method) {
	return method == "GET" || method == "POST" || method == "PUT" || method == "DELETE" || method == "PATCH" ||
	       method == "HEAD";
}

bool IsParamTypeName(const string &tok) {
	auto u = StringUtil::Upper(tok);
	return u == "INTEGER" || u == "INT" || u == "BIGINT" || u == "SMALLINT" || u == "TINYINT" || u == "HUGEINT" ||
	       u == "UBIGINT" || u == "UINTEGER" || u == "USMALLINT" || u == "UTINYINT" || u == "DOUBLE" || u == "FLOAT" ||
	       u == "REAL" || u == "DECIMAL" || u == "NUMERIC" || u == "VARCHAR" || u == "TEXT" || u == "STRING" ||
	       u == "BOOLEAN" || u == "BOOL" || u == "VARIANT";
}

//! The words that end a PARAM. DESCRIPTION, DEPRECATED and HIDDEN are missing: after a PARAM they are its own.
bool IsRouteClause(const string &word) {
	static const case_insensitive_set_t CLAUSES = {
	    "PARAM", "BODY",     "AS",       "WITH",    "TIMEOUT", "SCHEDULE",   "STATUS", "RATE",    "REQUIRE",
	    "SCOPE", "FORMAT",   "ENVELOPE", "EMPTY",   "GROUP",   "IN",         "ASYNC",  "SUMMARY", "TAGS",
	    "CACHE", "PAGINATE", "MCP",      "RETURNS", "CORS",    "IDEMPOTENT", "OPENAPI"};
	return CLAUSES.find(word) != CLAUSES.end();
}

Value ParseNumericParamBound(const string &literal_text) {
	try {
		auto parser = Parser::GetBuiltinParser();
		auto expression = parser.ParseSingleExpression(literal_text);
		if (!expression->HasAlias() && expression->GetExpressionClass() == ExpressionClass::CONSTANT) {
			const auto &literal = expression->Cast<ConstantExpression>().GetLiteral();
			if (literal.IsNumeric()) {
				return literal.ToValue();
			}
		}
	} catch (...) {
	}
	throw InvalidInputException("PARAM numeric bounds must be numeric literals");
}

idx_t ParseLengthParamBound(const string &literal_text) {
	auto literal = ParseNumericParamBound(literal_text);
	auto unsigned_value = literal.DefaultTryCastAs(LogicalType::UBIGINT);
	if (!literal.type().IsIntegral() || !unsigned_value) {
		throw InvalidInputException("PARAM MIN_LENGTH/MAX_LENGTH must be non-negative integers");
	}
	return unsigned_value->GetValue<uint64_t>();
}

//! Refuses what no cron could read. The extension that runs the schedule may be stricter.
bool ValidateRouteSchedule(const string &schedule, string &error) {
	struct Field {
		const char *name;
		idx_t least;
		idx_t most;
	};
	static const Field FIELDS[] = {{"second", 0, 59},       {"minute", 0, 59}, {"hour", 0, 23},
	                               {"day of month", 1, 31}, {"month", 1, 12},  {"day of week", 0, 7}};
	static const case_insensitive_set_t WORDS = {"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct",
	                                             "nov", "dec", "sun", "mon", "tue", "wed", "thu", "fri", "sat", "l"};
	vector<string> texts;
	string text;
	for (auto c : schedule + " ") {
		if (!StringUtil::CharacterIsSpace(c)) {
			text += c;
		} else if (!text.empty()) {
			texts.push_back(std::move(text));
			text.clear();
		}
	}
	if (texts.size() != 6) {
		error = "SCHEDULE must contain exactly 6 whitespace-separated cron fields (seconds first)";
		return false;
	}
	for (idx_t i = 0; i < texts.size(); i++) {
		auto &field = FIELDS[i];
		string word;
		bool step = false;
		// The words between the separators. The comma at the end closes the last one.
		for (auto c : texts[i] + ",") {
			if (StringUtil::CharacterIsAlphaNumeric(c) || c == '*' || c == '?') {
				word += c;
				continue;
			}
			const bool number =
			    !word.empty() && word.size() < 5 && word.find_first_not_of("0123456789") == string::npos;
			const bool in_range =
			    number &&
			    (step ? std::stoull(word) > 0 : std::stoull(word) >= field.least && std::stoull(word) <= field.most);
			const bool known = in_range || (!step && (word == "*" || word == "?" || (i >= 3 && WORDS.count(word) > 0)));
			if (!known || (c != ',' && c != '-' && c != '/' && c != '#')) {
				error =
				    StringUtil::Format("SCHEDULE: \"%s\" cannot be the %s, which takes %d to %d, *, a list, a range "
				                       "or a step",
				                       texts[i], field.name, field.least, field.most);
				return false;
			}
			step = c == '/';
			word.clear();
		}
	}
	return true;
}

//! TIMEOUT and WITH (timeout_sec): 30 | '30' | '30s' | '5m' | '1h'. Max 24h.
bool ParseRouteTimeoutSec(const string &raw, int32_t &seconds, string &error) {
	static const QuackapiDurationRule RULE {"timeout", "timeout must be positive", false, 86400};
	int64_t milliseconds = 0;
	if (!QuackapiParseDuration(raw, RULE, milliseconds, error)) {
		return false;
	}
	if (milliseconds <= 0) {
		error = "timeout must be a positive number of seconds";
		return false;
	}
	if (milliseconds > 86400LL * 1000) {
		error = "timeout max is 24 hours";
		return false;
	}
	seconds = static_cast<int32_t>(milliseconds / 1000);
	return true;
}

bool ParseRouteRequestBytes(const string &raw, int64_t &out_bytes, string &err) {
	if (raw.empty()) {
		err = "must be a positive integer byte count";
		return false;
	}
	for (auto c : raw) {
		if (c < '0' || c > '9') {
			err = "must be a positive integer byte count";
			return false;
		}
	}
	try {
		size_t consumed = 0;
		const auto parsed = std::stoll(raw, &consumed);
		if (consumed != raw.size() || parsed <= 0) {
			err = "must be a positive integer byte count";
			return false;
		}
		out_bytes = parsed;
		return true;
	} catch (...) {
		err = "must be a positive integer byte count no larger than 9223372036854775807";
		return false;
	}
}

//! Reads the clauses of CREATE ROUTE from `rest` into `route`. Every clause method starts after its keyword and
//! returns an error message, or an empty string.
struct RouteClauses {
	explicit RouteClauses(string rest_p) : rest(std::move(rest_p)) {
	}
	string rest;
	QuackapiRoute route;

	//! The whole statement after CREATE ROUTE.
	string Parse();

private:
	string Target();
	string Status();
	string RateLimit();
	string Require();
	string Scope();
	string Format();
	string Envelope();
	string Empty();
	string Timeout();
	string Group();
	string Schedule();
	string Async();
	string Idempotent();
	string Summary();
	string Description();
	string Tags();
	string Deprecated();
	string Cache();
	string McpTool();
	string Returns();
	string Cors();
	string Hidden();
	string OpenApi();
	string Paginate();
	string Body();
	string Param();
	void ParamSource(QuackapiParamSpec &spec);
	string ParamDefault(QuackapiParamSpec &spec);
	string ParamBound(const string &key, QuackapiParamSpec &spec);
	string With();
	string CheckRawBody() const;
	bool Clause(string &error);

	//! Runs `clause` when `rest` starts with `keyword`.
	bool Consume(const char *keyword, string (RouteClauses::*clause)(), string &error) {
		if (!QuackapiConsumeKeyword(rest, keyword)) {
			return false;
		}
		error = (this->*clause)();
		return true;
	}
};

//! <name> <METHOD> '<pattern>'
string RouteClauses::Target() {
	auto error = QuackapiConsumeName(rest, "CREATE ROUTE", route.name);
	if (!error.empty()) {
		return error;
	}
	if (rest.empty()) {
		return "CREATE ROUTE <name> <METHOD> '<pattern>' AS <select>";
	}
	route.method = StringUtil::Upper(QuackapiConsumeToken(rest));
	if (rest.empty()) {
		return "Expected <METHOD> '<pattern>' after route name";
	}
	if (!IsHttpMethod(route.method)) {
		return "Unknown HTTP method \"" + route.method + "\" — expected GET, POST, PUT, DELETE, PATCH or HEAD";
	}
	if (!QuackapiConsumeQuoted(rest, route.pattern)) {
		return "Expected quoted '<pattern>' after method";
	}
	return string();
}

//! STATUS <n>
string RouteClauses::Status() {
	auto token = QuackapiConsumeToken(rest);
	if (token.empty()) {
		return "Expected AS <select> after STATUS <n>";
	}
	// A client takes a 1xx for an interim answer and waits for the real one.
	if (!QuackapiParseWholeNumber(token, route.status) || route.status < 200 || route.status > 599) {
		return "STATUS must be an HTTP status from 200 to 599";
	}
	return string();
}

//! RATE LIMIT <n> PER <seconds> [BY ip|token|key]
string RouteClauses::RateLimit() {
	if (!QuackapiConsumeKeyword(rest, "LIMIT")) {
		return "Expected RATE LIMIT <n> PER <seconds>";
	}
	auto token = QuackapiConsumeToken(rest);
	if (token.empty()) {
		return "RATE LIMIT expects a positive integer count";
	}
	if (!QuackapiParseWholeNumber(token, route.rate_limit_n) || route.rate_limit_n <= 0) {
		return "RATE LIMIT count must be a positive integer";
	}
	if (!QuackapiConsumeKeyword(rest, "PER")) {
		return "Expected PER <seconds> after RATE LIMIT <n>";
	}
	token = QuackapiConsumeToken(rest);
	if (token.empty()) {
		return "RATE LIMIT PER expects a positive seconds window";
	}
	if (!QuackapiParseWholeNumber(token, route.rate_limit_per_sec) || route.rate_limit_per_sec <= 0) {
		return "RATE LIMIT window (PER seconds) must be positive";
	}
	route.rate_limit_by = "ip";
	if (!QuackapiConsumeKeyword(rest, "BY")) {
		return string();
	}
	token = StringUtil::Lower(QuackapiConsumeToken(rest));
	if (token.empty()) {
		return "RATE LIMIT BY expects ip, token, or key";
	}
	if (token != "ip" && token != "token" && token != "key") {
		return "RATE LIMIT BY must be ip, token, or key";
	}
	route.rate_limit_by = token == "key" ? "token" : token;
	return string();
}

//! REQUIRE <auth> [OPTIONAL]
string RouteClauses::Require() {
	auto error = QuackapiConsumeName(rest, "REQUIRE", route.require_auth);
	route.auth_optional = QuackapiConsumeKeyword(rest, "OPTIONAL");
	return error;
}

//! SCOPE '<scope> [<scope> ...]'
string RouteClauses::Scope() {
	return QuackapiConsumeScopes(rest, route.require_scope);
}

//! FORMAT json|ndjson|csv|parquet|arrow|binary|sse
string RouteClauses::Format() {
	auto format = StringUtil::Lower(QuackapiConsumeToken(rest));
	if (format.empty()) {
		return "FORMAT expects json, ndjson, csv, sse, parquet, arrow, or binary";
	}
	// "arrows" is a friendly alias of the nanoarrow COPY format name.
	if (format == "arrows") {
		format = "arrow";
	}
	if (format != "json" && format != "ndjson" && format != "csv" && format != "parquet" && format != "arrow" &&
	    format != "binary" && format != "sse") {
		return "FORMAT must be json, ndjson, csv, sse, parquet, arrow, or binary";
	}
	route.response_format = format;
	// An event is worth sending when it happens.
	route.stream = route.stream || format == "sse";
	return string();
}

//! ENVELOPE array|object
string RouteClauses::Envelope() {
	auto envelope = StringUtil::Lower(QuackapiConsumeToken(rest));
	if (envelope.empty()) {
		return "ENVELOPE expects array or object";
	}
	if (envelope != "array" && envelope != "object") {
		return "ENVELOPE must be array or object";
	}
	route.response_envelope = envelope;
	return string();
}

//! EMPTY STATUS <n> [BODY '<json>']
string RouteClauses::Empty() {
	if (!QuackapiConsumeKeyword(rest, "STATUS")) {
		return "Expected EMPTY STATUS <n> [BODY '<json>']";
	}
	auto token = QuackapiConsumeToken(rest);
	if (token.empty()) {
		return "EMPTY STATUS expects a valid HTTP status code";
	}
	if (!QuackapiParseWholeNumber(token, route.empty_status) || route.empty_status < 200 || route.empty_status > 599) {
		return "EMPTY STATUS must be an HTTP status from 200 to 599";
	}
	// BODY BLOB, BODY TYPE, and BODY ARROW and the like are clauses of the route, not of EMPTY STATUS.
	auto body = rest;
	if (!QuackapiConsumeKeyword(body, "BODY") || body.empty() || QuackapiStartsWithKeyword(body, "BLOB") ||
	    QuackapiStartsWithKeyword(body, "TYPE")) {
		return string();
	}
	auto formats = body;
	vector<QuackapiBodyFormat> known;
	string format_error;
	if (QuackapiConsumeBodyFormats(formats, known, format_error)) {
		return string();
	}
	if (QuackapiStartsWithKeyword(body, "SCHEMA")) {
		return "EMPTY STATUS BODY expects a quoted string, not BODY SCHEMA";
	}
	if (!QuackapiConsumeQuoted(body, route.empty_body)) {
		return "EMPTY STATUS BODY expects a quoted string";
	}
	rest = body;
	return string();
}

//! TIMEOUT <n>|'30s'|'5m'
string RouteClauses::Timeout() {
	if (rest.empty()) {
		return "TIMEOUT expects a duration (e.g. 180, '3m', '30s')";
	}
	string value;
	if (!QuackapiConsumeQuoted(rest, value)) {
		value = QuackapiConsumeToken(rest);
	}
	int32_t seconds = 0;
	string error;
	if (!ParseRouteTimeoutSec(value, seconds, error)) {
		return "TIMEOUT: " + error;
	}
	if (route.timeout_sec > 0) {
		return "TIMEOUT specified more than once";
	}
	route.timeout_sec = seconds;
	return string();
}

//! GROUP <name>
string RouteClauses::Group() {
	return QuackapiConsumeName(rest, "GROUP", route.group_name);
}

//! SCHEDULE '<6-field cron, seconds first>'
string RouteClauses::Schedule() {
	if (!route.schedule.empty()) {
		return "SCHEDULE specified more than once";
	}
	string schedule;
	if (!QuackapiConsumeQuoted(rest, schedule)) {
		return "SCHEDULE expects a quoted 6-field cron expression (seconds first)";
	}
	string error;
	if (ValidateRouteSchedule(schedule, error)) {
		route.schedule = schedule;
	}
	return error;
}

//! SUMMARY '<text>'
string RouteClauses::Summary() {
	return QuackapiConsumeQuoted(rest, route.docs.summary) ? string() : "SUMMARY expects a quoted string";
}

//! DESCRIPTION '<text>'
string RouteClauses::Description() {
	return QuackapiConsumeQuoted(rest, route.docs.description) ? string() : "DESCRIPTION expects a quoted string";
}

//! TAGS ('users', 'admin')
string RouteClauses::Tags() {
	const string expected = "TAGS expects a list of quoted strings, such as TAGS ('users', 'admin')";
	string list;
	if (!QuackapiConsumeParens(rest, list)) {
		return expected;
	}
	while (true) {
		string tag;
		if (!QuackapiConsumeQuoted(list, tag)) {
			return expected;
		}
		if (StringUtil::Contains(tag, ",")) {
			return "A tag cannot contain a comma";
		}
		route.docs.tags += (route.docs.tags.empty() ? "" : ",") + tag;
		if (list.empty()) {
			return string();
		}
		if (list[0] != ',') {
			return expected;
		}
		list = QuackapiTrim(list.substr(1));
	}
}

//! DEPRECATED
string RouteClauses::Deprecated() {
	route.docs.deprecated = true;
	return string();
}

//! RETURNS [TABLE] (id INTEGER, name VARCHAR)
string RouteClauses::Returns() {
	return QuackapiParseReturns(rest, route.returns);
}

//! CORS '<origins>' | 'none'
string RouteClauses::Cors() {
	return QuackapiParseCors(rest, route.cors);
}

//! HIDDEN
string RouteClauses::Hidden() {
	route.docs.hidden = true;
	return string();
}

//! OPENAPI '<json>'
string RouteClauses::OpenApi() {
	const string expected = "OPENAPI expects a quoted JSON object to merge into the route's API description";
	if (!QuackapiConsumeQuoted(rest, route.docs.openapi) || !QuackapiIsJsonObject(route.docs.openapi)) {
		return expected;
	}
	return string();
}

//! CACHE [TTL '<duration>']
string RouteClauses::Cache() {
	if (route.cache) {
		return "CACHE specified more than once";
	}
	route.cache = true;
	if (!QuackapiConsumeKeyword(rest, "TTL")) {
		return string();
	}
	string value;
	if (!QuackapiConsumeQuoted(rest, value)) {
		value = QuackapiConsumeToken(rest);
	}
	static const QuackapiDurationRule RULE {"CACHE TTL", "CACHE TTL must be positive", true, 366 * 86400};
	string error;
	if (QuackapiParseDuration(value, RULE, route.cache_ttl_ms, error) && route.cache_ttl_ms <= 0) {
		error = "CACHE TTL must be positive";
	}
	if (route.cache_ttl_ms > 366LL * 86400 * 1000) {
		error = "CACHE TTL can be a year at most";
	}
	return error;
}

string RouteClauses::Paginate() {
	return QuackapiParsePaginate(rest, route);
}

//! MCP TOOL '<description>'
string RouteClauses::McpTool() {
	if (!QuackapiConsumeKeyword(rest, "TOOL")) {
		return "Expected MCP TOOL '<description>'";
	}
	if (!route.mcp_description.empty()) {
		return "MCP TOOL specified more than once";
	}
	if (!QuackapiConsumeQuoted(rest, route.mcp_description) || QuackapiTrim(route.mcp_description).empty()) {
		return "MCP TOOL expects a quoted description: it is how an assistant decides when to call the route";
	}
	return string();
}

//! BODY BLOB | BODY ARROW|CSV|NDJSON|PARQUET [, ...] (<name> <type>, ...) | BODY SCHEMA '<json-schema>' | BODY TYPE
//! '<duckdb-json-structure>'. BODY TYPE is DuckDB's json_transform structure syntax, not a second application-model
//! language.
string RouteClauses::Body() {
	if (QuackapiConsumeKeyword(rest, "BLOB")) {
		if (route.body_blob) {
			return "BODY BLOB specified more than once";
		}
		route.body_blob = true;
		return string();
	}
	vector<QuackapiBodyFormat> formats;
	string format_error;
	if (QuackapiConsumeBodyFormats(rest, formats, format_error)) {
		if (!format_error.empty()) {
			return format_error;
		}
		if (route.body_rows) {
			return QuackapiBodyClause(route) + " is there already: name all formats in one BODY, as in BODY ARROW, CSV";
		}
		route.body_rows = true;
		if (formats.size() > 1 || formats[0] != QuackapiBodyFormat::ARROW) {
			route.body_formats = QuackapiWriteBodyFormats(formats);
		}
		const auto clause = QuackapiBodyClause(route);
		if (StringUtil::StartsWith(rest, "(")) {
			if (!QuackapiConsumeParens(rest, route.body_columns)) {
				return clause + ": the column list has no closing parenthesis";
			}
			try {
				QuackapiParseBodyColumns(route.body_columns);
			} catch (std::exception &ex) {
				return clause + " (<name> <type>, ...): " + ErrorData(ex).RawMessage();
			}
		} else if (!route.body_formats.empty()) {
			return clause + " has to name the columns, as in " + clause + " (id INTEGER, name VARCHAR)";
		}
		return string();
	}
	const bool is_schema = QuackapiConsumeKeyword(rest, "SCHEMA");
	if (!is_schema && !QuackapiConsumeKeyword(rest, "TYPE")) {
		return "Expected BODY BLOB, BODY ARROW, CSV, NDJSON or PARQUET, BODY SCHEMA '<json-schema>' or BODY TYPE "
		       "'<duckdb-json-structure>'";
	}
	const string clause = is_schema ? "BODY SCHEMA" : "BODY TYPE";
	auto &text = is_schema ? route.body_schema : route.body_type;
	if (!text.empty()) {
		return clause + " specified more than once";
	}
	return QuackapiConsumeQuoted(rest, text) ? string() : clause + " expects a quoted JSON string";
}

static string CommaBetweenParams(const QuackapiParamSpec &spec) {
	return "PARAM " + spec.name + ": separate parameters with a space, not a comma";
}

//! PARAM <name> [<type>] followed by any of HEADER|COOKIE|QUERY [wire-name], DEFAULT <literal>,
//! GE|GT|LE|LT|MIN_LENGTH|MAX_LENGTH <n>, PATTERN '<regular expression>'
string RouteClauses::Param() {
	if (rest.empty()) {
		return "PARAM expects a parameter name";
	}
	QuackapiParamSpec spec;
	if (!QuackapiConsumeIdentifier(rest, spec.name) || !QuackapiIsParameterName(spec.name)) {
		return "PARAM expects a name of letters, digits and _, without the $ it has in the handler";
	}
	spec.type_name = QuackapiTakeParamType(rest);
	if (IsParamTypeName(spec.type_name)) {
		spec.type_name = QuackapiCanonicalTypeName(StringUtil::Upper(spec.type_name));
	}
	QuackapiClausesSeen seen;
	while (!rest.empty()) {
		if (rest[0] == ',') {
			return CommaBetweenParams(spec);
		}
		auto key = StringUtil::Upper(rest.substr(0, QuackapiTokenLength(rest)));
		if (IsRouteClause(key)) {
			break;
		}
		if (key == "-") {
			return "PARAM " + spec.name + ": a name with a dash needs quotes, as in HEADER 'X-Name'";
		}
		auto repeated = seen.Repeats(rest);
		if (!repeated.empty()) {
			return "PARAM " + spec.name + ": " + repeated;
		}
		if (key == "HEADER" || key == "COOKIE" || key == "QUERY") {
			ParamSource(spec);
			continue;
		}
		string error;
		if (QuackapiConsumeKeyword(rest, "DEFAULT")) {
			error = ParamDefault(spec);
		} else if (QuackapiConsumeKeyword(rest, "PATTERN")) {
			error =
			    QuackapiConsumeQuoted(rest, spec.pattern) ? "" : "PARAM PATTERN expects a quoted regular expression";
		} else if (QuackapiConsumeKeyword(rest, "DESCRIPTION")) {
			error = QuackapiConsumeQuoted(rest, spec.description) ? "" : "PARAM DESCRIPTION expects a quoted string";
		} else if (QuackapiConsumeKeyword(rest, "EXAMPLE")) {
			error = QuackapiConsumeQuoted(rest, spec.example) ? "" : "PARAM EXAMPLE expects a quoted value";
		} else if (QuackapiConsumeKeyword(rest, "DEPRECATED")) {
			spec.deprecated = true;
		} else if (QuackapiConsumeKeyword(rest, "HIDDEN")) {
			spec.hidden = true;
		} else if (key == "GE" || key == "GT" || key == "LE" || key == "LT" || key == "MIN_LENGTH" ||
		           key == "MAX_LENGTH" || key == "MULTIPLE_OF" || key == "MIN_ITEMS" || key == "MAX_ITEMS") {
			QuackapiConsumeToken(rest);
			error = ParamBound(key, spec);
		} else {
			error = "Unknown PARAM option \"" + key +
			        "\" — expected HEADER, COOKIE, DEFAULT, GE, GT, LE, LT, MIN_LENGTH, MAX_LENGTH, "
			        "PATTERN, MULTIPLE_OF, MIN_ITEMS, MAX_ITEMS, DESCRIPTION, EXAMPLE, DEPRECATED, HIDDEN";
		}
		if (!error.empty()) {
			return error;
		}
	}
	if (spec.source == QuackapiParamSource::HEADER && !QuackapiIsHttpToken(spec.external_name)) {
		return "PARAM " + spec.name + ": '" + spec.external_name + "' cannot be the name of a request header";
	}
	route.params.push_back(std::move(spec));
	return string();
}

//! HEADER|COOKIE|QUERY [wire-name]
void RouteClauses::ParamSource(QuackapiParamSpec &spec) {
	auto source = StringUtil::Upper(QuackapiConsumeToken(rest));
	if (source == "HEADER") {
		spec.source = QuackapiParamSource::HEADER;
	} else if (source == "COOKIE") {
		spec.source = QuackapiParamSource::COOKIE;
	} else {
		spec.source = QuackapiParamSource::QUERY;
	}
	if (rest.empty() || QuackapiConsumeQuoted(rest, spec.external_name) ||
	    (rest[0] == '"' && QuackapiConsumeIdentifier(rest, spec.external_name))) {
		return;
	}
	// A bare wire name is any word that cannot start the next clause.
	auto name = rest.substr(0, QuackapiTokenLength(rest));
	if (!QuackapiIsParamKeyword(name) && !IsParamTypeName(name)) {
		spec.external_name = QuackapiConsumeToken(rest);
	}
}

string RouteClauses::ParamDefault(QuackapiParamSpec &spec) {
	if (rest.empty()) {
		return "PARAM DEFAULT expects a literal or NULL";
	}
	spec.has_default = true;
	spec.default_is_null = false;
	// "text" is a word like the bare one, which counts as text too.
	if (QuackapiConsumeQuoted(rest, spec.default_raw) ||
	    (rest[0] == '"' && QuackapiConsumeIdentifier(rest, spec.default_raw))) {
		spec.default_variant = Value(spec.default_raw);
		return string();
	}
	if (rest[0] == '[' || rest[0] == '{') {
		return "PARAM " + spec.name + ": put a list or an object in quotes, as in DEFAULT '[1, 2]'";
	}
	auto literal = QuackapiConsumeToken(rest);
	// A sign is a token of its own.
	if (literal == "-" || literal == "+") {
		literal += QuackapiConsumeToken(rest);
	}
	if (StringUtil::CIEquals(literal, "NULL")) {
		spec.default_is_null = true;
		spec.default_raw.clear();
		spec.default_variant = Value();
		return string();
	}
	// An operator, a bracket or the '...' of DATE '2026-01-31'.
	if (!rest.empty() && !StringUtil::CharacterIsAlphaNumeric(rest[0]) && rest[0] != '_' && rest[0] != ',') {
		return "PARAM " + spec.name + ": DEFAULT takes one literal, not an expression";
	}
	if (literal.back() == ',') {
		return CommaBetweenParams(spec);
	}
	spec.default_raw = literal;
	auto parser = Parser::GetBuiltinParser();
	auto expression = parser.ParseSingleExpression(literal);
	if (expression->GetExpressionClass() == ExpressionClass::CONSTANT) {
		spec.default_variant = expression->Cast<ConstantExpression>().GetLiteral().ToValue();
	} else {
		// Existing PARAM defaults also allow bare text; preserve
		// that as a string when it is not a SQL constant literal.
		spec.default_variant = Value(literal);
	}
	return string();
}

string RouteClauses::ParamBound(const string &key, QuackapiParamSpec &spec) {
	if (rest.empty()) {
		return "PARAM " + key + " expects a number";
	}
	auto number = QuackapiConsumeToken(rest);
	// A sign is a token of its own.
	if (number == "-" || number == "+") {
		number += " " + QuackapiConsumeToken(rest);
	}
	if (key == "GE") {
		spec.has_ge = true;
		spec.ge = ParseNumericParamBound(number);
	} else if (key == "GT") {
		spec.has_gt = true;
		spec.gt = ParseNumericParamBound(number);
	} else if (key == "LE") {
		spec.has_le = true;
		spec.le = ParseNumericParamBound(number);
	} else if (key == "LT") {
		spec.has_lt = true;
		spec.lt = ParseNumericParamBound(number);
	} else if (key == "MULTIPLE_OF") {
		spec.has_multiple_of = true;
		spec.multiple_of = ParseNumericParamBound(number);
		if (!(spec.multiple_of > Value::INTEGER(0))) {
			return "PARAM MULTIPLE_OF expects a number above 0";
		}
	} else if (key == "MIN_ITEMS") {
		spec.has_min_items = true;
		spec.min_items = ParseLengthParamBound(number);
	} else if (key == "MAX_ITEMS") {
		spec.has_max_items = true;
		spec.max_items = ParseLengthParamBound(number);
	} else if (key == "MIN_LENGTH") {
		spec.has_min_length = true;
		spec.min_length = ParseLengthParamBound(number);
	} else {
		spec.has_max_length = true;
		spec.max_length = ParseLengthParamBound(number);
	}
	return string();
}

//! WITH (timeout_sec [=|:=] <n>|'30s', max_request_bytes [=|:=] <bytes>, stream [=|:=] true|false)
string RouteClauses::With() {
	bool any = false;
	auto error = QuackapiConsumeOptions(rest, [&](const string &key, const string &value) -> string {
		any = true;
		string reason;
		if (key == "timeout_sec" || key == "timeout") {
			int32_t seconds = 0;
			if (!ParseRouteTimeoutSec(value, seconds, reason)) {
				return "timeout_sec: " + reason;
			}
			if (route.timeout_sec > 0) {
				return "TIMEOUT / timeout_sec specified more than once";
			}
			route.timeout_sec = seconds;
		} else if (key == "max_request_bytes") {
			int64_t bytes = 0;
			if (!ParseRouteRequestBytes(value, bytes, reason)) {
				return "max_request_bytes: " + reason;
			}
			if (route.max_request_bytes > 0) {
				return "max_request_bytes specified more than once";
			}
			route.max_request_bytes = bytes;
		} else if (key == "stream") {
			auto flag = StringUtil::Lower(value);
			if (flag != "true" && flag != "false") {
				return "stream must be true or false";
			}
			route.stream = flag == "true";
		} else if (key == "extra") {
			auto extra = StringUtil::Lower(value);
			if (extra != "forbid" && extra != "ignore") {
				return "extra must be 'forbid' or 'ignore'";
			}
			route.forbid_extra = extra == "forbid";
		} else {
			return "Unknown WITH option \"" + key + "\" — expected timeout_sec, max_request_bytes, stream or extra";
		}
		return string();
	});
	if (error.empty() && !any) {
		return "WITH (...) is empty — expected timeout_sec, max_request_bytes, stream or extra";
	}
	return error;
}

//! `value` as a whole number of seconds from 1 to `max_sec`.
string ParseOptionSeconds(const string &key, const string &value, int64_t max_sec, int64_t &seconds) {
	static const QuackapiDurationRule RULE {"duration", "duration must be positive", false, 366 * 86400};
	int64_t milliseconds = 0;
	string error;
	if (!QuackapiParseDuration(value, RULE, milliseconds, error)) {
		return key + ": " + error;
	}
	seconds = milliseconds / 1000;
	return seconds < 1 || seconds > max_sec
	           ? key + " must be between 1 second and " + std::to_string(max_sec / 3600) + " hours"
	           : string();
}

string ParseOptionFlag(const string &key, const string &value, bool &flag) {
	flag = StringUtil::CIEquals(value, "true");
	return flag || StringUtil::CIEquals(value, "false") ? string() : key + " must be true or false";
}

constexpr int64_t MAX_KEEP_SEC = 366 * 86400;

//! ASYNC [(queue = <name>, timeout = '1h', keep = '24h', priority = 5)]
string RouteClauses::Async() {
	if (!route.async_queue.empty()) {
		return "ASYNC specified more than once";
	}
	route.async_queue = "async";
	if (rest.empty() || rest[0] != '(') {
		return string();
	}
	return QuackapiConsumeOptions(rest, [&](const string &key, const string &value) -> string {
		if (key == "queue") {
			route.async_queue = value;
			return QuackapiIsDashedName(value) ? string() : "queue must be a queue name ([A-Za-z0-9_-]+)";
		}
		if (key == "timeout") {
			return ParseOptionSeconds(key, value, 7 * 86400, route.async_timeout_sec);
		}
		if (key == "keep") {
			return ParseOptionSeconds(key, value, MAX_KEEP_SEC, route.async_keep_sec);
		}
		if (key == "priority") {
			const auto digits = value.substr(value[0] == '-' ? 1 : 0);
			route.async_priority = atoi(value.c_str());
			return digits.empty() || digits.size() > 6 || digits.find_first_not_of("0123456789") != string::npos
			           ? "priority must be a whole number of at most 6 digits"
			           : string();
		}
		return "Unknown ASYNC option \"" + key + "\" — expected queue, timeout, keep or priority";
	});
}

//! IDEMPOTENT [(header = 'Idempotency-Key', required = true, keep = '24h', shared_keys = true)]
string RouteClauses::Idempotent() {
	if (!route.idempotency_header.empty()) {
		return "IDEMPOTENT specified more than once";
	}
	route.idempotency_header = "Idempotency-Key";
	if (rest.empty() || rest[0] != '(') {
		return string();
	}
	return QuackapiConsumeOptions(rest, [&](const string &key, const string &value) -> string {
		if (key == "header") {
			route.idempotency_header = value;
			return QuackapiIsDashedName(value) ? string() : "header must be the name of a request header";
		}
		if (key == "required") {
			return ParseOptionFlag(key, value, route.idempotency_required);
		}
		if (key == "shared_keys") {
			return ParseOptionFlag(key, value, route.idempotency_shared);
		}
		if (key == "keep") {
			return ParseOptionSeconds(key, value, MAX_KEEP_SEC, route.idempotency_keep_sec);
		}
		return "Unknown IDEMPOTENT option \"" + key + "\" — expected header, required, keep or shared_keys";
	});
}

string RouteClauses::CheckRawBody() const {
	for (auto &param : route.params) {
		if (!QuackapiIsUpload(param)) {
			continue;
		}
		const string type = QuackapiIsFile(param) ? "FILE" : "UPLOAD";
		if (!route.body_schema.empty() || !route.body_type.empty() || route.body_blob || route.body_rows) {
			return "PARAM " + param.name + " " + type +
			       (type == "FILE" ? " takes the body itself" : " reads a multipart form") +
			       ", which BODY cannot describe";
		}
		if (!QuackapiMethodHasBody(route.method)) {
			return "PARAM " + type + " requires POST, PUT or PATCH";
		}
		if (QuackapiIsFile(param) != QuackapiRouteReceivesFiles(route)) {
			return "PARAM UPLOAD and PARAM FILE cannot be used together: the files of a request are all in memory or "
			       "all "
			       "on disk";
		}
		if (param.source == QuackapiParamSource::HEADER || param.source == QuackapiParamSource::COOKIE ||
		    (param.has_default && !param.default_is_null)) {
			return "PARAM " + param.name + " " + type +
			       " takes only DEFAULT NULL, MIN_ITEMS, MAX_ITEMS and notes for the docs";
		}
	}
	if ((route.method == "GET" || route.method == "HEAD") && (!route.body_type.empty() || !route.body_schema.empty())) {
		return string(route.body_type.empty() ? "BODY SCHEMA" : "BODY TYPE") +
		       " requires a method with a body, and a " + route.method + " has none";
	}
	for (auto &param : route.params) {
		if ((route.body_blob || !route.body_type.empty()) && StringUtil::CIEquals(param.name, "body")) {
			return string(route.body_blob ? "BODY BLOB" : "BODY TYPE") + " reserves $body; PARAM body is not allowed";
		}
	}
	if (!route.body_blob && !route.body_rows) {
		return string();
	}
	const string clause = route.body_blob ? "BODY BLOB" : QuackapiBodyClause(route);
	if (route.body_blob && route.body_rows) {
		return "BODY BLOB cannot be combined with " + QuackapiBodyClause(route);
	}
	if (!route.body_schema.empty() || !route.body_type.empty()) {
		return clause + " cannot be combined with BODY TYPE or BODY SCHEMA";
	}
	if (!QuackapiMethodHasBody(route.method)) {
		return clause + " requires POST, PUT or PATCH";
	}
	if (route.body_rows) {
		return string();
	}
	for (auto &segment : StringUtil::Split(route.pattern, '/')) {
		string name;
		bool rest_of_path;
		if (QuackapiPathCapture(segment, name, rest_of_path) && StringUtil::CIEquals(name, "body")) {
			return "BODY BLOB reserves $body; a path capture named body is not allowed";
		}
	}
	return string();
}

//! Reads the clause that `rest` starts with. False when there is none, which leaves AS.
bool RouteClauses::Clause(string &error) {
	return Consume("STATUS", &RouteClauses::Status, error) || Consume("RATE", &RouteClauses::RateLimit, error) ||
	       Consume("REQUIRE", &RouteClauses::Require, error) || Consume("SCOPE", &RouteClauses::Scope, error) ||
	       Consume("FORMAT", &RouteClauses::Format, error) || Consume("ENVELOPE", &RouteClauses::Envelope, error) ||
	       Consume("EMPTY", &RouteClauses::Empty, error) || Consume("TIMEOUT", &RouteClauses::Timeout, error) ||
	       Consume("GROUP", &RouteClauses::Group, error) || Consume("IN GROUP", &RouteClauses::Group, error) ||
	       Consume("SCHEDULE", &RouteClauses::Schedule, error) || Consume("ASYNC", &RouteClauses::Async, error) ||
	       Consume("IDEMPOTENT", &RouteClauses::Idempotent, error) ||
	       Consume("SUMMARY", &RouteClauses::Summary, error) ||
	       Consume("DESCRIPTION", &RouteClauses::Description, error) || Consume("TAGS", &RouteClauses::Tags, error) ||
	       Consume("DEPRECATED", &RouteClauses::Deprecated, error) || Consume("CACHE", &RouteClauses::Cache, error) ||
	       Consume("PAGINATE", &RouteClauses::Paginate, error) || Consume("MCP", &RouteClauses::McpTool, error) ||
	       Consume("RETURNS", &RouteClauses::Returns, error) || Consume("CORS", &RouteClauses::Cors, error) ||
	       Consume("HIDDEN", &RouteClauses::Hidden, error) || Consume("OPENAPI", &RouteClauses::OpenApi, error) ||
	       Consume("BODY", &RouteClauses::Body, error) || Consume("PARAM", &RouteClauses::Param, error) ||
	       Consume("WITH", &RouteClauses::With, error);
}

string RouteClauses::Parse() {
	auto error = Target();
	QuackapiClausesSeen seen;
	while (error.empty()) {
		// Each PARAM is another one, TAGS add up, and BODY looks for itself.
		if (!QuackapiStartsWithKeyword(rest, "PARAM") && !QuackapiStartsWithKeyword(rest, "TAGS") &&
		    !QuackapiStartsWithKeyword(rest, "BODY")) {
			error = seen.Repeats(rest);
		}
		if (error.empty() && !Clause(error)) {
			break;
		}
	}
	if (!error.empty()) {
		return error;
	}
	if (route.response_envelope == "object" && route.response_format != "json") {
		return "ENVELOPE object requires FORMAT json (default)";
	}
	// A grouped route may give a path relative to the group's prefix, or '' for the prefix itself.
	if (route.group_name.empty() && !StringUtil::StartsWith(route.pattern, "/")) {
		return "Route pattern must start with '/'";
	}

	if (route.stream && route.response_envelope == "object") {
		return "stream := true cannot be used with ENVELOPE object";
	}
	if (route.stream && (route.response_format == "parquet" || route.response_format == "binary")) {
		return "stream := true needs FORMAT json, csv, ndjson, sse or arrow";
	}
	error = CheckRawBody();
	if (!error.empty()) {
		return error;
	}
	if (!QuackapiConsumeKeyword(rest, "AS")) {
		return QuackapiUnexpectedClause(rest, "CREATE ROUTE");
	}
	if (rest.empty()) {
		return "Expected AS <select> in CREATE ROUTE";
	}
	route.handler_sql = rest;
	if (!route.mcp_description.empty()) {
		auto tool_error = QuackapiMcpToolError(route);
		if (!tool_error.empty()) {
			return "Route \"" + route.name + "\" cannot be an MCP TOOL: " + tool_error;
		}
	}
	return string();
}

//! Grammar:
//!   CREATE [OR REPLACE] ROUTE <name> <METHOD> '<pattern>'
//!     [STATUS <n>] [REQUIRE <auth> [OPTIONAL]] [SCOPE '<scopes>'] [FORMAT json|ndjson|csv|sse|parquet|arrow|binary]
//!     [ENVELOPE array|object] [EMPTY STATUS <n> [BODY '<json>']]
//!     [TIMEOUT <n>|'30s'|'5m'] [SCHEDULE '<6-field cron, seconds first>']
//!     [GROUP <name> | IN GROUP <name>] [CACHE [TTL '30s'|'5m']]
//!     [PAGINATE BY <column> [ASC|DESC] [, ...] [LIMIT <n> [MAX <n>]]]
//!     [GROUP <name> | IN GROUP <name>]
//!     [ASYNC [(queue = <name>, timeout = '1h', keep = '24h')]]
//!     [IDEMPOTENT [(header = '<name>', required = true, keep = '24h', shared_keys = true)]]
//!     [SUMMARY '<text>'] [DESCRIPTION '<text>'] [TAGS ('<tag>', ...)] [DEPRECATED] [MCP TOOL '<description>']
//!     [RETURNS (<column> <type>, ...)] [CORS '<origins>'|'none'] [HIDDEN] [OPENAPI '<json>']
//!     [BODY SCHEMA '<json-schema>'] [BODY TYPE '<duckdb-json-structure>'] | BODY BLOB
//!     | BODY ARROW [(<name> <type>, ...)] | BODY ARROW|CSV|NDJSON|PARQUET [, ...] (<name> <type>, ...)
//!     [PARAM <name> [<type>] [HEADER|COOKIE [wire-name]]
//!              [DEFAULT <lit>] [GE/GT/LE/LT/MIN_LENGTH/MAX_LENGTH <n>] [PATTERN '<regex>']
//!              [MULTIPLE_OF <n>] [MIN_ITEMS/MAX_ITEMS <n>] [DESCRIPTION '<text>'] [EXAMPLE '<value>'] [DEPRECATED]
//!              [HIDDEN] ... ]
//!     [WITH (timeout_sec [=|:=] <n>|'30s', max_request_bytes [=|:=] <bytes>, stream [=|:=] true,
//!            extra [=|:=] 'forbid')]
//!     AS <select> | AS $$ [LET <name> AS] <statement>; ...; <statement> $$
//!   DROP ROUTE <name>
//!
//! HEADER binds from a request header (FastAPI Header). Default wire name is
//! the param name with underscores converted to hyphens (x_token → x-token).
//! COOKIE binds from the Cookie header (FastAPI Cookie); default wire name is
//! the param name as-is.
//! GROUP expands prefix+auth at CREATE (APIRouter-style); pattern may be relative.
//! TIMEOUT / WITH (timeout_sec) extends httplib read/write socket deadlines for
//! that request only; 0 (omit) keeps quackapi_serve defaults (30s).
ParserExtensionParseResult RouteDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	RouteStatement statement;
	if (QuackapiConsumePrefix(rest, "DROP ROUTE")) {
		auto error = QuackapiConsumeLastName(rest, "DROP ROUTE", statement.route.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		statement.drop = true;
	} else if (QuackapiConsumeCreate(rest, "ROUTE", statement.or_replace)) {
		RouteClauses clauses(rest);
		auto error = clauses.Parse();
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		statement.route = std::move(clauses.route);
	} else {
		// Not ours — let the core parser produce its own error.
		return ParserExtensionParseResult();
	}
	return QuackapiStatement<RouteStatement>::Parsed(std::move(statement));
}

//! Refuses body columns of a type that does not exist, and an EMPTY STATUS body that is not JSON.
void ValidateBodies(Connection &con, const QuackapiRoute &route) {
	if (!route.body_columns.empty()) {
		for (auto &column : QuackapiParseBodyColumns(route.body_columns)) {
			auto check = con.Prepare("SELECT NULL::" + column.type);
			if (check->HasError()) {
				throw InvalidInputException("%s: column \"%s\": %s", QuackapiBodyClause(route), column.name,
				                            check->GetErrorObject().RawMessage());
			}
		}
	}
	if (!route.empty_body.empty()) {
		// The answer goes out as application/json.
		auto json = con.Query("SELECT json_valid(?)", Value(route.empty_body));
		auto chunk = json->HasError() ? nullptr : json->Fetch();
		if (chunk && chunk->size() > 0 && !chunk->GetValue(0, 0).GetValue<bool>()) {
			throw InvalidInputException("EMPTY STATUS BODY is sent as application/json, and this is not JSON: %s",
			                            route.empty_body);
		}
	}
}

//! Load what BODY SCHEMA needs and check that the schema is JSON.
void ValidateBodySchema(Connection &con, const QuackapiRoute &route) {
	if (QuackapiSchemaNeverEnds(route.body_schema)) {
		throw InvalidInputException("BODY SCHEMA of route \"%s\" has a \"$ref\" that leads back to itself for the same "
		                            "value, so checking a body would never end",
		                            route.name);
	}
	// BODY SCHEMA depends on Query.Farm's json_schema extension on DuckDB 2.0. Resolve it
	// while creating the route, outside any request deadline, so the first
	// request cannot unexpectedly pay the installation/network cost.
	auto load = con.Query("LOAD json_schema");
	if (load->HasError()) {
		auto install = con.Query("INSTALL json_schema FROM query_farm");
		if (install->HasError()) {
			throw InvalidInputException("BODY SCHEMA requires json_schema from a registered query_farm "
			                            "repository (https://duckdb-extensions.query.farm): %s",
			                            install->GetError());
		}
		load = con.Query("LOAD json_schema FROM query_farm");
	}
	if (load->HasError()) {
		throw InvalidInputException("BODY SCHEMA requires the json_schema extension: %s", load->GetError());
	}

	// Catch malformed schema text at CREATE time rather than on the first
	// request. TRY_CAST returns NULL for invalid JSON without throwing.
	auto json_load = con.Query("LOAD json");
	if (json_load->HasError()) {
		throw InvalidInputException("BODY SCHEMA requires the json extension: %s", json_load->GetError());
	}
	auto schema_json = con.Query("SELECT TRY_CAST(? AS JSON) IS NOT NULL", Value(route.body_schema));
	if (schema_json->HasError()) {
		throw InvalidInputException("Invalid BODY SCHEMA JSON for route \"%s\": %s", route.name,
		                            schema_json->GetError());
	}
	auto chunk = schema_json->Fetch();
	if (!chunk || chunk->size() == 0 || !chunk->GetValue(0, 0).GetValue<bool>()) {
		throw InvalidInputException("Invalid BODY SCHEMA JSON for route \"%s\"", route.name);
	}
}

//! Refuses a BODY TYPE that is not JSON, names no type, or names one that DuckDB cannot read from JSON, such as BIGNUM.
//! Every request to the route would fail.
void ValidateBodyType(Connection &con, const QuackapiRoute &route) {
	auto structure = route.body_type;
	StringUtil::Trim(structure);
	if (structure.empty() || con.Query("LOAD json")->HasError()) {
		return;
	}
	const string sample = structure[0] == '{' ? "{}" : structure[0] == '[' ? "[]" : "null";
	string without_variants;
	if (QuackapiDuckdbTransformVariantLeavesAsJson(structure, without_variants)) {
		structure = without_variants;
	}
	auto result = con.Query("SELECT json_transform(?::JSON, ?::JSON)", Value(sample), Value(structure));
	if (result->HasError()) {
		throw InvalidInputException("Invalid BODY TYPE for route \"%s\": %s", route.name,
		                            result->GetErrorObject().RawMessage());
	}
}

void ValidateHandler(Connection &con, QuackapiRoute &route) {
	// An exec route (`AS $sql`) has no SQL of its own to validate: the
	// request supplies it, and each request reports its own errors.
	// $claims_* is server-bound (verified auth claims), never request SQL:
	// reject a bare one explicitly instead of relying on Prepare to fail
	// on the unbound named parameter, which is a DuckDB-version detail.
	{
		string bare = QuackapiTrim(route.handler_sql);
		if (bare.size() > 8 && bare[0] == '$' &&
		    StringUtil::StartsWith(StringUtil::Lower(bare.substr(1, 7)), "claims_")) {
			bool ident = true;
			for (idx_t i = 1; i < bare.size(); i++) {
				char c = bare[i];
				if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || (c >= '0' && c <= '9'))) {
					ident = false;
					break;
				}
			}
			if (ident) {
				throw InvalidInputException(
				    "Invalid handler SQL for route \"%s\": $claims_* is server-bound, never request SQL", route.name);
			}
		}
	}
	string exec_param;
	// Checking a handler takes a connection from the pool, which has none left if it has a hard limit by now and the
	// connections that earlier requests left waiting use it up.
	auto &kept = QuackapiState::Live(*con.context->db).KeptConnections();
	if (kept.Any()) {
		con.context->RunFunctionInTransaction([&]() { kept.CloseAll(*con.context); });
	}
	if (QuackapiScript::Is(route.handler_sql)) {
		if (route.stream) {
			throw InvalidInputException("A streamed answer needs a handler of one statement");
		}
		if (route.body_rows && route.body_columns.empty()) {
			throw InvalidInputException("A handler of several statements is checked when it is created, so BODY ARROW "
			                            "has to name the columns: BODY ARROW (id INTEGER, name VARCHAR)");
		}
		unique_ptr<QuackapiPlannedBody> body;
		if (route.body_rows) {
			body = make_uniq<QuackapiPlannedBody>(*con.context, route.body_columns);
		}
		try {
			auto description = QuackapiDescribeScript(con, QuackapiScript::Parse(route.handler_sql),
			                                          QuackapiDeclaredParams(con, route));
			QuackapiCheckReturns(route, {description.names, description.types});
		} catch (std::exception &ex) {
			throw InvalidInputException("Invalid handler SQL for route \"%s\": %s", route.name,
			                            ErrorData(ex).RawMessage());
		}
		return;
	}
	if (route.body_blob && QuackapiExecRouteParam(route.handler_sql, exec_param)) {
		throw InvalidInputException("BODY BLOB cannot supply executable SQL");
	}
	unique_ptr<QuackapiPlannedBody> body;
	if (route.body_rows) {
		if (QuackapiExecRouteParam(route.handler_sql, exec_param)) {
			throw InvalidInputException("%s cannot supply executable SQL", QuackapiBodyClause(route));
		}
		if (route.body_columns.empty()) {
			// Its columns are the client's, so until a request comes only the syntax can be checked.
			try {
				con.ExtractStatements(route.handler_sql);
			} catch (std::exception &ex) {
				throw InvalidInputException("Invalid handler SQL for route \"%s\": %s", route.name,
				                            ErrorData(ex).RawMessage());
			}
			return;
		}
		body = make_uniq<QuackapiPlannedBody>(*con.context, route.body_columns);
	}
	auto prepared = QuackapiExecRouteParam(route.handler_sql, exec_param) ? unique_ptr<PreparedStatement>()
	                                                                      : con.Prepare(route.handler_sql);
	if (prepared && prepared->HasError()) {
		throw InvalidInputException("Invalid handler SQL for route \"%s\": %s", route.name, prepared->GetError());
	}
	if (prepared && !route.returns.empty()) {
		QuackapiCheckReturns(route, QuackapiDescribeAnswer(con, route, *prepared));
	}
}

//! Refuses a CACHE that could give a wrong answer, and starts watching for changes.
void PrepareCache(ClientContext &context, Connection &con, const QuackapiRoute &route) {
	if (route.method != "GET" && route.method != "HEAD") {
		throw InvalidInputException("CACHE is for GET routes; \"%s\" is a %s route", route.name, route.method);
	}
	if (route.stream) {
		throw InvalidInputException("CACHE keeps whole answers in memory, so it cannot be used with stream := true or "
		                            "FORMAT sse");
	}
	string exec_param;
	if (QuackapiExecRouteParam(route.handler_sql, exec_param)) {
		throw InvalidInputException("CACHE cannot be used on a route that runs the SQL of its request");
	}
	if (QuackapiChangesData(route.handler_sql)) {
		throw InvalidInputException("CACHE would skip what route \"%s\" writes for every answer that it keeps",
		                            route.name);
	}
	QuackapiReplaceParameters(route.handler_sql, [&](const string &name) -> string {
		auto lower = StringUtil::Lower(name);
		if (lower == "request_id" || lower == "trace_id" || lower == "span_id") {
			throw InvalidInputException("CACHE cannot be used with $%s, which is new for every request", name);
		}
		return "$" + name;
	});
	if (route.cache_ttl_ms == 0 && QuackapiScript::Is(route.handler_sql)) {
		throw InvalidInputException(
		    "CACHE keeps an answer until the data changes, which it can tell only for a handler "
		    "that is one SELECT, not for a $$ handler. Say how old an answer may be instead, "
		    "for example CACHE TTL '30s'");
	}
	if (route.cache_ttl_ms == 0) {
		// Without a type a parameter hides the rest of the query. The first request, which has values, checks again.
		identifier_map_t<BoundParameterData> values;
		for (auto &param : route.params) {
			if (param.type.id() != LogicalTypeId::INVALID && param.type.id() != LogicalTypeId::SQLNULL) {
				values[Identifier(param.name)] = BoundParameterData(Value(param.type));
			}
		}
		auto reads = QuackapiReadSet::Of(con, route.handler_sql, values);
		if (!reads.untracked.empty()) {
			throw InvalidInputException("CACHE keeps an answer until the data changes, and for route \"%s\" a change "
			                            "could go unnoticed: %s. Say how old an answer may be instead, for example "
			                            "CACHE TTL '30s'",
			                            route.name, reads.untracked);
		}
	}
	// With a TTL too: answers under a row policy are also dropped when the data changes.
	QuackapiState::Live(*context.db).ResponseCache().WatchChanges(*context.db);
}

//! What ASYNC and IDEMPOTENT cannot be combined with. After the group, which may bring the REQUIRE.
void ValidateKeptAnswers(const QuackapiRoute &route) {
	string exec_param;
	const bool exec_route = QuackapiExecRouteParam(route.handler_sql, exec_param);
	for (auto &clause : {std::make_pair("ASYNC", !route.async_queue.empty()),
	                     std::make_pair("IDEMPOTENT", !route.idempotency_header.empty())}) {
		if (clause.second && exec_route) {
			throw InvalidInputException("%s cannot be used on a route that runs the request's SQL", clause.first);
		}
		if (clause.second && route.stream) {
			throw InvalidInputException("%s keeps the answer, so it cannot be combined with stream := true",
			                            clause.first);
		}
	}
	if (!route.async_queue.empty()) {
		// A job keeps the request's values, and runs without the request.
		for (auto &clause : {std::make_pair("CACHE", route.cache),
		                     std::make_pair("BODY ARROW, CSV, NDJSON and PARQUET", route.body_rows),
		                     std::make_pair("PAGINATE", !route.page_keys.empty())}) {
			if (clause.second) {
				throw InvalidInputException("ASYNC cannot be combined with %s", clause.first);
			}
		}
		if (QuackapiRouteReceivesFiles(route)) {
			throw InvalidInputException(
			    "ASYNC cannot be combined with PARAM FILE: the file is deleted when the request "
			    "ends, before the job runs. Keep it with quackapi_keep_file() and pass its new "
			    "path to a queue");
		}
	}
	if (route.idempotency_header.empty()) {
		return;
	}
	if (route.method == "GET" || route.method == "HEAD") {
		throw InvalidInputException("IDEMPOTENT is for POST, PUT, PATCH and DELETE; repeating a %s is harmless",
		                            route.method);
	}
	if ((route.require_auth.empty() || route.auth_optional) && !route.idempotency_shared) {
		throw InvalidInputException("IDEMPOTENT needs REQUIRE, because a key belongs to one caller and a public route "
		                            "cannot tell callers apart. IDEMPOTENT (shared_keys = true) lets anyone who knows "
		                            "a key and its request read the answer");
	}
}

} // namespace

void QuackapiCheckRouteAccess(DatabaseInstance &db, const QuackapiRoute &route) {
	// Also rejects a path that is not well formed.
	const bool has_path_params = QuackapiCheckPath(route.pattern);
	if (!route.schedule.empty() && has_path_params) {
		throw InvalidInputException("Scheduled route \"%s\" cannot have path parameters; use a parameter-free route",
		                            route.name);
	}
	string exec_param;
	if (QuackapiAuthHasTenants(db, route.require_auth) && QuackapiExecRouteParam(route.handler_sql, exec_param)) {
		throw InvalidInputException("Route \"%s\" runs its caller's SQL, which auth \"%s\" cannot keep to one tenant's "
		                            "database: SQL can open files",
		                            route.name, route.require_auth);
	}
	if (QuackapiRouteReceivesFiles(route) && QuackapiAuthSignsBody(db, route.require_auth)) {
		throw InvalidInputException("Auth \"%s\" signs the body, so it has to be read before the caller is known, and "
		                            "route \"%s\" writes the body to disk only for a known caller",
		                            route.require_auth, route.name);
	}
	ValidateKeptAnswers(route);
}

namespace {

string RouteStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (drop) {
		if (!state.DropRoute(route.name)) {
			throw InvalidInputException("Route \"%s\" does not exist", route.name);
		}
		return StringUtil::Format("Dropped route %s", route.name);
	}
	if (!route.group_name.empty()) {
		QuackapiJoinGroup(state, route);
	}
	QuackapiCheckRouteAccess(*context.db, route);
	// Validate the handler SQL now so a broken route fails at CREATE time,
	// not at first request. Do this BEFORE mutating the registry so
	// CREATE OR REPLACE does not leave a half-applied route on failure.
	QuackapiCheckConnection check(*context.db, route.require_auth);
	auto &con = *check;
	if (!route.page_keys.empty()) {
		QuackapiPaginateHandler(con, route);
	}
	case_insensitive_set_t param_names;
	for (auto &param : route.params) {
		if (!param_names.insert(param.name).second) {
			throw InvalidInputException("PARAM %s specified more than once", param.name);
		}
	}
	QuackapiResolveParams(context, route.params);
	QuackapiCheckParams(route.params);
	QuackapiResolveReturns(context, route.returns);
	{
		// Of its own, because these run SQL, and an error in it would end the transaction of a file that is loaded.
		Connection bodies(*context.db);
		if (!route.body_schema.empty()) {
			ValidateBodySchema(bodies, route);
		}
		ValidateBodies(bodies, route);
		ValidateBodyType(bodies, route);
	}
	ValidateHandler(con, route);
	if (route.cache) {
		PrepareCache(context, con, route);
	}
	if (!route.async_queue.empty()) {
		QuackapiPrepareAsyncRoute(*context.db, route);
	}
	if (!route.idempotency_header.empty()) {
		QuackapiPrepareIdempotentRoute(*context.db);
	}
	state.AddRoute(route, or_replace);
	// Jobs may have been waiting for this route.
	QuackapiState::Live(*context.db).JobSignal()->Notify();
	return StringUtil::Format("Route %s: %s %s", route.name, route.method, route.pattern);
}

} // namespace

ParserExtension RouteDdlParserExtension() {
	return QuackapiStatement<RouteStatement>::Extension<RouteDdlParse>();
}

} // namespace duckdb
