#include "quackapi_mount.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <iterator>
#include <thread>

#include "duckdb/common/types/uuid.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "httplib.hpp"
#include "quackapi_auth.hpp"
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

//! Headers that this server writes itself, so that nobody else can. Many servers, all of WSGI and CGI among them, read
//! X_Auth_Subject and X-Auth-Subject as the same header.
bool IsOwnHeader(const string &name) {
	const auto lower = StringUtil::Replace(StringUtil::Lower(name), "_", "-");
	return lower == "host" || StringUtil::StartsWith(lower, "x-forwarded-") || lower == "forwarded" ||
	       lower == "x-auth-subject" || lower == "x-request-id";
}

//! Whether the other server may take both names for one.
bool SameHeader(const string &left, const string &right) {
	return StringUtil::CIEquals(StringUtil::Replace(left, "_", "-"), StringUtil::Replace(right, "_", "-"));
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

//! Whether a segment of `location` ends at `position`.
bool EndsPath(const string &location, idx_t position) {
	return position == location.size() || string("/?#").find(location[position]) != string::npos;
}

//! `text` split at `separator`, without the parts that `drop` names.
string WithoutParts(const string &text, char separator, const std::function<bool(const string &part)> &drop) {
	string result;
	for (auto &part : StringUtil::Split(text, separator)) {
		if (!drop(part)) {
			result += (result.empty() ? "" : string(1, separator)) + part;
		}
	}
	return result;
}

//! Whether `part` is a value of `name`: "name=value".
bool IsValueOf(const string &part, const string &name) {
	return !name.empty() && StringUtil::CIEquals(QuackapiTrim(part.substr(0, part.find('='))), name);
}

//! Takes out what `auth` was given to check, so that the other server cannot use it here. An Authorization header that
//! `auth` did not read is the other server's own.
void DropCredential(const QuackapiAuth &auth, const quackapi_httplib::Request &req, quackapi_httplib::Headers &headers,
                    string &query) {
	if (auth.kind == QuackapiAuthKind::HMAC) {
		return; // a signature of this one request, not a secret
	}
	case_insensitive_map_t<string> sent;
	for (auto &header : req.headers) {
		sent.emplace(header.first, header.second);
	}
	const auto credential =
	    ExtractAuthString(auth, sent, [&](const string &name) { return string(req.get_param_value(name)); });
	const auto authorization = QuackapiTrim(req.get_header_value("Authorization"));
	if (!credential.empty() &&
	    (auth.kind == QuackapiAuthKind::BASIC || authorization.substr(authorization.rfind(' ') + 1) == credential)) {
		headers.erase("Authorization");
	}
	if (auth.kind == QuackapiAuthKind::API_KEY) {
		headers.erase(auth.header);
	}
	if (!auth.query_param.empty()) {
		query = WithoutParts(query, '&', [&](const string &part) {
			return IsValueOf(quackapi_httplib::decode_query_component(part, true), auth.query_param);
		});
	}
	if (!auth.cookie.empty() && headers.count("Cookie")) {
		const auto cookies = WithoutParts(req.get_header_value("Cookie"), ';',
		                                  [&](const string &part) { return IsValueOf(part, auth.cookie); });
		headers.erase("Cookie");
		if (!cookies.empty()) {
			headers.emplace("Cookie", QuackapiTrim(cookies));
		}
	}
}

//! Adds "<name>: <value>" to the headers for the other server. Returns an error message, or an empty string.
string AddHeader(const string &line, string &headers) {
	const auto colon = line.find(':');
	const auto name = line.substr(0, colon);
	const auto value = colon == string::npos ? string() : QuackapiTrim(line.substr(colon + 1));
	if (value.empty() || !quackapi_httplib::detail::fields::is_field_name(name) ||
	    !quackapi_httplib::detail::fields::is_field_value(value)) {
		return "header expects '<name>: <value>'";
	}
	if (IsConnectionHeader(name) || IsOwnHeader(name)) {
		return "The server sets the header " + name + " itself";
	}
	headers += (headers.empty() ? "" : "\n") + name + ": " + value;
	return string();
}

//! A redirect that names the other server, said in this server's paths.
string MapLocation(const QuackapiMount &mount, const string &origin, const string &path, const string &location) {
	auto rest = location;
	if (StringUtil::StartsWith(rest, origin) && EndsPath(rest, origin.size())) {
		rest = rest.substr(origin.size());
		rest = rest.empty() || rest[0] == '/' ? rest : "/" + rest;
	} else if (rest.empty() || rest[0] != '/' || StringUtil::StartsWith(rest, "//")) {
		return location;
	}
	if (!path.empty()) {
		if (!StringUtil::StartsWith(rest, path) || !EndsPath(rest, path.size())) {
			return location;
		}
		rest = rest.substr(path.size());
	}
	auto mapped = WithoutSlash(mount.path) + rest;
	return mapped.empty() || mapped[0] != '/' ? "/" + mapped : mapped;
}

//! Between two targets of one mount.
constexpr const char *TARGET_SEPARATOR = ", ";
//! How long a target that takes no connection is left out at first, and at most.
constexpr std::chrono::seconds FIRST_PAUSE {1};
constexpr std::chrono::seconds LONGEST_PAUSE {30};
//! A target that took this many requests in a row and answered none is left out too. One alone may be the request's
//! fault.
constexpr idx_t UNANSWERED_LIMIT = 3;
//! Between two questions for the health path, and how long the answer may take.
constexpr std::chrono::seconds HEALTH_INTERVAL {2};
constexpr time_t HEALTH_TIMEOUT_SEC = 2;
//! A target that swallows connections must not use up the time that the next one needs.
constexpr int64_t CONNECT_MS_WITH_OTHERS = 2000;

//! Sending these again does no harm: the client asks to read. A PUT or DELETE could undo what happened in between.
bool MayRepeat(const string &method) {
	return method == "GET" || method == "HEAD" || method == "OPTIONS";
}

//! One direction of a session after a 101. It reads only when what it read before has left.
struct RelayedBytes {
	string pending;
	bool ended = false;

	bool WantsRead() const {
		return pending.empty() && !ended;
	}
	void ReadFrom(quackapi_httplib::Stream &stream) {
		pending.resize(16384);
		const auto count = stream.read(&pending[0], pending.size());
		pending.resize(count > 0 ? static_cast<size_t>(count) : 0);
		ended = count <= 0;
	}
	//! False when the other side takes no more.
	bool WriteTo(quackapi_httplib::Stream &stream, idx_t &sent) {
		const auto count = stream.write(pending.data(), pending.size());
		if (count <= 0) {
			return false;
		}
		pending.erase(0, static_cast<size_t>(count));
		sent += static_cast<idx_t>(count);
		return true;
	}
};

class HttpAnswer : public QuackapiForwardedAnswer {
public:
	HttpAnswer(unique_ptr<quackapi_httplib::Client> client_p, quackapi_httplib::ClientImpl::StreamHandle handle_p,
	           unique_ptr<QuackapiMountTargets::Attempt> attempt_p)
	    : client(std::move(client_p)), handle(std::move(handle_p)), attempt(std::move(attempt_p)) {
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
		if (count == 0 && (ends_by_closing || !handle.has_read_error())) {
			return Read::DONE;
		}
		attempt->Failed(QuackapiMountTargets::Failure::UNANSWERED, "broke off its answer");
		return Read::FAILED;
	}

	idx_t Relay(quackapi_httplib::Stream &client, int64_t stall_seconds,
	            const std::function<bool()> &serving) override {
		auto &target = handle.stream();
		RelayedBytes to_client, to_target;
		idx_t sent_to_client = 0, sent_to_target = 0;
		auto progress = std::chrono::steady_clock::now();
		while (serving()) {
			const auto now = std::chrono::steady_clock::now();
			if (to_client.pending.empty() && to_target.pending.empty()) {
				if (to_client.ended || to_target.ended) {
					break;
				}
				progress = now;
			} else if (now - progress >= std::chrono::seconds(stall_seconds)) {
				break;
			}
			// What came with the headers is in the stream already, and no poll would tell.
			const bool client_buffered = to_target.WantsRead() && client.is_readable();
			const bool target_buffered = to_client.WantsRead() && target.is_readable();
			struct pollfd sockets[2];
			auto watch = [](struct pollfd &entry, socket_t socket, bool read, bool write) {
				entry.events = static_cast<short>((read ? POLLIN : 0) | (write ? POLLOUT : 0));
				entry.revents = 0;
				// One that is not asked about would still report that it was closed, on every turn.
				entry.fd = entry.events ? socket : INVALID_SOCKET;
			};
			watch(sockets[0], client.socket(), to_target.WantsRead(), !to_client.pending.empty());
			watch(sockets[1], target.socket(), to_client.WantsRead(), !to_target.pending.empty());
			const auto ready =
			    quackapi_httplib::detail::poll_wrapper(sockets, 2, client_buffered || target_buffered ? 0 : 100);
			if (ready < 0 && !client_buffered && !target_buffered) {
				continue; // a signal; `serving` ends the loop otherwise
			}
			auto can = [](const struct pollfd &entry, short event) {
				return (entry.events & event) && (entry.revents & (event | POLLHUP | POLLERR | POLLNVAL));
			};
			const bool client_writes = can(sockets[0], POLLOUT), target_writes = can(sockets[1], POLLOUT);
			if (client_buffered || can(sockets[0], POLLIN)) {
				to_target.ReadFrom(client);
			}
			if (target_buffered || can(sockets[1], POLLIN)) {
				to_client.ReadFrom(target);
			}
			if ((client_writes && !to_client.WriteTo(client, sent_to_client)) ||
			    (target_writes && !to_target.WriteTo(target, sent_to_target))) {
				break;
			}
			if (client_writes || target_writes) {
				progress = std::chrono::steady_clock::now();
			}
		}
		return sent_to_client;
	}

	unique_ptr<quackapi_httplib::Client> client;
	quackapi_httplib::ClientImpl::StreamHandle handle;
	unique_ptr<QuackapiMountTargets::Attempt> attempt;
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

//! Returns an error message, or an empty string.
string CheckTarget(const string &target) {
	const auto host = StringUtil::StartsWith(target, "http://") ? target.substr(7) : string();
	if (host.empty() || host[0] == '/' || host.find_first_of(" ?#@\\\r\n\t") != string::npos) {
		return "TO expects an http:// address without a query, such as 'http://127.0.0.1:8001'. For https, put a proxy "
		       "in between";
	}
	const auto authority = host.substr(0, host.find('/'));
	const auto colon = authority.rfind(':');
	if (colon != string::npos && authority.find(']', colon) == string::npos) {
		const auto port = authority.substr(colon + 1);
		int32_t number = 0;
		if (!QuackapiParseWholeNumber(port, number) || number < 1 || number > 65535) {
			return "TO: \"" + port + "\" is not a port. It must be between 1 and 65535";
		}
	}
	return string();
}

bool ConsumeComma(string &rest) {
	if (!StringUtil::StartsWith(rest, ",")) {
		return false;
	}
	rest = QuackapiTrim(rest.substr(1));
	return true;
}

string ParseMount(string &rest, QuackapiMount &mount) {
	if (!QuackapiConsumeKeyword(rest, "AT") || !QuackapiConsumeQuoted(rest, mount.path)) {
		return "CREATE MOUNT <name> AT '<path>' TO 'http://<host>[:<port>][/<path>]' [, ...]";
	}
	if (mount.path[0] != '/' || mount.path.find_first_of(":*?#%") != string::npos ||
	    (mount.path.size() > 1 && mount.path.back() == '/')) {
		return "AT expects a path such as '/legacy', without parameters or a slash at the end";
	}
	if (!QuackapiConsumeKeyword(rest, "TO")) {
		return "Expected TO 'http://<host>[:<port>][/<path>]' after AT";
	}
	case_insensitive_set_t targets;
	do {
		string target;
		if (!QuackapiConsumeQuoted(rest, target)) {
			return targets.empty() ? "Expected TO 'http://<host>[:<port>][/<path>]' after AT"
			                       : "TO expects another address in quotes after the comma";
		}
		auto error = CheckTarget(target);
		if (!error.empty()) {
			return error;
		}
		if (!targets.insert(target).second) {
			return "TO names " + target + " twice";
		}
		mount.target += (mount.target.empty() ? "" : TARGET_SEPARATOR) + target;
	} while (ConsumeComma(rest));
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
		} else if (QuackapiConsumeKeyword(rest, "WITH")) {
			auto error = QuackapiConsumeOptions(
			    rest,
			    [&](const string &key, const string &value) -> string {
				    if (key == "header") {
					    return AddHeader(value, mount.headers);
				    }
				    if (key == "forward_credential") {
					    return QuackapiParseFlag(key, value, mount.forward_credential);
				    }
				    if (key == "health") {
					    if (value.empty() || value[0] != '/' || value.find_first_of(" #\r\n\t") != string::npos) {
						    return "health expects a path such as '/health'";
					    }
					    mount.health = value;
					    return string();
				    }
				    return "Unknown MOUNT option \"" + key + "\", expected header, forward_credential or health";
			    },
			    "header");
			if (!error.empty()) {
				return error;
			}
		} else {
			return "Unexpected token in CREATE MOUNT, expected REQUIRE <auth> [OPTIONAL], SCOPE '<scopes>', "
			       "CORS '<origins>' or WITH (header = '<name>: <value>', forward_credential = true, health = "
			       "'<path>')";
		}
	}
	return "";
}

