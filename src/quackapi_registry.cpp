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

// Every noun a statement creates is kept in a vector of entries with a `name`. The caller holds
// the mutex of the vector it passes.

//! The exact name first: a restored file can hold names that differ only in case.
template <class ENTRY>
typename vector<ENTRY>::iterator FindNamed(vector<ENTRY> &entries, const string &name) {
	auto exact = std::find_if(entries.begin(), entries.end(), [&](const ENTRY &entry) { return entry.name == name; });
	return exact != entries.end() ? exact : std::find_if(entries.begin(), entries.end(), [&](const ENTRY &entry) {
		return QuackapiSameName(entry.name, name);
	});
}

//! Adds an entry, or replaces the one with its name, which keeps its spelling: jobs, bindings and usage go by it.
//! `noun` is as in CREATE OR REPLACE <noun>.
template <class ENTRY>
void PutNamed(vector<ENTRY> &entries, const ENTRY &entry, bool or_replace, const char *title, const char *noun) {
	auto existing = FindNamed(entries, entry.name);
	or_replace = QuackapiMayReplace(typeid(ENTRY), entry.name, existing != entries.end(), or_replace);
	if (existing == entries.end()) {
		entries.push_back(entry);
		return;
	}
	if (!or_replace) {
		throw InvalidInputException("%s \"%s\" already exists — use CREATE OR REPLACE %s", title, entry.name, noun);
	}
	auto name = existing->name;
	*existing = entry;
	existing->name = std::move(name);
}

template <class ENTRY>
bool DropNamed(vector<ENTRY> &entries, const string &name) {
	auto existing = FindNamed(entries, name);
	if (existing == entries.end()) {
		return false;
	}
	entries.erase(existing);
	return true;
}

template <class ENTRY>
bool GetNamed(vector<ENTRY> &entries, const string &name, ENTRY &out) {
	auto existing = FindNamed(entries, name);
	if (existing == entries.end()) {
		return false;
	}
	out = *existing;
	return true;
}

//! Drops the bindings of a policy that no longer exists.
template <class BINDING>
void DropBindingsOf(vector<BINDING> &bindings, const string &policy_name) {
	bindings.erase(std::remove_if(bindings.begin(), bindings.end(),
	                              [&](const BINDING &binding) { return binding.policy_name == policy_name; }),
	               bindings.end());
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
	return staging ? *staging->copy.state : Live(db);
}

QuackapiState &QuackapiState::Live(DatabaseInstance &db) {
	auto state = db.GetObjectCache().GetOrCreate<QuackapiState>(CACHE_KEY);
	if (!state) {
		throw InternalException("quackapi: failed to create extension state");
	}
	return *state;
}

//! Reads a registry on behalf of a request that may have started before the last reload.
template <class READ>
static auto ReadForRequest(QuackapiState &state, READ read) {
	auto now = read(state);
	auto old = QuackapiRequestDefinitions::Old(state);
	return old ? read(*old) : now;
}

void QuackapiState::CopyDefinitions(QuackapiState &from) {
	std::scoped_lock locks(from.auths_mutex, from.policies_mutex, from.error_handlers_mutex, from.mounts_mutex,
	                       from.groups_mutex, from.queues_mutex, from.webhooks_mutex, from.hooks_mutex,
	                       from.graphql_mutex, from.streams_mutex, from.statics_mutex, from.routes_mutex);
	auto copy = [](std::mutex &mutex, auto &to, const auto &what) {
		std::lock_guard<std::mutex> lock(mutex);
		to = what;
	};
	{
		std::lock_guard<std::mutex> lock(auths_mutex);
		auths = from.auths;
		auth_versions = from.auth_versions;
		last_auth_version = MaxValue(last_auth_version, from.last_auth_version);
	}
	{
		std::lock_guard<std::mutex> lock(policies_mutex);
		row_access_policies = from.row_access_policies;
		row_access_bindings = from.row_access_bindings;
		masking_policies = from.masking_policies;
		masking_bindings = from.masking_bindings;
	}
	{
		std::lock_guard<std::mutex> lock(graphql_mutex);
		graphql_tables = from.graphql_tables;
		graphql_relations = from.graphql_relations;
		graphql_routes = from.graphql_routes;
	}
	{
		std::lock_guard<std::mutex> lock(statics_mutex);
		live_statics = from.live_statics;
		closed_statics = from.closed_statics;
	}
	{
		std::lock_guard<std::mutex> lock(streams_mutex);
		streams = from.streams;
		PublishStreams();
	}
	copy(error_handlers_mutex, error_handlers, from.error_handlers);
	copy(mounts_mutex, mounts, from.mounts);
	copy(groups_mutex, groups, from.groups);
	lanes.Set(from.lanes.Snapshot());
	copy(queues_mutex, queues, from.queues);
	copy(webhooks_mutex, webhooks, from.webhooks);
	copy(hooks_mutex, hooks, from.hooks);
	{
		std::lock_guard<std::mutex> lock(routes_mutex);
		routes = from.routes;
		PublishRoutes();
	}
	described_version = MaxValue<idx_t>(described_version, from.described_version) + 1;
}

void QuackapiState::KeepAuthVersion(const string &name, QuackapiState &from) {
	const auto version = from.AuthVersion(name);
	std::lock_guard<std::mutex> lock(auths_mutex);
	auth_versions[name] = version;
}

