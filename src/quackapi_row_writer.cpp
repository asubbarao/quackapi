#include "quackapi_row_writer.hpp"

#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"

#include "quackapi_util.hpp"

#include <charconv>
#include <cmath>
#include <cstring>

namespace duckdb {

namespace {

bool NeedsJsonEscape(unsigned char c) {
	return c < 0x20 || c == '"' || c == '\\';
}

//! True when any of the eight bytes may need escaping. A false positive only costs a byte-wise look.
bool MayNeedJsonEscape(const char *data) {
	constexpr uint64_t ONES = 0x0101010101010101ULL;
	constexpr uint64_t HIGH_BITS = 0x8080808080808080ULL;
	uint64_t word;
	memcpy(&word, data, sizeof(word));
	const uint64_t quote = word ^ (ONES * '"');
	const uint64_t backslash = word ^ (ONES * '\\');
	const uint64_t control = (word - ONES * 0x20) & ~word;
	return ((control | ((quote - ONES) & ~quote) | ((backslash - ONES) & ~backslash)) & HIGH_BITS) != 0;
}

void AppendJsonString(const char *data, idx_t size, string &out) {
	out += '"';
	idx_t unwritten = 0;
	idx_t i = 0;
	while (i < size) {
		if (i + sizeof(uint64_t) <= size && !MayNeedJsonEscape(data + i)) {
			i += sizeof(uint64_t);
			continue;
		}
		if (NeedsJsonEscape(static_cast<unsigned char>(data[i]))) {
			out.append(data + unwritten, i - unwritten);
			out += QuackapiJsonEscape(string(1, data[i]));
			unwritten = i + 1;
		}
		i++;
	}
	out.append(data + unwritten, size - unwritten);
	out += '"';
}

void AppendCsvField(const char *data, idx_t size, string &out) {
	bool quote = false;
	for (idx_t i = 0; i < size && !quote; i++) {
		quote = data[i] == '"' || data[i] == ',' || data[i] == '\n' || data[i] == '\r';
	}
	if (!quote) {
		out.append(data, size);
		return;
	}
	out += '"';
	for (idx_t i = 0; i < size; i++) {
		if (data[i] == '"') {
			out += '"';
		}
		out += data[i];
	}
	out += '"';
}

template <class T>
void AppendInteger(const UnifiedVectorFormat &format, idx_t index, string &out) {
	char buffer[24];
	auto end = std::to_chars(buffer, buffer + sizeof(buffer), UnifiedVectorFormat::GetData<T>(format)[index]).ptr;
	out.append(buffer, end - buffer);
}

//! DuckDB writes a DECIMAL whose digits are all fractional as ".50"; JSON needs "0.50".
void AppendJsonNumberText(const char *data, idx_t size, string &out) {
	if (size > 0 && data[0] == '-') {
		out += '-';
		data++;
		size--;
	}
	if (size > 0 && data[0] == '.') {
		out += '0';
	}
	out.append(data, size);
}

} // namespace

string QuackapiValueToJson(const Value &value) {
	if (value.IsNull()) {
		return "null";
	}
	auto &type = value.type();
	switch (type.id()) {
	case LogicalTypeId::VARIANT:
		// DuckDB owns the VARIANT representation. Unwrap it to native Values so
		// nested objects, lists, scalars and variant null retain their JSON types.
		return QuackapiValueToJson(VariantValue::GetValue(value));
	case LogicalTypeId::BOOLEAN:
		return value.GetValue<bool>() ? "true" : "false";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
		return value.ToString();
	case LogicalTypeId::DECIMAL: {
		string result;
		auto text = value.ToString();
		AppendJsonNumberText(text.data(), text.size(), result);
		return result;
	}
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE: {
		auto d = value.GetValue<double>();
		if (std::isnan(d) || std::isinf(d)) {
			// JSON has no NaN/Infinity — mirror FastAPI/ujson and emit null
			return "null";
		}
		return value.ToString();
	}
	case LogicalTypeId::LIST: {
		auto &children = ListValue::GetChildren(value);
		string result = "[";
		for (idx_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				result += ",";
			}
			result += QuackapiValueToJson(children[i]);
		}
		result += "]";
		return result;
	}
	case LogicalTypeId::STRUCT: {
		auto &children = StructValue::GetChildren(value);
		auto &child_types = StructType::GetChildTypes(type);
		string result = "{";
		for (idx_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				result += ",";
			}
			result += "\"" + QuackapiJsonEscape(child_types[i].first.GetIdentifierName()) +
			          "\":" + QuackapiValueToJson(children[i]);
		}
		result += "}";
		return result;
	}
	default:
		return "\"" + QuackapiJsonEscape(value.ToString()) + "\"";
	}
}

