#include "quackapi_validation.hpp"

#include "quackapi_param.hpp"
#include "quackapi_type_issue.hpp"
#include "quackapi_util.hpp"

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

enum class JsonNodeKind : uint8_t { NIL, BOOL, NUMBER, STRING, ARRAY, OBJECT };

struct JsonNode {
	JsonNodeKind kind = JsonNodeKind::NIL;
	string scalar;
	vector<JsonNode> children;
	vector<pair<string, JsonNode>> members;
};

//! Small, dependency-free JSON reader used only for declared structures and
//! error locations. DuckDB still owns request parsing and type validation.
class JsonReader {
public:
	explicit JsonReader(const string &input_p) : input(input_p) {
	}

	bool ParseDocument(JsonNode &result) {
		SkipWhitespace();
		if (!ParseValue(result, 0)) {
			return false;
		}
		SkipWhitespace();
		return position == input.size();
	}

private:
	static constexpr idx_t MAX_NESTING_DEPTH = 128;
	const string &input;
	idx_t position = 0;

	void SkipWhitespace() {
		while (position < input.size() && (input[position] == ' ' || input[position] == '\n' ||
		                                   input[position] == '\r' || input[position] == '\t')) {
			position++;
		}
	}

	bool Consume(char expected) {
		SkipWhitespace();
		if (position >= input.size() || input[position] != expected) {
			return false;
		}
		position++;
		return true;
	}

	static int HexValue(char c) {
		if (c >= '0' && c <= '9') {
			return c - '0';
		}
		if (c >= 'a' && c <= 'f') {
			return 10 + c - 'a';
		}
		if (c >= 'A' && c <= 'F') {
			return 10 + c - 'A';
		}
		return -1;
	}

	static void AppendUtf8(string &target, uint32_t codepoint) {
		if (codepoint <= 0x7f) {
			target += char(codepoint);
		} else if (codepoint <= 0x7ff) {
			target += char(0xc0 | (codepoint >> 6));
			target += char(0x80 | (codepoint & 0x3f));
		} else if (codepoint <= 0xffff) {
			target += char(0xe0 | (codepoint >> 12));
			target += char(0x80 | ((codepoint >> 6) & 0x3f));
			target += char(0x80 | (codepoint & 0x3f));
		} else {
			target += char(0xf0 | (codepoint >> 18));
			target += char(0x80 | ((codepoint >> 12) & 0x3f));
			target += char(0x80 | ((codepoint >> 6) & 0x3f));
			target += char(0x80 | (codepoint & 0x3f));
		}
	}

	bool ParseUnicodeEscape(uint32_t &codepoint) {
		if (position + 4 > input.size()) {
			return false;
		}
		codepoint = 0;
		for (idx_t i = 0; i < 4; i++) {
			auto hex = HexValue(input[position++]);
			if (hex < 0) {
				return false;
			}
			codepoint = (codepoint << 4) | uint32_t(hex);
		}
		return true;
	}

	bool ParseString(string &result) {
		if (!Consume('"')) {
			return false;
		}
		result.clear();
		while (position < input.size()) {
			auto c = input[position++];
			if (c == '"') {
				return true;
			}
			if (uint8_t(c) < 0x20) {
				return false;
			}
			if (c != '\\') {
				result += c;
				continue;
			}
			if (position >= input.size()) {
				return false;
			}
			auto escaped = input[position++];
			switch (escaped) {
			case '"':
			case '\\':
			case '/':
				result += escaped;
				break;
			case 'b':
				result += '\b';
				break;
			case 'f':
				result += '\f';
				break;
			case 'n':
				result += '\n';
				break;
			case 'r':
				result += '\r';
				break;
			case 't':
				result += '\t';
				break;
			case 'u': {
				uint32_t codepoint;
				if (!ParseUnicodeEscape(codepoint)) {
					return false;
				}
				if (codepoint >= 0xd800 && codepoint <= 0xdbff && position + 6 <= input.size() &&
				    input[position] == '\\' && input[position + 1] == 'u') {
					position += 2;
					uint32_t low;
					if (!ParseUnicodeEscape(low) || low < 0xdc00 || low > 0xdfff) {
						return false;
					}
					codepoint = 0x10000 + ((codepoint - 0xd800) << 10) + (low - 0xdc00);
				}
				AppendUtf8(result, codepoint);
				break;
			}
			default:
				return false;
			}
		}
		return false;
	}

