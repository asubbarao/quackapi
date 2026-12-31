#include "quackapi_webhook.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/http_util.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"

#include "httplib.hpp"
#include "yyjson.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_jobs.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_queue.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"
#include "quackapi_yyjson.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

namespace {

constexpr const char *SECRET_PREFIX = "whsec_";
constexpr idx_t MAX_ANSWER_BYTES = 64 * 1024;
constexpr int64_t MAX_CONNECT_SEC = 10;
//! How much of an answer quackapi_webhook_attempts keeps.
constexpr idx_t KEPT_ANSWER_BYTES = 500;

int64_t NowSeconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
	    .count();
}

//! The key in a "whsec_<base64>" secret.
bool DecodeSecret(const string &secret, string &key) {
	return StringUtil::StartsWith(secret, SECRET_PREFIX) &&
	       QuackapiBase64UrlDecode(secret.substr(strlen(SECRET_PREFIX)), key) && key.size() >= 24 && key.size() <= 64;
}
constexpr const char *SECRET_RULE =
    "must be whsec_ followed by 24 to 64 random bytes in base64, for example from: openssl rand -base64 32";

string StandardSignature(const string &key, const string &id, const string &timestamp, const string &body) {
	return "v1," + QuackapiBase64Encode(QuackapiHmacSha256(key, id + "." + timestamp + "." + body));
}

string ParseTrueFalse(const string &key, const string &value, bool &out) {
	if (!StringUtil::CIEquals(value, "true") && !StringUtil::CIEquals(value, "false")) {
		return key + " must be true or false";
	}
	out = StringUtil::CIEquals(value, "true");
	return string();
}

string ParseSeconds(const string &key, const string &value, int64_t max_sec, int64_t &seconds) {
	static const QuackapiDurationRule RULE {"duration", "duration must be positive", false, 86400};
	int64_t milliseconds = 0;
	string error;
	if (!QuackapiParseDuration(value, RULE, milliseconds, error)) {
		return key + ": " + error;
	}
	seconds = milliseconds / 1000;
	return seconds < 1 || seconds > max_sec ? key + " must be between 1 and " + std::to_string(max_sec) + " seconds"
	                                        : string();
}

} // namespace

//===--------------------------------------------------------------------===//
// Incoming: CREATE AUTH ... AS HMAC
//===--------------------------------------------------------------------===//

const char *QuackapiSignatureStyleName(QuackapiSignatureStyle style) {
	switch (style) {
	case QuackapiSignatureStyle::STANDARD:
		return "standard";
	case QuackapiSignatureStyle::STRIPE:
		return "stripe";
	case QuackapiSignatureStyle::GITHUB:
		return "github";
	case QuackapiSignatureStyle::SLACK:
		return "slack";
	}
	return "unknown";
}

static const char *SignatureHeader(QuackapiSignatureStyle style) {
	switch (style) {
	case QuackapiSignatureStyle::STANDARD:
		return "webhook-signature";
	case QuackapiSignatureStyle::STRIPE:
		return "Stripe-Signature";
	case QuackapiSignatureStyle::GITHUB:
		return "X-Hub-Signature-256";
	case QuackapiSignatureStyle::SLACK:
		return "X-Slack-Signature";
	}
	return "";
}

//! ( STYLE standard|stripe|github|slack, SECRET <secret> [, PREVIOUS_SECRET <secret>] [, HEADER '<name>']
//!   [, TOLERANCE '5m'] )
string QuackapiParseHmacAuth(string &rest, QuackapiAuth &auth) {
	static const char *const USAGE = "HMAC requires ( STYLE standard|stripe|github|slack, SECRET <secret> "
	                                 "[, PREVIOUS_SECRET <secret>] [, HEADER '<name>'] [, TOLERANCE '5m'] ), and "
	                                 "<secret> is a quoted string or getenv('NAME')";
	auth.kind = QuackapiAuthKind::HMAC;
	auth.header.clear();
	string options;
	if (!QuackapiConsumeParens(rest, options)) {
		return USAGE;
	}
	bool has_style = false;
	bool has_secret = false;
	bool has_tolerance = false;
	while (!options.empty()) {
		if (options[0] == ',') {
			options = QuackapiTrim(options.substr(1));
		} else if (QuackapiConsumeKeyword(options, "STYLE")) {
			string style;
			if (!QuackapiConsumeIdentifier(options, style)) {
				return USAGE;
			}
			for (auto known : {QuackapiSignatureStyle::STANDARD, QuackapiSignatureStyle::STRIPE,
			                   QuackapiSignatureStyle::GITHUB, QuackapiSignatureStyle::SLACK}) {
				if (StringUtil::CIEquals(style, QuackapiSignatureStyleName(known))) {
					auth.signature_style = known;
					has_style = true;
				}
			}
			if (!has_style) {
				return "STYLE must be standard, stripe, github or slack";
			}
		} else if (QuackapiConsumeKeyword(options, "SECRET")) {
			auto error = QuackapiConsumeSecret(options, "SECRET", auth.secret);
			if (!error.empty()) {
				return error;
			}
			has_secret = true;
		} else if (QuackapiConsumeKeyword(options, "PREVIOUS_SECRET")) {
			auto error = QuackapiConsumeSecret(options, "PREVIOUS_SECRET", auth.previous_secret);
			if (!error.empty()) {
				return error;
			}
		} else if (QuackapiConsumeKeyword(options, "HEADER")) {
			if (!QuackapiConsumeQuoted(options, auth.header) || auth.header.empty()) {
				return "HEADER expects a quoted string that is not empty";
			}
		} else if (QuackapiConsumeKeyword(options, "TOLERANCE")) {
			string tolerance;
			if (!QuackapiConsumeQuoted(options, tolerance) && !QuackapiConsumeIdentifier(options, tolerance)) {
				return "TOLERANCE expects a duration such as '5m'";
			}
			auto error = ParseSeconds("TOLERANCE", tolerance, 3600, auth.tolerance_sec);
			if (!error.empty()) {
				return error;
			}
			has_tolerance = true;
		} else {
			return USAGE;
		}
	}
	if (!has_style || !has_secret) {
		return USAGE;
	}
	if (auth.signature_style == QuackapiSignatureStyle::GITHUB) {
		if (has_tolerance) {
			return "TOLERANCE does not apply to STYLE github, which signs no time";
		}
	} else if (!auth.header.empty()) {
		return "HEADER applies to STYLE github only; the other styles fix their header names";
	}
	if (auth.header.empty()) {
		auth.header = SignatureHeader(auth.signature_style);
	}
	return rest.empty() ? string() : "Unexpected tokens after HMAC options";
}

