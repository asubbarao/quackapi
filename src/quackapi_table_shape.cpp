#include "quackapi_table_shape.hpp"

#include <algorithm>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/storage/table_storage_info.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_param.hpp"
#include "quackapi_validation.hpp"

namespace duckdb {

namespace {

constexpr idx_t MAX_IN_VALUES = 100;
constexpr idx_t MAX_LISTED_ENUM_VALUES = 20;

string CommentText(const Value &comment) {
	return comment.IsNull() ? string() : comment.ToString();
}

string SqlName(const string &database, const string &schema, const string &table) {
	return QuackapiQuoteIdentifier(database) + "." + QuackapiQuoteIdentifier(schema) + "." +
	       QuackapiQuoteIdentifier(table);
}

vector<string> ToStrings(const vector<Identifier> &names) {
	vector<string> result;
	for (auto &name : names) {
		result.push_back(name.GetIdentifierName());
	}
	return result;
}

void ReadView(ClientContext &context, ViewCatalogEntry &view, QuackapiTableShape &shape) {
	view.BindView(context);
	auto info = view.GetColumnInfo();
	shape.is_view = true;
	for (idx_t i = 0; info && i < info->names.size(); i++) {
		QuackapiTableColumn column;
		column.name = info->names[i].GetIdentifierName();
		column.type = info->types[i];
		shape.columns.push_back(std::move(column));
	}
}

void ReadConstraint(TableCatalogEntry &table, const Constraint &constraint, const string &key,
                    QuackapiTableShape &shape) {
	if (constraint.type == ConstraintType::NOT_NULL) {
		shape.columns[constraint.Cast<NotNullConstraint>().index.index].not_null = true;
	} else if (constraint.type == ConstraintType::UNIQUE) {
		auto &unique = constraint.Cast<UniqueConstraint>();
		auto indexes = unique.GetLogicalIndexes(table.GetColumns());
		vector<string> names;
		for (auto &index : indexes) {
			auto &column = shape.columns[index.index];
			column.not_null = column.not_null || unique.IsPrimaryKey();
			names.push_back(column.name);
		}
		if (names.size() == 1 && StringUtil::CIEquals(names[0], key)) {
			shape.key_is_unique = true;
		}
		if (unique.IsPrimaryKey()) {
			shape.primary_key = names;
		}
		shape.unique_columns.push_back(std::move(names));
	} else if (constraint.type == ConstraintType::FOREIGN_KEY) {
		auto &foreign_key = constraint.Cast<ForeignKeyConstraint>();
		shape.is_referenced = shape.is_referenced || foreign_key.info.IsDeleteConstraint();
		if (foreign_key.info.IsAppendConstraint()) {
			QuackapiForeignKey entry;
			entry.columns = ToStrings(foreign_key.fk_columns);
			entry.referenced_columns = ToStrings(foreign_key.pk_columns);
			auto schema = foreign_key.info.schema.GetIdentifierName();
			auto referenced = foreign_key.info.table.GetIdentifierName();
			// A table that refers to itself leaves both names out.
			entry.table =
			    referenced.empty()
			        ? shape.sql_name
			        : SqlName(table.ParentCatalog().GetName().GetIdentifierName(),
			                  schema.empty() ? table.ParentSchema().name.GetIdentifierName() : schema, referenced);
			shape.foreign_keys.push_back(std::move(entry));
		}
	}
}

QuackapiTableShape ReadEntry(ClientContext &context, CatalogEntry &entry, const string &key) {
	QuackapiTableShape shape;
	shape.name = entry.name.GetIdentifierName();
	shape.sql_name = SqlName(entry.ParentCatalog().GetName().GetIdentifierName(),
	                         entry.ParentSchema().name.GetIdentifierName(), shape.name);
	shape.comment = CommentText(entry.comment);
	if (entry.type == CatalogType::VIEW_ENTRY) {
		ReadView(context, entry.Cast<ViewCatalogEntry>(), shape);
		return shape;
	}
	auto &table = entry.Cast<TableCatalogEntry>();
	for (auto &definition : table.GetColumns().Logical()) {
		QuackapiTableColumn column;
		column.name = definition.Name().GetIdentifierName();
		column.type = definition.Type();
		column.comment = CommentText(definition.Comment());
		column.generated = definition.Generated();
		column.has_default = !column.generated && definition.HasDefaultValue();
		shape.columns.push_back(std::move(column));
	}
	for (auto &constraint : table.GetConstraints()) {
		ReadConstraint(table, *constraint, key, shape);
	}
	if (!key.empty() && !shape.key_is_unique && table.IsDuckTable() && table.ColumnExists(Identifier(key))) {
		auto physical = table.GetColumn(Identifier(key)).Physical().index;
		for (auto &index : table.GetStorageInfo(context).index_info) {
			shape.key_is_unique = shape.key_is_unique || (index.is_unique && index.column_set.size() == 1 &&
			                                              index.column_set.count(physical) > 0);
		}
	}
	return shape;
}

optional_ptr<CatalogEntry> LookupTable(ClientContext &context, const string &table_name, OnEntryNotFound missing) {
	return Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, QualifiedName(Identifier(table_name))),
	                         missing);
}