	bool ParseValue(JsonNode &result, idx_t depth) {
		SkipWhitespace();
		if (position >= input.size()) {
			return false;
		}
		auto c = input[position];
		if (c == '"') {
			result.kind = JsonNodeKind::STRING;
			return ParseString(result.scalar);
		}
		if (c == '{') {
			return depth < MAX_NESTING_DEPTH && ParseObject(result, depth);
		}
		if (c == '[') {
			return depth < MAX_NESTING_DEPTH && ParseArray(result, depth);
		}
		if (input.compare(position, 4, "true") == 0 || input.compare(position, 5, "false") == 0) {
			result.kind = JsonNodeKind::BOOL;
			result.scalar = input.compare(position, 4, "true") == 0 ? "true" : "false";
			position += input.compare(position, 4, "true") == 0 ? 4 : 5;
			return true;
		}
		if (input.compare(position, 4, "null") == 0) {
			result.kind = JsonNodeKind::NIL;
			position += 4;
			return true;
		}
		if (c == '-' || (c >= '0' && c <= '9')) {
			auto start = position++;
			while (position < input.size()) {
				auto number_char = input[position];
				if (!((number_char >= '0' && number_char <= '9') || number_char == '.' || number_char == 'e' ||
				      number_char == 'E' || number_char == '+' || number_char == '-')) {
					break;
				}
				position++;
			}
			result.kind = JsonNodeKind::NUMBER;
			result.scalar = input.substr(start, position - start);
			return true;
		}
		return false;
	}

	bool ParseArray(JsonNode &result, idx_t depth) {
		if (!Consume('[')) {
			return false;
		}
		result.kind = JsonNodeKind::ARRAY;
		result.children.clear();
		SkipWhitespace();
		if (position < input.size() && input[position] == ']') {
			position++;
			return true;
		}
		while (true) {
			// DuckDB's reader allows a comma after the last element too.
			SkipWhitespace();
			if (!result.children.empty() && position < input.size() && input[position] == ']') {
				position++;
				return true;
			}
			JsonNode child;
			if (!ParseValue(child, depth + 1)) {
				return false;
			}
			result.children.push_back(std::move(child));
			SkipWhitespace();
			if (position >= input.size()) {
				return false;
			}
			if (input[position] == ']') {
				position++;
				return true;
			}
			if (input[position++] != ',') {
				return false;
			}
		}
	}

	bool ParseObject(JsonNode &result, idx_t depth) {
		if (!Consume('{')) {
			return false;
		}
		result.kind = JsonNodeKind::OBJECT;
		result.members.clear();
		SkipWhitespace();
		if (position < input.size() && input[position] == '}') {
			position++;
			return true;
		}
		while (true) {
			SkipWhitespace();
			if (!result.members.empty() && position < input.size() && input[position] == '}') {
				position++;
				return true;
			}
			string key;
			if (!ParseString(key) || !Consume(':')) {
				return false;
			}
			JsonNode value;
			if (!ParseValue(value, depth + 1)) {
				return false;
			}
			result.members.emplace_back(std::move(key), std::move(value));
			SkipWhitespace();
			if (position >= input.size()) {
				return false;
			}
			if (input[position] == '}') {
				position++;
				return true;
			}
			if (input[position++] != ',') {
				return false;
			}
		}
	}
};

bool IsCanonicalArrayIndex(const string &segment) {
	if (segment.empty() || (segment.size() > 1 && segment[0] == '0')) {
		return false;
	}
	for (auto c : segment) {
		if (c < '0' || c > '9') {
			return false;
		}
	}
	return true;
}

