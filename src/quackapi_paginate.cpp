// PAGINATE BY: pages of a route's rows by key (keyset pagination).
//
// The page after a cursor starts at the first row whose keys come after the cursor's, so a page costs the same however
// far in it is, and rows added or removed meanwhile neither repeat nor hide others. OFFSET has neither property.

#include "quackapi_paginate.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/planner/planner.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_ddl.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_script.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

constexpr const char *PAGE_KEY_PREFIX = "page_key_";
constexpr int64_t DEFAULT_PAGE_ROWS = 100;
constexpr int64_t DEFAULT_MAX_PAGE_ROWS = 1000;
//! Far more than anyone pages by, and few enough that the generated condition stays small.
constexpr idx_t MAX_PAGE_KEYS = 8;

//! [ASC|DESC], which a comma may follow without a space.
void ConsumeDirection(string &rest, bool &descending) {
	auto end = rest.find_first_of(" ,");
	auto word = StringUtil::Upper(rest.substr(0, end));
	if (word != "ASC" && word != "DESC") {
		return;
	}
	descending = word == "DESC";
	rest = QuackapiTrim(rest.substr(word.size()));
}

bool ConsumeRowCount(string &rest, int64_t &count) {
	auto token = QuackapiConsumeToken(rest);
	if (token.empty() || token.size() > 9) {
		return false;
	}
	for (auto c : token) {
		if (!StringUtil::CharacterIsDigit(c)) {
			return false;
		}
	}
	count = std::stoll(token);
	return count > 0;
}

//! Types whose text is read back as the same value and whose order is the order of the values.
bool CanBePageKey(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::UUID:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
		return true;
	default:
		return type.IsNumeric();
	}
}

//! The handler's columns. Every parameter gets a NULL, because a query with one whose type is unknown has no columns
//! yet.
void DescribeHandler(Connection &con, const QuackapiRoute &route, vector<Identifier> &names,
                     vector<LogicalType> &types) {
	identifier_map_t<BoundParameterData> values;
	QuackapiReplaceParameters(route.handler_sql, [&](const string &name) -> string {
		values[Identifier(name)] = BoundParameterData(Value());
		return "$" + name;
	});
	con.context->RunFunctionInTransaction([&]() {
		for (auto &param : route.params) {
			if (!param.type_name.empty() && values.find(Identifier(param.name)) != values.end()) {
				auto type = TransformStringToLogicalType(param.type_name, *con.context);
				values[Identifier(param.name)] = BoundParameterData(Value(type));
			}
		}
		try {
			auto statements = con.ExtractStatements(route.handler_sql);
			Planner planner(*con.context);
			planner.parameter_data = values;
			planner.CreatePlan(std::move(statements[0]));
			names = planner.names;
			types = planner.types;
		} catch (std::exception &ex) {
			throw InvalidInputException("Invalid handler SQL for route \"%s\": %s", route.name,
			                            ErrorData(ex).RawMessage());
		}
	});
}

} // namespace

string QuackapiPageKeyParameter(idx_t index) {
	return PAGE_KEY_PREFIX + std::to_string(index + 1);
}

bool QuackapiIsPageKeyParameter(const string &name) {
	return StringUtil::StartsWith(StringUtil::Lower(name), PAGE_KEY_PREFIX);
}

string QuackapiParsePaginate(string &rest, QuackapiRoute &route) {
	if (!route.page_keys.empty()) {
		return "PAGINATE specified more than once";
	}
	if (!QuackapiConsumeKeyword(rest, "BY")) {
		return "Expected PAGINATE BY <column>";
	}
	while (true) {
		QuackapiPageKey key;
		if (!QuackapiConsumeIdentifier(rest, key.column)) {
			return "PAGINATE BY expects a column of the route's answer";
		}
		ConsumeDirection(rest, key.descending);
		for (auto &other : route.page_keys) {
			if (StringUtil::CIEquals(other.column, key.column)) {
				return "PAGINATE BY names \"" + key.column + "\" twice";
			}
		}
		route.page_keys.push_back(std::move(key));
		if (rest.empty() || rest[0] != ',') {
			break;
		}
		rest = QuackapiTrim(rest.substr(1));
	}
	if (route.page_keys.size() > MAX_PAGE_KEYS) {
		return "PAGINATE BY can have at most " + std::to_string(MAX_PAGE_KEYS) + " columns";
	}
	int64_t rows = DEFAULT_PAGE_ROWS;
	if (QuackapiConsumeKeyword(rest, "LIMIT") && !ConsumeRowCount(rest, rows)) {
		return "PAGINATE LIMIT expects a positive number of rows";
	}
	int64_t max_rows = MaxValue(rows, DEFAULT_MAX_PAGE_ROWS);
	if (QuackapiConsumeKeyword(rest, "MAX") && (!ConsumeRowCount(rest, max_rows) || max_rows < rows)) {
		return "PAGINATE MAX expects a number of rows that is at least LIMIT";
	}

	QuackapiParamSpec limit;
	limit.name = "limit";
	limit.type_name = "BIGINT";
	limit.has_default = true;
	limit.default_raw = std::to_string(rows);
	limit.default_variant = Value::BIGINT(rows);
	limit.has_ge = true;
	limit.ge = Value::BIGINT(1);
	limit.has_le = true;
	limit.le = Value::BIGINT(max_rows);
	route.params.push_back(std::move(limit));
	QuackapiParamSpec after;
	after.name = "after";
	after.type_name = "VARCHAR";
	after.has_default = true;
	after.default_is_null = true;
	route.params.push_back(std::move(after));
	return string();
}

