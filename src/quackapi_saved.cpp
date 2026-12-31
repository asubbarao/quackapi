#include "quackapi_saved.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>
#include <type_traits>
#include <typeindex>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "yyjson.hpp"

#include "quackapi_api_keys.hpp"
#include "quackapi_arrow.hpp"
#include "quackapi_auth.hpp"
#include "quackapi_jobs.hpp"
#include "quackapi_login.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_param.hpp"
#include "quackapi_policy.hpp"
#include "quackapi_returns.hpp"
#include "quackapi_script.hpp"
#include "quackapi_state.hpp"
#include "quackapi_tenant.hpp"
#include "quackapi_util.hpp"
#include "quackapi_webhook.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

namespace {

//! Raised only when an older quackapi would misread the rows. A new field needs no new version: an
//! older quackapi refuses a field that it does not know, and a missing field has its default.
constexpr int32_t SAVED_FORMAT_VERSION = 1;
constexpr const char *SAVED_SCHEMA = "_quackapi";
constexpr const char *SAVED_TABLE = "definitions";
constexpr const char *USAGE_TABLE = "api_key_usage";

//===--------------------------------------------------------------------===//
// The fields of each definition
//
// One list per struct serves writing and reading. `auto &[...]` stops compiling when a field is added
// to the struct, because a field that is not saved can open a route after a restart.
//===--------------------------------------------------------------------===//

//! The first row of the table.
struct SavedFormat {
	int32_t version = 0;
	bool include_secrets = false;
	//! What the database was called. It is named after its file, so a renamed file has another name.
	string database;
};

template <class V>
void Fields(V &v, SavedFormat &format) {
	auto &[version, include_secrets, database] = format;
	v.Field("version", version);
	v.Field("include_secrets", include_secrets);
	v.Field("database", database);
}

template <class V>
void Fields(V &v, QuackapiAuth &auth) {
	auto &[name, kind, header, secret, jwks_url, issuer, audience, audience_claim, cookie, tenant_claim, leeway_seconds,
	       refresh_seconds, scope, previous_secret, signature_style, tolerance_sec, query_param, token_url, users_sql,
	       users_from, users_login, idle_seconds] = auth;
	v.Field("name", name);
	v.Field("kind", kind);
	v.Field("header", header);
	v.Secret("secret", secret);
	v.Field("jwks_url", jwks_url);
	v.Field("issuer", issuer);
	v.Field("audience", audience);
	v.Field("audience_claim", audience_claim);
	v.Field("cookie", cookie);
	v.Field("tenant_claim", tenant_claim);
	v.Field("leeway_seconds", leeway_seconds);
	v.Field("refresh_seconds", refresh_seconds);
	v.Field("scope", scope);
	v.Secret("previous_secret", previous_secret);
	v.Field("signature_style", signature_style);
	v.Field("tolerance_sec", tolerance_sec);
	v.Field("query_param", query_param);
	v.Field("token_url", token_url);
	v.Field("users_sql", users_sql);
	v.Field("users_from", users_from);
	v.Field("users_login", users_login);
	v.Field("idle_seconds", idle_seconds);
}

template <class V>
void Fields(V &v, QuackapiLoginOptions &login) {
	auto &[name, path, issuer, authorize_url, token_url, user_url, emails_url, subject, secret_in_body, client_id,
	       client_secret, secret_missing, callback, callback_path, session, scope, claims, return_to, algorithm,
	       expires_seconds, allow_sql] = login;
	v.Field("name", name);
	v.Field("path", path);
	v.Field("issuer", issuer);
	v.Field("client_id", client_id);
	v.Secret("client_secret", client_secret);
	v.Field("secret_missing", secret_missing);
	v.Field("callback", callback);
	v.Field("callback_path", callback_path);
	v.Field("session", session);
	v.Field("scope", scope);
	v.Field("claims", claims);
	v.Field("return_to", return_to);
	v.Field("algorithm", algorithm);
	v.Field("expires_seconds", expires_seconds);
	v.Field("authorize_url", authorize_url);
	v.Field("token_url", token_url);
	v.Field("user_url", user_url);
	v.Field("emails_url", emails_url);
	v.Field("subject", subject);
	v.Field("secret_in_body", secret_in_body);
	v.Field("allow_sql", allow_sql);
}

template <class V>
void Fields(V &v, QuackapiApiKeyEntry &key) {
	auto &[auth_name, key_hash, subject, id, label, scopes, created_at, expires_at, revoked_at, quota, quota_period,
	       rotated_from, quota_group] = key;
	v.Field("auth_name", auth_name);
	v.Hash("key_sha256", key_hash);
	v.Field("subject", subject);
	v.Field("id", id);
	v.Field("name", label);
	v.Field("scopes", scopes);
	v.Field("created_at", created_at);
	v.Field("expires_at", expires_at);
	v.Field("revoked_at", revoked_at);
	v.Field("quota", quota);
	v.Field("quota_per", quota_period);
	v.Field("rotated_from", rotated_from);
	v.Field("quota_group", quota_group);
}

template <class V>
void Fields(V &v, QuackapiParamSpec &param) {
	auto &[name, type_name, source, external_name, has_default, default_is_null, default_raw, default_variant, has_ge,
	       ge, has_gt, gt, has_le, le, has_lt, lt, has_min_length, min_length, has_max_length, max_length, pattern,
	       has_multiple_of, multiple_of, has_min_items, min_items, has_max_items, max_items, description, example,
	       deprecated, hidden, type, regex] = param;
	v.Field("name", name);
	v.Field("type_name", type_name);
	v.Field("source", source);
	v.Field("external_name", external_name);
	v.Field("has_default", has_default);
	v.Field("default_is_null", default_is_null);
	v.Field("default_raw", default_raw);
	v.Field("default_variant", default_variant);
	v.Field("has_ge", has_ge);
	v.Field("ge", ge);
	v.Field("has_gt", has_gt);
	v.Field("gt", gt);
	v.Field("has_le", has_le);
	v.Field("le", le);
	v.Field("has_lt", has_lt);
	v.Field("lt", lt);
	v.Field("has_min_length", has_min_length);
	v.Field("min_length", min_length);
	v.Field("has_max_length", has_max_length);
	v.Field("max_length", max_length);
	v.Field("pattern", pattern);
	v.Field("has_multiple_of", has_multiple_of);
	v.Field("multiple_of", multiple_of);
	v.Field("has_min_items", has_min_items);
	v.Field("min_items", min_items);
	v.Field("has_max_items", has_max_items);
	v.Field("max_items", max_items);
	v.Field("description", description);
	v.Field("example", example);
	v.Field("deprecated", deprecated);
	v.Field("hidden", hidden);
	// Register works these out again from type_name and pattern.
	(void)type;
	(void)regex;
}

template <class V>
void Fields(V &v, QuackapiQueue &queue) {
	auto &[name, max_attempts, visibility_timeout_sec, backoff_base_sec, keep_sec, runs_sql, at_once, lane,
	       timeout_ms] = queue;
	v.Field("name", name);
	v.Field("max_attempts", max_attempts);
	v.Field("visibility_timeout_sec", visibility_timeout_sec);
	v.Field("backoff_base_sec", backoff_base_sec);
	v.Field("keep_sec", keep_sec);
	v.Field("runs_sql", runs_sql);
	v.Field("at_once", at_once);
	v.Field("lane", lane);
	v.Field("timeout_ms", timeout_ms);
}

template <class V>
void Fields(V &v, QuackapiLane &lane) {
	auto &[name, starts, window_ms, at_once, retry_refused] = lane;
	v.Field("name", name);
	v.Field("starts", starts);
	v.Field("window_ms", window_ms);
	v.Field("at_once", at_once);
	v.Field("retry_refused", retry_refused);
}

template <class V>
void Fields(V &v, QuackapiWebhook &webhook) {
	auto &[name, url, secret, queue, timeout_sec, allow_http, allow_private] = webhook;
	v.Field("name", name);
	v.Field("url", url);
	v.Secret("secret", secret);
	v.Field("queue", queue);
	v.Field("timeout_sec", timeout_sec);
	v.Field("allow_http", allow_http);
	v.Field("allow_private", allow_private);
}

template <class V>
void Fields(V &v, QuackapiMount &mount) {
	auto &[name, path, target, require_auth, auth_optional, require_scope, cors, headers, headers_missing,
	       forward_credential, health, targets] = mount;
	(void)targets;
	v.Field("name", name);
	v.Field("path", path);
	v.Field("target", target);
	v.Field("require_auth", require_auth);
	v.Field("auth_optional", auth_optional);
	v.Field("require_scope", require_scope);
	v.Field("cors", cors);
	v.Secret("headers", headers);
	v.Field("headers_missing", headers_missing);
	v.Field("forward_credential", forward_credential);
	v.Field("health", health);
}

template <class V>
void Fields(V &v, QuackapiErrorHandler &handler) {
	auto &[name, handler_sql] = handler;
	v.Field("name", name);
	v.Field("handler_sql", handler_sql);
}

template <class V>
void Fields(V &v, QuackapiGroup &group) {
	auto &[name, prefix, require_auth, require_scope, tags, policy, cors] = group;
	v.Field("name", name);
	v.Field("prefix", prefix);
	v.Field("require_auth", require_auth);
	v.Field("require_scope", require_scope);
	v.Field("tags", tags);
	v.Field("policy", policy);
	v.Field("cors", cors);
}

template <class V>
void Fields(V &v, QuackapiGraphqlTable &table) {
	auto &[name, writes, is_route] = table;
	v.Field("name", name);
	v.Field("writes", writes);
	v.Field("is_route", is_route);
}

template <class V>
void Fields(V &v, QuackapiGraphqlRelation &relation) {
	auto &[name, table, columns, target, target_columns, inverse] = relation;
	v.Field("name", name);
	v.Field("table", table);
	v.Field("columns", columns);
	v.Field("target", target);
	v.Field("target_columns", target_columns);
	v.Field("inverse", inverse);
}

template <class V>
void Fields(V &v, QuackapiGraphqlRoute &route) {
	auto &[name, method, path, tables, require_auth, require_scope, limit, max_depth, max_rows, introspection] = route;
	v.Field("name", name);
	v.Field("method", method);
	v.Field("path", path);
	v.Field("tables", tables);
	v.Field("require_auth", require_auth);
	v.Field("require_scope", require_scope);
	v.Field("limit", limit);
	v.Field("max_depth", max_depth);
	v.Field("max_rows", max_rows);
	v.Field("introspection", introspection);
}

template <class V>
void Fields(V &v, QuackapiTableApi &table_api) {
	// Only a GraphQL mutation has a key_parameter, and nothing keeps its route.
	auto &[table, key, key_parameter, operation] = table_api;
	(void)key_parameter;
	v.Field("table", table);
	v.Field("key", key);
	v.Field("operation", operation);
}

template <class V>
void Fields(V &v, QuackapiReturnColumn &column) {
	auto &[name, type_name, not_null, type, open] = column;
	v.Field("name", name);
	v.Field("type_name", type_name);
	v.Field("not_null", not_null);
	v.Field("open", open);
	// Register works this out again from type_name.
	(void)type;
}

template <class V>
void Fields(V &v, QuackapiPageKey &key) {
	auto &[column, descending] = key;
	v.Field("column", column);
	v.Field("descending", descending);
}

template <class V>
void OwnFields(V &v, QuackapiMemberAccess &own) {
	auto &[path, require_auth, require_scope, cors, tags] = own;
	v.Field("own_path", path);
	v.Field("own_auth", require_auth);
	v.Field("own_scope", require_scope);
	v.Field("own_cors", cors);
	v.Field("own_tags", tags);
}

template <class V>
void Fields(V &v, QuackapiRoute &route) {
	auto &[name, method, pattern, handler_sql, status, require_auth, auth_optional, require_scope, params, body_schema,
	       body_type, body_blob, body_rows, body_formats, body_columns, group_name, own, docs, stream, cache,
	       cache_ttl_ms, page_keys, max_request_bytes, rate_limit_n, rate_limit_per_sec, rate_limit_by, response_format,
	       response_envelope, empty_status, empty_body, timeout_sec, schedule, table_api, mcp_description, async_queue,
	       async_timeout_sec, async_keep_sec, async_priority, idempotency_header, idempotency_required,
	       idempotency_shared, idempotency_keep_sec, returns, cors, forbid_extra, problem] = route;
	// Register works this one out.
	(void)problem;
	auto &[summary, description, tags, deprecated, hidden, openapi] = docs;
	v.Field("name", name);
	v.Field("method", method);
	v.Field("pattern", pattern);
	v.Field("handler_sql", handler_sql);
	v.Field("status", status);
	v.Field("require_auth", require_auth);
	v.Field("auth_optional", auth_optional);
	v.Field("require_scope", require_scope);
	v.Field("params", params);
	v.Field("body_schema", body_schema);
	v.Field("body_type", body_type);
	v.Field("body_blob", body_blob);
	v.Field("body_arrow", body_rows);
	v.Field("body_formats", body_formats);
	v.Field("body_columns", body_columns);
	v.Field("group_name", group_name);
	OwnFields(v, own);
	v.Field("summary", summary);
	v.Field("description", description);
	v.Field("tags", tags);
	v.Field("deprecated", deprecated);
	v.Field("stream", stream);
	v.Field("max_request_bytes", max_request_bytes);
	v.Field("rate_limit_n", rate_limit_n);
	v.Field("rate_limit_per_sec", rate_limit_per_sec);
	v.Field("rate_limit_by", rate_limit_by);
	v.Field("response_format", response_format);
	v.Field("response_envelope", response_envelope);
	v.Field("empty_status", empty_status);
	v.Field("empty_body", empty_body);
	v.Field("timeout_sec", timeout_sec);
	v.Field("schedule", schedule);
	v.Field("table_api", table_api);
	v.Field("mcp_description", mcp_description);
	v.Field("returns", returns);
	v.Field("cors", cors);
	v.Field("forbid_extra", forbid_extra);
	v.Field("hidden", hidden);
	v.Field("openapi", openapi);
	v.Field("cache", cache);
	v.Field("cache_ttl_ms", cache_ttl_ms);
	v.Field("page_keys", page_keys);
	v.Field("async_queue", async_queue);
	v.Field("async_timeout_sec", async_timeout_sec);
	v.Field("async_keep_sec", async_keep_sec);
	v.Field("async_priority", async_priority);
	v.Field("idempotency_header", idempotency_header);
	v.Field("idempotency_required", idempotency_required);
	v.Field("idempotency_shared", idempotency_shared);
	v.Field("idempotency_keep_sec", idempotency_keep_sec);
}

template <class V>
void Fields(V &v, QuackapiStream &stream) {
	auto &[name, method, pattern, handler_sql, interval_ms, transport, require_auth, auth_optional, require_scope,
	       group_name, own, cors] = stream;
	v.Field("name", name);
	v.Field("method", method);
	v.Field("pattern", pattern);
	v.Field("handler_sql", handler_sql);
	v.Field("interval_ms", interval_ms);
	v.Field("transport", transport);
	v.Field("require_auth", require_auth);
	v.Field("auth_optional", auth_optional);
	v.Field("require_scope", require_scope);
	v.Field("group_name", group_name);
	OwnFields(v, own);
	v.Field("cors", cors);
}

template <class V>
void Fields(V &v, QuackapiStaticFolder &folder) {
	auto &[name, prefix, directory, require_auth, require_scope, group_name, own, fallback, download, max_age_sec,
	       cors] = folder;
	v.Field("name", name);
	v.Field("prefix", prefix);
	v.Field("directory", directory);
	v.Field("require_auth", require_auth);
	v.Field("require_scope", require_scope);
	v.Field("group_name", group_name);
	OwnFields(v, own);
	v.Field("fallback", fallback);
	v.Field("download", download);
	v.Field("max_age_sec", max_age_sec);
	v.Field("cors", cors);
}

template <class V>
void Fields(V &v, QuackapiHook &hook) {
	auto &[name, on_stop, sql, from_request] = hook;
	v.Field("name", name);
	v.Field("on_stop", on_stop);
	v.Field("sql", sql);
	v.Field("from_request", from_request);
}

template <class V>
void Fields(V &v, QuackapiMiddleware &middleware) {
	auto &[name, phase, group_name, handler_sql, registration_order] = middleware;
	v.Field("name", name);
	v.Field("phase", phase);
	v.Field("group_name", group_name);
	v.Field("handler_sql", handler_sql);
	// Restoring in saved order numbers the definitions again.
	(void)registration_order;
}

template <class V>
void Fields(V &v, QuackapiRowAccessPolicy &policy) {
	auto &[name, arg_columns, arg_types, expression] = policy;
	v.Field("name", name);
	v.Field("arg_columns", arg_columns);
	v.Field("arg_types", arg_types);
	v.Field("expression", expression);
}

template <class V>
void Fields(V &v, QuackapiMaskingPolicy &policy) {
	auto &[name, value_type, expression] = policy;
	v.Field("name", name);
	v.Field("value_type", value_type);
	v.Field("expression", expression);
}

template <class V>
void Fields(V &v, QuackapiRowAccessBinding &binding) {
	auto &[table_name, policy_name, columns] = binding;
	v.Field("table_name", table_name);
	v.Field("policy_name", policy_name);
	v.Field("columns", columns);
}

template <class V>
void Fields(V &v, QuackapiMaskingBinding &binding) {
	auto &[table_name, column_name, policy_name] = binding;
	v.Field("table_name", table_name);
	v.Field("column_name", column_name);
	v.Field("policy_name", policy_name);
}

//! What quackapi_saved() and quackapi_restore() call a definition.
template <class T>
const string &DisplayName(const T &definition) {
	return definition.name;
}
string DisplayName(const QuackapiGraphqlRelation &relation) {
	return relation.table + "." + relation.name;
}
const string &DisplayName(const QuackapiApiKeyEntry &key) {
	return key.subject;
}
const string &DisplayName(const QuackapiRowAccessBinding &binding) {
	return binding.table_name;
}
string DisplayName(const QuackapiMaskingBinding &binding) {
	return binding.table_name + "." + binding.column_name;
}

//! Saved names of each enum's values, in value order.
const vector<string> &EnumNames(QuackapiAuthKind) {
	static const vector<string> names {"API_KEY", "JWT_HS256", "JWT_RS256",   "JWT_ES256",
	                                   "HMAC",    "BASIC",     "OAUTH_SERVER"};
	return names;
}
const vector<string> &EnumNames(QuackapiSignatureStyle) {
	static const vector<string> names {"STANDARD", "STRIPE", "GITHUB", "SLACK"};
	return names;
}
const vector<string> &EnumNames(QuackapiQuotaPeriod) {
	static const vector<string> names {"NONE", "DAY", "MONTH"};
	return names;
}
const vector<string> &EnumNames(QuackapiParamSource) {
	static const vector<string> names {"QUERY", "HEADER", "COOKIE"};
	return names;
}
const vector<string> &EnumNames(QuackapiTableOperation) {
	static const vector<string> names {"LIST", "GET", "CREATE", "REPLACE", "UPDATE", "REMOVE"};
	return names;
}
const vector<string> &EnumNames(QuackapiStreamTransport) {
	static const vector<string> names {"SSE", "WS"};
	return names;
}
const vector<string> &EnumNames(QuackapiMiddlewarePhase) {
	static const vector<string> names {"BEFORE", "AFTER", "AFTER ALL"};
	return names;
}

//===--------------------------------------------------------------------===//
// Definition -> JSON object, leaving out fields that have their default
//===--------------------------------------------------------------------===//

enum class SecretMode : uint8_t {
	//! Secrets in plain text.
	INCLUDE,
	//! No secrets.
	LEAVE_OUT,
	//! For people to read: no secrets and no key hashes.
	LISTING,
};

class DefinitionWriter {
public:
	explicit DefinitionWriter(SecretMode mode) : mode(mode) {
	}

