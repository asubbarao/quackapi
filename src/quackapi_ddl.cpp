#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/literal.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_ddl.hpp"
#include "quackapi_param.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

//! Parsed CREATE/DROP ROUTE statement, carried from parse to plan.
struct RouteDdlParseData : public ParserExtensionParseData {
	string action; // CREATE / DROP
	bool or_replace = false;
	QuackapiRoute route;

	unique_ptr<ParserExtensionParseData> Copy() const override {
		auto copy = make_uniq<RouteDdlParseData>();
		copy->action = action;
		copy->or_replace = or_replace;
		copy->route = route;
		return std::move(copy);
	}
	string ToString() const override {
		return action + " ROUTE " + route.name;
	}
};

//! `upper` begins with the keyword `word`, followed by whitespace or the end of input.
bool QuackapiStartsWithKeyword(const string &upper, const string &word) {
	return StringUtil::StartsWith(upper, word) &&
	       (upper.size() == word.size() || StringUtil::CharacterIsSpace(upper[word.size()]));
}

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
	switch (literal.type().id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
		break;
	default:
		throw InvalidInputException("PARAM MIN_LENGTH/MAX_LENGTH must be non-negative integers");
	}
	auto unsigned_value = literal.DefaultTryCastAs(LogicalType::UBIGINT);
	if (!unsigned_value) {
		throw InvalidInputException("PARAM MIN_LENGTH/MAX_LENGTH must be non-negative integers");
	}
	return unsigned_value->GetValue<uint64_t>();
}

bool HasRoutePathParams(const string &pattern) {
	bool found = false;
	bool rest = false;
	for (auto &segment : StringUtil::Split(pattern, '/')) {
		string name;
		if (rest && !segment.empty()) {
			throw InvalidInputException("{name:path} takes the rest of the path, so it must come last: %s", pattern);
		}
		if (!segment.empty() && QuackapiPathCapture(segment, name, rest)) {
			found = true;
		}
	}
	return found;
}

bool ValidateRouteSchedule(const string &schedule, string &error) {
	idx_t fields = 0;
	bool in_field = false;
	for (auto c : schedule) {
		if (StringUtil::CharacterIsSpace(c)) {
			in_field = false;
		} else if (!in_field) {
			fields++;
			in_field = true;
		}
	}
	if (fields != 6) {
		error = "SCHEDULE must contain exactly 6 whitespace-separated cron fields (seconds first)";
		return false;
	}
	return true;
}

//! Native LIST<STRUCT> payload for route parameter metadata across plan → exec.
//! Nullable bounds encode absence directly; no delimiters, escapes or numeric text.
const LogicalType &ParamSpecType() {
	static const auto type = LogicalType::STRUCT({{"name", LogicalType::VARCHAR},
	                                              {"type_name", LogicalType::VARCHAR},
	                                              {"has_default", LogicalType::BOOLEAN},
	                                              {"default_raw", LogicalType::VARCHAR},
	                                              {"ge", LogicalType::VARIANT()},
	                                              {"gt", LogicalType::VARIANT()},
	                                              {"le", LogicalType::VARIANT()},
	                                              {"lt", LogicalType::VARIANT()},
	                                              {"min_length", LogicalType::UBIGINT},
	                                              {"max_length", LogicalType::UBIGINT},
	                                              {"source", LogicalType::UTINYINT},
	                                              {"external_name", LogicalType::VARCHAR},
	                                              {"default_variant", LogicalType::VARIANT()},
	                                              {"pattern", LogicalType::VARCHAR}});
	return type;
}

Value ParamSpecsValue(const vector<QuackapiParamSpec> &specs) {
	vector<Value> entries;
	entries.reserve(specs.size());
	for (const auto &spec : specs) {
		entries.push_back(Value::STRUCT(
		    ParamSpecType(),
		    {Value(spec.name), Value(spec.type_name), Value::BOOLEAN(spec.has_default),
		     spec.default_is_null ? Value(LogicalType::VARCHAR) : Value(spec.default_raw),
		     spec.has_ge ? spec.ge.DefaultCastAs(LogicalType::VARIANT()) : Value(LogicalType::VARIANT()),
		     spec.has_gt ? spec.gt.DefaultCastAs(LogicalType::VARIANT()) : Value(LogicalType::VARIANT()),
		     spec.has_le ? spec.le.DefaultCastAs(LogicalType::VARIANT()) : Value(LogicalType::VARIANT()),
		     spec.has_lt ? spec.lt.DefaultCastAs(LogicalType::VARIANT()) : Value(LogicalType::VARIANT()),
		     spec.has_min_length ? Value::UBIGINT(spec.min_length) : Value(LogicalType::UBIGINT),
		     spec.has_max_length ? Value::UBIGINT(spec.max_length) : Value(LogicalType::UBIGINT),
		     Value::UTINYINT(static_cast<uint8_t>(spec.source)), Value(spec.external_name),
		     spec.has_default && !spec.default_is_null ? spec.default_variant.DefaultCastAs(LogicalType::VARIANT())
		                                               : Value(LogicalType::VARIANT()),
		     Value(spec.pattern)}));
	}
	return Value::LIST(ParamSpecType(), std::move(entries));
}

vector<QuackapiParamSpec> ParamSpecsFromValue(const Value &value) {
	vector<QuackapiParamSpec> specs;
	for (const auto &entry : ListValue::GetChildren(value)) {
		const auto &fields = StructValue::GetChildren(entry);
		QuackapiParamSpec spec;
		spec.name = fields[0].GetValue<string>();
		spec.type_name = fields[1].GetValue<string>();
		spec.has_default = fields[2].GetValue<bool>();
		spec.default_is_null = fields[3].IsNull();
		spec.default_raw = spec.default_is_null ? string() : fields[3].GetValue<string>();
		spec.has_ge = !fields[4].IsNull();
		spec.ge = spec.has_ge ? VariantValue::GetValue(fields[4]) : Value();
		spec.has_gt = !fields[5].IsNull();
		spec.gt = spec.has_gt ? VariantValue::GetValue(fields[5]) : Value();
		spec.has_le = !fields[6].IsNull();
		spec.le = spec.has_le ? VariantValue::GetValue(fields[6]) : Value();
		spec.has_lt = !fields[7].IsNull();
		spec.lt = spec.has_lt ? VariantValue::GetValue(fields[7]) : Value();
		spec.has_min_length = !fields[8].IsNull();
		spec.min_length = spec.has_min_length ? fields[8].GetValue<uint64_t>() : 0;
		spec.has_max_length = !fields[9].IsNull();
		spec.max_length = spec.has_max_length ? fields[9].GetValue<uint64_t>() : 0;
		spec.source = static_cast<QuackapiParamSource>(fields[10].GetValue<uint8_t>());
		spec.external_name = fields[11].GetValue<string>();
		spec.default_variant = fields[12].IsNull() ? Value() : VariantValue::GetValue(fields[12]);
		spec.pattern = fields[13].GetValue<string>();
		specs.push_back(std::move(spec));
	}
	return specs;
}

//! Join group.prefix + route path once at CREATE time (flat registry at runtime).
//! prefix='/api/v1' + '/items' or 'items' → '/api/v1/items'. Rejects double-prefix.
string JoinGroupPrefix(const string &prefix, const string &path) {
	if (prefix.empty() || prefix[0] != '/') {
		throw InvalidInputException("Group prefix must start with '/'");
	}
	string p = prefix;
	while (p.size() > 1 && p.back() == '/') {
		p.pop_back();
	}
	string r = path;
	if (r.empty()) {
		return p.empty() ? string("/") : p;
	}
	if (r[0] != '/') {
		r = "/" + r;
	}
	if (r == p || StringUtil::StartsWith(r, p + "/")) {
		throw InvalidInputException(
		    "Route path \"%s\" already starts with group prefix \"%s\" — omit the prefix or drop GROUP", path, prefix);
	}
	return p + r;
}

//! Parse route IO timeout seconds: 30 | '30' | '30s' | '5m' | '1h'. Max 24h.
bool ParseRouteTimeoutSec(const string &raw, int32_t &out_sec, string &err) {
	auto s = QuackapiTrim(raw);
	if (s.empty()) {
		err = "empty timeout";
		return false;
	}
	if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
		s = s.substr(1, s.size() - 2);
	}
	if (s.empty()) {
		err = "empty timeout";
		return false;
	}
	idx_t i = 0;
	if (s[i] == '-') {
		err = "timeout must be positive";
		return false;
	}
	if (i >= s.size() || !StringUtil::CharacterIsDigit(s[i])) {
		err = "timeout must start with a number";
		return false;
	}
	int64_t num = 0;
	while (i < s.size() && StringUtil::CharacterIsDigit(s[i])) {
		num = num * 10 + (s[i] - '0');
		if (num > 86400LL) {
			err = "timeout too large";
			return false;
		}
		i++;
	}
	int64_t mult = 1;
	if (i < s.size()) {
		auto unit = StringUtil::Lower(s.substr(i));
		if (unit == "s" || unit == "sec" || unit == "secs" || unit == "second" || unit == "seconds") {
			mult = 1;
		} else if (unit == "m" || unit == "min" || unit == "mins" || unit == "minute" || unit == "minutes") {
			mult = 60;
		} else if (unit == "h" || unit == "hr" || unit == "hrs" || unit == "hour" || unit == "hours") {
			mult = 3600;
		} else {
			err = "unknown timeout unit \"" + unit + "\" — use s, m, or h";
			return false;
		}
	}
	int64_t sec = num * mult;
	if (sec <= 0) {
		err = "timeout must be a positive number of seconds";
		return false;
	}
	if (sec > 86400LL) {
		err = "timeout max is 24 hours";
		return false;
	}
	out_sec = static_cast<int32_t>(sec);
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