//! DuckDB rounds 1.5 to 2 when it casts text to an integer.
string EnumMessage(const LogicalType &type) {
	auto count = EnumType::GetSize(type);
	if (count == 0 || count > MAX_LISTED_ENUM_VALUES) {
		return "Input should be one of the values of the column's ENUM type";
	}
	string message = "Input should be ";
	for (idx_t i = 0; i < count; i++) {
		if (i > 0) {
			message += i + 1 == count ? " or " : ", ";
		}
		message += "'" + EnumType::GetString(type, i).GetString() + "'";
	}
	return message;
}

} // namespace

const QuackapiTableColumn *QuackapiTableShape::Find(const string &name) const {
	for (auto &column : columns) {
		if (column.name == name) {
			return &column;
		}
	}
	return nullptr;
}

const QuackapiTableColumn *QuackapiTableShape::FindKey(const string &key) const {
	auto index = IndexOf(key);
	return index == DConstants::INVALID_INDEX ? nullptr : &columns[index];
}

idx_t QuackapiTableShape::IndexOf(const string &name) const {
	for (idx_t i = 0; i < columns.size(); i++) {
		if (StringUtil::CIEquals(columns[i].name, name)) {
			return i;
		}
	}
	return DConstants::INVALID_INDEX;
}

QuackapiTableShape QuackapiReadTable(ClientContext &context, const string &table_name, const string &key) {
	return ReadEntry(context, *LookupTable(context, table_name, OnEntryNotFound::THROW_EXCEPTION), key);
}

bool QuackapiTryReadTable(ClientContext &context, const string &table_name, const string &key,
                          QuackapiTableShape &shape) {
	auto entry = LookupTable(context, table_name, OnEntryNotFound::RETURN_NULL);
	if (entry) {
		shape = ReadEntry(context, *entry, key);
	}
	return entry;
}

bool QuackapiIsJsonShaped(const LogicalType &type) {
	return type.IsNested() || type.IsJSONType() || type.id() == LogicalTypeId::VARIANT;
}

bool QuackapiIsText(const LogicalType &type) {
	return type.id() == LogicalTypeId::VARCHAR && !type.IsJSONType();
}

bool QuackapiHasOrder(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::UUID:
		return true;
	default:
		return type.IsNumeric() || QuackapiIsText(type);
	}
}

bool QuackapiIsComparable(const LogicalType &type) {
	return QuackapiHasOrder(type) || type.id() == LogicalTypeId::BOOLEAN || type.id() == LogicalTypeId::ENUM;
}

const vector<QuackapiFilterName> &QuackapiFilters() {
	static const vector<QuackapiFilterName> filters = {
	    {QuackapiFilterOperator::EQ, "eq", "equal to"},
	    {QuackapiFilterOperator::NE, "ne", "different from; NULL counts as different"},
	    {QuackapiFilterOperator::GT, "gt", "greater than"},
	    {QuackapiFilterOperator::GTE, "gte", "greater than or equal to"},
	    {QuackapiFilterOperator::LT, "lt", "less than"},
	    {QuackapiFilterOperator::LTE, "lte", "less than or equal to"},
	    {QuackapiFilterOperator::IN, "in", "equal to one of these comma-separated values (at most 100)"},
	    {QuackapiFilterOperator::CONTAINS, "contains", "containing this text; case-sensitive"},
	    {QuackapiFilterOperator::ICONTAINS, "icontains", "containing this text in any case"},
	    {QuackapiFilterOperator::STARTSWITH, "startswith", "starting with this text; case-sensitive"},
	    {QuackapiFilterOperator::ISNULL, "isnull", "NULL (true) or not NULL (false)"}};
	return filters;
}

