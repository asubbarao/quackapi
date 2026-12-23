#pragma once

#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result_stream.hpp"

#include "quackapi_answer.hpp"
#include "quackapi_row_writer.hpp"

namespace duckdb {

//! The answer of a WITH (stream := true) route: text made as DuckDB produces the rows, so that a large one needs
//! neither memory for all of it nor a limit.
class QuackapiRowStream {
public:
	//! Submits the handler. Throws when it cannot be planned.
	QuackapiRowStream(shared_ptr<Connection> connection, const string &sql,
	                  identifier_map_t<BoundParameterData> &values, QuackapiRowFormat format);

	//! Appends the text of the next rows. False at the end. Throws when the query fails.
	bool Next(string &out);

	Connection &GetConnection() {
		return *connection;
	}
	//! What the first rows said about status and headers; later rows come too late to change them.
	const QuackapiControlColumns &Control() const {
		return control;
	}
	const vector<string> &Names() const {
		return names;
	}
	idx_t RowCount() const {
		return row_count;
	}

private:
	shared_ptr<Connection> connection;
	QueryResultStream<> rows;
	vector<string> names;
	QuackapiControlColumns control;
	QuackapiRowWriter writer;
	QuackapiRowFormat format;
	bool started = false;
	idx_t row_count = 0;
};

} // namespace duckdb
