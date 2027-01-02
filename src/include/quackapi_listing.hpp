#pragma once

#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"

#include <algorithm>
#include <type_traits>

namespace duckdb {

struct QuackapiColumn {
	const char *name;
	LogicalType type;
};

//! How a listing was called, for one whose work depends on more than its positional arguments.
struct QuackapiListingCall {
	vector<Value> arguments;
	named_argument_map_t named;
	//! The columns the query reads.
	vector<column_t> columns;

	bool Reads(column_t column) const {
		return std::find(columns.begin(), columns.end(), column) != columns.end();
	}
};

//! A table function that takes a snapshot when the scan starts and returns one row per entry,
//! such as quackapi_routes(). Entries stay in their own type until their chunk is written.
//! CALL is what the snapshot is given: the positional arguments, or a QuackapiListingCall.
template <class ENTRY, class CALL = vector<Value>>
class QuackapiListing {
public:
	//! The call's positional arguments are passed as given; a NULL argument stays NULL.
	using snapshot_t = vector<ENTRY> (*)(ClientContext &context, const CALL &call);
	//! One value per column.
	using row_t = vector<Value> (*)(const ENTRY &entry);
	//! Refuses wrong named arguments when the call is bound, where an error can point at it.
	using check_t = void (*)(const named_argument_map_t &named);

	static TableFunction Function(const char *name, vector<LogicalType> arguments, vector<QuackapiColumn> columns,
	                              snapshot_t snapshot, row_t row, check_t check = nullptr) {
		TableFunction function(name, std::move(arguments), Exec, Bind, Init);
		function.projection_pushdown = true;
		function.function_info = make_shared_ptr<Info>(std::move(columns), snapshot, row, check);
		return function;
	}

private:
	struct Info : public TableFunctionInfo {
		Info(vector<QuackapiColumn> columns_p, snapshot_t snapshot_p, row_t row_p, check_t check_p)
		    : columns(std::move(columns_p)), snapshot(snapshot_p), row(row_p), check(check_p) {
		}
		vector<QuackapiColumn> columns;
		snapshot_t snapshot;
		row_t row;
		check_t check;
	};

	struct BindData : public TableFunctionData {
		vector<Value> arguments;
		named_argument_map_t named;
		snapshot_t snapshot;
		row_t row;
	};

	struct State : public GlobalTableFunctionState {
		vector<ENTRY> entries;
		vector<column_t> columns;
		idx_t offset = 0;
	};

	static unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &input,
	                                     vector<LogicalType> &return_types, vector<Identifier> &names) {
		auto &info = input.info->Cast<Info>();
		if (info.check) {
			info.check(input.named_parameters);
		}
		for (auto &column : info.columns) {
			names.emplace_back(column.name);
			return_types.push_back(column.type);
		}
		auto bind_data = make_uniq<BindData>();
		bind_data->arguments = input.inputs;
		bind_data->named = input.named_parameters;
		bind_data->snapshot = info.snapshot;
		bind_data->row = info.row;
		return std::move(bind_data);
	}

	static unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
		auto &bind_data = input.bind_data->Cast<BindData>();
		auto state = make_uniq<State>();
		state->columns = input.column_ids;
		if constexpr (std::is_same<CALL, QuackapiListingCall>::value) {
			state->entries = bind_data.snapshot(context, {bind_data.arguments, bind_data.named, input.column_ids});
		} else {
			state->entries = bind_data.snapshot(context, bind_data.arguments);
		}
		return std::move(state);
	}

	static void Exec(ClientContext &, TableFunctionInput &input, DataChunk &output) {
		auto &state = input.global_state->Cast<State>();
		auto to_row = input.bind_data->Cast<BindData>().row;
		idx_t count = 0;
		while (state.offset < state.entries.size() && count < STANDARD_VECTOR_SIZE) {
			auto values = to_row(state.entries[state.offset++]);
			for (idx_t i = 0; i < state.columns.size(); i++) {
				// count(*) asks for a column that no listing has.
				if (state.columns[i] < values.size()) {
					output.SetValue(i, count, values[state.columns[i]]);
				}
			}
			count++;
		}
		output.SetChildCardinality(count);
	}
};

//! The entry of a listing that makes its rows itself.
using QuackapiRow = vector<Value>;
inline QuackapiRow QuackapiSameRow(const QuackapiRow &row) {
	return row;
}

} // namespace duckdb