void QuackapiState::KeepMountTargets(const string &name, QuackapiState &from) {
	QuackapiMount known;
	{
		std::lock_guard<std::mutex> lock(from.mounts_mutex);
		if (!GetNamed(from.mounts, name, known)) {
			return;
		}
	}
	std::lock_guard<std::mutex> lock(mounts_mutex);
	auto mount = FindNamed(mounts, name);
	if (mount != mounts.end()) {
		mount->targets = known.targets;
	}
}

void QuackapiState::PublishRoutes() {
	// Caller holds routes_mutex.
	routes_live = make_shared_ptr<const vector<QuackapiRoute>>(routes);
}

void QuackapiState::PublishStreams() {
	// Caller holds streams_mutex.
	streams_live = make_shared_ptr<const vector<QuackapiStream>>(streams);
}

void QuackapiState::AddRoute(const QuackapiRoute &route, bool or_replace) {
	AddRoutes({route}, or_replace);
}

void QuackapiState::AddRoutes(const vector<QuackapiRoute> &new_routes, bool or_replace) {
	{
		std::lock_guard<std::mutex> lock(routes_mutex);
		AddRoutesInternal(routes, new_routes, or_replace);
	}
	TellServers({}, new_routes);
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

void QuackapiState::AddTableApi(const string &table, const vector<QuackapiRoute> &new_routes, bool or_replace) {
	vector<string> dropped;
	{
		std::lock_guard<std::mutex> lock(routes_mutex);
		auto proposed = routes;
		auto existing = std::find_if(routes.begin(), routes.end(),
		                             [&](const QuackapiRoute &route) { return IsTableApiRoute(route, table); });
		or_replace = QuackapiMayReplace(typeid(QuackapiTableApi), table, existing != routes.end(), or_replace);
		if (or_replace) {
			dropped = EraseTableApi(proposed, table);
		} else if (existing != routes.end()) {
			throw InvalidInputException(
			    "Table \"%s\" already has an API, with %s %s, and can have only one. CREATE OR REPLACE API FOR TABLE "
			    "takes its place. For a second one next to it, make a view of the table or write the routes yourself",
			    table, existing->method, existing->pattern);
		}
		// OR REPLACE replaces the table's own routes, which are gone by now, and never another one.
		for (auto &route : new_routes) {
			auto other = FindNamed(proposed, route.name);
			if (other == proposed.end()) {
				continue;
			}
			throw InvalidInputException(
			    "The API for table \"%s\" needs the route name \"%s\", which another route has: "
			    "%s %s. Drop that route, or create it under another name",
			    table, route.name, other->method, other->pattern);
		}
		AddRoutesInternal(std::move(proposed), new_routes, false);
	}
	TellServers(dropped, new_routes);
}

idx_t QuackapiState::DropTableApi(const string &table) {
	vector<string> dropped;
	{
		std::lock_guard<std::mutex> lock(routes_mutex);
		dropped = EraseTableApi(routes, table);
		PublishRoutes();
	}
	TellServers(dropped, {});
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

//! Routes that quackapi_serve registers by itself: /health and /healthz.
static bool IsBuiltInRoute(const QuackapiRoute &route) {
	return StringUtil::StartsWith(route.name, "__quackapi_");
}

//! Throws when another definition than `own` has the path of `entry`.
static void CheckPathIsFree(const vector<QuackapiRoute> &routes, const QuackapiRoute &route, const QuackapiRoute *own) {
	for (auto &other : routes) {
		if (&other != own && other.method == route.method && other.pattern == route.pattern) {
			throw InvalidInputException("Route path \"%s %s\" already used by route \"%s\"", route.method,
			                            route.pattern, other.name);
		}
	}
}
static void CheckPathIsFree(const vector<QuackapiRoute> &routes, const QuackapiRoute &route) {
	CheckPathIsFree(routes, route, &route);
}
static void CheckPathIsFree(const vector<QuackapiStream> &streams, const QuackapiStream &stream) {
	for (auto &other : streams) {
		if (&other != &stream && other.method == stream.method && other.pattern == stream.pattern) {
			throw InvalidInputException("Stream path \"%s %s\" already used by stream \"%s\"", stream.method,
			                            stream.pattern, other.name);
		}
	}
}
static void CheckPathIsFree(const vector<QuackapiStaticFolder> &folders, const QuackapiStaticFolder &folder) {
	for (auto &other : folders) {
		if (&other != &folder && other.prefix == folder.prefix) {
			throw InvalidInputException("Static folder \"%s\" already serves %s", other.name, other.prefix);
		}
	}
}

static void LongestPrefixFirst(vector<QuackapiStaticFolder> &folders) {
	std::sort(folders.begin(), folders.end(), [](const QuackapiStaticFolder &left, const QuackapiStaticFolder &right) {
		return left.prefix.size() > right.prefix.size();
	});
}

//! Called with routes_mutex held. No route becomes visible on failure.
void QuackapiState::AddRoutesInternal(vector<QuackapiRoute> proposed, const vector<QuackapiRoute> &new_routes,
                                      bool or_replace) {
	for (const auto &route : new_routes) {
		CheckAccess("Route", route.name, route.auth_optional, route.require_auth, route.require_scope);
		if (IsBuiltInRoute(route) && route.name != "__quackapi_health" && route.name != "__quackapi_healthz") {
			// It would give way to other routes and be left out when definitions are saved.
			throw InvalidInputException("Route \"%s\": names that start with __quackapi_ are reserved", route.name);
		}
		// A built-in route gives way to one of the user's, whichever comes first.
		auto same_path = [&](const QuackapiRoute &other) {
			return !QuackapiSameName(other.name, route.name) && other.method == route.method &&
			       other.pattern == route.pattern;
		};
		if (IsBuiltInRoute(route)) {
			if (std::any_of(proposed.begin(), proposed.end(), same_path)) {
				continue;
			}
		} else {
			proposed.erase(
			    std::remove_if(proposed.begin(), proposed.end(),
			                   [&](const QuackapiRoute &other) { return IsBuiltInRoute(other) && same_path(other); }),
			    proposed.end());
		}
		auto existing = FindNamed(proposed, route.name);
		CheckPathIsFree(proposed, route, existing == proposed.end() ? nullptr : &*existing);
		PutNamed(proposed, route, or_replace, "Route", "ROUTE");
	}
	routes = std::move(proposed);
	PublishRoutes();
	for (const auto &route : new_routes) {
		auto existing = FindNamed(routes, route.name);
		if (existing != routes.end()) {
			ClearRouteRateLimit(existing->name);
			response_cache.Clear(existing->name);
		}
	}
}

bool QuackapiState::DropRoute(const string &name) {
	string dropped;
	{
		std::lock_guard<std::mutex> lock(routes_mutex);
		auto existing = FindNamed(routes, name);
		if (existing == routes.end()) {
			return false;
		}
		dropped = existing->name;
		routes.erase(existing);
		PublishRoutes();
		ClearRouteRateLimit(dropped);
		response_cache.Clear(dropped);
	}
	TellServers({dropped}, {});
	return true;
}

vector<QuackapiRoute> QuackapiState::SnapshotRoutes() {
	auto live = LiveRoutes();
	return *live;
}

shared_ptr<const vector<QuackapiRoute>> QuackapiState::LiveRoutes() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.LiveRoutesNow(); });
}

