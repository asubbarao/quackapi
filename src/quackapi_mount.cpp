#include "quackapi_mount.hpp"

#include <chrono>

#include "duckdb/common/types/uuid.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "httplib.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_edge.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

//! Headers about one connection, which a server between two others must not pass on (RFC 9110, 7.6.1).
bool IsConnectionHeader(const string &name) {
	const auto lower = StringUtil::Lower(name);
	return lower == "connection" || lower == "keep-alive" || lower == "proxy-connection" ||
	       lower == "proxy-authenticate" || lower == "proxy-authorization" || lower == "te" || lower == "trailer" ||
	       lower == "transfer-encoding" || lower == "upgrade" || lower == "content-length" || lower == "expect";
}

//! Headers that this server writes itself, so that nobody else can.
bool IsOwnHeader(const string &name) {
	const auto lower = StringUtil::Lower(name);
	return lower == "host" || StringUtil::StartsWith(lower, "x-forwarded-") || lower == "forwarded" ||
	       lower == "x-auth-subject" || lower == "x-request-id";
}

//! 'http://host:port/path' as "http://host:port" and "/path" without a slash at the end.
void SplitTarget(const string &target, string &origin, string &path) {
	const auto slash = target.find('/', target.find("://") + 3);
	origin = target.substr(0, slash);
	path = slash == string::npos ? string() : target.substr(slash);
	while (!path.empty() && path.back() == '/') {
		path.pop_back();
	}
}

string WithoutSlash(const string &path) {
	return path == "/" ? string() : path;
}

//! httplib reads multipart bodies apart as they arrive, so the body is written again from its parts.
string MultipartBody(const quackapi_httplib::Request &req, string &content_type) {
	const string boundary = "quackapi-" + UUID::ToString(UUID::GenerateRandomUUID());
	content_type = "multipart/form-data; boundary=" + boundary;
	auto escape = [](const string &text) {
		return quackapi_httplib::detail::escape_multipart_field(text);
	};
	string body;
	for (auto &entry : req.form.fields) {
		body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + escape(entry.second.name) +
		        "\"\r\n\r\n" + entry.second.content + "\r\n";
	}
	for (auto &entry : req.form.files) {
		auto &file = entry.second;
		body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + escape(file.name) +
		        "\"; filename=\"" + escape(file.filename) + "\"\r\n";
		if (!file.content_type.empty()) {
			body +=
			    "Content-Type: " + quackapi_httplib::detail::escape_multipart_field(file.content_type, false) + "\r\n";
		}
		body += "\r\n" + file.content + "\r\n";
	}
	return body + "--" + boundary + "--\r\n";
}

//! A redirect that names the other server, said in this server's paths.
string MapLocation(const QuackapiMount &mount, const string &origin, const string &path, const string &location) {
	auto rest = location;
	if (StringUtil::StartsWith(rest, origin) && (rest.size() == origin.size() || rest[origin.size()] == '/')) {
		rest = rest.substr(origin.size());
	} else if (rest.empty() || rest[0] != '/' || StringUtil::StartsWith(rest, "//")) {
		return location;
	}
	if (!path.empty()) {
		if (!StringUtil::StartsWith(rest, path + "/") && rest != path) {
			return location;
		}
		rest = rest.substr(path.size());
	}
	return WithoutSlash(mount.path) + (rest.empty() ? "/" : rest);
}

class HttpAnswer : public QuackapiForwardedAnswer {
public:
	HttpAnswer(unique_ptr<quackapi_httplib::Client> client_p, quackapi_httplib::ClientImpl::StreamHandle handle_p)
	    : client(std::move(client_p)), handle(std::move(handle_p)) {
	}

	Read Next(string &out) override {
		if (!handle.wait_readable_for(100000)) {
			return Read::WAITING;
		}
		char buffer[16384];
		const auto count = handle.read(buffer, sizeof(buffer));
		if (count > 0) {
			out.append(buffer, static_cast<size_t>(count));
			return Read::DATA;
		}
		return count == 0 && (ends_by_closing || !handle.has_read_error()) ? Read::DONE : Read::FAILED;
	}

	unique_ptr<quackapi_httplib::Client> client;
	quackapi_httplib::ClientImpl::StreamHandle handle;
	//! The answer says neither its length nor that it comes in chunks.
	bool ends_by_closing = false;
};

struct MountStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_mount";

	bool drop = false;
	bool or_replace = false;
	QuackapiMount mount;

	string ToString() const {
		return (drop ? "DROP MOUNT " : "CREATE MOUNT ") + mount.name;
	}
	string Apply(ClientContext &context);
};