string QuackapiCheckHmacSecrets(const QuackapiAuth &auth) {
	string key;
	if (auth.kind != QuackapiAuthKind::HMAC || auth.signature_style != QuackapiSignatureStyle::STANDARD ||
	    (DecodeSecret(auth.secret.value, key) &&
	     (auth.previous_secret.Empty() || DecodeSecret(auth.previous_secret.value, key)))) {
		return string();
	}
	return string("A SECRET of STYLE standard ") + SECRET_RULE;
}

QuackapiAuthResult QuackapiVerifySignature(const QuackapiAuth &auth, const case_insensitive_map_t<string> &headers,
                                           const string &body) {
	auto header = [&](const string &name) {
		auto entry = headers.find(name);
		return entry == headers.end() ? string() : entry->second;
	};
	QuackapiAuthResult refused;
	refused.status = 401;
	const auto signature_text = header(auth.header);
	if (signature_text.empty()) {
		refused.body = "{\"detail\":\"Not authenticated\"}";
		return refused;
	}
	refused.body = "{\"detail\":\"Invalid authentication credentials\"}";

	string id, timestamp, signed_text;
	vector<string> signatures;
	const bool hex = auth.signature_style != QuackapiSignatureStyle::STANDARD;
	auto add_signature = [&](const string &text, const string &prefix) {
		if (StringUtil::StartsWith(text, prefix)) {
			// Hex digits may be sent in either case; base64 is exact.
			signatures.push_back(hex ? StringUtil::Lower(text.substr(prefix.size())) : text.substr(prefix.size()));
		}
	};
	switch (auth.signature_style) {
	case QuackapiSignatureStyle::STANDARD:
		id = header("webhook-id");
		timestamp = header("webhook-timestamp");
		// The dot separates the signed parts, so an id with one could be read in two ways.
		if (id.empty() || id.find('.') != string::npos) {
			return refused;
		}
		signed_text = id + "." + timestamp + "." + body;
		for (auto &part : StringUtil::Split(signature_text, ' ')) {
			add_signature(part, "v1,");
		}
		break;
	case QuackapiSignatureStyle::STRIPE:
		for (auto &entry : StringUtil::Split(signature_text, ',')) {
			auto part = QuackapiTrim(entry);
			if (StringUtil::StartsWith(part, "t=")) {
				timestamp = part.substr(2);
			}
			add_signature(part, "v1=");
		}
		signed_text = timestamp + "." + body;
		break;
	case QuackapiSignatureStyle::GITHUB:
		signed_text = body;
		add_signature(signature_text, "sha256=");
		break;
	case QuackapiSignatureStyle::SLACK:
		timestamp = header("X-Slack-Request-Timestamp");
		signed_text = "v0:" + timestamp + ":" + body;
		add_signature(signature_text, "v0=");
		break;
	}

	if (auth.signature_style != QuackapiSignatureStyle::GITHUB) {
		if (timestamp.empty() || timestamp.size() > 12 || timestamp.find_first_not_of("0123456789") != string::npos) {
			return refused;
		}
		const auto age = NowSeconds() - std::stoll(timestamp);
		if (age > auth.tolerance_sec || age < -auth.tolerance_sec) {
			return refused;
		}
	}

	bool valid = false;
	for (auto &secret : {auth.secret.value, auth.previous_secret.value}) {
		string key = secret;
		// An empty secret signs nothing: anyone could.
		if (secret.empty() ||
		    (auth.signature_style == QuackapiSignatureStyle::STANDARD && !DecodeSecret(secret, key))) {
			continue;
		}
		const auto digest = QuackapiHmacSha256(key, signed_text);
		const auto expected = hex ? QuackapiHex(digest) : QuackapiBase64Encode(digest);
		for (auto &signature : signatures) {
			valid = QuackapiConstantTimeEquals(expected, signature) || valid;
		}
	}
	if (!valid) {
		return refused;
	}
	QuackapiAuthResult accepted;
	accepted.ok = true;
	accepted.status = 200;
	accepted.claims["sub"] = auth.name;
	accepted.signed_hash = QuackapiHashParts({signed_text});
	if (!id.empty()) {
		accepted.claims["webhook_id"] = id;
	}
	if (!timestamp.empty()) {
		accepted.claims["webhook_timestamp"] = timestamp;
	}
	return accepted;
}

