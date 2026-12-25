#pragma once

#include <functional>
#include <memory>
#include <thread>

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class ClientContext;
class DatabaseInstance;
class ExtensionLoader;

//===--------------------------------------------------------------------===//
// Definitions kept in the database file
//
// Everything CREATE ROUTE / AUTH / GROUP / STREAM / ... registers lives in memory.
// quackapi_save() copies it into the table _quackapi.definitions of the database file, and
// from then on each such statement updates the copy. quackapi_restore() registers the copy again.
//
// Both are explicit. A database file can come from someone else, and its definitions are SQL that
// would run on request, so LOAD never reads them and quackapi_serve reads them only when asked.
//===--------------------------------------------------------------------===//

//! One restored definition, and what stops it from working (empty: nothing).
struct QuackapiRestoredDefinition {
	string kind;
	string name;
	string problem;
};

//! Register every saved definition, or none and throw. Later statements update the copy, unless the
//! database is read-only. Returns no rows when nothing was saved.
vector<QuackapiRestoredDefinition> QuackapiRestoreSaved(DatabaseInstance &db);

//! Runs one statement that changes definitions and returns its message. The change holds for every connection at once.
//! After BEGIN, ROLLBACK takes it back, and the copy in the file is only updated when the transaction ends.
string QuackapiApplyStatement(ClientContext &context, const std::function<string()> &apply);

//! Called after a registry changed: updates the copy if this session saved or restored it.
void QuackapiKeepSaved(ClientContext &context);

//! True when the database file has definitions that this session has not restored.
bool QuackapiHasUnusedSaved(DatabaseInstance &db);

//! While it exists, writes the usage of API keys to the file every few seconds when the definitions are saved there.
//! Requests only count in memory.
class QuackapiUsageSaver {
public:
	explicit QuackapiUsageSaver(DatabaseInstance &db);
	//! Writes what is left, if the database is still open.
	~QuackapiUsageSaver();

private:
	struct Shared;
	std::shared_ptr<Shared> shared;
	std::thread worker;
};

//! quackapi_save, quackapi_restore, quackapi_saved, quackapi_forget.
void RegisterQuackapiSavedFunctions(ExtensionLoader &loader);

} // namespace duckdb
