#pragma once

#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/arrow/arrow_appender.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"

#include "nanoarrow/nanoarrow_ipc.h"

namespace duckdb {

class Connection;
class ExtensionLoader;
class QuackapiFileBody;
struct QuackapiRoute;

constexpr const char *QUACKAPI_ARROW_STREAM_TYPE = "application/vnd.apache.arrow.stream";

//! True for the media types of an Arrow IPC stream or file. `media` has no parameters.
bool QuackapiIsArrowMediaType(const string &media);

//! Writes rows as an Arrow IPC stream. Rows collect into record batches of about 1 MiB, whatever size the chunks have,
//! because clients read a few large batches much faster than many small ones.
class QuackapiArrowWriter {
public:
	//! `columns` are the positions, in every chunk, of the columns to write.
	QuackapiArrowWriter(ClientContext &context, const vector<string> &names, const vector<LogicalType> &types,
	                    const vector<idx_t> &columns);
	~QuackapiArrowWriter();
	QuackapiArrowWriter(const QuackapiArrowWriter &) = delete;
	QuackapiArrowWriter &operator=(const QuackapiArrowWriter &) = delete;

	//! Takes the rows of one chunk and appends every message that is ready.
	void Append(DataChunk &chunk, string &out);
	//! Appends the rows that wait for a batch to fill up.
	void WriteBatch(string &out);
	//! Appends the remaining rows and the end-of-stream marker.
	void Finish(string &out);

private:
	void WriteSchema(string &out);

	ClientContext &context;
	ClientProperties properties;
	vector<idx_t> columns;
	//! The columns as DuckDB has them, and as they are sent: ENUMs travel as text.
	vector<LogicalType> source_types;
	vector<LogicalType> types;
	unordered_map<idx_t, const shared_ptr<ArrowTypeExtensionData>> extension_types;
	ArrowSchemaWrapper schema;
	ArrowIpcEncoder encoder;
	ArrowBuffer header;
	ArrowBuffer body;
	unique_ptr<ArrowAppender> batch;
	bool schema_written = false;
};

//! A request body in Arrow IPC format, decoded and checked before the handler starts.
class QuackapiArrowBody {
public:
	//! Reads an IPC stream or file. Throws InvalidInputException when it is not valid, or when it holds more than
	//! `max_bytes` after decompression.
	QuackapiArrowBody(const string &body, idx_t max_bytes);
	QuackapiArrowBody(const QuackapiArrowBody &) = delete;
	QuackapiArrowBody &operator=(const QuackapiArrowBody &) = delete;

	const ArrowSchema &Schema() const {
		return schema.arrow_schema;
	}
	const vector<shared_ptr<ArrowArrayWrapper>> &Batches() const {
		return batches;
	}
	bool HasColumn(const string &name) const;

private:
	ArrowSchemaWrapper schema;
	vector<shared_ptr<ArrowArrayWrapper>> batches;
};

//! A column of BODY ARROW|CSV|NDJSON|PARQUET (<name> <type>, ...). The type is SQL text, so it can name a user-defined
//! type.
struct QuackapiBodyColumn {
	string name;
	string type;
};

//! Reads the text between the parentheses. Throws ParserException.
vector<QuackapiBodyColumn> QuackapiParseBodyColumns(const string &text);

//! What quackapi_body() returns on this connection.
struct QuackapiBodyState : public ClientContextState {
	static constexpr const char *KEY = "quackapi.request_body";
	//! Empty: the columns the client sent.
	vector<QuackapiBodyColumn> columns;
	//! One of the two while a request is being answered.
	shared_ptr<QuackapiArrowBody> body;
	shared_ptr<QuackapiFileBody> file;
};

//! Makes quackapi_body() work on this connection. No `body` stands for one without rows, to plan the handler with.
void QuackapiSetRequestBody(Connection &connection, const QuackapiRoute &route, shared_ptr<QuackapiArrowBody> body,
                            shared_ptr<QuackapiFileBody> file = nullptr);
//! Lets a BODY ARROW handler be planned outside of a request while it is alive: quackapi_body() has the declared
//! `columns` and no rows.
class QuackapiPlannedBody {
public:
	QuackapiPlannedBody(ClientContext &context, const string &columns);
	~QuackapiPlannedBody();
	QuackapiPlannedBody(const QuackapiPlannedBody &) = delete;
	QuackapiPlannedBody &operator=(const QuackapiPlannedBody &) = delete;

private:
	ClientContext &context;
	shared_ptr<QuackapiBodyState> previous;
};
//! Makes quackapi_body() return the same on `to` as on `from`.
void QuackapiCopyRequestBody(Connection &from, Connection &to);
//! The columns quackapi_body() was declared with; empty without a declaration.
vector<QuackapiBodyColumn> QuackapiGetBodyColumns(Connection &connection);
//! True for the scan that quackapi_body() turns into. It gives the same rows however often it runs.
bool QuackapiScansRequestBody(const FunctionData &data);

//! quackapi_body(): the rows of the request body, inside a route with BODY ARROW, CSV, NDJSON or PARQUET.
void RegisterQuackapiBodyFunction(ExtensionLoader &loader);

} // namespace duckdb