//! Grammar:
//!   CREATE [OR REPLACE] ROUTE <name> <METHOD> '<pattern>'
//!     [STATUS <n>] [REQUIRE <auth>] [FORMAT json|ndjson|csv|parquet|arrow|binary]
//!     [ENVELOPE array|object] [EMPTY STATUS <n> [BODY '<json>']]
//!     [TIMEOUT <n>|'30s'|'5m'] [SCHEDULE '<6-field cron, seconds first>']
//!     [GROUP <name> | IN GROUP <name>]
//!     [BODY SCHEMA '<json-schema>'] [BODY TYPE '<duckdb-json-structure>']
//!     [PARAM <name> [<type>] [HEADER|COOKIE [wire-name]]
//!              [DEFAULT <lit>] [GE/GT/LE/LT/MIN_LENGTH/MAX_LENGTH <n>] ... ]
//!     [WITH (timeout_sec [=|:=] <n>|'30s', max_request_bytes [=|:=] <bytes>)]
//!     AS <select>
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
	auto q = QuackapiTrim(query);
	auto upper = StringUtil::Upper(q);

	bool or_replace = false;
	idx_t pos;
	if (StringUtil::StartsWith(upper, "CREATE ROUTE ")) {
		pos = 13;
	} else if (StringUtil::StartsWith(upper, "CREATE OR REPLACE ROUTE ")) {
		pos = 24;
		or_replace = true;
	} else if (StringUtil::StartsWith(upper, "DROP ROUTE ")) {
		auto name = QuackapiTrim(q.substr(11));
		if (name.empty() || name.find(' ') != string::npos) {
			return ParserExtensionParseResult("DROP ROUTE expects a single route name");
		}
		auto data = make_uniq<RouteDdlParseData>();
		data->action = "DROP";
		data->route.name = name;
		return ParserExtensionParseResult(std::move(data));
	} else {
		// Not ours — let the core parser produce its own error.
		return ParserExtensionParseResult();
	}

	auto rest = QuackapiTrim(q.substr(pos));

	// <name> <METHOD>
	auto first_space = rest.find(' ');
	if (first_space == string::npos) {
		return ParserExtensionParseResult("CREATE ROUTE <name> <METHOD> '<pattern>' AS <select>");
	}
	auto name = rest.substr(0, first_space);
	rest = QuackapiTrim(rest.substr(first_space));
	auto second_space = rest.find(' ');
	if (second_space == string::npos) {
		return ParserExtensionParseResult("Expected <METHOD> '<pattern>' after route name");
	}
	auto method = StringUtil::Upper(rest.substr(0, second_space));
	if (!IsHttpMethod(method)) {
		return ParserExtensionParseResult("Unknown HTTP method \"" + method +
		                                  "\" — expected GET, POST, PUT, DELETE, PATCH or HEAD");
	}
	rest = QuackapiTrim(rest.substr(second_space));

	// '<pattern>' — ungrouped routes must start with '/'; GROUP may use relative paths.
	if (rest.empty() || rest[0] != '\'') {
		return ParserExtensionParseResult("Expected quoted '<pattern>' after method");
	}
	auto pattern_end = rest.find('\'', 1);
	if (pattern_end == string::npos) {
		return ParserExtensionParseResult("Unterminated route pattern");
	}
	auto pattern = rest.substr(1, pattern_end - 1);
	if (pattern.empty()) {
		return ParserExtensionParseResult("Route pattern must not be empty");
	}
	rest = QuackapiTrim(rest.substr(pattern_end + 1));

	// Token boundary: first run of non-whitespace (spaces/tabs/newlines all OK).
	auto NextTokenEnd = [](const string &s) -> idx_t {
		idx_t i = 0;
		while (i < s.size() && !StringUtil::CharacterIsSpace(s[i])) {
			i++;
		}
		return i;
	};

	// Optional clauses: STATUS / REQUIRE / GROUP / RATE LIMIT / FORMAT / ENVELOPE / EMPTY / TIMEOUT (any order)
	int status = 200;
	string require_auth;
	string group_name;
	int rate_limit_n = 0;
	int rate_limit_per_sec = 0;
	string rate_limit_by; // empty → ip at apply time
	string response_format = "json";
	string response_envelope = "array";
	int empty_status = 0;
	string empty_body;
	int32_t timeout_sec = 0;
	int64_t max_request_bytes = 0;
	string schedule;
	bool schedule_seen = false;
	QuackapiRouteDocs docs;
	bool stream = false;
	string schedule_error;
	auto rest_upper = StringUtil::Upper(rest);
	auto TryConsumeSchedule = [&]() -> bool {
		if (!(StringUtil::StartsWith(rest_upper, "SCHEDULE") &&
		      (rest.size() == 8 || StringUtil::CharacterIsSpace(rest[8])))) {
			return false;
		}
		if (schedule_seen) {
			schedule_error = "SCHEDULE specified more than once";
			return true;
		}
		auto after_schedule = QuackapiTrim(rest.substr(8));
		if (after_schedule.empty() || after_schedule[0] != '\'') {
			schedule_error = "SCHEDULE expects a quoted 6-field cron expression (seconds first)";
			return true;
		}
		string value;
		idx_t i = 1;
		while (i < after_schedule.size()) {
			if (after_schedule[i] == '\'') {
				if (i + 1 < after_schedule.size() && after_schedule[i + 1] == '\'') {
					value += '\'';
					i += 2;
					continue;
				}
				break;
			}
			value += after_schedule[i++];
		}
		if (i >= after_schedule.size() || after_schedule[i] != '\'') {
			schedule_error = "Unterminated SCHEDULE string";
			return true;
		}
		if (!ValidateRouteSchedule(value, schedule_error)) {
			return true;
		}
		schedule = std::move(value);
		schedule_seen = true;
		rest = QuackapiTrim(after_schedule.substr(i + 1));
		rest_upper = StringUtil::Upper(rest);
		return true;
	};
	for (int clause_round = 0; clause_round < 18; clause_round++) {
		rest_upper = StringUtil::Upper(rest);
		if (TryConsumeSchedule()) {
			if (!schedule_error.empty()) {
				return ParserExtensionParseResult(schedule_error);
			}
			continue;
		}
		// [STATUS <n>]
		if (StringUtil::StartsWith(rest_upper, "STATUS") &&
		    (rest.size() == 6 || StringUtil::CharacterIsSpace(rest[6]))) {
			rest = QuackapiTrim(rest.substr(6));
			auto token_end = NextTokenEnd(rest);
			if (token_end == 0) {
				return ParserExtensionParseResult("Expected AS <select> after STATUS <n>");
			}
			status = atoi(rest.substr(0, token_end).c_str());
			if (status < 100 || status > 599) {
				return ParserExtensionParseResult("STATUS must be a valid HTTP status code");
			}
			rest = QuackapiTrim(rest.substr(token_end));
			continue;
		}
		// [RATE LIMIT <n> PER <seconds> [BY ip|token|key]]
		if (StringUtil::StartsWith(rest_upper, "RATE") && rest.size() > 4 && StringUtil::CharacterIsSpace(rest[4])) {
			string after_rate = QuackapiTrim(rest.substr(4));
			auto after_rate_u = StringUtil::Upper(after_rate);
			if (!(StringUtil::StartsWith(after_rate_u, "LIMIT") &&
			      (after_rate.size() == 5 || StringUtil::CharacterIsSpace(after_rate[5])))) {
				return ParserExtensionParseResult("Expected RATE LIMIT <n> PER <seconds>");
			}
			after_rate = QuackapiTrim(after_rate.substr(5));
			auto n_end = NextTokenEnd(after_rate);
			if (n_end == 0) {
				return ParserExtensionParseResult("RATE LIMIT expects a positive integer count");
			}
			rate_limit_n = atoi(after_rate.substr(0, n_end).c_str());
			if (rate_limit_n <= 0) {
				return ParserExtensionParseResult("RATE LIMIT count must be a positive integer");
			}
			after_rate = QuackapiTrim(after_rate.substr(n_end));
			auto after_n_u = StringUtil::Upper(after_rate);
			if (!(StringUtil::StartsWith(after_n_u, "PER") &&
			      (after_rate.size() == 3 || StringUtil::CharacterIsSpace(after_rate[3])))) {
				return ParserExtensionParseResult("Expected PER <seconds> after RATE LIMIT <n>");
			}
			after_rate = QuackapiTrim(after_rate.substr(3));
			auto per_end = NextTokenEnd(after_rate);
			if (per_end == 0) {
				return ParserExtensionParseResult("RATE LIMIT PER expects a positive seconds window");
			}
			rate_limit_per_sec = atoi(after_rate.substr(0, per_end).c_str());
			if (rate_limit_per_sec <= 0) {
				return ParserExtensionParseResult("RATE LIMIT window (PER seconds) must be positive");
			}
			after_rate = QuackapiTrim(after_rate.substr(per_end));
			// optional BY ip|token|key
			auto by_u = StringUtil::Upper(after_rate);
			if (StringUtil::StartsWith(by_u, "BY") &&
			    (after_rate.size() == 2 || StringUtil::CharacterIsSpace(after_rate[2]))) {
				after_rate = QuackapiTrim(after_rate.substr(2));
				auto by_end = NextTokenEnd(after_rate);
				if (by_end == 0) {
					return ParserExtensionParseResult("RATE LIMIT BY expects ip, token, or key");
				}
				rate_limit_by = StringUtil::Lower(after_rate.substr(0, by_end));
				if (rate_limit_by != "ip" && rate_limit_by != "token" && rate_limit_by != "key") {
					return ParserExtensionParseResult("RATE LIMIT BY must be ip, token, or key");
				}
				if (rate_limit_by == "key") {
					rate_limit_by = "token";
				}
				after_rate = QuackapiTrim(after_rate.substr(by_end));
			} else {
				rate_limit_by = "ip";
			}
			rest = after_rate;
			continue;
		}
		// [SUMMARY '...'] [DESCRIPTION '...'] [TAGS ('a', 'b')] [DEPRECATED]
		string docs_error;
		if (QuackapiTakeRouteDocs(rest, docs, docs_error)) {
			if (!docs_error.empty()) {
				return ParserExtensionParseResult(docs_error);
			}
			continue;
		}
		// [REQUIRE <auth-name>]
		if (StringUtil::StartsWith(rest_upper, "REQUIRE") &&
		    (rest.size() == 7 || StringUtil::CharacterIsSpace(rest[7]))) {
			rest = QuackapiTrim(rest.substr(7));
			auto token_end = NextTokenEnd(rest);
			if (token_end == 0) {
				return ParserExtensionParseResult("Expected AS <select> after REQUIRE <auth>");
			}
			require_auth = rest.substr(0, token_end);
			if (require_auth.empty()) {
				return ParserExtensionParseResult("REQUIRE expects an auth name");
			}
			rest = QuackapiTrim(rest.substr(token_end));
			continue;
		}
		// [FORMAT json|ndjson|csv|parquet|arrow|binary]
		if (StringUtil::StartsWith(rest_upper, "FORMAT") &&
		    (rest.size() == 6 || StringUtil::CharacterIsSpace(rest[6]))) {
			rest = QuackapiTrim(rest.substr(6));
			auto token_end = NextTokenEnd(rest);
			if (token_end == 0) {
				return ParserExtensionParseResult("FORMAT expects json, ndjson, csv, parquet, arrow, or binary");
			}
			auto fmt = StringUtil::Lower(rest.substr(0, token_end));
			// "arrows" is a friendly alias of the nanoarrow COPY format name.
			if (fmt == "arrows") {
				fmt = "arrow";
			}
			if (fmt != "json" && fmt != "ndjson" && fmt != "csv" && fmt != "parquet" && fmt != "arrow" &&
			    fmt != "binary") {
				return ParserExtensionParseResult("FORMAT must be json, ndjson, csv, parquet, arrow, or binary");
			}
			response_format = fmt;
			rest = QuackapiTrim(rest.substr(token_end));
			continue;
		}
		// [ENVELOPE array|object]
		if (StringUtil::StartsWith(rest_upper, "ENVELOPE") &&
		    (rest.size() == 8 || StringUtil::CharacterIsSpace(rest[8]))) {
			rest = QuackapiTrim(rest.substr(8));
			auto token_end = NextTokenEnd(rest);
			if (token_end == 0) {
				return ParserExtensionParseResult("ENVELOPE expects array or object");
			}
			auto env = StringUtil::Lower(rest.substr(0, token_end));
			if (env != "array" && env != "object") {
				return ParserExtensionParseResult("ENVELOPE must be array or object");
			}
			response_envelope = env;
			rest = QuackapiTrim(rest.substr(token_end));
			continue;
		}
		// [EMPTY STATUS <n> [BODY '<json>']]
		if (StringUtil::StartsWith(rest_upper, "EMPTY") &&
		    (rest.size() == 5 || StringUtil::CharacterIsSpace(rest[5]))) {
			string after_empty = QuackapiTrim(rest.substr(5));
			auto after_empty_u = StringUtil::Upper(after_empty);
			if (!(StringUtil::StartsWith(after_empty_u, "STATUS") &&
			      (after_empty.size() == 6 || StringUtil::CharacterIsSpace(after_empty[6])))) {
				return ParserExtensionParseResult("Expected EMPTY STATUS <n> [BODY '<json>']");
			}
			after_empty = QuackapiTrim(after_empty.substr(6));
			auto status_end = NextTokenEnd(after_empty);
			if (status_end == 0) {
				return ParserExtensionParseResult("EMPTY STATUS expects a valid HTTP status code");
			}
			empty_status = atoi(after_empty.substr(0, status_end).c_str());
			if (empty_status < 100 || empty_status > 599) {
				return ParserExtensionParseResult("EMPTY STATUS must be a valid HTTP status code");
			}
			after_empty = QuackapiTrim(after_empty.substr(status_end));
			auto after_status_u = StringUtil::Upper(after_empty);
			// Optional BODY '<…>' — not BODY SCHEMA/BLOB/TYPE (those clauses are separate).
			auto after_status_body_u =
			    after_empty.size() > 4 ? StringUtil::Upper(QuackapiTrim(after_empty.substr(4))) : string();
			if (StringUtil::StartsWith(after_status_u, "BODY") && after_empty.size() > 4 &&
			    StringUtil::CharacterIsSpace(after_empty[4]) &&
			    !QuackapiStartsWithKeyword(after_status_body_u, "BLOB") &&
			    !QuackapiStartsWithKeyword(after_status_body_u, "TYPE")) {
				string after_body = QuackapiTrim(after_empty.substr(4));
				auto after_body_u = StringUtil::Upper(after_body);
				if (StringUtil::StartsWith(after_body_u, "SCHEMA")) {
					return ParserExtensionParseResult("EMPTY STATUS BODY expects a quoted string, not BODY SCHEMA");
				}
				if (after_body.empty() || after_body[0] != '\'') {
					return ParserExtensionParseResult("EMPTY STATUS BODY expects a quoted string");
				}
				string body_lit;
				idx_t bi = 1;
				while (bi < after_body.size()) {
					if (after_body[bi] == '\'') {
						if (bi + 1 < after_body.size() && after_body[bi + 1] == '\'') {
							body_lit += '\'';
							bi += 2;
							continue;
						}
						break;
					}
					body_lit += after_body[bi];
					bi++;
				}
				if (bi >= after_body.size() || after_body[bi] != '\'') {
					return ParserExtensionParseResult("Unterminated EMPTY STATUS BODY string");
				}
				empty_body = body_lit;
				after_empty = QuackapiTrim(after_body.substr(bi + 1));
			}
			rest = after_empty;
			continue;
		}
		// [TIMEOUT <n>|'30s'|'5m']
		if (StringUtil::StartsWith(rest_upper, "TIMEOUT") &&
		    (rest.size() == 7 || StringUtil::CharacterIsSpace(rest[7]))) {
			rest = QuackapiTrim(rest.substr(7));
			if (rest.empty()) {
				return ParserExtensionParseResult("TIMEOUT expects a duration (e.g. 180, '3m', '30s')");
			}
			string tok;
			if (rest[0] == '\'') {
				auto endq = rest.find('\'', 1);
				if (endq == string::npos) {
					return ParserExtensionParseResult("Unterminated TIMEOUT string");
				}
				tok = rest.substr(0, endq + 1);
				rest = QuackapiTrim(rest.substr(endq + 1));
			} else {
				auto token_end = NextTokenEnd(rest);
				tok = rest.substr(0, token_end);
				rest = QuackapiTrim(rest.substr(token_end));
			}
			string terr;
			int32_t sec = 0;
			if (!ParseRouteTimeoutSec(tok, sec, terr)) {
				return ParserExtensionParseResult("TIMEOUT: " + terr);
			}
			if (timeout_sec > 0) {
				return ParserExtensionParseResult("TIMEOUT specified more than once");
			}
			timeout_sec = sec;
			continue;
		}
		// [IN GROUP <name>] or [GROUP <name>]
		if (StringUtil::StartsWith(rest_upper, "IN") && rest.size() > 2 && StringUtil::CharacterIsSpace(rest[2])) {
			string after_in = QuackapiTrim(rest.substr(2));
			auto after_upper = StringUtil::Upper(after_in);
			if (StringUtil::StartsWith(after_upper, "GROUP") &&
			    (after_in.size() == 5 || StringUtil::CharacterIsSpace(after_in[5]))) {
				after_in = QuackapiTrim(after_in.substr(5));
				auto token_end = NextTokenEnd(after_in);
				if (token_end == 0) {
					return ParserExtensionParseResult("IN GROUP expects a group name");
				}
				if (!group_name.empty()) {
					return ParserExtensionParseResult("GROUP specified more than once");
				}
				group_name = after_in.substr(0, token_end);
				rest = QuackapiTrim(after_in.substr(token_end));
				continue;
			}
		}
		if (StringUtil::StartsWith(rest_upper, "GROUP") &&
		    (rest.size() == 5 || StringUtil::CharacterIsSpace(rest[5]))) {
			rest = QuackapiTrim(rest.substr(5));
			auto token_end = NextTokenEnd(rest);
			if (token_end == 0) {
				return ParserExtensionParseResult("GROUP expects a group name");
			}
			if (!group_name.empty()) {
				return ParserExtensionParseResult("GROUP specified more than once");
			}
			group_name = rest.substr(0, token_end);
			rest = QuackapiTrim(rest.substr(token_end));
			continue;
		}
		break;
	}
	rest_upper = StringUtil::Upper(rest);

	// ENVELOPE object only applies to FORMAT json (default).
	if (response_envelope == "object" && response_format != "json") {
		return ParserExtensionParseResult("ENVELOPE object requires FORMAT json (default)");
	}

	// Ungrouped routes still require an absolute path starting with '/'.
	if (group_name.empty() && pattern[0] != '/') {
		return ParserExtensionParseResult("Route pattern must start with '/'");
	}

	// [BODY SCHEMA '<json-schema>'] / [BODY TYPE '<duckdb-json-structure>'] —
	// may appear before PARAM or after PARAM blocks. BODY TYPE is DuckDB's
	// json_transform structure syntax, not a second application-model language.
	// Returns false and sets err on syntax error; true when clause absent or consumed.
	bool body_blob = false;
	auto TryConsumeBodySchema = [&](string &err_out) -> bool {
		if (!(StringUtil::StartsWith(rest_upper, "BODY") && rest.size() > 4 && StringUtil::CharacterIsSpace(rest[4]))) {
			return true; // not present
		}
		string after_body = QuackapiTrim(rest.substr(4));
		auto after_upper = StringUtil::Upper(after_body);
		if (QuackapiStartsWithKeyword(after_upper, "BLOB")) {
			if (body_blob) {
				err_out = "BODY BLOB specified more than once";
				return false;
			}
			body_blob = true;
			rest = QuackapiTrim(after_body.substr(4));
			rest_upper = StringUtil::Upper(rest);
			return true;
		}
		bool is_schema = StringUtil::StartsWith(after_upper, "SCHEMA");
		bool is_type = StringUtil::StartsWith(after_upper, "TYPE");
		if (!is_schema && !is_type) {
			err_out = "Expected BODY BLOB, BODY SCHEMA '<json-schema>' or BODY TYPE '<duckdb-json-structure>'";
			return false;
		}
		const idx_t keyword_size = is_schema ? 6 : 4;
		const string clause_name = is_schema ? "BODY SCHEMA" : "BODY TYPE";
		if (after_body.size() == keyword_size) {
			err_out = clause_name + " expects a quoted JSON string";
			return false;
		}
		string after_schema;
		if (StringUtil::CharacterIsSpace(after_body[keyword_size])) {
			after_schema = QuackapiTrim(after_body.substr(keyword_size));
		} else if (after_body[keyword_size] == '\'') {
			after_schema = after_body.substr(keyword_size);
		} else {
			err_out = "Expected " + clause_name + " '<json>'";
			return false;
		}
		if (after_schema.empty() || after_schema[0] != '\'') {
			err_out = clause_name + " expects a quoted JSON string";
			return false;
		}
		// Quoted string with SQL '' escape.
		string schema;
		idx_t i = 1;
		while (i < after_schema.size()) {
			if (after_schema[i] == '\'') {
				if (i + 1 < after_schema.size() && after_schema[i + 1] == '\'') {
					schema += '\'';
					i += 2;
					continue;
				}
				break;
			}
			schema += after_schema[i];
			i++;
		}
		if (i >= after_schema.size() || after_schema[i] != '\'') {
			err_out = "Unterminated " + clause_name + " string";
			return false;
		}
		// Assign via outer body_schema — declared below before this lambda is called.
		// (We reassign rest/rest_upper here; body_schema set by caller using schema.)
		rest = QuackapiTrim(after_schema.substr(i + 1));
		rest_upper = StringUtil::Upper(rest);
		err_out = string(is_schema ? "\x01" : "\x02") + schema; // success marker + payload
		return true;
	};

	string body_schema;
	string body_type;
	{
		string bs_err;
		if (!TryConsumeBodySchema(bs_err)) {
			return ParserExtensionParseResult(bs_err);
		}
		if (!bs_err.empty() && bs_err[0] == '\x01') {
			body_schema = bs_err.substr(1);
		} else if (!bs_err.empty() && bs_err[0] == '\x02') {
			body_type = bs_err.substr(1);
		}
	}

	// Zero or more PARAM clauses (optional defaults + constraints).
	vector<QuackapiParamSpec> params;
	while (StringUtil::StartsWith(rest_upper, "PARAM") && (rest.size() == 5 || StringUtil::CharacterIsSpace(rest[5]))) {
		rest = QuackapiTrim(rest.substr(5));
		if (rest.empty()) {
			return ParserExtensionParseResult("PARAM expects a parameter name");
		}
		QuackapiParamSpec spec;
		auto te = NextTokenEnd(rest);
		spec.name = rest.substr(0, te);
		rest = QuackapiTrim(rest.substr(te));

		// optional type
		if (!rest.empty()) {
			spec.type_name = QuackapiTakeParamType(rest);
			if (IsParamTypeName(spec.type_name)) {
				spec.type_name = StringUtil::Upper(spec.type_name);
			}
			if (spec.type_name == "INT") {
				spec.type_name = "INTEGER";
			} else if (spec.type_name == "BOOL") {
				spec.type_name = "BOOLEAN";
			} else if (spec.type_name == "TEXT" || spec.type_name == "STRING") {
				spec.type_name = "VARCHAR";
			} else if (spec.type_name == "REAL") {
				spec.type_name = "FLOAT";
			}
		}

		// optional source: HEADER [wire-name] | COOKIE [wire-name]
		// May also appear after type or later among options.
		auto TryConsumeSource = [&]() -> bool {
			if (rest.empty()) {
				return false;
			}
			rest_upper = StringUtil::Upper(rest);
			te = NextTokenEnd(rest);
			auto key = StringUtil::Upper(rest.substr(0, te));
			if (key != "HEADER" && key != "COOKIE" && key != "QUERY") {
				return false;
			}
			if (key == "HEADER") {
				spec.source = QuackapiParamSource::HEADER;
			} else if (key == "COOKIE") {
				spec.source = QuackapiParamSource::COOKIE;
			} else {
				spec.source = QuackapiParamSource::QUERY;
			}
			rest = QuackapiTrim(rest.substr(te));
			// Optional quoted or bare wire name (not a known option keyword).
			if (!rest.empty()) {
				if (rest[0] == '\'') {
					auto endq = rest.find('\'', 1);
					if (endq == string::npos) {
						return true; // leave rest; outer will error later if needed
					}
					spec.external_name = rest.substr(1, endq - 1);
					rest = QuackapiTrim(rest.substr(endq + 1));
				} else {
					te = NextTokenEnd(rest);
					auto maybe = rest.substr(0, te);
					if (!QuackapiIsParamKeyword(maybe) && !IsParamTypeName(maybe)) {
						spec.external_name = maybe;
						rest = QuackapiTrim(rest.substr(te));
					}
				}
			}
			return true;
		};
		TryConsumeSource();

		// DEFAULT / GE / GT / LE / LT / MIN_LENGTH / MAX_LENGTH / HEADER / COOKIE
		while (!rest.empty()) {
			rest_upper = StringUtil::Upper(rest);
			if (StringUtil::StartsWith(rest_upper, "PARAM") &&
			    (rest.size() == 5 || StringUtil::CharacterIsSpace(rest[5]))) {
				break;
			}
			if (StringUtil::StartsWith(rest_upper, "BODY") && rest.size() > 4 &&
			    StringUtil::CharacterIsSpace(rest[4])) {
				break;
			}
			if (StringUtil::StartsWith(rest_upper, "AS") && rest.size() > 2 && StringUtil::CharacterIsSpace(rest[2])) {
				break;
			}
			if (StringUtil::StartsWith(rest_upper, "WITH") &&
			    (rest.size() == 4 || StringUtil::CharacterIsSpace(rest[4]) || rest[4] == '(')) {
				break;
			}
			if (StringUtil::StartsWith(rest_upper, "TIMEOUT") &&
			    (rest.size() == 7 || StringUtil::CharacterIsSpace(rest[7]))) {
				break;
			}
			if (StringUtil::StartsWith(rest_upper, "SCHEDULE") &&
			    (rest.size() == 8 || StringUtil::CharacterIsSpace(rest[8]))) {
				break;
			}
			// HEADER / COOKIE may appear after DEFAULT/constraints too.
			if (TryConsumeSource()) {
				continue;
			}
			te = NextTokenEnd(rest);
			auto key = StringUtil::Upper(rest.substr(0, te));
			string after_key = QuackapiTrim(rest.substr(te));

			if (key == "DEFAULT") {
				if (after_key.empty()) {
					return ParserExtensionParseResult("PARAM DEFAULT expects a literal or NULL");
				}
				spec.has_default = true;
				if (after_key[0] == '\'') {
					auto tokens = Parser::Tokenize(after_key);
					auto end = tokens.size() > 1 ? tokens[1].start : after_key.size();
					auto parser = Parser::GetBuiltinParser();
					auto expression = parser.ParseSingleExpression(after_key.substr(0, end));
					spec.default_raw = expression->Cast<ConstantExpression>().GetLiteral().text;
					spec.default_variant = expression->Cast<ConstantExpression>().GetLiteral().ToValue();
					spec.default_is_null = false;
					rest = QuackapiTrim(after_key.substr(end));
				} else {
					auto lit_end = NextTokenEnd(after_key);
					auto lit = after_key.substr(0, lit_end);
					rest = QuackapiTrim(after_key.substr(lit_end));
					if (StringUtil::Upper(lit) == "NULL") {
						spec.default_is_null = true;
						spec.default_raw.clear();
					} else {
						spec.default_is_null = false;
						spec.default_raw = lit;
						auto parser = Parser::GetBuiltinParser();
						auto expression = parser.ParseSingleExpression(lit);
						if (expression->GetExpressionClass() == ExpressionClass::CONSTANT) {
							spec.default_variant = expression->Cast<ConstantExpression>().GetLiteral().ToValue();
						} else {
							// Existing PARAM defaults also allow bare text; preserve
							// that as a string when it is not a SQL constant literal.
							spec.default_variant = Value(lit);
						}
					}
				}
				continue;
			}
			if (key == "PATTERN") {
				if (after_key.empty() || after_key[0] != '\'') {
					return ParserExtensionParseResult("PARAM PATTERN expects a quoted regular expression");
				}
				auto tokens = Parser::Tokenize(after_key);
				auto end = tokens.size() > 1 ? tokens[1].start : after_key.size();
				auto parser = Parser::GetBuiltinParser();
				auto expression = parser.ParseSingleExpression(after_key.substr(0, end));
				spec.pattern = expression->Cast<ConstantExpression>().GetLiteral().text;
				rest = QuackapiTrim(after_key.substr(end));
				continue;
			}
			if (key == "GE" || key == "GT" || key == "LE" || key == "LT" || key == "MIN_LENGTH" ||
			    key == "MAX_LENGTH") {
				if (after_key.empty()) {
					return ParserExtensionParseResult("PARAM " + key + " expects a number");
				}
				auto num_end = NextTokenEnd(after_key);
				if (after_key.substr(0, num_end) == "-" || after_key.substr(0, num_end) == "+") {
					auto tokens = Parser::Tokenize(after_key);
					num_end = tokens.size() > 2 ? tokens[2].start : after_key.size();
				}
				auto num = after_key.substr(0, num_end);
				rest = QuackapiTrim(after_key.substr(num_end));
				if (key == "GE") {
					spec.has_ge = true;
					spec.ge = ParseNumericParamBound(num);
				} else if (key == "GT") {
					spec.has_gt = true;
					spec.gt = ParseNumericParamBound(num);
				} else if (key == "LE") {
					spec.has_le = true;
					spec.le = ParseNumericParamBound(num);
				} else if (key == "LT") {
					spec.has_lt = true;
					spec.lt = ParseNumericParamBound(num);
				} else if (key == "MIN_LENGTH") {
					spec.has_min_length = true;
					spec.min_length = ParseLengthParamBound(num);
				} else {
					spec.has_max_length = true;
					spec.max_length = ParseLengthParamBound(num);
				}
				continue;
			}
			return ParserExtensionParseResult(
			    "Unknown PARAM option \"" + key +
			    "\" — expected HEADER, COOKIE, DEFAULT, GE, GT, LE, LT, MIN_LENGTH, MAX_LENGTH, PATTERN");
		}

		params.push_back(std::move(spec));
		rest_upper = StringUtil::Upper(rest);
	}

	// BODY SCHEMA / BODY TYPE after PARAM blocks (if not already set)
	if (body_schema.empty() || body_type.empty()) {
		string bs_err;
		if (!TryConsumeBodySchema(bs_err)) {
			return ParserExtensionParseResult(bs_err);
		}
		if (!bs_err.empty() && bs_err[0] == '\x01') {
			body_schema = bs_err.substr(1);
		} else if (!bs_err.empty() && bs_err[0] == '\x02') {
			body_type = bs_err.substr(1);
		}
	}

	if (body_blob && (!body_schema.empty() || !body_type.empty())) {
		return ParserExtensionParseResult("BODY BLOB cannot be combined with BODY TYPE or BODY SCHEMA");
	}
	if (body_blob && method != "POST" && method != "PUT" && method != "PATCH") {
		return ParserExtensionParseResult("BODY BLOB requires POST, PUT or PATCH");
	}
	for (auto &param : params) {
		if (body_blob && StringUtil::CIEquals(param.name, "body")) {
			return ParserExtensionParseResult("BODY BLOB reserves $body; PARAM body is not allowed");
		}
	}
	if (body_blob) {
		for (auto &segment : StringUtil::Split(pattern, '/')) {
			string name;
			bool rest_of_path;
			if (QuackapiPathCapture(segment, name, rest_of_path) && StringUtil::CIEquals(name, "body")) {
				return ParserExtensionParseResult("BODY BLOB reserves $body; a path capture named body is not allowed");
			}
		}
	}

	// SCHEDULE may also follow PARAM/BODY clauses.
	rest_upper = StringUtil::Upper(rest);
	if (TryConsumeSchedule()) {
		if (!schedule_error.empty()) {
			return ParserExtensionParseResult(schedule_error);
		}
	}

	// Optional late TIMEOUT (after PARAM / BODY SCHEMA)
	rest_upper = StringUtil::Upper(rest);
	if (StringUtil::StartsWith(rest_upper, "TIMEOUT") && (rest.size() == 7 || StringUtil::CharacterIsSpace(rest[7]))) {
		rest = QuackapiTrim(rest.substr(7));
		if (rest.empty()) {
			return ParserExtensionParseResult("TIMEOUT expects a duration (e.g. 180, '3m', '30s')");
		}
		string tok;
		if (rest[0] == '\'') {
			auto endq = rest.find('\'', 1);
			if (endq == string::npos) {
				return ParserExtensionParseResult("Unterminated TIMEOUT string");
			}
			tok = rest.substr(0, endq + 1);
			rest = QuackapiTrim(rest.substr(endq + 1));
		} else {
			auto token_end = NextTokenEnd(rest);
			tok = rest.substr(0, token_end);
			rest = QuackapiTrim(rest.substr(token_end));
		}
		string terr;
		int32_t sec = 0;
		if (!ParseRouteTimeoutSec(tok, sec, terr)) {
			return ParserExtensionParseResult("TIMEOUT: " + terr);
		}
		if (timeout_sec > 0) {
			return ParserExtensionParseResult("TIMEOUT specified more than once");
		}
		timeout_sec = sec;
		rest_upper = StringUtil::Upper(rest);
	}

	// [WITH (timeout_sec [=|:=] <n>|'30s', max_request_bytes := <bytes>)] — before AS
	if (StringUtil::StartsWith(rest_upper, "WITH") &&
	    (rest.size() == 4 || StringUtil::CharacterIsSpace(rest[4]) || rest[4] == '(')) {
		rest = QuackapiTrim(rest.substr(4));
		if (rest.empty() || rest[0] != '(') {
			return ParserExtensionParseResult("Expected WITH (timeout_sec := <n>)");
		}
		auto close = rest.find(')');
		if (close == string::npos) {
			return ParserExtensionParseResult("Unterminated WITH (...) options");
		}
		auto inner = QuackapiTrim(rest.substr(1, close - 1));
		rest = QuackapiTrim(rest.substr(close + 1));
		if (inner.empty()) {
			return ParserExtensionParseResult("WITH (...) is empty — expected timeout_sec or max_request_bytes");
		}
		// Split on commas; options remain independently optional.
		idx_t part_start = 0;
		while (part_start <= inner.size()) {
			idx_t comma = inner.find(',', part_start);
			auto part = QuackapiTrim(comma == string::npos ? inner.substr(part_start)
			                                               : inner.substr(part_start, comma - part_start));
			if (!part.empty()) {
				auto eq = part.find(":=");
				idx_t sep_len = 2;
				if (eq == string::npos) {
					eq = part.find('=');
					sep_len = 1;
				}
				if (eq == string::npos) {
					return ParserExtensionParseResult("WITH option must be timeout_sec or max_request_bytes — got \"" +
					                                  part + "\"");
				}
				auto key = StringUtil::Lower(QuackapiTrim(part.substr(0, eq)));
				auto val = QuackapiTrim(part.substr(eq + sep_len));
				if (key == "timeout_sec" || key == "timeout") {
					string terr;
					int32_t sec = 0;
					if (!ParseRouteTimeoutSec(val, sec, terr)) {
						return ParserExtensionParseResult("timeout_sec: " + terr);
					}
					if (timeout_sec > 0) {
						return ParserExtensionParseResult("TIMEOUT / timeout_sec specified more than once");
					}
					timeout_sec = sec;
				} else if (key == "max_request_bytes") {
					string bytes_error;
					int64_t bytes = 0;
					if (!ParseRouteRequestBytes(val, bytes, bytes_error)) {
						return ParserExtensionParseResult("max_request_bytes: " + bytes_error);
					}
					if (max_request_bytes > 0) {
						return ParserExtensionParseResult("max_request_bytes specified more than once");
					}
					max_request_bytes = bytes;
				} else if (key == "stream") {
					auto flag = StringUtil::Lower(val);
					if (flag != "true" && flag != "false") {
						return ParserExtensionParseResult("stream must be true or false");
					}
					stream = flag == "true";
					if (stream && response_format != "csv" && response_format != "ndjson") {
						return ParserExtensionParseResult("stream := true needs FORMAT csv or FORMAT ndjson");
					}
				} else {
					return ParserExtensionParseResult("Unknown WITH option \"" + key +
					                                  "\" — expected timeout_sec, max_request_bytes or stream");
				}
			}
			if (comma == string::npos) {
				break;
			}
			part_start = comma + 1;
		}
		rest_upper = StringUtil::Upper(rest);
	}

	// AS <select> — any whitespace (spaces/tabs/newlines) after AS is accepted.
	// "AS SELECT …" and "AS\nSELECT …" are both valid; bare "AS" is not.
	if (!(StringUtil::StartsWith(rest_upper, "AS") && rest.size() > 2 && StringUtil::CharacterIsSpace(rest[2]))) {
		return ParserExtensionParseResult("Expected AS <select> in CREATE ROUTE");
	}
	auto handler = QuackapiTrim(rest.substr(2));
	if (handler.empty()) {
		return ParserExtensionParseResult("Empty handler after AS");
	}

	auto data = make_uniq<RouteDdlParseData>();
	data->action = "CREATE";
	data->or_replace = or_replace;
	data->route.name = name;
	data->route.method = method;
	data->route.pattern = pattern;
	data->route.handler_sql = handler;
	data->route.status = status;
	data->route.require_auth = require_auth;
	data->route.params = std::move(params);
	data->route.body_schema = std::move(body_schema);
	data->route.body_type = std::move(body_type);
	data->route.body_blob = body_blob;
	data->route.group_name = group_name;
	data->route.rate_limit_n = rate_limit_n;
	data->route.rate_limit_per_sec = rate_limit_per_sec;
	data->route.rate_limit_by = rate_limit_by.empty() && rate_limit_n > 0 ? string("ip") : rate_limit_by;
	data->route.response_format = response_format;
	data->route.response_envelope = response_envelope;
	data->route.empty_status = empty_status;
	data->route.empty_body = empty_body;
	data->route.timeout_sec = timeout_sec;
	data->route.max_request_bytes = max_request_bytes;
	data->route.schedule = schedule;
	data->route.docs = std::move(docs);
	data->route.stream = stream;
	return ParserExtensionParseResult(std::move(data));
}

