#include "quackapi_response_cache.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Noticing changes
//===--------------------------------------------------------------------===//

void QuackapiChangeClock::DatabaseChanged(idx_t database) {
	std::lock_guard<std::mutex> guard(mutex);
	databases[database] = ++now;
}

void QuackapiChangeClock::TableChanged(quackapi_table_id_t table) {
	std::lock_guard<std::mutex> guard(mutex);
	const uint64_t time = ++now;
	for (auto &entry : tables) {
		if (entry.first == table) {
			entry.second = time;
			return;
		}
	}
	tables.emplace_back(table, time);
}

bool QuackapiChangeClock::ChangedSince(uint64_t time, const vector<quackapi_table_id_t> &read) const {
	std::lock_guard<std::mutex> guard(mutex);
	for (auto &table : read) {
		auto database = databases.find(table.first);
		if (database != databases.end() && database->second > time) {
			return true;
		}
		for (auto &entry : tables) {
			if (entry.first == table && entry.second > time) {
				return true;
			}
		}
	}
	return false;
}

namespace {

constexpr const char *WATCHER = "quackapi.change_clock";

//! Tells the clock about the commits of the connections it is registered with.
struct ChangeWatcher : public ClientContextState {
	explicit ChangeWatcher(shared_ptr<QuackapiChangeClock> clock_p) : clock(std::move(clock_p)) {
	}
	//! DuckDB calls this once the commit is visible and before the writer's call returns.
	void TransactionCommit(MetaTransaction &transaction, ClientContext &) override {
		auto database = transaction.ModifiedDatabase();
		if (!database) {
			return;
		}
		if (one_table) {
			clock->TableChanged(table);
		} else {
			clock->DatabaseChanged(database->GetCatalog().GetOid());
		}
	}

	shared_ptr<QuackapiChangeClock> clock;
	bool one_table = false;
	quackapi_table_id_t table;
};

struct WatchNewConnections : public ExtensionCallback {
	explicit WatchNewConnections(shared_ptr<ChangeWatcher> watcher_p) : watcher(std::move(watcher_p)) {
	}
	void OnConnectionOpened(ClientContext &context) override {
		context.registered_state->Insert(WATCHER, watcher);
	}
	shared_ptr<ChangeWatcher> watcher;
};

//! Table functions that only compute on their arguments, although DuckDB does not mark them as repeatable.
bool IsPureTableFunction(const string &name) {
	return name == "unnest" || name == "json_each" || name == "json_tree";
}

template <class SET>
void CheckFunctions(const SET &functions, const string &name, QuackapiReadSet &reads) {
	// Raising an error is no answer to keep.
	if (name == "error" || name == "quackapi_error") {
		return;
	}
	// DuckDB marks these as if they only depended on their arguments. age(x) compares with today.
	static const case_insensitive_set_t MISMARKED {"current_localtime", "current_localtimestamp", "age", "getenv"};
	if (MISMARKED.count(name)) {
		reads.untracked = "it calls " + name + "()";
		return;
	}
	for (auto &function : functions.functions) {
		if (function->GetStability() != FunctionStability::CONSISTENT) {
			reads.untracked = "it calls " + name + "()";
			return;
		}
	}
}

//! DuckDB reports every catalog entry that binding looks up, also those inside views and macros and those it folds
//! into constants, which the plan no longer shows.
void AddEntry(CatalogEntry &entry, QuackapiReadSet &reads) {
	if (!reads.untracked.empty()) {
		return;
	}
	auto name = entry.name.GetIdentifierName();
	switch (entry.type) {
	case CatalogType::SCALAR_FUNCTION_ENTRY:
		CheckFunctions(entry.Cast<ScalarFunctionCatalogEntry>().functions, name, reads);
		break;
	case CatalogType::AGGREGATE_FUNCTION_ENTRY:
		CheckFunctions(entry.Cast<AggregateFunctionCatalogEntry>().functions, name, reads);
		break;
	case CatalogType::TABLE_ENTRY:
		if (!entry.ParentCatalog().IsDuckCatalog()) {
			reads.untracked = name + " is not a DuckDB table";
			return;
		}
		break;
	default:
		break;
	}
	if (!entry.ParentCatalog().IsSystemCatalog() && entry.ParentCatalog().IsDuckCatalog()) {
		// Views, macros and types count too: replacing one is a commit to its database.
		reads.tables.emplace_back(entry.ParentCatalog().GetOid(), entry.oid);
	}
}

void CheckOperator(LogicalOperator &op, QuackapiReadSet &reads) {
	if (op.type == LogicalOperatorType::LOGICAL_SAMPLE) {
		reads.untracked = "it takes a random sample";
	} else if (op.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = op.Cast<LogicalGet>();
		auto name = StringUtil::Lower(get.function.GetName().GetIdentifierName());
		if (!get.GetTable() && !IsPureTableFunction(name) &&
		    (!get.function.is_repeatable || !get.function.is_repeatable(get.bind_data.get()))) {
			reads.untracked = "it reads " + name + "()";
		}
	}
	for (auto &child : op.children) {
		if (!reads.untracked.empty()) {
			return;
		}
		CheckOperator(*child, reads);
	}
}

} // namespace

