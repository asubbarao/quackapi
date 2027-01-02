#include "quackapi_arrow.hpp"

#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_format.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/arrow/schema_metadata.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/multi_file/multi_file_states.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table/arrow/arrow_duck_schema.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include "quackapi_arrow_codecs.hpp"
#include "quackapi_body_format.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_state.hpp"
#include "quackapi_upload.hpp"

namespace duckdb {

namespace {

//! A record batch is sent when it reaches either of these.
constexpr idx_t ARROW_BATCH_ROWS = 122880;
constexpr idx_t ARROW_BATCH_BYTES = 1 << 20;

void CheckArrow(ArrowErrorCode code, const ArrowError &error, const char *operation) {
	if (code != NANOARROW_OK) {
		throw InvalidInputException("Arrow %s failed: %s", operation, error.message);
	}
}

//! nanoarrow's encoder has no dictionaries, which is how DuckDB hands over an ENUM.
LogicalType WireType(const LogicalType &type) {
	return TypeVisitor::VisitReplace(type, [](const LogicalType &child) {
		return child.id() == LogicalTypeId::ENUM ? LogicalType(LogicalType::VARCHAR) : child;
	});
}

void AppendBuffer(const ArrowBuffer &buffer, string &out) {
	out.append(reinterpret_cast<const char *>(buffer.data), NumericCast<size_t>(buffer.size_bytes));
}

} // namespace

bool QuackapiIsArrowMediaType(const string &media) {
	auto lower = StringUtil::Lower(media);
	return lower == QUACKAPI_ARROW_STREAM_TYPE || lower == "application/vnd.apache.arrow.file" ||
	       lower == "application/x-apache-arrow-stream" || lower == "application/arrow";
}

//===--------------------------------------------------------------------===//
// Answers
//===--------------------------------------------------------------------===//

QuackapiArrowWriter::QuackapiArrowWriter(ClientContext &context_p, const vector<string> &names,
                                         const vector<LogicalType> &all_types, const vector<idx_t> &columns_p)
    : context(context_p), properties(context.GetClientProperties()), columns(columns_p) {
	schema.Init();
	encoder.private_data = nullptr;
	ArrowBufferInit(&header);
	ArrowBufferInit(&body);
	if (columns.empty()) {
		throw InvalidInputException("An Arrow answer needs at least one column");
	}
	vector<string> column_names;
	for (auto column : columns) {
		column_names.push_back(names[column]);
		source_types.push_back(all_types[column]);
		types.push_back(WireType(all_types[column]));
	}
	extension_types = ArrowTypeExtensionData::GetExtensionTypes(context, types);
	ArrowConverter::ToArrowSchema(&schema, types, column_names, properties);
	if (ArrowIpcEncoderInit(&encoder) != NANOARROW_OK) {
		schema.release(&schema);
		throw InvalidInputException("Arrow encoder could not start");
	}
}

QuackapiArrowWriter::~QuackapiArrowWriter() {
	if (encoder.private_data) {
		ArrowIpcEncoderReset(&encoder);
	}
	ArrowBufferReset(&header);
	ArrowBufferReset(&body);
	if (schema.release) {
		schema.release(&schema);
	}
}

void QuackapiArrowWriter::WriteSchema(string &out) {
	if (schema_written) {
		return;
	}
	schema_written = true;
	ArrowError error;
	ArrowErrorInit(&error);
	CheckArrow(ArrowIpcEncoderEncodeSchema(&encoder, &schema, &error), error, "schema encoding");
	CheckArrow(ArrowBufferResize(&header, 0, 0), error, "schema encoding");
	CheckArrow(ArrowIpcEncoderFinalizeBuffer(&encoder, 1, &header), error, "schema encoding");
	AppendBuffer(header, out);
}

void QuackapiArrowWriter::WriteBatch(string &out) {
	if (!batch) {
		return;
	}
	struct Batch {
		~Batch() {
			ArrowArrayViewReset(&view);
			if (array.release) {
				array.release(&array);
			}
		}
		ArrowArray array;
		ArrowArrayView view;
	} rows;
	rows.array.Init();
	ArrowArrayViewInitFromType(&rows.view, NANOARROW_TYPE_UNINITIALIZED);
	rows.array = batch->Finalize();
	batch.reset();

	ArrowError error;
	ArrowErrorInit(&error);
	CheckArrow(ArrowArrayViewInitFromSchema(&rows.view, &schema, &error), error, "batch encoding");
	CheckArrow(ArrowArrayViewSetArray(&rows.view, &rows.array, &error), error, "batch encoding");
	CheckArrow(ArrowBufferResize(&body, 0, 0), error, "batch encoding");
	CheckArrow(ArrowIpcEncoderEncodeSimpleRecordBatch(&encoder, &rows.view, &body, &error), error, "batch encoding");
	CheckArrow(ArrowBufferResize(&header, 0, 0), error, "batch encoding");
	CheckArrow(ArrowIpcEncoderFinalizeBuffer(&encoder, 1, &header), error, "batch encoding");
	AppendBuffer(header, out);
	AppendBuffer(body, out);
}

void QuackapiArrowWriter::Append(DataChunk &chunk, string &out) {
	WriteSchema(out);
	const auto count = chunk.size();
	if (count == 0) {
		return;
	}
	DataChunk selected;
	selected.InitializeEmpty(source_types);
	selected.ReferenceColumns(chunk, columns);
	DataChunk converted;
	auto rows = &selected;
	if (types != source_types) {
		converted.Initialize(context, types, count);
		for (idx_t col = 0; col < types.size(); col++) {
			if (types[col] == source_types[col]) {
				converted.data[col].Reference(selected.data[col]);
			} else {
				VectorOperations::Cast(context, selected.data[col], converted.data[col], count);
			}
		}
		converted.SetChildCardinality(count);
		rows = &converted;
	}
	if (!batch) {
		batch = make_uniq<ArrowAppender>(types, count, properties, extension_types);
	}
	batch->Append(*rows, 0, count, count);
	if (batch->RowCount() >= ARROW_BATCH_ROWS || batch->ByteSize() >= ARROW_BATCH_BYTES) {
		WriteBatch(out);
	}
}

void QuackapiArrowWriter::Finish(string &out) {
	WriteSchema(out);
	WriteBatch(out);
	static constexpr char END_OF_STREAM[] = {'\xff', '\xff', '\xff', '\xff', 0, 0, 0, 0};
	out.append(END_OF_STREAM, sizeof(END_OF_STREAM));
}

//===--------------------------------------------------------------------===//
// Request bodies
//===--------------------------------------------------------------------===//

namespace {

//! A client can label bytes with any extension type, and DuckDB takes the bytes of some of them (BIT, BIGNUM, JSON,
//! TIMETZ, VARIANT) as they are. Only those that every value fits, or that DuckDB checks, keep their label; the others
//! arrive as their storage type, and a declared column or a cast in the handler converts them with DuckDB's checks.
bool KeepsExtension(const ArrowSchema &schema) {
	ArrowSchemaMetadata metadata(schema.metadata);
	auto name = metadata.GetOption(ArrowSchemaMetadata::ARROW_EXTENSION_NAME);
	if (name == "arrow.uuid" || name == "arrow.bool8" || name == "geoarrow.wkb") {
		return true;
	}
	if (name != ArrowExtensionMetadata::ARROW_EXTENSION_NON_CANONICAL) {
		return false;
	}
	auto type_name = metadata.GetExtensionInfo(schema.format).GetTypeName();
	return type_name == "hugeint" || type_name == "uhugeint";
}

void DropUncheckedExtensions(ArrowSchema &schema) {
	if (schema.metadata && !KeepsExtension(schema) && ArrowSchemaSetMetadata(&schema, nullptr) != NANOARROW_OK) {
		throw InvalidInputException("could not read the Arrow schema");
	}
	for (int64_t child = 0; child < schema.n_children; child++) {
		DropUncheckedExtensions(*schema.children[child]);
	}
	if (schema.dictionary) {
		DropUncheckedExtensions(*schema.dictionary);
	}
}

//! The value of 24:00:00, or 0 when the column does not hold times.
int64_t LargestTime(const ArrowSchema &schema) {
	const string format = schema.format;
	const int64_t day = 24 * 60 * 60;
	return format == "tts"   ? day
	       : format == "ttm" ? day * 1000
	       : format == "ttu" ? day * 1000000
	       : format == "ttn" ? day * 1000000000
	                         : 0;
}

//! What a value may not go beyond, on either side of zero, for the types whose storage holds more than they allow.
struct ValueRange {
	explicit ValueRange(const ArrowSchema &schema) {
		largest = LargestTime(schema);
		if (largest != 0) {
			reason = "a time outside of a day";
			return;
		}
		ArrowSchemaView view;
		ArrowError error;
		ArrowErrorInit(&error);
		CheckArrow(ArrowSchemaViewInit(&view, &schema, &error), error, "check");
		if (view.type != NANOARROW_TYPE_DECIMAL32 && view.type != NANOARROW_TYPE_DECIMAL64 &&
		    view.type != NANOARROW_TYPE_DECIMAL128) {
			return;
		}
		if (view.decimal_precision < 1 || view.decimal_precision > Decimal::MAX_WIDTH_DECIMAL) {
			throw InvalidInputException("a decimal may have 1 to 38 digits");
		}
		largest = Hugeint::POWERS_OF_TEN[view.decimal_precision] - hugeint_t(1);
		smallest = -largest;
		reason = "a decimal with more digits than its type";
	}

