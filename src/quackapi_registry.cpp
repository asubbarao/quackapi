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
#include "quackapi_http_fetch.hpp"
#include "quackapi_server.hpp"

namespace duckdb {

QuackapiState::~QuackapiState() {
	StopAllServers();
}

QuackapiState &QuackapiState::Get(DatabaseInstance &db) {
	auto state = db.GetObjectCache().GetOrCreate<QuackapiState>(CACHE_KEY);
	if (!state) {
		throw InternalException("quackapi: failed to create extension state");
	}
	return *state;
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
	std::lock_guard<std::mutex> lock(routes_mutex);
	AddRoutesInternal(routes, new_routes, or_replace);
}

static bool IsTableApiRoute(const QuackapiRoute &route, const string &table) {
	return route.table_api && StringUtil::CIEquals(route.table_api->table, table);
}

void QuackapiState::AddTableApi(const string &table, const vector<QuackapiRoute> &new_routes, bool or_replace) {
	std::lock_guard<std::mutex> lock(routes_mutex);
	auto proposed = routes;
	if (or_replace) {
		proposed.erase(std::remove_if(proposed.begin(), proposed.end(),
		                              [&](const QuackapiRoute &route) { return IsTableApiRoute(route, table); }),
		               proposed.end());
	}
	AddRoutesInternal(std::move(proposed), new_routes, or_replace);
}

idx_t QuackapiState::DropTableApi(const string &table) {
	std::lock_guard<std::mutex> lock(routes_mutex);
	const auto before = routes.size();
	routes.erase(std::remove_if(routes.begin(), routes.end(),
	                            [&](const QuackapiRoute &route) { return IsTableApiRoute(route, table); }),
	             routes.end());
	PublishRoutes();
	return before - routes.size();
}

//! Called with routes_mutex held. No route becomes visible on failure.
void QuackapiState::AddRoutesInternal(vector<QuackapiRoute> proposed, const vector<QuackapiRoute> &new_routes,
                                      bool or_replace) {
	for (const auto &route : new_routes) {
		auto existing = proposed.end();
		for (auto it = proposed.begin(); it != proposed.end(); ++it) {
			if (it->name == route.name) {
				existing = it;
				if (!or_replace) {
					throw InvalidInputException("Route \"%s\" already exists — use CREATE OR REPLACE ROUTE",
					                            route.name);
				}
			} else if (it->method == route.method && it->pattern == route.pattern) {
				throw InvalidInputException("Route path \"%s %s\" already used by route \"%s\"", route.method,
				                            route.pattern, it->name);
			}
		}
		if (existing == proposed.end()) {
			proposed.push_back(route);
		} else {
			*existing = route;
		}
	}
	routes = std::move(proposed);
	PublishRoutes();
	for (const auto &route : new_routes) {
		ClearRouteRateLimit(route.name);
	}
}

bool QuackapiState::DropRoute(const string &name) {
	std::lock_guard<std::mutex> lock(routes_mutex);
	for (auto it = routes.begin(); it != routes.end(); ++it) {
		if (it->name == name) {
			routes.erase(it);
			PublishRoutes();
			ClearRouteRateLimit(name);
			return true;
		}
	}
	return false;
}

vector<QuackapiRoute> QuackapiState::SnapshotRoutes() {
	auto live = LiveRoutes();
	return *live;
}

shared_ptr<const vector<QuackapiRoute>> QuackapiState::LiveRoutes() {
	std::lock_guard<std::mutex> lock(routes_mutex);
	if (!routes_live) {
		PublishRoutes();
	}
	return routes_live;
}

void QuackapiState::AddStream(const QuackapiStream &stream, bool or_replace) {
	std::lock_guard<std::mutex> lock(streams_mutex);
	auto collides = [&](const QuackapiStream &candidate, const string &ignore_name) -> const QuackapiStream * {
		for (auto &other : streams) {
			if (other.name == ignore_name) {
				continue;
			}
			if (other.method == candidate.method && other.pattern == candidate.pattern) {
				return &other;
			}
		}
		return nullptr;
	};
	for (auto it = streams.begin(); it != streams.end(); ++it) {
		if (it->name == stream.name) {
			if (!or_replace) {
				throw InvalidInputException("Stream \"%s\" already exists — use CREATE OR REPLACE STREAM", stream.name);
			}
			if (auto *hit = collides(stream, stream.name)) {
				throw InvalidInputException("Stream path \"%s %s\" already used by stream \"%s\"", stream.method,
				                            stream.pattern, hit->name);
			}
			*it = stream;
			PublishStreams();
			return;
		}
	}
	if (auto *hit = collides(stream, string())) {
		throw InvalidInputException("Stream path \"%s %s\" already used by stream \"%s\"", stream.method,
		                            stream.pattern, hit->name);
	}
	streams.push_back(stream);
	PublishStreams();
}

bool QuackapiState::DropStream(const string &name) {
	std::lock_guard<std::mutex> lock(streams_mutex);
	for (auto it = streams.begin(); it != streams.end(); ++it) {
		if (it->name == name) {
			streams.erase(it);
			PublishStreams();
			return true;
		}
	}
	return false;
}

vector<QuackapiStream> QuackapiState::SnapshotStreams() {
	auto live = LiveStreams();
	return *live;
}

shared_ptr<const vector<QuackapiStream>> QuackapiState::LiveStreams() {
	std::lock_guard<std::mutex> lock(streams_mutex);
	if (!streams_live) {
		PublishStreams();
	}
	return streams_live;
}

void QuackapiState::AddGroup(const QuackapiGroup &group, bool or_replace) {
	std::lock_guard<std::mutex> lock(groups_mutex);
	for (auto it = groups.begin(); it != groups.end(); ++it) {
		if (it->name == group.name) {
			if (!or_replace) {
				throw InvalidInputException("Group \"%s\" already exists — use CREATE OR REPLACE GROUP", group.name);
			}
			*it = group;
			return;
		}
	}
	groups.push_back(group);
}

bool QuackapiState::DropGroup(const string &name) {
	std::lock_guard<std::mutex> lock(groups_mutex);
	for (auto it = groups.begin(); it != groups.end(); ++it) {
		if (it->name == name) {
			groups.erase(it);
			return true;
		}
	}
	return false;
}

bool QuackapiState::GetGroup(const string &name, QuackapiGroup &out) {
	std::lock_guard<std::mutex> lock(groups_mutex);
	for (auto &group : groups) {
		if (group.name == name) {
			out = group;
			return true;
		}
	}
	return false;
}

vector<QuackapiGroup> QuackapiState::SnapshotGroups() {
	std::lock_guard<std::mutex> lock(groups_mutex);
	return groups;
}

void QuackapiState::AddAuth(const QuackapiAuth &auth, bool or_replace) {
	std::lock_guard<std::mutex> lock(auths_mutex);
	// Match REQUIRE / GetAuth: scheme names are case-insensitive.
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
				api_keys.erase(std::remove_if(api_keys.begin(), api_keys.end(),
				                              [&](const QuackapiApiKeyEntry &e) {
					                              return StringUtil::CIEquals(e.auth_name, old_name);
				                              }),
				               api_keys.end());
			} else if (old_name != auth.name) {
				// Preserve keys across casing-only renames of the same API_KEY scheme.
				for (auto &entry : api_keys) {
					if (StringUtil::CIEquals(entry.auth_name, old_name)) {
						entry.auth_name = auth.name;
					}
				}
			}
			*it = auth;
			return;
		}
	}
	auths.push_back(auth);
}

