#include "quackapi_param.hpp"

#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/parser/parser.hpp"
#include "re2/re2.h"

#include "quackapi_type_issue.hpp"
#include "quackapi_util.hpp"

#include <cmath>

namespace duckdb {

namespace {

bool IsWordChar(char c) {
	return StringUtil::CharacterIsAlphaNumeric(c) || c == '_' || c == '$';
}

//! The position after the quoted text that starts at `pos`. npos when it does not end.
idx_t SkipQuoted(const string &text, idx_t pos) {
	const char quote = text[pos];
	for (idx_t i = pos + 1; i < text.size(); i++) {
		if (text[i] != quote) {
			continue;
		}
		if (i + 1 < text.size() && text[i + 1] == quote) {
			i++;
			continue;
		}
		return i + 1;
	}
	return string::npos;
}

//! The position after the brackets that open at `pos`. npos when they do not close.
idx_t SkipBrackets(const string &text, idx_t pos) {
	idx_t depth = 0;
	for (idx_t i = pos; i < text.size(); i++) {
		if (text[i] == '\'' || text[i] == '"') {
			i = SkipQuoted(text, i);
			if (i == string::npos) {
				return i;
			}
			i--;
		} else if (text[i] == '(' || text[i] == '[') {
			depth++;
		} else if ((text[i] == ')' || text[i] == ']') && --depth == 0) {
			return i + 1;
		}
	}
	return string::npos;
}

idx_t SkipSpaces(const string &text, idx_t pos) {
	while (pos < text.size() && StringUtil::CharacterIsSpace(text[pos])) {
		pos++;
	}
	return pos;
}

} // namespace

bool QuackapiIsParamKeyword(const string &word) {
	static const case_insensitive_set_t KEYWORDS = {
	    "HEADER",     "COOKIE",      "QUERY",     "DEFAULT",   "GE",          "GT",      "LE",         "LT",
	    "MIN_LENGTH", "MAX_LENGTH",  "PATTERN",   "PARAM",     "BODY",        "AS",      "WITH",       "TIMEOUT",
	    "SCHEDULE",   "MULTIPLE_OF", "MIN_ITEMS", "MAX_ITEMS", "DESCRIPTION", "EXAMPLE", "DEPRECATED", "HIDDEN"};
	return KEYWORDS.find(word) != KEYWORDS.end();
}

string QuackapiTakeParamType(string &rest) {
	idx_t end = 0;
	// A name, quoted or not, with an optional schema in front.
	while (end < rest.size()) {
		auto start = end;
		if (rest[end] == '"') {
			end = SkipQuoted(rest, end);
			if (end == string::npos) {
				return string();
			}
		} else {
			while (end < rest.size() && IsWordChar(rest[end])) {
				end++;
			}
		}
		if (end == start) {
			return string();
		}
		if (end >= rest.size() || rest[end] != '.') {
			break;
		}
		end++;
	}
	if (end == 0 || StringUtil::CharacterIsDigit(rest[0]) || QuackapiIsParamKeyword(rest.substr(0, end))) {
		return string();
	}
	// The types whose SQL names have more than one word.
	static const vector<pair<string, string>> MORE_WORDS = {
	    {"TIMESTAMP", " WITH TIME ZONE"}, {"TIMESTAMP", " WITHOUT TIME ZONE"},
	    {"TIME", " WITH TIME ZONE"},      {"TIME", " WITHOUT TIME ZONE"},
	    {"DOUBLE", " PRECISION"},         {"CHARACTER", " VARYING"}};
	const auto first_word = StringUtil::Upper(rest.substr(0, end));
	for (auto &words : MORE_WORDS) {
		const auto after = end + words.second.size();
		if (first_word == words.first && StringUtil::CIEquals(rest.substr(end, words.second.size()), words.second) &&
		    (after >= rest.size() || !IsWordChar(rest[after]))) {
			end = after;
			break;
		}
	}
	// (10, 2), ('a', 'b'), [] and [3].
	while (true) {
		auto next = SkipSpaces(rest, end);
		if (next >= rest.size() || (rest[next] != '(' && rest[next] != '[')) {
			break;
		}
		next = SkipBrackets(rest, next);
		if (next == string::npos) {
			return string();
		}
		end = next;
	}
	auto type_name = rest.substr(0, end);
	rest = QuackapiTrim(rest.substr(end));
	return type_name;
}

static LogicalType UploadType(bool on_disk) {
	if (on_disk) {
		return LogicalType::STRUCT({{"filename", LogicalType::VARCHAR},
		                            {"content_type", LogicalType::VARCHAR},
		                            {"size", LogicalType::BIGINT},
		                            {"path", LogicalType::VARCHAR}});
	}
	return LogicalType::STRUCT({{"filename", LogicalType::VARCHAR},
	                            {"content_type", LogicalType::VARCHAR},
	                            {"size", LogicalType::BIGINT},
	                            {"content", LogicalType::BLOB}});
}

bool QuackapiIsUpload(const QuackapiParamSpec &spec) {
	auto name = StringUtil::Replace(spec.type_name, " ", "");
	return StringUtil::CIEquals(name, "UPLOAD") || StringUtil::CIEquals(name, "UPLOAD[]") || QuackapiIsFile(spec);
}

bool QuackapiIsFile(const QuackapiParamSpec &spec) {
	auto name = StringUtil::Replace(spec.type_name, " ", "");
	return StringUtil::CIEquals(name, "FILE") || StringUtil::CIEquals(name, "FILE[]");
}

void QuackapiResolveParams(ClientContext &context, vector<QuackapiParamSpec> &params) {
	for (auto &param : params) {
		// A bare DECIMAL would round to DECIMAL(18,3). Leave its width to the handler's SQL.
		if (QuackapiIsUpload(param)) {
			param.type = UploadType(QuackapiIsFile(param));
			if (StringUtil::EndsWith(param.type_name, "]")) {
				param.type = LogicalType::LIST(param.type);
			}
		} else if (!param.type_name.empty() && !StringUtil::CIEquals(param.type_name, "DECIMAL") &&
		           !StringUtil::CIEquals(param.type_name, "NUMERIC")) {
			try {
				param.type = TransformStringToLogicalType(param.type_name, context);
			} catch (std::exception &ex) {
				throw InvalidInputException("PARAM %s: unknown type or option \"%s\": %s", param.name, param.type_name,
				                            ErrorData(ex).RawMessage());
			}
		}
		if (!param.pattern.empty()) {
			// Not DuckDB's own Regex: without options it ignores upper and lower case.
			auto compiled = make_shared_ptr<duckdb_re2::RE2>(param.pattern);
			if (!compiled->ok()) {
				throw InvalidInputException("PARAM %s: invalid PATTERN: %s", param.name, compiled->error());
			}
			param.regex = std::move(compiled);
		}
	}
}

//! What a limit such as GE is compared with: the elements of a list, each on its own.
static const LogicalType &LimitedType(const LogicalType &type) {
	if (type.id() == LogicalTypeId::LIST) {
		return LimitedType(ListType::GetChildType(type));
	}
	return type.id() == LogicalTypeId::ARRAY ? LimitedType(ArrayType::GetChildType(type)) : type;
}

void QuackapiCheckParams(const vector<QuackapiParamSpec> &params) {
	for (auto &param : params) {
		auto &type = param.type;
		// Without a declared type the handler's SQL decides. The API keeps the literal of a VARIANT's default.
		if (type.id() == LogicalTypeId::INVALID || type.id() == LogicalTypeId::VARIANT || QuackapiIsUpload(param)) {
			continue;
		}
		if (param.has_default && !param.default_is_null) {
			Value value;
			QuackapiValidationIssue issue;
			if (!QuackapiCastText(param.default_raw, type, value, issue)) {
				auto &text = param.default_raw;
				const bool expression =
				    StringUtil::EndsWith(text, ")") || StringUtil::StartsWith(StringUtil::Lower(text), "current_");
				throw InvalidInputException("PARAM %s: DEFAULT '%s' is not a valid %s%s", param.name, text,
				                            type.ToString(),
				                            expression ? ". A default is a literal, not an expression" : "");
			}
		}
		auto &limited = LimitedType(type);
		// Text is compared as the number it spells.
		if (limited.IsNumeric() || limited.id() == LogicalTypeId::BIGNUM || limited.id() == LogicalTypeId::BOOLEAN ||
		    limited.id() == LogicalTypeId::VARCHAR || limited.id() == LogicalTypeId::VARIANT) {
			continue;
		}
		for (auto &limit : {std::make_pair("GE", param.has_ge), std::make_pair("GT", param.has_gt),
		                    std::make_pair("LE", param.has_le), std::make_pair("LT", param.has_lt),
		                    std::make_pair("MULTIPLE_OF", param.has_multiple_of)}) {
			if (limit.second) {
				throw InvalidInputException("PARAM %s is a %s, and %s compares numbers", param.name, type.ToString(),
				                            limit.first);
			}
		}
	}
}

LogicalType QuackapiParamType(const QuackapiParamSpec *spec, const LogicalType &inferred) {
	if (!spec || spec->type_name.empty()) {
		return inferred;
	}
	if (spec->type.id() != LogicalTypeId::INVALID) {
		return spec->type;
	}
	if (StringUtil::CIEquals(spec->type_name, "VARIANT")) {
		return LogicalType::VARIANT();
	}
	auto id = TransformStringToLogicalTypeId(spec->type_name);
	return id == LogicalTypeId::DECIMAL || id == LogicalTypeId::UNBOUND ? inferred : LogicalType(id);
}

bool QuackapiMatchesPattern(const QuackapiParamSpec &spec, const string &text) {
	return !spec.regex || duckdb_re2::RE2::PartialMatch(text, *spec.regex);
}

//! How many digits after the point a number needs: 1.50 needs one, 1.5e-3 four and 1.5e3 none.
static int64_t DecimalPlaces(const string &text) {
	const auto exponent_at = MinValue(text.find_first_of("eE"), text.size());
	int64_t places = 0;
	int64_t trailing_zeros = 0;
	bool after_point = false;
	bool any_digit = false;
	for (idx_t i = 0; i < exponent_at; i++) {
		if (text[i] == '.') {
			after_point = true;
		} else if (StringUtil::CharacterIsDigit(text[i])) {
			places += after_point;
			trailing_zeros = text[i] == '0' ? trailing_zeros + 1 : 0;
			any_digit = any_digit || text[i] != '0';
		}
	}
	int64_t exponent = 0;
	if (exponent_at < text.size() &&
	    !TryCast::Operation<string_t, int64_t>(string_t(text.substr(exponent_at + 1)), exponent)) {
		return 0;
	}
	// Far beyond any DECIMAL, and safe to subtract.
	exponent = MaxValue<int64_t>(MinValue<int64_t>(exponent, 1000000), -1000000);
	return any_digit ? MaxValue<int64_t>(places - trailing_zeros - exponent, 0) : 0;
}

//! Applies the offset or zone at the end of a TIMESTAMP, which DuckDB's cast drops. False when it is not a known one.
static bool ApplyOffset(string &text, const LogicalType &type) {
	const auto time = text.find(':');
	const auto zone = time == string::npos ? time : text.find_first_not_of("0123456789:. ", time);
	if (zone == string::npos || StringUtil::CIEquals(text.substr(zone), "Z")) {
		return true;
	}
	// The cast to TIMESTAMPTZ reads "10:20+01:00" but not "10:20 +01:00".
	auto trimmed = text.substr(0, zone);
	StringUtil::RTrim(trimmed);
	trimmed += text[zone] == '+' || text[zone] == '-' ? text.substr(zone) : " " + text.substr(zone);
	Value local, moment, exact;
	if (!QuackapiTryCast(Value(trimmed), LogicalType::TIMESTAMP, local) ||
	    !QuackapiTryCast(Value(trimmed), LogicalType::TIMESTAMP_TZ, moment) ||
	    !QuackapiTryCast(Value(trimmed), LogicalType::TIMESTAMP_NS, exact)) {
		return false;
	}
	auto utc = moment.GetValue<timestamp_tz_t>();
	if (type.id() != LogicalTypeId::TIMESTAMP_NS) {
		text = Value::TIMESTAMP(timestamp_t(utc.value)).ToString();
		return true;
	}
	// TIMESTAMPTZ has microseconds only, so take the offset from it and the moment from the text.
	const auto offset = local.GetValue<timestamp_t>().value - utc.value;
	text = Value::TIMESTAMPNS(timestamp_ns_t(exact.GetValue<timestamp_ns_t>().value - offset * 1000)).ToString();
	return true;
}

bool QuackapiNormalizeText(const LogicalType &type, string &text, QuackapiValidationIssue &issue) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		if (StringUtil::CIEquals(text, "on")) {
			text = "true";
		} else if (StringUtil::CIEquals(text, "off")) {
			text = "false";
		}
		return true;
	case LogicalTypeId::TIME_TZ:
		if (!text.empty() && (text.back() == 'Z' || text.back() == 'z')) {
			text.pop_back();
			text += "+00";
		}
		return true;
	case LogicalTypeId::DECIMAL: {
		const int64_t scale = DecimalType::GetScale(type);
		if (DecimalPlaces(text) <= scale) {
			return true;
		}
		issue.message = "Decimal input should have no more than " + std::to_string(scale) + " decimal place" +
		                (scale == 1 ? "" : "s");
		issue.type = "decimal_max_places";
		return false;
	}
	case LogicalTypeId::DATE: {
		Value moment;
		if (text.find(':') == string::npos || !QuackapiTryCast(Value(text), LogicalType::TIMESTAMP, moment)) {
			return true;
		}
		const auto timestamp = moment.GetValue<timestamp_t>();
		if (!timestamp.IsFinite() || Timestamp::GetTime(timestamp).value == 0) {
			return true;
		}
		issue.message = "Datetimes provided to dates should have zero time - e.g. be exact dates";
		issue.type = "date_from_datetime_inexact";
		return false;
	}
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
		if (ApplyOffset(text, type)) {
			return true;
		}
		issue = QuackapiTypeIssue(issue.loc_json, type, QuackapiInputKind::TEXT, text);
		return false;
	default:
		return true;
	}
}

