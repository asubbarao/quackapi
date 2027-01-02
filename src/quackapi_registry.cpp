#include "quackapi_mount.hpp"
#include "quackapi_state.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>
#include <tuple>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_ddl.hpp"
#include "quackapi_http_fetch.hpp"
#include "quackapi_login.hpp"
#include "quackapi_server.hpp"
#include "quackapi_staging.hpp"

namespace duckdb {

static thread_local bool exact_names = false;

QuackapiExactNames::QuackapiExactNames() {
	exact_names = true;
}

QuackapiExactNames::~QuackapiExactNames() {
	exact_names = false;
}

bool QuackapiSameName(const string &left, const string &right) {
	return exact_names ? left == right : StringUtil::CIEquals(left, right);
}

namespace {

//! QuackapiPutNamed for a kind that is told apart by something else. `id` is what a load knows it by. `refuse` throws
//! when the definition that is there may not be replaced.
template <class T, class SAME, class REFUSE>
void Put(vector<T> &all, const T &definition, const string &id, bool or_replace, SAME same, REFUSE refuse) {
	auto existing = std::find_if(all.begin(), all.end(), same);
	or_replace = QuackapiMayReplace(typeid(T), id, existing != all.end(), or_replace);
	if (existing == all.end()) {
		all.push_back(definition);
		return;
	}
	if (!or_replace) {
		refuse(*existing);
	}
	*existing = definition;
}

template <class SERVERS>
QuackapiHttpServer *FindServer(SERVERS &servers, int port) {
	for (auto &entry : servers) {
		if (entry.second->Port() == port) {
			return entry.second.get();
		}
	}
	return nullptr;
}

//! The server an inspection function means: the one on `port`, or the only one when port is 0.
template <class SERVERS>
QuackapiHttpServer *SelectServer(SERVERS &servers, int port, const char *function) {
	if (port != 0) {
		return FindServer(servers, port);
	}
	if (servers.size() > 1) {
		throw InvalidInputException("%s(): port is required when multiple servers are running", function);
	}
	return servers.empty() ? nullptr : servers.begin()->second.get();
}

} // namespace

QuackapiState::~QuackapiState() {
	if (stopped_servers > 0 || !servers.empty()) {
		StopAllServers();
	}
	RunLateClosers();
}

QuackapiState &QuackapiState::Get(DatabaseInstance &db) {
	auto staging = QuackapiStaging::Current(db);
	return staging ? staging->copy : Live(db);
}

QuackapiState &QuackapiState::Live(DatabaseInstance &db) {
	auto state = db.GetObjectCache().GetOrCreate<QuackapiState>(CACHE_KEY);
	if (!state) {
		throw InternalException("quackapi: failed to create extension state");
	}
	return *state;
}

void QuackapiState::CopyDefinitions(QuackapiState &from) {
	std::scoped_lock locks(change_mutex, from.change_mutex);
	ForEachRegistry([&](auto &registry) {
		using REGISTRY = typename std::remove_reference<decltype(registry)>::type;
		auto &other = std::get<REGISTRY>(from.registries);
		if constexpr (std::is_same<REGISTRY, QuackapiLanes>::value) {
			registry.Set(other.Snapshot());
		} else if constexpr (!std::is_same<REGISTRY, QuackapiApiKeys>::value) {
			registry.Set(other.Now());
		}
	});
	next_middleware = from.next_middleware;
	described_version = MaxValue<idx_t>(described_version, from.described_version) + 1;
}

void QuackapiState::KeepKnown(QuackapiState &from, const std::set<QuackapiDefinitionKey> &changed) {
	auto keep = [&](auto &all) {
		using T = typename std::remove_reference<decltype(all)>::type::value_type;
		auto known = from.Registry<T>().Now();
		for (auto &definition : all) {
			auto same = QuackapiFindNamed(*known, definition.name);
			if (same != known->end() && changed.count({typeid(T), StringUtil::Lower(definition.name)}) == 0) {
				definition = *same;
			}
		}
	};
	Change<QuackapiAuth>(keep);
	Change<QuackapiMount>(keep);
	Change<QuackapiLoginOptions>(keep);
}

void QuackapiState::TellServers(const vector<string> &dropped, const vector<QuackapiRoute> &added) {
	ForEachServer([&](QuackapiHttpServer &server) { server.Live().RoutesChanged(dropped, added); });
}

static bool IsTableApiRoute(const QuackapiRoute &route, const string &table) {
	return route.table_api && StringUtil::CIEquals(route.table_api->table, table);
}

//! Returns the names of the routes that it takes out.
static vector<string> EraseTableApi(vector<QuackapiRoute> &routes, const string &table) {
	vector<string> names;
	for (auto &route : routes) {
		if (IsTableApiRoute(route, table)) {
			names.push_back(route.name);
		}
	}
	routes.erase(std::remove_if(routes.begin(), routes.end(),
	                            [&](const QuackapiRoute &route) { return IsTableApiRoute(route, table); }),
	             routes.end());
	return names;
}

idx_t QuackapiState::DropTableApi(const string &table) {
	vector<string> dropped;
	Change<QuackapiRoute>([&](vector<QuackapiRoute> &routes) { dropped = EraseTableApi(routes, table); });
	RoutesChanged(dropped, {});
	return dropped.size();
}

//! Without a credential there is nothing that could have a scope.
static void CheckAccess(const char *kind, const string &name, bool auth_optional, const string &require_auth,
                        const string &require_scope) {
	if (require_auth.empty() && !require_scope.empty()) {
		throw InvalidInputException("%s \"%s\": SCOPE needs REQUIRE <auth>, or a group that has one", kind, name);
	}
	if (auth_optional && !require_scope.empty()) {
		throw InvalidInputException("%s \"%s\": SCOPE asks for a credential, so sign-in cannot be OPTIONAL", kind,
		                            name);
	}
}

bool QuackapiIsBuiltInRoute(const QuackapiRoute &route) {
	return StringUtil::StartsWith(route.name, "__quackapi_");
}

//! Throws when another definition has the path of this one, which is in `all` or about to take the place of `own`.
static void CheckPathIsFree(const vector<QuackapiRoute> &all, const QuackapiRoute &route, const QuackapiRoute *own) {
	for (auto &other : all) {
		if (&other != own && other.method == route.method && other.pattern == route.pattern) {
			throw InvalidInputException("Route path \"%s %s\" already used by route \"%s\"", route.method,
			                            route.pattern, other.name);
		}
	}
}
static void CheckPathIsFree(const vector<QuackapiRoute> &all, const QuackapiRoute &route) {
	CheckPathIsFree(all, route, &route);
}
static void CheckPathIsFree(const vector<QuackapiStream> &all, const QuackapiStream &stream) {
	for (auto &other : all) {
		if (&other != &stream && other.method == stream.method && other.pattern == stream.pattern) {
			throw InvalidInputException("Stream path \"%s %s\" already used by stream \"%s\"", stream.method,
			                            stream.pattern, other.name);
		}
	}
}
static void CheckPathIsFree(const vector<QuackapiStaticFolder> &all, const QuackapiStaticFolder &folder) {
	for (auto &other : all) {
		if (&other != &folder && other.prefix == folder.prefix) {
			throw InvalidInputException("Static folder \"%s\" already serves %s", other.name, other.prefix);
		}
	}
}

static void PutRoutes(vector<QuackapiRoute> &routes, const vector<QuackapiRoute> &new_routes, bool or_replace) {
	for (const auto &route : new_routes) {
		CheckAccess("Route", route.name, route.auth_optional, route.require_auth, route.require_scope);
		if (QuackapiIsBuiltInRoute(route) && route.name != "__quackapi_health" && route.name != "__quackapi_healthz") {
			// It would give way to other routes and be left out when definitions are saved.
			throw InvalidInputException("Route \"%s\": names that start with __quackapi_ are reserved", route.name);
		}
		// A built-in route gives way to one of the user's, whichever comes first.
		auto same_path = [&](const QuackapiRoute &other) {
			return !QuackapiSameName(other.name, route.name) && other.method == route.method &&
			       other.pattern == route.pattern;
		};
		if (QuackapiIsBuiltInRoute(route)) {
			if (std::any_of(routes.begin(), routes.end(), same_path)) {
				continue;
			}
		} else {
			routes.erase(std::remove_if(routes.begin(), routes.end(),
			                            [&](const QuackapiRoute &other) {
				                            return QuackapiIsBuiltInRoute(other) && same_path(other);
			                            }),
			             routes.end());
		}
		auto existing = QuackapiFindNamed(routes, route.name);
		CheckPathIsFree(routes, route, existing == routes.end() ? nullptr : &*existing);
		QuackapiPutNamed(routes, route, or_replace);
	}
}

void QuackapiState::AddRoutes(const vector<QuackapiRoute> &new_routes, bool or_replace) {
	Change<QuackapiRoute>([&](vector<QuackapiRoute> &routes) { PutRoutes(routes, new_routes, or_replace); });
	RoutesChanged({}, new_routes);
}

void QuackapiState::AddTableApi(const string &table, const vector<QuackapiRoute> &new_routes, bool or_replace) {
	vector<string> dropped;
	Change<QuackapiRoute>([&](vector<QuackapiRoute> &routes) {
		auto existing = std::find_if(routes.begin(), routes.end(),
		                             [&](const QuackapiRoute &route) { return IsTableApiRoute(route, table); });
		or_replace = QuackapiMayReplace(typeid(QuackapiTableApi), table, existing != routes.end(), or_replace);
		if (or_replace) {
			dropped = EraseTableApi(routes, table);
		} else if (existing != routes.end()) {
			throw InvalidInputException(
			    "Table \"%s\" already has an API, with %s %s, and can have only one. CREATE OR REPLACE API FOR TABLE "
			    "takes its place. For a second one next to it, make a view of the table or write the routes yourself",
			    table, existing->method, existing->pattern);
		}
		// OR REPLACE replaces the table's own routes, which are gone by now, and never another one.
		for (auto &route : new_routes) {
			auto other = QuackapiFindNamed(routes, route.name);
			if (other != routes.end()) {
				throw InvalidInputException("The API for table \"%s\" needs the route name \"%s\", which another route "
				                            "has: %s %s. Drop that route, or create it under another name",
				                            table, route.name, other->method, other->pattern);
			}
		}
		PutRoutes(routes, new_routes, false);
	});
	RoutesChanged(dropped, new_routes);
}

//! Called without a lock, once requests see the change.
void QuackapiState::RoutesChanged(const vector<string> &dropped, const vector<QuackapiRoute> &added) {
	auto forget = [&](const string &name) {
		ClearRouteRateLimit(name);
		response_cache.Clear(name);
	};
	for (auto &name : dropped) {
		forget(name);
	}
	auto routes = Registry<QuackapiRoute>().Now();
	for (auto &route : added) {
		auto existing = QuackapiFindNamed(*routes, route.name);
		if (existing != routes->end()) {
			forget(existing->name);
		}
	}
	TellServers(dropped, added);
}

void QuackapiState::Dropped(const QuackapiRoute &route) {
	RoutesChanged({route.name}, {});
}

void QuackapiState::Add(const QuackapiStream &stream, bool or_replace) {
	CheckAccess("Stream", stream.name, stream.auth_optional, stream.require_auth, stream.require_scope);
	Change<QuackapiStream>([&](vector<QuackapiStream> &streams) {
		CheckPathIsFree(streams, QuackapiPutNamed(streams, stream, or_replace));
	});
}

void QuackapiState::Add(const QuackapiStaticFolder &folder, bool or_replace) {
	CheckAccess("Static folder", folder.name, false, folder.require_auth, folder.require_scope);
	Change<QuackapiStaticFolder>([&](vector<QuackapiStaticFolder> &folders) {
		CheckPathIsFree(folders, QuackapiPutNamed(folders, folder, or_replace));
	});
}

void QuackapiState::Add(const QuackapiMount &mount, bool or_replace) {
	CheckAccess("Mount", mount.name, mount.auth_optional, mount.require_auth, mount.require_scope);
	Change<QuackapiMount>([&](vector<QuackapiMount> &mounts) {
		for (auto &other : mounts) {
			if (other.path == mount.path && !StringUtil::CIEquals(other.name, mount.name)) {
				throw InvalidInputException("Path \"%s\" already belongs to mount \"%s\"", mount.path, other.name);
			}
		}
		QuackapiPutNamed(mounts, mount, or_replace).targets = make_shared_ptr<QuackapiMountTargets>(mount.target);
	});
}

bool QuackapiState::FindMount(const string &path, QuackapiMount &out) {
	// The server behind may read //private/x, /\private/x and, if it is written in Java, /private;v=1/x as /private/x.
	// So the mount at /private decides about them all.
	string plain;
	bool in_parameters = false;
	for (auto c : StringUtil::Replace(path, "\\", "/")) {
		in_parameters = c == ';' || (in_parameters && c != '/');
		if (!in_parameters) {
			plain += c;
		}
	}
	plain = QuackapiSingleSlashes(plain);
	const auto mounts = All<QuackapiMount>();
	const QuackapiMount *best = nullptr;
	for (auto &mount : *mounts) {
		if (QuackapiMountCovers(mount, plain) && (!best || mount.path.size() > best->path.size())) {
			best = &mount;
		}
	}
	if (!best || !QuackapiMountCovers(*best, path)) {
		return false;
	}
	// The server behind may ignore case, so another spelling of a longer mount's path goes nowhere.
	for (auto &mount : *mounts) {
		if (mount.require_auth.empty() || mount.path.size() <= best->path.size()) {
			continue;
		}
		QuackapiMount folded;
		folded.path = StringUtil::Lower(mount.path);
		if (QuackapiMountCovers(folded, StringUtil::Lower(plain))) {
			return false;
		}
	}
	out = *best;
	return true;
}

bool QuackapiState::FindErrorHandler(int status, QuackapiErrorHandler &out) {
	const auto handlers = All<QuackapiErrorHandler>();
	if (handlers->empty()) {
		return false;
	}
	for (auto &name : {std::to_string(status), std::to_string(status / 100) + "XX", string("ANY")}) {
		auto handler = QuackapiFindNamed(*handlers, name);
		if (handler != handlers->end()) {
			out = *handler;
			return true;
		}
	}
	return false;
}

void QuackapiState::Add(const QuackapiMiddleware &middleware, bool or_replace) {
	Change<QuackapiMiddleware>([&](vector<QuackapiMiddleware> &all) {
		auto existing = QuackapiFindNamed(all, middleware.name);
		if (existing == all.end() && all.size() >= QUACKAPI_MIDDLEWARE_MAX_DEFINITIONS) {
			throw InvalidInputException("Middleware registry limit is %llu definitions",
			                            (unsigned long long)QUACKAPI_MIDDLEWARE_MAX_DEFINITIONS);
		}
		const auto order = existing == all.end() ? next_middleware++ : existing->registration_order;
		QuackapiPutNamed(all, middleware, or_replace).registration_order = order;
	});
}

void QuackapiState::Add(const QuackapiLoginOptions &login, bool or_replace) {
	Change<QuackapiLoginOptions>([&](vector<QuackapiLoginOptions> &logins) {
		QuackapiPutNamed(logins, login, or_replace).live = QuackapiMakeLogin(login);
	});
}

//! Gives `group` to its members among `members` and returns their names. `check` throws when a member cannot be what
//! the group makes of it. `before` is the group until now, if there was one; members that do not know what they
//! declared themselves can stay as they are when nothing changes.
template <class MEMBER, class CHECK>
static vector<string> RegroupMembers(const QuackapiGroup &group, const QuackapiGroup *before, vector<MEMBER> &members,
                                     vector<string> &unknown, CHECK check) {
	const bool same = before && before->prefix == group.prefix && before->require_auth == group.require_auth &&
	                  before->require_scope == group.require_scope && before->cors == group.cors &&
	                  before->tags == group.tags;
	vector<string> names;
	for (auto &member : members) {
		if (!StringUtil::CIEquals(member.group_name, group.name)) {
			continue;
		}
		if (member.own.path.empty()) {
			if (!same) {
				unknown.push_back(member.name);
			}
			continue;
		}
		names.push_back(member.name);
		try {
			QuackapiApplyGroup(group, member);
			check(member);
		} catch (std::exception &ex) {
			throw InvalidInputException("Group \"%s\" cannot be this, because of \"%s\" in it: %s", group.name,
			                            member.name, ErrorData(ex).RawMessage());
		}
	}
	return names;
}

void QuackapiState::AddGroup(DatabaseInstance &db, const QuackapiGroup &group, bool or_replace) {
	std::lock_guard<std::mutex> lock(change_mutex);
	const auto groups = Registry<QuackapiGroup>().Now();
	auto old_group = QuackapiFindNamed(*groups, group.name);
	const auto before = old_group == groups->end() ? nullptr : &*old_group;
	auto new_groups = *groups;
	auto &after = QuackapiPutNamed(new_groups, group, or_replace);

	auto new_routes = Registry<QuackapiRoute>().Snapshot();
	auto new_streams = Registry<QuackapiStream>().Snapshot();
	auto new_statics = Registry<QuackapiStaticFolder>().Snapshot();
	vector<string> unknown;
	auto changed_routes = RegroupMembers(after, before, new_routes, unknown, [&](const QuackapiRoute &route) {
		CheckAccess("Route", route.name, route.auth_optional, route.require_auth, route.require_scope);
		QuackapiCheckRouteAccess(db, route);
	});
	auto changed_streams = RegroupMembers(after, before, new_streams, unknown, [&](const QuackapiStream &stream) {
		CheckAccess("Stream", stream.name, stream.auth_optional, stream.require_auth, stream.require_scope);
		QuackapiCheckPath(stream.pattern);
	});
	auto changed_statics = RegroupMembers(after, before, new_statics, unknown, [&](const QuackapiStaticFolder &folder) {
		CheckAccess("Static folder", folder.name, false, folder.require_auth, folder.require_scope);
	});
	if (!unknown.empty()) {
		throw InvalidInputException(
		    "Group \"%s\" cannot change while these are in it, because they were saved by a "
		    "version that did not keep what they declared themselves: %s. Create them again, or "
		    "drop them, first",
		    after.name, StringUtil::Join(unknown, ", "));
	}
	// Once all of them have moved, as they may swap places.
	for (auto &name : changed_routes) {
		auto &route = *QuackapiFindNamed(new_routes, name);
		new_routes.erase(
		    std::remove_if(new_routes.begin(), new_routes.end(),
		                   [&, method = route.method, pattern = route.pattern](const QuackapiRoute &other) {
			                   return QuackapiIsBuiltInRoute(other) && other.method == method &&
			                          other.pattern == pattern;
		                   }),
		    new_routes.end());
		CheckPathIsFree(new_routes, *QuackapiFindNamed(new_routes, name));
	}
	for (auto &name : changed_streams) {
		CheckPathIsFree(new_streams, *QuackapiFindNamed(new_streams, name));
	}
	for (auto &name : changed_statics) {
		CheckPathIsFree(new_statics, *QuackapiFindNamed(new_statics, name));
	}
	Registry<QuackapiGroup>().Set(std::move(new_groups));
	if (!changed_routes.empty()) {
		Registry<QuackapiRoute>().Set(std::move(new_routes));
		for (auto &name : changed_routes) {
			response_cache.Clear(name);
		}
	}
	if (!changed_streams.empty()) {
		Registry<QuackapiStream>().Set(std::move(new_streams));
	}
	if (!changed_statics.empty()) {
		Registry<QuackapiStaticFolder>().Set(std::move(new_statics));
	}
	++described_version;
}

vector<string> QuackapiState::GroupMembers(const string &group_name) {
	vector<string> names;
	auto add = [&](const auto &members) {
		for (auto &member : members) {
			if (StringUtil::CIEquals(member.group_name, group_name)) {
				names.push_back(member.name);
			}
		}
	};
	add(*LiveRoutes());
	add(*LiveStreams());
	add(*All<QuackapiStaticFolder>());
	return names;
}

void QuackapiState::Add(const QuackapiAuth &auth, bool or_replace) {
	Change<QuackapiAuth>([&](vector<QuackapiAuth> &auths) {
		auto existing = QuackapiFindNamed(auths, auth.name);
		const auto before = existing == auths.end() ? auth : *existing;
		auto &added = QuackapiPutNamed(auths, auth, or_replace);
		added.name = auth.name;
		added.version = described_version + 1;
		// Hashed API keys must not outlive an API_KEY scheme (OR REPLACE to JWT
		// used to leave keys that resurrected after OR REPLACE back to API_KEY).
		if (before.kind == QuackapiAuthKind::API_KEY && auth.kind != QuackapiAuthKind::API_KEY) {
			ApiKeys().RemoveScheme(before.name);
		} else if (before.name != auth.name) {
			// Preserve keys across casing-only renames of the same API_KEY scheme.
			ApiKeys().RenameScheme(before.name, auth.name);
		}
	});
}

idx_t QuackapiState::AuthVersion(const string &name) {
	const auto auths = All<QuackapiAuth>();
	auto auth = QuackapiFindNamed(*auths, name);
	return auth == auths->end() ? 0 : auth->version;
}

void QuackapiState::Dropped(const QuackapiAuth &auth) {
	// Key hashes cannot outlive their scheme.
	ApiKeys().RemoveScheme(auth.name);
}

void QuackapiState::AddApiKey(QuackapiApiKeyEntry &entry) {
	// The scheme must still exist when the key goes in, or the key would outlive it.
	std::lock_guard<std::mutex> lock(change_mutex);
	const auto auths = Registry<QuackapiAuth>().Now();
	auto auth = QuackapiFindNamed(*auths, entry.auth_name);
	if (auth == auths->end()) {
		throw InvalidInputException("Auth \"%s\" does not exist", entry.auth_name);
	}
	if (auth->kind != QuackapiAuthKind::API_KEY) {
		throw InvalidInputException("Auth \"%s\" is not an API_KEY scheme", entry.auth_name);
	}
	entry.auth_name = auth->name;
	ApiKeys().Add(entry);
	if (entry.quota_period != QuackapiQuotaPeriod::NONE) {
		++described_version;
	}
}

void QuackapiState::StartServer(DatabaseInstance &db, const string &host, int port, const QuackapiServeOptions &opts) {
	auto key = host + ":" + std::to_string(port);
	std::lock_guard<std::mutex> lock(servers_mutex);
	if (draining) {
		throw InvalidInputException("quackapi is shutting down");
	}
	if (servers.find(key) != servers.end()) {
		throw InvalidInputException("quackapi already serving on %s", key);
	}
	QuackapiUploadStore::RemoveAbandoned(db);
	servers.emplace(key, make_uniq<QuackapiHttpServer>(db, host, port, opts));
}

idx_t QuackapiState::DescribedVersion() {
	auto old = QuackapiRequestDefinitions::Old(*this);
	return old ? old->described_version : described_version;
}

void QuackapiState::RetireServer(unique_ptr<QuackapiHttpServer> server) {
	// The registry lock keeps removal and completion publication atomic with Shutdown.
	server_closers.erase(std::remove_if(server_closers.begin(), server_closers.end(),
	                                    [](const ServerCloser &closer) {
		                                    return closer.done.wait_for(std::chrono::seconds(0)) ==
		                                           std::future_status::ready;
	                                    }),
	                     server_closers.end());
	auto completed = std::make_shared<std::promise<void>>();
	server_closers.push_back({server->Port(), completed->get_future().share(), stopped_servers++});
	server->StopAccepting();
	// Shared with the thread, so that the server is still there when the system has no thread to spare.
	auto retired = std::make_shared<unique_ptr<QuackapiHttpServer>>(std::move(server));
	auto close = [retired, completed]() {
		auto srv = std::move(*retired);
		{
			// A route may stop its own listener before writing its response.
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			srv->Drain();
			const auto host = srv->Host();
			const auto port = srv->Port();
			auto weak_db = srv->Database();
			srv.reset();
			// Gone when the whole database is closing, which nothing could still run SQL in.
			auto db = weak_db.lock();
			if (db) {
				QuackapiRunStopHooks(*db, host, port);
			}
			// Whoever waits for this may close the database next, and expects to hold the last reference.
			db.reset();
			completed->set_value();
		}
	};
	late_closers.push_back(std::move(close));
	StartLateClosers();
}

void QuackapiState::StartLateClosers() {
	try {
		while (!late_closers.empty()) {
			std::thread(late_closers.back()).detach();
			late_closers.pop_back();
		}
	} catch (const std::system_error &) {
		// It takes no requests any more. The next stop, or whoever waits for this one, closes the rest of it.
	}
}

void QuackapiState::RunLateClosers() {
	vector<std::function<void()>> late;
	{
		std::lock_guard<std::mutex> lock(servers_mutex);
		StartLateClosers();
		late.swap(late_closers);
	}
	for (auto &close : late) {
		close();
	}
}

void QuackapiState::BeginNativeSqlCall() {
	std::lock_guard<std::mutex> lock(servers_mutex);
	if (draining) {
		throw InvalidInputException("quackapi is shutting down");
	}
	native_sql_calls++;
}

void QuackapiState::EndNativeSqlCall() {
	std::lock_guard<std::mutex> lock(servers_mutex);
	D_ASSERT(native_sql_calls > 0);
	native_sql_calls--;
	native_sql_drained.notify_all();
}

idx_t QuackapiState::CountStoppedServers() {
	std::lock_guard<std::mutex> lock(servers_mutex);
	return stopped_servers;
}

void QuackapiState::WaitForStoppedServers(int port, idx_t skip) {
	RunLateClosers();
	vector<ServerCloser> closers;
	{
		std::lock_guard<std::mutex> lock(servers_mutex);
		closers = server_closers;
	}
	for (auto &closer : closers) {
		if (closer.number >= skip && (port == 0 || closer.port == port)) {
			closer.done.wait();
		}
	}
}

void QuackapiState::Shutdown(bool at_once) {
	{
		std::lock_guard<std::mutex> lock(servers_mutex);
		draining = true;
		for (auto &server : servers) {
			if (at_once) {
				server.second->DoNotWaitForRequests();
			}
		}
	}
	StopAllServers();
	WaitForStoppedServers();
	std::unique_lock<std::mutex> lock(servers_mutex);
	native_sql_drained.wait(lock, [this] { return native_sql_calls == 0; });
	upload_store.Close();
}

bool QuackapiState::StopServer(int port) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	for (auto it = servers.begin(); it != servers.end(); ++it) {
		if (it->second->Port() == port) {
			QuackapiHttpFetch::ResetPool();
			auto server = std::move(it->second);
			servers.erase(it);
			RetireServer(std::move(server));
			return true;
		}
	}
	return false;
}