bool QuackapiState::DropAuth(const string &name) {
	std::lock_guard<std::mutex> lock(auths_mutex);
	bool found = false;
	string dropped_name;
	for (auto it = auths.begin(); it != auths.end(); ++it) {
		if (StringUtil::CIEquals(it->name, name)) {
			dropped_name = it->name;
			auths.erase(it);
			found = true;
			break;
		}
	}
	if (found) {
		// Drop associated API keys so hashes cannot outlive their scheme.
		// Case-insensitive: DROP AUTH site must clear keys for CREATE AUTH Site.
		api_keys.erase(std::remove_if(api_keys.begin(), api_keys.end(),
		                              [&](const QuackapiApiKeyEntry &e) {
			                              return StringUtil::CIEquals(e.auth_name, dropped_name);
		                              }),
		               api_keys.end());
	}
	return found;
}

bool QuackapiState::GetAuth(const string &name, QuackapiAuth &out) {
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
	std::lock_guard<std::mutex> lock(auths_mutex);
	return auths;
}

string QuackapiState::AddApiKey(const string &auth_name, const string &raw_key, const string &subject) {
	if (raw_key.empty()) {
		throw InvalidInputException("quackapi_add_api_key: raw_key must not be empty");
	}
	if (subject.empty()) {
		throw InvalidInputException("quackapi_add_api_key: subject must not be empty");
	}
	// Validate auth scheme under the same lock as the key insert.
	std::lock_guard<std::mutex> lock(auths_mutex);
	const QuackapiAuth *auth_ptr = nullptr;
	for (auto &auth : auths) {
		if (StringUtil::CIEquals(auth.name, auth_name)) {
			auth_ptr = &auth;
			break;
		}
	}
	if (!auth_ptr) {
		throw InvalidInputException("Auth \"%s\" does not exist", auth_name);
	}
	if (auth_ptr->kind != QuackapiAuthKind::API_KEY) {
		throw InvalidInputException("Auth \"%s\" is not an API_KEY scheme", auth_name);
	}
	QuackapiApiKeyEntry entry;
	// Store the canonical scheme name from the registry (not the caller's casing).
	entry.auth_name = auth_ptr->name;
	entry.key_hash = QuackapiSha256(raw_key);
	entry.subject = subject;
	// Replace existing key with the same hash (same raw key re-added).
	for (auto &existing : api_keys) {
		if (StringUtil::CIEquals(existing.auth_name, entry.auth_name) &&
		    QuackapiConstantTimeEquals(existing.key_hash, entry.key_hash)) {
			existing.subject = subject;
			existing.auth_name = entry.auth_name;
			return subject;
		}
	}
	api_keys.push_back(std::move(entry));
	return subject;
}