//! Grammar:
//!   CREATE [OR REPLACE] MOUNT <name> AT '<path>' TO 'http://<host>[:<port>][/<path>]' [, ...]
//!     [REQUIRE <auth> [OPTIONAL]] [SCOPE '<scopes>'] [CORS '<origins>'|'none']
//!     [WITH (header = '<name>: <value>' [, ...], forward_credential = true, health = '<path>')];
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
	return StringUtil::StartsWith(path, prefix) && (path.size() == prefix.size() || path[prefix.size()] == '/') &&
	       !QuackapiHasDotSegment(path);
}

QuackapiMountTargets::Attempt::Attempt(shared_ptr<QuackapiMountTargets> targets_p, idx_t index_p, bool probe_p)
    : index(index_p), targets(std::move(targets_p)), probe(probe_p) {
}

QuackapiMountTargets::Attempt::~Attempt() {
	std::lock_guard<std::mutex> guard(targets->mutex);
	targets->targets[index].state.open_requests--;
}

const string &QuackapiMountTargets::Attempt::Origin() const {
	return targets->targets[index].origin;
}

const string &QuackapiMountTargets::Attempt::Path() const {
	return targets->targets[index].path;
}

void QuackapiMountTargets::Attempt::Answered() {
	std::lock_guard<std::mutex> guard(targets->mutex);
	auto &target = targets->targets[index];
	target.unanswered_in_a_row = 0;
	// A server that stops may still answer what it took before it stopped listening.
	if (started >= target.out_since) {
		target.pause = std::chrono::seconds(0);
	}
}

