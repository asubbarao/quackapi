#include "quackapi_from_x.hpp"

#include <algorithm>
#include <iterator>

#include "quackapi_function_docs.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/query_result.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// sitting_duck bootstrap (INSTALL FROM community + LOAD; idempotent)
//===--------------------------------------------------------------------===//

void EnsureSittingDuck(Connection &con) {
	// LOAD is cheap and idempotent when already present.
	auto load = con.Query("LOAD sitting_duck");
	if (!load->HasError()) {
		return;
	}
	auto inst = con.Query("INSTALL sitting_duck FROM community");
	if (inst->HasError()) {
		throw InvalidInputException("quack_from_x: could not INSTALL sitting_duck FROM community: %s\n"
		                            "sitting_duck is a runtime dependency of quack_from_* extractors.",
		                            inst->GetError().c_str());
	}
	load = con.Query("LOAD sitting_duck");
	if (load->HasError()) {
		throw InvalidInputException("quack_from_x: could not LOAD sitting_duck: %s", load->GetError().c_str());
	}
}

//===--------------------------------------------------------------------===//
// Importers
//===--------------------------------------------------------------------===//

// Each file is one raw string literal. It reads the files that its __REPO__ stands for.
constexpr const char *FASTAPI_ROUTES =
#include "sql/quack_from_fastapi_routes.sql"
    ;
constexpr const char *FASTAPI_MODELS =
#include "sql/quack_from_fastapi_models.sql"
    ;
constexpr const char *RAILS_ROUTES =
#include "sql/quack_from_rails_routes.sql"
    ;
constexpr const char *RAILS_MODELS =
#include "sql/quack_from_rails_models.sql"
    ;
constexpr const char *EXPRESS_ROUTES =
#include "sql/quack_from_express_routes.sql"
    ;
constexpr const char *EXPRESS_MODELS =
#include "sql/quack_from_express_models.sql"
    ;
constexpr const char *GIN_ROUTES =
#include "sql/quack_from_gin_routes.sql"
    ;
constexpr const char *GIN_MODELS =
#include "sql/quack_from_gin_models.sql"
    ;

struct Importer {
	const char *framework;
	const char *routes_sql;
	const char *models_sql;
	//! The files to read below a bare directory. Empty where the SQL itself says which.
	const char *routes_files;
	const char *models_files;
};

const Importer IMPORTERS[] = {{"fastapi", FASTAPI_ROUTES, FASTAPI_MODELS, "/**/*.py", "/**/*.py"},
                              {"rails", RAILS_ROUTES, RAILS_MODELS, "/config/routes.rb", ""},
                              {"express", EXPRESS_ROUTES, EXPRESS_MODELS, "", ""},
                              {"gin", GIN_ROUTES, GIN_MODELS, "/**/*.go", "/**/*.go"}};

//! What __REPO__ stands for: a glob or a source file as it was given, and the framework's own files of a directory.
string FilesToRead(string path, const string &files_of_directory) {
	while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) {
		path.pop_back();
	}
	const auto lower = StringUtil::Lower(path);
	bool as_given = path.find_first_of("*?") != string::npos;
	for (auto extension : {".py", ".rb", ".ts", ".js", ".go"}) {
		as_given = as_given || StringUtil::EndsWith(lower, extension);
	}
	return as_given ? path : path + files_of_directory;
}

//===--------------------------------------------------------------------===//
// quack_from_routes(framework, path) and quack_from_models(framework, path)
//===--------------------------------------------------------------------===//

struct FromXFunctionInfo : public TableFunctionInfo {
	explicit FromXFunctionInfo(bool is_routes_p) : is_routes(is_routes_p) {
	}
	const bool is_routes;
};

struct FromXBindData : public TableFunctionData {
	//! The call, for messages.
	string call;
	string sql;
};

struct FromXGlobalState : public GlobalTableFunctionState {
	explicit FromXGlobalState(DatabaseInstance &db) : con(db) {
	}
	Connection con;
	unique_ptr<QueryResult> result;
};

unique_ptr<FunctionData> FromXBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                   vector<Identifier> &names) {
	const bool is_routes = input.info->Cast<FromXFunctionInfo>().is_routes;
	const string kind = is_routes ? "routes" : "models";
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw InvalidInputException("quack_from_%s(framework, path): framework and path must not be NULL", kind);
	}
	const auto framework = StringUtil::Lower(input.inputs[0].GetValue<string>());
	const auto importer = std::find_if(std::begin(IMPORTERS), std::end(IMPORTERS),
	                                   [&](const Importer &entry) { return framework == entry.framework; });
	if (importer == std::end(IMPORTERS)) {
		throw InvalidInputException("quack_from_%s: unknown framework '%s' (expected fastapi, rails, express, or gin)",
		                            kind, framework);
	}
	const auto path = input.inputs[1].GetValue<string>();
	if (path.empty()) {
		throw InvalidInputException("quack_from_%s: path must be non-empty", kind);
	}
	if (is_routes) {
		return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR,  LogicalType::VARCHAR,
		                LogicalType::VARCHAR, LogicalType::UINTEGER, LogicalType::VARCHAR};
		names = {"method", "path", "handler_name", "file", "start_line", "evidence"};
	} else {
		return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
		                LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
		                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::UINTEGER};
		names = {"model_name",  "field_name",   "field_type", "is_required", "is_optional",
		         "has_default", "default_expr", "file",       "field_line"};
	}
	const auto files = FilesToRead(path, is_routes ? importer->routes_files : importer->models_files);
	auto data = make_uniq<FromXBindData>();
	data->call = "quack_from_" + framework + (is_routes ? "" : "_models") + "(" + path + ")";
	data->sql = StringUtil::Replace(is_routes ? importer->routes_sql : importer->models_sql, "__REPO__",
	                                StringUtil::Replace(files, "'", "''"));
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> FromXInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<FromXBindData>();
	auto state = make_uniq<FromXGlobalState>(*context.db);
	EnsureSittingDuck(state->con);
	state->result = state->con.Query(bind.sql);
	if (state->result->HasError()) {
		throw InvalidInputException("%s: extraction failed: %s", bind.call, state->result->GetError());
	}
	return std::move(state);
}

void FromXExec(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto chunk = input.global_state->Cast<FromXGlobalState>().result->Fetch();
	if (!chunk) {
		return;
	}
	for (idx_t row = 0; row < chunk->size(); row++) {
		for (idx_t col = 0; col < output.ColumnCount(); col++) {
			output.SetValue(col, row, chunk->GetValue(col, row));
		}
	}
	output.SetChildCardinality(chunk->size());
}

TableFunction MakeFromXFunction(const string &name, bool is_routes) {
	TableFunction function(Identifier(name), {LogicalType::VARCHAR, LogicalType::VARCHAR}, FromXExec, FromXBind,
	                       FromXInit);
	function.function_info = make_shared_ptr<FromXFunctionInfo>(is_routes);
	return function;
}

} // namespace

void RegisterQuackapiFromXFunctions(ExtensionLoader &loader) {
	QuackapiRegister(loader, MakeFromXFunction("quack_from_routes", true));
	QuackapiRegister(loader, MakeFromXFunction("quack_from_models", false));
}

} // namespace duckdb
