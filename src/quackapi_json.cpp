#include "quackapi_util.hpp"

#include "duckdb/common/exception.hpp"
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
	size_t length = 0;
	std::unique_ptr<char, decltype(&free)> text(yyjson_mut_write(doc.get(), 0, &length), free);
	if (!text) {
		throw InternalException("Failed to write merged JSON");
	}
	return string(text.get(), length);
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

string QuackapiJsonString(duckdb_yyjson::yyjson_val *value) {
	using namespace duckdb_yyjson; // NOLINT
	return yyjson_is_str(value) ? string(yyjson_get_str(value), yyjson_get_len(value)) : string();
}

} // namespace duckdb