void QuackapiState::StopAllServers() {
	// Idle outbound keep-alives must close before the listener pool can finish.
	QuackapiHttpFetch::ResetPool();
	std::lock_guard<std::mutex> lock(servers_mutex);
	while (!servers.empty()) {
		auto server = std::move(servers.begin()->second);
		servers.erase(servers.begin());
		RetireServer(std::move(server));
	}
}

bool QuackapiState::HasServerOnPort(int port) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	return FindServer(servers, port) != nullptr;
}

bool QuackapiState::GetServerHost(int port, string &host_out) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	auto server = FindServer(servers, port);
	if (!server) {
		return false;
	}
	host_out = server->Host();
	return true;
}

vector<QuackapiServerLoad> QuackapiState::ListServers() {
	std::lock_guard<std::mutex> lock(servers_mutex);
	vector<QuackapiServerLoad> result;
	for (auto &kv : servers) {
		result.push_back(kv.second->Load());
	}
	return result;
}

void QuackapiState::ForEachServer(const std::function<void(QuackapiHttpServer &)> &callback) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	for (auto &kv : servers) {
		callback(*kv.second);
	}
}

vector<QuackapiRequestRecord> QuackapiState::SnapshotRequests(int port, int64_t after) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	auto server = SelectServer(servers, port, "quackapi_requests");
	return server ? server->SnapshotRequests(after) : vector<QuackapiRequestRecord>();
}

