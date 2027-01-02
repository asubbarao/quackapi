#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

#include <functional>

namespace duckdb {

//===--------------------------------------------------------------------===//
// Reading the clauses of a quackapi statement
//
// The text comes from QuackapiParseTokens: comments are gone and tokens are one space apart. `rest` is always what is
// left to parse, trimmed. A helper that consumes something moves `rest` past it and past the space after it; one that
// returns false leaves `rest` as it was.
//===--------------------------------------------------------------------===//

//! `CREATE <noun> ` or `CREATE OR REPLACE <noun> `, with something after it.
bool QuackapiConsumeCreate(string &rest, const string &noun, bool &or_replace);
//! `<prefix> ` with something after it, ignoring case.
bool QuackapiConsumePrefix(string &rest, const string &prefix);
//! `text` starts with `keyword` as a whole word, ignoring case.
bool QuackapiStartsWithKeyword(const string &text, const string &keyword);
bool QuackapiConsumeKeyword(string &rest, const string &keyword);

//! Bytes before the first whitespace.
idx_t QuackapiTokenLength(const string &text);
//! The text up to the next whitespace; empty when nothing is left.
string QuackapiConsumeToken(string &rest);
//! Letters, digits, '_' and '-' only.
bool QuackapiIsDashedName(const string &text);

//! The position after the '...', E'...', $$...$$ or "..." that starts at text[start]: `start` when none does, the end
//! of the text when it is not closed.
idx_t QuackapiSkipLiteral(const string &text, idx_t start);
//! The value of the '...', E'...' or $$...$$ that starts at text[start]; `end` is the position after it.
bool QuackapiReadQuoted(const string &text, idx_t start, string &out, idx_t &end);
//! Consumes a string literal of any of these forms.
bool QuackapiConsumeQuoted(string &rest, string &out);
//! Consumes a bare identifier (up to whitespace or a comma) or a "quoted" one, "" unescaped.
bool QuackapiConsumeIdentifier(string &rest, string &out);

//! Consumes the name that `clause` takes, such as REQUIRE or CREATE ROUTE, bare or "quoted". Returns an error message,
//! or an empty string.
string QuackapiConsumeName(string &rest, const string &clause, string &name);
//! The same for a name that ends the statement, as in a DROP.
string QuackapiConsumeLastName(string &rest, const string &clause, string &name);

//! Reads `CREATE [OR REPLACE] <noun> <name>` at the start of a statement, or all of a `DROP <noun> <name>`. False when
//! the statement is another one. `error` says what is wrong with the name.
bool QuackapiConsumeCreateOrDrop(string &rest, const string &noun, bool &drop, bool &or_replace, string &name,
                                 string &error);

//! The clauses a statement has had so far. Each may be given once: the last of two would silently win.
class QuackapiClausesSeen {
public:
	//! Notes the clause that `rest` starts with. Returns an error message when it was there before, or an empty string.
	string Repeats(const string &rest);

private:
	case_insensitive_set_t seen;
};
//! The message for a statement that has neither a clause nor AS where one is due.
string QuackapiUnexpectedClause(const string &rest, const string &statement);

//! Can this be the name of a header or a cookie? An empty name can, which stands for none.
bool QuackapiIsHttpToken(const string &name);

//! Consumes a `( ... )` group and returns the trimmed text inside. Parentheses in literals and quoted names do not
//! count.
bool QuackapiConsumeParens(string &rest, string &inner);
//! Consumes `(key = value, ...)` after WITH (`:=` works too) and passes each pair to `apply`, the key in lower case and
//! a quoted value or name without its quotes. A key given twice is an error, except `repeatable`. `apply` returns an
//! error message, or an empty string. Returns the first error, or an empty string.
string QuackapiConsumeOptions(string &rest, const std::function<string(const string &key, const string &value)> &apply,
                              const string &repeatable = string());

//! Reads the value of an option that is true or false. Returns an error message, or an empty string.
string QuackapiParseFlag(const string &key, const string &value, bool &flag);
//! Digits only, with an optional minus in front, that fit. False for 200.9, 3.7 and 99999999999.
bool QuackapiParseWholeNumber(const string &text, int32_t &number);
//! Reads the value of an option that is a whole number in a range. Returns an error message, or an empty string.
string QuackapiParseNumber(const string &key, const string &value, int32_t least, int32_t most, int32_t &number);

//! What a duration clause accepts and how its errors read.
struct QuackapiDurationRule {
	//! "timeout", "interval": the subject of the error messages.
	const char *noun;
	const char *negative_error;
	bool allow_milliseconds;
	//! Largest accepted count before its unit is applied; guards the multiplication.
	int64_t max_count;
};
//! `30`, `'30s'`, `'5m'`, `'1h'` or, where allowed, `'500ms'`. A bare number is seconds.
bool QuackapiParseDuration(const string &raw, const QuackapiDurationRule &rule, int64_t &milliseconds, string &error);

//! The canonical name of a type alias: INT, BOOL, TEXT, STRING and REAL. `name` is in upper case.
string QuackapiCanonicalTypeName(const string &name);

string QuackapiQuoteIdentifier(const string &identifier);
string QuackapiQuoteLiteral(const string &text);
//! a, b, c
string QuackapiJoinNames(const vector<string> &names);

} // namespace duckdb