void QuackapiMountTargets::Attempt::Failed(Failure failure, const string &error) {
	std::lock_guard<std::mutex> guard(targets->mutex);
	auto &target = targets->targets[index];
	target.state.failures++;
	NoteError(target, error);
	if (failure == Failure::UNANSWERED && ++target.unanswered_in_a_row < UNANSWERED_LIMIT && !probe) {
		return;
	}
	const auto now = Clock::now();
	if (target.pause.count() == 0) {
		target.pause = FIRST_PAUSE;
		target.out_since = now;
	} else if (probe) {
		target.pause = MinValue(target.pause * 2, LONGEST_PAUSE);
	} else {
		return; // one of many that failed at the same time
	}
	target.next_try = now + target.pause;
}

QuackapiMountTargets::QuackapiMountTargets(const string &addresses) {
	for (auto &address : StringUtil::Split(addresses, TARGET_SEPARATOR)) {
		Target target;
		target.address = address;
		SplitTarget(address, target.origin, target.path);
		targets.push_back(std::move(target));
	}
}

void QuackapiMountTargets::NoteError(Target &target, const string &error) {
	target.state.last_error = error;
	target.state.last_error_at = timestamp_tz_t(Timestamp::GetCurrentTimestamp().value);
}

unique_ptr<QuackapiMountTargets::Attempt> QuackapiMountTargets::Choose(const shared_ptr<QuackapiMountTargets> &shared,
                                                                       const vector<idx_t> &tried) {
	auto &targets = shared->targets;
	std::lock_guard<std::mutex> guard(shared->mutex);
	const auto now = Clock::now();
	optional_idx best;
	auto left_out = [&](const Target &target) {
		return target.unhealthy || (target.pause.count() > 0 && target.next_try > now);
	};
	auto better = [&](const Target &left, const Target &right) {
		if (left_out(left) != left_out(right)) {
			return left_out(right);
		}
		return left_out(left) ? left.next_try < right.next_try : left.state.open_requests < right.state.open_requests;
	};
	for (idx_t i = 0; i < targets.size(); i++) {
		const auto index = (shared->turn + i) % targets.size();
		if (std::find(tried.begin(), tried.end(), index) == tried.end() &&
		    (!best.IsValid() || better(targets[index], targets[best.GetIndex()]))) {
			best = index;
		}
	}
	if (!best.IsValid()) {
		return nullptr;
	}
	const auto index = best.GetIndex();
	shared->turn = index + 1;
	auto &target = targets[index];
	const bool probe = target.pause.count() > 0 && target.next_try <= now;
	if (probe) {
		// The others wait for what this request finds out.
		target.next_try = now + target.pause;
	}
	auto attempt = make_uniq<Attempt>(shared, index, probe);
	target.state.open_requests++;
	target.state.requests++;
	return attempt;
}