shared_ptr<const vector<QuackapiRoute>> QuackapiState::LiveRoutesNow() {
	std::lock_guard<std::mutex> lock(routes_mutex);
	if (!routes_live) {
		PublishRoutes();
	}
	return routes_live;
}

void QuackapiState::AddStream(const QuackapiStream &stream, bool or_replace) {
	CheckAccess("Stream", stream.name, stream.auth_optional, stream.require_auth, stream.require_scope);
	std::lock_guard<std::mutex> lock(streams_mutex);
	auto proposed = streams;
	PutNamed(proposed, stream, or_replace, "Stream", "STREAM");
	CheckPathIsFree(proposed, *FindNamed(proposed, stream.name));
	streams = std::move(proposed);
	PublishStreams();
}

bool QuackapiState::DropStream(const string &name) {
	std::lock_guard<std::mutex> lock(streams_mutex);
	if (!DropNamed(streams, name)) {
		return false;
	}
	PublishStreams();
	return true;
}

vector<QuackapiStream> QuackapiState::SnapshotStreams() {
	auto live = LiveStreams();
	return *live;
}

shared_ptr<const vector<QuackapiStream>> QuackapiState::LiveStreams() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.LiveStreamsNow(); });
}

shared_ptr<const vector<QuackapiStream>> QuackapiState::LiveStreamsNow() {
	std::lock_guard<std::mutex> lock(streams_mutex);
	if (!streams_live) {
		PublishStreams();
	}
	return streams_live;
}

void QuackapiState::AddMount(const QuackapiMount &mount, bool or_replace) {
	CheckAccess("Mount", mount.name, mount.auth_optional, mount.require_auth, mount.require_scope);
	std::lock_guard<std::mutex> lock(mounts_mutex);
	for (auto &other : mounts) {
		if (other.path == mount.path && !StringUtil::CIEquals(other.name, mount.name)) {
			throw InvalidInputException("Path \"%s\" already belongs to mount \"%s\"", mount.path, other.name);
		}
	}
	auto added = mount;
	added.targets = make_shared_ptr<QuackapiMountTargets>(mount.target);
	PutNamed(mounts, added, or_replace, "Mount", "MOUNT");
}

bool QuackapiState::DropMount(const string &name) {
	std::lock_guard<std::mutex> lock(mounts_mutex);
	return DropNamed(mounts, name);
}

bool QuackapiState::FindMount(const string &path, QuackapiMount &out) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.FindMountNow(path, out); });
}

bool QuackapiState::FindMountNow(const string &path, QuackapiMount &out) {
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
	std::lock_guard<std::mutex> lock(mounts_mutex);
	const QuackapiMount *best = nullptr;
	for (auto &mount : mounts) {
		if (QuackapiMountCovers(mount, plain) && (!best || mount.path.size() > best->path.size())) {
			best = &mount;
		}
	}
	if (!best || !QuackapiMountCovers(*best, path)) {
		return false;
	}
	// The server behind may ignore case, so another spelling of a longer mount's path goes nowhere.
	for (auto &mount : mounts) {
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

vector<QuackapiMount> QuackapiState::SnapshotMounts() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.SnapshotMountsNow(); });
}

