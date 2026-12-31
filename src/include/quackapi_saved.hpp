#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <typeindex>

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

#include "quackapi_staging.hpp"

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

//! Takes the lock of QuackapiState::StatementMutex, which can take as long as a file takes to load. Stops waiting when
//! the query is interrupted.
std::unique_lock<std::recursive_mutex> QuackapiLockStatements(ClientContext &context);

//! Throws when another connection has changed definitions in a transaction that is still open.
void QuackapiCheckNoOpenChange(DatabaseInstance &db);

//! A definition as text, to compare two sets of them. Holds secrets.
struct QuackapiDescribedDefinition {
	QuackapiDefinitionKey key;
	string kind;
	string name;
	string text;
};
//! All definitions except API keys, as this thread sees them, in their order.
vector<QuackapiDescribedDefinition> QuackapiDescribeDefinitions(DatabaseInstance &db);

//! Takes definitions out of the copy that this thread is changing, and what is in their place when they are back.
class QuackapiDefinitionPlaces {
public:
	//! Removes `keys`, and only them: a binding stays when its policy goes.
	QuackapiDefinitionPlaces(QuackapiStaging &staging, const std::set<QuackapiDefinitionKey> &keys);
	//! Moves what the files made to where their definitions were, because middleware and hooks run in their order.
	void Restore();

private:
	QuackapiStaging &staging;
	std::map<std::type_index, idx_t> first;
};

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