//! Execution target for the planned DDL. All side effects happen here, at
//! execution time — plan/bind must not touch the registry (or run SQL: the
//! binder holds the ClientContext lock).
struct ApplyRouteBindData : public TableFunctionData {
	string action;
	bool or_replace = false;
	QuackapiRoute route;
	bool finished = false;
};

unique_ptr<FunctionData> ApplyRouteBind(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind_data = make_uniq<ApplyRouteBindData>();
	bind_data->action = input.inputs[0].GetValue<string>();
	bind_data->or_replace = input.inputs[1].GetValue<bool>();
	bind_data->route.name = input.inputs[2].GetValue<string>();
	bind_data->route.method = input.inputs[3].GetValue<string>();
	bind_data->route.pattern = input.inputs[4].GetValue<string>();
	bind_data->route.handler_sql = input.inputs[5].GetValue<string>();
	bind_data->route.status = input.inputs[6].GetValue<int32_t>();
	bind_data->route.require_auth = input.inputs[7].GetValue<string>();
	if (input.inputs.size() > 8 && !input.inputs[8].IsNull()) {
		bind_data->route.params = ParamSpecsFromValue(input.inputs[8]);
		QuackapiResolveParams(context, bind_data->route.params);
	}
	if (input.inputs.size() > 9 && !input.inputs[9].IsNull()) {
		bind_data->route.body_schema = input.inputs[9].GetValue<string>();
	}
	if (input.inputs.size() > 19 && !input.inputs[19].IsNull()) {
		bind_data->route.body_type = input.inputs[19].GetValue<string>();
	}
	if (input.inputs.size() > 10 && !input.inputs[10].IsNull()) {
		bind_data->route.group_name = input.inputs[10].GetValue<string>();
	}
	if (input.inputs.size() > 11 && !input.inputs[11].IsNull()) {
		bind_data->route.rate_limit_n = input.inputs[11].GetValue<int32_t>();
	}
	if (input.inputs.size() > 12 && !input.inputs[12].IsNull()) {
		bind_data->route.rate_limit_per_sec = input.inputs[12].GetValue<int32_t>();
	}
	if (input.inputs.size() > 13 && !input.inputs[13].IsNull()) {
		bind_data->route.rate_limit_by = input.inputs[13].GetValue<string>();
	}
	if (input.inputs.size() > 14 && !input.inputs[14].IsNull()) {
		auto fmt = StringUtil::Lower(input.inputs[14].GetValue<string>());
		if (fmt.empty()) {
			fmt = "json";
		}
		bind_data->route.response_format = fmt;
	}
	if (input.inputs.size() > 15 && !input.inputs[15].IsNull()) {
		auto env = StringUtil::Lower(input.inputs[15].GetValue<string>());
		if (env.empty()) {
			env = "array";
		}
		bind_data->route.response_envelope = env;
	}
	if (input.inputs.size() > 16 && !input.inputs[16].IsNull()) {
		bind_data->route.empty_status = input.inputs[16].GetValue<int32_t>();
	}
	if (input.inputs.size() > 17 && !input.inputs[17].IsNull()) {
		bind_data->route.empty_body = input.inputs[17].GetValue<string>();
	}
	if (input.inputs.size() > 18 && !input.inputs[18].IsNull()) {
		bind_data->route.timeout_sec = input.inputs[18].GetValue<int32_t>();
	}
	if (input.inputs.size() > 20 && !input.inputs[20].IsNull()) {
		bind_data->route.schedule = input.inputs[20].GetValue<string>();
	}
	if (input.inputs.size() > 21 && !input.inputs[21].IsNull()) {
		bind_data->route.max_request_bytes = input.inputs[21].GetValue<int64_t>();
	}
	if (input.inputs.size() > 22 && !input.inputs[22].IsNull()) {
		bind_data->route.body_blob = input.inputs[22].GetValue<bool>();
	}
	if (input.inputs.size() > 23 && !input.inputs[23].IsNull()) {
		bind_data->route.docs = QuackapiRouteDocsFromValue(input.inputs[23]);
	}
	if (input.inputs.size() > 24 && !input.inputs[24].IsNull()) {
		bind_data->route.stream = input.inputs[24].GetValue<bool>();
	}
	BindStatusColumn(return_types, names);
	return std::move(bind_data);
}

void ApplyRouteExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<ApplyRouteBindData>();
	if (bind_data.finished) {
		return;
	}
	auto &state = QuackapiState::Get(*context.db);
	string message;
	if (bind_data.action == "CREATE") {
		// Expand GROUP prefix / default auth / tags before registry insert.
		// Runtime MatchPattern stays absolute — no request-time rewrite.
		if (!bind_data.route.group_name.empty()) {
			QuackapiGroup group;
			if (!state.GetGroup(bind_data.route.group_name, group)) {
				throw InvalidInputException("Group \"%s\" does not exist", bind_data.route.group_name);
			}
			bind_data.route.pattern = JoinGroupPrefix(group.prefix, bind_data.route.pattern);
			if (bind_data.route.require_auth.empty() && !group.require_auth.empty()) {
				bind_data.route.require_auth = group.require_auth;
			}
			if (bind_data.route.docs.tags.empty() && !group.tags.empty()) {
				bind_data.route.docs.tags = group.tags;
			}
			// policy seam: group.policy reserved for future shared policy; unused in v1.
		} else if (bind_data.route.pattern.empty() || bind_data.route.pattern[0] != '/') {
			throw InvalidInputException("Route pattern must start with '/'");
		}
		// Also rejects a path that is not well formed.
		const bool has_path_params = HasRoutePathParams(bind_data.route.pattern);
		if (!bind_data.route.schedule.empty() && has_path_params) {
			throw InvalidInputException(
			    "Scheduled route \"%s\" cannot have path parameters; use a parameter-free route", bind_data.route.name);
		}
		// Validate the handler SQL now so a broken route fails at CREATE time,
		// not at first request. Do this BEFORE mutating the registry so
		// CREATE OR REPLACE does not leave a half-applied route on failure.
		{
			Connection con(*context.db);
			if (!bind_data.route.body_schema.empty()) {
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
				auto schema_json =
				    con.Query("SELECT TRY_CAST(? AS JSON) IS NOT NULL", Value(bind_data.route.body_schema));
				if (schema_json->HasError()) {
					throw InvalidInputException("Invalid BODY SCHEMA JSON for route \"%s\": %s", bind_data.route.name,
					                            schema_json->GetError());
				}
				auto chunk = schema_json->Fetch();
				if (!chunk || chunk->size() == 0 || !chunk->GetValue(0, 0).GetValue<bool>()) {
					throw InvalidInputException("Invalid BODY SCHEMA JSON for route \"%s\"", bind_data.route.name);
				}
			}
			// An exec route (`AS $sql`) has no SQL of its own to validate: the
			// request supplies it, and each request reports its own errors.
			// $claims_* is server-bound (verified auth claims), never request SQL:
			// reject a bare one explicitly instead of relying on Prepare to fail
			// on the unbound named parameter, which is a DuckDB-version detail.
			{
				string bare = QuackapiTrim(bind_data.route.handler_sql);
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
						    "Invalid handler SQL for route \"%s\": $claims_* is server-bound, never request SQL",
						    bind_data.route.name);
					}
				}
			}
			string exec_param;
			if (bind_data.route.body_blob && QuackapiExecRouteParam(bind_data.route.handler_sql, exec_param)) {
				throw InvalidInputException("BODY BLOB cannot supply executable SQL");
			}
			auto prepared = QuackapiExecRouteParam(bind_data.route.handler_sql, exec_param)
			                    ? unique_ptr<PreparedStatement>()
			                    : con.Prepare(bind_data.route.handler_sql);
			if (prepared && prepared->HasError()) {
				throw InvalidInputException("Invalid handler SQL for route \"%s\": %s", bind_data.route.name,
				                            prepared->GetError());
			}
		}
		state.AddRoute(bind_data.route, bind_data.or_replace);
		message = StringUtil::Format("Route %s: %s %s", bind_data.route.name, bind_data.route.method,
		                             bind_data.route.pattern);
	} else {
		if (state.DropRoute(bind_data.route.name)) {
			message = StringUtil::Format("Dropped route %s", bind_data.route.name);
		} else {
			throw InvalidInputException("Route \"%s\" does not exist", bind_data.route.name);
		}
	}
	EmitOneShotStatus(output, bind_data.finished, message);
}