vector<QuackapiApiKeyEntry> QuackapiState::SnapshotApiKeys(const string &auth_name) {
	std::lock_guard<std::mutex> lock(auths_mutex);
	vector<QuackapiApiKeyEntry> result;
	for (auto &entry : api_keys) {
		if (StringUtil::CIEquals(entry.auth_name, auth_name)) {
			result.push_back(entry);
		}
	}
	return result;
}

void QuackapiState::AddQueue(const QuackapiQueue &queue, bool or_replace) {
	std::lock_guard<std::mutex> lock(queues_mutex);
	for (auto it = queues.begin(); it != queues.end(); ++it) {
		if (it->name == queue.name) {
			if (!or_replace) {
				throw InvalidInputException("Queue \"%s\" already exists — use CREATE OR REPLACE QUEUE", queue.name);
			}
			*it = queue;
			return;
		}
	}
	queues.push_back(queue);
}

bool QuackapiState::DropQueue(const string &name) {
	std::lock_guard<std::mutex> lock(queues_mutex);
	for (auto it = queues.begin(); it != queues.end(); ++it) {
		if (it->name == name) {
			queues.erase(it);
			return true;
		}
	}
	return false;
}

bool QuackapiState::GetQueue(const string &name, QuackapiQueue &out) {
	std::lock_guard<std::mutex> lock(queues_mutex);
	for (auto &q : queues) {
		if (q.name == name) {
			out = q;
			return true;
		}
	}
	return false;
}

vector<QuackapiQueue> QuackapiState::SnapshotQueues() {
	std::lock_guard<std::mutex> lock(queues_mutex);
	return queues;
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
	servers.emplace(key, make_uniq<QuackapiHttpServer>(db, host, port, opts));
}