	template <class T>
	static string Write(T definition, SecretMode mode) {
		DefinitionWriter defaults(mode);
		T default_definition = T();
		Fields(defaults, default_definition);
		DefinitionWriter writer(mode);
		Fields(writer, definition);
		string result = "{";
		for (idx_t i = 0; i < writer.fields.size(); i++) {
			if (writer.fields[i].second == defaults.fields[i].second) {
				continue;
			}
			result += result.size() == 1 ? "" : ",";
			result += "\"" + writer.fields[i].first + "\":" + writer.fields[i].second;
		}
		return result + "}";
	}

	template <class T>
	void Field(const char *name, T &value) {
		fields.emplace_back(name, Json(value));
	}
	void Secret(const char *name, string &value) {
		fields.emplace_back(name, Json(mode == SecretMode::INCLUDE ? value : string()));
	}
	void Secret(const string &name, QuackapiSecret &secret) {
		fields.emplace_back(name, Json(mode == SecretMode::INCLUDE && secret.Written() ? secret.value : string()));
		fields.emplace_back(name + "_variable", Json(secret.variable));
	}
	void Hash(const char *name, string &raw) {
		fields.emplace_back(name, mode == SecretMode::LISTING ? Json(string()) : Json(StringUtil::Lower(Hex(raw))));
	}

private:
	static string Hex(const string &raw) {
		static const char *digits = "0123456789ABCDEF";
		string result;
		for (unsigned char c : raw) {
			result += digits[c >> 4];
			result += digits[c & 15];
		}
		return result;
	}
	static string Json(const string &value) {
		return "\"" + QuackapiJsonEscape(value) + "\"";
	}
	static string Json(const Value &value) {
		if (value.IsNull()) {
			return "null";
		}
		return "{\"type\":" + Json(value.type().ToString()) + ",\"text\":" + Json(value.ToString()) + "}";
	}
	template <class T>
	string Json(const vector<T> &values) {
		string result = "[";
		for (auto &value : values) {
			result += result.size() == 1 ? "" : ",";
			result += Json(value);
		}
		return result + "]";
	}
	string Json(const QuackapiParamSpec &param) {
		return Write(param, mode);
	}
	string Json(const QuackapiReturnColumn &column) {
		return Write(column, mode);
	}
	string Json(const QuackapiGraphqlTable &table) {
		return Write(table, mode);
	}
	string Json(const QuackapiPageKey &key) {
		return Write(key, mode);
	}
	string Json(const shared_ptr<const QuackapiTableApi> &table_api) {
		return table_api ? Write(*table_api, mode) : "null";
	}
	template <class T, typename std::enable_if<std::is_arithmetic<T>::value, int>::type = 0>
	static string Json(T value) {
		if constexpr (std::is_same<T, bool>::value) {
			return value ? "true" : "false";
		} else {
			return std::to_string(value);
		}
	}
	template <class T, typename std::enable_if<std::is_enum<T>::value, int>::type = 0>
	static string Json(T value) {
		return Json(EnumNames(value)[static_cast<idx_t>(value)]);
	}

