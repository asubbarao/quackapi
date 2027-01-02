#include "quackapi_validation.hpp"

#include "quackapi_param.hpp"
#include "quackapi_type_issue.hpp"
#include "quackapi_util.hpp"
#include "quackapi_yyjson.hpp"

#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/function/cast_rules.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "utf8proc.hpp"
#include "utf8proc_wrapper.hpp"

#include <algorithm>
#include <cstring>

namespace duckdb {

namespace {

using namespace duckdb_yyjson; // NOLINT

//! The text of a request body or of a BODY TYPE, with each number as it was written. Null when it is not JSON, or
//! nested deeper than a declared structure can be.
QuackapiJsonDocument ReadStructure(const string &text) {
	constexpr idx_t max_nesting = 128;
	if (QuackapiJsonNestingExceeds(text, max_nesting)) {
		return QuackapiJsonDocument(nullptr, yyjson_doc_free);
	}
	// DuckDB's reader allows a comma after the last element too.
	return QuackapiJsonDocument(
	    yyjson_read(text.data(), text.size(), YYJSON_READ_NUMBER_AS_RAW | YYJSON_READ_ALLOW_TRAILING_COMMAS),
	    yyjson_doc_free);
}

using MutableJsonDocument = std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)>;

MutableJsonDocument ReadStructureToChange(const string &text) {
	auto document = ReadStructure(text);
	return MutableJsonDocument(document ? yyjson_doc_mut_copy(document.get(), nullptr) : nullptr, yyjson_mut_doc_free);
}

bool IsCanonicalArrayIndex(const string &segment) {
	return !segment.empty() && (segment.size() == 1 || segment[0] != '0') &&
	       segment.find_first_not_of("0123456789") == string::npos;
}

bool IsVariant(string declared_type) {
	StringUtil::Trim(declared_type);
	return StringUtil::CIEquals(declared_type, "VARIANT");
}

//! Puts JSON in place of each VARIANT. False when there was none.
bool VariantLeavesAsJson(yyjson_mut_val *node) {
	if (yyjson_mut_is_str(node) && IsVariant(QuackapiJsonString(node))) {
		return yyjson_mut_set_str(node, "JSON");
	}
	bool found = false;
	size_t index, count;
	yyjson_mut_val *key, *child;
	yyjson_mut_arr_foreach(node, index, count, child) {
		found |= VariantLeavesAsJson(child);
	}
	yyjson_mut_obj_foreach(node, index, count, key, child) {
		found |= VariantLeavesAsJson(child);
	}
	return found;
}

yyjson_val *FindTransformMember(yyjson_val *node, const string &name) {
	size_t index, count;
	yyjson_val *key, *member;
	yyjson_obj_foreach(node, index, count, key, member) {
		if (StringUtil::CIEquals(QuackapiJsonString(key), name)) {
			return member;
		}
	}
	return nullptr;
}

LogicalType RestoreVariantLeaves(const LogicalType &intermediate_type, yyjson_val *declaration) {
	if (yyjson_is_str(declaration)) {
		return IsVariant(QuackapiJsonString(declaration)) ? LogicalType::VARIANT() : intermediate_type;
	}
	if (yyjson_is_obj(declaration) && intermediate_type.id() == LogicalTypeId::STRUCT) {
		auto children = StructType::GetChildTypes(intermediate_type);
		for (auto &child : children) {
			auto declared_child = FindTransformMember(declaration, child.first.GetIdentifierName());
			if (declared_child) {
				child.second = RestoreVariantLeaves(child.second, declared_child);
			}
		}
		return LogicalType::STRUCT(std::move(children));
	}
	if (auto element = yyjson_arr_get_first(declaration)) {
		if (intermediate_type.id() == LogicalTypeId::LIST) {
			return LogicalType::LIST(RestoreVariantLeaves(ListType::GetChildType(intermediate_type), element));
		}
		if (intermediate_type.id() == LogicalTypeId::ARRAY) {
			return LogicalType::ARRAY(RestoreVariantLeaves(ArrayType::GetChildType(intermediate_type), element),
			                          ArrayType::GetSize(intermediate_type));
		}
	}
	return intermediate_type;
}

QuackapiInputKind InputKind(yyjson_val *node) {
	return yyjson_is_str(node)   ? QuackapiInputKind::TEXT
	       : yyjson_is_raw(node) ? QuackapiInputKind::NUMBER
	                             : QuackapiInputKind::OTHER;
}

void FindNestedIssues(yyjson_val *node, const LogicalType &type, const string &loc, bool fields_required,
                      vector<QuackapiValidationIssue> &issues) {
	if (yyjson_is_null(node) || issues.size() >= QUACKAPI_MAX_BODY_ISSUES) {
		return;
	}
	auto inner_loc = [&](const string &segment) {
		return loc.substr(0, loc.size() - 1) + "," + segment + "]";
	};
	size_t index, count;
	yyjson_val *key, *child_node;
	switch (type.id()) {
	case LogicalTypeId::STRUCT:
		if (!yyjson_is_obj(node)) {
			issues.push_back(QuackapiTypeIssue(loc, type, InputKind(node)));
			return;
		}
		for (auto &child : StructType::GetChildTypes(type)) {
			if (issues.size() >= QUACKAPI_MAX_BODY_ISSUES) {
				return;
			}
			auto &name = child.first.GetIdentifierName();
			auto child_loc = inner_loc("\"" + QuackapiJsonEscape(name) + "\"");
			auto member = FindTransformMember(node, name);
			if (member) {
				FindNestedIssues(member, child.second, child_loc, fields_required, issues);
			} else if (fields_required) {
				issues.push_back({child_loc, "Field required", "missing"});
			}
		}
		return;
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY: {
		if (!yyjson_is_arr(node)) {
			issues.push_back(QuackapiTypeIssue(loc, type, InputKind(node)));
			return;
		}
		auto &child_type =
		    type.id() == LogicalTypeId::LIST ? ListType::GetChildType(type) : ArrayType::GetChildType(type);
		const auto issues_before = issues.size();
		yyjson_arr_foreach(node, index, count, child_node) {
			if (issues.size() >= QUACKAPI_MAX_BODY_ISSUES) {
				return;
			}
			FindNestedIssues(child_node, child_type, inner_loc(std::to_string(index)), fields_required, issues);
		}
		if (type.id() == LogicalTypeId::ARRAY && count != ArrayType::GetSize(type) && issues.size() == issues_before) {
			const idx_t size = ArrayType::GetSize(type);
			issues.push_back(QuackapiItemCountIssue(loc, count < size, size, count));
		}
		return;
	}
	case LogicalTypeId::MAP:
		if (!yyjson_is_obj(node)) {
			issues.push_back(QuackapiTypeIssue(loc, type, InputKind(node)));
			return;
		}
		yyjson_obj_foreach(node, index, count, key, child_node) {
			FindNestedIssues(child_node, MapType::ValueType(type),
			                 inner_loc("\"" + QuackapiJsonEscape(QuackapiJsonString(key)) + "\""), fields_required,
			                 issues);
		}
		return;
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::UNION:
	case LogicalTypeId::VARIANT:
		return;
	default:
		break;
	}
	QuackapiValidationIssue issue {loc, string(), string()};
	const auto text =
	    yyjson_is_raw(node) ? string(yyjson_get_raw(node), yyjson_get_len(node)) : QuackapiJsonString(node);
	if (yyjson_is_ctn(node)) {
		issue = QuackapiTypeIssue(loc, type, InputKind(node));
	} else if (yyjson_is_bool(node)) {
		// true and false become a value of every type that a number does.
		return;
	} else if (QuackapiIsWholeNumber(type)) {
		// 5.0 is a whole number, as in FastAPI. 1.5 is not, and DuckDB would round it.
		Value value;
		if (!QuackapiIsWholeValue(text) || !QuackapiTryCast(Value(text), type, value)) {
			issue = QuackapiTypeIssue(loc, type, InputKind(node), text);
		}
	} else {
		Value value;
		QuackapiCastText(text, type, value, issue, InputKind(node));
	}
	if (!issue.message.empty()) {
		issues.push_back(std::move(issue));
	}
}

//! What a type holds that DuckDB's JSON cast changes without an error.
struct ChangeableValues {
	bool numbers = false;
	bool dates = false;
	bool timestamps = false;