vector<QuackapiMount> QuackapiState::SnapshotMountsNow() {
	std::lock_guard<std::mutex> lock(mounts_mutex);
	return mounts;
}

void QuackapiState::AddErrorHandler(const QuackapiErrorHandler &handler, bool or_replace) {
	std::lock_guard<std::mutex> lock(error_handlers_mutex);
	PutNamed(error_handlers, handler, or_replace, "Error handler for", "ERROR HANDLER");
	++described_version;
}

bool QuackapiState::DropErrorHandler(const string &name) {
	std::lock_guard<std::mutex> lock(error_handlers_mutex);
	const bool found = DropNamed(error_handlers, name);
	++described_version;
	return found;
}

bool QuackapiState::FindErrorHandler(int status, QuackapiErrorHandler &out) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.FindErrorHandlerNow(status, out); });
}

bool QuackapiState::FindErrorHandlerNow(int status, QuackapiErrorHandler &out) {
	std::lock_guard<std::mutex> lock(error_handlers_mutex);
	return !error_handlers.empty() &&
	       (GetNamed(error_handlers, std::to_string(status), out) ||
	        GetNamed(error_handlers, std::to_string(status / 100) + "XX", out) || GetNamed(error_handlers, "ANY", out));
}

vector<QuackapiErrorHandler> QuackapiState::SnapshotErrorHandlers() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.SnapshotErrorHandlersNow(); });
}

vector<QuackapiErrorHandler> QuackapiState::SnapshotErrorHandlersNow() {
	std::lock_guard<std::mutex> lock(error_handlers_mutex);
	return error_handlers;
}

void QuackapiState::AddStatic(const QuackapiStaticFolder &folder, bool or_replace) {
	CheckAccess("Static folder", folder.name, false, folder.require_auth, folder.require_scope);
	std::lock_guard<std::mutex> lock(statics_mutex);
	auto folders = *live_statics;
	PutNamed(folders, folder, or_replace, "Static folder", "STATIC");
	CheckPathIsFree(folders, *FindNamed(folders, folder.name));
	LongestPrefixFirst(folders);
	closed_statics.erase(folder.name);
	live_statics = make_shared_ptr<vector<QuackapiStaticFolder>>(std::move(folders));
}

void QuackapiState::CloseStatic(const string &name) {
	std::lock_guard<std::mutex> lock(statics_mutex);
	closed_statics.insert(name);
}

bool QuackapiState::StaticIsClosed(const string &name) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.StaticIsClosedNow(name); });
}

bool QuackapiState::StaticIsClosedNow(const string &name) {
	std::lock_guard<std::mutex> lock(statics_mutex);
	return closed_statics.count(name) > 0;
}

bool QuackapiState::DropStatic(const string &name) {
	std::lock_guard<std::mutex> lock(statics_mutex);
	auto folders = *live_statics;
	if (!DropNamed(folders, name)) {
		return false;
	}
	live_statics = make_shared_ptr<vector<QuackapiStaticFolder>>(std::move(folders));
	return true;
}

shared_ptr<const vector<QuackapiStaticFolder>> QuackapiState::LiveStatics() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.LiveStaticsNow(); });
}

shared_ptr<const vector<QuackapiStaticFolder>> QuackapiState::LiveStaticsNow() {
	std::lock_guard<std::mutex> lock(statics_mutex);
	return live_statics;
}

void QuackapiState::AddHook(const QuackapiHook &hook, bool or_replace) {
	std::lock_guard<std::mutex> lock(hooks_mutex);
	PutNamed(hooks, hook, or_replace, "Hook", "HOOK");
}

bool QuackapiState::DropHook(const string &name) {
	std::lock_guard<std::mutex> lock(hooks_mutex);
	return DropNamed(hooks, name);
}

vector<QuackapiHook> QuackapiState::SnapshotHooks() {
	std::lock_guard<std::mutex> lock(hooks_mutex);
	return hooks;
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
	std::scoped_lock lock(groups_mutex, routes_mutex, streams_mutex, statics_mutex);
	auto new_groups = groups;
	PutNamed(new_groups, group, or_replace, "Group", "GROUP");
	auto old_group = FindNamed(groups, group.name);
	const auto before = old_group == groups.end() ? nullptr : &*old_group;
	auto &after = *FindNamed(new_groups, group.name);

	auto new_routes = routes;
	auto new_streams = streams;
	auto new_statics = *live_statics;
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
		auto &route = *FindNamed(new_routes, name);
		new_routes.erase(
		    std::remove_if(new_routes.begin(), new_routes.end(),
		                   [&, method = route.method, pattern = route.pattern](const QuackapiRoute &other) {
			                   return IsBuiltInRoute(other) && other.method == method && other.pattern == pattern;
		                   }),
		    new_routes.end());
		CheckPathIsFree(new_routes, *FindNamed(new_routes, name));
	}
	for (auto &name : changed_streams) {
		CheckPathIsFree(new_streams, *FindNamed(new_streams, name));
	}
	for (auto &name : changed_statics) {
		CheckPathIsFree(new_statics, *FindNamed(new_statics, name));
	}
	groups = std::move(new_groups);
	if (!changed_routes.empty()) {
		routes = std::move(new_routes);
		PublishRoutes();
		for (auto &name : changed_routes) {
			response_cache.Clear(name);
		}
	}
	if (!changed_streams.empty()) {
		streams = std::move(new_streams);
		PublishStreams();
	}
	if (!changed_statics.empty()) {
		LongestPrefixFirst(new_statics);
		live_statics = make_shared_ptr<vector<QuackapiStaticFolder>>(std::move(new_statics));
	}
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
	add(*LiveStatics());
	return names;
}

