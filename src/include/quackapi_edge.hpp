#pragma once

#include <cstdint>

#include "duckdb/common/string.hpp"

namespace quackapi_httplib {
struct Request;
struct Response;
} // namespace quackapi_httplib

namespace duckdb {

//===--------------------------------------------------------------------===//
// What a server lets in before it looks at routes, and what it adds to every answer
//===--------------------------------------------------------------------===//

struct QuackapiEdgeOptions {
	//! cors_methods, cors_headers: what a preflight allows. Empty: every method, and whatever headers it asks for.
	string cors_methods;
	string cors_headers;
	//! Answer headers that a page's script may read besides the basic ones.
	string cors_expose_headers;
	//! Let pages of the listed origins send cookies. Never for '*'.
	bool cors_credentials = false;
	int64_t cors_max_age_sec = 600;
	//! Names this server answers to: 'api.example.com, *.example.com'. Empty: any.
	string trusted_hosts;
	//! Send plain HTTP requests to the same address with https. A proxy in trusted_proxies says which are which.
	bool https_redirect = false;
	bool security_headers = false;
	//! Keep DuckDB's message out of the answer to a request that failed inside the server.
	bool hide_errors = false;
	//! Read a body as JSON only when its Content-Type says so.
	bool strict_content_type = true;
};

//! What a CORS list may hold: '*', or origins such as https://app.example.com and https://*.example.com. Returns an
//! error message, or an empty string.
string QuackapiCheckOrigins(const string &origins);
//! `origin` is in the list, by name or by a pattern with '*.'. A '*' alone lists nobody.
bool QuackapiOriginListed(const string &origins, const string &origin);
//! Throws when the options contradict each other.
void QuackapiCheckEdgeOptions(const QuackapiEdgeOptions &options, const string &cors_origins);

//! Refuses an unknown host or redirects to https. True when `res` holds the answer.
bool QuackapiRefuseAtEdge(const QuackapiEdgeOptions &options, bool health_routes, const quackapi_httplib::Request &req,
                          quackapi_httplib::Response &res);
//! Reads the quoted list after CORS: origins, or 'none'. Returns an error, or an empty string.
string QuackapiParseCors(string &rest, string &cors);
//! Tells caches that the answer depends on this request header, in one Vary header for all of them.
void QuackapiAddVary(quackapi_httplib::Response &res, const string &header);
//! `origins` is the list that holds for this request; the answer allows the page's origin if it is in there.
void QuackapiApplyCors(const QuackapiEdgeOptions &options, const string &origins, const quackapi_httplib::Request &req,
                       quackapi_httplib::Response &res);
//! Adds the headers that security_headers stands for, except those the answer already has.
void QuackapiApplySecurityHeaders(const QuackapiEdgeOptions &options, const quackapi_httplib::Request &req,
                                  quackapi_httplib::Response &res);

} // namespace duckdb