	static hugeint_t Read(const ArrowArrayView &view, int64_t row) {
		if (view.storage_type == NANOARROW_TYPE_DECIMAL128) {
			hugeint_t value;
			memcpy(&value, view.buffer_views[1].data.as_uint8 + (view.offset + row) * int64_t(sizeof(value)),
			       sizeof(value));
			return value;
		}
		if (view.storage_type == NANOARROW_TYPE_DECIMAL64) {
			return view.buffer_views[1].data.as_int64[view.offset + row];
		}
		if (view.storage_type == NANOARROW_TYPE_DECIMAL32) {
			return view.buffer_views[1].data.as_int32[view.offset + row];
		}
		return ArrowArrayViewGetIntUnsafe(&view, row);
	}

	hugeint_t smallest = 0;
	hugeint_t largest = 0;
	const char *reason = nullptr;
};

//! nanoarrow checks the structure and that text is UTF-8, but not the range of times and decimals, which DuckDB takes
//! on trust: a time outside a day, once stored, breaks every later query that prints it, and a decimal that is too
//! large turns into another number.
void CheckRanges(const ArrowArrayView &view, const ArrowSchema &schema, const string &column) {
	// With a dictionary the values here are indexes into it.
	if (!schema.dictionary) {
		const ValueRange range(schema);
		for (int64_t row = 0; range.reason && row < view.length; row++) {
			if (ArrowArrayViewIsNull(&view, row)) {
				continue;
			}
			auto value = ValueRange::Read(view, row);
			if (value < range.smallest || value > range.largest) {
				throw InvalidInputException("column \"%s\" holds %s", column, range.reason);
			}
		}
	}
	for (int64_t child = 0; child < view.n_children; child++) {
		CheckRanges(*view.children[child], *schema.children[child], column);
	}
	if (view.dictionary && schema.dictionary) {
		CheckRanges(*view.dictionary, *schema.dictionary, column);
	}
}

//! Every field costs a vector of at least 2,048 values, however few bytes describe it.
constexpr idx_t MAX_BODY_FIELDS = 4096;

//! DuckDB converts most of Arrow's encodings, but fails an internal check on a few nested ones, and then refuses every
//! later query of every client until a restart. Those are refused here. What pandas, Polars and DuckDB write passes.
struct SchemaCheck {
	void Column(const ArrowSchema &schema, const string &column_p) {
		column = column_p;
		Field(schema, true, 1);
	}

private:
	void Refuse(const char *what) const {
		throw InvalidInputException("column \"%s\" holds %s, which quackapi_body() can't read", column, what);
	}

