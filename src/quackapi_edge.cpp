#include "quackapi_edge.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"

#include "httplib.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

vector<string> ListEntries(const string &list) {
	vector<string> entries;
	for (auto &part : StringUtil::Split(list, ',')) {
		auto entry = QuackapiTrim(part);
		if (!entry.empty()) {
			entries.push_back(std::move(entry));
		}
	}
	return entries;
}

//! example.com for *.example.com: any name below it, but not itself.
bool MatchesBelow(const string &name, const string &suffix) {
	return name.size() > suffix.size() + 1 && StringUtil::EndsWith(name, suffix) &&
	       name[name.size() - suffix.size() - 1] == '.';
}

//! The Host header without its port, in lower case.
string HostName(const string &header) {
	auto host = StringUtil::Lower(QuackapiTrim(header));
	auto end = StringUtil::StartsWith(host, "[") ? host.find(']') : string::npos;
	auto colon = host.find(':', end == string::npos ? 0 : end);
	return colon == string::npos ? host : host.substr(0, colon);
}

bool HostTrusted(const string &trusted_hosts, const string &host) {
	for (auto &entry : ListEntries(StringUtil::Lower(trusted_hosts))) {
		if (entry == "*" || entry == host ||
		    (StringUtil::StartsWith(entry, "*.") && MatchesBelow(host, entry.substr(2)))) {
			return true;
		}
	}
	return false;
}

//! The client's connection was encrypted. The server itself speaks plain HTTP, so only a trusted proxy can tell.
bool IsHttps(const quackapi_httplib::Request &req) {
	if (!req.from_trusted_proxy) {
		return false;
	}
	auto entries = ListEntries(StringUtil::Lower(req.get_header_value("X-Forwarded-Proto")));
	return !entries.empty() && (entries[0] == "https" || entries[0] == "wss");
}

void Refuse(quackapi_httplib::Response &res, int status, const string &detail) {
	res.status = status;
	res.set_content("{\"detail\":\"" + QuackapiJsonEscape(detail) + "\"}", "application/json");
}

} // namespace

string QuackapiCheckOrigins(const string &origins) {
	auto entries = ListEntries(origins);
	for (auto &entry : entries) {
		if (entry == "*") {
			if (entries.size() > 1) {
				return "'*' already allows every origin, so it cannot be combined with others";
			}
			continue;
		}
		auto scheme = entry.find("://");
		auto host = scheme == string::npos ? string() : entry.substr(scheme + 3);
		auto star = entry.find('*');
		const bool pattern_ok = star == string::npos || (star == scheme + 3 && StringUtil::StartsWith(host, "*.") &&
		                                                 host.size() > 2 && entry.find('*', star + 1) == string::npos);
		if (scheme == string::npos || scheme == 0 || host.empty() || host.find('/') != string::npos || !pattern_ok) {
			return "\"" + entry +
			       "\" is not an origin. Write https://app.example.com, https://*.example.com or '*' alone";
		}
	}
	return string();
}

string QuackapiParseCors(string &rest, string &cors) {
	if (!QuackapiConsumeQuoted(rest, cors) || QuackapiTrim(cors).empty()) {
		return "CORS expects a quoted list of origins, or 'none'";
	}
	auto error = StringUtil::CIEquals(cors, "none") ? string() : QuackapiCheckOrigins(cors);
	return error.empty() ? error : "CORS: " + error;
}

bool QuackapiOriginListed(const string &origins, const string &origin) {
	if (origin.empty() || origin == "null" || origin == "*") {
		return false;
	}
	for (auto &entry : ListEntries(origins)) {
		if (entry == origin) {
			return true;
		}
		auto star = entry.find("://*.");
		if (star == string::npos) {
			continue;
		}
		auto scheme = entry.substr(0, star + 3);
		if (StringUtil::StartsWith(origin, scheme) && origin.find_first_of("/@", scheme.size()) == string::npos &&
		    MatchesBelow(origin.substr(scheme.size()), entry.substr(star + 5))) {
			return true;
		}
	}
	return false;
}

void QuackapiCheckEdgeOptions(const QuackapiEdgeOptions &options, const string &cors_origins) {
	if (options.cors_credentials && QuackapiTrim(cors_origins) == "*") {
		throw InvalidInputException(
		    "cors_credentials needs cors_origins to list the origins: with '*' any site could use a visitor's cookies");
	}
	if (options.cors_max_age_sec < 0) {
		throw InvalidInputException("cors_max_age must not be negative");
	}
	for (auto &entry : ListEntries(options.trusted_hosts)) {
		auto star = entry.find('*');
		if (star != string::npos && entry != "*" &&
		    !(StringUtil::StartsWith(entry, "*.") && entry.size() > 2 && entry.find('*', 1) == string::npos)) {
			throw InvalidInputException("trusted_hosts: write example.com or *.example.com, not \"%s\"", entry);
		}
		if (entry.find('/') != string::npos) {
			throw InvalidInputException("trusted_hosts takes host names without a scheme or path, not \"%s\"", entry);
		}
	}
}

