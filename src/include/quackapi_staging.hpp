#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <typeindex>
#include <typeinfo>
#include <utility>

#include "duckdb/common/string.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/storage/object_cache.hpp"

namespace duckdb {

class QuackapiMiddlewareRegistry;
class QuackapiState;

//===--------------------------------------------------------------------===//
// All definitions changing at once
//
// quackapi_load() runs the statements of a file on a copy of the definitions, and puts the copy in the place of the
// real ones when all of them worked. A request reads the definitions many times, so it keeps to the ones it started
// with: they are kept as a second copy until the last request that started with them has ended.
//===--------------------------------------------------------------------===//

struct QuackapiDefinitionCopy {
	explicit QuackapiDefinitionCopy(DatabaseInstance &db);
	~QuackapiDefinitionCopy();

	unique_ptr<QuackapiState> state;
	unique_ptr<QuackapiMiddlewareRegistry> middlewares;
	shared_ptr<ObjectCacheEntry> logins;
};

//! The definitions between two swaps, as the requests that started in that time see them.
struct QuackapiDefinitionView {
	//! How many of them are running. The gate's mutex guards it.
	idx_t requests = 0;
	//! Set before `is_retired`, and never changed.
	std::unique_ptr<QuackapiDefinitionCopy> old;
	std::atomic<bool> is_retired {false};
	//! Views and macros changed under the requests that still run, because they took too long to wait for.
	std::atomic<bool> catalog_moved {false};
};

//! Where requests get their view. Shared with the servers.
class QuackapiDefinitionGate {
public:
	explicit QuackapiDefinitionGate(const QuackapiState &state) : live(state) {
	}

	//! New requests wait from here until Open().
	void Close();
	//! At most this long. Whoever runs longer has its catalog changed under it.
	void WaitForRequests(std::chrono::milliseconds patience);
	void Open();
	//! The requests that have started so far read `old` from now on.
	void Retire(std::unique_ptr<QuackapiDefinitionCopy> old);
	//! Those that start from now on read the live definitions again.
	void Renew();

private:
	friend class QuackapiRequestDefinitions;
	const QuackapiState &live;
	std::mutex mutex;
	std::condition_variable changed;
	bool closed = false;
	std::shared_ptr<QuackapiDefinitionView> current = std::make_shared<QuackapiDefinitionView>();
};

//! One request, or one turn of a stream or job, on the thread that runs it. A call within a request reads what that
//! request reads.
class QuackapiRequestDefinitions {
public:
	//! `within_request`: a handler sent it, so waiting for the gate could mean waiting for itself.
	QuackapiRequestDefinitions(std::shared_ptr<QuackapiDefinitionGate> gate, bool within_request);
	~QuackapiRequestDefinitions();
	QuackapiRequestDefinitions(const QuackapiRequestDefinitions &) = delete;
	QuackapiRequestDefinitions &operator=(const QuackapiRequestDefinitions &) = delete;

	//! Stops counting as running, because this request is about to change the definitions itself. From any thread.
	void LetGo();
	//! Ends the request's view early: from here on it reads the live definitions, as a session that goes on for hours
	//! must.
	void End();
	//! Whether views and macros have changed since the request of this thread began, so that policies it applied, or
	//! still knows, may miss a table that a view now reads. Returns once the new definitions are there to compare with.
	static bool CatalogMoved();

	//! What a registry has to answer from instead, or null. Ask after reading: a swap marks the view first.
	static QuackapiState *Old(const QuackapiState &state);
	static QuackapiMiddlewareRegistry *Old(const QuackapiMiddlewareRegistry &registry);

	//! The request of this thread, or null; Continue() is for a thread that goes on with it.
	static QuackapiRequestDefinitions *Current();
	static void Continue(QuackapiRequestDefinitions *request);

private:
	std::shared_ptr<QuackapiDefinitionGate> gate;
	std::shared_ptr<QuackapiDefinitionView> view;
	bool counted = false;
	QuackapiRequestDefinitions *outer;
};

//! While it exists, this thread reads the live definitions, also within a request. For whoever changes them.
class QuackapiLiveDefinitions {
public:
	QuackapiLiveDefinitions() : request(QuackapiRequestDefinitions::Current()) {
		QuackapiRequestDefinitions::Continue(nullptr);
	}
	~QuackapiLiveDefinitions() {
		QuackapiRequestDefinitions::Continue(request);
	}
	QuackapiLiveDefinitions(const QuackapiLiveDefinitions &) = delete;
	QuackapiLiveDefinitions &operator=(const QuackapiLiveDefinitions &) = delete;

private:
	QuackapiRequestDefinitions *request;
};

//! What tells a definition from all others: its kind and its name in lower case.
using QuackapiDefinitionKey = std::pair<std::type_index, string>;

//! A statement in a file.
struct QuackapiFilePlace {
	//! The file that was asked for. With .read, `shown` is another one.
	string path;
	string shown;
	idx_t line = 0;

	string ToString() const {
		return shown + ":" + std::to_string(line);
	}
};

//! While it exists, statements on this thread change its copy of the definitions instead of the live ones.
class QuackapiStaging {
public:
	QuackapiStaging(DatabaseInstance &db, Connection &connection, QuackapiDefinitionCopy &copy);
	~QuackapiStaging();
	QuackapiStaging(const QuackapiStaging &) = delete;
	QuackapiStaging &operator=(const QuackapiStaging &) = delete;

	static QuackapiStaging *Current(const DatabaseInstance &db);

	DatabaseInstance &db;
	//! Has the open transaction with what the file changed in the catalog.
	Connection &connection;
	QuackapiDefinitionCopy &copy;
	//! Where the statement that runs is.
	QuackapiFilePlace place;
	//! The definitions the files have made so far, and where.
	std::map<QuackapiDefinitionKey, QuackapiFilePlace> made;
	//! Those of files that are not being loaded, and the file.
	std::map<QuackapiDefinitionKey, string> others;
};

//! Whether a CREATE may replace the definition that has this name. While a file is loaded it may, without OR REPLACE,
//! unless the file or another one made it. Also notes that the file makes it.
bool QuackapiMayReplace(std::type_index kind, const string &name, bool exists, bool or_replace);

//! The connection that a statement checks its SQL with: a new one, as a request has, or the one with the file's
//! transaction while a file is loaded.
class QuackapiCheckConnection {
public:
	//! With `auth`, a connection to an example tenant's database if that scheme has tenants.
	explicit QuackapiCheckConnection(DatabaseInstance &db, const string &auth = string());

	Connection &operator*() {
		return *connection;
	}

private:
	unique_ptr<Connection> own;
	Connection *connection;
};

} // namespace duckdb