	static bool IsRunEndEncoded(const ArrowSchema &schema) {
		return StringUtil::Equals(schema.format, "+r");
	}

	void Encoded(const ArrowSchema &values, bool encoding_allowed) {
		if (!encoding_allowed) {
			Refuse("encoded values inside a list");
		}
		if (values.dictionary || values.n_children > 0 || values.format[0] == '+') {
			Refuse("encoded values that are not simple ones");
		}
	}

	//! `encoding_allowed`: only structs are around it. `array_values`: how many values of it one row has.
	void Field(const ArrowSchema &schema, bool encoding_allowed, idx_t array_values) {
		if (++fields > MAX_BODY_FIELDS) {
			throw InvalidInputException("the data has more than %llu columns and nested fields", MAX_BODY_FIELDS);
		}
		if (schema.dictionary) {
			Encoded(*schema.dictionary, encoding_allowed);
			return;
		}
		if (IsRunEndEncoded(schema)) {
			Encoded(*schema.children[1], encoding_allowed);
			return;
		}
		if (StringUtil::StartsWith(schema.format, "+w:")) {
			array_values *= MaxValue<idx_t>(std::strtoull(schema.format + 3, nullptr, 10), 1);
			if (array_values > ArrayType::MAX_ARRAY_SIZE) {
				Refuse("an array that is too long");
			}
		}
		for (int64_t child = 0; child < schema.n_children; child++) {
			Field(*schema.children[child], encoding_allowed && StringUtil::Equals(schema.format, "+s"), array_values);
		}
	}