QuackapiReadSet QuackapiReadSet::Of(Connection &con, const string &sql,
                                    const identifier_map_t<BoundParameterData> &values) {
	QuackapiReadSet reads;
	try {
		auto statements = con.ExtractStatements(sql);
		if (statements.size() != 1 || statements[0]->type != StatementType::SELECT_STATEMENT) {
			reads.untracked = "it is not a single SELECT";
			return reads;
		}
		con.context->RunFunctionInTransaction([&]() {
			Planner planner(*con.context);
			planner.parameter_data = values;
			planner.binder->SetCatalogLookupCallback([&](CatalogEntry &entry) { AddEntry(entry, reads); });
			planner.CreatePlan(std::move(statements[0]));
			reads.complete = planner.plan != nullptr;
			if (planner.plan && reads.untracked.empty()) {
				CheckOperator(*planner.plan, reads);
			}
		});
	} catch (std::exception &ex) {
		reads.untracked = ErrorData(ex).RawMessage();
	}
	return reads;
}

void QuackapiResponseCache::WatchChanges(DatabaseInstance &db) {
	std::lock_guard<std::mutex> guard(watch_mutex);
	if (watching) {
		return;
	}
	auto watcher = make_shared_ptr<ChangeWatcher>(clock);
	// New connections first, so that one opened meanwhile is not missed. Inserting twice changes nothing.
	ExtensionCallback::Register(DBConfig::GetConfig(db), make_shared_ptr<WatchNewConnections>(watcher));
	for (auto &context : ConnectionManager::Get(db).GetConnectionList()) {
		context->registered_state->Insert(WATCHER, watcher);
	}
	watching = true;
}

void QuackapiResponseCache::WatchOneTable(Connection &con, const QualifiedName &table_name) {
	{
		std::lock_guard<std::mutex> guard(watch_mutex);
		if (!watching) {
			return;
		}
	}
	auto watcher = make_shared_ptr<ChangeWatcher>(clock);
	con.context->RunFunctionInTransaction([&]() {
		auto &table = Catalog::GetEntry<TableCatalogEntry>(*con.context, table_name);
		watcher->table = {table.ParentCatalog().GetOid(), table.oid};
		watcher->one_table = true;
	});
	con.context->registered_state->Remove(WATCHER);
	con.context->registered_state->Insert(WATCHER, std::move(watcher));
}

//===--------------------------------------------------------------------===//
// The cache
//===--------------------------------------------------------------------===//

bool QuackapiResponseCache::Holds(const QuackapiCachedAnswer &answer) const {
	return std::chrono::steady_clock::now() < answer.expires &&
	       (!answer.until_change || !clock->ChangedSince(answer.clock, answer.tables));
}

void QuackapiResponseCache::Remove(unordered_map<string, Entry>::iterator entry) {
	total_bytes -= entry->second.bytes;
	ages.erase(entry->second.age);
	entries.erase(entry);
}

shared_ptr<const QuackapiCachedAnswer>
QuackapiResponseCache::FindOrClaim(const string &key, const std::function<bool()> &stop, bool &claimed) {
	claimed = false;
	std::unique_lock<std::mutex> lock(mutex);
	shared_ptr<Computation> awaited;
	while (true) {
		auto entry = entries.find(key);
		if (entry != entries.end()) {
			if (Holds(*entry->second.answer)) {
				ages.splice(ages.end(), ages, entry->second.age);
				entry->second.answer->hits++;
				return entry->second.answer;
			}
			Remove(entry);
		} else if (awaited && awaited->not_kept) {
			return nullptr;
		}
		auto &computation = computing[key];
		if (!computation) {
			computation = make_shared_ptr<Computation>();
			computation->clears = clears;
			claimed = true;
			return nullptr;
		}
		awaited = computation;
		if (stop()) {
			return nullptr;
		}
		// A finished computation wakes this up; the time limit is for `stop`.
		computed.wait_for(lock, std::chrono::milliseconds(50));
	}
}

void QuackapiResponseCache::Publish(const string &key, shared_ptr<const QuackapiCachedAnswer> answer, idx_t max_bytes) {
	// The key is held twice, and an entry has some overhead of its own.
	idx_t bytes = 2 * key.size() + answer->body.size() + 512;
	for (auto &header : answer->headers) {
		bytes += header.first.size() + header.second.size();
	}
	{
		std::lock_guard<std::mutex> guard(mutex);
		auto claim = computing.find(key);
		// Somebody cleared the cache while this was computed, so it may be what they wanted gone.
		const bool cleared = claim == computing.end() || claim->second->clears != clears;
		Finish(key, bytes > max_bytes);
		auto old = entries.find(key);
		if (old != entries.end()) {
			Remove(old);
		}
		if (bytes <= max_bytes && !cleared) {
			while (total_bytes + bytes > max_bytes) {
				Remove(entries.find(ages.front()));
			}
			ages.push_back(key);
			entries.emplace(key, Entry {std::move(answer), bytes, std::prev(ages.end())});
			total_bytes += bytes;
		}
	}
	computed.notify_all();
}