namespace {

//===--------------------------------------------------------------------===//
// Addresses that messages may go to
//===--------------------------------------------------------------------===//

struct WebhookAddress {
	bool https = false;
	string host;
	int port = 0;
	string path;
};

//! Accepts only what every URL parser reads the same way, because over https another one does the connecting.
bool ParseAddress(const string &url, WebhookAddress &address, string &error) {
	for (unsigned char c : url) {
		if (c <= ' ' || c >= 0x7f || c == '\\' || c == '#') {
			error = "a webhook address must not contain spaces, backslashes, fragments or characters outside ASCII";
			return false;
		}
	}
	const auto lower = StringUtil::Lower(url);
	idx_t start;
	if (StringUtil::StartsWith(lower, "https://")) {
		address.https = true;
		start = 8;
	} else if (StringUtil::StartsWith(lower, "http://")) {
		start = 7;
	} else {
		error = "a webhook address must start with https://";
		return false;
	}
	const auto end = MinValue<idx_t>(lower.find_first_of("/?", start), lower.size());
	auto authority = lower.substr(start, end - start);
	address.path = url.substr(end);
	if (address.path.empty() || address.path[0] != '/') {
		address.path = "/" + address.path;
	}
	error = "a webhook address must look like https://host.example/path, without a user name or password";
	string port;
	if (!authority.empty() && authority[0] == '[') {
		const auto close = authority.find(']');
		if (close == string::npos) {
			return false;
		}
		address.host = authority.substr(1, close - 1);
		port = authority.substr(close + 1);
		if (address.host.find_first_not_of("0123456789abcdef:.") != string::npos) {
			return false;
		}
	} else {
		const auto colon = authority.find(':');
		address.host = authority.substr(0, colon);
		port = colon == string::npos ? string() : authority.substr(colon);
		if (address.host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-_") != string::npos) {
			return false;
		}
	}
	address.port = address.https ? 443 : 80;
	if (!port.empty()) {
		if (port[0] != ':' || port.size() < 2 || port.size() > 6 ||
		    port.find_first_not_of("0123456789", 1) != string::npos) {
			return false;
		}
		address.port = std::stoi(port.substr(1));
	}
	if (address.host.empty() || address.port < 1 || address.port > 65535) {
		return false;
	}
	error.clear();
	return true;
}

//! The first `bits` bits of `address` are those of `prefix`.
bool HasPrefix(const uint8_t *address, std::initializer_list<uint8_t> prefix, int bits) {
	for (auto byte : prefix) {
		if (bits <= 0) {
			break;
		}
		const auto mask = static_cast<uint8_t>(bits >= 8 ? 0xff : 0xff << (8 - bits));
		if ((*address & mask) != (byte & mask)) {
			return false;
		}
		address++;
		bits -= 8;
	}
	return true;
}

//! The IANA special-purpose IPv4 blocks, multicast and the reserved class E.
bool IsPublicIPv4(const uint8_t *address) {
	return !(HasPrefix(address, {0}, 8) || HasPrefix(address, {10}, 8) || HasPrefix(address, {100, 64}, 10) ||
	         HasPrefix(address, {127}, 8) || HasPrefix(address, {169, 254}, 16) || HasPrefix(address, {172, 16}, 12) ||
	         HasPrefix(address, {192, 0, 0}, 24) || HasPrefix(address, {192, 0, 2}, 24) ||
	         HasPrefix(address, {192, 88, 99}, 24) || HasPrefix(address, {192, 168}, 16) ||
	         HasPrefix(address, {198, 18}, 15) || HasPrefix(address, {198, 51, 100}, 24) ||
	         HasPrefix(address, {203, 0, 113}, 24) || address[0] >= 224);
}

//! IPv6 hands out public addresses from 2000::/3 only. Forms that carry an IPv4 address are judged by that one.
bool IsPublicIPv6(const uint8_t *address) {
	if (HasPrefix(address, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff}, 96) ||
	    HasPrefix(address, {0, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0}, 96)) {
		return IsPublicIPv4(address + 12);
	}
	return HasPrefix(address, {0x20}, 3) && !HasPrefix(address, {0x20, 0x01, 0x00}, 23) &&
	       !HasPrefix(address, {0x20, 0x01, 0x0d, 0xb8}, 32) && !HasPrefix(address, {0x20, 0x02}, 16) &&
	       !HasPrefix(address, {0x3f, 0xff, 0x00}, 20);
}