	string column;
	idx_t fields = 0;
};

//! Values that take no bytes, such as those of a column of NULLs: a short body can hold any number of them. Each counts
//! as one byte.
void CountEmptyValues(const ArrowArrayView &view, idx_t &left) {
	int64_t bytes = 0;
	for (idx_t i = 0; i < NANOARROW_MAX_FIXED_BUFFERS; i++) {
		bytes += view.buffer_views[i].size_bytes;
	}
	bool has_values = view.storage_type != NANOARROW_TYPE_RUN_END_ENCODED;
	if (!has_values && view.length > 0 && view.children[0]->length == 0) {
		throw InvalidInputException("the data has rows without a run");
	}
	if (has_values) {
		has_values = bytes > 0;
		for (int64_t child = 0; child < view.n_children; child++) {
			has_values = has_values || view.children[child]->length > 0;
		}
	}
	if (!has_values && view.length > 0) {
		if (NumericCast<idx_t>(view.length) > left) {
			throw InvalidInputException("the data has too many rows for its size");
		}
		left -= NumericCast<idx_t>(view.length);
	}
	for (int64_t child = 0; child < view.n_children; child++) {
		CountEmptyValues(*view.children[child], left);
	}
	if (view.dictionary) {
		CountEmptyValues(*view.dictionary, left);
	}
}

//! Checks skip the rows that the validity bitmap calls NULL, but DuckDB only reads the bitmap when null_count isn't 0.
//! A client that sends 0 with a bitmap that has NULLs would get unchecked values and dictionary indexes read. -1 means
//! that the bitmap has to be counted.
void TrustOnlyBitmaps(const ArrowArrayView &view, ArrowArray &array) {
	if (view.layout.buffer_type[0] == NANOARROW_BUFFER_TYPE_VALIDITY && array.n_buffers > 0 && array.buffers[0]) {
		array.null_count = -1;
	}
	for (int64_t child = 0; child < view.n_children; child++) {
		TrustOnlyBitmaps(*view.children[child], *array.children[child]);
	}
	if (view.dictionary && array.dictionary) {
		TrustOnlyBitmaps(*view.dictionary, *array.dictionary);
	}
}

struct StreamHolder {
	StreamHolder() {
		stream.release = nullptr;
	}
	~StreamHolder() {
		if (stream.release) {
			stream.release(&stream);
		}
	}
	string Error() {
		auto message = stream.get_last_error(&stream);
		return message && *message ? message : "the data ends early or is not Arrow IPC";
	}
	ArrowArrayStream stream;
};

} // namespace

QuackapiArrowBody::QuackapiArrowBody(const string &body, idx_t max_bytes) {
	schema.Init();
	const char *data = body.data();
	auto size = body.size();
	// An IPC file is a stream between two magic strings, with an index behind it.
	static const string FILE_MAGIC("ARROW1\0\0", 8);
	if (StringUtil::StartsWith(body, FILE_MAGIC)) {
		data += FILE_MAGIC.size();
		size -= FILE_MAGIC.size();
	}
	QuackapiArrowDecodeBudget budget(max_bytes);

	// Borrowed: the reader copies out of it.
	ArrowBuffer input;
	ArrowBufferInit(&input);
	input.data = data_ptr_cast(const_cast<char *>(data));
	input.size_bytes = NumericCast<int64_t>(size);
	input.capacity_bytes = input.size_bytes;
	input.allocator = ArrowBufferDeallocator([](ArrowBufferAllocator *, uint8_t *, int64_t) {}, nullptr);
	ArrowIpcInputStream source;
	if (ArrowIpcInputStreamInitBuffer(&source, &input) != NANOARROW_OK) {
		throw InvalidInputException("could not read the Arrow data");
	}
	StreamHolder reader;
	ArrowIpcArrayStreamReaderOptions options;
	options.field_index = -1;
	options.validation_level = NANOARROW_VALIDATION_LEVEL_FULL;
	options.use_shared_buffers = ArrowSharedBufferIsThreadSafe();
	if (ArrowIpcArrayStreamReaderInit(&reader.stream, &source, &options) != NANOARROW_OK) {
		source.release(&source);
		throw InvalidInputException("could not read the Arrow data");
	}
	try {
		if (reader.stream.get_schema(&reader.stream, &schema) != 0) {
			throw InvalidInputException("%s", reader.Error());
		}
		if (schema.n_children == 0) {
			throw InvalidInputException("the data has no columns");
		}
		DropUncheckedExtensions(schema);
		SchemaCheck check;
		for (int64_t column = 0; column < schema.n_children; column++) {
			auto name = schema.children[column]->name;
			check.Column(*schema.children[column], name ? name : "");
		}
		idx_t empty_values = max_bytes;
		while (true) {
			auto batch = make_shared_ptr<ArrowArrayWrapper>();
			if (reader.stream.get_next(&reader.stream, &batch->arrow_array) != 0) {
				throw InvalidInputException("%s", reader.Error());
			}
			if (!batch->arrow_array.release) {
				break;
			}
			struct View {
				View() {
					ArrowArrayViewInitFromType(&view, NANOARROW_TYPE_UNINITIALIZED);
				}
				~View() {
					ArrowArrayViewReset(&view);
				}
				ArrowArrayView view;
			} rows;
			ArrowError error;
			ArrowErrorInit(&error);
			CheckArrow(ArrowArrayViewInitFromSchema(&rows.view, &schema, &error), error, "check");
			CheckArrow(ArrowArrayViewSetArray(&rows.view, &batch->arrow_array, &error), error, "check");
			for (int64_t column = 0; column < rows.view.n_children; column++) {
				auto name = schema.children[column]->name;
				CheckRanges(*rows.view.children[column], *schema.children[column], name ? name : "");
			}
			CountEmptyValues(rows.view, empty_values);
			TrustOnlyBitmaps(rows.view, batch->arrow_array);
			batches.push_back(std::move(batch));
		}
	} catch (...) {
		if (schema.release) {
			schema.release(&schema);
		}
		throw;
	}
}

QuackapiArrowBody::~QuackapiArrowBody() {
	if (schema.release) {
		schema.release(&schema);
	}
}

bool QuackapiArrowBody::HasColumn(const string &name) const {
	for (int64_t column = 0; column < schema.n_children; column++) {
		auto column_name = schema.children[column]->name;
		if (column_name && StringUtil::CIEquals(column_name, name)) {
			return true;
		}
	}
	return false;
}

vector<QuackapiBodyColumn> QuackapiParseBodyColumns(const string &text) {
	// DuckDB's own parser reads it, so every type it knows works.
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery("CREATE TABLE body (" + text + ")");
	if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::CREATE_STATEMENT) {
		throw ParserException("expected (<name> <type>, ...)");
	}
	auto &create = *parser.statements[0]->Cast<CreateStatement>().info;
	if (create.type != CatalogType::TABLE_ENTRY) {
		throw ParserException("expected (<name> <type>, ...)");
	}
	auto &info = create.Cast<CreateTableInfo>();
	if (info.query || !info.constraints.empty()) {
		throw ParserException("a column takes a name and a type only");
	}
	vector<QuackapiBodyColumn> columns;
	for (auto &column : info.columns.Logical()) {
		if (column.Generated() || column.HasDefaultValue()) {
			throw ParserException("a column takes a name and a type only");
		}
		columns.push_back({column.Name().GetIdentifierName(), column.Type().ToString()});
	}
	return columns;
}

