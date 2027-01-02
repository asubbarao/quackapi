#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

#include "quackapi_route_call.hpp"
#include "quackapi_state.hpp"

namespace duckdb {

class DatabaseInstance;

//! The Model Context Protocol endpoint, present while at least one route has an MCP TOOL clause.
constexpr const char *QUACKAPI_MCP_PATH = "/mcp";
//! Where an assistant reads which identity provider signs its user in (RFC 9728), with or without the /mcp suffix.
constexpr const char *QUACKAPI_MCP_METADATA_PATH = "/.well-known/oauth-protected-resource";

//! Why a route cannot be a tool ("" when it can).
string QuackapiMcpToolError(const QuackapiRoute &route);

//! True when some route is a tool and no route or stream of the user's own is registered at /mcp.
bool QuackapiMcpEnabled(QuackapiState &state);

struct QuackapiMcpServer {
	DatabaseInstance &db;
	//! quackapi_serve's cors_origins. Only origins listed by name may call from a browser.
	const string &cors_origins;
	int64_t max_request_bytes;
	//! This server's own address, for a request whose Host header is missing or malformed.
	string listen_address;
	QuackapiRouteCaller routes;

	//! Answer one request to /mcp. Returns true when it ran a route, which then logged the request itself.
	bool Handle(const quackapi_httplib::Request &req, quackapi_httplib::Response &res);
	//! Answer one JSON-RPC message. Returns what Handle does.
	bool HandleMessage(const quackapi_httplib::Request &req, duckdb_yyjson::yyjson_val *root,
	                   quackapi_httplib::Response &res);
	//! Answer a GET of the sign-in metadata. False when no tool needs an identity provider's token.
	bool HandleMetadata(const quackapi_httplib::Request &req, quackapi_httplib::Response &res);
};

} // namespace duckdb
