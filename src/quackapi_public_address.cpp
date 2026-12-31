#include "quackapi_public_address.hpp"

#include <cstring>
#include <initializer_list>
#include <memory>

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/database_file_opener.hpp"

#include "httplib.hpp"

namespace duckdb {

bool QuackapiParseAddress(const string &url, const string &what, QuackapiAddress &address, string &error) {
	for (unsigned char c : url) {
		if (c <= ' ' || c >= 0x7f || c == '\\' || c == '#') {
			error = what + " must not contain spaces, backslashes, fragments or characters outside ASCII";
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
		error = what + " must start with https://";
		return false;
	}
	const auto end = MinValue<idx_t>(lower.find_first_of("/?", start), lower.size());
	auto authority = lower.substr(start, end - start);
	address.path = url.substr(end);
	if (address.path.empty() || address.path[0] != '/') {
		address.path = "/" + address.path;
	}
	error = what + " must look like https://host.example/path, without a user name or password";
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

namespace {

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

//! Turns certificate checks on for whoever reads the settings here. httpfs notes them when it makes the parameters, and
//! refuses parameters that change afterwards.
class VerifyingOpener : public DatabaseFileOpener {
public:
	using DatabaseFileOpener::DatabaseFileOpener;

	SettingLookupResult TryGetCurrentSetting(const Identifier &key, Value &result) override {
		if (key == "enable_server_cert_verification" || key == "enable_curl_server_cert_verification") {
			result = Value::BOOLEAN(true);
			return SettingLookupResult(SettingScope::GLOBAL);
		}
		return DatabaseFileOpener::TryGetCurrentSetting(key, result);
	}
	SettingLookupResult TryGetCurrentSetting(const Identifier &key, Value &result, FileOpenerInfo &) override {
		return TryGetCurrentSetting(key, result);
	}
};

} // namespace

unique_ptr<HTTPParams> QuackapiVerifiedParameters(DatabaseInstance &db, const string &url) {
	VerifyingOpener opener(db);
	FileOpenerInfo info;
	info.file_path = url;
	auto params = HTTPUtil::Get(db).InitializeParameters(&opener, &info);
	if (params->override_verify_ssl && !params->verify_ssl) {
		params->verify_ssl = true; // a client with another setting
	}
	params->keep_alive = false;
	params->follow_location = false;
	return params;
}

bool QuackapiResolveAddress(const string &host, bool allow_private, string &ip, bool &permanent, string &error) {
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
			error = host + " is not a public address";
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

bool QuackapiIsPublicHttps(const string &url) {
	QuackapiAddress address;
	string ip, error;
	bool permanent = false;
	return QuackapiParseAddress(url, "an address", address, error) && address.https &&
	       QuackapiResolveAddress(address.host, false, ip, permanent, error);
}

} // namespace duckdb