	explicit ChangeableValues(const LogicalType &type) {
		TypeVisitor::Contains(type, [&](const LogicalType &part) {
			numbers = numbers || QuackapiIsWholeNumber(part) || part.id() == LogicalTypeId::DECIMAL;
			dates = dates || part.id() == LogicalTypeId::DATE;
			timestamps = timestamps || part.id() == LogicalTypeId::TIMESTAMP ||
			             part.id() == LogicalTypeId::TIMESTAMP_SEC || part.id() == LogicalTypeId::TIMESTAMP_MS ||
			             part.id() == LogicalTypeId::TIMESTAMP_NS;
			return false;
		});
	}
};

//! False when no value in `json` can be a fraction for a whole number, a DATE with a time or a TIMESTAMP with an
//! offset. A quick look at the text, so that an ordinary body is not read twice.
bool MayChange(const string &json, const LogicalType &type) {
	const ChangeableValues values(type);
	if (!values.numbers && !values.dates && !values.timestamps) {
		return false;
	}
	for (idx_t i = 1; i + 1 < json.size(); i++) {
		const char c = json[i];
		if (StringUtil::CharacterIsDigit(c) || c == ',' || c == '"') {
			continue;
		}
		const bool after_digit = StringUtil::CharacterIsDigit(json[i - 1]);
		if (values.numbers && after_digit && (c == '.' || c == 'e' || c == 'E')) {
			return true;
		}
		// The colon of a time, which has a digit on both sides.
		if ((values.dates || values.timestamps) && c == ':' && after_digit &&
		    StringUtil::CharacterIsDigit(json[i + 1])) {
			return true;
		}
	}
	return false;
}

//! See QuackapiFitJson.
void FitNode(yyjson_mut_doc *document, yyjson_mut_val *node, const LogicalType &type, QuackapiJsonFields fields) {
	size_t index, count;
	yyjson_mut_val *key, *value;
	switch (type.id()) {
	case LogicalTypeId::STRUCT: {
		if (!yyjson_mut_is_obj(node)) {
			return;
		}
		auto &children = StructType::GetChildTypes(type);
		vector<yyjson_mut_val *> values(children.size(), nullptr);
		yyjson_mut_obj_foreach(node, index, count, key, value) {
			const auto name = QuackapiJsonString(key);
			for (idx_t i = 0; i < children.size(); i++) {
				if (StringUtil::CIEquals(name, children[i].first.GetIdentifierName())) {
					FitNode(document, value, children[i].second, fields);
					// The last one, as everywhere else when a name is repeated.
					values[i] = value;
				}
			}
		}
		if (fields == QuackapiJsonFields::KEEP) {
			return;
		}
		yyjson_mut_obj_clear(node);
		for (idx_t i = 0; i < children.size(); i++) {
			auto &name = children[i].first.GetIdentifierName();
			if (values[i] || fields == QuackapiJsonFields::FILL) {
				yyjson_mut_obj_add(node, yyjson_mut_strncpy(document, name.data(), name.size()),
				                   values[i] ? values[i] : yyjson_mut_null(document));
			}
		}
		return;
	}
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY: {
		auto &child_type =
		    type.id() == LogicalTypeId::LIST ? ListType::GetChildType(type) : ArrayType::GetChildType(type);
		yyjson_mut_arr_foreach(node, index, count, value) {
			FitNode(document, value, child_type, fields);
		}
		return;
	}
	case LogicalTypeId::MAP:
		yyjson_mut_obj_foreach(node, index, count, key, value) {
			FitNode(document, value, MapType::ValueType(type), fields);
		}
		return;
	default:
		if (yyjson_mut_is_str(node)) {
			auto text = QuackapiJsonString(node);
			QuackapiValidationIssue issue;
			QuackapiNormalizeText(type, text, issue);
			QuackapiSetJsonString(document, node, text);
		}
	}
}

} // namespace