	SecretMode mode;
	vector<std::pair<string, string>> fields;
};

//===--------------------------------------------------------------------===//
// JSON object -> definition. Anything unknown is an error, never ignored.
//===--------------------------------------------------------------------===//

class DefinitionReader {
public:
	template <class T>
	static T Read(const string &json) {
		std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> document(yyjson_read(json.data(), json.size(), 0),
		                                                                 yyjson_doc_free);
		T definition = T();
		ReadObject(document ? yyjson_doc_get_root(document.get()) : nullptr, definition);
		return definition;
	}

	template <class T>
	void Field(const char *name, T &value) {
		known.insert(name);
		auto member = yyjson_obj_get(object, name);
		if (member && !Parse(member, value)) {
			throw InvalidInputException("the value of \"%s\" is not one that this version of quackapi knows", name);
		}
	}
	void Secret(const char *name, string &value) {
		Field(name, value);
	}
	void Secret(const string &name, QuackapiSecret &secret) {
		Field(name.c_str(), secret.value);
		Field((name + "_variable").c_str(), secret.variable);
	}
	void Hash(const char *name, string &raw) {
		string hex;
		Field(name, hex);
		if (hex.size() != 64) {
			throw InvalidInputException("\"%s\" is not a SHA-256 hash", name);
		}
		raw.clear();
		for (idx_t i = 0; i < hex.size(); i += 2) {
			raw += static_cast<char>(HexDigit(hex[i]) * 16 + HexDigit(hex[i + 1]));
		}
	}

private:
	explicit DefinitionReader(yyjson_val *object) : object(object) {
	}

	template <class T>
	static void ReadObject(yyjson_val *object, T &definition) {
		if (!yyjson_is_obj(object)) {
			throw InvalidInputException("it is not a JSON object");
		}
		DefinitionReader reader(object);
		Fields(reader, definition);
		size_t index, count;
		yyjson_val *key, *member;
		yyjson_obj_foreach(object, index, count, key, member) {
			string name(yyjson_get_str(key), yyjson_get_len(key));
			if (reader.known.find(name) == reader.known.end()) {
				throw InvalidInputException("this version of quackapi does not know \"%s\"", name);
			}
		}
	}
	static int HexDigit(char c) {
		if (c >= '0' && c <= '9') {
			return c - '0';
		}
		if (c >= 'a' && c <= 'f') {
			return c - 'a' + 10;
		}
		throw InvalidInputException("a hash has a character that is not hexadecimal");
	}
	static bool Parse(yyjson_val *json, string &value) {
		if (!yyjson_is_str(json)) {
			return false;
		}
		value = string(yyjson_get_str(json), yyjson_get_len(json));
		return true;
	}
	static bool Parse(yyjson_val *json, bool &value) {
		value = yyjson_get_bool(json);
		return yyjson_is_bool(json);
	}
	static bool Parse(yyjson_val *json, uint64_t &value) {
		value = yyjson_get_uint(json);
		return yyjson_is_uint(json);
	}
	static bool Parse(yyjson_val *json, int64_t &value) {
		value = yyjson_get_sint(json);
		return yyjson_is_sint(json) || (yyjson_is_uint(json) && value >= 0);
	}
	static bool Parse(yyjson_val *json, int32_t &value) {
		int64_t wide;
		if (!Parse(json, wide) || wide < std::numeric_limits<int32_t>::min() ||
		    wide > std::numeric_limits<int32_t>::max()) {
			return false;
		}
		value = static_cast<int32_t>(wide);
		return true;
	}
	//! The type of a literal in a route definition.
	static LogicalType ParseType(const string &type) {
		int width, scale;
		if (sscanf(type.c_str(), "DECIMAL(%d,%d)", &width, &scale) == 2 && width >= 1 && width <= 38 && scale >= 0 &&
		    scale <= width) {
			return LogicalType::DECIMAL(static_cast<uint8_t>(width), static_cast<uint8_t>(scale));
		}
		return DBConfig::ParseLogicalType(type);
	}
	static bool Parse(yyjson_val *json, Value &value) {
		string type, text;
		auto type_json = yyjson_obj_get(json, "type");
		auto text_json = yyjson_obj_get(json, "text");
		if (!type_json || !text_json || !Parse(type_json, type) || !Parse(text_json, text)) {
			return false;
		}
		return QuackapiTryCast(Value(text), ParseType(type), value);
	}
	static bool Parse(yyjson_val *json, QuackapiParamSpec &param) {
		ReadObject(json, param);
		return true;
	}
	static bool Parse(yyjson_val *json, QuackapiReturnColumn &column) {
		ReadObject(json, column);
		return true;
	}
	static bool Parse(yyjson_val *json, QuackapiGraphqlTable &table) {
		// Files saved before tables could be writable hold the bare name.
		if (!Parse(json, table.name)) {
			ReadObject(json, table);
		}
		return true;
	}
	static bool Parse(yyjson_val *json, QuackapiPageKey &key) {
		ReadObject(json, key);
		return true;
	}
	static bool Parse(yyjson_val *json, shared_ptr<const QuackapiTableApi> &value) {
		QuackapiTableApi table_api;
		ReadObject(json, table_api);
		value = make_shared_ptr<const QuackapiTableApi>(std::move(table_api));
		return true;
	}
	template <class T>
	static bool Parse(yyjson_val *json, vector<T> &values) {
		if (!yyjson_is_arr(json)) {
			return false;
		}
		values.clear();
		size_t index, count;
		yyjson_val *element;
		yyjson_arr_foreach(json, index, count, element) {
			T value = T();
			if (!Parse(element, value)) {
				return false;
			}
			values.push_back(std::move(value));
		}
		return true;
	}
	template <class T, typename std::enable_if<std::is_enum<T>::value, int>::type = 0>
	static bool Parse(yyjson_val *json, T &value) {
		string name;
		if (!Parse(json, name)) {
			return false;
		}
		auto &names = EnumNames(value);
		for (idx_t i = 0; i < names.size(); i++) {
			if (names[i] == name) {
				value = static_cast<T>(i);
				return true;
			}
		}
		return false;
	}

