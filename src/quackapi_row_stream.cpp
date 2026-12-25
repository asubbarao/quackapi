#include "quackapi_row_stream.hpp"

#include "quackapi_util.hpp"

namespace duckdb {

QuackapiRowStream::QuackapiRowStream(shared_ptr<Connection> connection_p, const string &sql,
                                     identifier_map_t<BoundParameterData> &values)
    : connection(std::move(connection_p)), rows(connection->Submit(sql, values)), names(QuackapiNames(rows.GetNames())),
      control(names) {
}

vector<string> QuackapiRowStream::DataNames() const {
	vector<string> result;
	for (auto col : control.DataColumns()) {
		result.push_back(names[col]);
	}
	return result;
}

bool QuackapiRowStream::Next(string &out) {
	while (true) {
		auto chunk = rows.Fetch();
		if (rows.HasError()) {
			rows.GetErrorObject().Throw();
		}
		const bool first = !started;
		if (first) {
			started = true;
			Begin(out);
		}
		if (!chunk || chunk->size() == 0) {
			End(out);
			return false;
		}
		for (idx_t row = 0; first && control.Any() && row < chunk->size(); row++) {
			control.Read(*chunk, row);
		}
		if (check) {
			check(*chunk);
		}
		row_count += chunk->size();
		Write(*chunk, out);
		if (!out.empty()) {
			return true;
		}
	}
}

QuackapiTextStream::QuackapiTextStream(shared_ptr<Connection> connection, const string &sql,
                                       identifier_map_t<BoundParameterData> &values, QuackapiRowFormat format_p)
    : QuackapiRowStream(std::move(connection), sql, values), format(format_p),
      writer(format, names, rows.GetTypes(), Control().DataColumns()) {
}

const char *QuackapiTextStream::ContentType() const {
	return format == QuackapiRowFormat::CSV     ? "text/csv; charset=utf-8"
	       : format == QuackapiRowFormat::EVENT ? "text/event-stream"
	                                            : "application/x-ndjson";
}

void QuackapiTextStream::Begin(string &out) {
	if (format == QuackapiRowFormat::CSV) {
		writer.AppendCsvHeader(out);
		out += '\n';
	}
}

void QuackapiTextStream::Write(DataChunk &chunk, string &out) {
	writer.SetChunk(chunk);
	for (idx_t row = 0; row < chunk.size(); row++) {
		writer.AppendRow(row, out);
		out += '\n';
	}
}

QuackapiJsonStream::QuackapiJsonStream(shared_ptr<Connection> connection, const string &sql,
                                       identifier_map_t<BoundParameterData> &values)
    : QuackapiRowStream(std::move(connection), sql, values), mode(ResponseModeFor(DataNames())),
      writer(mode == ResponseMode::JSON ? QuackapiRowFormat::JSON_OBJECT : QuackapiRowFormat::TEXT, names,
             rows.GetTypes(), Control().DataColumns()) {
}

const char *QuackapiJsonStream::ContentType() const {
	return ResponseModeContentType(mode);
}

void QuackapiJsonStream::Begin(string &out) {
	if (mode == ResponseMode::JSON) {
		out += '[';
	}
}

void QuackapiJsonStream::Write(DataChunk &chunk, string &out) {
	writer.SetChunk(chunk);
	for (idx_t row = 0; row < chunk.size(); row++) {
		if (any && mode == ResponseMode::JSON) {
			out += ',';
		}
		any = true;
		writer.AppendRow(row, out);
	}
}

void QuackapiJsonStream::End(string &out) {
	if (mode == ResponseMode::JSON) {
		out += ']';
	}
}

QuackapiArrowStream::QuackapiArrowStream(shared_ptr<Connection> connection, const string &sql,
                                         identifier_map_t<BoundParameterData> &values)
    : QuackapiRowStream(std::move(connection), sql, values),
      writer(*RunsOn()->context, names, rows.GetTypes(), Control().DataColumns()) {
}

} // namespace duckdb