vector<QuackapiValidationIssue> QuackapiNestedIssues(const string &json, const LogicalType &type,
                                                     const string &loc_json, bool fields_required) {
	vector<QuackapiValidationIssue> issues;
	if (auto document = ReadStructure(json)) {
		FindNestedIssues(yyjson_doc_get_root(document.get()), type, loc_json, fields_required, issues);
	}
	return issues;
}

bool QuackapiFitJson(string &json, const LogicalType &type, QuackapiJsonFields fields) {
	auto document = ReadStructureToChange(json);
	if (!document) {
		return false;
	}
	FitNode(document.get(), yyjson_mut_doc_get_root(document.get()), type, fields);
	string fitted;
	if (!QuackapiWriteJson(document.get(), fitted) || fitted == json) {
		return false;
	}
	json = std::move(fitted);
	return true;
}

bool QuackapiCheckJsonValues(string &json, const LogicalType &type, const string &loc_json, QuackapiJsonFields fields,
                             vector<QuackapiValidationIssue> &issues) {
	if (!MayChange(json, type)) {
		return true;
	}
	auto found = QuackapiNestedIssues(json, type, loc_json, false);
	if (!found.empty()) {
		issues.insert(issues.end(), found.begin(), found.end());
		return false;
	}
	QuackapiFitJson(json, type, fields);
	return true;
}