void QuackapiPaginateHandler(Connection &con, QuackapiRoute &route) {
	if (route.method != "GET" && route.method != "HEAD") {
		throw InvalidInputException("PAGINATE is for GET routes; \"%s\" is a %s route", route.name, route.method);
	}
	if (route.stream) {
		throw InvalidInputException("PAGINATE cannot be used with stream := true");
	}
	if (route.response_format == "binary") {
		throw InvalidInputException("PAGINATE cannot be used with FORMAT binary, which answers one row");
	}
	if (QuackapiScript::Is(route.handler_sql)) {
		throw InvalidInputException(
		    "PAGINATE needs a handler that is one SELECT, not a $$ handler. A check that has to "
		    "run first can go in a BEFORE middleware");
	}
	string exec_param;
	if (QuackapiExecRouteParam(route.handler_sql, exec_param)) {
		throw InvalidInputException("PAGINATE cannot be used on a route that runs the SQL of its request");
	}
	auto reserve = [&](const string &name) {
		if (StringUtil::CIEquals(name, "limit") || StringUtil::CIEquals(name, "after") ||
		    QuackapiIsPageKeyParameter(name)) {
			throw InvalidInputException(
			    "PAGINATE adds the parameter \"%s\" itself, so route \"%s\" cannot use that name", name, route.name);
		}
	};
	QuackapiReplaceParameters(route.handler_sql, [&](const string &name) -> string {
		reserve(name);
		return "$" + name;
	});
	for (auto &segment : StringUtil::Split(route.pattern, '/')) {
		string name;
		bool rest;
		if (QuackapiPathCapture(segment, name, rest)) {
			reserve(name);
		}
	}
	idx_t added = 0;
	for (auto &param : route.params) {
		added += StringUtil::CIEquals(param.name, "limit") || StringUtil::CIEquals(param.name, "after");
		if (QuackapiIsPageKeyParameter(param.name)) {
			reserve(param.name);
		}
	}
	if (added != 2) {
		throw InvalidInputException("PAGINATE adds the parameters limit and after itself, so route \"%s\" cannot "
		                            "declare them",
		                            route.name);
	}

	auto statements = con.ExtractStatements(route.handler_sql);
	if (statements.size() != 1 || statements[0]->type != StatementType::SELECT_STATEMENT) {
		throw InvalidInputException("PAGINATE needs a handler that is one SELECT");
	}
	vector<Identifier> names;
	vector<LogicalType> types;
	DescribeHandler(con, route, names, types);

	string condition;
	string same_so_far;
	string order;
	for (idx_t i = 0; i < route.page_keys.size(); i++) {
		auto &key = route.page_keys[i];
		optional_idx found;
		for (idx_t col = 0; col < names.size(); col++) {
			if (StringUtil::CIEquals(names[col].GetIdentifierName(), key.column)) {
				if (found.IsValid()) {
					throw InvalidInputException("PAGINATE BY \"%s\": the answer has two columns of that name",
					                            key.column);
				}
				found = col;
			}
		}
		if (!found.IsValid()) {
			throw InvalidInputException(
			    "PAGINATE BY \"%s\": the handler returns no such column. The next page is found "
			    "by the values of the last row, so its keys must be in the answer",
			    key.column);
		}
		auto &type = types[found.GetIndex()];
		if (!CanBePageKey(type) || (type.id() == LogicalTypeId::VARCHAR && !StringType::GetCollation(type).empty())) {
			throw InvalidInputException("PAGINATE BY \"%s\": a column of type %s cannot be a key", key.column,
			                            type.ToString());
		}

		QuackapiParamSpec spec;
		spec.name = QuackapiPageKeyParameter(i);
		spec.type_name = type.ToString();
		spec.has_default = true;
		spec.default_is_null = true;
		route.params.push_back(std::move(spec));

		auto column = "page." + QuackapiQuoteIdentifier(key.column);
		if (type.id() == LogicalTypeId::VARCHAR) {
			// default_collation could make different texts equal, and the next page would skip one of them.
			column += " COLLATE \"binary\"";
		}
		auto value = "$" + QuackapiPageKeyParameter(i) + "::" + type.ToString();
		// NULLs come last in either direction.
		condition += (i == 0 ? "" : " OR ") + string("(") + same_so_far + value + " IS NOT NULL AND (" + column +
		             (key.descending ? " < " : " > ") + value + " OR " + column + " IS NULL))";
		same_so_far += column + " IS NOT DISTINCT FROM " + value + " AND ";
		order += (i == 0 ? "" : ", ") + column + (key.descending ? " DESC" : " ASC") + " NULLS LAST";
	}
	string inner = QuackapiTrim(route.handler_sql);
	while (!inner.empty() && inner.back() == ';') {
		inner = QuackapiTrim(inner.substr(0, inner.size() - 1));
	}
	route.handler_sql = "SELECT * FROM (" + inner + "\n) AS page WHERE $after::VARCHAR IS NULL OR " + condition +
	                    " ORDER BY " + order + " LIMIT $limit::BIGINT + 1";
}