bool QuackapiAllowsFilter(const LogicalType &type, QuackapiFilterOperator op) {
	switch (op) {
	case QuackapiFilterOperator::ISNULL:
		return true;
	case QuackapiFilterOperator::EQ:
	case QuackapiFilterOperator::NE:
	case QuackapiFilterOperator::IN:
		return QuackapiIsComparable(type);
	case QuackapiFilterOperator::CONTAINS:
	case QuackapiFilterOperator::ICONTAINS:
	case QuackapiFilterOperator::STARTSWITH:
		return QuackapiIsText(type);
	default:
		return QuackapiHasOrder(type);
	}
}

QuackapiValueProblem QuackapiTypeProblem(const LogicalType &type) {
	if (type.id() == LogicalTypeId::ENUM) {
		return {EnumMessage(type), "enum"};
	}
	string name = type.WithAlias("").ToString();
	if (type.IsIntegral()) {
		name = "integer";
	} else if (QuackapiIsText(type)) {
		name = "string";
	} else if (type.id() == LogicalTypeId::BOOLEAN) {
		name = "boolean";
	} else if (type.IsJSONType()) {
		name = "JSON";
	}
	return {"Input should be a valid " + name, "type_error"};
}

string QuackapiCastableText(const LogicalType &type, const string &text) {
	auto result = text;
	QuackapiValidationIssue ignored;
	return QuackapiNormalizeText(type, result, ignored) ? result : text;
}

bool QuackapiReadStored(ClientContext &context, const LogicalType &type, string &text, bool is_json,
                        const string &loc_json, vector<QuackapiValidationIssue> &issues) {
	if (is_json) {
		if (!QuackapiCheckJsonValues(text, type, loc_json, QuackapiJsonFields::KEEP, issues)) {
			return false;
		}
	} else {
		QuackapiValidationIssue issue {loc_json, "", ""};
		if (!QuackapiNormalizeText(type, text, issue)) {
			issues.push_back(std::move(issue));
			return false;
		}
	}
	auto problem = QuackapiCheckValue(context, type, text, is_json);
	if (!problem.message.empty()) {
		issues.push_back({loc_json, problem.message, problem.type});
		return false;
	}
	return true;
}

QuackapiValueProblem QuackapiCheckValue(ClientContext &context, const LogicalType &type, const string &text,
                                        bool is_json) {
	if (!Value::StringIsValid(text)) {
		return {"Input should be valid UTF-8 text", "type_error"};
	}
	bool valid;
	if (is_json) {
		auto json = Value(text).TryCastAs(context, LogicalType::JSON());
		valid = json.has_value();
		if (valid) {
			try {
				QuackapiCastJson(context, *json, type, true);
			} catch (std::exception &) {
				valid = false;
			}
		}
	} else {
		valid = (!type.IsIntegral() || QuackapiIsWholeNumber(text)) &&
		        Value(QuackapiCastableText(type, text)).TryCastAs(context, type, nullptr, true);
	}
	return valid ? QuackapiValueProblem() : QuackapiTypeProblem(type);
}

QuackapiValueProblem QuackapiCheckFilter(ClientContext &context, const QuackapiTableColumn &column,
                                         QuackapiFilterOperator op, const vector<string> &values) {
	if (op == QuackapiFilterOperator::ISNULL) {
		return values[0] == "true" || values[0] == "false" ? QuackapiValueProblem()
		                                                   : QuackapiTypeProblem(LogicalType::BOOLEAN);
	}
	if (values.empty()) {
		return QuackapiTypeProblem(column.type);
	}
	if (values.size() > MAX_IN_VALUES) {
		return {"List should have at most " + std::to_string(MAX_IN_VALUES) + " items", "too_long"};
	}
	for (auto &value : values) {
		auto problem = QuackapiCheckValue(context, column.type, value);
		if (!problem.message.empty()) {
			return problem;
		}
	}
	return {};
}

