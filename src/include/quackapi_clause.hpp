#pragma once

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
//! What a DROP takes: exactly one name.
bool QuackapiIsSingleName(const string &text);
//! Letters, digits, '_' and '-' only.
bool QuackapiIsDashedName(const string &text);

//! A '...' literal starting at text[start], '' unescaped; `end` is the position after the closing quote.
bool QuackapiReadQuoted(const string &text, idx_t start, string &out, idx_t &end);
//! Consumes a '...' literal, '' unescaped.
bool QuackapiConsumeQuoted(string &rest, string &out);
//! Consumes a bare identifier (up to whitespace or a comma) or a "quoted" one, "" unescaped.
bool QuackapiConsumeIdentifier(string &rest, string &out);

//! Consumes a `( ... )` group and returns the trimmed text inside. Parentheses in '...' literals do not count.
bool QuackapiConsumeParens(string &rest, string &inner);
//! Consumes `(key = value, ...)` after WITH (`:=` works too) and passes each pair to `apply`, the key in lower case and
//! a quoted value without its quotes. `apply` returns an error message, or an empty string. Returns the first error, or
//! an empty string.
string QuackapiConsumeOptions(string &rest, const std::function<string(const string &key, const string &value)> &apply);

//! Reads the value of an option that is true or false. Returns an error message, or an empty string.
string QuackapiParseFlag(const string &key, const string &value, bool &flag);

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