string ParseMount(string &rest, QuackapiMount &mount) {
	if (!QuackapiConsumeKeyword(rest, "AT") || !QuackapiConsumeQuoted(rest, mount.path)) {
		return "CREATE MOUNT <name> AT '<path>' TO 'http://<host>[:<port>][/<path>]'";
	}
	if (mount.path[0] != '/' || mount.path.find_first_of(":*?#%") != string::npos ||
	    (mount.path.size() > 1 && mount.path.back() == '/')) {
		return "AT expects a path such as '/legacy', without parameters or a slash at the end";
	}
	if (!QuackapiConsumeKeyword(rest, "TO") || !QuackapiConsumeQuoted(rest, mount.target)) {
		return "Expected TO 'http://<host>[:<port>][/<path>]' after AT";
	}
	const auto host = StringUtil::StartsWith(mount.target, "http://") ? mount.target.substr(7) : string();
	if (host.empty() || host[0] == '/' || host.find_first_of(" ?#@\\\r\n\t") != string::npos) {
		return "TO expects an http:// address without a query, such as 'http://127.0.0.1:8001'. For https, put a proxy "
		       "in between";
	}
	const auto authority = host.substr(0, host.find('/'));
	const auto colon = authority.rfind(':');
	if (colon != string::npos && authority.find(']', colon) == string::npos) {
		const auto port = authority.substr(colon + 1);
		if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != string::npos ||
		    std::stoi(port) < 1 || std::stoi(port) > 65535) {
			return "TO: \"" + port + "\" is not a port. It must be between 1 and 65535";
		}
	}
	QuackapiClausesSeen seen;
	while (!rest.empty()) {
		auto repeated = seen.Repeats(rest);
		if (!repeated.empty()) {
			return repeated;
		}
		if (QuackapiConsumeKeyword(rest, "REQUIRE")) {
			auto error = QuackapiConsumeName(rest, "REQUIRE", mount.require_auth);
			if (!error.empty()) {
				return error;
			}
			mount.auth_optional = QuackapiConsumeKeyword(rest, "OPTIONAL");
		} else if (QuackapiConsumeKeyword(rest, "SCOPE")) {
			auto error = QuackapiConsumeScopes(rest, mount.require_scope);
			if (!error.empty()) {
				return error;
			}
		} else if (QuackapiConsumeKeyword(rest, "CORS")) {
			auto error = QuackapiParseCors(rest, mount.cors);
			if (!error.empty()) {
				return error;
			}
		} else {
			return "Unexpected token in CREATE MOUNT, expected REQUIRE <auth> [OPTIONAL], SCOPE '<scopes>' or "
			       "CORS '<origins>'";
		}
	}
	return "";
}

//! Grammar:
//!   CREATE [OR REPLACE] MOUNT <name> AT '<path>' TO 'http://<host>[:<port>][/<path>]'
//!     [REQUIRE <auth> [OPTIONAL]] [SCOPE '<scopes>'] [CORS '<origins>'|'none'];
//!   DROP MOUNT <name>;
ParserExtensionParseResult MountParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	MountStatement statement;
	if (QuackapiConsumePrefix(rest, "DROP MOUNT")) {
		auto error = QuackapiConsumeLastName(rest, "DROP MOUNT", statement.mount.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		statement.drop = true;
		return QuackapiStatement<MountStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiConsumeCreate(rest, "MOUNT", statement.or_replace)) {
		return ParserExtensionParseResult();
	}
	auto error = QuackapiConsumeName(rest, "CREATE MOUNT", statement.mount.name);
	if (error.empty()) {
		error = ParseMount(rest, statement.mount);
	}
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	return QuackapiStatement<MountStatement>::Parsed(std::move(statement));
}

string MountStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (drop) {
		if (!state.DropMount(mount.name)) {
			throw InvalidInputException("Mount \"%s\" does not exist", mount.name);
		}
		return StringUtil::Format("Dropped mount %s", mount.name);
	}
	state.AddMount(mount, or_replace);
	return StringUtil::Format("Mount %s: %s to %s", mount.name, mount.path, mount.target);
}

} // namespace

bool QuackapiMountCovers(const QuackapiMount &mount, const string &path) {
	const auto prefix = WithoutSlash(mount.path);
	if (!StringUtil::StartsWith(path, prefix) || (path.size() > prefix.size() && path[prefix.size()] != '/')) {
		return false;
	}
	for (auto &segment : StringUtil::Split(StringUtil::Replace(path, "\\", "/"), '/')) {
		if (segment == "..") {
			return false;
		}
	}
	return true;
}