bool QuackapiRefuseAtEdge(const QuackapiEdgeOptions &options, bool health_routes, const quackapi_httplib::Request &req,
                          quackapi_httplib::Response &res) {
	if (options.trusted_hosts.empty() && !options.https_redirect) {
		return false;
	}
	// A load balancer checks these by IP address and over plain HTTP.
	if (health_routes && (req.method == "GET" || req.method == "HEAD") &&
	    (req.path == "/health" || req.path == "/healthz")) {
		return false;
	}
	auto host = req.get_header_value("Host");
	if (!options.trusted_hosts.empty() && !HostTrusted(options.trusted_hosts, HostName(host))) {
		Refuse(res, 400, "Invalid host header");
		return true;
	}
	if (options.https_redirect && !IsHttps(req)) {
		// The port belongs to the plain address.
		auto name = HostName(host);
		if (name.empty() || name.find_first_of("/\\@?# \t\r\n") != string::npos) {
			Refuse(res, 400, "Invalid host header");
			return true;
		}
		const bool websocket = StringUtil::CIEquals(req.get_header_value("Upgrade"), "websocket");
		auto target = req.target.empty() ? req.path : req.target;
		if (!StringUtil::StartsWith(target, "/")) {
			target = "/";
		}
		res.status = 307;
		res.set_header("Location", (websocket ? "wss://" : "https://") + name + target);
		return true;
	}
	return false;
}

void QuackapiAddVary(quackapi_httplib::Response &res, const string &header) {
	auto vary = res.headers.find("Vary");
	if (vary == res.headers.end()) {
		res.set_header("Vary", header);
		return;
	}
	for (auto &name : StringUtil::Split(vary->second, ',')) {
		if (StringUtil::CIEquals(QuackapiTrim(name), header)) {
			return;
		}
	}
	vary->second += ", " + header;
}

void QuackapiApplyCors(const QuackapiEdgeOptions &options, const string &origins, const quackapi_httplib::Request &req,
                       quackapi_httplib::Response &res) {
	if (origins.empty() || StringUtil::CIEquals(origins, "none")) {
		return;
	}
	const bool anyone = QuackapiTrim(origins) == "*";
	if (!anyone) {
		// Said on every answer, so that a cache does not hand one origin's answer to another.
		QuackapiAddVary(res, "Origin");
	}
	auto origin = req.get_header_value("Origin");
	if (!anyone && !QuackapiOriginListed(origins, origin)) {
		return;
	}
	// The literal '*', never the request's own origin: a reflected origin (or "null") is as good as listed by name.
	res.set_header("Access-Control-Allow-Origin", anyone ? "*" : origin);
	if (options.cors_credentials && !anyone) {
		res.set_header("Access-Control-Allow-Credentials", "true");
	}
	if (!options.cors_expose_headers.empty()) {
		res.set_header("Access-Control-Expose-Headers", options.cors_expose_headers);
	}
	res.set_header("Access-Control-Allow-Methods", options.cors_methods.empty()
	                                                   ? "GET, HEAD, POST, PUT, DELETE, PATCH, OPTIONS"
	                                                   : options.cors_methods);
	auto headers = options.cors_headers;
	if (headers.empty()) {
		headers = req.get_header_value("Access-Control-Request-Headers");
	}
	res.set_header("Access-Control-Allow-Headers",
	               headers.empty() ? "Authorization, Content-Type, X-API-Key" : headers);
	res.set_header("Access-Control-Max-Age", std::to_string(options.cors_max_age_sec));
}

void QuackapiApplySecurityHeaders(const QuackapiEdgeOptions &options, const quackapi_httplib::Request &req,
                                  quackapi_httplib::Response &res) {
	if (!options.security_headers) {
		return;
	}
	auto add = [&](const char *name, const char *value) {
		if (!res.has_header(name)) {
			res.set_header(name, value);
		}
	};
	add("X-Content-Type-Options", "nosniff");
	add("X-Frame-Options", "DENY");
	add("Content-Security-Policy", "frame-ancestors 'none'; base-uri 'self'; object-src 'none'");
	add("Referrer-Policy", "strict-origin-when-cross-origin");
	add("Cross-Origin-Opener-Policy", "same-origin");
	if (IsHttps(req)) {
		add("Strict-Transport-Security", "max-age=31536000");
	}
}

} // namespace duckdb