void QuackapiState::RetireServer(unique_ptr<QuackapiHttpServer> server) {
	// The registry lock keeps removal and completion publication atomic with Shutdown.
	server_closers.erase(std::remove_if(server_closers.begin(), server_closers.end(),
	                                    [](const std::shared_future<void> &closer) {
		                                    return closer.wait_for(std::chrono::seconds(0)) ==
		                                           std::future_status::ready;
	                                    }),
	                     server_closers.end());
	auto completed = std::make_shared<std::promise<void>>();
	server_closers.push_back(completed->get_future().share());
	server->StopAccepting();
	std::thread(
	    [](unique_ptr<QuackapiHttpServer> srv, std::shared_ptr<std::promise<void>> completion) {
		    // A route may stop its own listener before writing its response.
		    std::this_thread::sleep_for(std::chrono::milliseconds(100));
		    srv.reset();
		    completion->set_value();
	    },
	    std::move(server), std::move(completed))
	    .detach();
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

void QuackapiState::Shutdown() {
	{
		std::lock_guard<std::mutex> lock(servers_mutex);
		draining = true;
	}
	StopAllServers();
	vector<std::shared_future<void>> closers;
	{
		std::lock_guard<std::mutex> lock(servers_mutex);
		closers = server_closers;
	}
	for (auto &closer : closers) {
		closer.wait();
	}
	std::unique_lock<std::mutex> lock(servers_mutex);
	native_sql_drained.wait(lock, [this] { return native_sql_calls == 0; });
}

bool QuackapiState::StopServer(int port) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	for (auto it = servers.begin(); it != servers.end(); ++it) {
		if (it->second->Port() == port) {
			QuackapiHttpFetch::ResetPool();
			RetireServer(std::move(it->second));
			servers.erase(it);
			return true;
		}
	}
	return false;
}

void QuackapiState::StopAllServers() {
	// Idle outbound keep-alives must close before the listener pool can finish.
	QuackapiHttpFetch::ResetPool();
	std::lock_guard<std::mutex> lock(servers_mutex);
	for (auto &entry : servers) {
		RetireServer(std::move(entry.second));
	}
	servers.clear();
}

bool QuackapiState::HasServerOnPort(int port) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	for (auto &kv : servers) {
		if (kv.second->Port() == port) {
			return true;
		}
	}
	return false;
}

bool QuackapiState::GetServerHost(int port, string &host_out) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	for (auto &kv : servers) {
		if (kv.second->Port() == port) {
			host_out = kv.second->Host();
			return true;
		}
	}
	return false;
}

vector<std::tuple<string, int, string, string>> QuackapiState::ListServers() {
	std::lock_guard<std::mutex> lock(servers_mutex);
	vector<std::tuple<string, int, string, string>> result;
	result.reserve(servers.size());
	for (auto &kv : servers) {
		const auto &opts = kv.second->Options();
		string client = opts.http_client_active.empty() ? string("httplib") : opts.http_client_active;
		string reason = opts.http_client_reason;
		result.emplace_back(kv.second->Host(), kv.second->Port(), std::move(client), std::move(reason));
	}
	return result;
}

vector<QuackapiRequestRecord> QuackapiState::SnapshotRequests(int port) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	if (port == 0) {
		if (servers.empty()) {
			return {};
		}
		if (servers.size() > 1) {
			throw InvalidInputException("quackapi_requests(): port is required when multiple servers are running");
		}
		return servers.begin()->second->SnapshotRequests();
	}
	for (auto &kv : servers) {
		if (kv.second->Port() == port) {
			return kv.second->SnapshotRequests();
		}
	}
	return {};
}

vector<QuackapiTelemetryStatus> QuackapiState::SnapshotTelemetryStatus(int port) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	if (port == 0) {
		if (servers.empty()) {
			return {};
		}
		if (servers.size() > 1) {
			throw InvalidInputException(
			    "quackapi_telemetry_status(): port is required when multiple servers are running");
		}
		return servers.begin()->second->SnapshotTelemetryStatus();
	}
	for (auto &kv : servers) {
		if (kv.second->Port() == port) {
			return kv.second->SnapshotTelemetryStatus();
		}
	}
	return {};
}

