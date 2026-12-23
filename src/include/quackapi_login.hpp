#pragma once

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// CREATE LOGIN: sign a browser in with an identity provider (OpenID Connect,
// authorization code flow with PKCE) and start a session of our own.
//===--------------------------------------------------------------------===//

class LoginDdlParserExtension : public ParserExtension {
public:
	LoginDdlParserExtension();
};

//! quackapi_logins(), and the two functions that the routes of a login call.
void RegisterQuackapiLogin(ExtensionLoader &loader);

} // namespace duckdb
