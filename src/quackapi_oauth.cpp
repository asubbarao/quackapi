#include "quackapi_oauth.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/http_util.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/storage/object_cache.hpp"

#include "httplib.hpp"
#include "quackapi_answer.hpp"
#include "quackapi_api_keys.hpp"
#include "quackapi_auth.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_function_docs.hpp"
#include "quackapi_http_fetch.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_login.hpp"
#include "quackapi_mcp.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"
#include "quackapi_public_address.hpp"
#include "quackapi_yyjson.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {

namespace {

constexpr const char *METADATA_PATH = "/.well-known/oauth-authorization-server";
constexpr const char *AUTHORIZE_PATH = "/oauth/authorize";
constexpr const char *CONSENT_PATH = "/oauth/consent";
constexpr const char *TOKEN_PATH = "/oauth/token";
constexpr const char *REGISTER_PATH = "/oauth/register";
constexpr const char *REVOKE_PATH = "/oauth/revoke";

constexpr int64_t ACCESS_SECONDS = 600;
constexpr int64_t CODE_SECONDS = 60;
//! How long a used code is remembered, to notice that somebody has a copy.
constexpr int64_t USED_CODE_SECONDS = 600;
//! How long a person may take to sign in and say yes.
constexpr int64_t CONSENT_SECONDS = 600;

constexpr idx_t MAX_PENDING = 10000;
constexpr idx_t MAX_CLIENTS = 5000;
constexpr idx_t MAX_REDIRECT_URIS = 10;
constexpr idx_t MAX_ADDRESS_BYTES = 2000;
constexpr idx_t MAX_QUERY_BYTES = 8192;
constexpr idx_t MAX_BODY_BYTES = 16384;
constexpr idx_t MAX_NAME_CHARACTERS = 80;
constexpr idx_t MAX_TOKEN_BYTES = 8192;

//! Per network and minute.
constexpr int AUTHORIZE_LIMIT = 60;
constexpr int REGISTER_LIMIT = 20;
constexpr int TOKEN_LIMIT = 300;
//! Descriptions of clients that are not known yet. Each can keep one of the MAX_DOCUMENT_FETCHES busy for seconds.
constexpr int DOCUMENT_LIMIT = 10;
constexpr int PASSWORD_LIMIT = 20;
//! Per user name and minute, wherever the guesses come from.
constexpr int PASSWORD_NAME_LIMIT = 10;

//! Client ID metadata documents: the limits that the draft suggests.
constexpr int64_t DOCUMENT_TIMEOUT_MS = 5000;
constexpr idx_t MAX_DOCUMENT_BYTES = 5 * 1024;
constexpr idx_t MAX_DOCUMENTS = 1000;
constexpr int MAX_DOCUMENT_FETCHES = 4;
constexpr int64_t DOCUMENT_SECONDS = 3600;
constexpr int64_t MAX_DOCUMENT_SECONDS = 86400;

int64_t Now() {
	return Timestamp::GetEpochSeconds(Timestamp::GetCurrentTimestamp());
}

string Quote(const string &text) {
	return "\"" + QuackapiJsonEscape(text) + "\"";
}

string JsonList(const vector<string> &texts) {
	string out;
	for (auto &text : texts) {
		out += (out.empty() ? "" : ",") + Quote(text);
	}
	return "[" + out + "]";
}

string Hash(const string &text) {
	return QuackapiBase64UrlEncode(QuackapiSha256(text));
}

string Html(const string &text) {
	string out;
	for (char c : text) {
		switch (c) {
		case '&':
			out += "&amp;";
			break;
		case '<':
			out += "&lt;";
			break;
		case '>':
			out += "&gt;";
			break;
		case '"':
			out += "&quot;";
			break;
		case '\'':
			out += "&#39;";
			break;
		default:
			out += c;
		}
	}
	return out;
}

//===--------------------------------------------------------------------===//
// Addresses
//===--------------------------------------------------------------------===//

struct Address {
	bool https = false;
	//! In lower case, without the port. IPv6 keeps its brackets.
	string host;
	string port;
	//! Path and query.
	string rest;

	bool Loopback() const {
		return host == "localhost" || host == "127.0.0.1" || host == "[::1]";
	}
	string Origin() const {
		return string(https ? "https://" : "http://") + host + port;
	}
};

//! Reads https://..., or http://... on this machine: the only addresses that MCP lets a client have.
bool ReadAddress(const string &url, Address &address) {
	string error;
	if (url.size() > MAX_ADDRESS_BYTES || !QuackapiProviderUrlAllowed("", url, error) ||
	    url.find('#') != string::npos) {
		return false;
	}
	for (unsigned char c : url) {
		if (c >= 0x7f || c == '"' || c == '<' || c == '>') {
			return false;
		}
	}
	const auto start = url.find("://") + 3;
	const auto end = MinValue<idx_t>(url.find_first_of("/?", start), url.size());
	const auto authority = StringUtil::Lower(url.substr(start, end - start));
	const auto colon = authority.find(':', authority[0] == '[' ? authority.find(']') : 0);
	address.https = StringUtil::Lower(url.substr(0, start)) == "https://";
	address.host = authority.substr(0, colon);
	address.port = colon == string::npos ? string() : authority.substr(colon);
	address.rest = url.substr(end);
	return !address.host.empty() && address.host != "[" &&
	       address.host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-_[]:") == string::npos &&
	       address.port.find_first_not_of(":0123456789") == string::npos;
}

//! Exactly the registered address. A program on the user's machine picks a free port each time, so the port of a
//! loopback address may differ (RFC 8252 7.3).
bool IsRegistered(const vector<string> &registered, const string &requested) {
	Address wanted;
	if (!ReadAddress(requested, wanted)) {
		return false;
	}
	for (auto &uri : registered) {
		Address known;
		if (uri == requested || (!wanted.https && wanted.Loopback() && ReadAddress(uri, known) && !known.https &&
		                         known.host == wanted.host && known.rest == wanted.rest)) {
			return true;
		}
	}
	return false;
}

//! The resource an assistant names, against ours. Scheme and host ignore case.
bool IsResource(const string &named, const QuackapiAuth &auth) {
	Address address;
	return ReadAddress(named, address) && address.Origin() + address.rest == auth.audience;
}

//! A name that a stranger chose, for a person to read: no line breaks, nothing that turns the text around or hides in
//! it, and not long enough to push the rest off the page.
string DisplayName(const string &name) {
	const auto text = QuackapiValidUtf8(name);
	string out;
	idx_t characters = 0, marks = 0;
	for (idx_t i = 0; i < text.size() && characters < MAX_NAME_CHARACTERS;) {
		const auto first = static_cast<unsigned char>(text[i]);
		const idx_t size = first < 0x80 ? 1 : first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
		uint32_t code = size == 1 ? first : first & (0x7f >> size);
		for (idx_t k = 1; k < size; k++) {
			code = (code << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3f);
		}
		const bool hidden = code < 0x20 || (code >= 0x7f && code < 0xa0) || code == 0xad || code == 0x34f ||
		                    code == 0x61c || code == 0x115f || code == 0x1160 || (code >= 0x17b4 && code <= 0x17b5) ||
		                    (code >= 0x180b && code <= 0x180f) || (code >= 0x200b && code <= 0x200f) ||
		                    (code >= 0x2028 && code <= 0x202e) || (code >= 0x2060 && code <= 0x206f) ||
		                    code == 0x3164 || (code >= 0xfe00 && code <= 0xfe0f) || code == 0xfeff || code == 0xffa0 ||
		                    (code >= 0xfff0 && code <= 0xfffb) || (code >= 0x1d173 && code <= 0x1d17a) ||
		                    code >= 0xe0000;
		// Accents. A pile of them covers the lines above and below.
		const bool mark = (code >= 0x300 && code <= 0x36f) || (code >= 0x483 && code <= 0x489) ||
		                  (code >= 0x1ab0 && code <= 0x1aff) || (code >= 0x1dc0 && code <= 0x1dff) ||
		                  (code >= 0x20d0 && code <= 0x20ff) || (code >= 0xfe20 && code <= 0xfe2f);
		marks = mark ? marks + 1 : hidden ? marks : 0;
		if (!hidden && marks <= 2) {
			out += text.substr(i, size);
			characters++;
		}
		i += size;
	}
	return QuackapiTrim(out);
}

//===--------------------------------------------------------------------===//
// What the server remembers
//===--------------------------------------------------------------------===//

struct Client {
	string id;
	string name;
	vector<string> redirect_uris;
	int64_t created_at = 0;
};

//! Who said yes.
struct User {
	//! What to look the user up by: the name typed in, or the login's sub.
	string id;
	unordered_map<string, string> claims;
	//! Hash of the stored password hash, so that a new password ends what the old one allowed.
	string password_check;