bool QuackapiState::DropGroup(const string &name) {
	std::lock_guard<std::mutex> lock(groups_mutex);
	return DropNamed(groups, name);
}

bool QuackapiState::GetGroup(const string &name, QuackapiGroup &out) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.GetGroupNow(name, out); });
}

bool QuackapiState::GetGroupNow(const string &name, QuackapiGroup &out) {
	std::lock_guard<std::mutex> lock(groups_mutex);
	return GetNamed(groups, name, out);
}

vector<QuackapiGroup> QuackapiState::SnapshotGroups() {
	std::lock_guard<std::mutex> lock(groups_mutex);
	return groups;
}

void QuackapiState::AddAuth(const QuackapiAuth &auth, bool or_replace) {
	std::lock_guard<std::mutex> lock(auths_mutex);
	// Match REQUIRE / GetAuth: scheme names are case-insensitive.
	const bool exists = std::any_of(auths.begin(), auths.end(), [&](const QuackapiAuth &other) {
		return StringUtil::CIEquals(other.name, auth.name);
	});
	or_replace = QuackapiMayReplace(typeid(QuackapiAuth), auth.name, exists, or_replace);
	for (auto it = auths.begin(); it != auths.end(); ++it) {
		if (StringUtil::CIEquals(it->name, auth.name)) {
			if (!or_replace) {
				throw InvalidInputException("Auth \"%s\" already exists — use CREATE OR REPLACE AUTH", auth.name);
			}
			const string old_name = it->name;
			const auto old_kind = it->kind;
			// Hashed API keys must not outlive an API_KEY scheme (OR REPLACE to JWT
			// used to leave keys that resurrected after OR REPLACE back to API_KEY).
			if (old_kind == QuackapiAuthKind::API_KEY && auth.kind != QuackapiAuthKind::API_KEY) {
				api_keys.RemoveScheme(old_name);
			} else if (old_name != auth.name) {
				// Preserve keys across casing-only renames of the same API_KEY scheme.
				api_keys.RenameScheme(old_name, auth.name);
			}
			*it = auth;
			auth_versions[auth.name] = ++last_auth_version;
			++described_version;
			return;
		}
	}
	auths.push_back(auth);
	auth_versions[auth.name] = ++last_auth_version;
	++described_version;
}

idx_t QuackapiState::AuthVersion(const string &name) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.AuthVersionNow(name); });
}

idx_t QuackapiState::AuthVersionNow(const string &name) {
	std::lock_guard<std::mutex> lock(auths_mutex);
	auto version = auth_versions.find(name);
	return version == auth_versions.end() ? 0 : version->second;
}

bool QuackapiState::DropAuth(const string &name) {
	std::lock_guard<std::mutex> lock(auths_mutex);
	bool found = false;
	string dropped_name;
	for (auto it = auths.begin(); it != auths.end(); ++it) {
		if (StringUtil::CIEquals(it->name, name)) {
			dropped_name = it->name;
			auths.erase(it);
			auth_versions.erase(name);
			++described_version;
			found = true;
			break;
		}
	}
	if (found) {
		// Drop associated API keys so hashes cannot outlive their scheme.
		// Case-insensitive: DROP AUTH site must clear keys for CREATE AUTH Site.
		api_keys.RemoveScheme(dropped_name);
	}
	return found;
}

bool QuackapiState::GetAuth(const string &name, QuackapiAuth &out) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.GetAuthNow(name, out); });
}

bool QuackapiState::GetAuthNow(const string &name, QuackapiAuth &out) {
	std::lock_guard<std::mutex> lock(auths_mutex);
	// Case-insensitive lookup: REQUIRE <scheme> must resolve regardless of the
	// case used at CREATE AUTH time or in the route DDL — a mismatch here must
	// never surface as a 500 (fuzz catalog P1 "wrong-case REQUIRE name").
	for (auto &auth : auths) {
		if (StringUtil::CIEquals(auth.name, name)) {
			out = auth;
			return true;
		}
	}
	return false;
}

vector<QuackapiAuth> QuackapiState::SnapshotAuths() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.SnapshotAuthsNow(); });
}

vector<QuackapiAuth> QuackapiState::SnapshotAuthsNow() {
	std::lock_guard<std::mutex> lock(auths_mutex);
	return auths;
}

void QuackapiState::AddApiKey(QuackapiApiKeyEntry &entry) {
	// The scheme must still exist when the key goes in, or the key would outlive it.
	std::lock_guard<std::mutex> lock(auths_mutex);
	for (auto &auth : auths) {
		if (!StringUtil::CIEquals(auth.name, entry.auth_name)) {
			continue;
		}
		if (auth.kind != QuackapiAuthKind::API_KEY) {
			throw InvalidInputException("Auth \"%s\" is not an API_KEY scheme", entry.auth_name);
		}
		entry.auth_name = auth.name;
		api_keys.Add(entry);
		if (entry.quota_period != QuackapiQuotaPeriod::NONE) {
			++described_version;
		}
		return;
	}
	throw InvalidInputException("Auth \"%s\" does not exist", entry.auth_name);
}