//! The type to compare a value with a DECIMAL column in: one that keeps all the decimals the client sent, so that 1.004
//! is not taken for 1.00.
static LogicalType DecimalFor(const LogicalType &type, const string &text) {
	const auto exponent_at = text.find_first_of("eE");
	const auto point = text.find('.');
	int64_t scale = 0;
	if (point != string::npos) {
		scale = NumericCast<int64_t>(MinValue(exponent_at, text.size()) - point - 1);
	}
	if (exponent_at != string::npos) {
		int64_t exponent = 0;
		if (!TryCast::Operation<string_t, int64_t>(string_t(text.substr(exponent_at + 1)), exponent)) {
			return type.WithAlias("");
		}
		scale -= MaxValue<int64_t>(MinValue<int64_t>(exponent, Decimal::MAX_WIDTH_DECIMAL), -1000);
	}
	const auto own_scale = NumericCast<int64_t>(DecimalType::GetScale(type));
	if (scale <= own_scale) {
		return type.WithAlias("");
	}
	const auto whole = NumericCast<int64_t>(DecimalType::GetWidth(type)) - own_scale;
	// Beyond 38 digits no DECIMAL has room for both.
	return whole + scale > Decimal::MAX_WIDTH_DECIMAL
	           ? LogicalType::DOUBLE
	           : LogicalType::DECIMAL(NumericCast<uint8_t>(whole + scale), NumericCast<uint8_t>(scale));
}

string QuackapiTableParameters::Add(const string &text) {
	string name;
	idx_t number = values.size();
	do {
		name = "value_" + std::to_string(++number);
	} while (StringUtil::CIEquals(name, reserved));
	values.emplace_back(name, text);
	return "$" + name;
}

string QuackapiTableParameters::AddTyped(const LogicalType &type, const string &text) {
	auto parameter = Add(QuackapiCastableText(type, text));
	if (QuackapiIsText(type) || type.id() == LogicalTypeId::ENUM) {
		return parameter;
	}
	auto compared = type.id() == LogicalTypeId::DECIMAL ? DecimalFor(type, text) : type.WithAlias("");
	return "CAST(" + parameter + " AS " + compared.ToString() + ")";
}

string QuackapiTableParameters::AddStored(const LogicalType &type, const string &text, bool is_json) {
	auto parameter = Add(text);
	if (!is_json) {
		return parameter;
	}
	auto json = "CAST(" + parameter + " AS JSON)";
	return type.id() == LogicalTypeId::VARIANT ? "CAST(" + json + " AS VARIANT)" : json;
}

string QuackapiFilterSql(const QuackapiTableColumn &column, QuackapiFilterOperator op, const vector<string> &values,
                         QuackapiTableParameters &parameters) {
	auto name = QuackapiQuoteIdentifier(column.name);
	auto compare = [&](const char *sql) {
		return name + sql + parameters.AddTyped(column.type, values[0]);
	};
	switch (op) {
	case QuackapiFilterOperator::EQ:
		return compare(" = ");
	case QuackapiFilterOperator::NE:
		return compare(" IS DISTINCT FROM ");
	case QuackapiFilterOperator::GT:
		return compare(" > ");
	case QuackapiFilterOperator::GTE:
		return compare(" >= ");
	case QuackapiFilterOperator::LT:
		return compare(" < ");
	case QuackapiFilterOperator::LTE:
		return compare(" <= ");
	case QuackapiFilterOperator::CONTAINS:
		return "contains(" + name + ", " + parameters.Add(values[0]) + ")";
	case QuackapiFilterOperator::ICONTAINS:
		return "contains(lower(" + name + "), lower(" + parameters.Add(values[0]) + "))";
	case QuackapiFilterOperator::STARTSWITH:
		return "starts_with(" + name + ", " + parameters.Add(values[0]) + ")";
	case QuackapiFilterOperator::IN: {
		string list;
		for (auto &value : values) {
			list += (list.empty() ? "" : ", ") + parameters.AddTyped(column.type, value);
		}
		return name + " IN (" + list + ")";
	}
	default:
		return name + (values[0] == "true" ? " IS NULL" : " IS NOT NULL");
	}
}

} // namespace duckdb