bool QuackapiReadJson(ClientContext &context, string json, const LogicalType &type, const string &loc_json, Value &out,
                      vector<QuackapiValidationIssue> &issues) {
	if (!QuackapiCheckJsonValues(json, type, loc_json, QuackapiJsonFields::FILL, issues)) {
		return false;
	}
	do {
		try {
			out = QuackapiCastJson(context, Value(json).CastAs(context, LogicalType::JSON()), type, false);
			if (!out.IsNull()) {
				return true;
			}
		} catch (std::exception &) {
			// DuckDB's cast wants every field of a STRUCT and no other. It is explained below if that is not it.
		}
	} while (QuackapiFitJson(json, type, QuackapiJsonFields::FILL));
	auto found = QuackapiNestedIssues(json, type, loc_json, false);
	if (found.empty()) {
		found.push_back(QuackapiTypeIssue(loc_json, type, QuackapiJsonKind(json)));
	}
	issues.insert(issues.end(), found.begin(), found.end());
	return false;
}

string QuackapiValidationBodyPointerLoc(const string &pointer, const string &json_body) {
	string result = "[\"body\"";
	if (pointer.empty()) {
		return result + "]";
	}
	auto document = ReadStructure(json_body);
	auto current = document ? yyjson_doc_get_root(document.get()) : nullptr;
	idx_t start = pointer.size() > 0 && pointer[0] == '/' ? 1 : 0;
	while (true) {
		auto end = pointer.find('/', start);
		auto raw_segment = pointer.substr(start, end == string::npos ? string::npos : end - start);
		auto segment = StringUtil::Replace(StringUtil::Replace(raw_segment, "~1", "/"), "~0", "~");
		result += ",";
		if (yyjson_is_arr(current) && IsCanonicalArrayIndex(segment)) {
			result += segment;
			// More digits than any array has elements.
			current = segment.size() > 18 ? nullptr : yyjson_arr_get(current, std::stoull(segment));
		} else {
			result += "\"" + QuackapiJsonEscape(segment) + "\"";
			current = yyjson_obj_getn(current, segment.data(), segment.size());
		}
		if (end == string::npos) {
			break;
		}
		start = end + 1;
	}
	return result + "]";
}

bool QuackapiDuckdbTransformHasVariant(const string &body_type) {
	auto structure = ReadStructureToChange(body_type);
	return structure && VariantLeavesAsJson(yyjson_mut_doc_get_root(structure.get()));
}

bool QuackapiDuckdbTransformVariantLeavesAsJson(const string &body_type, string &normalized_body_type) {
	auto structure = ReadStructureToChange(body_type);
	return structure && VariantLeavesAsJson(yyjson_mut_doc_get_root(structure.get())) &&
	       QuackapiWriteJson(structure.get(), normalized_body_type);
}

LogicalType QuackapiDuckdbTransformRestoreVariantLeaves(const LogicalType &intermediate_type, const string &body_type) {
	auto structure = ReadStructure(body_type);
	return structure ? RestoreVariantLeaves(intermediate_type, yyjson_doc_get_root(structure.get()))
	                 : intermediate_type;
}

bool QuackapiIsValidUtf8(const string &text) {
	return Utf8Proc::IsValid(text.data(), text.size());
}

string QuackapiValidUtf8(string text) {
	if (QuackapiIsValidUtf8(text)) {
		return text;
	}
	// Not Utf8Proc::MakeValid: after a byte that starts a longer character it also replaces the bytes that
	// should have continued it, such as the quote that ends a JSON string.
	auto data = reinterpret_cast<const utf8proc_uint8_t *>(text.data());
	for (idx_t i = 0; i < text.size();) {
		utf8proc_int32_t codepoint;
		const auto length = utf8proc_iterate(data + i, NumericCast<utf8proc_ssize_t>(text.size() - i), &codepoint);
		if (length > 0) {
			i += NumericCast<idx_t>(length);
		} else {
			text[i++] = '?';
		}
	}
	return text;
}

