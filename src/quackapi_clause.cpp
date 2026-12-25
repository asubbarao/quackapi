#include "quackapi_clause.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/keyword_helper.hpp"

#include "quackapi_util.hpp"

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

bool QuackapiIsSingleName(const string &text) {
	return !text.empty() && text.find(' ') == string::npos;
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

bool QuackapiReadQuoted(const string &text, idx_t start, string &out, idx_t &end) {
	return ReadDelimited(text, start, '\'', out, end);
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

bool QuackapiConsumeParens(string &rest, string &inner) {
	if (rest.empty() || rest[0] != '(') {
		return false;
	}
	idx_t depth = 0;
	bool quoted = false;
	for (idx_t i = 0; i < rest.size(); i++) {
		if (rest[i] == '\'') {
			quoted = !quoted;
		} else if (quoted) {
			continue;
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

string QuackapiConsumeOptions(string &rest,
                              const std::function<string(const string &key, const string &value)> &apply) {
	string options;
	if (!QuackapiConsumeParens(rest, options)) {
		return "WITH expects a parenthesized option list";
	}

	idx_t pos = 0;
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
			return "WITH options: expected key=value (got key \"" + key + "\")";
		}
		pos++;
		skip_space();
		if (pos >= options.size()) {
			return "WITH options: missing value for \"" + key + "\"";
		}
		string value;
		if (options[pos] != '\'') {
			value = read_until(",");
			if (value == "-") { // DuckDB hands over -5 as two tokens
				skip_space();
				value += read_until(",");
			}
		} else if (!QuackapiReadQuoted(options, pos, value, pos)) {
			return "Unterminated quoted value for \"" + key + "\"";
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