unique_ptr<QuackapiForwardedAnswer> QuackapiForward(const QuackapiMount &mount, const quackapi_httplib::Request &req,
                                                    const QuackapiAuthResult &auth, const string &request_id,
                                                    int64_t timeout_ms, bool &timed_out) {
	string origin, path;
	SplitTarget(mount.target, origin, path);

	quackapi_httplib::Headers headers;
	for (auto &header : req.headers) {
		if (!IsConnectionHeader(header.first) && !IsOwnHeader(header.first)) {
			headers.emplace(header.first, header.second);
		}
	}
	auto forwarded = [&](const char *name, const string &own) {
		const auto said = req.from_trusted_proxy ? req.get_header_value(name) : string();
		headers.emplace(name, said.empty() ? own : said);
	};
	headers.emplace("X-Forwarded-For", req.remote_addr);
	forwarded("X-Forwarded-Proto", "http");
	forwarded("X-Forwarded-Host", req.get_header_value("Host"));
	headers.emplace("X-Forwarded-Prefix", mount.path);
	headers.emplace("X-Request-ID", request_id);
	auto subject = auth.claims.find("sub");
	if (subject != auth.claims.end() && subject->second.find_first_of("\r\n") == string::npos) {
		headers.emplace("X-Auth-Subject", subject->second);
	}

	// The undecoded path, so that %2F stays one. The prefix itself needs no encoding, or AT could not hold it.
	const auto query = req.target.find('?');
	auto below = req.target.substr(0, query);
	const auto prefix = WithoutSlash(mount.path);
	if (StringUtil::StartsWith(below, prefix)) {
		below = below.substr(prefix.size());
	} else {
		// The client encoded a letter of the prefix.
		below = quackapi_httplib::detail::encode_path(req.path.substr(prefix.size()));
	}
	auto target = path + (below.empty() ? "/" : below) + (query == string::npos ? "" : req.target.substr(query));

	string rebuilt;
	auto body = &req.body;
	if (req.is_multipart_form_data()) {
		string content_type;
		rebuilt = MultipartBody(req, content_type);
		body = &rebuilt;
		headers.erase("Content-Type");
		headers.emplace("Content-Type", content_type);
	}

	auto client = make_uniq<quackapi_httplib::Client>(origin);
	client->set_tcp_nodelay(true);
	client->set_path_encode(false);
	client->set_decompress(false);
	client->set_payload_max_length(NumericLimits<size_t>::Maximum());
	client->set_connection_timeout(static_cast<time_t>(MinValue<int64_t>(5, timeout_ms / 1000 + 1)));
	client->set_read_timeout(static_cast<time_t>(timeout_ms / 1000), static_cast<time_t>(timeout_ms % 1000 * 1000));
	client->set_write_timeout(static_cast<time_t>(timeout_ms / 1000), static_cast<time_t>(timeout_ms % 1000 * 1000));
	const auto started = std::chrono::steady_clock::now();
	auto handle = client->open_stream(req.method, target, {}, headers, *body);
	if (!handle.is_valid()) {
		const auto waited = std::chrono::steady_clock::now() - started;
		timed_out = handle.error != quackapi_httplib::Error::Connection &&
		            waited >= std::chrono::milliseconds(MaxValue<int64_t>(1, timeout_ms - 50));
		return nullptr;
	}
	auto answer = make_uniq<HttpAnswer>(std::move(client), std::move(handle));
	auto &response = *answer->handle.response;
	answer->status = response.status;
	const auto length = response.get_header_value("Content-Length");
	if (!length.empty() && length.size() < 19 && length.find_first_not_of("0123456789") == string::npos) {
		answer->length = std::stoull(length);
	}
	answer->ends_by_closing = length.empty() && !response.has_header("Transfer-Encoding");
	for (auto &header : response.headers) {
		if (StringUtil::CIEquals(header.first, "Content-Type")) {
			answer->content_type = header.second;
		} else if (StringUtil::CIEquals(header.first, "Location")) {
			answer->headers.emplace_back(header.first, MapLocation(mount, origin, path, header.second));
		} else if (!IsConnectionHeader(header.first) && !StringUtil::CIEquals(header.first, "X-Request-ID")) {
			answer->headers.emplace_back(header.first, header.second);
		}
	}
	return std::move(answer);
}

ParserExtension MountDdlParserExtension() {
	return QuackapiStatement<MountStatement>::Extension<MountParse>();
}

void RegisterQuackapiMountFunctions(ExtensionLoader &loader) {
	QuackapiRegister(loader, QuackapiListing<QuackapiMount>::Function(
	                             "quackapi_mounts", {},
	                             {{"name", LogicalType::VARCHAR},
	                              {"path", LogicalType::VARCHAR},
	                              {"target", LogicalType::VARCHAR},
	                              {"require_auth", LogicalType::VARCHAR},
	                              {"auth_optional", LogicalType::BOOLEAN},
	                              {"cors", LogicalType::VARCHAR},
	                              {"require_scope", LogicalType::VARCHAR}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             return QuackapiState::Get(*context.db).SnapshotMounts();
	                             },
	                             [](const QuackapiMount &mount) -> vector<Value> {
		                             return {Value(mount.name),
		                                     Value(mount.path),
		                                     Value(mount.target),
		                                     Value(mount.require_auth),
		                                     Value::BOOLEAN(mount.auth_optional),
		                                     Value(mount.cors),
		                                     Value(mount.require_scope)};
	                             }));
}

} // namespace duckdb
