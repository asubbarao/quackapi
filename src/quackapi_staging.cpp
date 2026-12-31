#include "quackapi_staging.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_login.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_state.hpp"

namespace duckdb {

static thread_local QuackapiRequestDefinitions *current_request = nullptr;
static thread_local QuackapiStaging *current_staging = nullptr;

QuackapiDefinitionCopy::QuackapiDefinitionCopy(DatabaseInstance &db)
    : state(make_uniq<QuackapiState>()), middlewares(make_uniq<QuackapiMiddlewareRegistry>()),
      logins(QuackapiCopyLogins(db)) {
	state->CopyDefinitions(QuackapiState::Get(db));
	middlewares->CopyDefinitions(QuackapiMiddlewareRegistry::Get(db));
}

QuackapiDefinitionCopy::~QuackapiDefinitionCopy() {
}

void QuackapiDefinitionGate::Close() {
	std::lock_guard<std::mutex> lock(mutex);
	closed = true;
}

void QuackapiDefinitionGate::WaitForRequests(std::chrono::milliseconds patience) {
	std::unique_lock<std::mutex> lock(mutex);
	changed.wait_for(lock, patience, [&] { return current->requests == 0; });
	current->catalog_moved = true;
}

void QuackapiDefinitionGate::Open() {
	{
		std::lock_guard<std::mutex> lock(mutex);
		closed = false;
	}
	changed.notify_all();
}

void QuackapiDefinitionGate::Retire(std::unique_ptr<QuackapiDefinitionCopy> old) {
	std::lock_guard<std::mutex> lock(mutex);
	current->old = std::move(old);
	current->is_retired = true;
}

void QuackapiDefinitionGate::Renew() {
	std::lock_guard<std::mutex> lock(mutex);
	current = std::make_shared<QuackapiDefinitionView>();
}

QuackapiRequestDefinitions::QuackapiRequestDefinitions(std::shared_ptr<QuackapiDefinitionGate> gate_p,
                                                       bool within_request)
    : gate(std::move(gate_p)), outer(current_request) {
	if (outer && outer->gate == gate) {
		view = outer->view;
	} else {
		std::unique_lock<std::mutex> lock(gate->mutex);
		if (!within_request) {
			gate->changed.wait(lock, [&] { return !gate->closed; });
			counted = true;
		}
		view = gate->current;
		view->requests += counted ? 1 : 0;
	}
	current_request = this;
}

QuackapiRequestDefinitions::~QuackapiRequestDefinitions() {
	End();
}

void QuackapiRequestDefinitions::End() {
	if (!view) {
		return;
	}
	if (counted) {
		LetGo();
	}
	view.reset();
	current_request = outer;
}

void QuackapiRequestDefinitions::LetGo() {
	if (outer && outer->gate == gate) {
		outer->LetGo();
		return;
	}
	bool last = false;
	{
		std::lock_guard<std::mutex> lock(gate->mutex);
		if (counted) {
			counted = false;
			last = --view->requests == 0 && gate->closed;
		}
	}
	if (last) {
		gate->changed.notify_all();
	}
}

bool QuackapiRequestDefinitions::CatalogMoved() {
	if (!current_request || !current_request->view->catalog_moved) {
		return false;
	}
	auto &gate = *current_request->gate;
	std::unique_lock<std::mutex> lock(gate.mutex);
	gate.changed.wait(lock, [&] { return !gate.closed; });
	return true;
}

QuackapiState *QuackapiRequestDefinitions::Old(const QuackapiState &state) {
	if (!current_request || !current_request->view->is_retired || &current_request->gate->live != &state) {
		return nullptr;
	}
	return current_request->view->old->state.get();
}

QuackapiMiddlewareRegistry *QuackapiRequestDefinitions::Old(const QuackapiMiddlewareRegistry &registry) {
	if (!current_request || !current_request->view->is_retired) {
		return nullptr;
	}
	auto old = current_request->view->old->middlewares.get();
	return old == &registry ? nullptr : old;
}

QuackapiRequestDefinitions *QuackapiRequestDefinitions::Current() {
	return current_request;
}

void QuackapiRequestDefinitions::Continue(QuackapiRequestDefinitions *request) {
	current_request = request;
}

QuackapiStaging::QuackapiStaging(DatabaseInstance &db_p, Connection &connection_p, QuackapiDefinitionCopy &copy_p)
    : db(db_p), connection(connection_p), copy(copy_p) {
	current_staging = this;
}

QuackapiStaging::~QuackapiStaging() {
	current_staging = nullptr;
}

QuackapiStaging *QuackapiStaging::Current(const DatabaseInstance &db) {
	return current_staging && &current_staging->db == &db ? current_staging : nullptr;
}

bool QuackapiMayReplace(std::type_index kind, const string &name, bool exists, bool or_replace) {
	if (!current_staging) {
		return or_replace;
	}
	auto &staging = *current_staging;
	const QuackapiDefinitionKey key(kind, StringUtil::Lower(name));
	if (exists && !or_replace) {
		auto made = staging.made.find(key);
		if (made != staging.made.end()) {
			throw InvalidInputException("\"%s\" was already created at %s", name, made->second.ToString());
		}
	}
	auto other = staging.others.find(key);
	if (exists && other != staging.others.end()) {
		throw InvalidInputException("\"%s\" already belongs to %s. Load both files together to move it", name,
		                            other->second);
	}
	staging.made[key] = staging.place;
	return true;
}

QuackapiCheckConnection::QuackapiCheckConnection(DatabaseInstance &db, const string &auth) {
	auto staging = QuackapiStaging::Current(db);
	if (staging && !QuackapiAuthHasTenants(db, auth)) {
		connection = &staging->connection;
		return;
	}
	own = make_uniq<Connection>(db);
	connection = own.get();
	QuackapiEnterExampleTenant(*own, auth);
}

} // namespace duckdb