//! What is wrong with the server at `origin`, or an empty string.
static string AskForHealth(const string &origin, const string &path, const std::function<bool()> &stopped) {
	quackapi_httplib::Client client(origin);
	client.set_path_encode(false);
	client.set_connection_timeout(HEALTH_TIMEOUT_SEC);
	client.set_read_timeout(HEALTH_TIMEOUT_SEC);
	client.set_write_timeout(HEALTH_TIMEOUT_SEC);
	auto answer = client.open_stream("GET", path, {}, {{"User-Agent", "quackapi"}, {"Connection", "close"}}, {}, {},
	                                 [&]() { return !stopped(); });
	if (!answer.is_valid()) {
		return "did not answer its health path";
	}
	const auto status = answer.response->status;
	return status >= 200 && status < 300 ? string() : StringUtil::Format("answered its health path with %d", status);
}

void QuackapiMountTargets::CheckHealth(const string &path, const std::function<bool()> &stopped) {
	for (auto &target : targets) {
		const auto started = Clock::now();
		{
			std::lock_guard<std::mutex> guard(mutex);
			// Another server of this process may ask as well.
			if (started - target.asked_at < HEALTH_INTERVAL / 2) {
				continue;
			}
			target.asked_at = started;
		}
		const auto error = AskForHealth(target.origin, path, stopped);
		if (stopped()) {
			return;
		}
		std::lock_guard<std::mutex> guard(mutex);
		target.unhealthy = !error.empty();
		if (target.unhealthy) {
			NoteError(target, error);
		} else if (started >= target.out_since) {
			target.pause = std::chrono::seconds(0);
			target.unanswered_in_a_row = 0;
		}
	}
}

