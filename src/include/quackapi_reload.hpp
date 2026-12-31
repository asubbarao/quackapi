#pragma once

#include <map>
#include <memory>
#include <thread>

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class ClientContext;
class DatabaseInstance;
class ExtensionLoader;
class Value;

//===--------------------------------------------------------------------===//
// An API in SQL files
//
// Loading a file makes the API what the file says. It only defines: definitions of quackapi, macros and views are
// replaced, or dropped when the file no longer has them, tables and other objects that are missing are created, and a
// statement that changes data never runs. All of it takes effect at once, or none of it.
//===--------------------------------------------------------------------===//

//! What a watched file looked like: its size and when it was last written.
using QuackapiFileStates = std::map<string, string>;

struct QuackapiReloadOptions {
	//! Paths or globs, as the operator wrote them.
	vector<string> files;
	//! What was loaded before the server started.
	QuackapiFileStates loaded;
};

//! The paths in an argument that is a path or a list of them. Throws for anything else.
vector<string> QuackapiReadFileNames(const string &function, const Value &argument);

//! Loads the files for a server that is about to start, and says on stderr what that changed.
QuackapiFileStates QuackapiLoadForServer(ClientContext &context, const vector<string> &files);

//! Loads the files again whenever one of them changes. A mistake is printed once, and leaves the API as it is.
class QuackapiReloader {
public:
	QuackapiReloader(DatabaseInstance &db, QuackapiReloadOptions options);
	~QuackapiReloader();
	//! Interrupts a load that is running, and does not wait.
	void RequestStop();

private:
	struct Shared;
	std::shared_ptr<Shared> shared;
	std::thread worker;
};

//! quackapi_load() and quackapi_reloads().
void RegisterQuackapiReload(ExtensionLoader &loader);

} // namespace duckdb