//! Looks `host` up and returns one of its addresses. Unless `allow_private`, all of them must be public. A refusal is
//! `permanent`; a failed lookup is not.
bool ResolveAddress(const string &host, bool allow_private, string &ip, bool &permanent, string &error) {
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	struct addrinfo *found = nullptr;
	if (getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0 || !found) {
		error = "could not look up " + host;
		return false;
	}
	std::unique_ptr<struct addrinfo, decltype(&freeaddrinfo)> cleanup(found, freeaddrinfo);
	for (auto entry = found; entry; entry = entry->ai_next) {
		const void *address;
		bool is_public;
		if (entry->ai_family == AF_INET) {
			address = &reinterpret_cast<struct sockaddr_in *>(entry->ai_addr)->sin_addr;
			is_public = IsPublicIPv4(static_cast<const uint8_t *>(address));
		} else if (entry->ai_family == AF_INET6) {
			address = &reinterpret_cast<struct sockaddr_in6 *>(entry->ai_addr)->sin6_addr;
			is_public = IsPublicIPv6(static_cast<const uint8_t *>(address));
		} else {
			continue;
		}
		if (!is_public && !allow_private) {
			permanent = true;
			error = host + " is not a public address; a webhook needs allow_private_addresses to send there";
			return false;
		}
		char text[INET6_ADDRSTRLEN] = {};
		if (ip.empty() && inet_ntop(entry->ai_family, address, text, sizeof(text))) {
			ip = text;
		}
	}
	if (ip.empty()) {
		error = "could not look up " + host;
	}
	return !ip.empty();
}

} // namespace

bool QuackapiIsPublicHttps(const string &url) {
	WebhookAddress address;
	string ip, error;
	bool permanent = false;
	return ParseAddress(url, address, error) && address.https &&
	       ResolveAddress(address.host, false, ip, permanent, error);
}

namespace {

string CheckAddress(const QuackapiWebhook &webhook, const string &url) {
	WebhookAddress address;
	string error;
	if (!ParseAddress(url, address, error)) {
		return error;
	}
	if (!address.https && !webhook.allow_http) {
		return "a webhook address must start with https:// (allow_http permits http://)";
	}
	return string();
}

//===--------------------------------------------------------------------===//
// CREATE WEBHOOK
//===--------------------------------------------------------------------===//

struct WebhookStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_webhook";

	bool drop = false;
	bool or_replace = false;
	QuackapiWebhook webhook;

	//! Leaves the secret out.
	string ToString() const {
		return (drop ? "DROP WEBHOOK " : "CREATE WEBHOOK ") + webhook.name;
	}
	string Apply(ClientContext &context);
};

string ApplyWebhookOption(QuackapiWebhook &webhook, const string &key, const string &value) {
	if (key == "timeout") {
		return ParseSeconds(key, value, 300, webhook.timeout_sec);
	}
	if (key == "queue") {
		webhook.queue = value;
		return QuackapiIsDashedName(value) ? string() : "queue must be a queue name ([A-Za-z0-9_-]+)";
	}
	if (key == "allow_http") {
		return ParseTrueFalse(key, value, webhook.allow_http);
	}
	if (key == "allow_private_addresses") {
		return ParseTrueFalse(key, value, webhook.allow_private);
	}
	return "Unknown WEBHOOK option \"" + key + "\" — expected timeout, queue, allow_http, allow_private_addresses";
}

//! Grammar:
//!   CREATE [OR REPLACE] WEBHOOK <name> [URL '<address>'] SECRET 'whsec_...' | getenv('<NAME>')
//!     [WITH ( timeout='10s' , queue=<name> , allow_http=true , allow_private_addresses=true )]
//!   DROP WEBHOOK <name>
ParserExtensionParseResult WebhookDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	WebhookStatement statement;
	auto &webhook = statement.webhook;
	if (QuackapiConsumePrefix(rest, "DROP WEBHOOK")) {
		auto error = QuackapiConsumeLastName(rest, "DROP WEBHOOK", webhook.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		statement.drop = true;
		return QuackapiStatement<WebhookStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiConsumeCreate(rest, "WEBHOOK", statement.or_replace)) {
		return ParserExtensionParseResult();
	}
	auto name_error = QuackapiConsumeName(rest, "CREATE WEBHOOK", webhook.name);
	if (!name_error.empty()) {
		return ParserExtensionParseResult(name_error);
	}
	if (!QuackapiIsDashedName(webhook.name)) {
		return ParserExtensionParseResult("Webhook name must be an identifier ([A-Za-z0-9_-]+)");
	}
	if (QuackapiConsumeKeyword(rest, "URL") && (!QuackapiConsumeQuoted(rest, webhook.url) || webhook.url.empty())) {
		return ParserExtensionParseResult("URL expects a quoted address");
	}
	if (!QuackapiConsumeKeyword(rest, "SECRET")) {
		return ParserExtensionParseResult("CREATE WEBHOOK <name> [URL '<address>'] SECRET 'whsec_...' [WITH (...)]");
	}
	auto secret_error = QuackapiConsumeSecret(rest, "SECRET", webhook.secret);
	if (!secret_error.empty()) {
		return ParserExtensionParseResult(secret_error);
	}
	if (QuackapiConsumeKeyword(rest, "WITH")) {
		auto error = QuackapiConsumeOptions(
		    rest, [&](const string &key, const string &value) { return ApplyWebhookOption(webhook, key, value); });
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
	}
	if (!rest.empty()) {
		return ParserExtensionParseResult("Expected WITH (...) after the secret, or end of statement");
	}
	if (!webhook.url.empty()) {
		auto error = CheckAddress(webhook, webhook.url);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
	}
	return QuackapiStatement<WebhookStatement>::Parsed(std::move(statement));
}