bool QuackapiIsWholeNumber(const string &text) {
	const idx_t first = !text.empty() && text[0] == '-' ? 1 : 0;
	return text.size() > first && text.find_first_not_of("0123456789", first) == string::npos;
}

bool QuackapiIsWholeValue(const string &number) {
	Value value;
	if (QuackapiIsWholeNumber(number)) {
		return true;
	}
	return !number.empty() && QuackapiTryCast(Value(number), LogicalType::DOUBLE, value) &&
	       std::isfinite(value.GetValue<double>()) && std::floor(value.GetValue<double>()) == value.GetValue<double>();
}

bool QuackapiCastText(const string &text, const LogicalType &type, Value &out, QuackapiValidationIssue &issue,
                      QuackapiInputKind kind) {
	if (type.IsJSONType()) {
		if (!QuackapiIsJson(text)) {
			issue = QuackapiTypeIssue(issue.loc_json, type, kind, text);
			return false;
		}
		out = Value(text).WithType(type);
		return true;
	}
	if (type.id() == LogicalTypeId::VARCHAR || type.id() == LogicalTypeId::UNKNOWN) {
		out = Value(text);
		return true;
	}
	if (QuackapiIsWholeNumber(type)) {
		const bool whole = kind == QuackapiInputKind::NUMBER ? QuackapiIsWholeValue(text) : QuackapiIsWholeNumber(text);
		if (!whole || (type.IsUnsigned() && text[0] == '-')) {
			issue = QuackapiTypeIssue(issue.loc_json, type, kind, text);
			return false;
		}
	} else if (kind == QuackapiInputKind::OTHER && type.IsTemporal()) {
		// Not text, so there is nothing to read.
		issue = QuackapiTypeIssue(issue.loc_json, type, kind, text);
		return false;
	} else {
		auto normalized = text;
		if (!QuackapiNormalizeText(type, normalized, issue)) {
			return false;
		}
		if (normalized != text && QuackapiTryCast(Value(normalized), type, out)) {
			return true;
		}
	}
	if (QuackapiTryCast(Value(text), type, out)) {
		return true;
	}
	issue = QuackapiTypeIssue(issue.loc_json, type, kind, text);
	return false;
}

} // namespace duckdb