void QuackapiState::AddQueue(const QuackapiQueue &queue, bool or_replace) {
	std::lock_guard<std::mutex> lock(queues_mutex);
	PutNamed(queues, queue, or_replace, "Queue", "QUEUE");
}

bool QuackapiState::DropQueue(const string &name) {
	std::lock_guard<std::mutex> lock(queues_mutex);
	return DropNamed(queues, name);
}

bool QuackapiState::GetQueue(const string &name, QuackapiQueue &out) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.GetQueueNow(name, out); });
}

bool QuackapiState::GetQueueNow(const string &name, QuackapiQueue &out) {
	std::lock_guard<std::mutex> lock(queues_mutex);
	return GetNamed(queues, name, out);
}

vector<QuackapiQueue> QuackapiState::SnapshotQueues() {
	std::lock_guard<std::mutex> lock(queues_mutex);
	return queues;
}

void QuackapiState::AddWebhook(const QuackapiWebhook &webhook, bool or_replace) {
	std::lock_guard<std::mutex> lock(webhooks_mutex);
	PutNamed(webhooks, webhook, or_replace, "Webhook", "WEBHOOK");
}

bool QuackapiState::DropWebhook(const string &name) {
	std::lock_guard<std::mutex> lock(webhooks_mutex);
	return DropNamed(webhooks, name);
}

bool QuackapiState::GetWebhook(const string &name, QuackapiWebhook &out) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.GetWebhookNow(name, out); });
}

bool QuackapiState::GetWebhookNow(const string &name, QuackapiWebhook &out) {
	std::lock_guard<std::mutex> lock(webhooks_mutex);
	return GetNamed(webhooks, name, out);
}

vector<QuackapiWebhook> QuackapiState::SnapshotWebhooks() {
	std::lock_guard<std::mutex> lock(webhooks_mutex);
	return webhooks;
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
	return ReadForRequest(*this, [](QuackapiState &state) { return state.described_version.load(); });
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

void QuackapiState::AddRowAccessPolicy(const QuackapiRowAccessPolicy &policy, bool or_replace) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	const bool is_new = FindNamed(row_access_policies, policy.name) == row_access_policies.end();
	if (is_new && FindNamed(masking_policies, policy.name) != masking_policies.end()) {
		throw InvalidInputException("Policy name \"%s\" is already used by a masking policy", policy.name);
	}
	for (auto &binding : row_access_bindings) {
		if (or_replace && QuackapiSameName(binding.policy_name, policy.name) &&
		    binding.columns.size() != policy.arg_columns.size()) {
			throw InvalidInputException("Row access policy \"%s\" is bound to %d column(s) of \"%s\", so it cannot be "
			                            "replaced by one with %d: ALTER TABLE ... DROP ROW ACCESS POLICY first",
			                            policy.name, binding.columns.size(), binding.table_name,
			                            policy.arg_columns.size());
		}
	}
	PutNamed(row_access_policies, policy, or_replace, "Row access policy", "ROW ACCESS POLICY");
}

bool QuackapiState::DropRowAccessPolicy(const string &name) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	auto existing = FindNamed(row_access_policies, name);
	if (existing == row_access_policies.end()) {
		return false;
	}
	const auto dropped = existing->name;
	row_access_policies.erase(existing);
	DropBindingsOf(row_access_bindings, dropped);
	return true;
}

bool QuackapiState::GetRowAccessPolicy(const string &name, QuackapiRowAccessPolicy &out) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.GetRowAccessPolicyNow(name, out); });
}

bool QuackapiState::GetRowAccessPolicyNow(const string &name, QuackapiRowAccessPolicy &out) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	return GetNamed(row_access_policies, name, out);
}

vector<QuackapiRowAccessPolicy> QuackapiState::SnapshotRowAccessPolicies() {
	std::lock_guard<std::mutex> lock(policies_mutex);
	return row_access_policies;
}

void QuackapiState::AddMaskingPolicy(const QuackapiMaskingPolicy &policy, bool or_replace) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	const bool is_new = FindNamed(masking_policies, policy.name) == masking_policies.end();
	if (is_new && FindNamed(row_access_policies, policy.name) != row_access_policies.end()) {
		throw InvalidInputException("Policy name \"%s\" is already used by a row access policy", policy.name);
	}
	PutNamed(masking_policies, policy, or_replace, "Masking policy", "MASKING POLICY");
}

bool QuackapiState::DropMaskingPolicy(const string &name) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	auto existing = FindNamed(masking_policies, name);
	if (existing == masking_policies.end()) {
		return false;
	}
	const auto dropped = existing->name;
	masking_policies.erase(existing);
	DropBindingsOf(masking_bindings, dropped);
	return true;
}

bool QuackapiState::GetMaskingPolicy(const string &name, QuackapiMaskingPolicy &out) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.GetMaskingPolicyNow(name, out); });
}

bool QuackapiState::GetMaskingPolicyNow(const string &name, QuackapiMaskingPolicy &out) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	return GetNamed(masking_policies, name, out);
}