//! Writes the values of one vector. The switch below mirrors QuackapiValueToJson type by type.
struct QuackapiColumnWriter {
	enum class Kind : uint8_t {
		ALWAYS_NULL,
		BOOLEAN,
		INT8,
		INT16,
		INT32,
		INT64,
		UINT8,
		UINT16,
		UINT32,
		UINT64,
		FLOAT,
		DOUBLE,
		//! A number DuckDB formats: its text, unquoted
		NUMBER_TEXT,
		STRING,
		LIST,
		STRUCT,
		VARIANT
	};

	explicit QuackapiColumnWriter(const LogicalType &type) : kind(KindOf(type)) {
		if (kind == Kind::LIST) {
			children.push_back(make_uniq<QuackapiColumnWriter>(ListType::GetChildType(type)));
		} else if (kind == Kind::STRUCT) {
			for (auto &child : StructType::GetChildTypes(type)) {
				auto name = child.first.GetIdentifierName();
				string prefix = children.empty() ? "{" : ",";
				AppendJsonString(name.data(), name.size(), prefix);
				child_prefixes.push_back(prefix + ":");
				children.push_back(make_uniq<QuackapiColumnWriter>(child.second));
			}
		}
		needs_text = kind == Kind::FLOAT || kind == Kind::DOUBLE || kind == Kind::NUMBER_TEXT ||
		             (kind == Kind::STRING && type.id() != LogicalTypeId::VARCHAR);
	}

	//! Text() returns the value's own text, whatever its type.
	void UsePlainText(const LogicalType &type) {
		plain_text = true;
		if (kind != Kind::ALWAYS_NULL) {
			kind = Kind::STRING;
			needs_text = type.id() != LogicalTypeId::VARCHAR;
		}
	}

	static Kind KindOf(const LogicalType &type) {
		switch (type.id()) {
		case LogicalTypeId::SQLNULL:
			return Kind::ALWAYS_NULL;
		case LogicalTypeId::BOOLEAN:
			return Kind::BOOLEAN;
		case LogicalTypeId::TINYINT:
			return Kind::INT8;
		case LogicalTypeId::SMALLINT:
			return Kind::INT16;
		case LogicalTypeId::INTEGER:
			return Kind::INT32;
		case LogicalTypeId::BIGINT:
			return Kind::INT64;
		case LogicalTypeId::UTINYINT:
			return Kind::UINT8;
		case LogicalTypeId::USMALLINT:
			return Kind::UINT16;
		case LogicalTypeId::UINTEGER:
			return Kind::UINT32;
		case LogicalTypeId::UBIGINT:
			return Kind::UINT64;
		case LogicalTypeId::FLOAT:
			return Kind::FLOAT;
		case LogicalTypeId::DOUBLE:
			return Kind::DOUBLE;
		case LogicalTypeId::HUGEINT:
		case LogicalTypeId::DECIMAL:
			return Kind::NUMBER_TEXT;
		case LogicalTypeId::LIST:
			return Kind::LIST;
		case LogicalTypeId::STRUCT:
			return Kind::STRUCT;
		case LogicalTypeId::VARIANT:
			return Kind::VARIANT;
		default:
			return Kind::STRING;
		}
	}