	string Scopes() const {
		auto scope = claims.find("scope");
		return scope == claims.end() ? string() : scope->second;
	}
};

//! What one user allowed one assistant.
struct Grant {
	string id;
	string auth_name;
	//! The scheme's USERS and resource when it was given. Another one's users are other people.
	string users;
	string resource;
	string client_id;
	string client_name;
	User user;
	string scope;
	//! Hashes. A refresh token is "<family>.<secret>": the family stays, the secret is new each time, so the right
	//! family with another secret is a token that was used before.
	string family;
	string refresh;
	//! The latest access token. It is recognised by this after a restart, when the signing key is another one.
	string access;
	int64_t created_at = 0;
	int64_t used_at = 0;
	int64_t expires_at = 0;
};

//! A request that waits for its user.
struct Pending {
	Client client;
	string redirect_uri;
	string state;
	string challenge;
	string scope;
	//! Hash of the cookie of the browser that started it.
	string browser;
	bool sent_to_login = false;
	int64_t expires_at = 0;
};

struct Code {
	Pending request;
	User user;
	//! The scheme's name, USERS and resource when the user said yes, as in Grant.
	string auth_name;
	string users;
	string resource;
	int64_t created_at = 0;
	string grant_id;
	bool replayed = false;
};

string UsersOf(const QuackapiAuth &auth) {
	return (auth.users_login ? "login " : "basic ") + StringUtil::Lower(auth.users_from);
}

string ClaimsJson(const unordered_map<string, string> &claims) {
	string out;
	for (auto &claim : claims) {
		out += (out.empty() ? "" : ",") + Quote(claim.first) + ":" + Quote(claim.second);
	}
	return "{" + out + "}";
}

//! Clients and grants in the default database. One in memory, or open read-only, keeps nothing.
class Tables {
public:
	explicit Tables(DatabaseInstance &db) : con(db) {
		auto &manager = DatabaseManager::Get(db);
		auto name = manager.GetDefaultDatabase();
		auto attached = manager.GetDatabase(name);
		kept = attached && !attached->IsReadOnly() && !attached->GetCatalog().InMemory();
		database = name.GetIdentifierName();
		schema = QuackapiQuoteIdentifier(database) + "._quackapi";
	}

	bool Kept() const {
		return kept;
	}

	void Load(std::map<string, Client> &clients, std::map<string, Grant> &grants) {
		if (!kept || !Exists()) {
			return;
		}
		Each("SELECT client_id, name, redirect_uris, created_at FROM " + schema + ".oauth_clients",
		     [&](const std::function<Value(idx_t)> &value) {
			     Client client;
			     client.id = value(0).ToString();
			     client.name = value(1).ToString();
			     const auto uris = value(2); // the list below refers to it
			     for (auto &uri : ListValue::GetChildren(uris)) {
				     client.redirect_uris.push_back(uri.ToString());
			     }
			     client.created_at = Timestamp::GetEpochSeconds(value(3).GetValue<timestamp_t>());
			     clients[client.id] = std::move(client);
		     });
		Each("SELECT grant_id, auth_name, users, resource, client_id, client_name, user_id, claims, password_check, "
		     "scope, family, refresh, access, created_at, last_used_at, expires_at FROM " +
		         schema + ".oauth_grants",
		     [&](const std::function<Value(idx_t)> &value) {
			     Grant grant;
			     idx_t column = 0;
			     string claims;
			     for (auto field : {&grant.id, &grant.auth_name, &grant.users, &grant.resource, &grant.client_id,
			                        &grant.client_name, &grant.user.id, &claims, &grant.user.password_check,
			                        &grant.scope, &grant.family, &grant.refresh, &grant.access}) {
				     *field = value(column++).ToString();
			     }
			     for (auto field : {&grant.created_at, &grant.used_at, &grant.expires_at}) {
				     *field = Timestamp::GetEpochSeconds(value(column++).GetValue<timestamp_t>());
			     }
			     if (QuackapiReadJsonObject(claims, grant.user.claims)) {
				     grants[grant.id] = std::move(grant);
			     }
		     });
	}

	void Save(const Client &client) {
		if (!Prepare()) {
			return;
		}
		Write("oauth_clients", "VALUES ($1, $2, $3, $4)",
		      {Value(client.id), Value(client.name), QuackapiTextList(client.redirect_uris), Time(client.created_at)});
	}

	void Save(const Grant &grant) {
		if (!Prepare()) {
			return;
		}
		Write("oauth_grants", "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16)",
		      {Value(grant.id), Value(grant.auth_name), Value(grant.users), Value(grant.resource),
		       Value(grant.client_id), Value(grant.client_name), Value(grant.user.id),
		       Value(ClaimsJson(grant.user.claims)), Value(grant.user.password_check), Value(grant.scope),
		       Value(grant.family), Value(grant.refresh), Value(grant.access), Time(grant.created_at),
		       Time(grant.used_at), Time(grant.expires_at)});
	}

	void Delete(const char *table, const char *key, const string &id) {
		if (kept && Exists()) {
			Watch(table);
			Run("DELETE FROM " + schema + "." + table + " WHERE " + key + " = $1", {Value(id)});
		}
	}

private:
	static Value Time(int64_t seconds) {
		return Value::TIMESTAMP(Timestamp::FromEpochSeconds(seconds));
	}

	unique_ptr<QueryResult> Run(const string &sql, vector<Value> values = {}) {
		auto prepared = con.Prepare(sql);
		if (prepared->HasError()) {
			prepared->GetErrorObject().Throw();
		}
		auto result = prepared->Execute(values);
		if (result->HasError()) {
			result->GetErrorObject().Throw();
		}
		return result;
	}

	void Each(const string &sql, const std::function<void(const std::function<Value(idx_t)> &)> &read) {
		auto result = Run(sql);
		while (auto chunk = result->Fetch()) {
			if (chunk->size() == 0) {
				break;
			}
			for (idx_t row = 0; row < chunk->size(); row++) {
				read([&](idx_t column) { return chunk->GetValue(column, row); });
			}
		}
	}

	bool Exists() {
		// system.main: a macro in the file cannot stand in for the catalog function.
		auto found = Run("SELECT count(*) FROM system.main.duckdb_tables() WHERE database_name = $1 AND "
		                 "schema_name = '_quackapi' AND table_name IN ('oauth_clients', 'oauth_grants')",
		                 {Value(database)});
		return found->Fetch()->GetValue(0, 0).GetValue<int64_t>() == 2;
	}

	bool Prepare() {
		if (!kept) {
			return false;
		}
		if (!Exists()) {
			Run("CREATE SCHEMA IF NOT EXISTS " + schema);
			Run("CREATE TABLE IF NOT EXISTS " + schema +
			    ".oauth_clients (client_id VARCHAR PRIMARY KEY, name VARCHAR NOT NULL, redirect_uris VARCHAR[] NOT "
			    "NULL, created_at TIMESTAMP NOT NULL)");
			Run("CREATE TABLE IF NOT EXISTS " + schema +
			    ".oauth_grants (grant_id VARCHAR PRIMARY KEY, auth_name VARCHAR NOT NULL, users VARCHAR NOT NULL, "
			    "resource VARCHAR NOT NULL, client_id VARCHAR NOT NULL, client_name VARCHAR NOT NULL, "
			    "user_id VARCHAR NOT NULL, claims VARCHAR NOT NULL, password_check VARCHAR NOT NULL, "
			    "scope VARCHAR NOT NULL, family VARCHAR NOT NULL, refresh VARCHAR NOT NULL, access VARCHAR NOT NULL, "
			    "created_at TIMESTAMP NOT NULL, last_used_at TIMESTAMP NOT NULL, expires_at TIMESTAMP NOT NULL)");
		}
		return true;
	}

	//! These writes must not make cached answers from the same file stale.
	void Watch(const char *table) {
		if (auto info = con.TableInfo(Identifier(database), Identifier("_quackapi"), Identifier(table))) {
			QuackapiState::Get(*con.context->db).ResponseCache().WatchOneTable(con, info->qualified_name);
		}
	}

	void Write(const char *table, const string &values_sql, vector<Value> values) {
		Watch(table);
		Run("INSERT OR REPLACE INTO " + schema + "." + table + " " + values_sql, std::move(values));
	}

	Connection con;
	string database;
	string schema;
	bool kept;
};

//! The clients, codes and grants of one database. In the object cache, like the login registry.
class OAuthRegistry : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "quackapi_oauth";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	//! With what the file holds. Throws when that cannot be read.
	static shared_ptr<OAuthRegistry> Get(DatabaseInstance &db) {
		auto registry = db.GetObjectCache().GetOrCreate<OAuthRegistry>("quackapi_oauth");
		if (!registry) {
			throw InternalException("quackapi: failed to create the OAuth registry");
		}
		if (!registry->loaded) {
			std::lock_guard<std::mutex> writing(registry->write_lock);
			if (!registry->loaded) {
				std::map<string, Client> clients;
				std::map<string, Grant> grants;
				Tables(db).Load(clients, grants);
				std::lock_guard<std::mutex> guard(registry->lock);
				registry->clients = std::move(clients);
				registry->grants = std::move(grants);
				registry->loaded = true;
			}
		}
		return registry;
	}

	//! Signs access tokens and the consent form. New at every start.
	const string key = QuackapiRandomToken();

	//===--- Clients ---===//

	bool FindClient(const string &id, Client &client) {
		std::lock_guard<std::mutex> guard(lock);
		auto entry = clients.find(id);
		if (entry == clients.end()) {
			return false;
		}
		client = entry->second;
		return true;
	}

