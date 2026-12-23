#pragma once

#include "duckdb/common/string.hpp"

namespace quackapi_httplib {
struct Request;
struct Response;
} // namespace quackapi_httplib

namespace duckdb {

class DatabaseInstance;

//===--------------------------------------------------------------------===//
// The admin page: what the servers are doing, and a button to cancel a request.
// It exists only on a server whose admin_auth and admin_claim say who the administrators are.
//===--------------------------------------------------------------------===//

struct QuackapiAdminOptions {
	//! CREATE AUTH scheme that lets an administrator in. Empty = no admin page.
	string auth;
	//! "claim=value" that makes a signed-in caller an administrator. Required with `auth`.
	string claim;
};

//! Throws unless the page would let in only administrators.
void CheckQuackapiAdminOptions(DatabaseInstance &db, const QuackapiAdminOptions &options);

//! True for the page and the two addresses it calls.
bool IsQuackapiAdminPath(const string &path);

//! Answer a request for one of those paths.
void AnswerQuackapiAdmin(DatabaseInstance &db, const QuackapiAdminOptions &options,
                         const quackapi_httplib::Request &req, quackapi_httplib::Response &res);

//! The page's parts. It loads nothing else, and its Content-Security-Policy names their hashes.
extern const char *const QUACKAPI_ADMIN_BODY;
extern const char *const QUACKAPI_ADMIN_STYLE;
extern const char *const QUACKAPI_ADMIN_SCRIPT;

} // namespace duckdb
