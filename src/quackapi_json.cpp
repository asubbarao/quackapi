#include "quackapi_util.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "quackapi_yyjson.hpp"

namespace duckdb {

namespace {

struct JsonDocument {
	explicit JsonDocument(const string &text)
	    : doc(duckdb_yyjson::yyjson_read(text.data(), text.size(), 0), duckdb_yyjson::yyjson_doc_free) {
	}
	duckdb_yyjson::yyjson_val *Root() const {
		return doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
	}
	std::unique_ptr<duckdb_yyjson::yyjson_doc, decltype(&duckdb_yyjson::yyjson_doc_free)> doc;
};

} // namespace

bool QuackapiIsJson(const string &text) {
	return JsonDocument(text).Root() != nullptr;
}

bool QuackapiIsJsonObject(const string &text) {
	return duckdb_yyjson::yyjson_is_obj(JsonDocument(text).Root());
}

string QuackapiMergeJson(const string &json, const string &patch) {
	using namespace duckdb_yyjson; // NOLINT
	if (patch.empty()) {
		return json;
	}
	JsonDocument original(json), change(patch);
	if (!original.Root() || !change.Root()) {
		throw InvalidInputException("Cannot merge text that is not JSON");
	}
	std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> doc(yyjson_mut_doc_new(nullptr),
	                                                                    yyjson_mut_doc_free);
	auto merged = yyjson_merge_patch(doc.get(), original.Root(), change.Root());
	yyjson_mut_doc_set_root(doc.get(), merged);
	string result;
	if (!QuackapiWriteJson(doc.get(), result)) {
		throw InternalException("Failed to write merged JSON");
	}
	return result;
}

QuackapiJsonDocument QuackapiReadJson(const string &text) {
	using namespace duckdb_yyjson; // NOLINT
	return QuackapiJsonDocument(yyjson_read(text.data(), text.size(), YYJSON_READ_NUMBER_AS_RAW), yyjson_doc_free);
}

string QuackapiWriteJson(duckdb_yyjson::yyjson_val *value) {
	size_t size = 0;
	std::unique_ptr<char, decltype(&free)> text(
	    duckdb_yyjson::yyjson_val_write(value, duckdb_yyjson::YYJSON_WRITE_NOFLAG, &size), free);
	return text ? string(text.get(), size) : string("null");
}

bool QuackapiWriteJson(duckdb_yyjson::yyjson_mut_doc *document, string &result) {
	size_t size = 0;
	std::unique_ptr<char, decltype(&free)> text(
	    duckdb_yyjson::yyjson_mut_write(document, duckdb_yyjson::YYJSON_WRITE_NOFLAG, &size), free);
	if (!text) {
		return false;
	}
	result.assign(text.get(), size);
	return true;
}

string QuackapiJsonString(duckdb_yyjson::yyjson_val *value) {
	using namespace duckdb_yyjson; // NOLINT
	return yyjson_is_str(value) ? string(yyjson_get_str(value), yyjson_get_len(value)) : string();
}

string QuackapiJsonString(duckdb_yyjson::yyjson_mut_val *value) {
	using namespace duckdb_yyjson; // NOLINT
	return yyjson_mut_is_str(value) ? string(yyjson_mut_get_str(value), yyjson_mut_get_len(value)) : string();
}

void QuackapiSetJsonString(duckdb_yyjson::yyjson_mut_doc *document, duckdb_yyjson::yyjson_mut_val *value,
                           const string &text) {
	using namespace duckdb_yyjson; // NOLINT
	auto copy = yyjson_mut_strncpy(document, text.data(), text.size());
	yyjson_mut_set_strn(value, yyjson_mut_get_str(copy), text.size());
}

vector<duckdb_yyjson::yyjson_val *> QuackapiSchemasInPlace(duckdb_yyjson::yyjson_doc *document,
                                                           duckdb_yyjson::yyjson_val *schema) {
	using namespace duckdb_yyjson; // NOLINT
	vector<yyjson_val *> result;
	size_t index, count;
	yyjson_val *key, *member;
	auto reference = yyjson_get_str(yyjson_obj_get(schema, "$ref"));
	if (reference && reference[0] == '#') {
		const auto pointer = StringUtil::URLDecode(reference + 1);
		result.push_back(yyjson_doc_ptr_getn(document, pointer.data(), pointer.size()));
	}
	for (auto combined : {"allOf", "anyOf", "oneOf"}) {
		yyjson_arr_foreach(yyjson_obj_get(schema, combined), index, count, member) {
			result.push_back(member);
		}
	}
	for (auto conditional : {"if", "then", "else", "not"}) {
		result.push_back(yyjson_obj_get(schema, conditional));
	}
	for (auto keyword : {"dependentSchemas", "dependencies"}) {
		auto schemas = yyjson_obj_get(schema, keyword);
		if (!schemas) {
			continue;
		}
		yyjson_obj_foreach(schemas, index, count, key, member) {
			result.push_back(member);
		}
	}
	return result;
}

namespace {

//! Looks for a way back to a schema that is still open. `state` is true for those, and false for finished ones.
bool ComesBack(duckdb_yyjson::yyjson_doc *document, duckdb_yyjson::yyjson_val *schema,
               unordered_map<duckdb_yyjson::yyjson_val *, bool> &state) {
	if (!duckdb_yyjson::yyjson_is_obj(schema)) {
		return false;
	}
	auto seen = state.emplace(schema, true);
	if (!seen.second) {
		return seen.first->second;
	}
	for (auto next : QuackapiSchemasInPlace(document, schema)) {
		if (ComesBack(document, next, state)) {
			return true;
		}
	}
	state[schema] = false;
	return false;
}

bool AnyComesBack(duckdb_yyjson::yyjson_doc *document, duckdb_yyjson::yyjson_val *value,
                  unordered_map<duckdb_yyjson::yyjson_val *, bool> &state) {
	using namespace duckdb_yyjson; // NOLINT
	if (ComesBack(document, value, state)) {
		return true;
	}
	size_t index, count;
	yyjson_val *key, *member;
	yyjson_arr_foreach(value, index, count, member) {
		if (AnyComesBack(document, member, state)) {
			return true;
		}
	}
	yyjson_obj_foreach(value, index, count, key, member) {
		if (AnyComesBack(document, member, state)) {
			return true;
		}
	}
	return false;
}

} // namespace

bool QuackapiSchemaNeverEnds(const string &schema) {
	auto document = QuackapiReadJson(schema);
	unordered_map<duckdb_yyjson::yyjson_val *, bool> state;
	return document && AnyComesBack(document.get(), yyjson_doc_get_root(document.get()), state);
}

} // namespace duckdb