	void AddClient(DatabaseInstance &db, const Client &client) {
		std::lock_guard<std::mutex> writing(write_lock);
		Tables tables(db);
		string dropped;
		{
			// Anyone may register, so the oldest one that nobody uses makes room.
			std::lock_guard<std::mutex> guard(lock);
			if (clients.size() >= MAX_CLIENTS) {
				unordered_set<string> used;
				for (auto &grant : grants) {
					used.insert(grant.second.client_id);
				}
				for (auto &entry : clients) {
					if (!used.count(entry.first) &&
					    (dropped.empty() || entry.second.created_at < clients[dropped].created_at)) {
						dropped = entry.first;
					}
				}
			}
		}
		if (!dropped.empty()) {
			tables.Delete("oauth_clients", "client_id", dropped);
		}
		tables.Save(client);
		std::lock_guard<std::mutex> guard(lock);
		clients.erase(dropped);
		clients[client.id] = client;
	}

	vector<Client> Clients() {
		std::lock_guard<std::mutex> guard(lock);
		vector<Client> all;
		for (auto &client : clients) {
			all.push_back(client.second);
		}
		return all;
	}

	//===--- Requests that wait for consent ---===//

	void AddPending(const string &id, Pending request) {
		std::lock_guard<std::mutex> guard(lock);
		const auto now = Now();
		auto oldest = pending.end();
		for (auto entry = pending.begin(); entry != pending.end();) {
			if (entry->second.expires_at <= now) {
				entry = pending.erase(entry);
				continue;
			}
			if (oldest == pending.end() || entry->second.expires_at < oldest->second.expires_at) {
				oldest = entry;
			}
			++entry;
		}
		if (pending.size() >= MAX_PENDING) {
			pending.erase(oldest);
		}
		pending[id] = std::move(request);
	}

	bool FindPending(const string &id, const string &browser, Pending &request) {
		std::lock_guard<std::mutex> guard(lock);
		auto entry = pending.find(id);
		if (entry == pending.end() || entry->second.expires_at <= Now() ||
		    !QuackapiConstantTimeEquals(entry->second.browser, Hash(browser))) {
			return false;
		}
		request = entry->second;
		return true;
	}

	//! True the first time only.
	bool SendToLogin(const string &id) {
		std::lock_guard<std::mutex> guard(lock);
		auto entry = pending.find(id);
		return entry != pending.end() && !std::exchange(entry->second.sent_to_login, true);
	}

	//! True for one caller only.
	bool TakePending(const string &id) {
		std::lock_guard<std::mutex> guard(lock);
		return pending.erase(id) > 0;
	}

	//===--- Codes ---===//

	string AddCode(Code code) {
		const auto text = QuackapiRandomToken();
		std::lock_guard<std::mutex> guard(lock);
		for (auto entry = codes.begin(); entry != codes.end();) {
			entry = Now() - entry->second.created_at > USED_CODE_SECONDS ? codes.erase(entry) : std::next(entry);
		}
		codes[Hash(text)] = std::move(code);
		return text;
	}

	//! Takes a code that `matches` the one who presents it, and gives it the ID of the grant it is for. A code is good
	//! once: any attempt uses it up. In `replayed`, the grant that a second good attempt must end.
	bool TakeCode(const string &text, const std::function<bool(const Code &)> &matches, Code &code, string &replayed) {
		std::lock_guard<std::mutex> guard(lock);
		auto entry = codes.find(Hash(text));
		if (entry == codes.end()) {
			return false;
		}
		auto &found = entry->second;
		const bool good = matches(found);
		if (!found.grant_id.empty()) {
			if (good) {
				found.replayed = true;
				replayed = found.grant_id;
			}
			return false;
		}
		found.grant_id = QuackapiBase64UrlEncode(QuackapiSha256(QuackapiRandomToken()).substr(0, 16));
		if (!good || Now() - found.created_at > CODE_SECONDS) {
			return false;
		}
		code = found;
		return true;
	}

	bool WasReplayed(const string &text) {
		std::lock_guard<std::mutex> guard(lock);
		auto entry = codes.find(Hash(text));
		return entry != codes.end() && entry->second.replayed;
	}

	//===--- Grants ---===//

	bool FindGrant(const string &id, Grant &grant) {
		std::lock_guard<std::mutex> guard(lock);
		auto entry = grants.find(id);
		if (entry == grants.end() || entry->second.expires_at <= Now()) {
			return false;
		}
		grant = entry->second;
		return true;
	}

	bool FindFamily(const string &family, Grant &grant) {
		std::lock_guard<std::mutex> guard(lock);
		for (auto &entry : grants) {
			if (QuackapiConstantTimeEquals(entry.second.family, family) && entry.second.expires_at > Now()) {
				grant = entry.second;
				return true;
			}
		}
		return false;
	}

	void AddGrant(DatabaseInstance &db, const Grant &grant) {
		std::lock_guard<std::mutex> writing(write_lock);
		Tables tables(db);
		vector<string> expired;
		{
			std::lock_guard<std::mutex> guard(lock);
			for (auto &entry : grants) {
				if (entry.second.expires_at <= Now()) {
					expired.push_back(entry.first);
				}
			}
		}
		for (auto &id : expired) {
			tables.Delete("oauth_grants", "grant_id", id);
		}
		tables.Save(grant);
		std::lock_guard<std::mutex> guard(lock);
		for (auto &id : expired) {
			grants.erase(id);
		}
		grants[grant.id] = grant;
	}

	//! Puts `next` in place of the grant that still has the refresh token `used`. False when it has another by now, or
	//! is gone.
	bool Rotate(DatabaseInstance &db, const Grant &next, const string &used) {
		std::lock_guard<std::mutex> writing(write_lock);
		{
			std::lock_guard<std::mutex> guard(lock);
			auto entry = grants.find(next.id);
			if (entry == grants.end() || entry->second.refresh != used) {
				return false;
			}
		}
		Tables(db).Save(next);
		std::lock_guard<std::mutex> guard(lock);
		grants[next.id] = next;
		return true;
	}

	//! Its tokens stop at once. Throws when the file still has it, and would bring it back at the next start.
	bool Revoke(DatabaseInstance &db, const string &id) {
		std::lock_guard<std::mutex> writing(write_lock);
		{
			std::lock_guard<std::mutex> guard(lock);
			if (grants.erase(id) == 0) {
				return false;
			}
		}
		Tables(db).Delete("oauth_grants", "grant_id", id);
		return true;
	}

	vector<Grant> Grants() {
		std::lock_guard<std::mutex> guard(lock);
		vector<Grant> all;
		for (auto &grant : grants) {
			if (grant.second.expires_at > Now()) {
				all.push_back(grant.second);
			}
		}
		return all;
	}

	//===--- Client ID metadata documents ---===//

	bool FindDocument(const string &url, Client &client) {
		std::lock_guard<std::mutex> guard(lock);
		auto entry = documents.find(url);
		if (entry == documents.end() || entry->second.second <= Now()) {
			return false;
		}
		client = entry->second.first;
		return true;
	}

	void KeepDocument(const Client &client, int64_t seconds) {
		std::lock_guard<std::mutex> guard(lock);
		if (documents.size() >= MAX_DOCUMENTS) {
			documents.clear();
		}
		documents[client.id] = {client, Now() + seconds};
	}

	//! Addresses that strangers name are fetched by at most this many workers at a time.
	std::atomic<int> fetching {0};

private:
	std::atomic<bool> loaded {false};
	//! Held while a client or a grant is written, and taken before `lock`.
	std::mutex write_lock;
	std::mutex lock;
	std::map<string, Client> clients;
	std::map<string, Grant> grants;
	std::map<string, std::pair<Client, int64_t>> documents;
	unordered_map<string, Pending> pending;
	unordered_map<string, Code> codes;
};

//===--------------------------------------------------------------------===//
// Answers
//===--------------------------------------------------------------------===//

using Request = quackapi_httplib::Request;
using Response = quackapi_httplib::Response;

void Json(Response &res, int status, const string &body) {
	res.status = status;
	res.set_header("Cache-Control", "no-store");
	res.set_content(body, "application/json");
}

void Refuse(Response &res, int status, const string &error, const string &description) {
	Json(res, status, "{\"error\":" + Quote(error) + ",\"error_description\":" + Quote(description) + "}");
}

void Redirect(Response &res, const string &location) {
	// 303: the browser must not send a password on to the next address (RFC 9700 4.12).
	res.status = 303;
	res.set_header("Location", location);
	res.set_header("Cache-Control", "no-store");
	res.set_header("Referrer-Policy", "no-referrer");
}

constexpr const char *STYLE =
    "body{font:16px/1.5 system-ui,sans-serif;max-width:27rem;margin:8vh auto;padding:0 1.25rem;color:#1c1c1c;"
    "background:#fff}h1{font-size:1.35rem;line-height:1.3}h1,p,li,dd{overflow-wrap:anywhere}label{display:block;"
    "margin:1rem 0 .25rem}input{font:inherit;box-sizing:border-box;width:100%;padding:.55rem;border:1px solid #767676;"
    "border-radius:6px;background:inherit;color:inherit}button{font:inherit;padding:.6rem 1.25rem;margin:1.5rem .5rem "
    "0 "
    "0;border:1px solid #767676;border-radius:6px;background:inherit;color:inherit;cursor:pointer}button.yes{"
    "background:#1a5fb4;border-color:#1a5fb4;color:#fff}.note{border-left:4px solid #c64600;padding-left:.75rem}"
    "a{color:#1a5fb4}@media(prefers-color-scheme:dark){body{background:#1c1c1c;color:#eee}a{color:#99c1f1}}";