	yyjson_val *object;
	unordered_set<string> known;
};

//===--------------------------------------------------------------------===//
// All definitions of one database
//===--------------------------------------------------------------------===//

struct Definitions {
	vector<QuackapiAuth> auths;
	vector<QuackapiApiKeyEntry> api_keys;
	vector<QuackapiRowAccessPolicy> row_access_policies;
	vector<QuackapiRowAccessBinding> row_access_bindings;
	vector<QuackapiMaskingPolicy> masking_policies;
	vector<QuackapiMaskingBinding> masking_bindings;
	vector<QuackapiMiddleware> middlewares;
	vector<QuackapiErrorHandler> error_handlers;
	vector<QuackapiMount> mounts;
	vector<QuackapiGroup> groups;
	vector<QuackapiLane> lanes;
	vector<QuackapiQueue> queues;
	vector<QuackapiWebhook> webhooks;
	vector<QuackapiGraphqlTable> graphql_tables;
	vector<QuackapiGraphqlRelation> graphql_relations;
	vector<QuackapiGraphqlRoute> graphql_routes;
	vector<QuackapiLoginOptions> logins;
	vector<QuackapiStream> streams;
	vector<QuackapiStaticFolder> statics;
	vector<QuackapiHook> hooks;
	vector<QuackapiRoute> routes;
};

//! Calls f(kind, list) for each list. Restoring follows this order: what protects a route is
//! registered before the route is.
template <class F>
void ForEachKind(Definitions &definitions, F f) {
	// In the order of the struct, which nothing checks: two names the wrong way round swap two kinds.
	auto &[auths, api_keys, row_access_policies, row_access_bindings, masking_policies, masking_bindings, middlewares,
	       error_handlers, mounts, groups, lanes, queues, webhooks, graphql_tables, graphql_relations, graphql_routes,
	       logins, streams, statics, hooks, routes] = definitions;
	f("auth", auths);
	f("api key", api_keys);
	f("row access policy", row_access_policies);
	f("row access binding", row_access_bindings);
	f("masking policy", masking_policies);
	f("masking binding", masking_bindings);
	f("middleware", middlewares);
	f("error handler", error_handlers);
	f("mount", mounts);
	f("group", groups);
	f("lane", lanes);
	f("queue", queues);
	f("webhook", webhooks);
	f("graphql table", graphql_tables);
	f("graphql relation", graphql_relations);
	f("graphql route", graphql_routes);
	f("login", logins);
	f("stream", streams);
	f("static folder", statics);
	f("hook", hooks);
	f("route", routes);
}

idx_t CountDefinitions(Definitions &definitions) {
	idx_t count = 0;
	ForEachKind(definitions, [&](const char *, auto &list) { count += list.size(); });
	return count;
}

Definitions SnapshotDefinitions(DatabaseInstance &db) {
	auto &state = QuackapiState::Get(db);
	Definitions result;
	result.auths = state.SnapshotAuths();
	result.api_keys = state.ApiKeys().Snapshot();
	result.row_access_policies = state.SnapshotRowAccessPolicies();
	result.row_access_bindings = state.SnapshotRowAccessBindings();
	result.masking_policies = state.SnapshotMaskingPolicies();
	result.masking_bindings = state.SnapshotMaskingBindings();
	result.middlewares = QuackapiMiddlewareRegistry::Get(db).SnapshotAll();
	result.error_handlers = state.SnapshotErrorHandlers();
	result.mounts = state.SnapshotMounts();
	result.groups = state.SnapshotGroups();
	result.lanes = state.Lanes().Snapshot();
	result.queues = state.SnapshotQueues();
	result.webhooks = state.SnapshotWebhooks();
	result.graphql_tables = state.SnapshotGraphqlTables();
	result.graphql_relations = state.SnapshotGraphqlRelations();
	result.graphql_routes = state.SnapshotGraphqlRoutes();
	result.logins = QuackapiSnapshotLogins(db);
	result.streams = state.SnapshotStreams();
	result.statics = *state.LiveStatics();
	result.hooks = state.SnapshotHooks();
	for (auto &route : state.SnapshotRoutes()) {
		// quackapi_serve registers /health and /healthz itself.
		if (!StringUtil::StartsWith(route.name, "__quackapi_")) {
			result.routes.push_back(route);
		}
	}
	return result;
}

void Register(DatabaseInstance &db, const QuackapiAuth &auth) {
	QuackapiState::Get(db).AddAuth(auth, false);
}
void Register(DatabaseInstance &db, const QuackapiApiKeyEntry &key) {
	auto entry = key;
	QuackapiState::Get(db).AddApiKey(entry);
}
void Register(DatabaseInstance &db, const QuackapiRowAccessPolicy &policy) {
	QuackapiState::Get(db).AddRowAccessPolicy(policy, false);
}
void Register(DatabaseInstance &db, const QuackapiRowAccessBinding &binding) {
	QuackapiState::Get(db).BindRowAccessPolicy(binding, false);
}
void Register(DatabaseInstance &db, const QuackapiMaskingPolicy &policy) {
	QuackapiState::Get(db).AddMaskingPolicy(policy, false);
}
void Register(DatabaseInstance &db, const QuackapiMaskingBinding &binding) {
	QuackapiState::Get(db).BindMaskingPolicy(binding, false);
}
void Register(DatabaseInstance &db, const QuackapiMiddleware &middleware) {
	QuackapiMiddlewareRegistry::Get(db).Add(middleware, false);
}
void Register(DatabaseInstance &db, const QuackapiMount &mount) {
	QuackapiState::Get(db).AddMount(mount, false);
}
void Register(DatabaseInstance &db, const QuackapiErrorHandler &handler) {
	QuackapiState::Get(db).AddErrorHandler(handler, false);
}
void Register(DatabaseInstance &db, const QuackapiGroup &group) {
	QuackapiState::Get(db).AddGroup(db, group, false);
}
void Register(DatabaseInstance &db, const QuackapiLane &lane) {
	QuackapiState::Get(db).Lanes().Add(lane, false);
}
void Register(DatabaseInstance &db, const QuackapiQueue &queue) {
	QuackapiState::Get(db).AddQueue(queue, false);
}
void Register(DatabaseInstance &db, const QuackapiGraphqlTable &table) {
	QuackapiState::Get(db).AddGraphqlTable(table, false);
}
void Register(DatabaseInstance &db, const QuackapiGraphqlRelation &relation) {
	QuackapiState::Get(db).AddGraphqlRelation(relation, false);
}
void Register(DatabaseInstance &db, const QuackapiWebhook &webhook) {
	QuackapiState::Get(db).AddWebhook(webhook, false);
}
void Register(DatabaseInstance &db, const QuackapiGraphqlRoute &route) {
	QuackapiState::Get(db).AddGraphqlRoute(route, false);
}
void Register(DatabaseInstance &db, const QuackapiLoginOptions &login) {
	QuackapiRestoreLogin(db, login);
}
void Register(DatabaseInstance &db, const QuackapiStream &stream) {
	QuackapiState::Get(db).AddStream(stream, false);
}
//! Why this session's own SQL may not read a directory, such as enable_external_access = false. Empty: it may.
string MayRead(Connection &con, const string &directory) {
	try {
		con.context->RunFunctionInTransaction(
		    [&]() { FileSystem::GetFileSystem(*con.context).DirectoryExists(directory); });
	} catch (const std::exception &ex) {
		return ErrorData(ex).RawMessage();
	}
	return string();
}

void Register(DatabaseInstance &db, const QuackapiStaticFolder &folder) {
	auto &state = QuackapiState::Get(db);
	state.AddStatic(folder, false);
	Connection con(db);
	if (!MayRead(con, folder.directory).empty()) {
		// It stays among the definitions, so that saving again does not lose it.
		state.CloseStatic(folder.name);
	}
}
void Register(DatabaseInstance &db, const QuackapiHook &hook) {
	QuackapiState::Get(db).AddHook(hook, false);
}
void Register(DatabaseInstance &db, QuackapiRoute route) {
	Connection con(db);
	try {
		con.context->RunFunctionInTransaction([&]() {
			QuackapiResolveParams(*con.context, route.params);
			QuackapiResolveReturns(*con.context, route.returns);
		});
	} catch (const std::exception &ex) {
		// A type was dropped, or belongs to an extension that is not loaded. The others can still answer.
		route.problem = ErrorData(ex).RawMessage();
	}
	if (route.cache) {
		QuackapiState::Get(db).ResponseCache().WatchChanges(db);
	}
	QuackapiState::Get(db).AddRoute(route, false);
}

//! A policy names a table outside the main schema in full. Follow the database to its new name, or the policy would
//! protect nothing.
void FollowRename(string &table_name, const string &old_database, const string &new_database) {
	QualifiedName name;
	string error;
	if (!old_database.empty() && QualifiedName::TryParse(table_name, name, error) && name.Path().size() > 2 &&
	    name.Catalog() == Identifier(old_database)) {
		table_name = name.WithCatalog(Identifier(new_database)).ToString();
	}
}

//! Undo a restore that failed part way. The registries were empty before it.
void Unregister(DatabaseInstance &db) {
	auto &state = QuackapiState::Get(db);
	auto registered = SnapshotDefinitions(db);
	for (auto &route : registered.routes) {
		state.DropRoute(route.name);
	}
	for (auto &stream : registered.streams) {
		state.DropStream(stream.name);
	}
	for (auto &folder : registered.statics) {
		state.DropStatic(folder.name);
	}
	for (auto &hook : registered.hooks) {
		state.DropHook(hook.name);
	}
	for (auto &login : registered.logins) {
		QuackapiForgetLogin(db, login.name);
	}
	for (auto &route : registered.graphql_routes) {
		state.DropGraphqlRoute(route.name);
	}
	state.ClearGraphqlTables();
	for (auto &relation : registered.graphql_relations) {
		state.DropGraphqlRelation(relation.table, relation.name);
	}
	for (auto &webhook : registered.webhooks) {
		state.DropWebhook(webhook.name);
	}
	for (auto &queue : registered.queues) {
		state.DropQueue(queue.name);
	}
	for (auto &lane : registered.lanes) {
		state.Lanes().Drop(lane.name);
	}
	for (auto &mount : registered.mounts) {
		state.DropMount(mount.name);
	}
	for (auto &handler : registered.error_handlers) {
		state.DropErrorHandler(handler.name);
	}
	for (auto &group : registered.groups) {
		state.DropGroup(group.name);
	}
	for (auto &middleware : registered.middlewares) {
		QuackapiMiddlewareRegistry::Get(db).Drop(middleware.name);
	}
	// Dropping a policy or a scheme drops its bindings or its keys.
	for (auto &policy : registered.masking_policies) {
		state.DropMaskingPolicy(policy.name);
	}
	for (auto &policy : registered.row_access_policies) {
		state.DropRowAccessPolicy(policy.name);
	}
	for (auto &auth : registered.auths) {
		state.DropAuth(auth.name);
	}
}

//===--------------------------------------------------------------------===//
// The table in the database file
//===--------------------------------------------------------------------===//

struct SavedRow {
	string kind;
	string name;
	string definition;

	bool operator==(const SavedRow &other) const {
		return kind == other.kind && name == other.name && definition == other.definition;
	}
};

constexpr const char *FORMAT_KIND = "format";

vector<SavedRow> EncodeRows(Definitions &definitions, bool include_secrets, const string &database) {
	SavedFormat format;
	format.version = SAVED_FORMAT_VERSION;
	format.include_secrets = include_secrets;
	format.database = database;
	auto mode = include_secrets ? SecretMode::INCLUDE : SecretMode::LEAVE_OUT;
	for (auto &login : definitions.logins) {
		login.secret_missing = login.client_secret.variable.empty() &&
		                       (login.secret_missing || (!include_secrets && !login.client_secret.Empty()));
	}
	for (auto &mount : definitions.mounts) {
		mount.headers_missing = mount.headers_missing || (!include_secrets && !mount.headers.empty());
	}
	vector<SavedRow> rows;
	rows.push_back({FORMAT_KIND, "", DefinitionWriter::Write(format, mode)});
	ForEachKind(definitions, [&](const char *kind, auto &list) {
		for (auto &definition : list) {
			rows.push_back({kind, DisplayName(definition), DefinitionWriter::Write(definition, mode)});
		}
	});
	return rows;
}

SavedFormat DecodeFormat(const vector<SavedRow> &rows) {
	if (rows.empty() || rows[0].kind != FORMAT_KIND) {
		throw InvalidInputException("The saved quackapi definitions do not start with their format version");
	}
	SavedFormat format;
	try {
		format = DefinitionReader::Read<SavedFormat>(rows[0].definition);
	} catch (std::exception &ex) {
		throw InvalidInputException("Cannot read the format of the saved quackapi definitions: %s",
		                            ErrorData(ex).RawMessage());
	}
	if (format.version > SAVED_FORMAT_VERSION) {
		throw InvalidInputException("The definitions in this file were saved by a newer quackapi (format %d, this one "
		                            "reads up to %d). Update quackapi to restore them",
		                            format.version, SAVED_FORMAT_VERSION);
	}
	return format;
}

void DecodeRow(const SavedRow &row, Definitions &definitions) {
	bool found = false;
	try {
		ForEachKind(definitions, [&](const char *kind, auto &list) {
			if (row.kind == kind) {
				using T = typename std::remove_reference<decltype(list)>::type::value_type;
				list.push_back(DefinitionReader::Read<T>(row.definition));
				found = true;
			}
		});
	} catch (std::exception &ex) {
		throw InvalidInputException("Cannot read the saved %s \"%s\": %s", row.kind, row.name,
		                            ErrorData(ex).RawMessage());
	}
	if (!found) {
		throw InvalidInputException("Cannot read the saved %s \"%s\": this version of quackapi does not know that kind",
		                            row.kind, row.name);
	}
}

//! Access to _quackapi.definitions in the database that route handlers run in.
class SavedTable {
public:
	explicit SavedTable(DatabaseInstance &db) : con(db) {
		auto &manager = DatabaseManager::Get(db);
		auto name = manager.GetDefaultDatabase();
		auto attached = manager.GetDatabase(name);
		if (!attached) {
			throw InvalidInputException("quackapi: this session has no default database");
		}
		database = name.GetIdentifierName();
		read_only = attached->IsReadOnly();
		in_memory = attached->GetCatalog().InMemory();
		schema_sql = Quote(database) + "." + Quote(SAVED_SCHEMA);
		table_sql = schema_sql + "." + Quote(SAVED_TABLE);
		usage_sql = schema_sql + "." + Quote(USAGE_TABLE);
	}

	bool Exists() {
		return Exists(SAVED_TABLE);
	}

	bool Exists(const char *table) {
		// system.main: a macro in the file cannot stand in for the catalog function. Views are not listed.
		auto result = Run("SELECT count(*) FROM system.main.duckdb_tables() "
		                  "WHERE database_name = $1 AND schema_name = $2 AND table_name = $3",
		                  Value(database), Value(SAVED_SCHEMA), Value(table));
		return result->Fetch()->GetValue(0, 0).GetValue<int64_t>() > 0;
	}

