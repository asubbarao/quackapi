#pragma once

#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result_stream.hpp"

#include "quackapi_answer.hpp"
#include "quackapi_arrow.hpp"
#include "quackapi_row_writer.hpp"

#include <functional>

namespace duckdb {

//! An answer that is made and sent piece by piece. QuackapiHttpServer::SendInPieces is the one sender.
class QuackapiBodySource {
public:
	virtual ~QuackapiBodySource() = default;

	//! Appends the next piece. False when that was the last one, which may be empty. Throws when it cannot be made.
	virtual bool Next(string &out) = 0;
	virtual const char *ContentType() const = 0;
	//! For the access log.
	virtual idx_t RowCount() const = 0;
	//! The connection to interrupt when a piece takes too long, if there is one.
	virtual Connection *RunsOn() {
		return nullptr;
	}
};

//! For a table function whose rows come over time, when it is bound: a streamed answer with these rows then sends each
//! as soon as there is one, in every format. Does nothing outside a streamed answer.
void QuackapiSendRowsAtOnce(ClientContext &context);

//! Whether this connection runs a streamed answer, which has a limit for each piece and none for the whole.
bool QuackapiRunsRowStream(ClientContext &context);

struct QuackapiRowStreamState;

//! The answer of a WITH (stream := true) route, made as DuckDB produces the rows, so that a large one needs neither
//! memory for all of it nor a limit. A subclass per format turns the rows into bytes.
class QuackapiRowStream : public QuackapiBodySource {
public:
	//! Submits the handler. Throws when it cannot be planned. `at_once`: the client waits for each row, rather than for
	//! the whole answer.
	QuackapiRowStream(shared_ptr<Connection> connection, const string &sql,
	                  identifier_map_t<BoundParameterData> &values, bool at_once = false);
	//! Interrupts what is left of the query, because closing the result waits for the part that runs.
	~QuackapiRowStream() override;

	bool Next(string &out) override;
	idx_t RowCount() const override {
		return row_count;
	}
	Connection *RunsOn() override {
		return connection.get();
	}
	//! What the first rows said about status and headers; later rows come too late to change them.
	const QuackapiControlColumns &Control() const {
		return control;
	}
	const vector<string> &Names() const {
		return names;
	}
	const vector<LogicalType> &Types() const {
		return rows.GetTypes();
	}
	//! Looks at the rows before they are written, and throws when they may not be sent.
	void SetCheck(std::function<void(DataChunk &)> check_p) {
		check = std::move(check_p);
	}

protected:
	bool SendsRowsAtOnce() const;
	vector<string> DataNames() const;
	//! What goes before the first row.
	virtual void Begin(string &out) {
	}
	//! May keep the rows for a later piece.
	virtual void Write(DataChunk &chunk, string &out) = 0;
	//! What goes after the last row.
	virtual void End(string &out) {
	}

private:
	//! The next rows. At once, each as soon as there is one.
	unique_ptr<DataChunk> Fetch();

	shared_ptr<Connection> connection;
	shared_ptr<QuackapiRowStreamState> state;

protected:
	QueryResultStream<> rows;
	vector<string> names;

private:
	QuackapiControlColumns control;
	std::function<void(DataChunk &)> check;
	bool started = false;
	idx_t row_count = 0;
};

//! CSV, or JSON objects one per line.
class QuackapiTextStream : public QuackapiRowStream {
public:
	QuackapiTextStream(shared_ptr<Connection> connection, const string &sql,
	                   identifier_map_t<BoundParameterData> &values, QuackapiRowFormat format);
	const char *ContentType() const override;

protected:
	void Begin(string &out) override;
	void Write(DataChunk &chunk, string &out) override;

private:
	QuackapiRowFormat format;
	QuackapiRowWriter writer;
};

//! One JSON array of objects, or the page itself for a handler whose one column is named html or text.
class QuackapiJsonStream : public QuackapiRowStream {
public:
	QuackapiJsonStream(shared_ptr<Connection> connection, const string &sql,
	                   identifier_map_t<BoundParameterData> &values);
	const char *ContentType() const override;

protected:
	void Begin(string &out) override;
	void Write(DataChunk &chunk, string &out) override;
	void End(string &out) override;

private:
	ResponseMode mode;
	QuackapiRowWriter writer;
	bool any = false;
};

//! An Arrow IPC stream, one record batch per piece.
class QuackapiArrowStream : public QuackapiRowStream {
public:
	QuackapiArrowStream(shared_ptr<Connection> connection, const string &sql,
	                    identifier_map_t<BoundParameterData> &values);
	const char *ContentType() const override {
		return QUACKAPI_ARROW_STREAM_TYPE;
	}

protected:
	void Write(DataChunk &chunk, string &out) override {
		writer.Append(chunk, out);
		if (SendsRowsAtOnce()) {
			writer.WriteBatch(out);
		}
	}
	void End(string &out) override {
		writer.Finish(out);
	}

private:
	QuackapiArrowWriter writer;
};

} // namespace duckdb