//! `body` is HTML.
void Page(Response &res, int status, const string &title, const string &body) {
	static const string STYLE_HASH = QuackapiBase64Encode(QuackapiSha256(STYLE));
	res.status = status;
	res.set_header("Cache-Control", "no-store");
	// No form-action: Chrome applies it to the redirect after the form too, which goes to the assistant's address.
	res.set_header("Content-Security-Policy", "default-src 'none'; style-src 'sha256-" + STYLE_HASH +
	                                              "'; base-uri 'none'; frame-ancestors 'none'");
	res.set_header("X-Frame-Options", "DENY");
	res.set_header("X-Content-Type-Options", "nosniff");
	// Not no-referrer, with which a browser sends "Origin: null" for the form.
	res.set_header("Referrer-Policy", "same-origin");
	res.set_content("<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" "
	                "content=\"width=device-width,initial-scale=1\"><title>" +
	                    title + "</title><style>" + STYLE + "</style></head><body><main><h1>" + title + "</h1>" + body +
	                    "</main></body></html>",
	                "text/html; charset=utf-8");
}

void Stop(Response &res, int status, const string &text, const string &more = string()) {
	Page(res, status, "This sign-in cannot go on", "<p>" + Html(text) + "</p>" + more);
}

//! Fields of a query or a form. OAuth allows each at most once.
class Fields {
public:
	bool Read(const string &text) {
		for (auto &pair : StringUtil::Split(text, '&')) {
			if (pair.empty()) {
				continue;
			}
			const auto equals = pair.find('=');
			auto name = quackapi_httplib::decode_query_component(pair.substr(0, equals), true);
			auto value = equals == string::npos
			                 ? string()
			                 : quackapi_httplib::decode_query_component(pair.substr(equals + 1), true);
			if (!QuackapiIsValidUtf8(name) || !QuackapiIsValidUtf8(value) ||
			    !values.emplace(std::move(name), std::move(value)).second) {
				return false;
			}
		}
		return true;
	}
	string operator[](const string &name) const {
		auto value = values.find(name);
		return value == values.end() ? string() : value->second;
	}
	bool Has(const string &name) const {
		return values.count(name) > 0;
	}

private:
	unordered_map<string, string> values;
};

string QueryText(const Request &req) {
	const auto start = req.target.find('?');
	return start == string::npos ? string() : req.target.substr(start + 1);
}

bool IsMedia(const string &header, const string &wanted) {
	return StringUtil::Lower(QuackapiTrim(header.substr(0, header.find(';')))) == wanted;
}

//===--------------------------------------------------------------------===//
// The endpoints
//===--------------------------------------------------------------------===//

class OAuthServer {
public:
	OAuthServer(DatabaseInstance &db_p, const QuackapiAuth &auth_p, const Request &req_p, const string &network_p,
	            Response &res_p)
	    : db(db_p), state(QuackapiState::Get(db_p)), registry(*(registry_owner = OAuthRegistry::Get(db_p))),
	      auth(auth_p), req(req_p), network(network_p), res(res_p) {
	}

	void Handle() {
		if (req.path == METADATA_PATH) {
			if (Method("GET")) {
				Metadata();
			}
		} else if (req.path == AUTHORIZE_PATH) {
			if (Method("GET")) {
				Authorize();
			}
		} else if (req.path == CONSENT_PATH) {
			if (req.method == "POST" || Method("GET")) {
				Consent();
			}
		} else if (Method("POST")) {
			if (req.path == REGISTER_PATH) {
				Register();
			} else if (req.path == TOKEN_PATH) {
				Token();
			} else {
				RevokeToken();
			}
		}
	}

private:
	bool Method(const string &method) {
		// For assistants that run in a web page. The pages for people take no calls from other sites.
		const bool open = req.path != AUTHORIZE_PATH && req.path != CONSENT_PATH;
		if (req.method == method || (method == "GET" && req.method == "HEAD" && open)) {
			return true;
		}
		res.set_header("Allow", open ? method + ", OPTIONS" : method);
		if (open && req.method == "OPTIONS") {
			res.status = 204;
			return false;
		}
		Json(res, 405, "{\"detail\":\"Method Not Allowed\"}");
		return false;
	}

	bool Allowed(const string &what, const string &who, int limit) {
		int retry_after = 0;
		if (state.AllowRateLimit("quackapi oauth " + what, who, limit, 60, retry_after)) {
			return true;
		}
		res.set_header("Retry-After", std::to_string(retry_after));
		return false;
	}

	void Metadata() {
		vector<string> scopes;
		for (auto &scope : StringUtil::Split(QuackapiOAuthScopes(state, auth.name), ' ')) {
			if (!scope.empty()) {
				scopes.push_back(scope);
			}
		}
		auto address = [&](const char *path) {
			return Quote(auth.issuer + path);
		};
		Json(res, 200,
		     "{\"issuer\":" + Quote(auth.issuer) + ",\"authorization_endpoint\":" + address(AUTHORIZE_PATH) +
		         ",\"token_endpoint\":" + address(TOKEN_PATH) + ",\"registration_endpoint\":" + address(REGISTER_PATH) +
		         ",\"revocation_endpoint\":" + address(REVOKE_PATH) + ",\"scopes_supported\":" + JsonList(scopes) +
		         ",\"response_types_supported\":[\"code\"],\"response_modes_supported\":[\"query\"],"
		         "\"grant_types_supported\":[\"authorization_code\",\"refresh_token\"],"
		         "\"token_endpoint_auth_methods_supported\":[\"none\"],"
		         "\"revocation_endpoint_auth_methods_supported\":[\"none\"],"
		         "\"code_challenge_methods_supported\":[\"S256\"],"
		         "\"authorization_response_iss_parameter_supported\":true,"
		         "\"client_id_metadata_document_supported\":" +
		         (CanFetchDocuments() ? "true" : "false") + "}");
	}

	//===--- Clients ---===//

	bool Development() const {
		return !StringUtil::StartsWith(auth.issuer, "https://");
	}
	bool CanFetchDocuments() const {
		return Development() || HTTPUtil::Get(db).GetName() != "Built-In";
	}

	//! RFC 7591. Whatever a client asks for, it gets to be a public client with PKCE; the answer says so.
	void Register() {
		if (!Allowed("register", network, REGISTER_LIMIT)) {
			return Refuse(res, 429, "temporarily_unavailable", "Too many registrations; try again later");
		}
		auto document =
		    req.body.size() <= MAX_BODY_BYTES && IsMedia(req.get_header_value("Content-Type"), "application/json")
		        ? QuackapiReadJson(req.body)
		        : QuackapiReadJson("");
		auto root = document ? yyjson_doc_get_root(document.get()) : nullptr;
		if (!yyjson_is_obj(root)) {
			return Refuse(res, 400, "invalid_client_metadata", "Expected a JSON object of at most 16 KB");
		}
		Client client;
		auto error = ReadClient(root, client);
		if (!error.empty()) {
			return Refuse(res, 400, "invalid_redirect_uri", error);
		}
		client.id = "client-" + QuackapiRandomToken().substr(0, 22);
		client.created_at = Now();
		registry.AddClient(db, client);
		Json(res, 201,
		     "{\"client_id\":" + Quote(client.id) + ",\"client_id_issued_at\":" + std::to_string(client.created_at) +
		         ",\"client_name\":" + Quote(client.name) + ",\"redirect_uris\":" + JsonList(client.redirect_uris) +
		         ",\"grant_types\":[\"authorization_code\",\"refresh_token\"],\"response_types\":[\"code\"],"
		         "\"token_endpoint_auth_method\":\"none\"}");
	}

	//! The name and addresses of a client's metadata. Returns an error, or "".
	static string ReadClient(yyjson_val *root, Client &client) {
		client.name = DisplayName(QuackapiJsonString(yyjson_obj_get(root, "client_name")));
		auto uris = yyjson_obj_get(root, "redirect_uris");
		if (!yyjson_is_arr(uris) || yyjson_arr_size(uris) == 0 || yyjson_arr_size(uris) > MAX_REDIRECT_URIS) {
			return "redirect_uris must be a list of 1 to 10 addresses";
		}
		size_t index, count;
		yyjson_val *uri;
		yyjson_arr_foreach(uris, index, count, uri) {
			Address address;
			client.redirect_uris.push_back(QuackapiJsonString(uri));
			if (!ReadAddress(client.redirect_uris.back(), address)) {
				return "a redirect address must use https, or http on localhost, and have no fragment";
			}
		}
		return "";
	}

