#pragma once

#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {

struct QuackapiColumn {
	const char *name;
	LogicalType type;
};

//! A table function that takes a snapshot when the scan starts and returns one row per entry,
//! such as quackapi_routes(). Entries stay in their own type until their chunk is written.
template <class ENTRY>
class QuackapiListing {
public:
	//! The call's positional arguments are passed as given; a NULL argument stays NULL.
	using snapshot_t = vector<ENTRY> (*)(ClientContext &context, const vector<Value> &arguments);
	//! One value per column.
	using row_t = vector<Value> (*)(const ENTRY &entry);

	static TableFunction Function(const char *name, vector<LogicalType> arguments, vector<QuackapiColumn> columns,
	                              snapshot_t snapshot, row_t row) {
		TableFunction function(name, std::move(arguments), Exec, Bind, Init);
		function.function_info = make_shared_ptr<Info>(std::move(columns), snapshot, row);
		return function;
	}

private:
	struct Info : public TableFunctionInfo {
		Info(vector<QuackapiColumn> columns_p, snapshot_t snapshot_p, row_t row_p)
		    : columns(std::move(columns_p)), snapshot(snapshot_p), row(row_p) {
		}
		vector<QuackapiColumn> columns;
		snapshot_t snapshot;
		row_t row;
	};

	struct BindData : public TableFunctionData {
		vector<Value> arguments;
		snapshot_t snapshot;
		row_t row;
	};

	struct State : public GlobalTableFunctionState {
		vector<ENTRY> entries;
		idx_t offset = 0;
	};

	static unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &input,
	                                     vector<LogicalType> &return_types, vector<Identifier> &names) {
		auto &info = input.info->Cast<Info>();
		for (auto &column : info.columns) {
			names.emplace_back(column.name);
			return_types.push_back(column.type);
		}
		auto bind_data = make_uniq<BindData>();
		bind_data->arguments = input.inputs;
		bind_data->snapshot = info.snapshot;
		bind_data->row = info.row;
		return std::move(bind_data);
	}

	static unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
		auto &bind_data = input.bind_data->Cast<BindData>();
		auto state = make_uniq<State>();
		state->entries = bind_data.snapshot(context, bind_data.arguments);
		return std::move(state);
	}

	static void Exec(ClientContext &, TableFunctionInput &input, DataChunk &output) {
		auto &state = input.global_state->Cast<State>();
		auto to_row = input.bind_data->Cast<BindData>().row;
		idx_t count = 0;
		while (state.offset < state.entries.size() && count < STANDARD_VECTOR_SIZE) {
			auto values = to_row(state.entries[state.offset++]);
			for (idx_t column = 0; column < values.size(); column++) {
				output.SetValue(column, count, values[column]);
			}
			count++;
		}
		output.SetChildCardinality(count);
	}
};

} // namespace duckdb