Value QuackapiCastJson(ClientContext &context, const Value &json, const LogicalType &type, bool strict) {
	if (json.type() == type) {
		return json;
	}
	GetCastFunctionInput input(context);
	auto cast = CastFunctionSet::Get(context).GetCastFunction(json.type(), type, input);
	// Lives until the result is read: it owns the result's strings.
	unique_ptr<FunctionLocalState> local_state;
	if (cast.HasInitLocalState()) {
		CastLocalStateParameters local_parameters(input.context, cast.GetCastData());
		local_state = cast.InitLocalState(local_parameters);
	}
	Vector source(json, count_t(1));
	Vector result(type);
	string error;
	CastParameters parameters(cast.GetCastData().get(), strict, &error, local_state.get());
	if (!cast.Cast(source, result, 1, parameters)) {
		throw InvalidInputException("Failed to cast value: %s", error);
	}
	return result.GetValue(0);
}

bool QuackapiJsonNestingExceeds(const string &json, idx_t max_depth) {
	if (json.size() <= max_depth) {
		return false;
	}
	const char *data = json.data();
	const idx_t size = json.size();
	// A body cannot nest deeper than it has opening brackets, strings included, and memchr looks for
	// them many bytes at a time. That settles nearly every body without reading it as JSON.
	idx_t openers = 0;
	for (const char opener : {'{', '['}) {
		const char *at = data;
		while (openers <= max_depth) {
			at = static_cast<const char *>(memchr(at, opener, size - NumericCast<idx_t>(at - data)));
			if (!at) {
				break;
			}
			openers++;
			at++;
		}
	}
	if (openers <= max_depth) {
		return false;
	}
	idx_t depth = 0;
	idx_t i = 0;
	while (i < size) {
		const char c = data[i++];
		if (c == '"') {
			// Skip the string. The closing quote is searched again only when the one found turns out to be escaped:
			// searching after every escape would read a long string of escapes over and over.
			while (true) {
				auto quote = static_cast<const char *>(memchr(data + i, '"', size - i));
				if (!quote) {
					return false;
				}
				const auto end = NumericCast<idx_t>(quote - data);
				while (i < end) {
					auto escape = static_cast<const char *>(memchr(data + i, '\\', end - i));
					if (!escape) {
						break;
					}
					i = NumericCast<idx_t>(escape - data) + 2;
				}
				if (i <= end) {
					i = end + 1;
					break;
				}
			}
		} else if (c == '{' || c == '[') {
			if (++depth > max_depth) {
				return true;
			}
		} else if ((c == '}' || c == ']') && depth > 0) {
			depth--;
		}
	}
	return false;
}

string QuackapiValidationErrorsJson(const vector<QuackapiValidationIssue> &issues) {
	string result = "{\"detail\":[";
	for (idx_t i = 0; i < issues.size(); i++) {
		if (i > 0) {
			result += ",";
		}
		auto &issue = issues[i];
		result += "{\"loc\":" + issue.loc_json + ",\"msg\":\"" + QuackapiJsonEscape(issue.message) + "\",\"type\":\"" +
		          QuackapiJsonEscape(issue.type) + "\"}";
	}
	// A loc or a message can carry a client's own bytes, such as a query parameter name that is not UTF-8.
	// The escaping leaves such bytes alone, and with them the answer is not JSON. Each becomes a question mark.
	return QuackapiValidUtf8(result + "]}");
}