	//! A client ID that is an address describes itself there (draft-ietf-oauth-client-id-metadata-document). Returns an
	//! error, or "".
	string FetchClient(const string &url, Client &client) {
		if (registry.FindDocument(url, client)) {
			return "";
		}
		Address address;
		const auto path_end = MinValue<idx_t>(url.find('?'), url.size());
		if (!ReadAddress(url, address) || address.rest.size() < 2 || address.rest[0] != '/' ||
		    QuackapiHasDotSegment(url.substr(0, path_end)) || (!address.https && !Development())) {
			return "The client ID is not an address that can describe a client.";
		}
		if (!CanFetchDocuments()) {
			return "This server cannot look up assistants by address. The assistant has to register instead.";
		}
		if (!Allowed("document", network, DOCUMENT_LIMIT)) {
			return "Too many new assistants were looked up from your network. Try again in a minute.";
		}
		if (registry.fetching.fetch_add(1) >= MAX_DOCUMENT_FETCHES) {
			registry.fetching--;
			return "The server is busy. Try again in a moment.";
		}
		QuackapiHttpFetchResult answer;
		try {
			if (!address.https || QuackapiIsPublicHttps(url)) {
				answer = QuackapiHttpFetch::Trusted(db, url, nullptr, {{"Accept", "application/json"}},
				                                    DOCUMENT_TIMEOUT_MS, MAX_DOCUMENT_BYTES);
			}
		} catch (std::exception &) {
			answer.status = HTTPStatusCode::INVALID;
		}
		registry.fetching--;
		const auto media =
		    answer.headers.HasHeader("Content-Type") ? answer.headers.GetHeaderValue("Content-Type") : "";
		const auto type = StringUtil::Lower(QuackapiTrim(media.substr(0, media.find(';'))));
		auto document = answer.request_error.empty() && answer.status == HTTPStatusCode::OK_200 &&
		                        (type == "application/json" || StringUtil::EndsWith(type, "+json"))
		                    ? QuackapiReadJson(answer.body)
		                    : QuackapiReadJson("");
		auto root = document ? yyjson_doc_get_root(document.get()) : nullptr;
		if (!yyjson_is_obj(root) || QuackapiJsonString(yyjson_obj_get(root, "client_id")) != url) {
			return "The description of the assistant at its client ID could not be read.";
		}
		auto method = yyjson_obj_get(root, "token_endpoint_auth_method");
		if (yyjson_obj_get(root, "client_secret") || (method && QuackapiJsonString(method) != "none")) {
			return "The assistant wants to identify itself in a way that this server does not know.";
		}
		if (!Offers(root, "grant_types", "authorization_code") || !Offers(root, "response_types", "code")) {
			return "The assistant does not sign users in the way this server does.";
		}
		client.id = url;
		if (!ReadClient(root, client).empty()) {
			return "The description of the assistant has no usable redirect address.";
		}
		registry.KeepDocument(client, MaxAge(answer.headers));
		return "";
	}

	//! Whether a list of the client's metadata has `value`. One that is left out has the default, which is ours.
	static bool Offers(yyjson_val *root, const char *list, const char *value) {
		auto values = yyjson_obj_get(root, list);
		bool found = !values;
		size_t index, count;
		yyjson_val *entry;
		yyjson_arr_foreach(values, index, count, entry) {
			found = found || QuackapiJsonString(entry) == value;
		}
		return found;
	}

	static int64_t MaxAge(const HTTPHeaders &headers) {
		const auto control = headers.HasHeader("Cache-Control") ? headers.GetHeaderValue("Cache-Control") : "";
		for (auto &part : StringUtil::Split(StringUtil::Lower(control), ',')) {
			const auto directive = QuackapiTrim(part);
			if (directive == "no-store" || directive == "no-cache") {
				return 60;
			}
			const auto digits = StringUtil::StartsWith(directive, "max-age=") ? directive.substr(8) : string();
			if (!digits.empty() && digits.size() < 10 && digits.find_first_not_of("0123456789") == string::npos) {
				return MaxValue<int64_t>(60, MinValue<int64_t>(MAX_DOCUMENT_SECONDS, std::stoll(digits)));
			}
		}
		return DOCUMENT_SECONDS;
	}

	//===--- Consent ---===//

	string CookieName() const {
		// __Host- keeps other hosts of the domain from planting one.
		return Development() ? "oauth" : "__Host-oauth";
	}
	string BrowserCookie() const {
		return QuackapiCookieValue(req.get_header_value("Cookie"), CookieName());
	}

	static string Back(const Pending &request, const vector<std::pair<string, string>> &fields) {
		auto location = request.redirect_uri;
		for (auto &field : fields) {
			if (!field.second.empty()) {
				location += (location.find('?') == string::npos ? "?" : "&") + field.first + "=" +
				            QuackapiUrlEncode(field.second);
			}
		}
		return location;
	}
	string BackWithError(const Pending &request, const string &error) const {
		return Back(request, {{"error", error}, {"state", request.state}, {"iss", auth.issuer}});
	}

	void Authorize() {
		if (!Allowed("authorize", network, AUTHORIZE_LIMIT)) {
			return Stop(res, 429, "Too many sign-ins were started from your network. Try again in a minute.");
		}
		Fields query;
		const auto text = QueryText(req);
		if (text.size() > MAX_QUERY_BYTES || !query.Read(text)) {
			return Stop(res, 400, "The assistant sent a request that cannot be read.");
		}
		Pending request;
		const auto client_id = query["client_id"];
		if (client_id.find("://") != string::npos) {
			auto error = FetchClient(client_id, request.client);
			if (!error.empty()) {
				return Stop(res, 400, error);
			}
		} else if (!registry.FindClient(client_id, request.client)) {
			return Stop(
			    res, 400,
			    "This server does not know the assistant. Remove the connection in the assistant and add it again.");
		}
		request.redirect_uri = query["redirect_uri"];
		if (request.redirect_uri.empty() && request.client.redirect_uris.size() == 1) {
			request.redirect_uri = request.client.redirect_uris[0];
		}
		if (!IsRegistered(request.client.redirect_uris, request.redirect_uri)) {
			return Stop(res, 400, "The address to go back to is not one that the assistant has registered.");
		}
		request.state = query["state"];
		request.challenge = query["code_challenge"];
		string error, reason;
		if (query["response_type"] != "code") {
			error = "unsupported_response_type";
			reason = "It did not ask for a code.";
		} else if (query["code_challenge_method"] != "S256" || request.challenge.size() != 43) {
			error = "invalid_request";
			reason = "It does not protect the sign-in with PKCE (S256).";
		} else if (query.Has("resource") && !IsResource(query["resource"], auth)) {
			error = "invalid_target";
			reason = "It asked for access to another server.";
		}
		if (!error.empty()) {
			// A link and not a redirect: anyone can register an address and write a link to this page (RFC 9700 4.11).
			return Stop(res, 400, reason,
			            "<p><a href=\"" + Html(BackWithError(request, error)) + "\">Go back to " +
			                Html(HostOf(request.redirect_uri)) + "</a></p>");
		}
		// Checked, and up to 16 KB for each request that waits.
		request.client.redirect_uris.clear();
		request.scope = KnownScopes(query["scope"]);

		auto browser = BrowserCookie();
		if (browser.size() != 43) {
			browser = QuackapiRandomToken();
		}
		request.browser = Hash(browser);
		request.expires_at = Now() + CONSENT_SECONDS;
		const auto id = QuackapiRandomToken();
		registry.AddPending(id, std::move(request));
		res.set_header("Set-Cookie", CookieName() + "=" + browser +
		                                 "; Path=/; Max-Age=" + std::to_string(CONSENT_SECONDS) +
		                                 "; HttpOnly; SameSite=Lax" + (Development() ? "" : "; Secure"));
		Redirect(res, string(CONSENT_PATH) + "?request=" + id);
	}

	//! Those of the scopes that a tool asks for, or all of them when none is named. Others are left out, which the
	//! token answer tells.
	string KnownScopes(const string &wanted) const {
		const auto known = QuackapiOAuthScopes(state, auth.name);
		return QuackapiTrim(wanted).empty() ? known : Common(wanted, known);
	}
	static string Common(const string &some, const string &others) {
		vector<string> common;
		for (auto &scope : StringUtil::Split(some, ' ')) {
			if (!scope.empty() && QuackapiScopesInclude(others, scope) &&
			    std::find(common.begin(), common.end(), scope) == common.end()) {
				common.push_back(scope);
			}
		}
		return StringUtil::Join(common, " ");
	}

	static string HostOf(const string &url) {
		Address address;
		ReadAddress(url, address);
		return address.host;
	}

	//! Only a form that this page made for this browser, this request and this user counts as a yes.
	string FormToken(const string &id, const string &browser, const string &user) const {
		return QuackapiBase64UrlEncode(
		    QuackapiHmacSha256(registry.key, "consent\n" + id + "\n" + browser + "\n" + user));
	}

	void Consent() {
		Fields query, form;
		const bool answered = req.method == "POST";
		if (!query.Read(QueryText(req)) ||
		    (answered && (req.body.size() > MAX_BODY_BYTES || !form.Read(req.body) ||
		                  !IsMedia(req.get_header_value("Content-Type"), "application/x-www-form-urlencoded")))) {
			return Stop(res, 400, "The request cannot be read.");
		}
		if (answered && !FromThisSite()) {
			return Stop(res, 403, "The form was sent from another site. Open this server at " + auth.issuer + ".");
		}
		const auto id = answered ? form["request"] : query["request"];
		const auto browser = BrowserCookie();
		Pending request;
		if (!registry.FindPending(id, browser, request)) {
			return Stop(
			    res, 400,
			    "The request is no longer valid, or was started in another browser. Start again in the assistant.");
		}
		User user;
		if (auth.users_login) {
			QuackapiLoginOptions login;
			if (!QuackapiState::Get(db).Find(auth.users_from, login)) {
				return Stop(res, 503, "Nobody can sign in at the moment.");
			}
			string error;
			if (!LoggedIn(login, user, error)) {
				if (!error.empty()) {
					return Stop(res, 403, error);
				}
				const auto address =
				    login.path + "?return_to=" + QuackapiUrlEncode(string(CONSENT_PATH) + "?request=" + id);
				if (registry.SendToLogin(id)) {
					return Redirect(res, address);
				}
				// Been there already. Sending the browser again could go round for ever.
				return Page(res, 200, "Sign in first",
				            "<p>You are not signed in.</p><p><a href=\"" + Html(address) + "\">Sign in</a></p>");
			}
		}
		const auto form_token = FormToken(id, browser, user.id);
		if (!answered) {
			return ConsentPage(200, id, request, user, form_token, "");
		}
		if (!QuackapiConstantTimeEquals(form["form_token"], form_token)) {
			return Stop(res, 403, "The form is not valid. Start again in the assistant.");
		}
		if (form["answer"] != "allow") {
			if (registry.TakePending(id)) {
				return Redirect(res, BackWithError(request, "access_denied"));
			}
			return Stop(res, 400, "The request was answered already.");
		}
		if (!auth.users_login) {
			string error;
			const auto status = CheckPassword(form["username"], form["password"], user, error);
			if (status != 200) {
				return ConsentPage(status, id, request, user, form_token, error);
			}
		}
		if (!registry.TakePending(id)) {
			return Stop(res, 400, "The request was answered already.");
		}
		Code code;
		code.request = request;
		code.request.scope = Common(request.scope, user.Scopes());
		code.user = std::move(user);
		code.auth_name = auth.name;
		code.users = UsersOf(auth);
		code.resource = auth.audience;
		code.created_at = Now();
		const auto text = registry.AddCode(std::move(code));
		Redirect(res, Back(request, {{"code", text}, {"state", request.state}, {"iss", auth.issuer}}));
	}