namespace {

//! Hands the decoded batches to DuckDB's own Arrow scan, from the start for every scan.
struct BodyScanFactory : public ArrowScanFactory {
	explicit BodyScanFactory(shared_ptr<QuackapiArrowBody> body_p) : body(std::move(body_p)) {
	}

	void GetSchema(ArrowSchema &out) override {
		if (ArrowSchemaDeepCopy(&body->Schema(), &out) != NANOARROW_OK) {
			throw InvalidInputException("could not copy the Arrow schema");
		}
	}

	struct Stream : public ArrowArrayStreamWrapper {
		explicit Stream(shared_ptr<QuackapiArrowBody> body_p) : body(std::move(body_p)) {
		}
		shared_ptr<ArrowArrayWrapper> GetNextChunk() override {
			if (next < body->Batches().size()) {
				// The scan may move buffers out of the array it gets.
				return ArrowFormat::ShareArray(body->Batches()[next++]);
			}
			auto end = make_shared_ptr<ArrowArrayWrapper>();
			end->arrow_array.release = nullptr;
			return end;
		}
		shared_ptr<QuackapiArrowBody> body;
		idx_t next = 0;
	};

	unique_ptr<ArrowArrayStreamWrapper> ProduceStream(ArrowStreamParameters &) override {
		return make_uniq<Stream>(body);
	}

