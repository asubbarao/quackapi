#pragma once

#include "quackapi_state.hpp"

#include <functional>

namespace quackapi_httplib {
struct Request;
struct Response;
} // namespace quackapi_httplib

namespace duckdb_yyjson {
struct yyjson_val;
}

namespace duckdb {

class DatabaseInstance;

//===--------------------------------------------------------------------===//
// Calling a route by name with named arguments, for the protocols that offer routes under another shape: MCP tools and
// GraphQL fields. A call is the HTTP request the route already answers, handed to the ordinary request path, so that
// auth, rate limits, middleware, policies and validation are not repeated anywhere.
//===--------------------------------------------------------------------===//

enum class QuackapiArgumentPlace : uint8_t { PATH, QUERY_STRING, BODY_FIELD, WHOLE_BODY };

struct QuackapiRouteArgument {
	string name;      // what the caller names it: the handler's $name
	string wire_name; // what the request calls it
	QuackapiArgumentPlace place;
	bool required;
	string schema; // JSON Schema

	//! Takes a list, as opposed to any JSON value, which can be one.
	bool IsList() const;
};

struct QuackapiRouteCall {
	QuackapiRoute route;
	vector<QuackapiRouteArgument> arguments;
	//! JSON Schema of the answer.
	string answer_schema;

	//! For messages: "id, limit", or "none".
	string ArgumentNames() const;

	const QuackapiRouteArgument *Find(const string &name) const;
};

//! The arguments and the answer come from the route's own OpenAPI operation, so no protocol describes a route
//! differently. Header and cookie parameters are left out: they are the client's to send.
QuackapiRouteCall QuackapiDescribeRoute(DatabaseInstance &db, const QuackapiRoute &route);

//! Why a route cannot be called this way ("" when it can). `answer` names what would carry its answer: "a tool result".
string QuackapiRouteCallError(const QuackapiRoute &route, const string &answer);

//! quackapi_run_route().
void RegisterQuackapiRunRoute(ExtensionLoader &loader);

struct QuackapiRouteCaller {
	DatabaseInstance &db;
	//! Would this method and decoded path be answered by exactly this route?
	std::function<bool(const string &method, const string &path, const string &route_name)> reaches_route;
	//! The ordinary request path: auth, rate limit, middleware, policies, validation, handler, access log.
	std::function<void(const quackapi_httplib::Request &, quackapi_httplib::Response &)> handle_request;

	//! Run the route for the caller of `req`, whose credentials and address carry over. `arguments` is a JSON object
	//! read with YYJSON_READ_NUMBER_AS_RAW. False with a message when the arguments do not make a request to it.
	bool Call(const QuackapiRouteCall &route, duckdb_yyjson::yyjson_val *arguments,
	          const quackapi_httplib::Request &req, quackapi_httplib::Response &answer, string &error) const;
};

} // namespace duckdb