void QuackapiMountTargets::List(const string &mount, vector<QuackapiMountTargetState> &result) {
	std::lock_guard<std::mutex> guard(mutex);
	for (auto &target : targets) {
		result.push_back(target.state);
		result.back().mount = mount;
		result.back().address = target.address;
		result.back().up = !target.unhealthy && target.pause.count() == 0;
	}
}

vector<QuackapiMountTargetState> QuackapiListMountTargets(DatabaseInstance &db) {
	vector<QuackapiMountTargetState> result;
	for (auto &mount : QuackapiState::Get(db).SnapshotMounts()) {
		mount.targets->List(mount.name, result);
	}
	return result;
}

QuackapiMountHealth::QuackapiMountHealth(weak_ptr<DatabaseInstance> db) {
	// Not joined: a connection that nobody answers can take seconds. The thread uses nothing of this object.
	std::thread([shared = shared, db = std::move(db)]() { Run(shared, db); }).detach();
}

QuackapiMountHealth::~QuackapiMountHealth() {
	{
		std::lock_guard<std::mutex> guard(shared->mutex);
		shared->stopping = true;
	}
	shared->changed.notify_all();
}

void QuackapiMountHealth::Run(const std::shared_ptr<Shared> &shared, const weak_ptr<DatabaseInstance> &db) {
	auto stopped = [&]() {
		return shared->stopping.load();
	};
	while (!stopped()) {
		try {
			vector<QuackapiMount> mounts;
			{
				auto open = db.lock();
				if (!open) {
					return;
				}
				mounts = QuackapiState::Get(*open).SnapshotMounts();
			}
			for (auto &mount : mounts) {
				if (!mount.health.empty()) {
					mount.targets->CheckHealth(mount.health, stopped);
				}
			}
		} catch (std::exception &ex) {
			fprintf(stderr, "quackapi: health of the servers behind mounts: %s\n", ErrorData(ex).Message().c_str());
		}
		std::unique_lock<std::mutex> guard(shared->mutex);
		shared->changed.wait_for(guard, HEALTH_INTERVAL, stopped);
	}
}

struct QuackapiForwarder::Outgoing {
	string method;
	quackapi_httplib::Headers headers;
	//! The undecoded path below the mount's, with the query.
	string below;
	//! Of the client, or `rebuilt`.
	const string *body = nullptr;
	string rebuilt;
};