vector<QuackapiTelemetryStatus> QuackapiState::SnapshotTelemetryStatus(int port) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	auto server = SelectServer(servers, port, "quackapi_telemetry_status");
	return server ? server->SnapshotTelemetryStatus() : vector<QuackapiTelemetryStatus>();
}

bool QuackapiState::FlushTelemetry(int port) {
	std::vector<std::function<void()>> flushes;
	{
		std::lock_guard<std::mutex> lock(servers_mutex);
		auto server = SelectServer(servers, port, "quackapi_telemetry_flush");
		if (!server) {
			return false;
		}
		flushes = server->PendingTelemetryFlushes();
	}
	// Without the lock: a slow collector must not hold up a stop, or anything else that asks for the servers.
	for (auto &flush : flushes) {
		if (flush) {
			flush();
		}
	}
	return true;
}

//===--------------------------------------------------------------------===//
// Row access + masking policies
//===--------------------------------------------------------------------===//

void QuackapiState::Add(const QuackapiRowAccessPolicy &policy, bool or_replace) {
	Change<QuackapiRowAccessPolicy>([&](vector<QuackapiRowAccessPolicy> &policies) {
		const auto masks = Registry<QuackapiMaskingPolicy>().Now();
		if (QuackapiFindNamed(policies, policy.name) == policies.end() &&
		    QuackapiFindNamed(*masks, policy.name) != masks->end()) {
			throw InvalidInputException("Policy name \"%s\" is already used by a masking policy", policy.name);
		}
		for (auto &binding : *Registry<QuackapiRowAccessBinding>().Now()) {
			if (or_replace && QuackapiSameName(binding.policy_name, policy.name) &&
			    binding.columns.size() != policy.arg_columns.size()) {
				throw InvalidInputException(
				    "Row access policy \"%s\" is bound to %d column(s) of \"%s\", so it cannot be "
				    "replaced by one with %d: ALTER TABLE ... DROP ROW ACCESS POLICY first",
				    policy.name, binding.columns.size(), binding.table_name, policy.arg_columns.size());
			}
		}
		QuackapiPutNamed(policies, policy, or_replace);
	});
}