TableFunction MakeApplyRouteFunction() {
	// action, or_replace, name, method, pattern, handler, status, require_auth,
	// params (LIST<STRUCT>), body_schema, group_name, rate_n, rate_per, rate_by, format,
	// envelope, empty_status, empty_body, timeout_sec, body_type, schedule, max_request_bytes, body_blob,
	// docs, stream
	return MakeApplyDdlFunction("quackapi_apply_route",
	                            {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::VARCHAR,
	                             LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                             LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::LIST(ParamSpecType()),
	                             LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER,
	                             LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                             LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
	                             LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                             LogicalType::BIGINT,  LogicalType::BOOLEAN, QuackapiRouteDocsType(),
	                             LogicalType::BOOLEAN},
	                            ApplyRouteExec, ApplyRouteBind);
}

ParserExtensionPlanResult RouteDdlPlan(ParserExtensionInfo *, ClientContext &,
                                       unique_ptr<ParserExtensionParseData> parse_data) {
	auto &data = static_cast<RouteDdlParseData &>(*parse_data);
	ParserExtensionPlanResult result;
	result.function = MakeApplyRouteFunction();
	result.parameters.push_back(Value(data.action));
	result.parameters.push_back(Value::BOOLEAN(data.or_replace));
	result.parameters.push_back(Value(data.route.name));
	result.parameters.push_back(Value(data.route.method));
	result.parameters.push_back(Value(data.route.pattern));
	result.parameters.push_back(Value(data.route.handler_sql));
	result.parameters.push_back(Value::INTEGER(data.route.status));
	result.parameters.push_back(Value(data.route.require_auth));
	result.parameters.push_back(ParamSpecsValue(data.route.params));
	result.parameters.push_back(Value(data.route.body_schema));
	result.parameters.push_back(Value(data.route.group_name));
	result.parameters.push_back(Value::INTEGER(data.route.rate_limit_n));
	result.parameters.push_back(Value::INTEGER(data.route.rate_limit_per_sec));
	result.parameters.push_back(Value(data.route.rate_limit_by));
	result.parameters.push_back(Value(data.route.response_format.empty() ? "json" : data.route.response_format));
	result.parameters.push_back(Value(data.route.response_envelope.empty() ? "array" : data.route.response_envelope));
	result.parameters.push_back(Value::INTEGER(data.route.empty_status));
	result.parameters.push_back(Value(data.route.empty_body));
	result.parameters.push_back(Value::INTEGER(data.route.timeout_sec));
	result.parameters.push_back(Value(data.route.body_type));
	result.parameters.push_back(Value(data.route.schedule));
	result.parameters.push_back(Value::BIGINT(data.route.max_request_bytes));
	result.parameters.push_back(Value::BOOLEAN(data.route.body_blob));
	result.parameters.push_back(QuackapiRouteDocsValue(data.route.docs));
	result.parameters.push_back(Value::BOOLEAN(data.route.stream));
	FinishDdlPlan(result);
	return result;
}