	//! Rows in saved order, the format row first. Empty when nothing was saved.
	vector<SavedRow> Read() {
		vector<SavedRow> rows;
		if (!Exists()) {
			return rows;
		}
		auto result = Run("SELECT kind, name, definition FROM " + table_sql + " ORDER BY position");
		while (auto chunk = result->Fetch()) {
			if (chunk->size() == 0) {
				break;
			}
			for (idx_t i = 0; i < chunk->size(); i++) {
				rows.push_back({chunk->GetValue(0, i).ToString(), chunk->GetValue(1, i).ToString(),
				                chunk->GetValue(2, i).ToString()});
			}
		}
		return rows;
	}

	//! Make the table hold exactly these rows, writing only the positions that differ.
	void Write(const vector<SavedRow> &rows) {
		RequireWritable("save");
		Run("BEGIN TRANSACTION");
		try {
			Run("CREATE SCHEMA IF NOT EXISTS " + schema_sql);
			Run("CREATE TABLE IF NOT EXISTS " + table_sql +
			    " (position BIGINT NOT NULL, kind VARCHAR NOT NULL, name VARCHAR NOT NULL, "
			    "definition VARCHAR NOT NULL)");
			auto old_rows = Read();
			for (idx_t i = 0; i < MaxValue(old_rows.size(), rows.size()); i++) {
				if (i < old_rows.size() && i < rows.size() && old_rows[i] == rows[i]) {
					continue;
				}
				auto position = Value::BIGINT(NumericCast<int64_t>(i));
				if (i < old_rows.size()) {
					Run("DELETE FROM " + table_sql + " WHERE position = $1", position);
				}
				if (i < rows.size()) {
					Run("INSERT INTO " + table_sql + " VALUES ($1, $2, $3, $4)", position, Value(rows[i].kind),
					    Value(rows[i].name), Value(rows[i].definition));
				}
			}
			Run("COMMIT");
		} catch (...) {
			con.Query("ROLLBACK");
			throw;
		}
	}

	vector<QuackapiApiKeyUsage> ReadUsage() {
		vector<QuackapiApiKeyUsage> rows;
		if (!Exists(USAGE_TABLE)) {
			return rows;
		}
		auto result = Run("SELECT key_id, route, day, requests, refused, epoch_us(last_used_at) FROM " + usage_sql);
		while (auto chunk = result->Fetch()) {
			if (chunk->size() == 0) {
				break;
			}
			for (idx_t i = 0; i < chunk->size(); i++) {
				QuackapiApiKeyUsage row;
				row.key_id = chunk->GetValue(0, i).ToString();
				row.route = chunk->GetValue(1, i).ToString();
				row.day = chunk->GetValue(2, i).GetValue<date_t>();
				row.requests = chunk->GetValue(3, i).GetValue<int64_t>();
				row.refused = chunk->GetValue(4, i).GetValue<int64_t>();
				row.last_used_at = chunk->GetValue(5, i).GetValue<int64_t>();
				rows.push_back(std::move(row));
			}
		}
		return rows;
	}

	//! Each row replaces the one with its key, route and day.
	void WriteUsage(const vector<QuackapiApiKeyUsage> &usage, date_t oldest) {
		const auto row_type = LogicalType::STRUCT({{"key_id", LogicalType::VARCHAR},
		                                           {"route", LogicalType::VARCHAR},
		                                           {"day", LogicalType::DATE},
		                                           {"requests", LogicalType::BIGINT},
		                                           {"refused", LogicalType::BIGINT},
		                                           {"last_used_at", LogicalType::TIMESTAMP}});
		vector<Value> rows;
		for (auto &row : usage) {
			rows.push_back(Value::STRUCT(row_type, {Value(row.key_id), Value(row.route), Value::DATE(row.day),
			                                        Value::BIGINT(row.requests), Value::BIGINT(row.refused),
			                                        Value::TIMESTAMP(timestamp_t(row.last_used_at))}));
		}
		if (auto info = con.TableInfo(Identifier(database), Identifier(SAVED_SCHEMA), Identifier(USAGE_TABLE))) {
			// Written every few seconds, which must not make cached answers from the same file stale.
			QuackapiState::Get(*con.context->db).ResponseCache().WatchOneTable(con, info->qualified_name);
		}
		Run("BEGIN TRANSACTION");
		try {
			Run("CREATE SCHEMA IF NOT EXISTS " + schema_sql);
			Run("CREATE TABLE IF NOT EXISTS " + usage_sql +
			    " (key_id VARCHAR, route VARCHAR, day DATE, requests BIGINT NOT NULL, refused BIGINT NOT NULL, "
			    "last_used_at TIMESTAMP NOT NULL, PRIMARY KEY (key_id, route, day))");
			Run("INSERT OR REPLACE INTO " + usage_sql + " SELECT unnest($1, max_depth := 2)",
			    Value::LIST(row_type, std::move(rows)));
			Run("DELETE FROM " + usage_sql + " WHERE day < $1", Value::DATE(oldest));
			Run("COMMIT");
		} catch (...) {
			con.Query("ROLLBACK");
			throw;
		}
	}

	bool Drop() {
		RequireWritable("forget");
		if (Exists(USAGE_TABLE)) {
			Run("DROP TABLE " + usage_sql);
		}
		if (!Exists()) {
			return false;
		}
		Run("DROP TABLE " + table_sql);
		// Fails when the schema holds something else, which then stays.
		con.Query("DROP SCHEMA " + schema_sql);
		return true;
	}

	bool ReadOnly() const {
		return read_only;
	}
	const string &Database() const {
		return database;
	}
	Connection &GetConnection() {
		return con;
	}

private:
	static string Quote(const string &identifier) {
		return "\"" + StringUtil::Replace(identifier, "\"", "\"\"") + "\"";
	}
	void RequireWritable(const char *action) {
		if (in_memory) {
			throw InvalidInputException("quackapi_%s: \"%s\" is an in-memory database, so it has no file to keep "
			                            "definitions in. Open a database file, for example: duckdb app.db",
			                            action, database);
		}
		if (read_only) {
			throw InvalidInputException("quackapi_%s: \"%s\" is open read-only", action, database);
		}
	}
	template <class... ARGS>
	unique_ptr<QueryResult> Run(const string &sql, ARGS... args) {
		unique_ptr<QueryResult> result = con.Query(sql, args...);
		if (result->HasError()) {
			result->ThrowError();
		}
		return result;
	}

	Connection con;
	string database;
	string schema_sql;
	string table_sql;
	string usage_sql;
	bool read_only;
	bool in_memory;
};

//! Whether this session's definitions and the file's are the same set.
class SavedState : public ObjectCacheEntry {
public:
	static constexpr const char *CACHE_KEY = "quackapi_saved_state";

	static string ObjectType() {
		return "quackapi_saved_state";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	static SavedState &Get(DatabaseInstance &db) {
		auto state = db.GetObjectCache().GetOrCreate<SavedState>(CACHE_KEY);
		if (!state) {
			throw InternalException("quackapi: failed to create the saved-definitions state");
		}
		return *state;
	}

	//! Held while the table is read or written, so that the last writer has seen every change.
	std::mutex mutex;
	//! This session saved or restored the definitions.
	bool in_use = false;
	bool read_only = false;
	bool include_secrets = false;
	//! The last change is in effect but not in the table, because writing it failed.
	bool unsaved = false;
	//! The connection whose open transaction changed definitions. Nobody else may change them until it ends, because
	//! ROLLBACK puts them back as they were, and they are not saved until then. INVALID_INDEX when there is none.
	idx_t changing = DConstants::INVALID_INDEX;

	bool Changing() const {
		return changing != DConstants::INVALID_INDEX;
	}
	void EndChange() {
		std::lock_guard<std::mutex> lock(mutex);
		changing = DConstants::INVALID_INDEX;
	}
};

constexpr const char *OPEN_CHANGE = "Another connection has changed routes, policies or other definitions in a "
                                    "transaction that is still open. Try again after its COMMIT or ROLLBACK";

//! Writes what was counted since the last call. Called with the state's mutex held.
void SaveUsage(DatabaseInstance &db, const SavedState &state) {
	if (!state.in_use || state.read_only) {
		return;
	}
	auto &keys = QuackapiState::Get(db).ApiKeys();
	auto usage = keys.TakeUnsavedUsage();
	if (usage.empty()) {
		return;
	}
	try {
		SavedTable(db).WriteUsage(usage,
		                          Timestamp::GetDate(Timestamp::GetCurrentTimestamp()) - QuackapiApiKeys::USAGE_DAYS);
	} catch (...) {
		keys.MarkUnsaved(usage);
		throw;
	}
}

//===--------------------------------------------------------------------===//
// ROLLBACK
//===--------------------------------------------------------------------===//

//! What tells two definitions of one kind apart.
template <class T>
string DefinitionId(const T &definition) {
	return DisplayName(definition);
}
string DefinitionId(const QuackapiApiKeyEntry &key) {
	return key.id;
}
string DefinitionId(const QuackapiGraphqlTable &table) {
	return (table.is_route ? "route " : "table ") + table.name;
}

template <class T>
string Encode(const T &definition) {
	return DefinitionWriter::Write(definition, SecretMode::INCLUDE);
}

//! One definition that a statement created, replaced or dropped.
struct DefinitionChange {
	std::type_index type;
	string id;
	//! The definition before the statement, of the type above, and its place in the list. Null when there was none.
	shared_ptr<void> before;
	idx_t position;
	//! The encoded definition after the statement. Empty when it dropped it.
	string after;
};

//! The changes of the transaction that BEGIN opened on one connection.
class DefinitionUndo : public ClientContextState {
public:
	static constexpr const char *STATE = "quackapi.definition_undo";

	void Remember(DatabaseInstance &db, Definitions &before, vector<QuackapiApiKeyUsage> usage_before) {
		auto after = SnapshotDefinitions(db);
		after.routes = QuackapiState::Get(db).SnapshotRoutes();
		ForEachKind(before, [&](const char *kind, auto &old_list) {
			ForEachKind(after, [&](const char *other_kind, auto &new_list) {
				if constexpr (std::is_same<decltype(old_list), decltype(new_list)>::value) {
					if (string(kind) == other_kind) {
						RememberList(old_list, new_list);
					}
				}
			});
		});
		for (auto &usage : usage_before) {
			if (std::any_of(changes.begin(), changes.end(), [&](const DefinitionChange &change) {
				    return change.type == typeid(QuackapiApiKeyEntry) && change.id == usage.key_id &&
				           change.after.empty();
			    })) {
				key_usage.push_back(std::move(usage));
			}
		}
	}
	bool Pending() const {
		return !changes.empty();
	}