	shared_ptr<QuackapiArrowBody> body;
};

//! SELECT CAST(<column> AS <type>) AS <name>, ... FROM <source>, which is given as SQL or as `ref`. Without one, NULLs
//! and no rows.
unique_ptr<TableRef> BodyColumns(const vector<QuackapiBodyColumn> &columns, const string &source,
                                 unique_ptr<TableRef> ref = nullptr) {
	string sql = "SELECT ";
	for (idx_t i = 0; i < columns.size(); i++) {
		auto name = QuackapiQuoteIdentifier(columns[i].name);
		sql += (i ? ", CAST(" : "CAST(") + (source.empty() ? string("NULL") : name) + " AS " + columns[i].type +
		       ") AS " + name;
	}
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(sql + (source.empty() ? string(" LIMIT 0") : " FROM " + source));
	auto select = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0]));
	if (ref) {
		select->node->Cast<SelectNode>().from_table = std::move(ref);
	}
	return make_uniq<SubqueryRef>(std::move(select));
}

unique_ptr<TableRef> BodyBindReplace(ClientContext &context, TableFunctionBindInput &) {
	auto state = context.registered_state->Get<QuackapiBodyState>(QuackapiBodyState::KEY);
	if (!state) {
		throw BinderException("quackapi_body() works only in the SQL of a route with BODY ARROW, CSV, NDJSON or "
		                      "PARQUET");
	}
	if (state->file) {
		return BodyColumns(state->columns, state->file->SourceSql(state->columns));
	}
	if (!state->body) {
		if (state->columns.empty()) {
			throw BinderException(
			    "the columns of quackapi_body() are known only while a request is answered; name them "
			    "with BODY ARROW (<name> <type>, ...)");
		}
		return BodyColumns(state->columns, string());
	}
	auto scan = make_uniq<TableFunctionRef>();
	scan->function = make_uniq<FunctionExpression>("arrow_scan_dumb", vector<unique_ptr<ParsedExpression>>());
	scan->bind_info = make_shared_ptr<BodyScanFactory>(state->body);
	if (state->columns.empty()) {
		return std::move(scan);
	}
	return BodyColumns(state->columns, "source", std::move(scan));
}