void QuackapiState::Dropped(const QuackapiRowAccessPolicy &policy) {
	DropWhere<QuackapiRowAccessBinding>(
	    [&](const QuackapiRowAccessBinding &binding) { return binding.policy_name == policy.name; });
}

void QuackapiState::Add(const QuackapiMaskingPolicy &policy, bool or_replace) {
	Change<QuackapiMaskingPolicy>([&](vector<QuackapiMaskingPolicy> &policies) {
		const auto row_policies = Registry<QuackapiRowAccessPolicy>().Now();
		if (QuackapiFindNamed(policies, policy.name) == policies.end() &&
		    QuackapiFindNamed(*row_policies, policy.name) != row_policies->end()) {
			throw InvalidInputException("Policy name \"%s\" is already used by a row access policy", policy.name);
		}
		QuackapiPutNamed(policies, policy, or_replace);
	});
}

void QuackapiState::Dropped(const QuackapiMaskingPolicy &policy) {
	DropWhere<QuackapiMaskingBinding>(
	    [&](const QuackapiMaskingBinding &binding) { return binding.policy_name == policy.name; });
}

void QuackapiState::Add(const QuackapiRowAccessBinding &binding, bool or_replace) {
	Change<QuackapiRowAccessBinding>([&](vector<QuackapiRowAccessBinding> &bindings) {
		const auto policies = Registry<QuackapiRowAccessPolicy>().Now();
		auto policy = QuackapiFindNamed(*policies, binding.policy_name);
		if (policy == policies->end()) {
			throw InvalidInputException("Row access policy \"%s\" does not exist", binding.policy_name);
		}
		if (binding.columns.size() != policy->arg_columns.size()) {
			throw InvalidInputException("Row access policy \"%s\" expects %llu column(s), got %llu",
			                            binding.policy_name, (unsigned long long)policy->arg_columns.size(),
			                            (unsigned long long)binding.columns.size());
		}
		// One policy per table.
		Put<QuackapiRowAccessBinding>(
		    bindings, {binding.table_name, policy->name, binding.columns}, binding.table_name, or_replace,
		    [&](const auto &other) { return StringUtil::CIEquals(other.table_name, binding.table_name); },
		    [&](const auto &other) {
			    if (other.policy_name != policy->name) {
				    throw InvalidInputException(
				        "Table \"%s\" already has row access policy \"%s\" — DROP it first or use OR REPLACE",
				        binding.table_name, other.policy_name);
			    }
		    });
	});
}