	void SetVector(const Vector &input, idx_t count) {
		source = &input;
		if (count == 0 || kind == Kind::ALWAYS_NULL || kind == Kind::VARIANT) {
			return;
		}
		input.ToUnifiedFormat(format);
		if (needs_text) {
			// The same cast Value::ToString runs, once per vector instead of once per cell.
			auto castable = Vector::Ref(input);
			text = make_uniq<Vector>(LogicalType::VARCHAR, count);
			VectorOperations::DefaultCast(castable, *text, count);
			text->ToUnifiedFormat(text_format);
		} else if (kind == Kind::LIST) {
			SetListChild(input, count);
		} else if (kind == Kind::STRUCT) {
			is_constant = input.GetVectorType() == VectorType::CONSTANT_VECTOR;
			auto &entries = StructVector::GetEntries(input);
			for (idx_t i = 0; i < children.size(); i++) {
				children[i]->SetVector(entries[i], is_constant ? 1 : count);
			}
		}
	}

	void SetListChild(const Vector &input, idx_t count) {
		auto &child = ListVector::GetChild(input);
		auto child_count = ListVector::GetListSize(input);
		list_entries = UnifiedVectorFormat::GetData<list_entry_t>(format);
		// A filtered result can point at a few lists inside a large child vector.
		// Preparing all of that child for a handful of rows would be wasted work.
		idx_t used = 0;
		for (idx_t i = 0; i < count; i++) {
			auto index = format.sel->get_index(i);
			if (format.validity.RowIsValid(index)) {
				used += list_entries[index].length;
			}
		}
		if (used >= child_count / 2) {
			children[0]->SetVector(child, child_count);
			compact_entries.clear();
			return;
		}
		SelectionVector used_rows(MaxValue<idx_t>(used, 1));
		compact_entries.assign(count, list_entry_t(0, 0));
		idx_t next = 0;
		for (idx_t i = 0; i < count; i++) {
			auto index = format.sel->get_index(i);
			if (!format.validity.RowIsValid(index)) {
				continue;
			}
			auto entry = list_entries[index];
			compact_entries[i] = list_entry_t(next, entry.length);
			for (idx_t j = 0; j < entry.length; j++) {
				used_rows.set_index(next++, entry.offset + j);
			}
		}
		compact_child = make_uniq<Vector>(Vector::Ref(child));
		compact_child->Slice(used_rows, used);
		children[0]->SetVector(*compact_child, used);
	}

	bool IsNull(idx_t row) const {
		return kind == Kind::ALWAYS_NULL || !format.validity.RowIsValid(format.sel->get_index(row));
	}

	const string_t &Text(idx_t row) const {
		auto &text_source = needs_text ? text_format : format;
		return UnifiedVectorFormat::GetData<string_t>(text_source)[text_source.sel->get_index(row)];
	}