string QuackapiEncodeCursor(const vector<Value> &keys) {
	string plain;
	for (auto &key : keys) {
		if (key.IsNull()) {
			plain += "n";
			continue;
		}
		auto text = key.ToString();
		plain += std::to_string(text.size()) + ":" + text;
	}
	return QuackapiBase64UrlEncode(plain);
}

bool QuackapiDecodeCursor(const string &cursor, idx_t count, vector<Value> &keys) {
	string plain;
	if (!QuackapiBase64UrlDecode(cursor, plain)) {
		return false;
	}
	idx_t pos = 0;
	while (pos < plain.size() && keys.size() < count) {
		if (plain[pos] == 'n') {
			keys.emplace_back();
			pos++;
			continue;
		}
		idx_t length = 0;
		idx_t digits = 0;
		for (; pos < plain.size() && StringUtil::CharacterIsDigit(plain[pos]) && digits < 9; pos++, digits++) {
			length = length * 10 + NumericCast<idx_t>(plain[pos] - '0');
		}
		if (digits == 0 || pos >= plain.size() || plain[pos] != ':' || length > plain.size() - pos - 1) {
			return false;
		}
		auto text = plain.substr(pos + 1, length);
		if (!Value::StringIsValid(text)) {
			return false;
		}
		keys.emplace_back(text);
		pos += 1 + length;
	}
	return pos == plain.size() && keys.size() == count;
}

QuackapiPageCut::QuackapiPageCut(vector<idx_t> columns_p, idx_t page_rows)
    : columns(std::move(columns_p)), left(page_rows) {
}

vector<Value> QuackapiPageCut::KeysAt(DataChunk &chunk, idx_t row) const {
	vector<Value> keys;
	for (auto col : columns) {
		keys.push_back(chunk.GetValue(col, row));
	}
	return keys;
}

idx_t QuackapiPageCut::Take(DataChunk &chunk) {
	const auto count = chunk.size();
	if (columns.empty() || !cursor.empty()) {
		return columns.empty() ? count : 0;
	}
	const auto taken = MinValue(count, left);
	left -= taken;
	if (left == 0 && taken > 0) {
		last_keys = KeysAt(chunk, taken - 1);
	}
	if (taken < count) {
		const auto next_keys = KeysAt(chunk, taken);
		bool same = true;
		for (idx_t i = 0; i < next_keys.size(); i++) {
			same = same && Value::NotDistinctFrom(next_keys[i], last_keys[i]);
		}
		if (same) {
			throw InvalidInputException("PAGINATE BY needs columns that no two rows have the same values in, and two "
			                            "rows have the same. Add a unique column, such as an id, to the end");
		}
		cursor = QuackapiEncodeCursor(last_keys);
	}
	return taken;
}

void QuackapiPageCut::Cut(DataChunk &chunk) {
	const auto taken = Take(chunk);
	if (taken < chunk.size()) {
		chunk.Slice(0, taken);
	}
}

string QuackapiNextPageLink(const string &target, const string &cursor) {
	string query;
	auto question = target.find('?');
	if (question != string::npos) {
		for (auto &part : StringUtil::Split(target.substr(question + 1), '&')) {
			auto name = StringUtil::Lower(part.substr(0, part.find('=')));
			if (part.empty() || name == "after") {
				continue;
			}
			// What a client may send unescaped, but would end the header's <...>.
			for (unsigned char c : part) {
				if (c <= 0x20 || c >= 0x7f || c == '<' || c == '>' || c == '"' || c == '#') {
					query += StringUtil::Format("%%%02X", static_cast<int>(c));
				} else {
					query += static_cast<char>(c);
				}
			}
			query += '&';
		}
	}
	return "<?" + query + "after=" + cursor + ">; rel=\"next\"";
}

} // namespace duckdb