	void TransactionCommit(MetaTransaction &, ClientContext &context) override {
		if (Pending()) {
			Clear();
			SavedState::Get(*context.db).EndChange();
			QuackapiKeepSaved(context);
		}
	}
	void TransactionRollback(MetaTransaction &, ClientContext &context) override {
		if (Pending()) {
			Undo(*context.db);
			Clear();
			SavedState::Get(*context.db).EndChange();
			QuackapiKeepSaved(context);
		}
	}

private:
	template <class T>
	void RememberList(vector<T> &old_list, vector<T> &new_list) {
		unordered_map<string, string> remaining;
		for (auto &definition : new_list) {
			remaining[DefinitionId(definition)] = Encode(definition);
		}
		// Undo goes backwards through the changes, so it puts the first of a list back first.
		for (idx_t i = old_list.size(); i-- > 0;) {
			auto id = DefinitionId(old_list[i]);
			auto now = remaining.find(id);
			auto after = now == remaining.end() ? string() : now->second;
			if (after != Encode(old_list[i])) {
				changes.push_back({typeid(T), id, make_shared_ptr<T>(old_list[i]), i, after});
			}
			remaining.erase(id);
		}
		for (auto &created : remaining) {
			changes.push_back({typeid(T), created.first, nullptr, 0, created.second});
		}
	}

	//! Take the changes to one list back, except to what somebody else has changed since. Returns whether it changed.
	template <class T>
	bool UndoList(vector<T> &list) {
		bool changed = false;
		for (idx_t i = changes.size(); i-- > 0;) {
			auto &change = changes[i];
			if (change.type != typeid(T)) {
				continue;
			}
			auto current = std::find_if(list.begin(), list.end(),
			                            [&](const T &definition) { return DefinitionId(definition) == change.id; });
			if ((current == list.end() ? string() : Encode(*current)) != change.after) {
				continue;
			}
			if (!change.before) {
				list.erase(current);
			} else {
				auto &before = *static_cast<const T *>(change.before.get());
				if (current != list.end()) {
					*current = before;
				} else {
					list.insert(list.begin() + NumericCast<int64_t>(MinValue<idx_t>(change.position, list.size())),
					            before);
				}
			}
			changed = true;
		}
		return changed;
	}

	void Undo(DatabaseInstance &db) {
		auto &state = QuackapiState::Get(db);
		std::lock_guard<std::recursive_mutex> statements(state.StatementMutex());
		auto edit = [&](auto &list) {
			return UndoList(list);
		};
		QuackapiMiddlewareRegistry::Get(db).EditDefinitions(edit);
		state.EditDefinitions(edit);
		UndoLogins(db);
		UndoApiKeys(state.ApiKeys());
		Connection con(db);
		for (auto &change : changes) {
			if (change.type == typeid(QuackapiRoute)) {
				state.ResponseCache().Clear(change.id);
			} else if (change.type == typeid(QuackapiStaticFolder) && change.before) {
				auto &folder = *static_cast<const QuackapiStaticFolder *>(change.before.get());
				if (!MayRead(con, folder.directory).empty()) {
					state.CloseStatic(folder.name);
				}
			}
		}
		// Jobs may have been waiting for a route that is back.
		state.JobSignal()->Notify();
	}

	void UndoLogins(DatabaseInstance &db) {
		auto logins = QuackapiSnapshotLogins(db);
		if (!UndoList(logins)) {
			return;
		}
		for (auto &login : QuackapiSnapshotLogins(db)) {
			QuackapiForgetLogin(db, login.name);
		}
		for (auto &login : logins) {
			QuackapiRestoreLogin(db, login);
		}
	}

	//! A statement drops keys with their scheme, or gives the scheme another case.
	void UndoApiKeys(QuackapiApiKeys &keys) {
		for (idx_t i = changes.size(); i-- > 0;) {
			auto &change = changes[i];
			if (change.type != typeid(QuackapiApiKeyEntry) || !change.before) {
				continue;
			}
			auto before = *static_cast<const QuackapiApiKeyEntry *>(change.before.get());
			if (change.after.empty()) {
				keys.Add(before);
			} else {
				keys.RenameScheme(before.auth_name, before.auth_name);
			}
		}
		// Quotas go on where they were.
		keys.RestoreUsage(key_usage, Timestamp::GetCurrentTimestamp().value);
	}

	void Clear() {
		changes.clear();
		key_usage.clear();
	}

	//! In the order they were made.
	vector<DefinitionChange> changes;
	//! What the dropped keys had been used for.
	vector<QuackapiApiKeyUsage> key_usage;
};

//===--------------------------------------------------------------------===//
// What stops a restored definition from working
//===--------------------------------------------------------------------===//

string AuthProblem(DatabaseInstance &db, const string &scheme) {
	QuackapiAuth auth;
	if (scheme.empty() || QuackapiState::Get(db).GetAuth(scheme, auth)) {
		return string();
	}
	return "auth scheme \"" + scheme + "\" does not exist, so every request is refused";
}

string ScriptProblem(Connection &con, QuackapiRoute route) {
	try {
		QuackapiEnterExampleTenant(con, route.require_auth);
		con.context->RunFunctionInTransaction([&]() { QuackapiResolveParams(*con.context, route.params); });
		unique_ptr<QuackapiPlannedBody> body;
		if (route.body_rows) {
			body = make_uniq<QuackapiPlannedBody>(*con.context, route.body_columns);
		}
		QuackapiDescribeScript(con, QuackapiScript::Parse(route.handler_sql), QuackapiDeclaredParams(con, route));
	} catch (std::exception &ex) {
		return ErrorData(ex).RawMessage();
	}
	return string();
}

string HandlerProblem(Connection &con, const string &sql, const string &require_auth = string(),
                      const string &body_columns = string()) {
	if (QuackapiAuthHasTenants(*con.context->db, require_auth)) {
		Connection tenant(*con.context->db);
		try {
			QuackapiEnterExampleTenant(tenant, require_auth);
		} catch (std::exception &ex) {
			return ErrorData(ex).RawMessage();
		}
		return HandlerProblem(tenant, sql, string(), body_columns);
	}
	string exec_param;
	if (QuackapiExecRouteParam(sql, exec_param)) {
		return string();
	}
	unique_ptr<QuackapiPlannedBody> body;
	if (!body_columns.empty()) {
		body = make_uniq<QuackapiPlannedBody>(*con.context, body_columns);
	}
	auto prepared = con.Prepare(sql);
	return prepared->HasError() ? prepared->GetError() : string();
}

string TableProblem(Connection &con, const string &table_name) {
	auto prepared = con.Prepare("SELECT 1 FROM " + table_name);
	return prepared->HasError() ? "its table cannot be found: " + prepared->GetError() : string();
}

template <class T>
string Problem(DatabaseInstance &, Connection &, const T &) {
	return string();
}
//! The problem of a restored secret whose environment variable gave nothing.
string UnreadProblem(const QuackapiSecret &secret, const string &consequence) {
	return "the environment variable " + secret.variable + " with its secret is not set or cannot be read, so " +
	       consequence;
}
string Problem(DatabaseInstance &db, Connection &con, const QuackapiAuth &auth) {
	if (auth.kind == QuackapiAuthKind::BASIC) {
		return HandlerProblem(con, auth.users_sql);
	}
	if (auth.kind == QuackapiAuthKind::OAUTH_SERVER) {
		QuackapiAuth users;
		QuackapiLoginOptions login;
		const bool found = auth.users_login ? QuackapiGetLogin(db, auth.users_from, login)
		                                    : QuackapiState::Get(db).GetAuth(auth.users_from, users);
		return found ? string() : "its USERS \"" + auth.users_from + "\" does not exist, so nobody can sign in";
	}
	if (!auth.NeedsSecret()) {
		return auth.previous_secret.variable.empty() || !auth.previous_secret.Empty()
		           ? QuackapiCheckHmacSecrets(auth)
		           : UnreadProblem(auth.previous_secret, "only the new secret is accepted");
	}
	if (auth.secret.variable.empty()) {
		return "its secret is not saved, so every request is refused until CREATE OR REPLACE AUTH sets it again, "
		       "together with the scheme's other options";
	}
	return UnreadProblem(auth.secret, "every request is refused");
}
string Problem(DatabaseInstance &, Connection &, const QuackapiWebhook &webhook) {
	if (!webhook.secret.Empty()) {
		return string();
	}
	if (!webhook.secret.variable.empty()) {
		return UnreadProblem(webhook.secret, "nothing is sent");
	}
	return "its secret is not saved, so nothing is sent until CREATE OR REPLACE WEBHOOK sets it again";
}
string Problem(DatabaseInstance &db, Connection &con, const QuackapiRoute &route) {
	auto problem = AuthProblem(db, route.require_auth);
	if (problem.empty() && !route.problem.empty()) {
		return route.problem + ". Every request gets a 500 until CREATE OR REPLACE ROUTE";
	}
	if (problem.empty() && !route.body_schema.empty()) {
		auto load = con.Query("LOAD json_schema");
		problem = load->HasError() ? "BODY SCHEMA needs the json_schema extension: " + load->GetError() : string();
	}
	if (route.body_rows && route.body_columns.empty()) {
		return problem; // its columns are the client's
	}
	if (problem.empty() && QuackapiScript::Is(route.handler_sql)) {
		Connection own(db);
		return ScriptProblem(own, route);
	}
	return problem.empty() ? HandlerProblem(con, route.handler_sql, route.require_auth, route.body_columns) : problem;
}
string Problem(DatabaseInstance &, Connection &con, const QuackapiLoginOptions &login) {
	if (!login.secret_missing) {
		return login.allow_sql.empty() ? string() : HandlerProblem(con, login.allow_sql);
	}
	if (!login.client_secret.variable.empty()) {
		return UnreadProblem(login.client_secret, "every sign-in is refused");
	}
	return "its client secret is not saved, so every sign-in is refused until CREATE OR REPLACE LOGIN sets it again";
}
string Problem(DatabaseInstance &db, Connection &con, const QuackapiStream &stream) {
	auto problem = AuthProblem(db, stream.require_auth);
	return problem.empty() ? HandlerProblem(con, stream.handler_sql, stream.require_auth) : problem;
}
string Problem(DatabaseInstance &db, Connection &con, const QuackapiStaticFolder &folder) {
	auto refused = MayRead(con, folder.directory);
	if (!refused.empty()) {
		return refused;
	}
	try {
		QuackapiStaticDirectory(folder.directory);
	} catch (const std::exception &ex) {
		return ErrorData(ex).RawMessage();
	}
	return AuthProblem(db, folder.require_auth);
}
string Problem(DatabaseInstance &db, Connection &, const QuackapiMount &mount) {
	if (mount.headers_missing) {
		return "its headers are not saved, so every request is refused until CREATE OR REPLACE MOUNT sets them again";
	}
	return AuthProblem(db, mount.require_auth);
}
string Problem(DatabaseInstance &, Connection &con, const QuackapiErrorHandler &handler) {
	return HandlerProblem(con, handler.handler_sql);
}
string Problem(DatabaseInstance &db, Connection &con, const QuackapiMiddleware &middleware) {
	QuackapiGroup group;
	auto &state = QuackapiState::Get(db);
	if (!middleware.group_name.empty() && !state.GetGroup(middleware.group_name, group) &&
	    state.GroupMembers(middleware.group_name).empty()) {
		return "group \"" + middleware.group_name + "\" does not exist, so it never runs";
	}
	return QuackapiMiddlewareProblem(con, middleware.handler_sql);
}
string PolicyProblem(const string &expression) {
	auto parameter = QuackapiPolicyRequestParameter(expression);
	return parameter.empty() ? string()
	                         : "it uses " + parameter +
	                               ", which a request could set, so every request to its table is "
	                               "refused until CREATE OR REPLACE corrects it";
}
string Problem(DatabaseInstance &, Connection &, const QuackapiRowAccessPolicy &policy) {
	return PolicyProblem(policy.expression);
}
string Problem(DatabaseInstance &, Connection &, const QuackapiMaskingPolicy &policy) {
	return PolicyProblem(policy.expression);
}
string Problem(DatabaseInstance &, Connection &con, const QuackapiRowAccessBinding &binding) {
	return TableProblem(con, binding.table_name);
}
string Problem(DatabaseInstance &, Connection &con, const QuackapiMaskingBinding &binding) {
	return TableProblem(con, binding.table_name);
}
string Problem(DatabaseInstance &db, Connection &, const QuackapiGraphqlRoute &route) {
	return AuthProblem(db, route.require_auth);
}

vector<QuackapiRestoredDefinition> DescribeDefinitions(DatabaseInstance &db, Connection &con,
                                                       Definitions &definitions) {
	vector<QuackapiRestoredDefinition> result;
	ForEachKind(definitions, [&](const char *kind, auto &list) {
		for (auto &definition : list) {
			result.push_back({kind, DisplayName(definition), Problem(db, con, definition)});
		}
	});
	return result;
}

//===--------------------------------------------------------------------===//
// Table functions
//===--------------------------------------------------------------------===//

struct SaveBindData : public TableFunctionData {
	bool include_secrets_given = false;
	bool include_secrets = false;
	bool replace = false;
};

struct RowsState : public GlobalTableFunctionState {
	bool initialized = false;
	vector<vector<Value>> rows;
	idx_t offset = 0;
};

unique_ptr<GlobalTableFunctionState> RowsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<RowsState>();
}

//! Runs FILL on the first call (never while binding or explaining) and emits the rows it returns.
template <vector<vector<Value>> (*FILL)(ClientContext &, const FunctionData &)>
void RowsExec(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &state = data_p.global_state->Cast<RowsState>();
	if (!state.initialized) {
		state.rows = FILL(context, *data_p.bind_data);
		state.initialized = true;
	}
	idx_t count = 0;
	for (; state.offset < state.rows.size() && count < STANDARD_VECTOR_SIZE; state.offset++, count++) {
		auto &row = state.rows[state.offset];
		for (idx_t col = 0; col < row.size(); col++) {
			output.SetValue(col, count, row[col]);
		}
	}
	output.SetChildCardinality(count);
}

void VarcharColumns(vector<LogicalType> &return_types, vector<Identifier> &names, const vector<string> &columns) {
	for (auto &column : columns) {
		return_types.emplace_back(LogicalType::VARCHAR);
		names.emplace_back(column);
	}
}

unique_ptr<FunctionData> SaveBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                  vector<Identifier> &names) {
	auto bind_data = make_uniq<SaveBindData>();
	auto read = [&](const char *name, bool &value) {
		auto entry = input.named_parameters.find(Identifier(name));
		if (entry == input.named_parameters.end()) {
			return false;
		}
		if (entry->second.IsNull()) {
			throw InvalidInputException("quackapi_save: %s must be true or false", name);
		}
		value = entry->second.GetValue<bool>();
		return true;
	};
	bind_data->include_secrets_given = read("include_secrets", bind_data->include_secrets);
	read("replace", bind_data->replace);
	VarcharColumns(return_types, names, {"status"});
	return std::move(bind_data);
}

