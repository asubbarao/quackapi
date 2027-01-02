#include "quackapi_clause.hpp"

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/parser/literal.hpp"
#include "duckdb/parser/parser.hpp"

#include "quackapi_param.hpp"
#include "quackapi_util.hpp"

#include <cstring>

namespace duckdb {

bool QuackapiConsumePrefix(string &rest, const string &prefix) {
	if (rest.size() <= prefix.size() || rest[prefix.size()] != ' ' ||
	    !StringUtil::CIEquals(rest.substr(0, prefix.size()), prefix)) {
		return false;
	}
	rest = QuackapiTrim(rest.substr(prefix.size()));
	return true;
}

bool QuackapiConsumeCreate(string &rest, const string &noun, bool &or_replace) {
	or_replace = QuackapiConsumePrefix(rest, "CREATE OR REPLACE " + noun);
	return or_replace || QuackapiConsumePrefix(rest, "CREATE " + noun);
}

bool QuackapiStartsWithKeyword(const string &text, const string &keyword) {
	if (text.size() < keyword.size() || !StringUtil::CIEquals(text.substr(0, keyword.size()), keyword)) {
		return false;
	}
	auto next = text.size() == keyword.size() ? ' ' : text[keyword.size()];
	return StringUtil::CharacterIsSpace(next) || next == ',' || next == '(';
}

bool QuackapiConsumeKeyword(string &rest, const string &keyword) {
	if (!QuackapiStartsWithKeyword(rest, keyword)) {
		return false;
	}
	rest = QuackapiTrim(rest.substr(keyword.size()));
	return true;
}

idx_t QuackapiTokenLength(const string &text) {
	idx_t length = 0;
	while (length < text.size() && !StringUtil::CharacterIsSpace(text[length])) {
		length++;
	}
	return length;
}

string QuackapiConsumeToken(string &rest) {
	auto length = QuackapiTokenLength(rest);
	auto token = rest.substr(0, length);
	rest = QuackapiTrim(rest.substr(length));
	return token;
}

bool QuackapiIsDashedName(const string &text) {
	for (auto c : text) {
		if (!StringUtil::CharacterIsAlphaNumeric(c) && c != '_' && c != '-') {
			return false;
		}
	}
	return !text.empty();
}

//! Reads up to the closing `quote`; a doubled quote stands for one.
static bool ReadDelimited(const string &text, idx_t start, char quote, string &out, idx_t &end) {
	if (start >= text.size() || text[start] != quote) {
		return false;
	}
	string result;
	for (idx_t i = start + 1; i < text.size(); i++) {
		if (text[i] == quote) {
			if (i + 1 >= text.size() || text[i + 1] != quote) {
				out = std::move(result);
				end = i + 1;
				return true;
			}
			i++;
		}
		result += text[i];
	}
	return false;
}

static bool IsWordChar(char c) {
	return StringUtil::CharacterIsAlphaNumeric(c) || c == '_';
}

idx_t QuackapiSkipLiteral(const string &text, idx_t start) {
	string ignored;
	idx_t end;
	if (text[start] == '\'' || text[start] == '"') {
		return ReadDelimited(text, start, text[start], ignored, end) ? end : text.size();
	}
	if (start > 0 && (IsWordChar(text[start - 1]) || text[start - 1] == '$')) {
		return start;
	}
	if ((text[start] == 'e' || text[start] == 'E') && start + 1 < text.size() && text[start + 1] == '\'') {
		for (end = start + 2; end < text.size(); end++) {
			if (text[end] == '\\') {
				end++;
			} else if (text[end] == '\'' && (end + 1 >= text.size() || text[end + 1] != '\'')) {
				return end + 1;
			} else if (text[end] == '\'') {
				end++;
			}
		}
		return text.size();
	}
	if (text[start] != '$') {
		return start;
	}
	// $$ or $tag$. A parameter, $name or $1, has no second dollar sign.
	idx_t tag_end = start + 1;
	while (tag_end < text.size() && IsWordChar(text[tag_end])) {
		tag_end++;
	}
	if (tag_end >= text.size() || text[tag_end] != '$' || StringUtil::CharacterIsDigit(text[start + 1])) {
		return start;
	}
	auto tag = text.substr(start, tag_end + 1 - start);
	auto close = text.find(tag, tag_end + 1);
	return close == string::npos ? text.size() : close + tag.size();
}

bool QuackapiReadQuoted(const string &text, idx_t start, string &out, idx_t &end) {
	if (start >= text.size() || text[start] == '"') {
		return false;
	}
	if (text[start] == '\'') {
		return ReadDelimited(text, start, '\'', out, end);
	}
	auto literal_end = QuackapiSkipLiteral(text, start);
	if (literal_end == start) {
		return false;
	}
	// E'...' and $$...$$ mean what they mean to DuckDB.
	try {
		auto parser = Parser::GetBuiltinParser();
		auto expression = parser.ParseSingleExpression(text.substr(start, literal_end - start));
		if (expression->GetExpressionClass() != ExpressionClass::CONSTANT) {
			return false;
		}
		out = expression->Cast<ConstantExpression>().GetLiteral().ToValue().ToString();
	} catch (std::exception &) {
		return false;
	}
	end = literal_end;
	return true;
}

bool QuackapiConsumeQuoted(string &rest, string &out) {
	idx_t end = 0;
	if (!QuackapiReadQuoted(rest, 0, out, end)) {
		return false;
	}
	rest = QuackapiTrim(rest.substr(end));
	return true;
}

bool QuackapiConsumeIdentifier(string &rest, string &out) {
	string name;
	idx_t end = 0;
	if (!rest.empty() && rest[0] == '"') {
		if (!ReadDelimited(rest, 0, '"', name, end)) {
			return false;
		}
	} else {
		while (end < rest.size() && !StringUtil::CharacterIsSpace(rest[end]) && rest[end] != ',') {
			if (rest[end] == '"') {
				return false;
			}
			end++;
		}
		name = rest.substr(0, end);
	}
	if (name.empty()) {
		return false;
	}
	out = std::move(name);
	rest = QuackapiTrim(rest.substr(end));
	return true;
}

string QuackapiConsumeName(string &rest, const string &clause, string &name) {
	const auto expected = clause + " expects a name";
	for (auto keywords : {"IF NOT EXISTS", "IF EXISTS"}) {
		if (QuackapiStartsWithKeyword(rest, keywords)) {
			return StringUtil::StartsWith(clause, "CREATE")
			           ? clause + " IF NOT EXISTS is not supported: CREATE OR REPLACE runs again without an error"
			           : clause + " IF EXISTS is not supported";
		}
	}
	const bool quoted = StringUtil::StartsWith(rest, "\"");
	if (!QuackapiConsumeIdentifier(rest, name) || (!quoted && StringUtil::CIEquals(name, "AS"))) {
		return expected;
	}
	if (StringUtil::StartsWith(rest, "-")) {
		return expected + ", and one with a dash needs double quotes, as in \"" + name + "-...\"";
	}
	return string();
}

string QuackapiConsumeLastName(string &rest, const string &clause, string &name) {
	auto error = QuackapiConsumeName(rest, clause, name);
	return error.empty() && !rest.empty() ? clause + " expects a single name, but \"" + rest + "\" follows it" : error;
}

bool QuackapiConsumeCreateOrDrop(string &rest, const string &noun, bool &drop, bool &or_replace, string &name,
                                 string &error) {
	drop = QuackapiConsumePrefix(rest, "DROP " + noun);
	if (drop) {
		error = QuackapiConsumeLastName(rest, "DROP " + noun, name);
		return true;
	}
	if (!QuackapiConsumeCreate(rest, noun, or_replace)) {
		return false;
	}
	error = QuackapiConsumeName(rest, "CREATE " + noun, name);
	return true;
}

string QuackapiClausesSeen::Repeats(const string &rest) {
	idx_t end = 0;
	while (end < rest.size() && IsWordChar(rest[end])) {
		end++;
	}
	auto clause = StringUtil::Upper(rest.substr(0, end));
	for (auto name : {"IN GROUP", "READ SCOPE", "WRITE SCOPE", "RATE LIMIT", "MCP TOOL"}) {
		if (QuackapiStartsWithKeyword(rest, name)) {
			clause = StringUtil::EndsWith(name, "GROUP") ? "GROUP" : name;
		}
	}
	return clause.empty() || seen.insert(clause).second ? string() : clause + " specified more than once";
}

string QuackapiUnexpectedClause(const string &rest, const string &statement) {
	if (rest.empty()) {
		return "Expected AS <select> in " + statement;
	}
	auto literal_end = QuackapiSkipLiteral(rest, 0);
	auto word = rest.substr(0, literal_end > 0 ? literal_end : QuackapiTokenLength(rest));
	return "Unexpected " + (literal_end > 0 ? word : "\"" + word + "\"") + " in " + statement +
	       ": expected a clause or AS <select>";
}

bool QuackapiIsHttpToken(const string &name) {
	for (unsigned char c : name) {
		if (c <= ' ' || c >= 0x7f || strchr("()<>@,;:\\\"/[]?={}", c)) {
			return false;
		}
	}
	return true;
}

bool QuackapiParseWholeNumber(const string &text, int32_t &number) {
	return QuackapiIsWholeNumber(text) && TryCast::Operation<string_t, int32_t>(string_t(text), number);
}

bool QuackapiConsumeParens(string &rest, string &inner) {
	if (rest.empty() || rest[0] != '(') {
		return false;
	}
	idx_t depth = 0;
	for (idx_t i = 0; i < rest.size(); i++) {
		auto literal_end = QuackapiSkipLiteral(rest, i);
		if (literal_end > i) {
			i = literal_end - 1;
		} else if (rest[i] == '(') {
			depth++;
		} else if (rest[i] == ')' && --depth == 0) {
			inner = QuackapiTrim(rest.substr(1, i - 1));
			rest = QuackapiTrim(rest.substr(i + 1));
			return true;
		}
	}
	return false;
}

string QuackapiConsumeOptions(string &rest, const std::function<string(const string &key, const string &value)> &apply,
                              const string &repeatable) {
	string options;
	if (!QuackapiConsumeParens(rest, options)) {
		return "WITH expects a parenthesized option list";
	}

	idx_t pos = 0;
	case_insensitive_set_t seen;
	string previous;
	auto skip_space = [&]() {
		while (pos < options.size() && StringUtil::CharacterIsSpace(options[pos])) {
			pos++;
		}
	};
	auto read_until = [&](const char *stops) {
		auto start = pos;
		while (pos < options.size() && !StringUtil::CharacterIsSpace(options[pos]) &&
		       string(stops).find(options[pos]) == string::npos) {
			pos++;
		}
		return options.substr(start, pos - start);
	};
	while (true) {
		skip_space();
		if (pos >= options.size()) {
			return string();
		}
		if (options[pos] == ',') {
			pos++;
			continue;
		}
		auto key = StringUtil::Lower(read_until("=:,"));
		skip_space();
		if (pos + 1 < options.size() && options[pos] == ':') {
			pos++;
		}
		if (pos >= options.size() || options[pos] != '=') {
			if (key.empty() || StringUtil::CharacterIsDigit(key[0]) || !IsWordChar(key[0])) {
				// What follows a value that is not one word, such as 3x or a-b, which reads as 3 x and a - b.
				return "WITH options: the value of \"" + previous + "\" goes on after its first word; put it in quotes";
			}
			return "WITH options: expected key=value (got key \"" + key + "\"" +
			       (previous.empty() ? ")" : " after the value of \"" + previous + "\")");
		}
		if (!seen.insert(key).second && key != repeatable) {
			return key + " specified more than once";
		}
		previous = key;
		pos++;
		skip_space();
		if (pos >= options.size()) {
			return "WITH options: missing value for \"" + key + "\"";
		}
		string value;
		if (options[pos] == '"' ? ReadDelimited(options, pos, '"', value, pos)
		                        : QuackapiReadQuoted(options, pos, value, pos)) {
			// 'text' or a "name".
		} else if (options[pos] == '\'' || options[pos] == '"') {
			return "Unterminated quoted value for \"" + key + "\"";
		} else if (options[pos] == '-' || options[pos] == '+') {
			// A sign is a token of its own, with a space after it.
			value = options.substr(pos++, 1);
			skip_space();
			value += read_until(",");
		} else {
			value = read_until(",");
		}
		auto error = apply(key, value);
		if (!error.empty()) {
			return error;
		}
	}
}

string QuackapiParseFlag(const string &key, const string &value, bool &flag) {
	auto lower = StringUtil::Lower(value);
	if (lower != "true" && lower != "false") {
		return key + " must be true or false";
	}
	flag = lower == "true";
	return string();
}

string QuackapiParseNumber(const string &key, const string &value, int32_t least, int32_t most, int32_t &number) {
	return QuackapiParseWholeNumber(value, number) && number >= least && number <= most
	           ? string()
	           : StringUtil::Format("%s must be between %d and %d", key, least, most);
}

bool QuackapiParseDuration(const string &raw, const QuackapiDurationRule &rule, int64_t &milliseconds, string &error) {
	const string noun = rule.noun;
	auto text = QuackapiTrim(raw);
	if (text.size() >= 2 && text.front() == '\'' && text.back() == '\'') {
		text = text.substr(1, text.size() - 2);
	}
	if (text.empty()) {
		error = "empty " + noun;
		return false;
	}
	if (text[0] == '-') {
		error = rule.negative_error;
		return false;
	}
	if (!StringUtil::CharacterIsDigit(text[0])) {
		error = noun + " must start with a number";
		return false;
	}
	int64_t count = 0;
	idx_t pos = 0;
	for (; pos < text.size() && StringUtil::CharacterIsDigit(text[pos]); pos++) {
		count = count * 10 + (text[pos] - '0');
		if (count > rule.max_count) {
			error = noun + " too large";
			return false;
		}
	}
	auto unit = StringUtil::Lower(text.substr(pos));
	auto is_unit = [&](std::initializer_list<const char *> names) {
		for (auto name : names) {
			if (unit == name) {
				return true;
			}
		}
		return false;
	};
	if (is_unit({"", "s", "sec", "secs", "second", "seconds"})) {
		milliseconds = count * 1000;
	} else if (is_unit({"m", "min", "mins", "minute", "minutes"})) {
		milliseconds = count * 60 * 1000;
	} else if (is_unit({"h", "hr", "hrs", "hour", "hours"})) {
		milliseconds = count * 3600 * 1000;
	} else if (rule.allow_milliseconds && is_unit({"ms", "msec", "millis", "millisecond", "milliseconds"})) {
		milliseconds = count;
	} else {
		error = "unknown " + noun + " unit \"" + unit + "\" — use " + (rule.allow_milliseconds ? "ms, " : "") +
		        "s, m, or h";
		return false;
	}
	return true;
}

string QuackapiCanonicalTypeName(const string &name) {
	if (name == "INT") {
		return "INTEGER";
	}
	if (name == "BOOL") {
		return "BOOLEAN";
	}
	if (name == "TEXT" || name == "STRING") {
		return "VARCHAR";
	}
	if (name == "REAL") {
		return "FLOAT";
	}
	return name;
}

string QuackapiQuoteIdentifier(const string &identifier) {
	return KeywordHelper::WriteQuoted(identifier, '"');
}

string QuackapiQuoteLiteral(const string &text) {
	return KeywordHelper::WriteQuoted(text, '\'');
}

string QuackapiJoinNames(const vector<string> &names) {
	return StringUtil::Join(names, ", ");
}

} // namespace duckdb