	//! Browsers say where a form was sent from. Other programs do not, and have no visitor's cookies either.
	bool FromThisSite() const {
		const auto site = req.get_header_value("Sec-Fetch-Site");
		return (!req.has_header("Origin") || req.get_header_value("Origin") == auth.issuer) &&
		       (site.empty() || site == "same-origin");
	}

	//! Returns the status to answer with, 200 for the right password.
	int CheckPassword(const string &name, const string &password, User &user, string &error) {
		if (!Allowed("password", network, PASSWORD_LIMIT) ||
		    !Allowed("password name", StringUtil::Lower(name).substr(0, 200), PASSWORD_NAME_LIMIT)) {
			error = "Too many tries. Wait a minute.";
			return 429;
		}
		QuackapiAuth users;
		if (!state.GetAuth(auth.users_from, users) || users.kind != QuackapiAuthKind::BASIC) {
			error = "Nobody can sign in at the moment.";
			return 503;
		}
		error = "The user name or the password is wrong.";
		// HTTP Basic, which the scheme is for, ends the name at the first colon.
		if (name.empty() || name.find(':') != string::npos) {
			return 403;
		}
		auto checked = VerifyAuthScheme(db, users.name, name + ":" + password);
		if (!checked.ok) {
			if (checked.status == 503) {
				error = "Nobody can sign in at the moment.";
				fprintf(stderr, "quackapi auth %s: %s\n", users.name.c_str(), checked.reason.c_str());
			}
			return checked.status == 503 ? 503 : 403;
		}
		if (!ReadPasswordUser(users, name, user)) {
			return 403;
		}
		return 200;
	}

	//! The user as the BASIC scheme's query describes them now. False when they are gone.
	bool ReadPasswordUser(const QuackapiAuth &users, const string &name, User &user) const {
		string hash;
		User found;
		if (!QuackapiFindUser(db, users, name, hash, found.claims) || hash.empty()) {
			return false;
		}
		found.id = name;
		found.password_check = Hash("password\n" + hash);
		KeepScopes(found);
		user = std::move(found);
		return true;
	}

	//! The user of the session that CREATE LOGIN started. With an error, they may not enter.
	bool LoggedIn(const QuackapiLoginOptions &login, User &user, string &error) const {
		const case_insensitive_map_t<string> headers {{"Cookie", req.get_header_value("Cookie")}};
		auto session = CheckAuth(db, login.session, headers, [](const string &) { return string(); });
		if (!session.ok || session.claims["login"] != login.name || session.claims["sub"].empty()) {
			return false;
		}
		for (auto name : {"iss", "aud", "exp", "iat", "nbf"}) {
			session.claims.erase(name);
		}
		user.id = session.claims["sub"];
		user.claims = std::move(session.claims);
		if (!MayEnter(login, user)) {
			error = "Your account may not use this server.";
			return false;
		}
		return true;
	}

	bool MayEnter(const QuackapiLoginOptions &login, User &user) const {
		if (!QuackapiLoginAllows(db, login, user.claims)) {
			return false;
		}
		KeepScopes(user);
		return true;
	}

	//! One claim says what the user may do; what the assistant may do is compared with it.
	static void KeepScopes(User &user) {
		const auto scopes = QuackapiTrim(QuackapiGrantedScopes(user.claims));
		for (auto name : {"scope", "scp", "permissions"}) {
			user.claims.erase(name);
		}
		if (!scopes.empty()) {
			user.claims["scope"] = scopes;
		}
	}

	void ConsentPage(int status, const string &id, const Pending &request, const User &user, const string &form_token,
	                 const string &error) {
		const auto host = HostOf(request.redirect_uri);
		Address back;
		ReadAddress(request.redirect_uri, back);
		const auto name = request.client.name.empty() ? string("An assistant without a name") : request.client.name;
		const bool described = request.client.id.find("://") != string::npos;
		string body = "<p><strong>" + Html(name) + "</strong> wants to use <strong>" +
		              Html(auth.issuer.substr(auth.issuer.find("://") + 3)) + "</strong> as you.</p>";
		body += described ? "<p>It is described at <strong>" + Html(HostOf(request.client.id)) +
		                        "</strong>. The name is its own word.</p>"
		                  : "<p>The name is its own word. Nobody has checked it.</p>";
		if (back.Loopback()) {
			body += "<p class=\"note\">You will be sent to a program on <strong>this computer</strong> (" + Html(host) +
			        "). Go on only if you have just started this in a program that you trust.</p>";
		} else {
			body += "<p class=\"note\">You will be sent to <strong>" + Html(host) +
			        "</strong>. Go on only if you know it and have just started this there.</p>";
		}
		const auto scopes = user.id.empty() ? request.scope : Common(request.scope, user.Scopes());
		if (!scopes.empty()) {
			body += "<p>It asks for these permissions:</p><ul>";
			for (auto &scope : StringUtil::Split(scopes, ' ')) {
				body += "<li>" + Html(scope) + "</li>";
			}
			body += "</ul>";
		}
		if (!error.empty()) {
			body += "<p role=\"alert\"><strong>" + Html(error) + "</strong></p>";
		}
		body += string("<form method=\"post\" action=\"") + CONSENT_PATH +
		        "\"><input type=\"hidden\" name=\"request\" value=\"" + Html(id) +
		        "\"><input type=\"hidden\" name=\"form_token\" value=\"" + Html(form_token) + "\">";
		if (auth.users_login) {
			auto shown = user.claims.find("username");
			for (auto claim : {"email", "name", "sub"}) {
				if (shown == user.claims.end()) {
					shown = user.claims.find(claim);
				}
			}
			body += "<p>You are signed in as <strong>" + Html(DisplayName(shown->second)) + "</strong>.</p>";
		} else {
			body += "<label for=\"username\">User name</label><input id=\"username\" name=\"username\" "
			        "autocomplete=\"username\" autocapitalize=\"none\" spellcheck=\"false\" required>"
			        "<label for=\"password\">Password</label><input id=\"password\" name=\"password\" "
			        "type=\"password\" autocomplete=\"current-password\" required>";
		}
		body += "<button class=\"yes\" name=\"answer\" value=\"allow\">Allow</button>"
		        "<button name=\"answer\" value=\"deny\" formnovalidate>Cancel</button></form>";
		Page(res, status, "Allow this assistant?", body);
	}

	//===--- Tokens ---===//

	//! Reads the form of the token and revocation endpoints. False after answering an error.
	bool ReadTokenForm(Fields &form) {
		if (!Allowed("token", network, TOKEN_LIMIT)) {
			Refuse(res, 429, "temporarily_unavailable", "Too many requests; try again later");
			return false;
		}
		if (!IsMedia(req.get_header_value("Content-Type"), "application/x-www-form-urlencoded") ||
		    req.body.size() > MAX_BODY_BYTES || !form.Read(req.body)) {
			Refuse(res, 400, "invalid_request", "Expected a form with each field at most once");
			return false;
		}
		// No client has a secret here. One that sends one takes itself for another client.
		if (req.has_header("Authorization") || form.Has("client_secret") || form.Has("client_assertion")) {
			if (req.has_header("Authorization")) {
				res.set_header("WWW-Authenticate", "Basic realm=\"oauth\"");
			}
			Refuse(res, 401, "invalid_client", "Clients of this server have no secret; send client_id alone");
			return false;
		}
		if (form["client_id"].empty()) {
			Refuse(res, 400, "invalid_request", "client_id is missing");
			return false;
		}
		return true;
	}

	void Token() {
		Fields form;
		if (!ReadTokenForm(form)) {
			return;
		}
		if (form.Has("resource") && !IsResource(form["resource"], auth)) {
			return Refuse(res, 400, "invalid_target", "This server issues tokens for " + auth.audience + " only");
		}
		const auto type = form["grant_type"];
		if (type == "authorization_code") {
			ExchangeCode(form);
		} else if (type == "refresh_token") {
			Refresh(form);
		} else {
			Refuse(res, 400, "unsupported_grant_type", "Expected authorization_code or refresh_token");
		}
	}