vector<vector<Value>> Save(ClientContext &context, const FunctionData &data) {
	auto &options = data.Cast<SaveBindData>();
	auto &db = *context.db;
	auto &state = SavedState::Get(db);
	std::lock_guard<std::mutex> lock(state.mutex);
	if (state.Changing()) {
		throw InvalidInputException(
		    "quackapi_save: a transaction that changed definitions is still open. Save after its "
		    "COMMIT or ROLLBACK");
	}
	SavedTable table(db);
	if (!state.in_use && !options.replace && table.Read().size() > 1) {
		throw InvalidInputException("quackapi_save: this file already has saved definitions that this session has not "
		                            "restored. Run quackapi_restore() before creating anything, or replace them with "
		                            "quackapi_save(replace := true)");
	}
	// Without the option, a file keeps the choice that was made for it in this session or restored with it.
	auto include_secrets = options.include_secrets_given ? options.include_secrets : state.include_secrets;
	auto definitions = SnapshotDefinitions(db);
	table.Write(EncodeRows(definitions, include_secrets, table.Database()));
	state.in_use = true;
	state.read_only = false;
	state.include_secrets = include_secrets;
	auto &keys = QuackapiState::Get(db).ApiKeys();
	keys.MarkUnsaved(keys.SnapshotUsage());
	// Makes the table now: a new table later would make every cached answer from this file stale.
	table.WriteUsage({}, date_t(0));
	SaveUsage(db, state);

	auto count = CountDefinitions(definitions);
	auto status = StringUtil::Format("Saved %llu definition%s in %s. Later CREATE and DROP statements update them",
	                                 (unsigned long long)count, count == 1 ? "" : "s", table.Database());
	string left_out;
	for (auto &auth : definitions.auths) {
		if (!include_secrets && (auth.secret.Written() || auth.previous_secret.Written())) {
			left_out += (left_out.empty() ? "" : ", ") + auth.name;
		}
	}
	for (auto &webhook : definitions.webhooks) {
		if (!include_secrets && webhook.secret.variable.empty()) {
			left_out += (left_out.empty() ? "" : ", ") + webhook.name;
		}
	}
	for (auto &login : definitions.logins) {
		if (login.secret_missing) {
			left_out += (left_out.empty() ? "" : ", ") + login.name;
		}
	}
	for (auto &mount : definitions.mounts) {
		if (mount.headers_missing) {
			left_out += (left_out.empty() ? "" : ", ") + mount.name;
		}
	}
	if (!left_out.empty()) {
		status += ". Not saved: the secret of " + left_out;
	}
	return {{Value(status)}};
}

struct RestoreBindData : public TableFunctionData {
	//! Set by api_keys := [...]: restore the API keys of these schemes and nothing else.
	bool only_keys = false;
	case_insensitive_set_t schemes;
};

unique_ptr<FunctionData> RestoreBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                     vector<Identifier> &names) {
	auto bind_data = make_uniq<RestoreBindData>();
	auto entry = input.named_parameters.find("api_keys");
	if (entry != input.named_parameters.end()) {
		bind_data->only_keys = true;
		if (!entry->second.IsNull()) {
			for (auto &scheme : ListValue::GetChildren(entry->second)) {
				bind_data->schemes.insert(scheme.ToString());
			}
		}
		if (bind_data->schemes.empty()) {
			throw InvalidInputException("quackapi_restore: api_keys must be a list of auth schemes, such as ['site']");
		}
	}
	VarcharColumns(return_types, names, {"kind", "name", "problem"});
	return std::move(bind_data);
}

vector<QuackapiRestoredDefinition> RestoreDefinitions(DatabaseInstance &db, const RestoreBindData &options);

vector<vector<Value>> Restore(ClientContext &context, const FunctionData &data) {
	vector<vector<Value>> rows;
	for (auto &restored : RestoreDefinitions(*context.db, data.Cast<RestoreBindData>())) {
		rows.push_back({Value(restored.kind), Value(restored.name),
		                restored.problem.empty() ? Value(LogicalType::VARCHAR) : Value(restored.problem)});
	}
	return rows;
}

unique_ptr<FunctionData> SavedBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                   vector<Identifier> &names) {
	VarcharColumns(return_types, names, {"kind", "name", "definition"});
	return make_uniq<TableFunctionData>();
}

//! Reads the file only: nothing is registered and no saved SQL is prepared.
vector<vector<Value>> Saved(ClientContext &context, const FunctionData &) {
	auto &db = *context.db;
	std::lock_guard<std::mutex> lock(SavedState::Get(db).mutex);
	auto saved = SavedTable(db).Read();
	vector<vector<Value>> rows;
	if (saved.empty()) {
		return rows;
	}
	DecodeFormat(saved);
	Definitions definitions;
	for (idx_t i = 1; i < saved.size(); i++) {
		DecodeRow(saved[i], definitions);
	}
	ForEachKind(definitions, [&](const char *kind, auto &list) {
		for (auto &definition : list) {
			rows.push_back({Value(kind), Value(DisplayName(definition)),
			                Value(DefinitionWriter::Write(definition, SecretMode::LISTING))});
		}
	});
	return rows;
}

unique_ptr<FunctionData> ForgetBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                    vector<Identifier> &names) {
	VarcharColumns(return_types, names, {"status"});
	return make_uniq<TableFunctionData>();
}

vector<vector<Value>> Forget(ClientContext &context, const FunctionData &) {
	auto &db = *context.db;
	auto &state = SavedState::Get(db);
	std::lock_guard<std::mutex> lock(state.mutex);
	SavedTable table(db);
	auto dropped = table.Drop();
	state.in_use = false;
	state.include_secrets = false;
	return {{Value(dropped ? "Removed the saved definitions from " + table.Database() +
	                             ". Those in use now last until it closes"
	                       : "Nothing was saved in " + table.Database())}};
}