void CreateAttemptsTable(Connection &con) {
	auto created = con.Query("CREATE TABLE IF NOT EXISTS quackapi_webhook_attempts ("
	                         "job_id BIGINT NOT NULL, attempt INTEGER NOT NULL, webhook VARCHAR, url VARCHAR, "
	                         "sent_at TIMESTAMP NOT NULL, status INTEGER, duration_ms DOUBLE, error VARCHAR, "
	                         "answer VARCHAR)");
	if (created->HasError()) {
		created->ThrowError();
	}
}

string WebhookStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (drop) {
		if (!state.DropWebhook(webhook.name)) {
			throw InvalidInputException("Webhook \"%s\" does not exist", webhook.name);
		}
		return StringUtil::Format("Dropped webhook %s", webhook.name);
	}
	webhook.secret.Read(*context.db);
	string key;
	if (!DecodeSecret(webhook.secret.value, key)) {
		throw InvalidInputException(string("The SECRET of a webhook ") + SECRET_RULE);
	}
	// Ten attempts, after 4 s, 16 s, 64 s, 4 min, 17 min and then every hour: about four hours in all.
	QuackapiQueue queue;
	queue.name = webhook.queue;
	queue.max_attempts = 10;
	queue.backoff_base_sec = 4;
	QuackapiEnsureQueue(*context.db, queue);
	CreateAttemptsTable(*QuackapiCheckConnection(*context.db));
	state.AddWebhook(webhook, or_replace);
	QuackapiState::Live(*context.db).JobSignal()->Notify();
	return StringUtil::Format("Webhook %s", webhook.name);
}

//===--------------------------------------------------------------------===//
// Sending
//===--------------------------------------------------------------------===//

QuackapiWebhook RequireWebhook(DatabaseInstance &db, const string &name) {
	QuackapiWebhook webhook;
	if (!QuackapiState::Get(db).GetWebhook(name, webhook)) {
		throw InvalidInputException("Webhook \"%s\" does not exist — CREATE WEBHOOK first", name);
	}
	return webhook;
}

//! The key that signs messages to `url`. Receivers of one webhook must not be able to sign for each other, so an
//! address that comes with the message has its own key, and so does every endpoint ID at one address.
string SigningKey(const QuackapiWebhook &webhook, const string &url, const string &endpoint) {
	string key;
	if (!DecodeSecret(webhook.secret.value, key)) {
		throw InvalidInputException("Webhook \"%s\" has no usable secret", webhook.name);
	}
	if (!webhook.url.empty()) {
		return key;
	}
	return QuackapiHmacSha256(key, endpoint.empty()
	                                   ? "quackapi webhook address\n" + url
	                                   : "quackapi webhook endpoint\n" + QuackapiHashParts({url, endpoint}));
}

using JsonDocument = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;

bool IsJson(const string &text) {
	return JsonDocument(yyjson_read(text.data(), text.size(), 0), yyjson_doc_free) != nullptr;
}

int64_t EnqueueMessage(DatabaseInstance &db, const string &name, const string &payload, const string &url,
                       const string &endpoint) {
	auto webhook = RequireWebhook(db, name);
	if (webhook.url.empty() == url.empty()) {
		throw InvalidInputException(url.empty() ? "Webhook \"%s\" has no URL: pass the address as the third argument"
		                                        : "Webhook \"%s\" already has a URL: leave the third argument out",
		                            name);
	}
	if (!url.empty()) {
		auto error = CheckAddress(webhook, url);
		if (!error.empty()) {
			throw InvalidInputException("%s", error);
		}
	}
	if (!IsJson(payload)) {
		throw InvalidInputException("quackapi_send_webhook: the payload must be JSON");
	}
	auto &state = QuackapiState::Get(db);
	QuackapiQueue queue;
	if (!state.GetQueue(webhook.queue, queue)) {
		throw InvalidInputException("Queue \"%s\" does not exist — CREATE QUEUE first", webhook.queue);
	}
	// QUACKAPI_IS_WEBHOOK_MESSAGE depends on how this starts.
	string message = "{\"webhook\":\"" + QuackapiJsonEscape(webhook.name) + "\"";
	if (!url.empty()) {
		message += ",\"url\":\"" + QuackapiJsonEscape(url) + "\"";
	}
	if (!endpoint.empty()) {
		message += ",\"endpoint\":\"" + QuackapiJsonEscape(endpoint) + "\"";
	}
	message += ",\"payload\":" + payload + "}";
	Connection con(db);
	const auto job_id = QuackapiInsertJob(con, queue, message);
	state.JobSignal()->Notify();
	return job_id;
}

