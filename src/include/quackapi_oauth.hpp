#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/unordered_map.hpp"

#include "quackapi_jwt.hpp"
#include "quackapi_state.hpp"

namespace duckdb {

class DatabaseInstance;
class ExtensionLoader;

//===--------------------------------------------------------------------===//
// CREATE AUTH ... AS OAUTH SERVER: quackapi as the OAuth 2.1 authorization
// server of its own MCP endpoint, as MCP's authorization specification asks.
// People sign in with a BASIC scheme's password or a CREATE LOGIN, say yes on
// a consent page, and the assistant gets a short token bound to ISSUER/mcp.
//
// Clients and grants are in tables of the schema _quackapi, tokens only as
// hashes. Codes, and requests that wait for consent, live in memory.
//===--------------------------------------------------------------------===//

//! Reads ( ISSUER '<address>', USERS <name> [, EXPIRES <seconds>] [, TENANT_CLAIM '<claim>'] ). Returns an error, or
//! "".
string QuackapiParseOAuthServer(string &rest, QuackapiAuth &auth);
//! The checks that need the database. Throws, and fills auth.users_login.
void QuackapiCheckOAuthServer(DatabaseInstance &db, QuackapiAuth &auth);

//! Whether this server answers the path itself while there is an OAUTH SERVER.
bool QuackapiIsOAuthPath(const string &path);
//! Answers a request to one of those paths. `client` is the network it comes from. False when there is no OAUTH SERVER.
bool QuackapiHandleOAuth(DatabaseInstance &db, const quackapi_httplib::Request &req, const string &client,
                         quackapi_httplib::Response &res);

//! Checks an access token, and that its grant is still there. The claims are the user's.
QuackapiJwtResult QuackapiVerifyOAuthToken(DatabaseInstance &db, const QuackapiAuth &auth, const string &token);
//! What the tools behind the scheme REQUIRE SCOPE, each once: the scopes an assistant can ask for.
string QuackapiOAuthScopes(QuackapiState &state, const string &auth_name);
//! Whether the user behind an accepted token has these scopes, so that signing in again can give them to the assistant.
bool QuackapiOAuthUserHasScopes(DatabaseInstance &db, const unordered_map<string, string> &claims,
                                const string &scopes);

//! quackapi_oauth_clients(), quackapi_oauth_grants() and quackapi_revoke_oauth_grant(id).
void RegisterQuackapiOAuth(ExtensionLoader &loader);

} // namespace duckdb