vector<QuackapiRestoredDefinition> RestoreDefinitions(DatabaseInstance &db, const RestoreBindData &options) {
	auto &state = SavedState::Get(db);
	std::lock_guard<std::mutex> lock(state.mutex);
	SavedTable table(db);
	if (state.in_use) {
		// Already the same set: a second restore, or a second server, only reports it.
		auto definitions = SnapshotDefinitions(db);
		return DescribeDefinitions(db, table.GetConnection(), definitions);
	}
	auto saved = table.Read();
	if (saved.empty()) {
		return {};
	}
	// Read everything before registering anything: a route without the policy, scheme or middleware
	// that could not be read would be more open than the one that was saved.
	auto format = DecodeFormat(saved);
	Definitions definitions;
	for (idx_t i = 1; i < saved.size(); i++) {
		DecodeRow(saved[i], definitions);
	}
	vector<QuackapiRestoredDefinition> left_out;
	if (options.only_keys) {
		Definitions kept;
		map<string, idx_t> others;
		for (auto &key : definitions.api_keys) {
			if (!options.schemes.count(key.auth_name)) {
				others[key.auth_name]++;
			}
		}
		for (auto &other : others) {
			left_out.push_back({"auth", other.first,
			                    "not in api_keys, so it is not restored, and the next change removes its " +
			                        std::to_string(other.second) + " saved API key" + (other.second == 1 ? "" : "s") +
			                        " from the file"});
		}
		for (auto &auth : definitions.auths) {
			if (auth.kind == QuackapiAuthKind::API_KEY && options.schemes.count(auth.name)) {
				kept.auths.push_back(auth);
			}
		}
		for (auto &key : definitions.api_keys) {
			if (options.schemes.count(key.auth_name)) {
				kept.api_keys.push_back(key);
			}
		}
		definitions = std::move(kept);
	}
	for (auto &binding : definitions.row_access_bindings) {
		FollowRename(binding.table_name, format.database, table.Database());
	}
	for (auto &binding : definitions.masking_bindings) {
		FollowRename(binding.table_name, format.database, table.Database());
	}
	auto present = SnapshotDefinitions(db);
	if (CountDefinitions(present) > 0) {
		throw InvalidInputException("This session already has definitions of its own. Restore the saved ones before "
		                            "creating any, or replace them with quackapi_save(replace := true)");
	}
	for (auto &auth : definitions.auths) {
		auth.TryReadSecrets(db);
	}
	for (auto &webhook : definitions.webhooks) {
		webhook.secret.TryRead(db);
	}
	for (auto &login : definitions.logins) {
		login.client_secret.TryRead(db);
		login.secret_missing =
		    login.secret_missing || (login.client_secret.Empty() && !login.client_secret.variable.empty());
	}
	try {
		QuackapiExactNames exact_names;
		ForEachKind(definitions, [&](const char *, auto &list) {
			for (auto &definition : list) {
				Register(db, definition);
			}
		});
	} catch (...) {
		Unregister(db);
		throw;
	}
	QuackapiState::Get(db).ApiKeys().RestoreUsage(table.ReadUsage(), Timestamp::GetCurrentTimestamp().value);
	state.in_use = true;
	state.read_only = table.ReadOnly();
	state.include_secrets = format.include_secrets;
	if (!state.read_only) {
		// CREATE QUEUE and CREATE ROUTE ... ASYNC would have done it.
		QuackapiUpgradeJobTables(db);
	}
	auto restored = DescribeDefinitions(db, table.GetConnection(), definitions);
	restored.insert(restored.end(), left_out.begin(), left_out.end());
	return restored;
}

} // namespace

vector<QuackapiRestoredDefinition> QuackapiRestoreSaved(DatabaseInstance &db) {
	return RestoreDefinitions(db, RestoreBindData());
}

std::unique_lock<std::recursive_mutex> QuackapiLockStatements(ClientContext &context) {
	std::unique_lock<std::recursive_mutex> lock(QuackapiState::Live(*context.db).StatementMutex(), std::try_to_lock);
	while (!lock.owns_lock()) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
		lock.try_lock();
	}
	return lock;
}

void QuackapiCheckNoOpenChange(DatabaseInstance &db) {
	auto &saved = SavedState::Get(db);
	std::lock_guard<std::mutex> lock(saved.mutex);
	if (saved.Changing()) {
		throw TransactionException(OPEN_CHANGE);
	}
}

vector<QuackapiDescribedDefinition> QuackapiDescribeDefinitions(DatabaseInstance &db) {
	vector<QuackapiDescribedDefinition> described;
	auto definitions = SnapshotDefinitions(db);
	ForEachKind(definitions, [&](const char *kind, auto &list) {
		using T = typename std::remove_reference<decltype(list)>::type::value_type;
		if constexpr (!std::is_same<T, QuackapiApiKeyEntry>::value) {
			for (auto &definition : list) {
				described.push_back({{typeid(T), StringUtil::Lower(DefinitionId(definition))},
				                     kind,
				                     DisplayName(definition),
				                     Encode(definition)});
			}
		}
	});
	return described;
}

QuackapiDefinitionPlaces::QuackapiDefinitionPlaces(QuackapiStaging &staging_p,
                                                   const std::set<QuackapiDefinitionKey> &keys)
    : staging(staging_p) {
	auto remove = [&](auto &list) {
		using T = typename std::remove_reference<decltype(list)>::type::value_type;
		typename std::remove_reference<decltype(list)>::type kept;
		for (auto &definition : list) {
			if (keys.count({typeid(T), StringUtil::Lower(DefinitionId(definition))}) == 0) {
				kept.push_back(definition);
			} else {
				first.emplace(typeid(T), kept.size());
			}
		}
		list = std::move(kept);
		return true;
	};
	staging.copy.state->EditDefinitions(remove);
	staging.copy.middlewares->EditDefinitions(remove);
	for (auto &login : QuackapiSnapshotLogins(staging.db)) {
		if (keys.count({typeid(QuackapiLoginOptions), StringUtil::Lower(login.name)}) > 0) {
			QuackapiForgetLogin(staging.db, login.name);
		}
	}
}

void QuackapiDefinitionPlaces::Restore() {
	auto place = [&](auto &list) {
		using T = typename std::remove_reference<decltype(list)>::type::value_type;
		auto entry = first.find(typeid(T));
		// Static folders have an order of their own.
		if (entry != first.end() && !std::is_same<T, QuackapiStaticFolder>::value) {
			auto made = std::stable_partition(list.begin(), list.end(), [&](const T &definition) {
				return staging.made.count({typeid(T), StringUtil::Lower(DefinitionId(definition))}) == 0;
			});
			const auto others = made - list.begin();
			std::rotate(list.begin() + MinValue<int64_t>(others, NumericCast<int64_t>(entry->second)), made,
			            list.end());
		}
		if constexpr (std::is_same<T, QuackapiMiddleware>::value) {
			for (idx_t i = 0; i < list.size(); i++) {
				list[i].registration_order = i + 1;
			}
		}
		return false;
	};
	staging.copy.state->EditDefinitions(place);
	staging.copy.middlewares->EditDefinitions(place);
}

string QuackapiApplyStatement(ClientContext &context, const std::function<string()> &apply) {
	auto &db = *context.db;
	const QuackapiLiveDefinitions live;
	auto lock = QuackapiLockStatements(context);
	auto &state = QuackapiState::Get(db);
	auto &saved = SavedState::Get(db);
	const bool autocommit = context.transaction.IsAutoCommit();
	{
		std::lock_guard<std::mutex> saved_lock(saved.mutex);
		if (saved.Changing() && saved.changing != context.GetConnectionId()) {
			throw TransactionException(OPEN_CHANGE);
		}
		if (!autocommit) {
			saved.changing = context.GetConnectionId();
		}
	}
	string message;
	if (autocommit) {
		message = apply();
	} else {
		auto undo = context.registered_state->GetOrCreate<DefinitionUndo>(DefinitionUndo::STATE);
		try {
			auto before = SnapshotDefinitions(db);
			before.routes = state.SnapshotRoutes();
			auto usage = state.ApiKeys().SnapshotUsage();
			message = apply();
			undo->Remember(db, before, std::move(usage));
		} catch (...) {
			if (!undo->Pending()) {
				saved.EndChange();
			}
			throw;
		}
		if (!undo->Pending()) {
			saved.EndChange();
		}
	}
	QuackapiKeepSaved(context);
	return message;
}

void QuackapiKeepSaved(ClientContext &context) {
	const QuackapiLiveDefinitions live;
	auto &db = *context.db;
	auto &state = SavedState::Get(db);
	std::lock_guard<std::mutex> lock(state.mutex);
	if (!state.in_use || state.read_only) {
		return;
	}
	if (state.Changing()) {
		// The transaction may still be rolled back. Its end saves everything.
		state.unsaved = true;
		return;
	}
	try {
		auto definitions = SnapshotDefinitions(db);
		SavedTable table(db);
		table.Write(EncodeRows(definitions, state.include_secrets, table.Database()));
		state.unsaved = false;
	} catch (std::exception &ex) {
		state.unsaved = true;
		throw IOException(
		    "The change is in effect, but it could not be saved, so a restart now would undo it. A running "
		    "server tries again every few seconds, and so does quackapi_save(). The error was: %s",
		    ErrorData(ex).RawMessage());
	}
}

//! Shared with the thread, which may outlive the saver: see the destructor.
struct QuackapiUsageSaver::Shared {
	weak_ptr<DatabaseInstance> db;
	std::mutex mutex;
	std::condition_variable wake;
	bool stopping = false;
	bool failing = false;

	void Save() {
		auto live = db.lock();
		if (!live) {
			return;
		}
		try {
			auto &state = SavedState::Get(*live);
			std::lock_guard<std::mutex> lock(state.mutex);
			if (state.unsaved && state.in_use && !state.read_only && !state.Changing()) {
				auto definitions = SnapshotDefinitions(*live);
				SavedTable table(*live);
				table.Write(EncodeRows(definitions, state.include_secrets, table.Database()));
				state.unsaved = false;
			}
			SaveUsage(*live, state);
			failing = false;
		} catch (std::exception &ex) {
			if (!failing) {
				fprintf(stderr, "quackapi: cannot save definitions or API key usage, trying again: %s\n",
				        ErrorData(ex).RawMessage().c_str());
			}
			failing = true;
		}
	}
};

QuackapiUsageSaver::QuackapiUsageSaver(DatabaseInstance &db) : shared(std::make_shared<Shared>()) {
	shared->db = db.shared_from_this();
	worker = std::thread([shared = shared]() {
		std::unique_lock<std::mutex> lock(shared->mutex);
		while (!shared->wake.wait_for(lock, std::chrono::seconds(5), [&] { return shared->stopping; })) {
			lock.unlock();
			shared->Save();
			lock.lock();
		}
	});
}

QuackapiUsageSaver::~QuackapiUsageSaver() {
	{
		std::lock_guard<std::mutex> lock(shared->mutex);
		shared->stopping = true;
	}
	shared->wake.notify_all();
	if (worker.get_id() == std::this_thread::get_id()) {
		// Save() held the last reference to the database, so the database is closing on the saver's own thread.
		worker.detach();
		return;
	}
	worker.join();
	shared->Save();
}

bool QuackapiHasUnusedSaved(DatabaseInstance &db) {
	auto &state = SavedState::Get(db);
	std::lock_guard<std::mutex> lock(state.mutex);
	return !state.in_use && SavedTable(db).Exists();
}

void RegisterQuackapiSavedFunctions(ExtensionLoader &loader) {
	TableFunction save("quackapi_save", {}, RowsExec<Save>, SaveBind, RowsInit);
	AddNamedParameter(save, "include_secrets", LogicalType::BOOLEAN);
	AddNamedParameter(save, "replace", LogicalType::BOOLEAN);
	QuackapiRegister(loader, save);
	TableFunction restore("quackapi_restore", {}, RowsExec<Restore>, RestoreBind, RowsInit);
	AddNamedParameter(restore, "api_keys", LogicalType::LIST(LogicalType::VARCHAR));
	QuackapiRegister(loader, restore);
	QuackapiRegister(loader, TableFunction("quackapi_saved", {}, RowsExec<Saved>, SavedBind, RowsInit));
	QuackapiRegister(loader, TableFunction("quackapi_forget", {}, RowsExec<Forget>, ForgetBind, RowsInit));
}

} // namespace duckdb