//! An empty ID would silently give the secret that everybody with the same address has.
string EndpointArgument(const string &endpoint) {
	if (endpoint.empty()) {
		throw InvalidInputException("The endpoint ID must not be empty");
	}
	return endpoint;
}

//! send_webhook(webhook, payload [, url [, endpoint]])
void SendWebhookScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = *state.GetContext().db;
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		state.GetContext().InterruptCheck();
		vector<string> values;
		for (idx_t column = 0; column < args.ColumnCount(); column++) {
			auto value = args.data[column].GetValue(row);
			if (value.IsNull()) {
				break;
			}
			values.push_back(StringValue::Get(value));
		}
		// Like quackapi_enqueue: NULL in, nothing done, NULL out.
		result.SetValue(
		    row, values.size() < args.ColumnCount()
		             ? Value(LogicalType::BIGINT)
		             : Value::BIGINT(EnqueueMessage(db, values[0], values[1], values.size() > 2 ? values[2] : string(),
		                                            values.size() > 3 ? EndpointArgument(values[3]) : string())));
	}
}

//! webhook_secret(webhook, url [, endpoint])
void WebhookSecretScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = *state.GetContext().db;
	result.SetVectorType(VectorType::FLAT_VECTOR);
	for (idx_t row = 0; row < args.size(); row++) {
		auto name = args.data[0].GetValue(row);
		auto url = args.data[1].GetValue(row);
		auto endpoint = args.ColumnCount() > 2 ? args.data[2].GetValue(row) : Value("");
		if (name.IsNull() || url.IsNull() || endpoint.IsNull()) {
			result.SetValue(row, Value(LogicalType::VARCHAR));
			continue;
		}
		auto webhook = RequireWebhook(db, StringValue::Get(name));
		if (!webhook.url.empty()) {
			throw InvalidInputException("Webhook \"%s\" has a URL, so its secret is the one it was created with",
			                            webhook.name);
		}
		const auto key = SigningKey(webhook, StringValue::Get(url),
		                            args.ColumnCount() > 2 ? EndpointArgument(StringValue::Get(endpoint)) : string());
		result.SetValue(row, Value(SECRET_PREFIX + QuackapiBase64Encode(key)));
	}
}

struct SendResult {
	int status = 0;
	//! The first bytes of the answer.
	string answer;
	string error;
};

//! Connects to `ip`, the address that was checked, so a second lookup cannot lead somewhere else.
SendResult SendPlain(const WebhookAddress &address, const string &ip, const quackapi_httplib::Headers &headers,
                     const string &body, int64_t timeout_ms, QuackapiJobLease &lease) {
	quackapi_httplib::Client client(address.host, address.port);
	client.set_hostname_addr_map({{address.host, ip}});
	client.set_follow_location(false);
	client.set_keep_alive(false);
	client.set_tcp_nodelay(true);
	client.set_max_timeout(static_cast<time_t>(timeout_ms));
	// A stop has to wait while the client connects.
	client.set_connection_timeout(static_cast<time_t>(MinValue<int64_t>(timeout_ms / 1000, MAX_CONNECT_SEC)), 0);
	SendResult result;
	idx_t received = 0;
	quackapi_httplib::Request request;
	request.method = "POST";
	request.path = address.path;
	request.headers = headers;
	request.body = body;
	request.start_time_ = std::chrono::steady_clock::now();
	request.response_handler = [&](const quackapi_httplib::Response &response) {
		result.status = response.status;
		return true;
	};
	// Only the status matters. Read a short answer, so that the receiver sees a clean end, and give up on a long one.
	request.content_receiver = [&](const char *data, size_t size, size_t, size_t) {
		received += size;
		result.answer.append(data, MinValue<idx_t>(size, KEPT_ANSWER_BYTES - result.answer.size()));
		return received <= MAX_ANSWER_BYTES;
	};
	lease.OnStop([&client]() { client.stop(); });
	auto response = client.send(request);
	lease.OnStop(nullptr);
	if (response) {
		// The handler above is not called for an answer without a body.
		result.status = response->status;
	}
	if (result.status == 0) {
		result.error = "no answer: " + quackapi_httplib::to_string(response.error());
	}
	return result;
}

