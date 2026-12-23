#include "quackapi_problem.hpp"

#include <cstdlib>

#include "yyjson.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

bool QuackapiProblemDetails(int status, const string &title, const string &path, string &body) {
	static constexpr yyjson_read_flag FLAGS = YYJSON_READ_ALLOW_INF_AND_NAN | YYJSON_READ_BIGNUM_AS_RAW;
	auto input = yyjson_read(body.data(), body.size(), FLAGS);
	auto root = yyjson_doc_get_root(input);
	auto detail = yyjson_obj_size(root) == 1 ? yyjson_obj_get(root, "detail") : nullptr;
	if (!detail) {
		yyjson_doc_free(input);
		return false;
	}
	auto output = yyjson_mut_doc_new(nullptr);
	auto problem = yyjson_mut_obj(output);
	yyjson_mut_doc_set_root(output, problem);
	auto own = [&](const char *key) {
		return yyjson_obj_get(detail, key) != nullptr;
	};
	if (!own("type")) {
		yyjson_mut_obj_add_str(output, problem, "type", "about:blank");
	}
	if (!own("title")) {
		yyjson_mut_obj_add_strn(output, problem, "title", title.data(), title.size());
	}
	yyjson_mut_obj_add_int(output, problem, "status", status);
	if (yyjson_is_obj(detail)) {
		size_t index, count;
		yyjson_val *key, *value;
		yyjson_obj_foreach(detail, index, count, key, value) {
			// The status of the answer is the one that counts.
			if (!yyjson_equals_str(key, "status")) {
				yyjson_mut_obj_add(problem, yyjson_val_mut_copy(output, key), yyjson_val_mut_copy(output, value));
			}
		}
	} else if (yyjson_is_arr(detail)) {
		const auto issues = yyjson_arr_size(detail);
		auto first = yyjson_get_str(yyjson_obj_get(yyjson_arr_get_first(detail), "msg"));
		string text = issues == 1 && first ? string(first) : std::to_string(issues) + " errors, listed in \"errors\"";
		yyjson_mut_obj_add_strncpy(output, problem, "detail", text.data(), text.size());
		yyjson_mut_obj_add_val(output, problem, "errors", yyjson_val_mut_copy(output, detail));
	} else {
		yyjson_mut_obj_add_val(output, problem, "detail", yyjson_val_mut_copy(output, detail));
	}
	if (!own("instance")) {
		yyjson_mut_obj_add_strn(output, problem, "instance", path.data(), path.size());
	}
	size_t size = 0;
	auto text = yyjson_mut_write_opts(output, YYJSON_WRITE_ALLOW_INF_AND_NAN, nullptr, &size, nullptr);
	const bool written = text != nullptr;
	if (written) {
		body.assign(text, size);
	}
	free(text);
	yyjson_mut_doc_free(output);
	yyjson_doc_free(input);
	return written;
}

} // namespace duckdb
