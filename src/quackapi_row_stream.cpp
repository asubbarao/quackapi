#include "quackapi_row_stream.hpp"

#include "quackapi_util.hpp"

namespace duckdb {

QuackapiRowStream::QuackapiRowStream(shared_ptr<Connection> connection_p, const string &sql,
                                     identifier_map_t<BoundParameterData> &values, QuackapiRowFormat format_p)
    : connection(std::move(connection_p)), rows(connection->Submit(sql, values)), names(QuackapiNames(rows.GetNames())),
      control(names), writer(format_p, names, rows.GetTypes(), control.DataColumns()), format(format_p) {
}

bool QuackapiRowStream::Next(string &out) {
	auto chunk = rows.Fetch();
	if (rows.HasError()) {
		rows.GetErrorObject().Throw();
	}
	const bool first = !started;
	if (first) {
		started = true;
		if (format == QuackapiRowFormat::CSV) {
			writer.AppendCsvHeader(out);
			out += '\n';
		}
	}
	if (!chunk || chunk->size() == 0) {
		return false;
	}
	writer.SetChunk(*chunk);
	for (idx_t row = 0; row < chunk->size(); row++) {
		writer.AppendRow(row, out);
		out += '\n';
		if (first && control.Any()) {
			control.Read(*chunk, row);
		}
	}
	row_count += chunk->size();
	return true;
}

} // namespace duckdb