//===--------------------------------------------------------------------===//
// CREATE [OR REPLACE] GROUP / DROP GROUP
//===--------------------------------------------------------------------===//

struct GroupDdlParseData : public ParserExtensionParseData {
	string action; // CREATE / DROP
	bool or_replace = false;
	QuackapiGroup group;

	unique_ptr<ParserExtensionParseData> Copy() const override {
		auto copy = make_uniq<GroupDdlParseData>();
		copy->action = action;
		copy->or_replace = or_replace;
		copy->group = group;
		return std::move(copy);
	}
	string ToString() const override {
		return action + " GROUP " + group.name;
	}
};

//! Parse a single quoted SQL string starting at s[0]=='\''; advances *end past close.
bool ParseQuotedString(const string &s, idx_t start, string &out, idx_t &end) {
	if (start >= s.size() || s[start] != '\'') {
		return false;
	}
	string result;
	idx_t i = start + 1;
	while (i < s.size()) {
		if (s[i] == '\'') {
			if (i + 1 < s.size() && s[i + 1] == '\'') {
				result += '\'';
				i += 2;
				continue;
			}
			out = result;
			end = i + 1;
			return true;
		}
		result += s[i];
		i++;
	}
	return false;
}

//! Grammar:
//!   CREATE [OR REPLACE] [API] GROUP <name> WITH (
//!     prefix='/abs', [auth=<name>|require=<name>], [tags='csv'], [policy=<name>]
//!   )
//!   DROP [API] GROUP <name>
//!
//! Also accepts positional-ish keywords without WITH for SPEC compatibility:
//!   CREATE API GROUP <name> PREFIX '/p' [TAGS 't'] [REQUIRE <auth>]
ParserExtensionParseResult GroupDdlParse(ParserExtensionInfo *, const string &query) {
	auto q = QuackapiTrim(query);
	auto upper = StringUtil::Upper(q);

	bool or_replace = false;
	idx_t pos = 0;
	bool matched = false;

	// DROP forms
	if (StringUtil::StartsWith(upper, "DROP API GROUP ")) {
		auto name = QuackapiTrim(q.substr(15));
		if (name.empty() || name.find(' ') != string::npos) {
			return ParserExtensionParseResult("DROP API GROUP expects a single group name");
		}
		auto data = make_uniq<GroupDdlParseData>();
		data->action = "DROP";
		data->group.name = name;
		return ParserExtensionParseResult(std::move(data));
	}
	if (StringUtil::StartsWith(upper, "DROP GROUP ")) {
		auto name = QuackapiTrim(q.substr(11));
		if (name.empty() || name.find(' ') != string::npos) {
			return ParserExtensionParseResult("DROP GROUP expects a single group name");
		}
		auto data = make_uniq<GroupDdlParseData>();
		data->action = "DROP";
		data->group.name = name;
		return ParserExtensionParseResult(std::move(data));
	}

	// CREATE forms
	if (StringUtil::StartsWith(upper, "CREATE OR REPLACE API GROUP ")) {
		pos = 28;
		or_replace = true;
		matched = true;
	} else if (StringUtil::StartsWith(upper, "CREATE OR REPLACE GROUP ")) {
		pos = 24;
		or_replace = true;
		matched = true;
	} else if (StringUtil::StartsWith(upper, "CREATE API GROUP ")) {
		pos = 17;
		matched = true;
	} else if (StringUtil::StartsWith(upper, "CREATE GROUP ")) {
		pos = 13;
		matched = true;
	}
	if (!matched) {
		return ParserExtensionParseResult();
	}

	auto rest = QuackapiTrim(q.substr(pos));
	auto first_space = rest.find(' ');
	if (first_space == string::npos) {
		// bare name only is invalid
		if (rest.empty()) {
			return ParserExtensionParseResult("CREATE GROUP <name> WITH (prefix='...', ...)");
		}
		// name with no options
		return ParserExtensionParseResult("CREATE GROUP requires WITH (prefix='...') or PREFIX '...'");
	}
	// name may be followed by WITH or PREFIX
	string name;
	{
		// take first token as name
		idx_t i = 0;
		while (i < rest.size() && !StringUtil::CharacterIsSpace(rest[i])) {
			i++;
		}
		name = rest.substr(0, i);
		rest = QuackapiTrim(rest.substr(i));
	}
	if (name.empty()) {
		return ParserExtensionParseResult("CREATE GROUP expects a group name");
	}

	QuackapiGroup group;
	group.name = name;
	auto rest_upper = StringUtil::Upper(rest);

	auto NextTokenEnd = [](const string &s) -> idx_t {
		idx_t i = 0;
		while (i < s.size() && !StringUtil::CharacterIsSpace(s[i])) {
			i++;
		}
		return i;
	};

	if (StringUtil::StartsWith(rest_upper, "WITH")) {
		rest = QuackapiTrim(rest.substr(4));
		if (rest.empty() || rest[0] != '(') {
			return ParserExtensionParseResult("Expected WITH (prefix='...', ...)");
		}
		auto close = rest.rfind(')');
		if (close == string::npos) {
			return ParserExtensionParseResult("Unterminated WITH (...) options");
		}
		auto opts = QuackapiTrim(rest.substr(1, close - 1));
		rest = QuackapiTrim(rest.substr(close + 1));
		if (!rest.empty()) {
			return ParserExtensionParseResult("Unexpected tokens after GROUP WITH (...)");
		}
		// Parse comma-separated key=value
		idx_t oi = 0;
		bool have_prefix = false;
		while (oi < opts.size()) {
			while (oi < opts.size() && (StringUtil::CharacterIsSpace(opts[oi]) || opts[oi] == ',')) {
				oi++;
			}
			if (oi >= opts.size()) {
				break;
			}
			// key
			idx_t key_start = oi;
			while (oi < opts.size() && !StringUtil::CharacterIsSpace(opts[oi]) && opts[oi] != '=' && opts[oi] != ',') {
				oi++;
			}
			auto key = StringUtil::Lower(opts.substr(key_start, oi - key_start));
			while (oi < opts.size() && StringUtil::CharacterIsSpace(opts[oi])) {
				oi++;
			}
			if (oi >= opts.size() || opts[oi] != '=') {
				return ParserExtensionParseResult("GROUP option \"" + key + "\" expects =value");
			}
			oi++; // =
			while (oi < opts.size() && StringUtil::CharacterIsSpace(opts[oi])) {
				oi++;
			}
			if (oi >= opts.size()) {
				return ParserExtensionParseResult("GROUP option \"" + key + "\" expects a value");
			}
			string value;
			if (opts[oi] == '\'') {
				idx_t end = 0;
				if (!ParseQuotedString(opts, oi, value, end)) {
					return ParserExtensionParseResult("Unterminated quoted value for " + key);
				}
				oi = end;
			} else {
				idx_t vstart = oi;
				while (oi < opts.size() && opts[oi] != ',' && !StringUtil::CharacterIsSpace(opts[oi])) {
					oi++;
				}
				value = opts.substr(vstart, oi - vstart);
			}
			if (key == "prefix") {
				if (value.empty() || value[0] != '/') {
					return ParserExtensionParseResult("GROUP prefix must start with '/'");
				}
				group.prefix = value;
				have_prefix = true;
			} else if (key == "auth" || key == "require" || key == "require_auth") {
				group.require_auth = value;
			} else if (key == "tags") {
				group.tags = value;
			} else if (key == "policy") {
				// Seam for future shared policy; stored, unused at request time in v1.
				group.policy = value;
			} else {
				return ParserExtensionParseResult("Unknown GROUP option \"" + key +
				                                  "\" — expected prefix, auth, tags, policy");
			}
		}
		if (!have_prefix) {
			return ParserExtensionParseResult("CREATE GROUP requires prefix='/...'");
		}
	} else if (StringUtil::StartsWith(rest_upper, "PREFIX")) {
		// SPEC form: PREFIX '/p' [TAGS 't'] [REQUIRE auth]
		rest = QuackapiTrim(rest.substr(6));
		if (rest.empty() || rest[0] != '\'') {
			return ParserExtensionParseResult("PREFIX expects a quoted path");
		}
		idx_t end = 0;
		if (!ParseQuotedString(rest, 0, group.prefix, end)) {
			return ParserExtensionParseResult("Unterminated PREFIX string");
		}
		if (group.prefix.empty() || group.prefix[0] != '/') {
			return ParserExtensionParseResult("GROUP prefix must start with '/'");
		}
		rest = QuackapiTrim(rest.substr(end));
		while (!rest.empty()) {
			rest_upper = StringUtil::Upper(rest);
			if (StringUtil::StartsWith(rest_upper, "TAGS") &&
			    (rest.size() == 4 || StringUtil::CharacterIsSpace(rest[4]))) {
				rest = QuackapiTrim(rest.substr(4));
				if (rest.empty() || rest[0] != '\'') {
					return ParserExtensionParseResult("TAGS expects a quoted string");
				}
				idx_t tend = 0;
				if (!ParseQuotedString(rest, 0, group.tags, tend)) {
					return ParserExtensionParseResult("Unterminated TAGS string");
				}
				rest = QuackapiTrim(rest.substr(tend));
				continue;
			}
			if (StringUtil::StartsWith(rest_upper, "REQUIRE") &&
			    (rest.size() == 7 || StringUtil::CharacterIsSpace(rest[7]))) {
				rest = QuackapiTrim(rest.substr(7));
				auto te = NextTokenEnd(rest);
				if (te == 0) {
					return ParserExtensionParseResult("REQUIRE expects an auth name");
				}
				group.require_auth = rest.substr(0, te);
				rest = QuackapiTrim(rest.substr(te));
				continue;
			}
			return ParserExtensionParseResult("Unexpected token in CREATE GROUP — expected TAGS or REQUIRE");
		}
	} else {
		return ParserExtensionParseResult("CREATE GROUP requires WITH (prefix='...') or PREFIX '...'");
	}

	auto data = make_uniq<GroupDdlParseData>();
	data->action = "CREATE";
	data->or_replace = or_replace;
	data->group = group;
	return ParserExtensionParseResult(std::move(data));
}

