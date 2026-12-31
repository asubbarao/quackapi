#pragma once

#include <set>

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_state.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// CREATE LOGIN: sign a browser in with an identity provider (OpenID Connect,
// authorization code flow with PKCE) and start a session of our own.
//===--------------------------------------------------------------------===//

//! One login, as CREATE LOGIN describes it.
struct QuackapiLoginOptions {
	string name;
	string path;
	string issuer;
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
	//! ID token claims copied into the session, comma-separated.
	string claims = "email, email_verified, name";
	string return_to = "/";
	QuackapiAuthKind algorithm = QuackapiAuthKind::JWT_RS256;
	int64_t expires_seconds = 3600;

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

//! For quackapi_saved.cpp. The two routes of a login are saved with the other routes, so these leave them alone.
vector<QuackapiLoginOptions> QuackapiSnapshotLogins(DatabaseInstance &db);
void QuackapiRestoreLogin(DatabaseInstance &db, const QuackapiLoginOptions &options);
//! Another registry with the same logins, for QuackapiStaging.
shared_ptr<ObjectCacheEntry> QuackapiCopyLogins(DatabaseInstance &db);
//! Puts the logins of such a copy in the place of the real ones. The names are those of logins that did not change.
void QuackapiPutLogins(DatabaseInstance &db, ObjectCacheEntry &copy, const std::set<string> &unchanged);
bool QuackapiForgetLogin(DatabaseInstance &db, const string &name);

} // namespace duckdb
