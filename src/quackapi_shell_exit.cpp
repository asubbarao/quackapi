#include "quackapi_shell_exit.hpp"

#include <chrono>
#include <cstdlib>
#include <future>
#include <mutex>
#include <thread>

#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/database.hpp"

#include "quackapi_server.hpp"
#include "quackapi_state.hpp"

namespace duckdb {

namespace {

void EndEverything(DatabaseInstance &db) {
	try {
		QuackapiState::Get(db).Shutdown(true);
	} catch (...) {
		// The process is ending. There is nobody left to tell.
	}
}

//! Lives in the shell's own connection, which the shell closes before it deletes its state.
struct ShellConnectionState : public ClientContextState {
	explicit ShellConnectionState(shared_ptr<DatabaseInstance> db_p) : db(std::move(db_p)) {
	}
	~ShellConnectionState() override {
		// A request that held the connection for a moment cannot wait for its own server.
		if (!QuackapiInRequest()) {
			EndEverything(*db);
		}
	}

	//! The shell lets go of its database first, and the work that has to end needs it.
	shared_ptr<DatabaseInstance> db;
};

#ifndef _WIN32
//! After an error under `.bail on`, and for `.exit 1`, the shell calls exit() with its connection still open. Then
//! handlers would run while the libraries they use are taken down. Not on Windows, which has ended all other threads by
//! the time a library's exit handlers run.
struct ExitHandler {
	std::mutex lock;
	vector<weak_ptr<DatabaseInstance>> databases;
	bool registered = false;

	static ExitHandler &Get() {
		// Never deleted: exit handlers and destructors run in an order that nobody controls.
		static auto handler = new ExitHandler();
		return *handler;
	}

	void Add(ClientContext &context) {
		std::lock_guard<std::mutex> guard(lock);
		for (auto &known : databases) {
			if (known.lock() == context.db) {
				return;
			}
		}
		databases.push_back(context.db);
		if (!registered) {
			registered = std::atexit(Run) == 0;
		}
	}

	static void Run() {
		// On a thread, and not for longer: the third Ctrl-C calls exit() too, in the middle of anything, which may hold
		// a lock that this needs.
		const auto done = std::make_shared<std::promise<void>>();
		auto ended = done->get_future();
		try {
			std::thread([done]() {
				vector<weak_ptr<DatabaseInstance>> open;
				{
					std::lock_guard<std::mutex> guard(Get().lock);
					open.swap(Get().databases);
				}
				for (auto &weak : open) {
					if (auto db = weak.lock()) {
						EndEverything(*db);
					}
				}
				done->set_value();
			}).detach();
		} catch (const std::system_error &) {
			return;
		}
		ended.wait_for(std::chrono::seconds(10));
	}
};
#endif

} // namespace

void QuackapiStopWithShell(ClientContext &context) {
	Value program;
	if (!context.TryGetCurrentSetting("duckdb_api", program) || program.ToString() != "cli") {
		return;
	}
	// Not always the caller: a request, a self-dispatch or a hook can start a server on a connection of its own, which
	// ends long before the server does. The shell's connection is the first one of a database.
	auto shell = context.shared_from_this();
	for (auto &connection : ConnectionManager::Get(context).GetConnectionList()) {
		if (connection->GetConnectionId() < shell->GetConnectionId()) {
			shell = connection;
		}
	}
	shell->registered_state->GetOrCreate<ShellConnectionState>("quackapi.shell_connection", context.db);
#ifndef _WIN32
	ExitHandler::Get().Add(context);
#endif
}

} // namespace duckdb