struct ApplyGroupBindData : public TableFunctionData {
	string action;
	bool or_replace = false;
	QuackapiGroup group;
	bool finished = false;
};

unique_ptr<FunctionData> ApplyGroupBind(ClientContext &, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind_data = make_uniq<ApplyGroupBindData>();
	bind_data->action = input.inputs[0].GetValue<string>();
	bind_data->or_replace = input.inputs[1].GetValue<bool>();
	bind_data->group.name = input.inputs[2].GetValue<string>();
	bind_data->group.prefix = input.inputs[3].GetValue<string>();
	bind_data->group.require_auth = input.inputs[4].GetValue<string>();
	bind_data->group.tags = input.inputs[5].GetValue<string>();
	bind_data->group.policy = input.inputs[6].GetValue<string>();
	BindStatusColumn(return_types, names);
	return std::move(bind_data);
}

void ApplyGroupExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &bind_data = data_p.bind_data->CastNoConst<ApplyGroupBindData>();
	if (bind_data.finished) {
		return;
	}
	auto &state = QuackapiState::Get(*context.db);
	string message;
	if (bind_data.action == "CREATE") {
		if (bind_data.group.prefix.empty() || bind_data.group.prefix[0] != '/') {
			throw InvalidInputException("Group prefix must start with '/'");
		}
		state.AddGroup(bind_data.group, bind_data.or_replace);
		message = StringUtil::Format("Group %s: %s", bind_data.group.name, bind_data.group.prefix);
	} else {
		if (state.DropGroup(bind_data.group.name)) {
			message = StringUtil::Format("Dropped group %s", bind_data.group.name);
		} else {
			throw InvalidInputException("Group \"%s\" does not exist", bind_data.group.name);
		}
	}
	EmitOneShotStatus(output, bind_data.finished, message);
}