namespace {

//! DuckDB's own cast to VARIANT, behind CheckNesting.
struct CheckedCastData : public BoundCastData {
	explicit CheckedCastData(BoundCastInfo cast) : cast(std::move(cast)) {
	}
	unique_ptr<BoundCastData> Copy() const override {
		return make_uniq<CheckedCastData>(cast.Copy());
	}
	BoundCastInfo cast;
};

bool HoldsJson(const LogicalType &type) {
	return TypeVisitor::Contains(type, [](const LogicalType &child) { return child.IsJSONType(); });
}

void CheckNesting(const string &json) {
	if (QuackapiJsonNestingExceeds(json, QUACKAPI_MAX_JSON_NESTING)) {
		throw InvalidInputException("JSON is nested more than %llu levels deep",
		                            (unsigned long long)QUACKAPI_MAX_JSON_NESTING);
	}
}

void CheckNesting(const Value &value) {
	if (value.IsNull() || !HoldsJson(value.type())) {
		return;
	}
	if (value.type().IsJSONType()) {
		CheckNesting(StringValue::Get(value));
		return;
	}
	const auto physical = value.type().InternalType();
	for (auto &child : physical == PhysicalType::STRUCT  ? StructValue::GetChildren(value)
	                   : physical == PhysicalType::ARRAY ? ArrayValue::GetChildren(value)
	                                                     : ListValue::GetChildren(value)) {
		CheckNesting(child);
	}
}

bool CheckedVariantCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	const idx_t rows = source.GetVectorType() == VectorType::CONSTANT_VECTOR ? MinValue<idx_t>(count, 1) : count;
	for (idx_t row = 0; row < rows; row++) {
		CheckNesting(source.GetValue(row));
	}
	auto &cast = parameters.cast_data->Cast<CheckedCastData>().cast;
	CastParameters inner(parameters, cast.GetCastData(), parameters.local_state);
	return cast.Cast(source, result, count, inner);
}

unique_ptr<FunctionLocalState> CheckedVariantCastState(CastLocalStateParameters &parameters) {
	auto &cast = parameters.cast_data->Cast<CheckedCastData>().cast;
	CastLocalStateParameters inner(parameters, cast.GetCastData());
	return cast.InitLocalState(inner);
}

BoundCastInfo BindCheckedVariantCast(BindCastInput &input, const LogicalType &source, const LogicalType &target) {
	if (!HoldsJson(source)) {
		return nullptr; // DuckDB's own
	}
	return BoundCastInfo(CheckedVariantCast,
	                     make_uniq<CheckedCastData>(DefaultCasts::GetDefaultCastFunction(input, source, target)),
	                     CheckedVariantCastState);
}

} // namespace

void RegisterQuackapiNestingLimit(ExtensionLoader &loader) {
	const auto any = LogicalType::ANY;
	for (auto &source : {LogicalType::JSON(), LogicalType::LIST(any), LogicalType::ARRAY(any, optional_idx()),
	                     LogicalType::STRUCT({{"any", any}}), LogicalType::TUPLE({any}), LogicalType::MAP(any, any),
	                     LogicalType::UNION({{"any", any}})}) {
		loader.RegisterCastFunction(source, LogicalType::VARIANT(), BindCheckedVariantCast,
		                            CastRules::ImplicitCast(source, LogicalType::VARIANT()));
	}
	// A binary with quackapi linked in may load it before JSON.
	auto &db = loader.GetDatabaseInstance();
	for (auto &linked : DBConfig::GetConfig(db).linked_extensions) {
		if (linked.load && linked.name == "json" && !db.ExtensionIsLoaded("json")) {
			DuckDB wrapper(db);
			linked.load(wrapper);
		}
	}
	auto contains = loader.TryGetFunction("json_contains");
	if (!contains) {
		return;
	}
	for (auto &function : contains->Cast<ScalarFunctionCatalogEntry>().functions.functions) {
		auto limited = make_shared_ptr<ScalarFunction>(*function);
		const auto original = function->GetFunctionCallback();
		limited->SetFunctionCallback([original](DataChunk &args, ExpressionState &state, Vector &result) {
			for (auto &argument : args.data) {
				UnifiedVectorFormat format;
				argument.ToUnifiedFormat(format);
				auto texts = UnifiedVectorFormat::GetData<string_t>(format);
				const idx_t rows = argument.GetVectorType() == VectorType::CONSTANT_VECTOR ? 1 : args.size();
				for (idx_t row = 0; row < rows; row++) {
					const auto index = format.sel->get_index(row);
					if (format.validity.RowIsValid(index) && texts[index].GetSize() > QUACKAPI_MAX_JSON_NESTING) {
						CheckNesting(texts[index].GetString());
					}
				}
			}
			original(args, state, result);
		});
		limited->SetFallible();
		function = std::move(limited);
	}
}

} // namespace duckdb