string DecodeJsonPointerSegment(const string &segment) {
	string result;
	result.reserve(segment.size());
	for (idx_t i = 0; i < segment.size(); i++) {
		if (segment[i] == '~' && i + 1 < segment.size()) {
			if (segment[i + 1] == '0') {
				result += '~';
				i++;
				continue;
			}
			if (segment[i + 1] == '1') {
				result += '/';
				i++;
				continue;
			}
		}
		result += segment[i];
	}
	return result;
}

const JsonNode *FindMember(const JsonNode &node, const string &name) {
	for (auto &member : node.members) {
		if (member.first == name) {
			return &member.second;
		}
	}
	return nullptr;
}

idx_t ParseIndex(const string &segment) {
	idx_t index = 0;
	for (auto c : segment) {
		auto digit = idx_t(c - '0');
		if (index > (idx_t(-1) - digit) / 10) {
			return idx_t(-1);
		}
		index = index * 10 + digit;
	}
	return index;
}

bool TransformNodeHasVariant(const JsonNode &node) {
	if (node.kind == JsonNodeKind::STRING) {
		auto declared_type = node.scalar;
		StringUtil::Trim(declared_type);
		if (StringUtil::Upper(declared_type) == "VARIANT") {
			return true;
		}
	}
	for (const auto &child : node.children) {
		if (TransformNodeHasVariant(child)) {
			return true;
		}
	}
	for (const auto &member : node.members) {
		if (TransformNodeHasVariant(member.second)) {
			return true;
		}
	}
	return false;
}

string SerializeTransformNode(const JsonNode &node, bool replace_variant) {
	switch (node.kind) {
	case JsonNodeKind::NIL:
		return "null";
	case JsonNodeKind::BOOL:
	case JsonNodeKind::NUMBER:
		return node.scalar;
	case JsonNodeKind::STRING: {
		auto value = node.scalar;
		StringUtil::Trim(value);
		if (replace_variant && StringUtil::Upper(value) == "VARIANT") {
			value = "JSON";
		} else {
			value = node.scalar;
		}
		return "\"" + QuackapiJsonEscape(value) + "\"";
	}
	case JsonNodeKind::ARRAY: {
		string result = "[";
		for (idx_t i = 0; i < node.children.size(); i++) {
			if (i > 0) {
				result += ",";
			}
			result += SerializeTransformNode(node.children[i], replace_variant);
		}
		return result + "]";
	}
	case JsonNodeKind::OBJECT: {
		string result = "{";
		for (idx_t i = 0; i < node.members.size(); i++) {
			if (i > 0) {
				result += ",";
			}
			result += "\"" + QuackapiJsonEscape(node.members[i].first) +
			          "\":" + SerializeTransformNode(node.members[i].second, replace_variant);
		}
		return result + "}";
	}
	}
	return "null";
}

const JsonNode *FindTransformMember(const JsonNode &node, const string &name) {
	for (const auto &member : node.members) {
		if (StringUtil::CIEquals(member.first, name)) {
			return &member.second;
		}
	}
	return nullptr;
}

LogicalType RestoreVariantLeaves(const LogicalType &intermediate_type, const JsonNode &declaration) {
	if (declaration.kind == JsonNodeKind::STRING) {
		auto declared_type = declaration.scalar;
		StringUtil::Trim(declared_type);
		return StringUtil::Upper(declared_type) == "VARIANT" ? LogicalType::VARIANT() : intermediate_type;
	}
	if (declaration.kind == JsonNodeKind::OBJECT && intermediate_type.id() == LogicalTypeId::STRUCT) {
		auto children = StructType::GetChildTypes(intermediate_type);
		for (auto &child : children) {
			auto declared_child = FindTransformMember(declaration, child.first.GetIdentifierName());
			if (declared_child) {
				child.second = RestoreVariantLeaves(child.second, *declared_child);
			}
		}
		return LogicalType::STRUCT(std::move(children));
	}
	if (declaration.kind == JsonNodeKind::ARRAY && !declaration.children.empty()) {
		if (intermediate_type.id() == LogicalTypeId::LIST) {
			return LogicalType::LIST(
			    RestoreVariantLeaves(ListType::GetChildType(intermediate_type), declaration.children[0]));
		}
		if (intermediate_type.id() == LogicalTypeId::ARRAY) {
			return LogicalType::ARRAY(
			    RestoreVariantLeaves(ArrayType::GetChildType(intermediate_type), declaration.children[0]),
			    ArrayType::GetSize(intermediate_type));
		}
	}
	return intermediate_type;
}