	void ExchangeCode(const Fields &form) {
		const auto refused = "The code is wrong, used or older than a minute, or not for this client";
		const auto verifier = form["code_verifier"];
		Code code;
		string replayed;
		const bool taken = registry.TakeCode(
		    form["code"],
		    [&](const Code &known) {
			    // OAuth 2.1 no longer has redirect_uri here; a client that sends it must send the same one.
			    return known.request.client.id == form["client_id"] &&
			           (!form.Has("redirect_uri") || form["redirect_uri"] == known.request.redirect_uri) &&
			           verifier.size() >= 43 && verifier.size() <= 128 &&
			           QuackapiConstantTimeEquals(Hash(verifier), known.request.challenge) && IsOurs(auth, known);
		    },
		    code, replayed);
		if (!replayed.empty()) {
			registry.Revoke(db, replayed);
		}
		// A code lasts a minute, in which the user can be deleted or get a new password.
		if (!taken || !StillWelcome(code.user)) {
			return Refuse(res, 400, "invalid_grant", refused);
		}
		Grant grant;
		grant.id = code.grant_id;
		grant.auth_name = auth.name;
		grant.users = UsersOf(auth);
		grant.resource = auth.audience;
		grant.client_id = code.request.client.id;
		grant.client_name = code.request.client.name;
		grant.user = code.user;
		grant.scope = Common(code.request.scope, code.user.Scopes());
		grant.created_at = Now();
		const auto family = QuackapiRandomToken();
		grant.family = Hash(family);
		string access, refresh;
		Issue(grant, grant.scope, family, access, refresh);
		registry.AddGrant(db, grant);
		if (registry.WasReplayed(form["code"])) {
			registry.Revoke(db, grant.id);
			return Refuse(res, 400, "invalid_grant", refused);
		}
		AnswerTokens(access, refresh, grant.scope);
	}

	void Refresh(const Fields &form) {
		const auto refused = "The refresh token is wrong, used or expired, or its user may no longer sign in";
		const auto token = form["refresh_token"];
		const auto dot = token.find('.');
		const auto family = token.substr(0, dot);
		Grant grant;
		if (dot == string::npos || !registry.FindFamily(Hash(family), grant) || grant.client_id != form["client_id"] ||
		    !IsOurs(auth, grant)) {
			return Refuse(res, 400, "invalid_grant", refused);
		}
		const auto used = Hash(token.substr(dot + 1));
		if (!QuackapiConstantTimeEquals(grant.refresh, used)) {
			// Used before, so two parties have it and nobody can tell which one this is (OAuth 2.1 4.3.1).
			registry.Revoke(db, grant.id);
			return Refuse(res, 400, "invalid_grant", refused);
		}
		if (!StillWelcome(grant.user)) {
			registry.Revoke(db, grant.id);
			return Refuse(res, 400, "invalid_grant", refused);
		}
		// The user can have lost a scope since.
		const auto held = Common(grant.scope, grant.user.Scopes());
		const auto wanted = QuackapiTrim(form["scope"]);
		if (!QuackapiScopesInclude(grant.scope, wanted)) {
			return Refuse(res, 400, "invalid_scope", "The user did not allow that scope");
		}
		const auto scope = wanted.empty() ? held : Common(wanted, held);
		string access, refresh;
		Issue(grant, scope, family, access, refresh);
		if (!registry.Rotate(db, grant, used)) {
			registry.Revoke(db, grant.id);
			return Refuse(res, 400, "invalid_grant", refused);
		}
		AnswerTokens(access, refresh, scope);
	}

	//! Asks for the user again, and brings their claims up to date. Throws when that cannot be done now.
	bool StillWelcome(User &user) const {
		if (!auth.users_login) {
			QuackapiAuth users;
			if (!state.GetAuth(auth.users_from, users) || users.kind != QuackapiAuthKind::BASIC) {
				throw InvalidInputException("auth \"%s\" does not exist", auth.users_from);
			}
			const auto check = user.password_check;
			return ReadPasswordUser(users, user.id, user) && user.password_check == check;
		}
		QuackapiLoginOptions login;
		if (!QuackapiState::Get(db).Find(auth.users_from, login)) {
			throw InvalidInputException("login \"%s\" does not exist", auth.users_from);
		}
		return MayEnter(login, user);
	}

	//! New tokens for a grant, which gets their hashes and a new end.
	void Issue(Grant &grant, const string &scope, const string &family, string &access, string &refresh) const {
		const auto now = Now();
		const auto claims = "{\"iss\":" + Quote(auth.issuer) + ",\"aud\":" + Quote(auth.audience) +
		                    ",\"sub\":" + Quote(grant.user.id) + ",\"client_id\":" + Quote(grant.client_id) +
		                    ",\"scope\":" + Quote(scope) + ",\"grant_id\":" + Quote(grant.id) +
		                    ",\"jti\":" + Quote(QuackapiRandomToken()) + ",\"iat\":" + std::to_string(now) +
		                    ",\"exp\":" + std::to_string(now + ACCESS_SECONDS) + "}";
		// RFC 9068
		const auto signed_part =
		    QuackapiBase64UrlEncode(R"({"alg":"HS256","typ":"at+jwt"})") + "." + QuackapiBase64UrlEncode(claims);
		access = signed_part + "." + QuackapiBase64UrlEncode(QuackapiHmacSha256(registry.key, signed_part));
		const auto secret = QuackapiRandomToken();
		refresh = family + "." + secret;
		grant.access = Hash(access);
		grant.refresh = Hash(secret);
		grant.used_at = now;
		grant.expires_at = now + auth.idle_seconds;
	}

	void AnswerTokens(const string &access, const string &refresh, const string &scope) {
		Json(res, 200,
		     "{\"access_token\":" + Quote(access) +
		         ",\"token_type\":\"Bearer\",\"expires_in\":" + std::to_string(ACCESS_SECONDS) +
		         ",\"refresh_token\":" + Quote(refresh) + ",\"scope\":" + Quote(scope) + "}");
	}

	//! RFC 7009. Either token ends the whole grant. An unknown one is as good as revoked.
	void RevokeToken() {
		Fields form;
		if (!ReadTokenForm(form)) {
			return;
		}
		const auto token = form["token"];
		Grant grant;
		bool found = false;
		if (std::count(token.begin(), token.end(), '.') == 2) {
			auto access = QuackapiVerifyOAuthToken(db, auth, token);
			found = access.status == QuackapiJwtStatus::VALID && registry.FindGrant(access.claims["grant_id"], grant);
		} else {
			found = registry.FindFamily(Hash(token.substr(0, token.find('.'))), grant);
		}
		if (found && grant.client_id == form["client_id"] && IsOurs(auth, grant)) {
			registry.Revoke(db, grant.id);
		}
		Json(res, 200, "{}");
	}

public:
	//! Whether the scheme, as it is now, stands behind the grant or the code.
	template <class GIVEN>
	static bool IsOurs(const QuackapiAuth &auth, const GIVEN &grant) {
		return StringUtil::CIEquals(grant.auth_name, auth.name) && grant.users == UsersOf(auth) &&
		       grant.resource == auth.audience;
	}

private:
	DatabaseInstance &db;
	QuackapiState &state;
	shared_ptr<OAuthRegistry> registry_owner;
	OAuthRegistry &registry;
	const QuackapiAuth &auth;
	const Request &req;
	const string &network;
	Response &res;
};

QuackapiJwtResult Invalid(const string &reason) {
	QuackapiJwtResult result;
	result.reason = reason;
	return result;
}

bool FindServer(QuackapiState &state, QuackapiAuth &server) {
	for (auto &auth : state.Snapshot<QuackapiAuth>()) {
		if (auth.kind == QuackapiAuthKind::OAUTH_SERVER) {
			server = auth;
			return true;
		}
	}
	return false;
}

} // namespace

//===--------------------------------------------------------------------===//
// Requests
//===--------------------------------------------------------------------===//

bool QuackapiIsOAuthPath(const string &path) {
	for (auto known : {METADATA_PATH, AUTHORIZE_PATH, CONSENT_PATH, TOKEN_PATH, REGISTER_PATH, REVOKE_PATH}) {
		if (path == known) {
			return true;
		}
	}
	return false;
}

bool QuackapiHandleOAuth(DatabaseInstance &db, const quackapi_httplib::Request &req, const string &client,
                         quackapi_httplib::Response &res) {
	QuackapiAuth server;
	if (!FindServer(QuackapiState::Get(db), server)) {
		return false;
	}
	try {
		OAuthServer(db, server, req, client, res).Handle();
	} catch (std::exception &ex) {
		// The database, or the query that knows the users. The client learns nothing about either.
		fprintf(stderr, "quackapi auth %s: %s\n", server.name.c_str(), ErrorData(ex).RawMessage().c_str());
		if (req.path == AUTHORIZE_PATH || req.path == CONSENT_PATH) {
			Stop(res, 503, "The server cannot do this at the moment. Try again later.");
		} else {
			Refuse(res, 503, "temporarily_unavailable", "Try again later");
		}
	}
	return true;
}