unique_ptr<FunctionData> BodyBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &,
                                  vector<Identifier> &) {
	throw InternalException("quackapi_body() is replaced when it is bound");
}

void BodyExec(ClientContext &, TableFunctionInput &, DataChunk &) {
}

} // namespace

bool QuackapiScansRequestBody(const FunctionData &data) {
	auto scan = dynamic_cast<const ArrowScanFunctionData *>(&data);
	if (scan) {
		return dynamic_cast<const BodyScanFactory *>(scan->factory.get());
	}
	// The files of a request stay the same as long as it runs.
	auto files = dynamic_cast<const MultiFileBindData *>(&data);
	return files && files->file_list && QuackapiIsUploadPath(files->file_list->GetFirstFile().path) &&
	       files->file_list->GetExpandResult() == FileExpandResult::SINGLE_FILE;
}

void QuackapiSetRequestBody(Connection &connection, const QuackapiRoute &route, shared_ptr<QuackapiArrowBody> body,
                            shared_ptr<QuackapiFileBody> file) {
	auto state = connection.context->registered_state->GetOrCreate<QuackapiBodyState>(QuackapiBodyState::KEY);
	state->columns =
	    route.body_columns.empty() ? vector<QuackapiBodyColumn>() : QuackapiParseBodyColumns(route.body_columns);
	state->body = std::move(body);
	state->file = std::move(file);
}

QuackapiPlannedBody::QuackapiPlannedBody(ClientContext &context_p, const string &columns)
    : context(context_p), previous(context.registered_state->Get<QuackapiBodyState>(QuackapiBodyState::KEY)) {
	auto state = make_shared_ptr<QuackapiBodyState>();
	state->columns = columns.empty() ? vector<QuackapiBodyColumn>() : QuackapiParseBodyColumns(columns);
	context.registered_state->Remove(QuackapiBodyState::KEY);
	context.registered_state->Insert(QuackapiBodyState::KEY, std::move(state));
}

QuackapiPlannedBody::~QuackapiPlannedBody() {
	context.registered_state->Remove(QuackapiBodyState::KEY);
	if (previous) {
		context.registered_state->Insert(QuackapiBodyState::KEY, std::move(previous));
	}
}

void QuackapiCopyRequestBody(Connection &from, Connection &to) {
	auto source = from.context->registered_state->Get<QuackapiBodyState>(QuackapiBodyState::KEY);
	auto target = to.context->registered_state->GetOrCreate<QuackapiBodyState>(QuackapiBodyState::KEY);
	target->columns = source->columns;
	target->body = source->body;
	target->file = source->file;
}

vector<QuackapiBodyColumn> QuackapiGetBodyColumns(Connection &connection) {
	auto state = connection.context->registered_state->Get<QuackapiBodyState>(QuackapiBodyState::KEY);
	return state ? state->columns : vector<QuackapiBodyColumn>();
}

void RegisterQuackapiBodyFunction(ExtensionLoader &loader) {
	TableFunction function("quackapi_body", {}, BodyExec, BodyBind);
	function.bind_replace = BodyBindReplace;
	QuackapiRegister(loader, function);
}

} // namespace duckdb