vector<QuackapiMaskingPolicy> QuackapiState::SnapshotMaskingPolicies() {
	std::lock_guard<std::mutex> lock(policies_mutex);
	return masking_policies;
}

void QuackapiState::BindRowAccessPolicy(const QuackapiRowAccessBinding &binding, bool or_replace) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	auto pol = FindNamed(row_access_policies, binding.policy_name);
	if (pol == row_access_policies.end()) {
		throw InvalidInputException("Row access policy \"%s\" does not exist", binding.policy_name);
	}
	if (binding.columns.size() != pol->arg_columns.size()) {
		throw InvalidInputException("Row access policy \"%s\" expects %llu column(s), got %llu", binding.policy_name,
		                            (unsigned long long)pol->arg_columns.size(),
		                            (unsigned long long)binding.columns.size());
	}
	const bool exists =
	    std::any_of(row_access_bindings.begin(), row_access_bindings.end(), [&](const QuackapiRowAccessBinding &other) {
		    return StringUtil::CIEquals(other.table_name, binding.table_name);
	    });
	or_replace = QuackapiMayReplace(typeid(QuackapiRowAccessBinding), binding.table_name, exists, or_replace);
	// One RAP per table (replace same policy name, or or_replace any).
	for (auto it = row_access_bindings.begin(); it != row_access_bindings.end(); ++it) {
		if (StringUtil::Lower(it->table_name) == StringUtil::Lower(binding.table_name)) {
			if (it->policy_name == pol->name || or_replace) {
				*it = binding;
				it->policy_name = pol->name;
				return;
			}
			throw InvalidInputException(
			    "Table \"%s\" already has row access policy \"%s\" — DROP it first or use OR REPLACE",
			    binding.table_name, it->policy_name);
		}
	}
	row_access_bindings.push_back(binding);
	row_access_bindings.back().policy_name = pol->name;
}

bool QuackapiState::UnbindRowAccessPolicy(const string &table_name, const string &policy_name) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	for (auto it = row_access_bindings.begin(); it != row_access_bindings.end(); ++it) {
		if (StringUtil::Lower(it->table_name) == StringUtil::Lower(table_name) &&
		    (policy_name.empty() || QuackapiSameName(it->policy_name, policy_name))) {
			row_access_bindings.erase(it);
			return true;
		}
	}
	return false;
}

vector<QuackapiRowAccessBinding> QuackapiState::SnapshotRowAccessBindings() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.SnapshotRowAccessBindingsNow(); });
}

vector<QuackapiRowAccessBinding> QuackapiState::SnapshotRowAccessBindingsNow() {
	std::lock_guard<std::mutex> lock(policies_mutex);
	return row_access_bindings;
}

void QuackapiState::BindMaskingPolicy(const QuackapiMaskingBinding &binding, bool or_replace) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	auto policy = FindNamed(masking_policies, binding.policy_name);
	if (policy == masking_policies.end()) {
		throw InvalidInputException("Masking policy \"%s\" does not exist", binding.policy_name);
	}
	const bool exists =
	    std::any_of(masking_bindings.begin(), masking_bindings.end(), [&](const QuackapiMaskingBinding &other) {
		    return StringUtil::CIEquals(other.table_name, binding.table_name) &&
		           StringUtil::CIEquals(other.column_name, binding.column_name);
	    });
	or_replace = QuackapiMayReplace(typeid(QuackapiMaskingBinding), binding.table_name + "." + binding.column_name,
	                                exists, or_replace);
	for (auto it = masking_bindings.begin(); it != masking_bindings.end(); ++it) {
		if (StringUtil::Lower(it->table_name) == StringUtil::Lower(binding.table_name) &&
		    StringUtil::Lower(it->column_name) == StringUtil::Lower(binding.column_name)) {
			if (!or_replace && it->policy_name != policy->name) {
				throw InvalidInputException("Column \"%s\".\"%s\" already has masking policy \"%s\"",
				                            binding.table_name, binding.column_name, it->policy_name);
			}
			*it = binding;
			it->policy_name = policy->name;
			return;
		}
	}
	masking_bindings.push_back(binding);
	masking_bindings.back().policy_name = policy->name;
}

bool QuackapiState::UnbindMaskingPolicy(const string &table_name, const string &column_name) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	for (auto it = masking_bindings.begin(); it != masking_bindings.end(); ++it) {
		if (StringUtil::Lower(it->table_name) == StringUtil::Lower(table_name) &&
		    StringUtil::Lower(it->column_name) == StringUtil::Lower(column_name)) {
			masking_bindings.erase(it);
			return true;
		}
	}
	return false;
}

vector<QuackapiMaskingBinding> QuackapiState::SnapshotMaskingBindings() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.SnapshotMaskingBindingsNow(); });
}

vector<QuackapiMaskingBinding> QuackapiState::SnapshotMaskingBindingsNow() {
	std::lock_guard<std::mutex> lock(policies_mutex);
	return masking_bindings;
}