QuackapiForwarder::QuackapiForwarder(const QuackapiMount &mount_p, const quackapi_httplib::Request &req,
                                     const QuackapiAuthResult &auth, optional_ptr<const QuackapiAuth> checked,
                                     const string &request_id, int64_t timeout_ms, std::function<bool()> stopped_p)
    : mount(mount_p), deadline(std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)),
      stopped(std::move(stopped_p)), outgoing(make_uniq<Outgoing>()) {
	outgoing->method = req.method;
	auto &headers = outgoing->headers;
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

	const auto question = req.target.find('?');
	auto query = question == string::npos ? string() : req.target.substr(question + 1);
	if (checked) {
		DropCredential(*checked, req, headers, query);
	}
	for (auto &line : StringUtil::Split(mount.headers, '\n')) {
		const auto name = line.substr(0, line.find(':'));
		for (auto header = headers.begin(); header != headers.end();) {
			header = SameHeader(header->first, name) ? headers.erase(header) : std::next(header);
		}
	}
	for (auto &line : StringUtil::Split(mount.headers, '\n')) {
		const auto colon = line.find(':');
		headers.emplace(line.substr(0, colon), line.substr(colon + 2));
	}

	if (quackapi_httplib::detail::is_websocket_upgrade(req)) {
		headers.emplace("Connection", "Upgrade");
		headers.emplace("Upgrade", "websocket");
	}

	// The undecoded path, so that %2F stays one. The prefix itself needs no encoding, or AT could not hold it.
	auto below = req.target.substr(0, question);
	const auto prefix = WithoutSlash(mount.path);
	if (StringUtil::StartsWith(below, prefix)) {
		below = below.substr(prefix.size());
	} else {
		// The client encoded a letter of the prefix.
		below = quackapi_httplib::detail::encode_path(req.path.substr(prefix.size()));
	}
	outgoing->below = below + (query.empty() ? "" : "?" + query);

	outgoing->body = &req.body;
	if (req.is_multipart_form_data()) {
		string content_type;
		outgoing->rebuilt = MultipartBody(req, content_type);
		outgoing->body = &outgoing->rebuilt;
		headers.erase("Content-Type");
		headers.emplace("Content-Type", content_type);
	}
}

QuackapiForwarder::~QuackapiForwarder() = default;

unique_ptr<QuackapiForwardedAnswer> QuackapiForwarder::Send() {
	while (true) {
		// Once more and not everywhere: a request that ends one server may end them all.
		if (deliveries > 1 || (deliveries == 1 && !MayRepeat(outgoing->method)) || stopped()) {
			return nullptr;
		}
		if (std::chrono::steady_clock::now() >= deadline) {
			timed_out = true;
			return nullptr;
		}
		auto attempt = QuackapiMountTargets::Choose(mount.targets, tried);
		if (!attempt) {
			return nullptr;
		}
		tried.push_back(attempt->index);
		bool delivered = true;
		auto answer = SendTo(std::move(attempt), delivered);
		deliveries += delivered;
		if (answer || timed_out) {
			return answer;
		}
	}
}