	void AppendJson(idx_t row, string &out) {
		if (kind == Kind::VARIANT) {
			out += QuackapiValueToJson(source->GetValue(row));
			return;
		}
		if (IsNull(row)) {
			out += "null";
			return;
		}
		auto index = format.sel->get_index(row);
		switch (kind) {
		case Kind::BOOLEAN:
			out += UnifiedVectorFormat::GetData<bool>(format)[index] ? "true" : "false";
			break;
		case Kind::INT8:
			AppendInteger<int8_t>(format, index, out);
			break;
		case Kind::INT16:
			AppendInteger<int16_t>(format, index, out);
			break;
		case Kind::INT32:
			AppendInteger<int32_t>(format, index, out);
			break;
		case Kind::INT64:
			AppendInteger<int64_t>(format, index, out);
			break;
		case Kind::UINT8:
			AppendInteger<uint8_t>(format, index, out);
			break;
		case Kind::UINT16:
			AppendInteger<uint16_t>(format, index, out);
			break;
		case Kind::UINT32:
			AppendInteger<uint32_t>(format, index, out);
			break;
		case Kind::UINT64:
			AppendInteger<uint64_t>(format, index, out);
			break;
		case Kind::FLOAT:
			AppendFinite(std::isfinite(UnifiedVectorFormat::GetData<float>(format)[index]), row, out);
			break;
		case Kind::DOUBLE:
			AppendFinite(std::isfinite(UnifiedVectorFormat::GetData<double>(format)[index]), row, out);
			break;
		case Kind::NUMBER_TEXT:
			AppendFinite(true, row, out);
			break;
		case Kind::LIST: {
			auto entry = compact_entries.empty() ? list_entries[index] : compact_entries[row];
			out += '[';
			for (idx_t i = 0; i < entry.length; i++) {
				if (i > 0) {
					out += ',';
				}
				children[0]->AppendJson(entry.offset + i, out);
			}
			out += ']';
			break;
		}
		case Kind::STRUCT:
			if (children.empty()) {
				out += '{';
			}
			for (idx_t i = 0; i < children.size(); i++) {
				out += child_prefixes[i];
				children[i]->AppendJson(is_constant ? 0 : row, out);
			}
			out += '}';
			break;
		default: {
			auto &value = Text(row);
			AppendJsonString(value.GetData(), value.GetSize(), out);
		}
		}
	}

	//! JSON has no NaN/Infinity; like FastAPI, write null.
	void AppendFinite(bool finite, idx_t row, string &out) const {
		if (!finite) {
			out += "null";
			return;
		}
		auto &value = Text(row);
		AppendJsonNumberText(value.GetData(), value.GetSize(), out);
	}

	Kind kind;
	bool needs_text = false;
	bool plain_text = false;
	bool is_constant = false;
	const Vector *source = nullptr;
	UnifiedVectorFormat format;
	unique_ptr<Vector> text;
	UnifiedVectorFormat text_format;
	const list_entry_t *list_entries = nullptr;
	vector<list_entry_t> compact_entries;
	unique_ptr<Vector> compact_child;
	vector<unique_ptr<QuackapiColumnWriter>> children;
	vector<string> child_prefixes;
};

namespace {

bool IsCsvJsonCell(const LogicalType &type) {
	return type.id() == LogicalTypeId::LIST || type.id() == LogicalTypeId::STRUCT || type.id() == LogicalTypeId::MAP;
}

} // namespace

QuackapiRowWriter::QuackapiRowWriter(QuackapiRowFormat format_p, const vector<string> &names,
                                     const vector<LogicalType> &types, const vector<idx_t> &columns_p)
    : format(format_p), columns(columns_p) {
	if (format == QuackapiRowFormat::EVENT) {
		vector<idx_t> data_columns;
		for (auto column : columns) {
			const auto name = StringUtil::Lower(names[column]);
			const bool field = name == "sse_event" || name == "sse_id" || name == "sse_retry" ||
			                   name == "sse_comment" || name == "sse_data";
			if (field || name == "id") {
				AddEventField(name, column, types[column]);
			}
			if (!field) {
				data_columns.push_back(column);
			}
		}
		columns = std::move(data_columns);
	}
	for (auto column : columns) {
		auto &name = names[column];
		string prefix = json_prefixes.empty() ? "{" : ",";
		AppendJsonString(name.data(), name.size(), prefix);
		json_prefixes.push_back(prefix + ":");
		if (!writers.empty()) {
			csv_header += ',';
		}
		AppendCsvField(name.data(), name.size(), csv_header);
		writers.push_back(make_uniq<QuackapiColumnWriter>(types[column]));
		if (format == QuackapiRowFormat::TEXT || (format == QuackapiRowFormat::CSV && !IsCsvJsonCell(types[column]))) {
			writers.back()->UsePlainText(types[column]);
		}
	}
}

QuackapiRowWriter::~QuackapiRowWriter() {
}