void QuackapiState::AddGraphqlTable(const QuackapiGraphqlTable &table, bool or_replace) {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	const bool exists =
	    std::any_of(graphql_tables.begin(), graphql_tables.end(), [&](const QuackapiGraphqlTable &other) {
		    return QuackapiSameName(other.name, table.name) && other.is_route == table.is_route;
	    });
	or_replace = QuackapiMayReplace(typeid(QuackapiGraphqlTable), (table.is_route ? "route " : "table ") + table.name,
	                                exists, or_replace);
	for (auto &existing : graphql_tables) {
		if (QuackapiSameName(existing.name, table.name) && existing.is_route == table.is_route) {
			if (!or_replace) {
				const string kind = table.is_route ? "route" : "table";
				throw InvalidInputException(
				    "GraphQL %s \"%s\" already registered — use CREATE OR REPLACE GRAPHQL FOR %s", kind, table.name,
				    StringUtil::Upper(kind));
			}
			existing = table;
			return;
		}
	}
	graphql_tables.push_back(table);
}

bool QuackapiState::DropGraphqlTable(const string &name, bool is_route) {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	for (auto it = graphql_tables.begin(); it != graphql_tables.end(); ++it) {
		if (QuackapiSameName(it->name, name) && it->is_route == is_route) {
			graphql_tables.erase(it);
			return true;
		}
	}
	return false;
}

void QuackapiState::ClearGraphqlTables() {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	graphql_tables.clear();
}

vector<QuackapiGraphqlTable> QuackapiState::SnapshotGraphqlTables() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.SnapshotGraphqlTablesNow(); });
}

vector<QuackapiGraphqlTable> QuackapiState::SnapshotGraphqlTablesNow() {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	auto out = graphql_tables;
	std::sort(out.begin(), out.end(),
	          [](const QuackapiGraphqlTable &a, const QuackapiGraphqlTable &b) { return a.name < b.name; });
	return out;
}

void QuackapiState::AddGraphqlRelation(const QuackapiGraphqlRelation &relation, bool or_replace) {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	const bool exists =
	    std::any_of(graphql_relations.begin(), graphql_relations.end(), [&](const QuackapiGraphqlRelation &other) {
		    return StringUtil::CIEquals(other.table, relation.table) && other.name == relation.name;
	    });
	or_replace =
	    QuackapiMayReplace(typeid(QuackapiGraphqlRelation), relation.table + "." + relation.name, exists, or_replace);
	for (auto &existing : graphql_relations) {
		if (StringUtil::CIEquals(existing.table, relation.table) && existing.name == relation.name) {
			if (!or_replace) {
				throw InvalidInputException(
				    "GraphQL relation \"%s\" on \"%s\" already exists — use CREATE OR REPLACE GRAPHQL RELATION",
				    relation.name, relation.table);
			}
			existing = relation;
			return;
		}
	}
	graphql_relations.push_back(relation);
}

bool QuackapiState::DropGraphqlRelation(const string &table, const string &name) {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	for (auto it = graphql_relations.begin(); it != graphql_relations.end(); ++it) {
		if (StringUtil::CIEquals(it->table, table) && it->name == name) {
			graphql_relations.erase(it);
			return true;
		}
	}
	return false;
}

vector<QuackapiGraphqlRelation> QuackapiState::SnapshotGraphqlRelations() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.SnapshotGraphqlRelationsNow(); });
}

vector<QuackapiGraphqlRelation> QuackapiState::SnapshotGraphqlRelationsNow() {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	return graphql_relations;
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

void QuackapiState::AddGraphqlRoute(const QuackapiGraphqlRoute &route_in, bool or_replace) {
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

	std::lock_guard<std::mutex> lock(graphql_mutex);
	for (auto &existing : graphql_routes) {
		if (QuackapiSameName(existing.name, route.name)) {
			continue; // handled below by name match
		}
		if (existing.path == route.path) {
			throw InvalidInputException("GraphQL route path \"%s\" already used by route \"%s\"", route.path,
			                            existing.name);
		}
		auto collide = [](const string &schema_owner, const string &path) {
			return path == schema_owner + "/schema" || path == schema_owner + "/schema.graphql";
		};
		if (collide(existing.path, route.path) || collide(route.path, existing.path)) {
			throw InvalidInputException("GraphQL route path \"%s\" collides with schema URL of route \"%s\"",
			                            route.path, existing.name);
		}
	}
	PutNamed(graphql_routes, route, or_replace, "GraphQL route", "GRAPHQL ROUTE");
}

bool QuackapiState::DropGraphqlRoute(const string &name) {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	return DropNamed(graphql_routes, name);
}

bool QuackapiState::GetGraphqlRoute(const string &path, QuackapiGraphqlRoute &out) {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.GetGraphqlRouteNow(path, out); });
}

bool QuackapiState::GetGraphqlRouteNow(const string &path, QuackapiGraphqlRoute &out) {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	for (auto &route : graphql_routes) {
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

vector<QuackapiGraphqlRoute> QuackapiState::SnapshotGraphqlRoutes() {
	return ReadForRequest(*this, [&](QuackapiState &state) { return state.SnapshotGraphqlRoutesNow(); });
}

vector<QuackapiGraphqlRoute> QuackapiState::SnapshotGraphqlRoutesNow() {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	auto out = graphql_routes;
	std::sort(out.begin(), out.end(),
	          [](const QuackapiGraphqlRoute &a, const QuackapiGraphqlRoute &b) { return a.name < b.name; });
	return out;
}

} // namespace duckdb