bool QuackapiState::FlushTelemetry(int port) {
	std::lock_guard<std::mutex> lock(servers_mutex);
	if (port == 0) {
		if (servers.empty()) {
			return false;
		}
		if (servers.size() > 1) {
			throw InvalidInputException(
			    "quackapi_telemetry_flush(): port is required when multiple servers are running");
		}
		servers.begin()->second->FlushTelemetryPending();
		return true;
	}
	for (auto &kv : servers) {
		if (kv.second->Port() == port) {
			kv.second->FlushTelemetryPending();
			return true;
		}
	}
	return false;
}

//===--------------------------------------------------------------------===//
// Row access + masking policies
//===--------------------------------------------------------------------===//

void QuackapiState::AddRowAccessPolicy(const QuackapiRowAccessPolicy &policy, bool or_replace) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	for (auto it = row_access_policies.begin(); it != row_access_policies.end(); ++it) {
		if (it->name == policy.name) {
			if (!or_replace) {
				throw InvalidInputException(
				    "Row access policy \"%s\" already exists — use CREATE OR REPLACE ROW ACCESS POLICY", policy.name);
			}
			*it = policy;
			return;
		}
	}
	// Name must not collide with a masking policy.
	for (auto &m : masking_policies) {
		if (m.name == policy.name) {
			throw InvalidInputException("Policy name \"%s\" is already used by a masking policy", policy.name);
		}
	}
	row_access_policies.push_back(policy);
}

bool QuackapiState::DropRowAccessPolicy(const string &name) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	bool found = false;
	for (auto it = row_access_policies.begin(); it != row_access_policies.end(); ++it) {
		if (it->name == name) {
			row_access_policies.erase(it);
			found = true;
			break;
		}
	}
	if (found) {
		row_access_bindings.erase(
		    std::remove_if(row_access_bindings.begin(), row_access_bindings.end(),
		                   [&](const QuackapiRowAccessBinding &b) { return b.policy_name == name; }),
		    row_access_bindings.end());
	}
	return found;
}

bool QuackapiState::GetRowAccessPolicy(const string &name, QuackapiRowAccessPolicy &out) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	for (auto &p : row_access_policies) {
		if (p.name == name) {
			out = p;
			return true;
		}
	}
	return false;
}

vector<QuackapiRowAccessPolicy> QuackapiState::SnapshotRowAccessPolicies() {
	std::lock_guard<std::mutex> lock(policies_mutex);
	return row_access_policies;
}

void QuackapiState::AddMaskingPolicy(const QuackapiMaskingPolicy &policy, bool or_replace) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	for (auto it = masking_policies.begin(); it != masking_policies.end(); ++it) {
		if (it->name == policy.name) {
			if (!or_replace) {
				throw InvalidInputException(
				    "Masking policy \"%s\" already exists — use CREATE OR REPLACE MASKING POLICY", policy.name);
			}
			*it = policy;
			return;
		}
	}
	for (auto &r : row_access_policies) {
		if (r.name == policy.name) {
			throw InvalidInputException("Policy name \"%s\" is already used by a row access policy", policy.name);
		}
	}
	masking_policies.push_back(policy);
}

bool QuackapiState::DropMaskingPolicy(const string &name) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	bool found = false;
	for (auto it = masking_policies.begin(); it != masking_policies.end(); ++it) {
		if (it->name == name) {
			masking_policies.erase(it);
			found = true;
			break;
		}
	}
	if (found) {
		masking_bindings.erase(std::remove_if(masking_bindings.begin(), masking_bindings.end(),
		                                      [&](const QuackapiMaskingBinding &b) { return b.policy_name == name; }),
		                       masking_bindings.end());
	}
	return found;
}

