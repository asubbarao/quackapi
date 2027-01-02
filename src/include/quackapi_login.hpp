#pragma once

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

//! What is known of the provider now.
shared_ptr<QuackapiLogin> QuackapiMakeLogin(const QuackapiLoginOptions &options);

ParserExtension LoginDdlParserExtension();

//! quackapi_logins(), and the two functions that the routes of a login call.
void RegisterQuackapiLogin(ExtensionLoader &loader);

//! Asks the login's ALLOW query about a user who has signed in before, and brings their claims up to date. False when
//! the user may not enter; throws when that cannot be told.
bool QuackapiLoginAllows(DatabaseInstance &db, const QuackapiLoginOptions &login,
                         unordered_map<string, string> &claims);

} // namespace duckdb
