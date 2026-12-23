#include "quackapi_param.hpp"

#include "duckdb/common/re2_regex.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/parser/parser.hpp"
#include "re2/re2.h"

#include "quackapi_util.hpp"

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

bool TakeWord(string &rest, const char *word) {
	const string expected(word);
	if (!StringUtil::StartsWith(StringUtil::Upper(rest), expected) ||
	    (rest.size() > expected.size() && IsWordChar(rest[expected.size()]))) {
		return false;
	}
	rest = QuackapiTrim(rest.substr(expected.size()));
	return true;
}

bool TakeString(string &rest, string &out) {
	if (rest.empty() || rest[0] != '\'') {
		return false;
	}
	auto end = SkipQuoted(rest, 0);
	if (end == string::npos) {
		return false;
	}
	out = StringUtil::Replace(rest.substr(1, end - 2), "''", "'");
	rest = QuackapiTrim(rest.substr(end));
	return true;
}

} // namespace

bool QuackapiIsParamKeyword(const string &word) {
	static const case_insensitive_set_t KEYWORDS = {"HEADER", "COOKIE", "QUERY",      "DEFAULT",    "GE",      "GT",
	                                                "LE",     "LT",     "MIN_LENGTH", "MAX_LENGTH", "PATTERN", "PARAM",
	                                                "BODY",   "AS",     "WITH",       "TIMEOUT",    "SCHEDULE"};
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

void QuackapiResolveParams(ClientContext &context, vector<QuackapiParamSpec> &params) {
	for (auto &param : params) {
		// A bare DECIMAL would round to DECIMAL(18,3). Leave its width to the handler's SQL.
		if (!param.type_name.empty() && !StringUtil::CIEquals(param.type_name, "DECIMAL") &&
		    !StringUtil::CIEquals(param.type_name, "NUMERIC")) {
			try {
				param.type = TransformStringToLogicalType(param.type_name, context);
			} catch (std::exception &ex) {
				throw InvalidInputException("PARAM %s: unknown type or option \"%s\": %s", param.name, param.type_name,
				                            ErrorData(ex).RawMessage());
			}
		}
		if (!param.pattern.empty()) {
			param.regex = make_shared_ptr<duckdb_re2::Regex>(param.pattern);
			if (!param.regex->GetRegex().ok()) {
				throw InvalidInputException("PARAM %s: invalid PATTERN: %s", param.name,
				                            param.regex->GetRegex().error());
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
	if (!spec.regex) {
		return true;
	}
	duckdb_re2::Match match;
	return duckdb_re2::RegexSearch(text, match, *spec.regex);
}

string QuackapiTypeMessage(const LogicalType &type) {
	if (type.id() != LogicalTypeId::ENUM) {
		return "Input should be a valid " + type.ToString();
	}
	string message = "Input should be ";
	auto count = EnumType::GetSize(type);
	for (idx_t i = 0; i < count; i++) {
		message += i == 0 ? "" : i + 1 == count ? " or " : ", ";
		message += "'" + EnumType::GetString(type, i).GetString() + "'";
	}
	return message;
}

bool QuackapiTakeRouteDocs(string &rest, QuackapiRouteDocs &docs, string &error) {
	if (TakeWord(rest, "SUMMARY")) {
		if (!TakeString(rest, docs.summary)) {
			error = "SUMMARY expects a quoted string";
		}
		return true;
	}
	if (TakeWord(rest, "DESCRIPTION")) {
		if (!TakeString(rest, docs.description)) {
			error = "DESCRIPTION expects a quoted string";
		}
		return true;
	}
	if (TakeWord(rest, "DEPRECATED")) {
		docs.deprecated = true;
		return true;
	}
	if (TakeWord(rest, "TAGS")) {
		const string expected = "TAGS expects a list of quoted strings, such as TAGS ('users', 'admin')";
		if (rest.empty() || rest[0] != '(') {
			error = expected;
			return true;
		}
		rest = QuackapiTrim(rest.substr(1));
		string tag;
		while (TakeString(rest, tag)) {
			if (StringUtil::Contains(tag, ",")) {
				error = "A tag cannot contain a comma";
				return true;
			}
			docs.tags += (docs.tags.empty() ? "" : ",") + tag;
			if (rest.empty() || rest[0] != ',') {
				break;
			}
			rest = QuackapiTrim(rest.substr(1));
		}
		if (docs.tags.empty() || rest.empty() || rest[0] != ')') {
			error = expected;
			return true;
		}
		rest = QuackapiTrim(rest.substr(1));
		return true;
	}
	return false;
}

const LogicalType &QuackapiRouteDocsType() {
	static const auto type = LogicalType::STRUCT({{"summary", LogicalType::VARCHAR},
	                                              {"description", LogicalType::VARCHAR},
	                                              {"tags", LogicalType::VARCHAR},
	                                              {"deprecated", LogicalType::BOOLEAN}});
	return type;
}

Value QuackapiRouteDocsValue(const QuackapiRouteDocs &docs) {
	return Value::STRUCT(QuackapiRouteDocsType(), {Value(docs.summary), Value(docs.description), Value(docs.tags),
	                                               Value::BOOLEAN(docs.deprecated)});
}

QuackapiRouteDocs QuackapiRouteDocsFromValue(const Value &value) {
	auto &fields = StructValue::GetChildren(value);
	QuackapiRouteDocs docs;
	docs.summary = fields[0].GetValue<string>();
	docs.description = fields[1].GetValue<string>();
	docs.tags = fields[2].GetValue<string>();
	docs.deprecated = fields[3].GetValue<bool>();
	return docs;
}

} // namespace duckdb