bool QuackapiState::GetMaskingPolicy(const string &name, QuackapiMaskingPolicy &out) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	for (auto &p : masking_policies) {
		if (p.name == name) {
			out = p;
			return true;
		}
	}
	return false;
}

vector<QuackapiMaskingPolicy> QuackapiState::SnapshotMaskingPolicies() {
	std::lock_guard<std::mutex> lock(policies_mutex);
	return masking_policies;
}

void QuackapiState::BindRowAccessPolicy(const QuackapiRowAccessBinding &binding, bool or_replace) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	const QuackapiRowAccessPolicy *pol = nullptr;
	for (auto &p : row_access_policies) {
		if (p.name == binding.policy_name) {
			pol = &p;
			break;
		}
	}
	if (!pol) {
		throw InvalidInputException("Row access policy \"%s\" does not exist", binding.policy_name);
	}
	if (binding.columns.size() != pol->arg_columns.size()) {
		throw InvalidInputException("Row access policy \"%s\" expects %llu column(s), got %llu", binding.policy_name,
		                            (unsigned long long)pol->arg_columns.size(),
		                            (unsigned long long)binding.columns.size());
	}
	// One RAP per table (replace same policy name, or or_replace any).
	for (auto it = row_access_bindings.begin(); it != row_access_bindings.end(); ++it) {
		if (StringUtil::Lower(it->table_name) == StringUtil::Lower(binding.table_name)) {
			if (it->policy_name == binding.policy_name || or_replace) {
				*it = binding;
				return;
			}
			throw InvalidInputException(
			    "Table \"%s\" already has row access policy \"%s\" — DROP it first or use OR REPLACE",
			    binding.table_name, it->policy_name);
		}
	}
	row_access_bindings.push_back(binding);
}

bool QuackapiState::UnbindRowAccessPolicy(const string &table_name, const string &policy_name) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	for (auto it = row_access_bindings.begin(); it != row_access_bindings.end(); ++it) {
		if (StringUtil::Lower(it->table_name) == StringUtil::Lower(table_name) &&
		    (policy_name.empty() || it->policy_name == policy_name)) {
			row_access_bindings.erase(it);
			return true;
		}
	}
	return false;
}

vector<QuackapiRowAccessBinding> QuackapiState::SnapshotRowAccessBindings() {
	std::lock_guard<std::mutex> lock(policies_mutex);
	return row_access_bindings;
}

void QuackapiState::BindMaskingPolicy(const QuackapiMaskingBinding &binding, bool or_replace) {
	std::lock_guard<std::mutex> lock(policies_mutex);
	bool found = false;
	for (auto &p : masking_policies) {
		if (p.name == binding.policy_name) {
			found = true;
			break;
		}
	}
	if (!found) {
		throw InvalidInputException("Masking policy \"%s\" does not exist", binding.policy_name);
	}
	for (auto it = masking_bindings.begin(); it != masking_bindings.end(); ++it) {
		if (StringUtil::Lower(it->table_name) == StringUtil::Lower(binding.table_name) &&
		    StringUtil::Lower(it->column_name) == StringUtil::Lower(binding.column_name)) {
			if (!or_replace && it->policy_name != binding.policy_name) {
				throw InvalidInputException("Column \"%s\".\"%s\" already has masking policy \"%s\"",
				                            binding.table_name, binding.column_name, it->policy_name);
			}
			*it = binding;
			return;
		}
	}
	masking_bindings.push_back(binding);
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
	std::lock_guard<std::mutex> lock(policies_mutex);
	return masking_bindings;
}

void QuackapiState::AddGraphqlTable(const string &table_name, bool or_replace) {
	if (table_name.empty()) {
		throw InvalidInputException("CREATE GRAPHQL FOR TABLE expects a non-empty table name");
	}
	std::lock_guard<std::mutex> lock(graphql_mutex);
	for (auto &t : graphql_tables) {
		if (t == table_name) {
			if (!or_replace) {
				throw InvalidInputException(
				    "GraphQL table \"%s\" already registered — use CREATE OR REPLACE GRAPHQL FOR TABLE", table_name);
			}
			return;
		}
	}
	graphql_tables.push_back(table_name);
}