QuackapiJwtResult QuackapiVerifyOAuthToken(DatabaseInstance &db, const QuackapiAuth &auth, const string &token) {
	const auto end = token.rfind('.');
	const auto start = token.find('.');
	string payload;
	unordered_map<string, string> claims;
	if (token.size() > MAX_TOKEN_BYTES || end == string::npos || start == end ||
	    !QuackapiBase64UrlDecode(token.substr(start + 1, end - start - 1), payload) || !QuackapiIsValidUtf8(payload) ||
	    !QuackapiReadJsonObject(payload, claims)) {
		return Invalid("the token is not one of this server's");
	}
	shared_ptr<OAuthRegistry> registry;
	try {
		registry = OAuthRegistry::Get(db);
	} catch (std::exception &ex) {
		auto unavailable = Invalid("the grants cannot be read: " + ErrorData(ex).RawMessage());
		unavailable.status = QuackapiJwtStatus::KEYS_UNAVAILABLE;
		return unavailable;
	}
	Grant grant;
	if (!registry->FindGrant(claims["grant_id"], grant)) {
		return Invalid("the token's grant was revoked, has expired or never was");
	}
	// The whole text is compared, so nothing in the header is believed. A token from before a restart has another key's
	// signature, and is known by its hash.
	const auto signed_part = token.substr(0, end);
	const auto expected = signed_part + "." + QuackapiBase64UrlEncode(QuackapiHmacSha256(registry->key, signed_part));
	if (!QuackapiConstantTimeEquals(expected, token) && !QuackapiConstantTimeEquals(grant.access, Hash(token))) {
		return Invalid("the signature is wrong");
	}
	if (!OAuthServer::IsOurs(auth, grant) || claims["iss"] != auth.issuer || claims["aud"] != auth.audience) {
		return Invalid("the token is for another server");
	}
	QuackapiJwtResult result;
	result.expires_at = std::stoll(claims["exp"]);
	if (result.expires_at <= Now()) {
		return Invalid("the token has expired");
	}
	result.claims = std::move(grant.user.claims);
	result.claims.erase("scope");
	if (!result.claims.count("sub")) {
		result.claims["sub"] = grant.user.id;
	}
	for (auto name : {"iss", "aud", "client_id", "grant_id", "jti", "iat", "exp", "scope"}) {
		if (!claims[name].empty()) {
			result.claims[name] = claims[name];
		}
	}
	result.status = QuackapiJwtStatus::VALID;
	return result;
}

string QuackapiOAuthScopes(QuackapiState &state, const string &auth_name) {
	string scopes;
	const auto routes = state.LiveRoutes();
	for (auto &route : *routes) {
		if (!route.mcp_description.empty() && StringUtil::CIEquals(route.require_auth, auth_name)) {
			scopes += route.require_scope + " ";
		}
	}
	return QuackapiNormalizeScopes(scopes);
}

bool QuackapiOAuthUserHasScopes(DatabaseInstance &db, const unordered_map<string, string> &claims,
                                const string &scopes) {
	Grant grant;
	auto id = claims.find("grant_id");
	return id != claims.end() && OAuthRegistry::Get(db)->FindGrant(id->second, grant) &&
	       QuackapiScopesInclude(grant.user.Scopes(), scopes);
}

//===--------------------------------------------------------------------===//
// CREATE AUTH ... AS OAUTH SERVER
//===--------------------------------------------------------------------===//

string QuackapiParseOAuthServer(string &rest, QuackapiAuth &auth) {
	auth.kind = QuackapiAuthKind::OAUTH_SERVER;
	if (rest.empty() || rest[0] != '(') {
		return "OAUTH SERVER requires ( ISSUER 'https://your.server', USERS <a BASIC auth or a LOGIN> )";
	}
	unordered_map<string, string> options;
	auto error = QuackapiParseOptions(rest, "OAUTH SERVER", {"ISSUER", "TENANT_CLAIM"}, {"USERS", "EXPIRES"}, options);
	if (!error.empty()) {
		return error;
	}
	for (auto name : {"ISSUER", "USERS"}) {
		if (options.find(name) == options.end()) {
			return string("OAUTH SERVER requires ISSUER and USERS; missing ") + name;
		}
	}
	Address address;
	if (!ReadAddress(options["ISSUER"], address) || (!address.rest.empty() && address.rest != "/")) {
		return "ISSUER expects this server's public address without a path, such as 'https://orders.example' (http:// "
		       "is "
		       "accepted only for localhost)";
	}
	auth.issuer = address.Origin();
	auth.audience = auth.issuer + QUACKAPI_MCP_PATH;
	auth.users_from = options["USERS"];
	auth.tenant_claim = options["TENANT_CLAIM"];
	if (!QuackapiReadSeconds(options, "EXPIRES", 3600, 90 * 86400, auth.idle_seconds)) {
		return "EXPIRES expects 3600 to 7776000 seconds";
	}
	return rest.empty() ? string() : "Unexpected tokens after OAUTH SERVER options";
}

void QuackapiCheckOAuthServer(DatabaseInstance &db, QuackapiAuth &auth) {
	auto &state = QuackapiState::Get(db);
	for (auto &other : state.Snapshot<QuackapiAuth>()) {
		if (other.kind == QuackapiAuthKind::OAUTH_SERVER && !StringUtil::CIEquals(other.name, auth.name)) {
			throw InvalidInputException("Auth \"%s\" is an OAUTH SERVER already, and there can be one", other.name);
		}
	}
	const auto routes = state.LiveRoutes();
	for (auto &route : *routes) {
		if (QuackapiIsOAuthPath(route.pattern)) {
			throw InvalidInputException("Route \"%s\" has the path %s, which an OAUTH SERVER needs", route.name,
			                            route.pattern);
		}
	}
	QuackapiAuth users;
	QuackapiLoginOptions login;
	const bool has_auth = state.GetAuth(auth.users_from, users);
	auth.users_login = QuackapiState::Get(db).Find(auth.users_from, login);
	if (has_auth && auth.users_login) {
		throw InvalidInputException("USERS: \"%s\" is both an auth and a login; rename one of them", auth.users_from);
	}
	if (!auth.users_login && (!has_auth || users.kind != QuackapiAuthKind::BASIC)) {
		throw InvalidInputException("USERS: \"%s\" must be an auth AS BASIC, or a LOGIN", auth.users_from);
	}
	Address callback;
	if (auth.users_login && (!ReadAddress(login.callback, callback) || callback.Origin() != auth.issuer)) {
		throw InvalidInputException("ISSUER is %s, but the CALLBACK of login \"%s\" is on another host. The session "
		                            "cookie would not come back",
		                            auth.issuer, login.name);
	}
}

//===--------------------------------------------------------------------===//
// SQL functions
//===--------------------------------------------------------------------===//

namespace {

void CheckSeesEveryone(ClientContext &context, const char *function) {
	if (!QuackapiGetTenant(context).empty()) {
		QuackapiThrowAnswer(403, string(function) + "() is about the users of every tenant");
	}
}

Value SecondsValue(int64_t seconds) {
	return Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::FromEpochSeconds(seconds)));
}

void RevokeGrantFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	CheckSeesEveryone(context, "quackapi_revoke_oauth_grant");
	auto registry = OAuthRegistry::Get(*context.db);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		auto id = args.GetValue(0, row);
		result.SetValue(row, id.IsNull() ? Value(LogicalType::BOOLEAN)
		                                 : Value::BOOLEAN(registry->Revoke(*context.db, id.ToString())));
	}
}

} // namespace

void RegisterQuackapiOAuth(ExtensionLoader &loader) {
	const LogicalType text = LogicalType::VARCHAR;
	const LogicalType time = LogicalType::TIMESTAMP_TZ;
	ScalarFunction revoke("quackapi_revoke_oauth_grant", {text}, LogicalType::BOOLEAN, RevokeGrantFunction);
	revoke.SetVolatile();
	RegisterFallible(loader, revoke);
	QuackapiRegister(
	    loader,
	    QuackapiListing<Client>::Function(
	        "quackapi_oauth_clients", {},
	        {{"client_id", text}, {"name", text}, {"redirect_uris", LogicalType::LIST(text)}, {"created_at", time}},
	        [](ClientContext &context, const vector<Value> &) {
		        CheckSeesEveryone(context, "quackapi_oauth_clients");
		        return OAuthRegistry::Get(*context.db)->Clients();
	        },
	        [](const Client &client) -> vector<Value> {
		        return {Value(client.id), QuackapiTextOrNull(client.name), QuackapiTextList(client.redirect_uris),
		                SecondsValue(client.created_at)};
	        }));
	QuackapiRegister(loader, QuackapiListing<Grant>::Function(
	                             "quackapi_oauth_grants", {},
	                             {{"grant_id", text},
	                              {"auth_name", text},
	                              {"user", text},
	                              {"client_id", text},
	                              {"client_name", text},
	                              {"scope", text},
	                              {"created_at", time},
	                              {"last_used_at", time},
	                              {"expires_at", time}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             CheckSeesEveryone(context, "quackapi_oauth_grants");
		                             return OAuthRegistry::Get(*context.db)->Grants();
	                             },
	                             [](const Grant &grant) -> vector<Value> {
		                             return {Value(grant.id),
		                                     Value(grant.auth_name),
		                                     Value(grant.user.id),
		                                     Value(grant.client_id),
		                                     QuackapiTextOrNull(grant.client_name),
		                                     QuackapiTextOrNull(grant.scope),
		                                     SecondsValue(grant.created_at),
		                                     SecondsValue(grant.used_at),
		                                     SecondsValue(grant.expires_at)};
	                             }));
}

} // namespace duckdb
