#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/main/http/http_util.hpp"

namespace duckdb {

//! Where a request to an address that a customer or client chose goes.
struct QuackapiAddress {
	bool https = false;
	string host;
	int port = 0;
	string path;
};

//! Accepts only what every URL parser reads the same way, because over https another one does the connecting. `what`
//! begins the error: "a webhook address".
bool QuackapiParseAddress(const string &url, const string &what, QuackapiAddress &address, string &error);

//! Looks `host` up and returns one of its addresses. Unless `allow_private`, all of them must be public. A refusal is
//! `permanent`; a failed lookup is not. Connect to `ip`, so that a second lookup cannot lead somewhere else.
bool QuackapiResolveAddress(const string &host, bool allow_private, string &ip, bool &permanent, string &error);

//! Whether an address that a stranger names may be fetched: https, and every address of its host is public. That a name
//! can point elsewhere a moment later does no harm over https, where the server must have a certificate for the name.
bool QuackapiIsPublicHttps(const string &url);

//! Parameters for DuckDB's HTTP client that check the certificate whatever the settings say, follow no redirect and
//! keep no connection.
unique_ptr<HTTPParams> QuackapiVerifiedParameters(DatabaseInstance &db, const string &url);

} // namespace duckdb