bool QuackapiState::DropGraphqlTable(const string &table_name) {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	for (auto it = graphql_tables.begin(); it != graphql_tables.end(); ++it) {
		if (*it == table_name) {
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

bool QuackapiState::GraphqlAllowlistActive() {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	return !graphql_tables.empty();
}

bool QuackapiState::IsGraphqlTableAllowed(const string &table_name) {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	if (graphql_tables.empty()) {
		return true; // open mode
	}
	for (auto &t : graphql_tables) {
		if (t == table_name) {
			return true;
		}
	}
	return false;
}

vector<string> QuackapiState::SnapshotGraphqlTables() {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	auto out = graphql_tables;
	std::sort(out.begin(), out.end());
	return out;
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
	return path == "/graphql" || path == "/graphql/schema";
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
		throw InvalidInputException("CREATE GRAPHQL ROUTE only supports POST in v0 (got %s)", route.method);
	}
	if (IsReservedGraphqlPath(route.path)) {
		throw InvalidInputException("CREATE GRAPHQL ROUTE path \"%s\" is reserved for the built-in GraphQL endpoint",
		                            route.path);
	}
	// Schema sibling must not collide with another mount or reserved paths.
	string schema_path = route.path + "/schema";
	if (IsReservedGraphqlPath(schema_path)) {
		throw InvalidInputException("CREATE GRAPHQL ROUTE path \"%s\" collides with built-in schema URL", route.path);
	}

	std::lock_guard<std::mutex> lock(graphql_mutex);
	for (auto &existing : graphql_routes) {
		if (existing.name == route.name) {
			continue; // handled below by name match
		}
		if (existing.path == route.path) {
			throw InvalidInputException("GraphQL route path \"%s\" already used by route \"%s\"", route.path,
			                            existing.name);
		}
		if (existing.path + "/schema" == route.path || existing.path == schema_path) {
			throw InvalidInputException("GraphQL route path \"%s\" collides with schema URL of route \"%s\"",
			                            route.path, existing.name);
		}
	}
	for (auto it = graphql_routes.begin(); it != graphql_routes.end(); ++it) {
		if (it->name == route.name) {
			if (!or_replace) {
				throw InvalidInputException("GraphQL route \"%s\" already exists — use CREATE OR REPLACE GRAPHQL ROUTE",
				                            route.name);
			}
			*it = route;
			return;
		}
	}
	graphql_routes.push_back(route);
}

bool QuackapiState::DropGraphqlRoute(const string &name) {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	for (auto it = graphql_routes.begin(); it != graphql_routes.end(); ++it) {
		if (it->name == name) {
			graphql_routes.erase(it);
			return true;
		}
	}
	return false;
}

bool QuackapiState::GetGraphqlRouteByPath(const string &path, const string &method, QuackapiGraphqlRoute &out) {
	string norm = NormalizeGraphqlMountPath(path);
	string meth = StringUtil::Upper(method);
	std::lock_guard<std::mutex> lock(graphql_mutex);
	for (auto &r : graphql_routes) {
		if (r.path == norm && r.method == meth) {
			out = r;
			return true;
		}
	}
	return false;
}

bool QuackapiState::GetGraphqlRouteBySchemaPath(const string &path, QuackapiGraphqlRoute &out) {
	string norm = NormalizeGraphqlMountPath(path);
	std::lock_guard<std::mutex> lock(graphql_mutex);
	for (auto &r : graphql_routes) {
		if (norm == r.path + "/schema") {
			out = r;
			return true;
		}
	}
	return false;
}

vector<QuackapiGraphqlRoute> QuackapiState::SnapshotGraphqlRoutes() {
	std::lock_guard<std::mutex> lock(graphql_mutex);
	auto out = graphql_routes;
	std::sort(out.begin(), out.end(),
	          [](const QuackapiGraphqlRoute &a, const QuackapiGraphqlRoute &b) { return a.name < b.name; });
	return out;
}

} // namespace duckdb