void QuackapiState::Add(const QuackapiMaskingBinding &binding, bool or_replace) {
	Change<QuackapiMaskingBinding>([&](vector<QuackapiMaskingBinding> &bindings) {
		const auto policies = Registry<QuackapiMaskingPolicy>().Now();
		auto policy = QuackapiFindNamed(*policies, binding.policy_name);
		if (policy == policies->end()) {
			throw InvalidInputException("Masking policy \"%s\" does not exist", binding.policy_name);
		}
		Put<QuackapiMaskingBinding>(
		    bindings, {binding.table_name, binding.column_name, policy->name},
		    binding.table_name + "." + binding.column_name, or_replace,
		    [&](const auto &other) {
			    return StringUtil::CIEquals(other.table_name, binding.table_name) &&
			           StringUtil::CIEquals(other.column_name, binding.column_name);
		    },
		    [&](const auto &other) {
			    if (other.policy_name != policy->name) {
				    throw InvalidInputException("Column \"%s\".\"%s\" already has masking policy \"%s\"",
				                                binding.table_name, binding.column_name, other.policy_name);
			    }
		    });
	});
}

void QuackapiState::Add(const QuackapiGraphqlTable &table, bool or_replace) {
	const string kind = table.is_route ? "route" : "table";
	Change<QuackapiGraphqlTable>([&](vector<QuackapiGraphqlTable> &tables) {
		Put(
		    tables, table, kind + " " + table.name, or_replace,
		    [&](const auto &other) {
			    return QuackapiSameName(other.name, table.name) && other.is_route == table.is_route;
		    },
		    [&](const auto &) {
			    throw InvalidInputException(
			        "GraphQL %s \"%s\" already registered — use CREATE OR REPLACE GRAPHQL FOR %s", kind, table.name,
			        StringUtil::Upper(kind));
		    });
	});
}