//! The HTTP extension looks the host up again. An internal service that a changed answer points to still cannot get
//! the message: it would have to present a valid certificate for the public host first.
SendResult SendTls(DatabaseInstance &db, const string &url, const quackapi_httplib::Headers &headers,
                   const string &body, int64_t timeout_ms) {
	SendResult result;
	auto &http_util = HTTPUtil::Get(db);
	if (http_util.GetName() == "Built-In") {
		result.error = "https needs an HTTP client with TLS: LOAD httpfs or curl_httpfs";
		return result;
	}
	auto params = http_util.InitializeParameters(db, url);
	params->timeout = timeout_ms / 1000;
	params->timeout_usec = (timeout_ms % 1000) * 1000;
	params->retries = 0;
	params->keep_alive = false;
	params->follow_location = false;
	// httpfs checks certificates only when asked to; what is written above depends on it.
	params->override_verify_ssl = true;
	params->verify_ssl = true;
	HTTPHeaders http_headers(db);
	for (auto &header : headers) {
		http_headers.Insert(header.first, header.second);
	}
	unique_ptr<HTTPClient> client;
	PostRequestInfo request(url, http_headers, *params, const_data_ptr_cast(body.data()), body.size());
	request.try_request = true;
	auto response = http_util.Request(request, client);
	if (!response || response->HasRequestError()) {
		result.error = "no answer: " + (response ? response->GetRequestError() : string("unknown error"));
		return result;
	}
	result.status = static_cast<int>(response->status);
	result.answer = response->body.substr(0, KEPT_ANSWER_BYTES);
	return result;
}

} // namespace

QuackapiWebhookOutcome QuackapiDeliverWebhook(DatabaseInstance &db, QuackapiJobLease &lease) {
	QuackapiWebhookOutcome outcome;
	auto refuse = [&](const string &error) {
		outcome.retry = false;
		outcome.error = error;
		return outcome;
	};
	auto &text = lease.delivery.payload;
	// Numbers stay the text they are: a double would lose digits of a large or exact one.
	JsonDocument document(yyjson_read(text.data(), text.size(), YYJSON_READ_NUMBER_AS_RAW), yyjson_doc_free);
	auto root = document ? yyjson_doc_get_root(document.get()) : nullptr;
	auto name = yyjson_obj_get(root, "webhook");
	auto message_url = yyjson_obj_get(root, "url");
	auto message_endpoint = yyjson_obj_get(root, "endpoint");
	auto payload = yyjson_obj_get(root, "payload");
	if (!yyjson_is_str(name) || !payload) {
		return refuse("the job is not a webhook message: it needs \"webhook\" and \"payload\"");
	}
	outcome.webhook = yyjson_get_str(name);
	if (message_endpoint && (!yyjson_is_str(message_endpoint) || yyjson_get_len(message_endpoint) == 0)) {
		return refuse("the \"endpoint\" of a webhook message must be a string that is not empty");
	}
	QuackapiWebhook webhook;
	if (!QuackapiState::Get(db).GetWebhook(yyjson_get_str(name), webhook)) {
		// Perhaps the app has not created it yet after a restart.
		outcome.error = StringUtil::Format("webhook \"%s\" does not exist", yyjson_get_str(name));
		return outcome;
	}
	const string url = !webhook.url.empty()         ? webhook.url
	                   : yyjson_is_str(message_url) ? yyjson_get_str(message_url)
	                                                : "";
	outcome.url = url;
	auto error = CheckAddress(webhook, url);
	if (!error.empty()) {
		return refuse(error);
	}
	WebhookAddress address;
	string ip;
	bool permanent = false;
	ParseAddress(url, address, error);
	if (!ResolveAddress(address.host, webhook.allow_private, ip, permanent, error)) {
		outcome.retry = !permanent;
		outcome.error = error;
		return outcome;
	}

	size_t body_size = 0;
	std::unique_ptr<char, decltype(&free)> written(yyjson_val_write(payload, 0, &body_size), free);
	const string body(written.get(), body_size);

	// The same id for every attempt lets the receiver drop repeats; the creation time keeps it unique when a new
	// database file starts its job numbers again.
	Connection con(db);
	auto created =
	    con.Query("SELECT epoch_us(created_at) FROM quackapi_jobs WHERE id = ?", Value::BIGINT(lease.delivery.job_id));
	if (created->HasError() || created->RowCount() == 0) {
		outcome.error = "the job is gone";
		return outcome;
	}
	const auto key = SigningKey(webhook, url, message_endpoint ? QuackapiJsonString(message_endpoint) : string());
	const auto id = "msg_" + QuackapiHashParts({"message", std::to_string(lease.delivery.job_id),
	                                            created->Collection().GetValue(0, 0).ToString(), key})
	                             .substr(0, 32);
	const auto timestamp = std::to_string(NowSeconds());
	quackapi_httplib::Headers headers;
	headers.emplace("Content-Type", "application/json");
	headers.emplace("User-Agent", "quackapi");
	headers.emplace("webhook-id", id);
	headers.emplace("webhook-timestamp", timestamp);
	headers.emplace("webhook-signature", StandardSignature(key, id, timestamp, body));

	if (lease.Stopped()) {
		outcome.error = "the server stopped";
		return outcome;
	}
	const auto timeout_ms = webhook.timeout_sec * 1000;
	const auto started = std::chrono::steady_clock::now();
	auto result = address.https ? SendTls(db, url, headers, body, timeout_ms)
	                            : SendPlain(address, ip, headers, body, timeout_ms, lease);
	outcome.duration_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
	outcome.status = result.status;
	outcome.answer = std::move(result.answer);
	outcome.delivered = result.status >= 200 && result.status < 300;
	if (!outcome.delivered) {
		outcome.error = result.status == 0 ? result.error : "the receiver answered " + std::to_string(result.status);
		// 410 Gone is how a receiver says that it wants no more messages.
		outcome.retry = result.status != 410;
	}
	return outcome;
}

