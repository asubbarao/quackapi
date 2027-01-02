#include "quackapi_postgres_call.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_state.hpp"
#include "quackapi_tenant.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/log_type.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "quackapi_validation.hpp"
#include "re2/re2.h"

#include <sys/stat.h>

namespace duckdb {

static bool IsPlainFunction(const FunctionExpression &function, const char *name) {
	return function.GetQualifiedName().Catalog().empty() && function.GetQualifiedName().Schema().empty() &&
	       function.FunctionName() == Identifier(name) && !function.Distinct() && !function.Filter() &&
	       (!function.OrderBy() || function.OrderBy()->orders.empty()) && !function.ExportState();
}

static bool ReadConstant(const ParsedExpression &expression, Value &result) {
	if (expression.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	result = expression.Cast<ConstantExpression>().GetLiteral().ToValue();
	return true;
}

static bool ReadArgument(const ParsedExpression &expression, QuackapiPostgresCall::Argument &result) {
	reference<const ParsedExpression> inner(expression);
	if (expression.GetExpressionClass() == ExpressionClass::CAST) {
		auto &cast = expression.Cast<CastExpression>();
		if (cast.IsTryCast()) {
			return false;
		}
		// Built-in types only: a type someone created can be dropped or changed later.
		result.cast_type = UnboundType::TryDefaultBind(cast.TargetType());
		if (result.cast_type.id() == LogicalTypeId::INVALID || result.cast_type.id() == LogicalTypeId::UNBOUND) {
			return false;
		}
		inner = cast.Child();
	}
	if (inner.get().GetExpressionClass() == ExpressionClass::PARAMETER) {
		result.parameter = inner.get().Cast<ParameterExpression>().Identifier();
		return true;
	}
	return ReadConstant(inner.get(), result.constant);
}

static bool ReadArguments(const ParsedExpression &expression, QuackapiPostgresCall &call) {
	if (expression.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	auto &row = expression.Cast<FunctionExpression>();
	if (!IsPlainFunction(row, "row")) {
		return false;
	}
	for (auto &child : row.GetArguments()) {
		QuackapiPostgresCall::Argument argument;
		if (child.HasName() || !ReadArgument(child.GetExpression(), argument)) {
			return false;
		}
		call.arguments.push_back(std::move(argument));
	}
	call.has_params = true;
	return !call.arguments.empty();
}

//! One item of a select list that only names, casts and renames the function's columns.
static bool ReadColumn(const ParsedExpression &expression, QuackapiPostgresCall::Column &result) {
	reference<const ParsedExpression> inner(expression);
	if (expression.GetExpressionClass() == ExpressionClass::CAST) {
		auto &cast = expression.Cast<CastExpression>();
		// Without a name of its own, DuckDB names the column after the whole cast, unless the cast is of COLUMNS(...).
		if (cast.IsTryCast() ||
		    (!expression.HasAlias() && cast.Child().GetExpressionClass() != ExpressionClass::STAR)) {
			return false;
		}
		result.cast_type = UnboundType::TryDefaultBind(cast.TargetType());
		if (result.cast_type.id() == LogicalTypeId::INVALID || result.cast_type.id() == LogicalTypeId::UNBOUND) {
			return false;
		}
		inner = cast.Child();
	}
	if (inner.get().GetExpressionClass() == ExpressionClass::STAR) {
		// COLUMNS('pattern'), which keeps the columns' names. An alias can rewrite them, so that is the planner's.
		auto &star = inner.get().Cast<StarExpression>();
		Value pattern;
		if (!star.IsColumns() || expression.HasAlias() || inner.get().HasAlias() || !star.RelationName().empty() ||
		    !star.ExcludeList().empty() || !star.ReplaceList().empty() || !star.RenameList().empty() ||
		    !star.Expression() || !ReadConstant(*star.Expression(), pattern) || pattern.IsNull() ||
		    pattern.type().id() != LogicalTypeId::VARCHAR) {
			return false;
		}
		auto compiled = make_shared_ptr<duckdb_re2::RE2>(StringValue::Get(pattern));
		if (!compiled->ok()) {
			return false;
		}
		result.pattern = std::move(compiled);
		return true;
	}
	if (inner.get().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return false;
	}
	auto &column = inner.get().Cast<ColumnRefExpression>();
	if (column.IsQualified()) {
		return false;
	}
	result.source = column.GetColumnName();
	result.name = expression.HasAlias() ? expression.GetAlias() : result.source;
	return true;
}

//! The function call in `SELECT * FROM f(...)` or `SELECT a, b::T AS c FROM f(...)`, when the statement is exactly
//! that. `columns` stays empty for the star.
static optional_ptr<const FunctionExpression> OnlyTableFunction(const SQLStatement &statement,
                                                                vector<QuackapiPostgresCall::Column> &columns) {
	if (statement.type != StatementType::SELECT_STATEMENT) {
		return nullptr;
	}
	auto &query = *statement.Cast<SelectStatement>().node;
	if (query.type != QueryNodeType::SELECT_NODE || !query.modifiers.empty() || !query.cte_map.map.empty()) {
		return nullptr;
	}
	auto &node = query.Cast<SelectNode>();
	if (node.select_list.empty() || node.where_clause || node.having || node.qualify || node.sample ||
	    !node.groups.group_expressions.empty() || !node.groups.grouping_sets.empty() ||
	    node.aggregate_handling != AggregateHandling::STANDARD_HANDLING) {
		return nullptr;
	}
	if (node.select_list.size() == 1 && node.select_list[0]->GetExpressionClass() == ExpressionClass::STAR &&
	    !node.select_list[0]->Cast<StarExpression>().IsColumns()) {
		auto &star = node.select_list[0]->Cast<StarExpression>();
		if (!star.RelationName().empty() || !star.ExcludeList().empty() || !star.ReplaceList().empty() ||
		    !star.RenameList().empty() || star.Expression()) {
			return nullptr;
		}
	} else {
		for (auto &item : node.select_list) {
			QuackapiPostgresCall::Column column;
			if (!ReadColumn(*item, column)) {
				return nullptr;
			}
			columns.push_back(std::move(column));
		}
	}
	if (!node.from_table || node.from_table->type != TableReferenceType::TABLE_FUNCTION) {
		return nullptr;
	}
	auto &table = node.from_table->Cast<TableFunctionRef>();
	if (table.subquery || table.sample || !table.column_name_alias.empty() ||
	    table.with_ordinality != OrdinalityType::WITHOUT_ORDINALITY || !table.function ||
	    table.function->GetExpressionClass() != ExpressionClass::FUNCTION) {
		return nullptr;
	}
	return &table.function->Cast<FunctionExpression>();
}

//! What may stand before a parenthesis in a statement that leaves its session alone: keywords, types, and functions
//! of Postgres and MySQL that only compute. A function that is not here may be one that somebody wrote, and may
//! change the session, for example to say which user the statements that follow are for.
static bool IsHarmlessBeforeParenthesis(const string &word) {
	static const unordered_set<string> WORDS {
	    // Keywords
	    "", "all", "and", "any", "array", "as", "between", "by", "case", "conflict", "distinct", "else", "except",
	    "exists", "filter", "from", "having", "in", "intersect", "interval", "is", "join", "key", "lateral", "like",
	    "limit", "materialized", "not", "offset", "on", "or", "over", "returning", "row", "select", "sets", "some",
	    "then", "union", "using", "values", "when", "where", "within", "group",
	    // Types
	    "bit", "char", "character", "decimal", "numeric", "time", "timestamp", "timestamptz", "varchar", "varying",
	    // Aggregates and window functions
	    "array_agg", "avg", "bool_and", "bool_or", "count", "cume_dist", "dense_rank", "every", "first_value",
	    "group_concat", "grouping", "json_agg", "json_arrayagg", "json_object_agg", "json_objectagg", "jsonb_agg",
	    "jsonb_object_agg", "lag", "last_value", "lead", "max", "min", "mode", "nth_value", "ntile", "percent_rank",
	    "percentile_cont", "percentile_disc", "rank", "row_number", "stddev", "stddev_pop", "stddev_samp", "string_agg",
	    "sum", "var_pop", "var_samp", "variance",
	    // Conditions, casts and numbers
	    "abs", "cast", "ceil", "ceiling", "coalesce", "convert", "exp", "floor", "greatest", "if", "ifnull", "isnull",
	    "least", "ln", "log", "mod", "nullif", "pow", "power", "random", "round", "sign", "sqrt", "trunc", "truncate",
	    // Text
	    "ascii", "bit_length", "btrim", "char_length", "character_length", "chr", "concat", "concat_ws", "crc32",
	    "decode", "encode", "format", "from_base64", "hex", "initcap", "instr", "left", "length", "locate", "lower",
	    "lpad", "ltrim", "md5", "octet_length", "overlay", "position", "regexp_like", "regexp_match", "regexp_replace",
	    "repeat", "replace", "reverse", "right", "rpad", "rtrim", "sha1", "sha2", "sha224", "sha256", "sha384",
	    "sha512", "split_part", "starts_with", "strpos", "substr", "substring", "substring_index", "to_base64",
	    "to_char", "to_hex", "to_number", "translate", "trim", "unhex", "upper",
	    // Dates and times
	    "age", "curdate", "current_date", "current_time", "current_timestamp", "date", "date_add", "date_bin",
	    "date_format", "date_part", "date_sub", "date_trunc", "datediff", "day", "dayofmonth", "dayofweek", "extract",
	    "from_unixtime", "hour", "last_day", "make_date", "make_interval", "make_timestamp", "minute", "month", "now",
	    "quarter", "second", "str_to_date", "timestampdiff", "to_date", "to_timestamp", "unix_timestamp",
	    "utc_timestamp", "week", "weekday", "year",
	    // Arrays, JSON, search and the rest
	    "array_length", "array_position", "array_to_string", "cardinality", "gen_random_uuid", "generate_series",
	    "json_array", "json_array_elements", "json_array_elements_text", "json_array_length", "json_build_array",
	    "json_build_object", "json_contains", "json_each", "json_extract", "json_extract_path_text", "json_length",
	    "json_object", "json_unquote", "jsonb_array_elements", "jsonb_array_elements_text", "jsonb_array_length",
	    "jsonb_build_array", "jsonb_build_object", "jsonb_each", "jsonb_extract_path_text", "jsonb_set", "match",
	    "against", "plainto_tsquery", "row_to_json", "string_to_array", "to_json", "to_jsonb", "to_tsquery",
	    "to_tsvector", "ts_rank", "unnest", "uuid", "websearch_to_tsquery"};
	return WORDS.count(word) != 0;
}

//! A statement that starts as a read can only read, except WITH, which may come before a write.
static bool MayWrite(const string &sql) {
	auto text = StringUtil::Lower(sql);
	idx_t start = 0;
	while (start < text.size() && (StringUtil::CharacterIsSpace(text[start]) || text[start] == '(')) {
		start++;
	}
	idx_t stop = start;
	while (stop < text.size() && StringUtil::CharacterIsAlpha(text[stop])) {
		stop++;
	}
	const auto first = text.substr(start, stop - start);
	if (first == "with") {
		return text.find("insert") != string::npos || text.find("update") != string::npos ||
		       text.find("delete") != string::npos || text.find("replace") != string::npos;
	}
	return first != "select" && first != "values" && first != "table";
}

//! Whether nothing in `sql` suggests that it leaves something behind in its session. It errs on the side of no:
//! a statement that is wrongly suspected only gets its connection reset, as every statement did before.
static bool LeavesSessionAlone(const string &sql, bool mysql) {
	auto text = StringUtil::Lower(sql);
	for (auto &c : text) {
		if (StringUtil::CharacterIsSpace(c)) {
			c = ' ';
		}
	}
	// Every statement that sets, prepares, locks or begins something starts with its own keyword, so a statement
	// that starts as a read or a write of rows, and stands alone, is none of them wherever else such a word occurs:
	// OFFSET, UPDATE ... SET and a column called "begin" are no reason for a reset.
	idx_t start = 0;
	while (start < text.size() && (text[start] == ' ' || text[start] == '(')) {
		start++;
	}
	idx_t stop = start;
	while (stop < text.size() && StringUtil::CharacterIsAlpha(text[stop])) {
		stop++;
	}
	static const unordered_set<string> ROW_STATEMENTS {"select", "insert", "update",  "delete",
	                                                   "with",   "values", "replace", "table"};
	if (ROW_STATEMENTS.count(text.substr(start, stop - start)) == 0) {
		return false;
	}
	auto semicolon = text.find(';');
	if (semicolon != string::npos && text.find_first_not_of(' ', semicolon + 1) != string::npos) {
		return false;
	}
	// What a row statement can still do to its session: functions and variables that set something, SELECT ... INTO
	// a temporary table, and whatever a comment hides from this check. In MySQL @ is a variable and # a comment; in
	// Postgres both are operators.
	vector<string> suspects {"set_config",     "pg_temp",    "advisory",  "get_lock", "search_path",
	                         "last_insert_id", "found_rows", "row_count", "/*",       "--"};
	if (mysql) {
		suspects.push_back("@");
		suspects.push_back("#");
	}
	for (auto &suspect : suspects) {
		if (text.find(suspect) != string::npos) {
			return false;
		}
	}
	// Postgres turns an UPDATE of this view into a SET.
	if (text.find("pg_settings") != string::npos && text.find("update") != string::npos) {
		return false;
	}
	for (idx_t at = text.find("temp"); at != string::npos; at = text.find("temp", at + 1)) {
		auto is_word_part = [&text](idx_t i) {
			return i < text.size() && (StringUtil::CharacterIsAlphaNumeric(text[i]) || text[i] == '_');
		};
		auto end = at + (text.compare(at, 9, "temporary") == 0 ? 9 : 4);
		if ((at == 0 || !is_word_part(at - 1)) && !is_word_part(end)) {
			return false;
		}
	}
	auto word_before = [&text](idx_t &end) {
		while (end > 0 && text[end - 1] == ' ') {
			end--;
		}
		auto begin = end;
		// A quoted or qualified name is one word, and never on the list.
		while (begin > 0 && (StringUtil::CharacterIsAlphaNumeric(text[begin - 1]) ||
		                     string("_$.\"`").find(text[begin - 1]) != string::npos ||
		                     static_cast<unsigned char>(text[begin - 1]) >= 0x80)) {
			begin--;
		}
		auto word = text.substr(begin, end - begin);
		end = begin;
		return word;
	};
	for (idx_t at = text.find('('); at != string::npos; at = text.find('(', at + 1)) {
		auto end = at;
		if (!IsHarmlessBeforeParenthesis(word_before(end)) && word_before(end) != "into") {
			// Not the column list of INSERT INTO table (...) either.
			return false;
		}
	}
	return true;
}

constexpr uint32_t MAX_REFUSALS = 3;
constexpr idx_t MAX_PREPARED = 100;
constexpr idx_t MAX_LITERALS = 8192;

//! `values` as the argument list of EXECUTE. False when one of them has to go to Postgres as a parameter.
static bool WriteLiterals(const vector<Value> &values, string &result) {
	for (auto &value : values) {
		result += result.empty() ? "" : ", ";
		if (value.IsNull()) {
			result += "NULL";
			continue;
		}
		switch (value.type().id()) {
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::FLOAT:
		case LogicalTypeId::DOUBLE:
			result += "'" + value.ToString() + "'";
			break;
		case LogicalTypeId::VARCHAR: {
			auto &text = StringValue::Get(value);
			// WHY no backslash: whether it escapes the next character depends on the session's settings, and in some
			// client encodings it is the second half of a character. A quote is neither, so doubling it is enough.
			if (text.size() > MAX_LITERALS || text.find('\\') != string::npos || text.find('\0') != string::npos) {
				return false;
			}
			result += "'" + StringUtil::Replace(text, "'", "''") + "'";
			break;
		}
		default:
			return false;
		}
	}
	return result.size() <= MAX_LITERALS;
}

//! Whether the user leaves it to the extension how values travel, which for a statement with parameters is binary.
static bool SendsBinary(ClientContext &context) {
	Value mode, text;
	return (!context.TryGetCurrentSetting("pg_query_mode", mode) || mode.IsNull() ||
	        StringUtil::CIEquals(mode.ToString(), "auto")) &&
	       (!context.TryGetCurrentSetting("pg_use_text_protocol", text) || text.IsNull() || !BooleanValue::Get(text));
}

shared_ptr<const QuackapiPostgresCall> QuackapiPostgresCall::TryCreate(Connection &con, const SQLStatement &statement) {
	auto call = make_shared_ptr<QuackapiPostgresCall>();
	auto function = OnlyTableFunction(statement, call->columns);
	if (!function) {
		return nullptr;
	}
	if (IsPlainFunction(*function, "postgres_query")) {
		call->extension = "postgres";
	} else if (IsPlainFunction(*function, "mysql_query")) {
		// MySQL commits each statement by itself unless told otherwise, which is what one statement needs.
		call->extension = "mysql";
		call->use_transaction = false;
	} else if (IsPlainFunction(*function, "sqlite_query")) {
		// SQLite is a file: there is no connection to borrow, and no transaction beyond the statement's own.
		call->extension = "sqlite";
		call->use_transaction = false;
	} else {
		return nullptr;
	}
	vector<string> positional;
	for (auto &argument : function->GetArguments()) {
		auto &expression = argument.GetExpression();
		Value constant;
		if (!argument.HasName()) {
			if (!ReadConstant(expression, constant) || constant.IsNull() ||
			    constant.type().id() != LogicalTypeId::VARCHAR) {
				return nullptr;
			}
			positional.push_back(StringValue::Get(constant));
		} else if (argument.GetName() == Identifier("params")) {
			if (call->has_params || !ReadArguments(expression, *call)) {
				return nullptr;
			}
		} else if (call->extension == "postgres" && argument.GetName() == Identifier("use_transaction")) {
			if (!ReadConstant(expression, constant) || constant.IsNull() ||
			    constant.type().id() != LogicalTypeId::BOOLEAN) {
				return nullptr;
			}
			call->use_transaction = BooleanValue::Get(constant);
		} else {
			return nullptr;
		}
	}
	if (positional.size() != 2) {
		return nullptr;
	}
	call->database = std::move(positional[0]);
	call->sql = std::move(positional[1]);
	call->leaves_session_alone = LeavesSessionAlone(call->sql, call->extension == "mysql");
	call->writes = MayWrite(call->sql);
	if (call->extension == "postgres" && call->has_params && call->leaves_session_alone &&
	    call->sql.find(';') == string::npos) {
		call->prepared_name = "quackapi_" + std::to_string(Hash(call->sql.c_str(), call->sql.size()));
	}
	if (call->extension == "sqlite") {
		return std::move(call);
	}

	// 'force' treats max_connections as how many connections to keep, so borrowing one directly breaks no promise.
	// 'wait' and 'try' treat it as a limit, and a pool of size zero keeps nothing to borrow.
	auto pool = con.Query("SELECT acquire_mode = 'force' AND max_connections > 0, max_connections FROM " +
	                          call->extension + "_configure_pool() WHERE lower(catalog_name) = lower(?)",
	                      Value(call->database));
	if (pool->HasError() || pool->RowCount() != 1) {
		return nullptr;
	}
	auto limits = pool->Fetch();
	auto usable = limits->GetValue(0, 0);
	if (!usable.IsNull() && BooleanValue::Get(usable)) {
		call->kept_limit = NumericCast<idx_t>(limits->GetValue(1, 0).GetValue<int64_t>()) / 2;
	}
	if (usable.IsNull() || !BooleanValue::Get(usable)) {
		// Connections that earlier requests left waiting would count against the limit this pool now has.
		auto &context = *con.context;
		auto &kept = QuackapiState::Get(*context.db).KeptConnections();
		if (kept.Any()) {
			context.RunFunctionInTransaction([&]() { kept.CloseAll(context); });
		}
		return nullptr;
	}
	return std::move(call);
}

namespace {

//! The table function an unqualified name resolves to, unless it is a macro or has overloads to choose from.
shared_ptr<const TableFunction> FindTableFunction(ClientContext &context, const char *name) {
	auto entry =
	    Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_FUNCTION_ENTRY, QualifiedName(Identifier(name))),
	                      OnEntryNotFound::RETURN_NULL);
	if (!entry || entry->type != CatalogType::TABLE_FUNCTION_ENTRY) {
		return nullptr;
	}
	auto &functions = entry->Cast<TableFunctionCatalogEntry>().functions;
	return functions.Size() == 1 ? functions.GetFunctionByOffset(0) : nullptr;
}

//! A bound call of one of the Postgres extension's table functions.
class PostgresFunctionCall {
public:
	PostgresFunctionCall(ClientContext &context, const shared_ptr<const TableFunction> &definition,
	                     const string &database, const string &sql, named_argument_map_t named)
	    : context(context), function(definition) {
		vector<Value> inputs {Value(database), Value(sql)};
		vector<LogicalType> no_types;
		vector<Identifier> no_names;
		TableFunctionRef ref;
		function.GetSignature().FillNamedDefaults(context, named);
		function.SetCallArguments(inputs, named);
		TableFunctionBindInput input(inputs, named, no_types, no_names, function.function_info.get(), nullptr, function,
		                             ref);
		bind_data = function.bind(context, input, types, names);
	}

	//! Sends the statement when it returns no columns; otherwise the first Scan() sends it.
	void Start() {
		vector<column_t> columns;
		for (idx_t i = 0; i < types.size(); i++) {
			columns.push_back(i);
		}
		TableFunctionInitInput input(bind_data.get(), std::move(columns), vector<idx_t>(), nullptr);
		global_state = function.init_global(context, input);
		ThreadContext thread(context);
		ExecutionContext execution(context, thread, nullptr);
		local_state = function.init_local(execution, input, global_state.get());
	}

	//! Has Scan() return `columns` of the function's result. False when one of them names no column, or several.
	bool Select(const vector<QuackapiPostgresCall::Column> &columns) {
		for (auto &column : columns) {
			if (column.pattern) {
				// As DuckDB expands it: in the result's order, and an error when nothing matches.
				const auto before = sources.size();
				for (idx_t i = 0; i < names.size(); i++) {
					if (!duckdb_re2::RE2::PartialMatch(names[i].GetIdentifierName(), *column.pattern)) {
						continue;
					}
					sources.push_back(i);
					selected_types.push_back(column.cast_type.id() == LogicalTypeId::INVALID ? types[i]
					                                                                         : column.cast_type);
					selected_names.push_back(names[i]);
				}
				if (sources.size() == before) {
					return false;
				}
				continue;
			}
			optional_idx source;
			for (idx_t i = 0; i < names.size(); i++) {
				if (names[i] == column.source) {
					if (source.IsValid()) {
						return false;
					}
					source = i;
				}
			}
			if (!source.IsValid()) {
				return false;
			}
			sources.push_back(source.GetIndex());
			selected_types.push_back(column.cast_type.id() == LogicalTypeId::INVALID ? types[source.GetIndex()]
			                                                                         : column.cast_type);
			selected_names.push_back(column.name);
		}
		return true;
	}

	const vector<Identifier> &Names() const {
		return sources.empty() ? names : selected_names;
	}

	//! `request` is the context that a deadline or a client that went away interrupts. The call may run in another.
	unique_ptr<ColumnDataCollection> Scan(const ClientContext &request) {
		auto &result_types = sources.empty() ? types : selected_types;
		auto rows = make_uniq<ColumnDataCollection>(Allocator::Get(context), result_types);
		DataChunk chunk;
		chunk.Initialize(Allocator::Get(context), types);
		DataChunk selected;
		if (!sources.empty()) {
			selected.Initialize(Allocator::Get(context), selected_types);
		}
		while (true) {
			if (request.IsInterrupted()) {
				throw InterruptException();
			}
			chunk.Reset();
			TableFunctionInput input(bind_data.get(), local_state.get(), global_state.get());
			function.function(context, input, chunk);
			if (chunk.size() == 0) {
				return rows;
			}
			if (sources.empty()) {
				rows->Append(chunk);
				continue;
			}
			selected.Reset();
			for (idx_t i = 0; i < sources.size(); i++) {
				auto &source = chunk.data[sources[i]];
				if (selected_types[i] == types[sources[i]]) {
					selected.data[i].Reference(source);
				} else {
					// As a cast in a planned query would: an error for a value that does not fit.
					VectorOperations::Cast(context, source, selected.data[i], chunk.size());
				}
			}
			selected.SetCardinality(chunk.size());
			rows->Append(selected);
		}
	}

	vector<LogicalType> types;
	vector<Identifier> names;

private:
	ClientContext &context;
	vector<idx_t> sources;
	vector<LogicalType> selected_types;
	vector<Identifier> selected_names;
	BoundTableFunction function;
	unique_ptr<FunctionData> bind_data;
	unique_ptr<GlobalTableFunctionState> global_state;
	unique_ptr<LocalTableFunctionState> local_state;
};

Value CallScalar(ClientContext &context, const string &function, vector<Value> values) {
	vector<unique_ptr<Expression>> children;
	for (auto &value : values) {
		children.push_back(make_uniq<BoundConstantExpression>(std::move(value)));
	}
	FunctionBinder binder(context);
	auto bound = binder.BindScalarFunction(Identifier::DefaultSchema(), Identifier(function), std::move(children));
	return ExpressionExecutor::EvaluateScalar(context, *bound, true);
}

//! Gives a connection back to its extension's pool, which rolls back an open transaction and resets the session,
//! or closes the connection when that fails. One of a database that was detached since is gone with its pool.
void BackToPool(ClientContext &context, const QuackapiKeptConnections::Kept &kept) {
	try {
		auto attached = DatabaseManager::Get(context).GetDatabase(context, Identifier(kept.database));
		if (attached && attached->GetCatalog().GetCatalogType() == kept.extension &&
		    attached->GetCatalog().GetOid() == kept.catalog) {
			CallScalar(context, kept.extension + "_close_pinned_connection",
			           {Value(kept.database), Value::UBIGINT(kept.id)});
		}
	} catch (...) { // NOLINT: only fails when the database is gone, and its connections with it
	}
}

//! Has the server stop each statement of the session that runs longer than `limit_ms`. A shorter limit that the
//! session already has, from its server or its user, stays. The pool's reset undoes it.
string LimitStatement(const string &extension, int64_t limit_ms) {
	const auto limit = std::to_string(limit_ms);
	if (extension == "postgres") {
		return "SELECT set_config('statement_timeout', '" + limit +
		       "', false) FROM (SELECT extract(epoch FROM current_setting('statement_timeout')::interval) * 1000 AS "
		       "own) "
		       "AS session WHERE own = 0 OR own > " +
		       limit;
	}
	// MySQL and MariaDB each read only the comment that is for them.
	const auto seconds = "(" + limit + " / 1000)";
	// MySQL calls an IF of the variable, which is unsigned, and a plain number a decimal and refuses that.
	return "SET SESSION /*!80000 max_execution_time = CAST(IF(@@max_execution_time BETWEEN 1 AND " + limit +
	       ", @@max_execution_time, " + limit +
	       ") AS UNSIGNED) *//*M!100101 max_statement_time = IF(@@max_statement_time > 0 AND @@max_statement_time < " +
	       seconds + ", @@max_statement_time, " + seconds + ") */";
}

//! A connection borrowed from the attached database's pool, or one that an earlier request left in `kept`.
//! Unless Keep() says the request went well, it goes back to the pool.
class BorrowedConnection {
public:
	//! `most` is how many connections of this database may wait in `kept`. With 0 this one comes from the pool and
	//! goes back there.
	BorrowedConnection(ClientContext &context, const string &extension, const string &database, idx_t catalog,
	                   int64_t limit_ms, QuackapiKeptConnections *kept, idx_t most)
	    : context(context), kept(kept), most(most) {
		vector<QuackapiKeptConnections::Kept> expired;
		bool taken = kept && kept->Take(extension, database, catalog, limit_ms, mine, expired);
		for (auto &old : expired) {
			BackToPool(context, old);
		}
		if (taken && most == 0) {
			// WHY: this request gets a connection that the pool has reset, as it always did. The waiting one goes
			// back first, so that the pool has one to hand out and does not open a new one for every such request.
			BackToPool(context, mine);
			mine = QuackapiKeptConnections::Kept();
			taken = false;
		}
		waited = taken;
		if (!taken) {
			mine.extension = extension;
			mine.database = database;
			mine.catalog = catalog;
			mine.id = UBigIntValue::Get(CallScalar(context, extension + "_pin_connection", {Value(database)}));
			mine.pinned = QuackapiKeptConnections::Clock::now();
		}
	}
	~BorrowedConnection() {
		if (!keep || !kept->Give(mine, most)) {
			BackToPool(context, mine);
		}
	}
	//! Sends `begin`, if any. A connection that was not used with this limit before is told it in the same round trip.
	void Begin(const shared_ptr<const TableFunction> &postgres_execute, const string &begin, int64_t limit_ms) {
		auto sql = begin;
		if (mine.limit_ms != limit_ms) {
			sql += (begin.empty() ? "" : "; ") + LimitStatement(mine.extension, limit_ms);
			mine.limit_ms = limit_ms;
		}
		if (!sql.empty()) {
			Execute(postgres_execute, sql);
		}
	}
	//! Has Postgres prepare `sql` in this session, unless it did. False on a connection that is new to this class,
	//! which may not be used again.
	bool Prepare(const shared_ptr<const TableFunction> &postgres_execute, const string &name, const string &sql) {
		if (!waited) {
			return false;
		}
		if (mine.prepared.count(name) != 0) {
			return true;
		}
		if (mine.prepared.size() >= MAX_PREPARED) {
			return false;
		}
		Execute(postgres_execute, "PREPARE " + name + " AS " + sql);
		mine.prepared.insert(name);
		return true;
	}
	//! The request is over and left nothing open, so the next one may have the connection as it is.
	void Keep() {
		keep = kept != nullptr && most != 0;
	}
	BorrowedConnection(const BorrowedConnection &) = delete;
	BorrowedConnection &operator=(const BorrowedConnection &) = delete;

	void Execute(const shared_ptr<const TableFunction> &postgres_execute, const string &sql) {
		named_argument_map_t named;
		named["prepare"] = Value::BOOLEAN(false);
		named["connection"] = Value::UBIGINT(mine.id);
		PostgresFunctionCall call(context, postgres_execute, mine.database, sql, std::move(named));
		call.Start();
		if (mine.extension == "mysql") {
			// The MySQL extension sends it when asked for the row count.
			call.Scan(context);
		}
	}

	Value Id() const {
		return Value::UBIGINT(mine.id);
	}

private:
	ClientContext &context;
	QuackapiKeptConnections *kept;
	idx_t most;
	QuackapiKeptConnections::Kept mine;
	bool waited = false;
	bool keep = false;
};

//! The statement DuckDB's Postgres extension opens a transaction with, for the options `database` was attached with.
bool BeginStatement(AttachedDatabase &database, string &result) {
	string isolation_level = "REPEATABLE READ";
	for (auto &option : database.GetAttachOptions()) {
		if (StringUtil::CIEquals(option.first, "isolation_level")) {
			isolation_level = StringUtil::Upper(option.second.ToString());
		}
	}
	if (isolation_level != "READ COMMITTED" && isolation_level != "REPEATABLE READ" &&
	    isolation_level != "SERIALIZABLE") {
		return false;
	}
	result = "BEGIN TRANSACTION ISOLATION LEVEL " + isolation_level + (database.IsReadOnly() ? " READ ONLY" : "");
	return true;
}

bool OnlyKeepsConnections(ClientContext &context, const string &extension) {
	Value mode;
	return context.TryGetCurrentSetting(extension == "postgres" ? "pg_pool_acquire_mode" : "mysql_pool_acquire_mode",
	                                    mode) &&
	       mode.ToString() == "force";
}

} // namespace

constexpr std::chrono::seconds QuackapiKeptConnections::IDLE;
constexpr std::chrono::seconds QuackapiKeptConnections::LIFETIME;
constexpr idx_t QuackapiKeptConnections::MAX_KEPT;
constexpr std::chrono::seconds QuackapiKeptConnections::TABLES_LIFETIME;

bool QuackapiKeptConnections::Take(const string &extension, const string &database, idx_t catalog, int64_t limit_ms,
                                   Kept &result, vector<Kept> &expired) {
	const auto now = Clock::now();
	std::lock_guard<std::mutex> guard(mutex);
	bool found = false;
	optional_idx other_limit;
	for (idx_t i = waiting.size(); i-- > 0;) {
		auto &entry = waiting[i];
		const bool same = entry.extension == extension && entry.database == database;
		if (now - entry.given > IDLE || (same && entry.catalog != catalog)) {
			// One that the server's thread did not get to: it may be stuck with a host that is gone. At most one, and
			// only for a request that needs the same database.
			if (attendants > 0 && (!same || !expired.empty() || now - entry.given < 3 * IDLE)) {
				continue;
			}
			expired.push_back(std::move(entry));
			waiting.erase(waiting.begin() + NumericCast<int64_t>(i));
		} else if (same && entry.limit_ms != limit_ms) {
			other_limit = i;
			continue;
		} else if (same && !found) {
			result = std::move(entry);
			waiting.erase(waiting.begin() + NumericCast<int64_t>(i));
			found = true;
		} else {
			continue;
		}
		if (other_limit.IsValid()) {
			other_limit = other_limit.GetIndex() - 1;
		}
	}
	if (!found && other_limit.IsValid()) {
		expired.push_back(std::move(waiting[other_limit.GetIndex()]));
		waiting.erase(waiting.begin() + NumericCast<int64_t>(other_limit.GetIndex()));
	}
	return found;
}

bool QuackapiKeptConnections::Give(Kept kept, idx_t most) {
	kept.given = Clock::now();
	if (kept.given - kept.pinned > LIFETIME) {
		return false;
	}
	std::lock_guard<std::mutex> guard(mutex);
	idx_t same = 0;
	for (auto &entry : waiting) {
		same += entry.extension == kept.extension && entry.database == kept.database ? 1 : 0;
	}
	if (same >= most || waiting.size() >= MAX_KEPT) {
		return false;
	}
	waiting.push_back(std::move(kept));
	return true;
}

bool QuackapiKeptConnections::Any() {
	std::lock_guard<std::mutex> guard(mutex);
	return !waiting.empty();
}

vector<QuackapiKeptConnections::Kept> QuackapiKeptConnections::TakeAll() {
	std::lock_guard<std::mutex> guard(mutex);
	return std::move(waiting);
}

void QuackapiKeptConnections::CloseAll(ClientContext &context) {
	for (auto &kept : TakeAll()) {
		BackToPool(context, kept);
	}
}

constexpr idx_t QuackapiOpenFiles::MAX_FILES;
constexpr std::chrono::seconds QuackapiOpenFiles::IDLE;
constexpr std::chrono::seconds QuackapiOpenFiles::LIFETIME;

static bool IdentifyFile(const string &path, QuackapiOpenFiles::Identity &identity) {
	struct stat entry {};
	if (stat(path.c_str(), &entry) != 0) {
		return false;
	}
	identity = {static_cast<uint64_t>(entry.st_dev), static_cast<uint64_t>(entry.st_ino)};
	return true;
}

QuackapiOpenFiles::~QuackapiOpenFiles() {
	Close();
}

QuackapiOpenFiles::File QuackapiOpenFiles::Take(DatabaseInstance &db, AttachedDatabase &attached,
                                                const string &database) {
	File result;
	result.database = database;
	result.catalog = attached.GetCatalog().GetOid();
	if (!IdentifyFile(attached.GetCatalog().GetDBPath(), result.identity)) {
		return result;
	}
	{
		// Closed after the lock is released: closing a file rolls a DuckDB transaction back.
		vector<File> outdated;
		std::lock_guard<std::mutex> guard(mutex);
		// The most recently used one first.
		for (idx_t i = waiting.size(); i-- > 0;) {
			auto &entry = waiting[i];
			if (entry.database != database) {
				continue;
			}
			const bool same = entry.catalog == result.catalog && entry.identity == result.identity;
			if (same && result.connection) {
				continue;
			}
			if (same) {
				result = std::move(entry);
			} else {
				outdated.push_back(std::move(entry));
			}
			waiting.erase(waiting.begin() + NumericCast<int64_t>(i));
		}
	}
	if (!result.connection) {
		result.connection = make_uniq<Connection>(db);
		result.connection->BeginTransaction();
		result.opened = Clock::now();
	}
	return result;
}

void QuackapiOpenFiles::Give(File file) {
	file.given = Clock::now();
	if (file.given - file.opened > LIFETIME) {
		return;
	}
	std::lock_guard<std::mutex> guard(mutex);
	if (closed || waiting.size() >= MAX_FILES) {
		return;
	}
	if (!closer.joinable()) {
		closer = std::thread([this]() { CloseIdle(); });
	}
	waiting.push_back(std::move(file));
}

shared_ptr<std::timed_mutex> QuackapiOpenFiles::Writers(const Identity &file) {
	std::lock_guard<std::mutex> guard(mutex);
	if (writers.size() >= MAX_FILES) {
		// Those that no request holds.
		for (auto entry = writers.begin(); entry != writers.end();) {
			entry = entry->second.use_count() == 1 ? writers.erase(entry) : std::next(entry);
		}
	}
	auto &entry = writers[file];
	if (!entry) {
		entry = make_shared_ptr<std::timed_mutex>();
	}
	return entry;
}

void QuackapiOpenFiles::CloseIdle() {
	std::unique_lock<std::mutex> guard(mutex);
	while (!closed) {
		wake.wait_for(guard, std::chrono::seconds(1));
		vector<File> idle;
		const auto now = Clock::now();
		for (idx_t i = waiting.size(); i-- > 0;) {
			if (now - waiting[i].given > IDLE) {
				idle.push_back(std::move(waiting[i]));
				waiting.erase(waiting.begin() + NumericCast<int64_t>(i));
			}
		}
		if (!idle.empty()) {
			guard.unlock();
			idle.clear();
			guard.lock();
		}
	}
}

void QuackapiOpenFiles::Close() {
	vector<File> closing;
	std::thread finished;
	{
		std::lock_guard<std::mutex> guard(mutex);
		closed = true;
		closing.swap(waiting);
		finished.swap(closer);
	}
	wake.notify_all();
	if (finished.joinable()) {
		finished.join();
	}
}

static bool KeepsSessions(ClientContext &context) {
	Value keep_sessions;
	return !context.TryGetCurrentSetting("quackapi_keep_database_sessions", keep_sessions) || keep_sessions.IsNull() ||
	       BooleanValue::Get(keep_sessions);
}

void QuackapiKeptConnections::Tend(DatabaseInstance &db, const std::atomic<bool> &stopping) {
	while (!stopping) {
		Kept old;
		{
			std::lock_guard<std::mutex> guard(mutex);
			const auto now = Clock::now();
			auto entry =
			    std::find_if(waiting.begin(), waiting.end(), [&](const Kept &kept) { return now - kept.given > IDLE; });
			if (entry == waiting.end()) {
				break;
			}
			old = std::move(*entry);
			waiting.erase(entry);
		}
		Connection con(db);
		con.context->RunFunctionInTransaction([&]() { BackToPool(*con.context, old); });
	}
	ForgetTables(db, Clock::now() - TABLES_LIFETIME);
}

bool QuackapiKeptConnections::ForgetTables(DatabaseInstance &db, Clock::time_point since) {
	std::lock_guard<std::mutex> guard(tables_mutex);
	if (tables_forgotten > since) {
		return true;
	}
	if (Clock::now() - tables_forgotten < std::chrono::seconds(1)) {
		// A route that is simply wrong fails like this on every request.
		return false;
	}
	bool postgres = false, mysql = false;
	for (auto &database : DatabaseManager::Get(db).GetDatabases()) {
		if (!database->IsSystem() && !database->IsTemporary()) {
			const auto type = database->GetCatalog().GetCatalogType();
			postgres = postgres || type == "postgres";
			mysql = mysql || type == "mysql";
		}
	}
	tables_forgotten = Clock::now();
	if (!postgres && !mysql) {
		return false;
	}
	Connection con(db);
	if (postgres) {
		con.Query("FROM postgres_clear_cache()");
	}
	if (mysql) {
		con.Query("FROM mysql_clear_cache()");
	}
	return true;
}

unique_ptr<QueryResult> QuackapiPostgresCall::TryExecute(Connection &con,
                                                         const identifier_map_t<BoundParameterData> &values,
                                                         QuackapiKeptConnections *kept,
                                                         QuackapiOpenFiles *files) const {
	auto &request_context = *con.context;
	auto &logger = Logger::Get(request_context);
	// A transaction opened by middleware covers the handler too, and logs should show the handler's SQL.
	const bool pooled = extension != "sqlite";
	// A tenant's request stays on its own connection, which is the one that is held to the tenant's database.
	QuackapiOpenFiles::File file;
	if (!pooled && files && leaves_session_alone && KeepsSessions(request_context) && con.IsAutoCommit() &&
	    !con.HasActiveTransaction() && QuackapiGetTenant(request_context).empty()) {
		// The transaction of a waiting file still sees the database that had this name when it began, so the one
		// that has it now is looked up outside of any transaction.
		auto current = DatabaseManager::Get(request_context).GetDatabase(Identifier(database));
		if (current && current->GetCatalog().GetCatalogType() == extension) {
			file = files->Take(*request_context.db, *current, database);
		}
	}
	auto &context = file.connection ? *file.connection->context : request_context;
	if (pooled && kept && kept->Any() && !OnlyKeepsConnections(context, extension) && con.IsAutoCommit() &&
	    !con.HasActiveTransaction()) {
		// The pool has a hard limit now, and the connections that wait here count against it.
		try {
			context.RunFunctionInTransaction([&]() { kept->CloseAll(context); });
		} catch (std::exception &) { // NOLINT: the planner reports what is wrong with the database
		}
	}
	if (!con.IsAutoCommit() || con.HasActiveTransaction() || (pooled && !OnlyKeepsConnections(context, extension)) ||
	    logger.ShouldLog(QueryLogType::NAME, QueryLogType::LEVEL) ||
	    logger.ShouldLog(MetricsLogType::NAME, MetricsLogType::LEVEL)) {
		return nullptr;
	}
	Value time_zone;
	if (extension == "mysql" && context.TryGetCurrentSetting("mysql_session_time_zone", time_zone) &&
	    !time_zone.IsNull() && !time_zone.ToString().empty()) {
		// The extension sets it on the connections of its own transactions only.
		return nullptr;
	}

	bool started = false;
	// The EXECUTE that was sent in place of `sql`, if any.
	string execute;
	std::chrono::steady_clock::time_point executed_at;
	unique_ptr<QueryResult> result;
	try {
		context.RunFunctionInTransaction([&]() {
			auto postgres_query = FindTableFunction(context, (extension + "_query").c_str());
			auto postgres_execute = pooled ? FindTableFunction(context, (extension + "_execute").c_str()) : nullptr;
			auto attached = DatabaseManager::Get(context).GetDatabase(context, Identifier(database));
			string begin;
			// A read-only database is kept read-only by the transaction DuckDB opens on it, so only
			// a handler that asks for that transaction may skip DuckDB's own.
			if (!postgres_query || (pooled && !postgres_execute) || !attached ||
			    attached->GetCatalog().GetCatalogType() != extension ||
			    (extension == "postgres" && !BeginStatement(*attached, begin)) ||
			    (pooled && !use_transaction && attached->IsReadOnly())) {
				return;
			}
			if (file.connection && attached->GetCatalog().GetOid() != file.catalog) {
				// Attached again since the lookup above: this request is planned, and the next one opens that file.
				return;
			}
			named_argument_map_t named;
			Value params;
			string literals;
			bool prepare = !prepared_name.empty() && proven && refusals < MAX_REFUSALS && SendsBinary(context);
			if (has_params) {
				vector<Value> row;
				for (auto &argument : arguments) {
					Value value = argument.constant;
					if (!argument.parameter.empty()) {
						auto entry = values.find(argument.parameter);
						if (entry == values.end()) {
							return;
						}
						value = entry->second.GetValue();
					}
					if (argument.cast_type.id() != LogicalTypeId::INVALID) {
						value = QuackapiCastJson(context, value, argument.cast_type, false);
					}
					row.push_back(std::move(value));
				}
				prepare = prepare && WriteLiterals(row, literals);
				params = Value::TUPLE(std::move(row));
			}

			unique_ptr<BorrowedConnection> connection;
			// The whole limit and not what is left of it, so that a route's requests all have the same one and the
			// request's own deadline always comes first.
			int64_t limit_ms = 0;
			int64_t max_response_bytes = 0;
			QuackapiGetServingBudget(request_context, limit_ms, max_response_bytes);
			limit_ms = MinValue<int64_t>(MaxValue<int64_t>(limit_ms, 0), NumericLimits<int32_t>::Maximum());
			if (pooled) {
				const bool may_keep = leaves_session_alone && KeepsSessions(context);
				connection =
				    make_uniq<BorrowedConnection>(context, extension, database, attached->GetCatalog().GetOid(),
				                                  limit_ms, kept, may_keep ? kept_limit : 0);
				named["connection"] = connection->Id();
			}
			if (connection) {
				connection->Begin(postgres_execute, use_transaction ? begin : string(), limit_ms);
			}
			prepare = prepare && connection;
			if (prepare) {
				try {
					prepare = connection->Prepare(postgres_execute, prepared_name, sql);
				} catch (std::exception &) {
					refusals++;
					throw;
				}
			}
			if (prepare) {
				execute = "EXECUTE " + prepared_name + "(" + literals + ")";
				executed_at = std::chrono::steady_clock::now();
				named["query_mode"] = Value("PLAIN_QUERY_BINARY");
			} else if (has_params) {
				named["params"] = std::move(params);
			}
			unique_ptr<ColumnDataCollection> rows;
			vector<Identifier> names;
			// Held until the statement has committed. A writer that waited as long as its request may take goes on
			// without, and SQLite decides.
			shared_ptr<std::timed_mutex> writers;
			std::unique_lock<std::timed_mutex> writing;
			if (file.connection && writes) {
				writers = files->Writers(file.identity);
				writing = std::unique_lock<std::timed_mutex>(*writers, std::defer_lock);
				const auto until =
				    std::chrono::steady_clock::now() + std::chrono::milliseconds(limit_ms > 0 ? limit_ms : 5000);
				// In steps, so that a client that left, a deadline or a stop of the server ends the wait.
				while (!writing.try_lock_for(std::chrono::milliseconds(20)) && !request_context.IsInterrupted() &&
				       std::chrono::steady_clock::now() < until) {
				}
			}
			{
				PostgresFunctionCall call(context, postgres_query, database, execute.empty() ? sql : execute,
				                          std::move(named));
				// A column the statement no longer returns is the planner's error to report.
				if (!call.Select(columns)) {
					if (use_transaction) {
						connection->Execute(postgres_execute, "ROLLBACK");
					}
					return;
				}
				names = call.Names();
				started = true;
				call.Start();
				rows = call.Scan(request_context);
			}
			if (use_transaction) {
				connection->Execute(postgres_execute, "COMMIT");
			}
			if (connection) {
				connection->Keep();
			}
			if (has_params) {
				proven = true;
			}
			if (file.connection) {
				PostgresFunctionCall release(context, postgres_query, database, "COMMIT; BEGIN",
				                             named_argument_map_t());
				release.Start();
				release.Scan(request_context);
			}
			result = make_uniq<QueryResult>(StatementType::SELECT_STATEMENT, StatementProperties(), std::move(names),
			                                std::move(rows), context.GetClientProperties());
		});
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (execute.empty()) {
			return started ? make_uniq<QueryResult>(std::move(error)) : nullptr;
		}
		// Postgres says so before it runs anything: the statement returns other columns since its table changed, or
		// something between here and Postgres gave this session to somebody else.
		const auto &message = error.RawMessage();
		const bool stale = message.find("cached plan must not change result type") != string::npos;
		const bool unknown = message.find("prepared statement \"" + prepared_name) != string::npos;
		if (unknown) {
			refusals++;
		}
		// A read that failed at once is planned again, which reports the error as if there were no EXECUTE.
		const bool quick = std::chrono::steady_clock::now() - executed_at < std::chrono::milliseconds(50);
		if (!started || stale || unknown || (!writes && quick && !request_context.IsInterrupted())) {
			return nullptr;
		}
		if (message.find(execute) == string::npos) {
			return make_uniq<QueryResult>(std::move(error));
		}
		return make_uniq<QueryResult>(ErrorData(error.Type(), StringUtil::Replace(message, execute, sql)));
	}
	// Only after an answer: after anything else the file is closed, which rolls back what was left open.
	if (result && file.connection) {
		files->Give(std::move(file));
	}
	return result;
}

} // namespace duckdb
