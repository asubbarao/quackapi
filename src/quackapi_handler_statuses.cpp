#include "quackapi_handler_statuses.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/parser.hpp"

#include "quackapi_util.hpp"

#include <algorithm>

namespace duckdb {

namespace {

//! The tokens of the SQL without its comments, words in lower case. One more empty token stands at each end, so that
//! the neighbours of a token always exist.
vector<string> Words(const string &sql) {
	vector<string> words {""};
	auto tokens = Parser::Tokenize(sql);
	for (idx_t i = 0; i < tokens.size(); i++) {
		if (tokens[i].type == SimplifiedTokenType::SIMPLIFIED_TOKEN_COMMENT) {
			continue;
		}
		const idx_t end = i + 1 < tokens.size() ? idx_t(tokens[i + 1].start) : sql.size();
		auto word = QuackapiTrim(sql.substr(tokens[i].start, end - tokens[i].start));
		words.push_back(
		    tokens[i].type == SimplifiedTokenType::SIMPLIFIED_TOKEN_STRING_CONSTANT ? word : StringUtil::Lower(word));
	}
	words.emplace_back();
	return words;
}

//! The number when `word` is an HTTP status from `lowest` to 599, else 0.
int ReadStatus(const string &word, int lowest) {
	if (word.size() != 3 || !std::all_of(word.begin(), word.end(), StringUtil::CharacterIsDigit)) {
		return 0;
	}
	const int status = std::stoi(word);
	return status >= lowest && status <= 599 ? status : 0;
}

//! Whether an expression of a select list can start after this word.
bool StartsColumn(const string &word) {
	return word == "select" || word == "," || word == "distinct" || word == "returning";
}

class StatusReader {
public:
	explicit StatusReader(const string &sql) : words(Words(sql)) {
	}

	void ReadRefusals(QuackapiHandlerStatuses &result) const {
		for (idx_t i = 1; i + 4 < words.size(); i++) {
			if (words[i] != "quackapi_error" || words[i + 1] != "(") {
				continue;
			}
			const int status = ReadStatus(words[i + 2], 400);
			if (status == 0 || words[i + 3] != ",") {
				result.other_refusals = true;
				continue;
			}
			QuackapiHandlerStatuses::Refusal refusal {status, string(), false};
			auto &message = words[i + 4];
			if (message.size() >= 2 && message.front() == '\'' && message.back() == '\'') {
				refusal.text = true;
				if (words[i + 5] == ")" || words[i + 5] == ",") {
					refusal.message = StringUtil::Replace(message.substr(1, message.size() - 2), "''", "'");
				}
			}
			result.refusals.push_back(std::move(refusal));
		}
	}

	void ReadChosen(QuackapiHandlerStatuses &result) const {
		bool found = false;
		for (idx_t i = 3; i < words.size(); i++) {
			if ((words[i] == "response_status" || words[i] == "\"response_status\"") && words[i - 1] == "as") {
				found = true;
				result.other_chosen = !ReadColumn(i - 2, result.chosen) || result.other_chosen;
			}
		}
		result.other_chosen = result.other_chosen || !found;
	}

private:
	//! The column whose expression ends at word `end`. False when it can have a value that is not spelled out.
	bool ReadColumn(idx_t end, vector<int> &statuses) const {
		if (words[end] != "end") {
			return StartsColumn(words[end - 1]) && ReadValue(words[end], statuses);
		}
		idx_t depth = 1;
		idx_t start = end;
		while (start > 0 && depth > 0) {
			start--;
			depth += words[start] == "end" ? 1 : 0;
			depth -= words[start] == "case" ? 1 : 0;
		}
		if (start == 0 || !StartsColumn(words[start - 1])) {
			return false;
		}
		bool spelled_out = true;
		for (idx_t i = start + 1; i < end; i++) {
			depth += words[i] == "case" ? 1 : 0;
			depth -= words[i] == "end" ? 1 : 0;
			if (depth == 0 && (words[i] == "then" || words[i] == "else")) {
				auto &next = words[i + 2];
				spelled_out = (next == "when" || next == "else" || i + 2 == end) && ReadValue(words[i + 1], statuses) &&
				              spelled_out;
			}
		}
		return spelled_out;
	}

	static bool ReadValue(const string &word, vector<int> &statuses) {
		const int status = ReadStatus(word, 200);
		if (status != 0 && std::find(statuses.begin(), statuses.end(), status) == statuses.end()) {
			statuses.push_back(status);
		}
		// NULL leaves the route's own status.
		return status != 0 || word == "null";
	}

	const vector<string> words;
};

} // namespace

QuackapiHandlerStatuses QuackapiReadHandlerStatuses(const string &sql, bool sets_status) {
	QuackapiHandlerStatuses result;
	const StatusReader reader(sql);
	reader.ReadRefusals(result);
	if (sets_status) {
		reader.ReadChosen(result);
	}
	return result;
}

} // namespace duckdb