void QuackapiRowWriter::SetChunk(DataChunk &chunk) {
	for (idx_t i = 0; i < columns.size(); i++) {
		writers[i]->SetVector(chunk.data[columns[i]], chunk.size());
	}
	for (auto &field : event_fields) {
		field.second.writer->SetVector(chunk.data[field.second.column], chunk.size());
	}
}

void QuackapiRowWriter::AddEventField(const string &name, idx_t column, const LogicalType &type) {
	EventField field {column, make_uniq<QuackapiColumnWriter>(type), IsCsvJsonCell(type)};
	if (!field.json) {
		field.writer->UsePlainText(type);
	}
	event_fields.emplace(name, std::move(field));
}

optional_ptr<const string> QuackapiRowWriter::EventText(const char *name, idx_t row) {
	auto field = event_fields.find(name);
	if (field == event_fields.end() || field->second.writer->IsNull(row)) {
		return nullptr;
	}
	scratch.clear();
	if (field->second.json) {
		field->second.writer->AppendJson(row, scratch);
	} else {
		auto &text = field->second.writer->Text(row);
		scratch.assign(text.GetData(), text.GetSize());
	}
	return scratch;
}

//! Appends `text` as one field per line, since a line break ends a field.
static void AppendEventLines(const char *field, const string &text, string &out) {
	idx_t start = 0;
	while (true) {
		const auto end = MinValue<idx_t>(text.find_first_of("\r\n", start), text.size());
		out += field;
		out.append(text, start, end - start);
		out += '\n';
		if (end == text.size()) {
			return;
		}
		start = end + (text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n' ? 2 : 1);
	}
}

void QuackapiRowWriter::AppendEvent(idx_t row, string &out) {
	if (auto comment = EventText("sse_comment", row)) {
		AppendEventLines(": ", *comment, out);
	}
	auto one_line = [&](const char *field, optional_ptr<const string> text) {
		if (!text) {
			return;
		}
		out += field;
		for (auto c : *text) {
			out += c == '\r' || c == '\n' || c == '\0' ? ' ' : c;
		}
		out += '\n';
	};
	one_line("event: ", EventText("sse_event", row));
	one_line("id: ", EventText(event_fields.count("sse_id") ? "sse_id" : "id", row));
	one_line("retry: ", EventText("sse_retry", row));
	if (event_fields.count("sse_data")) {
		if (auto data = EventText("sse_data", row)) {
			AppendEventLines("data: ", *data, out);
		}
	} else if (!writers.empty()) {
		out += "data: ";
		for (idx_t i = 0; i < writers.size(); i++) {
			out += json_prefixes[i];
			writers[i]->AppendJson(row, out);
		}
		out += "}\n";
	}
}

void QuackapiRowWriter::AppendCsvHeader(string &out) const {
	out += csv_header;
}

void QuackapiRowWriter::AppendRow(idx_t row, string &out) {
	if (format == QuackapiRowFormat::EVENT) {
		AppendEvent(row, out);
		return;
	}
	for (idx_t i = 0; i < writers.size(); i++) {
		auto &writer = *writers[i];
		if (format == QuackapiRowFormat::JSON_OBJECT) {
			out += json_prefixes[i];
			writer.AppendJson(row, out);
			continue;
		}
		if (format == QuackapiRowFormat::CSV && i > 0) {
			out += ',';
		}
		if (writer.IsNull(row)) {
			continue;
		}
		const bool nested = format == QuackapiRowFormat::CSV && !writer.plain_text;
		if (nested) {
			scratch.clear();
			writer.AppendJson(row, scratch);
			AppendCsvField(scratch.data(), scratch.size(), out);
			continue;
		}
		auto &value = writer.Text(row);
		if (format == QuackapiRowFormat::CSV) {
			AppendCsvField(value.GetData(), value.GetSize(), out);
		} else {
			out.append(value.GetData(), value.GetSize());
		}
	}
	if (format == QuackapiRowFormat::JSON_OBJECT) {
		out += '}';
	}
}

} // namespace duckdb