QuackapiInputKind InputKind(const JsonNode &node) {
	return node.kind == JsonNodeKind::STRING   ? QuackapiInputKind::TEXT
	       : node.kind == JsonNodeKind::NUMBER ? QuackapiInputKind::NUMBER
	                                           : QuackapiInputKind::OTHER;
}

void FindNestedIssues(const JsonNode &node, const LogicalType &type, const string &loc, bool fields_required,
                      vector<QuackapiValidationIssue> &issues) {
	if (node.kind == JsonNodeKind::NIL || issues.size() >= QUACKAPI_MAX_BODY_ISSUES) {
		return;
	}
	auto inner_loc = [&](const string &segment) {
		return loc.substr(0, loc.size() - 1) + "," + segment + "]";
	};
	switch (type.id()) {
	case LogicalTypeId::STRUCT:
		if (node.kind != JsonNodeKind::OBJECT) {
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
				FindNestedIssues(*member, child.second, child_loc, fields_required, issues);
			} else if (fields_required) {
				issues.push_back({child_loc, "Field required", "missing"});
			}
		}
		return;
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY: {
		if (node.kind != JsonNodeKind::ARRAY) {
			issues.push_back(QuackapiTypeIssue(loc, type, InputKind(node)));
			return;
		}
		auto &child_type =
		    type.id() == LogicalTypeId::LIST ? ListType::GetChildType(type) : ArrayType::GetChildType(type);
		const auto issues_before = issues.size();
		for (idx_t i = 0; i < node.children.size() && issues.size() < QUACKAPI_MAX_BODY_ISSUES; i++) {
			FindNestedIssues(node.children[i], child_type, inner_loc(std::to_string(i)), fields_required, issues);
		}
		if (type.id() == LogicalTypeId::ARRAY && node.children.size() != ArrayType::GetSize(type) &&
		    issues.size() == issues_before) {
			const idx_t size = ArrayType::GetSize(type);
			issues.push_back(QuackapiItemCountIssue(loc, node.children.size() < size, size, node.children.size()));
		}
		return;
	}
	case LogicalTypeId::MAP:
		if (node.kind != JsonNodeKind::OBJECT) {
			issues.push_back(QuackapiTypeIssue(loc, type, InputKind(node)));
			return;
		}
		for (auto &member : node.members) {
			FindNestedIssues(member.second, MapType::ValueType(type),
			                 inner_loc("\"" + QuackapiJsonEscape(member.first) + "\""), fields_required, issues);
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
	if (node.kind == JsonNodeKind::OBJECT || node.kind == JsonNodeKind::ARRAY) {
		issue = QuackapiTypeIssue(loc, type, InputKind(node));
	} else if (node.kind == JsonNodeKind::BOOL) {
		// true and false become a value of every type that a number does.
		return;
	} else if (QuackapiIsWholeNumber(type)) {
		// 5.0 is a whole number, as in FastAPI. 1.5 is not, and DuckDB would round it.
		Value value;
		if (!QuackapiIsWholeValue(node.scalar) || !QuackapiTryCast(Value(node.scalar), type, value)) {
			issue = QuackapiTypeIssue(loc, type, InputKind(node), node.scalar);
		}
	} else {
		Value value;
		QuackapiCastText(node.scalar, type, value, issue, InputKind(node));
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
void FitNode(JsonNode &node, const LogicalType &type, QuackapiJsonFields fields) {
	switch (type.id()) {
	case LogicalTypeId::STRUCT: {
		if (node.kind != JsonNodeKind::OBJECT) {
			return;
		}
		if (fields == QuackapiJsonFields::KEEP) {
			for (auto &member : node.members) {
				for (auto &child : StructType::GetChildTypes(type)) {
					if (StringUtil::CIEquals(member.first, child.first.GetIdentifierName())) {
						FitNode(member.second, child.second, fields);
					}
				}
			}
			return;
		}
		vector<pair<string, JsonNode>> members;
		for (auto &child : StructType::GetChildTypes(type)) {
			auto &name = child.first.GetIdentifierName();
			// The last one, as everywhere else when a name is repeated.
			auto member =
			    std::find_if(node.members.rbegin(), node.members.rend(), [&](const pair<string, JsonNode> &entry) {
				    return StringUtil::CIEquals(entry.first, name);
			    });
			if (member != node.members.rend()) {
				FitNode(member->second, child.second, fields);
				members.emplace_back(name, std::move(member->second));
			} else if (fields == QuackapiJsonFields::FILL) {
				members.emplace_back(name, JsonNode());
			}
		}
		node.members = std::move(members);
		return;
	}
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY: {
		auto &child_type =
		    type.id() == LogicalTypeId::LIST ? ListType::GetChildType(type) : ArrayType::GetChildType(type);
		for (auto &child : node.children) {
			FitNode(child, child_type, fields);
		}
		return;
	}
	case LogicalTypeId::MAP:
		for (auto &member : node.members) {
			FitNode(member.second, MapType::ValueType(type), fields);
		}
		return;
	default:
		if (node.kind == JsonNodeKind::STRING) {
			QuackapiValidationIssue issue;
			QuackapiNormalizeText(type, node.scalar, issue);
		}
	}
}

} // namespace

vector<QuackapiValidationIssue> QuackapiNestedIssues(const string &json, const LogicalType &type,
                                                     const string &loc_json, bool fields_required) {
	vector<QuackapiValidationIssue> issues;
	JsonNode root;
	if (JsonReader(json).ParseDocument(root)) {
		FindNestedIssues(root, type, loc_json, fields_required, issues);
	}
	return issues;
}

bool QuackapiFitJson(string &json, const LogicalType &type, QuackapiJsonFields fields) {
	JsonNode root;
	if (!JsonReader(json).ParseDocument(root)) {
		return false;
	}
	FitNode(root, type, fields);
	auto fitted = SerializeTransformNode(root, false);
	if (fitted == json) {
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
	JsonNode root;
	const JsonNode *current = JsonReader(json_body).ParseDocument(root) ? &root : nullptr;
	idx_t start = pointer.size() > 0 && pointer[0] == '/' ? 1 : 0;
	while (true) {
		auto end = pointer.find('/', start);
		auto raw_segment = pointer.substr(start, end == string::npos ? string::npos : end - start);
		auto segment = DecodeJsonPointerSegment(raw_segment);
		result += ",";
		if (current && current->kind == JsonNodeKind::ARRAY && IsCanonicalArrayIndex(segment)) {
			result += segment;
			auto index = ParseIndex(segment);
			current = index < current->children.size() ? &current->children[index] : nullptr;
		} else {
			result += "\"" + QuackapiJsonEscape(segment) + "\"";
			current = current && current->kind == JsonNodeKind::OBJECT ? FindMember(*current, segment) : nullptr;
		}
		if (end == string::npos) {
			break;
		}
		start = end + 1;
	}
	return result + "]";
}

bool QuackapiDuckdbTransformHasVariant(const string &body_type) {
	JsonNode structure;
	return JsonReader(body_type).ParseDocument(structure) && TransformNodeHasVariant(structure);
}

bool QuackapiDuckdbTransformVariantLeavesAsJson(const string &body_type, string &normalized_body_type) {
	JsonNode structure;
	if (!JsonReader(body_type).ParseDocument(structure) || !TransformNodeHasVariant(structure)) {
		return false;
	}
	normalized_body_type = SerializeTransformNode(structure, true);
	return true;
}

bool QuackapiDuckdbTransformRestoreVariantLeaves(const LogicalType &intermediate_type, const string &body_type,
                                                 LogicalType &result_type) {
	JsonNode structure;
	if (!JsonReader(body_type).ParseDocument(structure) || !TransformNodeHasVariant(structure)) {
		return false;
	}
	result_type = RestoreVariantLeaves(intermediate_type, structure);
	return true;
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