void QuackapiState::Add(const QuackapiGraphqlRelation &relation, bool or_replace) {
	Change<QuackapiGraphqlRelation>([&](vector<QuackapiGraphqlRelation> &relations) {
		Put(
		    relations, relation, relation.table + "." + relation.name, or_replace,
		    [&](const auto &other) {
			    return StringUtil::CIEquals(other.table, relation.table) && other.name == relation.name;
		    },
		    [&](const auto &) {
			    throw InvalidInputException(
			        "GraphQL relation \"%s\" on \"%s\" already exists — use CREATE OR REPLACE GRAPHQL RELATION",
			        relation.name, relation.table);
		    });
	});
}

namespace {

string NormalizeGraphqlMountPath(const string &path) {
	string p = path;
	while (p.size() > 1 && p.back() == '/') {
		p.pop_back();
	}
	return p;
}

bool IsReservedGraphqlPath(const string &path) {
	return path == "/graphql" || path == "/graphql/schema" || path == "/graphql/schema.graphql";
}

} // namespace

void QuackapiState::Add(const QuackapiGraphqlRoute &route_in, bool or_replace) {
	if (route_in.name.empty()) {
		throw InvalidInputException("CREATE GRAPHQL ROUTE expects a non-empty name");
	}
	if (route_in.path.empty() || route_in.path[0] != '/') {
		throw InvalidInputException("CREATE GRAPHQL ROUTE path must be absolute (start with '/')");
	}
	if (route_in.tables.empty()) {
		throw InvalidInputException("CREATE GRAPHQL ROUTE requires FROM <table> [, …]");
	}
	QuackapiGraphqlRoute route = route_in;
	route.path = NormalizeGraphqlMountPath(route.path);
	route.method = StringUtil::Upper(route.method);
	if (route.method != "POST") {
		throw InvalidInputException("CREATE GRAPHQL ROUTE only supports POST (got %s)", route.method);
	}
	if (IsReservedGraphqlPath(route.path)) {
		throw InvalidInputException("CREATE GRAPHQL ROUTE path \"%s\" is reserved for the built-in GraphQL endpoint",
		                            route.path);
	}

	auto collide = [](const string &schema_owner, const string &path) {
		return path == schema_owner + "/schema" || path == schema_owner + "/schema.graphql";
	};
	Change<QuackapiGraphqlRoute>([&](vector<QuackapiGraphqlRoute> &routes) {
		for (auto &existing : routes) {
			if (QuackapiSameName(existing.name, route.name)) {
				continue; // handled below by name match
			}
			if (existing.path == route.path) {
				throw InvalidInputException("GraphQL route path \"%s\" already used by route \"%s\"", route.path,
				                            existing.name);
			}
			if (collide(existing.path, route.path) || collide(route.path, existing.path)) {
				throw InvalidInputException("GraphQL route path \"%s\" collides with schema URL of route \"%s\"",
				                            route.path, existing.name);
			}
		}
		QuackapiPutNamed(routes, route, or_replace);
	});
}

bool QuackapiState::GetGraphqlRoute(const string &path, QuackapiGraphqlRoute &out) {
	const auto routes = All<QuackapiGraphqlRoute>();
	for (auto &route : *routes) {
		if (route.path == path) {
			out = route;
			return true;
		}
	}
	return false;
}

shared_ptr<const GraphqlSchema> QuackapiState::FindGraphqlSchema(const string &key, const QuackapiCatalogStamp &stamp) {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	auto found = graphql_schemas.find(key);
	return found != graphql_schemas.end() && found->second.first == stamp ? found->second.second : nullptr;
}

void QuackapiState::KeepGraphqlSchema(const string &key, const QuackapiCatalogStamp &stamp,
                                      shared_ptr<const GraphqlSchema> schema) {
	constexpr idx_t MAX_SCHEMAS = 256;
	if (!stamp.valid) {
		return;
	}
	std::lock_guard<std::mutex> lock(graphql_mutex);
	if (graphql_schemas.size() >= MAX_SCHEMAS) {
		graphql_schemas.clear();
	}
	graphql_schemas[key] = {stamp, std::move(schema)};
}

} // namespace duckdb