void QuackapiLogWebhookAttempt(DatabaseInstance &db, const QuackapiDelivery &delivery,
                               const QuackapiWebhookOutcome &outcome) {
	Connection con(db);
	if (!con.TableInfo("quackapi_webhook_attempts")) {
		// The webhook was restored from a file that an earlier version made.
		CreateAttemptsTable(con);
	}
	const auto text = [](const string &value) {
		return value.empty() ? Value(LogicalType::VARCHAR) : Value(QuackapiValidUtf8(value));
	};
	auto stored = con.Query("INSERT INTO quackapi_webhook_attempts VALUES (?, ?, ?, ?, " QUACKAPI_UTC_NOW
	                        " - to_microseconds(?), ?, ?, ?, ?)",
	                        Value::BIGINT(delivery.job_id), Value::INTEGER(delivery.attempt), text(outcome.webhook),
	                        text(outcome.url), Value::BIGINT(static_cast<int64_t>(outcome.duration_ms * 1000)),
	                        outcome.status == 0 ? Value(LogicalType::INTEGER) : Value::INTEGER(outcome.status),
	                        Value::DOUBLE(outcome.duration_ms), text(outcome.error), text(outcome.answer));
	if (stored->HasError()) {
		stored->ThrowError();
	}
}

idx_t QuackapiPurgeWebhookAttempts(Connection &con, idx_t limit) {
	auto purged = con.Query("DELETE FROM quackapi_webhook_attempts WHERE rowid IN (SELECT a.rowid FROM "
	                        "quackapi_webhook_attempts a ANTI JOIN quackapi_jobs j ON j.id = a.job_id LIMIT " +
	                        std::to_string(limit) + ") RETURNING 1");
	if (purged->HasError()) {
		purged->ThrowError();
	}
	return purged->RowCount();
}

ParserExtension WebhookDdlParserExtension() {
	return QuackapiStatement<WebhookStatement>::Extension<WebhookDdlParse>();
}

void RegisterQuackapiWebhookFunctions(ExtensionLoader &loader) {
	ScalarFunctionSet send("quackapi_send_webhook");
	for (auto &payload : {LogicalType(LogicalType::VARCHAR), LogicalType::JSON()}) {
		for (idx_t optional = 0; optional <= 2; optional++) {
			vector<LogicalType> arguments {LogicalType::VARCHAR, payload};
			arguments.resize(2 + optional, LogicalType::VARCHAR);
			ScalarFunction function("quackapi_send_webhook", std::move(arguments), LogicalType::BIGINT,
			                        SendWebhookScalar);
			function.SetVolatile();
			send.AddFunction(function);
		}
	}
	RegisterFallible(loader, send);

	ScalarFunctionSet secrets("quackapi_webhook_secret");
	for (idx_t count = 2; count <= 3; count++) {
		ScalarFunction secret("quackapi_webhook_secret", vector<LogicalType>(count, LogicalType::VARCHAR),
		                      LogicalType::VARCHAR, WebhookSecretScalar);
		secret.SetVolatile();
		secrets.AddFunction(secret);
	}
	RegisterFallible(loader, secrets);

	QuackapiRegister(loader, QuackapiListing<QuackapiWebhook>::Function(
	                             "quackapi_webhooks", {},
	                             {{"name", LogicalType::VARCHAR},
	                              {"url", LogicalType::VARCHAR},
	                              {"queue", LogicalType::VARCHAR},
	                              {"timeout_sec", LogicalType::BIGINT},
	                              {"allow_http", LogicalType::BOOLEAN},
	                              {"allow_private_addresses", LogicalType::BOOLEAN}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             return QuackapiState::Get(*context.db).SnapshotWebhooks();
	                             },
	                             [](const QuackapiWebhook &webhook) -> vector<Value> {
		                             return {Value(webhook.name),
		                                     webhook.url.empty() ? Value(LogicalType::VARCHAR) : Value(webhook.url),
		                                     Value(webhook.queue),
		                                     Value::BIGINT(webhook.timeout_sec),
		                                     Value::BOOLEAN(webhook.allow_http),
		                                     Value::BOOLEAN(webhook.allow_private)};
	                             }));
}

} // namespace duckdb
