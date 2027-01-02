#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/query_result.hpp"
#include "quackapi_function_docs.hpp"

namespace duckdb {

struct ExpressionState;
class DatabaseInstance;

//! Shared helpers — one definition (not six byte-identical Trims / two JsonEscapes).

//! Trim whitespace and trailing ';'.
string QuackapiTrim(const string &input);
//! The media type of a Content-Type header: in lower case and without parameters.
string QuackapiMediaType(const string &content_type);
bool QuackapiIsJsonMediaType(const string &media);

//! JSON string escape including control bytes as \u00XX (auth + OpenAPI + responses).
string QuackapiJsonEscape(const string &input);
//! `text` as a JSON string.
string QuackapiQuoteJson(const string &text);

bool QuackapiIsJson(const string &text);
bool QuackapiIsJsonObject(const string &text);
//! `patch` merged into `json` as RFC 7396 says: objects merge, null removes, anything else replaces.
string QuackapiMergeJson(const string &json, const string &patch);

//! An exec route's handler is exactly one named parameter (`AS $sql`). The
//! request binds that parameter and quackapi executes its text as SQL on the
//! request connection instead of preparing the handler. Returns the parameter
//! name. $claims_* names are server-bound, never request SQL, so they do not
//! qualify.
bool QuackapiExecRouteParam(const string &handler_sql, string &param_name);

//! Collect native query rows as a LIST<VARIANT> with one fixed STRUCT type per result.
//! The byte limit measures DuckDB's native binary serialization of the complete list,
//! including list, schema and row overhead; it is not an estimate of heap usage.
struct QuackapiTypedResult {
	Value rows;
	Value columns;
	QuackapiTypedResult();
};

class QuackapiTypedRowsTooLarge : public InvalidInputException {
public:
	explicit QuackapiTypedRowsTooLarge(const string &message) : InvalidInputException(message) {
	}
};

class QuackapiTypedRowCollector {
public:
	QuackapiTypedRowCollector(vector<string> names, vector<LogicalType> types, idx_t max_bytes);
	void AppendRow(vector<Value> values);
	void AppendChunk(const DataChunk &chunk);
	QuackapiTypedResult Finish();

private:
	idx_t column_count;
	LogicalType row_type;
	//! What a row is before it becomes a VARIANT.
	LogicalType variant_row_type;
	vector<Value> rows;
	idx_t max_bytes;
	idx_t empty_rows_bytes;
	idx_t empty_result_bytes;
	idx_t row_payload_bytes = 0;
};

//! group prefix + path, once at CREATE time. Rejects a path that already has the prefix (quackapi_ddl.cpp).
string QuackapiJoinGroupPrefix(const string &prefix, const string &path);

//===--------------------------------------------------------------------===//
// DDL from the 2.0 token view
//
// DuckDB 2.0 hands a parser extension the tokens of the statement it could not
// parse (comments dropped, every literal byte for byte) instead of the query
// text. The statement is rebuilt from them - one space between tokens, none
// inside f(x), t.c, x::t, T[], $p - and the string grammar of each noun parses
// that. Literals and quoted identifiers come back verbatim; only whitespace and
// comments between tokens change. The rebuilt text is re-tokenized and must give
// the same tokens, and two adjacent string literals are refused (whether they
// concatenate depends on a newline the token view drops).
//===--------------------------------------------------------------------===//

using quackapi_string_parse_t = ParserExtensionParseResult (*)(ParserExtensionInfo *, const string &);

//! The statement at the head of tokens as SQL text, and how many tokens it spans (excluding its ';').
bool QuackapiTokensToSql(const vector<SimpleToken> &tokens, idx_t &statement_tokens, string &sql, string &error);

ParserExtensionParseResult QuackapiParseTokens(ParserExtensionInfo *info, const vector<SimpleToken> &tokens,
                                               quackapi_string_parse_t parse);

template <quackapi_string_parse_t PARSE>
ParserExtensionParseResult QuackapiTokenParse(ParserExtensionInfo *info, const vector<SimpleToken> &tokens) {
	return QuackapiParseTokens(info, tokens, PARSE);
}

//===--------------------------------------------------------------------===//
// Function signatures in 2.0
//===--------------------------------------------------------------------===//

//! `type` with VARCHAR in place of TYPE, however deep.
LogicalType QuackapiTypesAsText(const LogicalType &type);

//! Optional named parameters are a typed "**kwargs" schema on the signature: a call that omits one leaves it out
//! of input.named_parameters, as before.
inline void AddNamedParameter(TableFunction &fn, const char *name, const LogicalType &type) {
	auto &signature = fn.GetSignature();
	auto add = [&](TypedKwargs &options) {
		options.Add(name, type);
	};
	if (signature.GetTypedKwargs()) {
		signature.ExtendTypedKwargs(add);
	} else {
		signature.WithTypedKwargs("options", add);
	}
}

//! The value of a named parameter; NULL when the call left it out.
inline Value NamedArgument(const TableFunctionBindInput &input, const char *name) {
	auto entry = input.named_parameters.find(name);
	return entry == input.named_parameters.end() ? Value() : entry->second;
}

//! Reuse an overload's implementation and typed keyword schema with different positional parameters.
inline TableFunction WithPositionalArguments(TableFunction fn, vector<LogicalType> arguments) {
	FunctionSignature signature(std::move(arguments), fn.GetSignature().GetReturnType());
	auto kwargs = fn.GetSignature().GetTypedKwargs();
	if (kwargs) {
		signature.AddTypedKwargs("options", *kwargs);
	}
	fn.GetSignature() = std::move(signature);
	return fn;
}

inline TableFunction WithoutPositionalArguments(TableFunction fn) {
	return WithPositionalArguments(std::move(fn), {});
}

//! Throws the result's error, if it has one.
unique_ptr<QueryResult> QuackapiChecked(unique_ptr<QueryResult> result);
//! The values of each row of a result that has been collected.
vector<vector<Value>> QuackapiRows(QueryResult &result);

//! For a scalar function with effects: one call per row. A NULL among the first `required` arguments gives NULL
//! without a call.
void QuackapiCallPerRow(DataChunk &args, ExpressionState &state, Vector &result, idx_t required,
                        Value (*call)(DatabaseInstance &db, const vector<Value> &arguments));

//! The parts of a path between its slashes, without empty ones.
vector<string> QuackapiSplitPath(const string &path);

//! Whether the type holds whole numbers of any size. DuckDB rounds the text "1.5" when it casts it to one, so that is
//! for the caller to refuse.
bool QuackapiIsWholeNumber(const LogicalType &type);

//! Whether requests with this method carry a body: POST, PUT and PATCH.
bool QuackapiMethodHasBody(const string &method);

//! A VARCHAR, NULL when `text` is empty.
Value QuackapiTextOrNull(const string &text);
Value QuackapiTextList(const vector<string> &texts);
//! A MAP(VARCHAR, VARCHAR). Bytes that are not UTF-8 become '?'.
Value QuackapiTextMap(const vector<std::pair<string, string>> &pairs);

//! Reads one segment of a route's path. True for a capture: :name, {name}, or {name:path}, whose `rest` is set
//! because it takes the rest of the path, slashes included.
bool QuackapiPathCapture(const string &segment, string &name, bool &rest);

//! Letters, digits and '_', not starting with a digit: a name that SQL can write as $name.
bool QuackapiIsParameterName(const string &name);

//! Refuses a path that can never work: text around a capture, a type such as {id:int}, a name that is empty or used
//! twice, {name:path} before the end, and '?' or '#'. True when the path has captures.
bool QuackapiCheckPath(const string &pattern);

//! A request path as routes read it: one slash between segments.
string QuackapiSingleSlashes(const string &path);

//! `error` without the connection string of a Postgres or MySQL database that could not be reached. DuckDB's extensions
//! put it in the message, password included, and most errors are the client's to read.
string QuackapiWithoutConnection(string error);

//! DuckDB's message for a client: without the SQL that it quotes, and without connection strings.
string QuackapiWithoutSql(const string &message);

//! True when a segment is "." or "..", which a file system or another server takes for a different path.
bool QuackapiHasDotSegment(const string &path);

//! Value::DefaultTryCastAs with an out-parameter (2.0 returns an optional).
inline bool QuackapiTryCast(const Value &value, const LogicalType &type, Value &out, string *error = nullptr) {
	auto cast = value.DefaultTryCastAs(type, error);
	if (!cast) {
		return false;
	}
	out = std::move(*cast);
	return true;
}

//! Result column names as plain strings, for the serializers. A name that repeats gets the suffix that DuckDB gives it
//! in CREATE TABLE AS (id, id_1), because readers of a JSON object keep only one value per key.
vector<string> QuackapiNames(const vector<Identifier> &names);

//! Percent-encodes what an address in a header may not hold: spaces, text outside ASCII, quotes and brackets. A percent
//! sign stays, so an address that is encoded already does not change.
string QuackapiEscapeAddress(const string &address);

} // namespace duckdb
