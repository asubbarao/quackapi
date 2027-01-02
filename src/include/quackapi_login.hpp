#pragma once

#include <set>

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_state.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// CREATE LOGIN: sign a browser in with an identity provider and start a session
// of our own. Authorization code flow with PKCE; who signed in is said by an ID
// token (OpenID Connect) or, for providers with only OAuth 2.0, by their API.
//===--------------------------------------------------------------------===//

//! One login, as CREATE LOGIN describes it.
struct QuackapiLoginOptions {
	string name;
	string path;
	//! OpenID Connect. Empty for an OAuth 2.0 provider, which the addresses below describe.
	string issuer;
	string authorize_url;
	string token_url;
	//! Answers a GET that carries the access token with a JSON object about the user.
	string user_url;
	//! GitHub's list of {email, primary, verified}. The user's own document may name an address nobody checked.
	string emails_url;
	//! Member of the user's document that never changes and is never given to someone else.
	string subject;
	//! Send the client secret in the body of the token request, not in an Authorization header.
	bool secret_in_body = false;
	string client_id;
	//! Empty for a public client, which PKCE alone protects.
	QuackapiSecret client_secret;
	//! Restored from a file that does not hold the secret. Every sign-in must be refused: an empty secret would
	//! make this a public client.
	bool secret_missing = false;
	//! The one redirect address registered with the provider, and its path on this server.
	string callback;
	string callback_path;
	//! CREATE AUTH ... JWT ( SECRET, COOKIE ) scheme that the session belongs to.
	string session;
	string scope = "openid email profile";
	//! Claims copied into the session, comma-separated: '<claim>' or '<claim> AS <name>'.
	string claims = "email, email_verified, name";
	string return_to = "/";
	QuackapiAuthKind algorithm = QuackapiAuthKind::JWT_RS256;
	int64_t expires_seconds = 3600;
	//! SELECT with $claims_*: who may enter. No row, no session; its columns become claims. Empty lets everyone in.
	string allow_sql;

	bool IsOAuth2() const {
		return !user_url.empty();
	}
	bool Secure() const {
		return StringUtil::StartsWith(StringUtil::Lower(callback), "https://");
	}
	//! Holds the state of a login under way. __Host- keeps other hosts of the domain from planting one.
	string FlowCookie() const {
		return (Secure() ? "__Host-login-" : "login-") + name;
	}
};

ParserExtension LoginDdlParserExtension();

//! quackapi_logins(), and the two functions that the routes of a login call.
void RegisterQuackapiLogin(ExtensionLoader &loader);

//! Asks the login's ALLOW query about a user who has signed in before, and brings their claims up to date. False when
//! the user may not enter; throws when that cannot be told.
bool QuackapiLoginAllows(DatabaseInstance &db, const QuackapiLoginOptions &login,
                         unordered_map<string, string> &claims);
bool QuackapiGetLogin(DatabaseInstance &db, const string &name, QuackapiLoginOptions &login);

//! For quackapi_saved.cpp. The two routes of a login are saved with the other routes, so these leave them alone.
vector<QuackapiLoginOptions> QuackapiSnapshotLogins(DatabaseInstance &db);
void QuackapiRestoreLogin(DatabaseInstance &db, const QuackapiLoginOptions &options);
//! Another registry with the same logins, for QuackapiStaging.
shared_ptr<ObjectCacheEntry> QuackapiCopyLogins(DatabaseInstance &db);
//! Puts the logins of such a copy in the place of the real ones. The names are those of logins that did not change.
void QuackapiPutLogins(DatabaseInstance &db, ObjectCacheEntry &copy, const std::set<string> &unchanged);
bool QuackapiForgetLogin(DatabaseInstance &db, const string &name);

} // namespace duckdb