void QuackapiResponseCache::Finish(const string &key, bool not_kept) {
	auto computation = computing.find(key);
	if (computation != computing.end()) {
		computation->second->not_kept = not_kept;
		computing.erase(computation);
	}
}

void QuackapiResponseCache::Abandon(const string &key, bool not_kept) {
	{
		std::lock_guard<std::mutex> guard(mutex);
		Finish(key, not_kept);
	}
	computed.notify_all();
}

idx_t QuackapiResponseCache::Clear(const string &route) {
	std::lock_guard<std::mutex> guard(mutex);
	idx_t count = 0;
	clears++;
	for (auto entry = entries.begin(); entry != entries.end();) {
		auto current = entry++;
		if (route.empty() || current->second.answer->route == route) {
			Remove(current);
			count++;
		}
	}
	return count;
}

vector<QuackapiCacheListing> QuackapiResponseCache::Snapshot() {
	std::lock_guard<std::mutex> guard(mutex);
	vector<QuackapiCacheListing> result;
	for (auto &entry : entries) {
		auto &answer = *entry.second.answer;
		if (!Holds(answer)) {
			continue;
		}
		int64_t left = -1;
		if (answer.expires != std::chrono::steady_clock::time_point::max()) {
			left =
			    std::chrono::duration_cast<std::chrono::milliseconds>(answer.expires - std::chrono::steady_clock::now())
			        .count();
		}
		result.push_back({answer.route, answer.status, entry.second.bytes, answer.hits.load(), answer.created_at, left,
		                  answer.etag});
	}
	return result;
}

string QuackapiMakeETag(const string &body) {
	static constexpr const char *HEX = "0123456789abcdef";
	auto hash = QuackapiSha256(body);
	string etag = "W/\"";
	for (idx_t i = 0; i < 16; i++) {
		auto byte = static_cast<uint8_t>(hash[i]);
		etag += HEX[byte >> 4];
		etag += HEX[byte & 15];
	}
	return etag + "\"";
}

bool QuackapiETagMatches(const string &if_none_match, const string &etag) {
	// Weak comparison: W/"x" and "x" are the same entity here.
	auto opaque = [](string tag) {
		StringUtil::Trim(tag);
		return StringUtil::StartsWith(tag, "W/") ? tag.substr(2) : tag;
	};
	for (auto &tag : StringUtil::Split(if_none_match, ',')) {
		auto candidate = opaque(tag);
		if (candidate == "*" || candidate == opaque(etag)) {
			return true;
		}
	}
	return false;
}

//===--------------------------------------------------------------------===//
// quackapi_cache(), quackapi_clear_cache([route])
//===--------------------------------------------------------------------===//

void RegisterQuackapiCacheFunctions(ExtensionLoader &loader) {
	// The bound values are left out: they can be claims or personal data of whoever asked.
	QuackapiRegister(loader, QuackapiListing<QuackapiCacheListing>::Function(
	                             "quackapi_cache", {},
	                             {{"route", LogicalType::VARCHAR},
	                              {"status", LogicalType::INTEGER},
	                              {"bytes", LogicalType::UBIGINT},
	                              {"hits", LogicalType::UBIGINT},
	                              {"created_at", LogicalType::TIMESTAMP_TZ},
	                              {"expires_in_ms", LogicalType::BIGINT},
	                              {"etag", LogicalType::VARCHAR}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             return QuackapiState::Get(*context.db).ResponseCache().Snapshot();
	                             },
	                             [](const QuackapiCacheListing &entry) -> vector<Value> {
		                             return {Value(entry.route),
		                                     Value::INTEGER(entry.status),
		                                     Value::UBIGINT(entry.bytes),
		                                     Value::UBIGINT(entry.hits),
		                                     Value::TIMESTAMPTZ(timestamp_tz_t(entry.created_at)),
		                                     entry.expires_in_ms < 0 ? Value(LogicalType::BIGINT)
		                                                             : Value::BIGINT(entry.expires_in_ms),
		                                     Value(entry.etag)};
	                             }));

	TableFunctionSet clear("quackapi_clear_cache");
	for (auto &arguments : vector<vector<LogicalType>> {{}, {LogicalType::VARCHAR}}) {
		clear.AddFunction(QuackapiListing<idx_t>::Function(
		    "quackapi_clear_cache", arguments, {{"cleared", LogicalType::UBIGINT}},
		    [](ClientContext &context, const vector<Value> &arguments) {
			    string route;
			    if (!arguments.empty()) {
				    route = arguments[0].IsNull() ? string() : arguments[0].GetValue<string>();
				    if (route.empty()) {
					    throw InvalidInputException("quackapi_clear_cache: the route name must not be empty");
				    }
			    }
			    return vector<idx_t> {QuackapiState::Get(*context.db).ResponseCache().Clear(route)};
		    },
		    [](const idx_t &count) -> vector<Value> { return {Value::UBIGINT(count)}; }));
	}
	QuackapiRegister(loader, clear);
}

} // namespace duckdb