unique_ptr<QuackapiForwardedAnswer> QuackapiForwarder::SendTo(unique_ptr<QuackapiMountTargets::Attempt> attempt,
                                                              bool &delivered) {
	using Failure = QuackapiMountTargets::Failure;
	using quackapi_httplib::Error;
	const auto started = std::chrono::steady_clock::now();
	const auto timeout_ms =
	    MaxValue<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - started).count());
	const auto &origin = attempt->Origin();
	const auto &path = attempt->Path();
	auto target = path + outgoing->below;
	if (target.empty() || target[0] != '/') {
		target = "/" + target;
	}
	auto client = make_uniq<quackapi_httplib::Client>(origin);
	client->set_tcp_nodelay(true);
	client->set_path_encode(false);
	client->set_decompress(false);
	client->set_payload_max_length(NumericLimits<size_t>::Maximum());
	const auto connect_ms = tried.size() < mount.targets->Count()
	                            ? MinValue<int64_t>(CONNECT_MS_WITH_OTHERS, MaxValue<int64_t>(1, timeout_ms / 2))
	                            : MinValue<int64_t>(5, timeout_ms / 1000 + 1) * 1000;
	client->set_connection_timeout(static_cast<time_t>(connect_ms / 1000),
	                               static_cast<time_t>(connect_ms % 1000 * 1000));
	client->set_read_timeout(static_cast<time_t>(timeout_ms / 1000), static_cast<time_t>(timeout_ms % 1000 * 1000));
	client->set_write_timeout(static_cast<time_t>(timeout_ms / 1000), static_cast<time_t>(timeout_ms % 1000 * 1000));
	auto handle = client->open_stream(outgoing->method, target, {}, outgoing->headers, *outgoing->body, {},
	                                  [this]() { return !stopped(); });
	if (!handle.is_valid()) {
		if (handle.error == Error::Canceled || handle.error == Error::InvalidHeaders) {
			return nullptr; // not the target's fault
		}
		delivered = handle.error == Error::Write || handle.error == Error::Read || handle.error == Error::Timeout;
		const auto waited = std::chrono::steady_clock::now() - started;
		timed_out = handle.error != Error::Connection &&
		            waited >= std::chrono::milliseconds(MaxValue<int64_t>(1, timeout_ms - 50));
		attempt->Failed(delivered ? Failure::UNANSWERED : Failure::UNDELIVERED,
		                !delivered  ? "did not accept a connection"
		                : timed_out ? "took too long to answer"
		                            : "closed the connection without an answer");
		return nullptr;
	}
	const auto status = handle.response->status;
	if (status < 200 && !(status == 101 && outgoing->headers.count("Upgrade"))) {
		// Whatever stands before this server would take the connection for a switched one.
		attempt->Failed(Failure::UNANSWERED, "gave an answer that nobody asked for");
		return nullptr;
	}
	attempt->Answered();
	auto answer = make_uniq<HttpAnswer>(std::move(client), std::move(handle), std::move(attempt));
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
	                              {"require_scope", LogicalType::VARCHAR},
	                              {"headers", LogicalType::LIST(LogicalType::VARCHAR)},
	                              {"forward_credential", LogicalType::BOOLEAN},
	                              {"health", LogicalType::VARCHAR}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             return QuackapiState::Get(*context.db).SnapshotMounts();
	                             },
	                             [](const QuackapiMount &mount) -> vector<Value> {
		                             // Their values may be secrets.
		                             vector<Value> headers;
		                             for (auto &line : StringUtil::Split(mount.headers, '\n')) {
			                             headers.emplace_back(line.substr(0, line.find(':')));
		                             }
		                             return {Value(mount.name),
		                                     Value(mount.path),
		                                     Value(mount.target),
		                                     Value(mount.require_auth),
		                                     Value::BOOLEAN(mount.auth_optional),
		                                     Value(mount.cors),
		                                     Value(mount.require_scope),
		                                     Value::LIST(LogicalType::VARCHAR, std::move(headers)),
		                                     Value::BOOLEAN(mount.forward_credential),
		                                     mount.health.empty() ? Value(LogicalType::VARCHAR) : Value(mount.health)};
	                             }));
	QuackapiRegister(
	    loader, QuackapiListing<QuackapiMountTargetState>::Function(
	                "quackapi_mount_targets", {},
	                {{"mount", LogicalType::VARCHAR},
	                 {"target", LogicalType::VARCHAR},
	                 {"up", LogicalType::BOOLEAN},
	                 {"open_requests", LogicalType::BIGINT},
	                 {"requests", LogicalType::BIGINT},
	                 {"failures", LogicalType::BIGINT},
	                 {"last_error", LogicalType::VARCHAR},
	                 {"last_error_at", LogicalType::TIMESTAMP_TZ}},
	                [](ClientContext &context, const vector<Value> &) { return QuackapiListMountTargets(*context.db); },
	                [](const QuackapiMountTargetState &target) -> vector<Value> {
		                const bool failed = !target.last_error.empty();
		                return {Value(target.mount),
		                        Value(target.address),
		                        Value::BOOLEAN(target.up),
		                        Value::BIGINT(static_cast<int64_t>(target.open_requests)),
		                        Value::BIGINT(static_cast<int64_t>(target.requests)),
		                        Value::BIGINT(static_cast<int64_t>(target.failures)),
		                        failed ? Value(target.last_error) : Value(LogicalType::VARCHAR),
		                        failed ? Value::TIMESTAMPTZ(target.last_error_at) : Value(LogicalType::TIMESTAMP_TZ)};
	                }));
}

} // namespace duckdb
