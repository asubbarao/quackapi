#include "quackapi_body_error.hpp"

#include "duckdb/common/string_util.hpp"

#include "quackapi_util.hpp"
#include "yyjson.hpp"

#include <cstdlib>
#include <memory>

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

namespace {

string WriteJson(yyjson_val *value) {
	size_t size = 0;
	std::unique_ptr<char, decltype(&free)> text(
	    yyjson_val_write_opts(value, YYJSON_WRITE_ALLOW_INF_AND_NAN, nullptr, &size, nullptr), free);
	return text ? string(text.get(), size) : string("null");
}

class BodyErrorFinder {
public:
	BodyErrorFinder(const QuackapiJsonConvert &convert_p, QuackapiValidationIssue &error_p)
	    : convert(convert_p), error(error_p) {
	}

	//! Narrow a value that doesn't convert down to the part that is wrong. `error` already describes the value itself.
	void Narrow(yyjson_val *value, const LogicalType &type) {
		if (type.id() == LogicalTypeId::STRUCT && yyjson_is_obj(value)) {
			NarrowStruct(value, StructType::GetChildTypes(type));
		} else if (type.id() == LogicalTypeId::LIST && yyjson_is_arr(value)) {
			NarrowList(value, ListType::GetChildType(type));
		} else if (type.id() == LogicalTypeId::ARRAY && yyjson_is_arr(value)) {
			NarrowList(value, ArrayType::GetChildType(type));
		}
	}

	//! True when the JSON doesn't convert; `error` then says why.
	bool Fails(const string &json, const LogicalType &type) {
		auto message = convert(json, type);
		if (message.empty()) {
			return false;
		}
		error.message = ReadableMessage(std::move(message));
		error.type = "type_error";
		return true;
	}

	string loc = "\"body\"";

private:
	void NarrowStruct(yyjson_val *object, const child_list_t<LogicalType> &fields) {
		const auto own_error = error;
		for (auto &field : fields) {
			auto name = field.first.GetIdentifierName();
			auto member = yyjson_obj_getn(object, name.data(), name.size());
			if (member && Fails(WriteJson(member), field.second)) {
				loc += "," + Quoted(name);
				Narrow(member, field.second);
				return;
			}
		}
		error = own_error;
		for (auto &field : fields) {
			auto name = field.first.GetIdentifierName();
			if (!yyjson_obj_getn(object, name.data(), name.size())) {
				loc += "," + Quoted(name);
				error.message = "Field required";
				error.type = "missing";
				return;
			}
		}
	}

	//! Halves the list until one element is left, so a long list costs a few conversions and not one per element.
	void NarrowList(yyjson_val *array, const LogicalType &child_type) {
		vector<yyjson_val *> elements;
		size_t index, count;
		yyjson_val *element;
		yyjson_arr_foreach(array, index, count, element) {
			elements.push_back(element);
		}
		const auto list_type = LogicalType::LIST(child_type);
		const auto own_error = error;
		idx_t begin = 0;
		idx_t end = elements.size();
		if (!Fails(Slice(elements, begin, end), list_type)) {
			// Every element converts: the ARRAY has the wrong length.
			error = own_error;
			return;
		}
		while (end - begin > 1) {
			const idx_t middle = begin + (end - begin) / 2;
			if (Fails(Slice(elements, begin, middle), list_type)) {
				end = middle;
			} else {
				begin = middle;
			}
		}
		loc += "," + to_string(begin);
		if (Fails(WriteJson(elements[begin]), child_type)) {
			Narrow(elements[begin], child_type);
		}
	}

	static string Slice(const vector<yyjson_val *> &elements, idx_t begin, idx_t end) {
		string json = "[";
		for (idx_t i = begin; i < end; i++) {
			if (i > begin) {
				json += ",";
			}
			json += WriteJson(elements[i]);
		}
		return json + "]";
	}

	//! Drops what DuckDB adds around the reason: that a cast failed, and advice about reading JSON files.
	static string ReadableMessage(string message) {
		const string prefix = "Failed to cast value: ";
		if (StringUtil::StartsWith(message, prefix)) {
			message = message.substr(prefix.size());
		}
		return message.substr(0, message.find("\n If this error occurred during read_json"));
	}

	static string Quoted(const string &name) {
		return "\"" + QuackapiJsonEscape(name) + "\"";
	}

	const QuackapiJsonConvert &convert;
	QuackapiValidationIssue &error;
};

} // namespace

bool QuackapiFindBodyError(const QuackapiJsonConvert &convert, const string &body, const LogicalType &type,
                           QuackapiValidationIssue &error) {
	BodyErrorFinder finder(convert, error);
	if (!finder.Fails(body, type)) {
		return false;
	}
	// JSONCommon::READ_FLAG of DuckDB's json extension.
	std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> document(
	    yyjson_read(body.data(), body.size(),
	                YYJSON_READ_ALLOW_INF_AND_NAN | YYJSON_READ_ALLOW_TRAILING_COMMAS | YYJSON_READ_BIGNUM_AS_RAW),
	    yyjson_doc_free);
	if (document) {
		finder.Narrow(yyjson_doc_get_root(document.get()), type);
	} else {
		error.message = "JSON decode error";
		error.type = "json_invalid";
	}
	error.loc_json = "[" + finder.loc + "]";
	return true;
}

} // namespace duckdb