TableFunction MakeApplyGroupFunction() {
	return MakeApplyDdlFunction("quackapi_apply_group",
	                            {LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                             LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                            ApplyGroupExec, ApplyGroupBind);
}

ParserExtensionPlanResult GroupDdlPlan(ParserExtensionInfo *, ClientContext &,
                                       unique_ptr<ParserExtensionParseData> parse_data) {
	auto &data = static_cast<GroupDdlParseData &>(*parse_data);
	ParserExtensionPlanResult result;
	result.function = MakeApplyGroupFunction();
	result.parameters.push_back(Value(data.action));
	result.parameters.push_back(Value::BOOLEAN(data.or_replace));
	result.parameters.push_back(Value(data.group.name));
	result.parameters.push_back(Value(data.group.prefix));
	result.parameters.push_back(Value(data.group.require_auth));
	result.parameters.push_back(Value(data.group.tags));
	result.parameters.push_back(Value(data.group.policy));
	FinishDdlPlan(result);
	return result;
}

//===--------------------------------------------------------------------===//
// quackapi_groups() — name, prefix, require_auth, tags, members
//===--------------------------------------------------------------------===//

struct GroupsBindData : public TableFunctionData {};

struct GroupsGlobalState : public GlobalTableFunctionState {
	vector<QuackapiGroup> groups;
	vector<QuackapiRoute> routes;
	idx_t offset = 0;
};

unique_ptr<FunctionData> GroupsBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                    vector<Identifier> &names) {
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("name");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("prefix");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("require_auth");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("tags");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("members");
	return make_uniq<GroupsBindData>();
}

unique_ptr<GlobalTableFunctionState> GroupsInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<GroupsGlobalState>();
	auto &qa = QuackapiState::Get(*context.db);
	state->groups = qa.SnapshotGroups();
	state->routes = qa.SnapshotRoutes();
	return std::move(state);
}

void GroupsExec(ClientContext &, TableFunctionInput &data_p, DataChunk &output) {
	auto &state = data_p.global_state->Cast<GroupsGlobalState>();
	idx_t row = 0;
	while (state.offset < state.groups.size() && row < STANDARD_VECTOR_SIZE) {
		auto &g = state.groups[state.offset];
		// members: comma-separated route names that joined this group
		string members;
		for (auto &r : state.routes) {
			if (r.group_name == g.name) {
				if (!members.empty()) {
					members += ",";
				}
				members += r.name;
			}
		}
		output.SetValue(0, row, Value(g.name));
		output.SetValue(1, row, Value(g.prefix));
		output.SetValue(2, row, Value(g.require_auth));
		output.SetValue(3, row, Value(g.tags));
		output.SetValue(4, row, Value(members));
		row++;
		state.offset++;
	}
	output.SetChildCardinality(row);
}

} // namespace

RouteDdlParserExtension::RouteDdlParserExtension() {
	parse_function = QuackapiTokenParse<RouteDdlParse>;
	plan_function = RouteDdlPlan;
}

TableFunction GetApplyRouteFunction() {
	return MakeApplyRouteFunction();
}

GroupDdlParserExtension::GroupDdlParserExtension() {
	parse_function = QuackapiTokenParse<GroupDdlParse>;
	plan_function = GroupDdlPlan;
}

TableFunction GetApplyGroupFunction() {
	return MakeApplyGroupFunction();
}

TableFunction GetQuackapiGroupsFunction() {
	return TableFunction("quackapi_groups", {}, GroupsExec, GroupsBind, GroupsInit);
}

} // namespace duckdb
