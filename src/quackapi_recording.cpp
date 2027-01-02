#include "quackapi_recording.hpp"

#include <algorithm>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "httplib.hpp"
#include "yyjson.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT

namespace {

//! Shorter values are too common to look for: leaving out every "1" would ruin the recording.
constexpr idx_t MIN_REMEMBERED_LENGTH = 4;
//! Each one is looked for in every text, while the client waits.
constexpr idx_t MAX_REMEMBERED = 100;

string Compact(const string &name) {
	string result;
	for (auto c : name) {
		if (StringUtil::CharacterIsAlphaNumeric(c)) {
			result += StringUtil::CharacterToLower(c);
		}
	}
	return result;
}

//! "apiKey", "api-key" and "API_KEY" as api, key.
vector<string> Words(const string &name) {
	vector<string> words;
	string word;
	for (idx_t i = 0; i < name.size(); i++) {
		const auto c = name[i];
		const bool upper = c >= 'A' && c <= 'Z';
		const bool after_lower = i > 0 && name[i - 1] >= 'a' && name[i - 1] <= 'z';
		if ((!StringUtil::CharacterIsAlphaNumeric(c) || (upper && after_lower)) && !word.empty()) {
			words.push_back(word);
			word.clear();
		}
		if (StringUtil::CharacterIsAlphaNumeric(c)) {
			word += StringUtil::CharacterToLower(c);
		}
	}
	if (!word.empty()) {
		words.push_back(word);
	}
	return words;
}

template <idx_t N>
bool OneOf(const string &text, const char *const (&options)[N]) {
	return std::any_of(options, options + N, [&](const char *option) { return text == option; });
}

template <idx_t N>
bool ContainsOneOf(const string &text, const char *const (&options)[N]) {
	return std::any_of(options, options + N, [&](const char *option) { return StringUtil::Contains(text, option); });
}

constexpr const char *SECRET_PARTS[] = {"password",   "passwd", "passphrase", "passcode",  "secret",    "token",
                                        "credential", "apikey", "privatekey", "accesskey", "signingkey"};
constexpr const char *SECRET_WORDS[] = {"pwd",     "pass", "auth", "authorization", "bearer",    "jwt",      "cookie",
                                        "cookies", "csrf", "xsrf", "sig",           "signature", "session",  "sid",
                                        "otp",     "pin",  "cvv",  "cvc",           "ssn",       "sessionid"};
//! In a query string: an OAuth code or a provider's API key. In JSON these are ordinary field names.
constexpr const char *SECRET_QUERY_NAMES[] = {"key", "code"};
constexpr const char *SECRET_TEXT[] = {"password", "passwd", "secret",  "token",
                                       "api_key",  "apikey", "api-key", "credential"};

constexpr const char *COUNT_WORDS[] = {"count", "limit", "max", "min", "total", "usage", "used", "remaining"};

//! Counts are numbers under names such as max_tokens; a PIN is a number too, and so can be a login token.
bool IsCountName(const string &name) {
	const auto compact = Compact(name);
	if (StringUtil::Contains(compact, "tokens")) {
		return true;
	}
	const auto words = Words(name);
	return StringUtil::Contains(compact, "token") &&
	       std::any_of(words.begin(), words.end(), [](const string &word) { return OneOf(word, COUNT_WORDS); });
}

//! Whether a JWT, "Bearer x" or an address with a password in it stands anywhere in `text`.
bool HoldsSecret(const string &text) {
	auto token_at = [&](idx_t start) {
		const auto end =
		    text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.", start);
		return text.substr(start, MinValue<idx_t>(end, text.size()) - start);
	};
	for (auto at = text.find("eyJ"); at != string::npos; at = text.find("eyJ", at)) {
		auto token = token_at(at);
		at += token.size();
		// The dot that ends a sentence.
		while (token.back() == '.') {
			token.pop_back();
		}
		if (std::count(token.begin(), token.end(), '.') == 2) {
			return true;
		}
	}
	for (auto at = text.find("://"); at != string::npos; at = text.find("://", at + 3)) {
		const auto start = at + 3;
		const auto end = MinValue<idx_t>(text.find_first_of("/?# \t\r\n\"'<>", start), text.size());
		const auto authority = text.substr(start, end - start);
		const auto user_end = authority.rfind('@');
		if (user_end != string::npos && authority.find(':') < user_end) {
			return true;
		}
	}
	const auto lower = StringUtil::Lower(text);
	for (auto at = lower.find("bearer "); at != string::npos; at = lower.find("bearer ", at + 7)) {
		// Not the word in a sentence.
		const auto token = token_at(at + 7);
		if (token.size() >= 8 && token.find_first_of("0123456789") != string::npos) {
			return true;
		}
	}
	return false;
}

//! A value that is a credential whatever its name.
bool LooksSecret(const string &value) {
	const auto lower = StringUtil::Lower(value.substr(0, 7));
	return StringUtil::StartsWith(lower, "bearer ") ||
	       (StringUtil::StartsWith(lower, "basic ") && value.size() > 6 && value.find(' ', 6) == string::npos) ||
	       HoldsSecret(value);
}

string Media(const string &content_type) {
	auto media = StringUtil::Lower(content_type.substr(0, content_type.find(';')));
	StringUtil::Trim(media);
	return media;
}

bool IsJsonMedia(const string &media) {
	return media == "application/json" || StringUtil::EndsWith(media, "+json");
}

bool IsJsonLines(const string &media) {
	return media == "application/x-ndjson" || media == "application/ndjson" || media == "application/jsonl";
}

using MutableJson = std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)>;

//! Every value below `value`, itself included. `name` is the nearest object key.
void VisitJson(yyjson_mut_val *value, const string &name,
               const std::function<bool(yyjson_mut_val *value, const string &name)> &visit) {
	if (!visit(value, name)) {
		return;
	}
	if (yyjson_mut_is_obj(value)) {
		yyjson_mut_obj_iter iter;
		yyjson_mut_obj_iter_init(value, &iter);
		while (auto key = yyjson_mut_obj_iter_next(&iter)) {
			VisitJson(yyjson_mut_obj_iter_get_val(key), string(yyjson_mut_get_str(key), yyjson_mut_get_len(key)),
			          visit);
		}
	} else if (yyjson_mut_is_arr(value)) {
		yyjson_mut_arr_iter iter;
		yyjson_mut_arr_iter_init(value, &iter);
		while (auto child = yyjson_mut_arr_iter_next(&iter)) {
			VisitJson(child, name, visit);
		}
	}
}

string JsonText(yyjson_mut_val *value) {
	return string(yyjson_mut_get_str(value), yyjson_mut_get_len(value));
}

} // namespace

QuackapiRedactor::QuackapiRedactor(const vector<string> &extra_names_p) {
	for (auto &name : extra_names_p) {
		extra_names.push_back(Compact(name));
	}
}

bool QuackapiRedactor::IsSecretName(const string &name) const {
	const auto compact = Compact(name);
	if (ContainsOneOf(compact, SECRET_PARTS) ||
	    std::find(extra_names.begin(), extra_names.end(), compact) != extra_names.end()) {
		return true;
	}
	for (auto &word : Words(name)) {
		if (OneOf(word, SECRET_WORDS)) {
			return true;
		}
	}
	return false;
}

bool QuackapiRedactor::TooMany() const {
	return values.size() > MAX_REMEMBERED;
}

void QuackapiRedactor::Remember(const string &value) {
	if (!TooMany() && value.size() >= MIN_REMEMBERED_LENGTH && value != QUACKAPI_LEFT_OUT &&
	    std::find(values.begin(), values.end(), value) == values.end()) {
		values.push_back(value);
		// The longest first, or a value inside another would leave the rest of it.
		std::sort(values.begin(), values.end(),
		          [](const string &left, const string &right) { return left.size() > right.size(); });
	}
}

void QuackapiRedactor::LeaveOut(const string &where, const string &name) {
	auto entry = where + " " + name;
	if (std::find(left_out.begin(), left_out.end(), entry) == left_out.end()) {
		left_out.push_back(std::move(entry));
	}
}

string QuackapiRedactor::Scrub(string text) const {
	for (auto &value : values) {
		text = StringUtil::Replace(text, value, QUACKAPI_LEFT_OUT);
	}
	return text;
}

bool QuackapiRedactor::Mentions(const string &text) const {
	for (auto &value : values) {
		if (StringUtil::Contains(text, value)) {
			return true;
		}
	}
	return ContainsOneOf(StringUtil::Lower(text), SECRET_TEXT) || HoldsSecret(text);
}

bool QuackapiRedactor::Json(const string &text, const string &where, string &result) {
	if (!QuackapiIsValidUtf8(text) || QuackapiJsonNestingExceeds(text, QUACKAPI_MAX_JSON_NESTING)) {
		return false;
	}
	// Numbers stay as written: 1.0 and 1 are different answers.
	std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> parsed(
	    yyjson_read(text.data(), text.size(), YYJSON_READ_NUMBER_AS_RAW), yyjson_doc_free);
	if (!parsed) {
		return false;
	}
	MutableJson document(yyjson_doc_mut_copy(parsed.get(), nullptr), yyjson_mut_doc_free);
	if (!document) {
		return false;
	}
	auto root = yyjson_mut_doc_get_root(document.get());
	VisitJson(root, string(), [&](yyjson_mut_val *value, const string &name) {
		if (yyjson_mut_is_null(value) || yyjson_mut_is_bool(value)) {
			return false;
		}
		const bool secret_name =
		    !name.empty() && IsSecretName(name) && !(yyjson_mut_is_raw(value) && IsCountName(name));
		if (!secret_name && !(yyjson_mut_is_str(value) && LooksSecret(JsonText(value)))) {
			// A JSON column arrives as text.
			const auto nested = yyjson_mut_is_str(value) ? JsonText(value) : string();
			string redacted;
			if (!nested.empty() && (nested[0] == '{' || nested[0] == '[') && Json(nested, where, redacted) &&
			    StringUtil::Contains(redacted, QUACKAPI_LEFT_OUT) && !StringUtil::Contains(nested, QUACKAPI_LEFT_OUT)) {
				auto copy = yyjson_mut_strncpy(document.get(), redacted.data(), redacted.size());
				yyjson_mut_set_strn(value, yyjson_mut_get_str(copy), redacted.size());
			}
			return true;
		}
		VisitJson(value, name, [&](yyjson_mut_val *part, const string &) {
			if (yyjson_mut_is_str(part) || yyjson_mut_is_raw(part)) {
				Remember(yyjson_mut_is_str(part) ? JsonText(part)
				                                 : string(yyjson_mut_get_raw(part), yyjson_mut_get_len(part)));
			}
			return true;
		});
		LeaveOut(where, name.empty() ? "value" : name);
		yyjson_mut_set_str(value, QUACKAPI_LEFT_OUT);
		return false;
	});
	if (TooMany()) {
		return false;
	}
	VisitJson(root, string(), [&](yyjson_mut_val *value, const string &) {
		if (yyjson_mut_is_str(value)) {
			auto before = JsonText(value);
			auto after = Scrub(before);
			if (after != before) {
				auto copy = yyjson_mut_strncpy(document.get(), after.data(), after.size());
				yyjson_mut_set_strn(value, yyjson_mut_get_str(copy), after.size());
			}
		} else if (yyjson_mut_is_raw(value) &&
		           std::find(values.begin(), values.end(),
		                     string(yyjson_mut_get_raw(value), yyjson_mut_get_len(value))) != values.end()) {
			yyjson_mut_set_str(value, QUACKAPI_LEFT_OUT);
		}
		return true;
	});
	size_t size = 0;
	std::unique_ptr<char, decltype(&free)> written(yyjson_mut_write(document.get(), YYJSON_WRITE_NOFLAG, &size), free);
	if (!written) {
		return false;
	}
	result.assign(written.get(), size);
	return true;
}

string QuackapiRedactor::Pairs(const string &text, const string &where, const string &key_name) {
	vector<string> pairs;
	for (auto &pair : StringUtil::Split(text, '&')) {
		const auto equals = pair.find('=');
		const auto name = quackapi_httplib::decode_query_component(pair.substr(0, equals), true);
		const auto value =
		    equals == string::npos ? string() : quackapi_httplib::decode_query_component(pair.substr(equals + 1), true);
		string nested;
		if (!value.empty() &&
		    (IsSecretName(name) || LooksSecret(value) || (!key_name.empty() && StringUtil::CIEquals(name, key_name)) ||
		     (where != "body" && OneOf(StringUtil::Lower(name), SECRET_QUERY_NAMES)))) {
			Remember(value);
			LeaveOut(where, QuackapiValidUtf8(name));
			pairs.push_back(pair.substr(0, equals) + "=" + quackapi_httplib::encode_query_component(QUACKAPI_LEFT_OUT));
		} else if (!value.empty() && (value[0] == '{' || value[0] == '[') && Json(value, where, nested) &&
		           StringUtil::Contains(nested, QUACKAPI_LEFT_OUT)) {
			pairs.push_back(pair.substr(0, equals) + "=" + quackapi_httplib::encode_query_component(nested));
		} else {
			pairs.push_back(pair);
		}
	}
	for (auto &pair : pairs) {
		const auto equals = pair.find('=');
		if (equals == string::npos) {
			continue;
		}
		const auto value = quackapi_httplib::decode_query_component(pair.substr(equals + 1), true);
		const auto scrubbed = Scrub(value);
		if (scrubbed != value) {
			LeaveOut(where, QuackapiValidUtf8(quackapi_httplib::decode_query_component(pair.substr(0, equals), true)));
			pair = pair.substr(0, equals) + "=" + quackapi_httplib::encode_query_component(scrubbed);
		}
	}
	return StringUtil::Join(pairs, "&");
}

bool QuackapiRedactAnswer(QuackapiRedactor &redactor, const string &answer_type, const string &answer, string &result) {
	const auto media = Media(answer_type);
	if (IsJsonMedia(media)) {
		if (redactor.Json(answer, "answer", result)) {
			return true;
		}
	} else if (IsJsonLines(media)) {
		vector<string> lines;
		bool complete = true;
		for (auto &line : StringUtil::Split(answer, '\n')) {
			string redacted;
			complete = complete && redactor.Json(line, "answer", redacted);
			lines.push_back(std::move(redacted));
		}
		if (complete) {
			result = StringUtil::Join(lines, "\n");
			return true;
		}
	} else if (media == "text/csv") {
		// Rows may say anything; a column with a secret name is what gives one away.
		bool secret_column = false;
		for (auto &column : StringUtil::Split(answer.substr(0, answer.find('\n')), ',')) {
			secret_column = secret_column || redactor.IsSecretName(column);
		}
		if (!secret_column && redactor.Scrub(answer) == answer && !HoldsSecret(answer)) {
			result = answer;
			return true;
		}
		redactor.LeaveOut("answer", "body");
		return false;
	}
	if (redactor.TooMany() || redactor.Mentions(answer)) {
		redactor.LeaveOut("answer", "body");
		return false;
	}
	result = answer;
	return true;
}

string QuackapiRedactLocation(QuackapiRedactor &redactor, const string &location) {
	auto end = MinValue<idx_t>(location.find_first_of("?#"), location.size());
	auto result = location.substr(0, end);
	if (LooksSecret(result)) {
		redactor.LeaveOut("answer", "location");
		return QUACKAPI_LEFT_OUT;
	}
	result = redactor.Scrub(result);
	while (end < location.size()) {
		const auto start = end;
		end = location[start] == '?' ? MinValue<idx_t>(location.find('#', start), location.size()) : location.size();
		result += location[start] + redactor.Pairs(location.substr(start + 1, end - start - 1), "answer");
	}
	return QuackapiValidUtf8(result);
}

string QuackapiAnswerHash(const string &answer) {
	constexpr const char *DIGITS = "0123456789abcdef";
	string result;
	for (auto c : QuackapiSha256(answer)) {
		const auto byte = static_cast<unsigned char>(c);
		result += DIGITS[byte >> 4];
		result += DIGITS[byte & 0xF];
	}
	return result;
}

idx_t QuackapiRecordedRequest::Bytes() const {
	idx_t bytes = sizeof(*this) + request_id.size() + route.size() + method.size() + path.size() + query.size() +
	              body.size() + answer_type.size() + answer.size() + answer_sha256.size() + location.size();
	for (auto pairs : {&headers, &claims}) {
		for (auto &pair : *pairs) {
			bytes += pair.first.size() + pair.second.size() + sizeof(pair);
		}
	}
	for (auto &entry : left_out) {
		bytes += entry.size() + sizeof(entry);
	}
	return bytes;
}

void QuackapiRecorder::Start(QuackapiRecordingOptions options) {
	std::lock_guard<std::mutex> guard(mutex);
	requests.clear();
	status = QuackapiRecordingStatus();
	status.options = std::move(options);
	status.recording = true;
	next_id = 1;
	active = true;
}

void QuackapiRecorder::Stop() {
	std::lock_guard<std::mutex> guard(mutex);
	status.recording = false;
	active = false;
}

QuackapiRecordingStatus QuackapiRecorder::Status() const {
	std::lock_guard<std::mutex> guard(mutex);
	auto result = status;
	result.requests = NumericCast<int64_t>(requests.size());
	return result;
}

vector<QuackapiRecordedRequest> QuackapiRecorder::Snapshot() const {
	std::lock_guard<std::mutex> guard(mutex);
	return vector<QuackapiRecordedRequest>(requests.begin(), requests.end());
}

string QuackapiRedactPath(const string &asked, const string &pattern) {
	if (pattern.find_first_of(":{") == string::npos) {
		return asked;
	}
	static const QuackapiRedactor NAMES({});
	const auto path = QuackapiSingleSlashes(asked);
	string result, name;
	bool rest = false;
	idx_t copied = 0;
	idx_t at = 0;
	// Both start with a slash, and a parameter is always a whole segment.
	for (idx_t start = 0; !rest && start < pattern.size() && at < path.size();) {
		const auto end = MinValue<idx_t>(pattern.find('/', start + 1), pattern.size());
		auto value_end = MinValue<idx_t>(path.find('/', at + 1), path.size());
		if ((pattern[start + 1] == ':' || pattern[start + 1] == '{') &&
		    QuackapiPathCapture(pattern.substr(start + 1, end - start - 1), name, rest)) {
			value_end = rest ? path.size() : value_end;
			if (NAMES.IsSecretName(name) || LooksSecret(path.substr(at + 1, value_end - at - 1))) {
				result += path.substr(copied, at + 1 - copied) + QUACKAPI_LEFT_OUT;
				copied = value_end;
			}
		}
		start = end;
		at = value_end;
	}
	return copied == 0 ? asked : result + path.substr(copied);
}

namespace {

//! The path with the values of secret parameters left out.
string RedactPath(QuackapiRedactor &redactor, const QuackapiExchange &exchange) {
	string path = QuackapiValidUtf8(exchange.path);
	for (auto &param : exchange.path_params) {
		if (redactor.IsSecretName(param.first) || LooksSecret(param.second)) {
			redactor.LeaveOut("path", param.first);
			// Remembering skips short values, so replace the segment itself.
			redactor.Remember(param.second);
			path = StringUtil::Replace(path + "/", "/" + QuackapiValidUtf8(param.second) + "/",
			                           string("/") + QUACKAPI_LEFT_OUT + "/");
			path.pop_back();
		}
	}
	auto scrubbed = redactor.Scrub(path);
	if (scrubbed != path) {
		redactor.LeaveOut("path", "value");
	}
	return scrubbed;
}

//! Only what a handler can read: the declared header parameters, and what picks the format.
void RedactHeaders(QuackapiRedactor &redactor, const QuackapiExchange &exchange, unordered_map<string, string> &kept) {
	for (auto &header : exchange.headers) {
		const auto name = StringUtil::Lower(header.first);
		if (redactor.IsSecretName(name) || StringUtil::CIEquals(name, exchange.auth_header)) {
			redactor.LeaveOut("header", QuackapiValidUtf8(name));
			redactor.Remember(header.second);
			// "Bearer x": the credential also appears without its scheme.
			redactor.Remember(header.second.substr(header.second.find(' ') + 1));
			for (auto &cookie : StringUtil::Split(name == "cookie" ? header.second : string(), ';')) {
				redactor.Remember(cookie.substr(cookie.find('=') + 1));
			}
			continue;
		}
		if (name == "accept" || name == "content-type") {
			kept[name] = QuackapiValidUtf8(header.second);
		}
	}
	for (auto &param : exchange.route.params) {
		if (param.source == QuackapiParamSource::COOKIE && exchange.headers.count("cookie")) {
			redactor.LeaveOut("parameter", param.name);
		}
		if (param.source != QuackapiParamSource::HEADER) {
			continue;
		}
		const auto wire = StringUtil::Lower(param.external_name.empty() ? StringUtil::Replace(param.name, "_", "-")
		                                                                : param.external_name);
		auto header = exchange.headers.find(wire);
		if (header == exchange.headers.end()) {
			continue;
		}
		if (redactor.IsSecretName(wire) || redactor.IsSecretName(param.name) ||
		    StringUtil::CIEquals(wire, exchange.auth_header) || LooksSecret(header->second)) {
			redactor.Remember(header->second);
			redactor.LeaveOut("parameter", param.name);
		} else {
			kept[wire] = QuackapiValidUtf8(header->second);
		}
	}
}

//! False when secrets in the body cannot be found.
bool RedactBody(QuackapiRedactor &redactor, const QuackapiExchange &exchange, string &body) {
	if (exchange.body.empty()) {
		return true;
	}
	auto content_type = exchange.headers.find("content-type");
	const auto media = content_type == exchange.headers.end() ? string() : Media(content_type->second);
	if (IsJsonMedia(media) || media.empty()) {
		return redactor.Json(exchange.body, "body", body);
	}
	if (media == "application/x-www-form-urlencoded") {
		body = redactor.Pairs(exchange.body, "body");
		return true;
	}
	return false;
}

} // namespace

static bool WantsRoute(const QuackapiRecordingOptions &options, const string &route) {
	return options.routes.empty() || std::any_of(options.routes.begin(), options.routes.end(),
	                                             [&](const string &name) { return StringUtil::CIEquals(name, route); });
}

void QuackapiRecorder::Skip(const string &route) {
	std::lock_guard<std::mutex> guard(mutex);
	if (status.recording && WantsRoute(status.options, route)) {
		status.skipped++;
	}
}

void QuackapiRecorder::Record(const QuackapiExchange &exchange) {
	QuackapiRecordingOptions options;
	{
		std::lock_guard<std::mutex> guard(mutex);
		if (!status.recording) {
			return;
		}
		options = status.options;
	}
	if (!WantsRoute(options, exchange.route.name)) {
		return;
	}
	QuackapiRecordedRequest recorded;
	bool keep = exchange.status != 401 && exchange.status != 429 &&
	            exchange.body.size() <= static_cast<idx_t>(options.max_body_bytes);
	// The text of an exec route is SQL, in which secrets have no names.
	string exec_param;
	keep = keep && !QuackapiExecRouteParam(exchange.route.handler_sql, exec_param);
	QuackapiRedactor redactor(options.secrets);
	if (keep) {
		// Everything that can hold a secret comes before the parts that can repeat one.
		RedactHeaders(redactor, exchange, recorded.headers);
		for (auto &claim : exchange.claims) {
			if (redactor.IsSecretName(claim.first)) {
				redactor.LeaveOut("claim", claim.first);
			} else {
				recorded.claims[claim.first] = claim.second;
			}
		}
		redactor.Pairs(exchange.query, "query", exchange.auth_query);
		RedactPath(redactor, exchange);
		keep = RedactBody(redactor, exchange, recorded.body);
		recorded.query = QuackapiValidUtf8(redactor.Pairs(exchange.query, "query", exchange.auth_query));
		recorded.path = RedactPath(redactor, exchange);
		keep = keep && !redactor.TooMany();
	}
	if (!keep) {
		std::lock_guard<std::mutex> guard(mutex);
		status.skipped++;
		return;
	}
	for (auto &header : recorded.headers) {
		header.second = redactor.Scrub(header.second);
	}
	recorded.recorded_at_micros = exchange.received_at_micros;
	recorded.request_id = redactor.Scrub(QuackapiValidUtf8(exchange.request_id));
	recorded.route = exchange.route.name;
	recorded.method = exchange.method;
	recorded.signed_in = exchange.signed_in;
	recorded.status = exchange.status;
	recorded.answer_type = QuackapiValidUtf8(exchange.answer_type);
	recorded.answer_bytes = NumericCast<int64_t>(exchange.answer.size());
	recorded.duration_ms = exchange.duration_ms;
	recorded.location = QuackapiRedactLocation(redactor, exchange.location);
	string answer;
	if (QuackapiRedactAnswer(redactor, recorded.answer_type, exchange.answer, answer)) {
		recorded.answer_sha256 = QuackapiAnswerHash(answer);
		if (answer.size() <= static_cast<idx_t>(options.max_body_bytes) && QuackapiIsValidUtf8(answer)) {
			recorded.answer = std::move(answer);
			recorded.has_answer = true;
		}
	}
	recorded.left_out = std::move(redactor.left_out);

	const auto bytes = NumericCast<int64_t>(recorded.Bytes());
	std::lock_guard<std::mutex> guard(mutex);
	if (!status.recording) {
		return;
	}
	if (bytes > status.options.max_bytes) {
		status.skipped++;
		return;
	}
	recorded.id = next_id++;
	requests.push_back(std::move(recorded));
	status.bytes += bytes;
	while (status.bytes > status.options.max_bytes) {
		status.bytes -= NumericCast<int64_t>(requests.front().Bytes());
		requests.pop_front();
		status.dropped++;
	}
}

namespace {

vector<QuackapiColumn> StatusColumns() {
	return {{"recording", LogicalType::BOOLEAN}, {"routes", LogicalType::LIST(LogicalType::VARCHAR)},
	        {"requests", LogicalType::BIGINT},   {"bytes", LogicalType::BIGINT},
	        {"max_bytes", LogicalType::BIGINT},  {"max_body_bytes", LogicalType::BIGINT},
	        {"dropped", LogicalType::BIGINT},    {"skipped", LogicalType::BIGINT}};
}

Value TextMap(const unordered_map<string, string> &pairs) {
	vector<std::pair<string, string>> sorted(pairs.begin(), pairs.end());
	std::sort(sorted.begin(), sorted.end());
	vector<Value> keys;
	vector<Value> values;
	for (auto &pair : sorted) {
		keys.emplace_back(pair.first);
		values.emplace_back(QuackapiValidUtf8(pair.second));
	}
	return Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(keys), std::move(values));
}

vector<Value> StatusRow(const QuackapiRecordingStatus &status) {
	return {Value::BOOLEAN(status.recording),
	        status.options.routes.empty() ? Value(LogicalType::LIST(LogicalType::VARCHAR))
	                                      : QuackapiTextList(status.options.routes),
	        Value::BIGINT(status.requests),
	        Value::BIGINT(status.bytes),
	        Value::BIGINT(status.options.max_bytes),
	        Value::BIGINT(status.options.max_body_bytes),
	        Value::BIGINT(status.dropped),
	        Value::BIGINT(status.skipped)};
}

struct RecordBindData : public TableFunctionData {
	QuackapiRecordingOptions options;
	bool finished = false;
};

vector<string> TextArguments(const Value &list, const string &parameter) {
	vector<string> texts;
	if (list.IsNull()) {
		return texts;
	}
	for (auto &text : ListValue::GetChildren(list)) {
		if (text.IsNull()) {
			throw InvalidInputException("quackapi_record: %s cannot contain NULL", parameter);
		}
		texts.push_back(text.ToString());
	}
	return texts;
}

unique_ptr<FunctionData> RecordBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                    vector<Identifier> &names) {
	auto bind_data = make_uniq<RecordBindData>();
	auto &options = bind_data->options;
	for (auto &parameter : input.named_parameters) {
		const auto name = StringUtil::Lower(parameter.first.GetIdentifierName());
		if (name == "routes") {
			options.routes = TextArguments(parameter.second, name);
			if (options.routes.empty()) {
				throw InvalidInputException("quackapi_record: routes is empty. Leave it out to record every route");
			}
		} else if (name == "secrets") {
			options.secrets = TextArguments(parameter.second, name);
		} else if (parameter.second.IsNull() || parameter.second.GetValue<int64_t>() <= 0) {
			throw InvalidInputException("quackapi_record: %s must be a positive number of bytes", name);
		} else {
			(name == "max_bytes" ? options.max_bytes : options.max_body_bytes) = parameter.second.GetValue<int64_t>();
		}
	}
	for (auto &column : StatusColumns()) {
		names.emplace_back(column.name);
		return_types.push_back(column.type);
	}
	return std::move(bind_data);
}

void RecordExec(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind_data = input.bind_data->CastNoConst<RecordBindData>();
	if (bind_data.finished) {
		return;
	}
	auto &state = QuackapiState::Get(*context.db);
	auto routes = state.LiveRoutes();
	for (auto &name : bind_data.options.routes) {
		if (std::none_of(routes->begin(), routes->end(),
		                 [&](const QuackapiRoute &route) { return StringUtil::CIEquals(route.name, name); })) {
			throw InvalidInputException("quackapi_record: there is no route \"%s\"", name);
		}
	}
	state.Recorder().Start(bind_data.options);
	auto row = StatusRow(state.Recorder().Status());
	for (idx_t column = 0; column < row.size(); column++) {
		output.SetValue(column, 0, row[column]);
	}
	output.SetChildCardinality(1);
	bind_data.finished = true;
}

} // namespace

void RegisterQuackapiRecordingFunctions(ExtensionLoader &loader) {
	TableFunction record("quackapi_record", {}, RecordExec, RecordBind);
	AddNamedParameter(record, "routes", LogicalType::LIST(LogicalType::VARCHAR));
	AddNamedParameter(record, "secrets", LogicalType::LIST(LogicalType::VARCHAR));
	AddNamedParameter(record, "max_bytes", LogicalType::BIGINT);
	AddNamedParameter(record, "max_body_bytes", LogicalType::BIGINT);
	QuackapiRegister(loader, record);
	QuackapiRegister(loader, QuackapiListing<QuackapiRecordingStatus>::Function(
	                             "quackapi_record_stop", {}, StatusColumns(),
	                             [](ClientContext &context, const vector<Value> &) {
		                             auto &recorder = QuackapiState::Get(*context.db).Recorder();
		                             recorder.Stop();
		                             return vector<QuackapiRecordingStatus> {recorder.Status()};
	                             },
	                             StatusRow));
	QuackapiRegister(loader, QuackapiListing<QuackapiRecordingStatus>::Function(
	                             "quackapi_record_status", {}, StatusColumns(),
	                             [](ClientContext &context, const vector<Value> &) {
		                             return vector<QuackapiRecordingStatus> {
		                                 QuackapiState::Get(*context.db).Recorder().Status()};
	                             },
	                             StatusRow));
	QuackapiRegister(loader, QuackapiListing<QuackapiRecordedRequest>::Function(
	                             "quackapi_recorded", {},
	                             {{"id", LogicalType::BIGINT},
	                              {"recorded_at", LogicalType::TIMESTAMP_TZ},
	                              {"request_id", LogicalType::VARCHAR},
	                              {"route", LogicalType::VARCHAR},
	                              {"method", LogicalType::VARCHAR},
	                              {"path", LogicalType::VARCHAR},
	                              {"query", LogicalType::VARCHAR},
	                              {"headers", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR)},
	                              {"body", LogicalType::VARCHAR},
	                              {"signed_in", LogicalType::BOOLEAN},
	                              {"claims", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR)},
	                              {"status", LogicalType::INTEGER},
	                              {"answer_type", LogicalType::VARCHAR},
	                              {"answer", LogicalType::VARCHAR},
	                              {"answer_sha256", LogicalType::VARCHAR},
	                              {"answer_bytes", LogicalType::BIGINT},
	                              {"location", LogicalType::VARCHAR},
	                              {"duration_ms", LogicalType::DOUBLE},
	                              {"left_out", LogicalType::LIST(LogicalType::VARCHAR)}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             return QuackapiState::Get(*context.db).Recorder().Snapshot();
	                             },
	                             [](const QuackapiRecordedRequest &request) -> vector<Value> {
		                             return {Value::BIGINT(request.id),
		                                     Value::TIMESTAMPTZ(timestamp_tz_t(request.recorded_at_micros)),
		                                     QuackapiTextOrNull(request.request_id),
		                                     Value(request.route),
		                                     Value(request.method),
		                                     Value(request.path),
		                                     QuackapiTextOrNull(request.query),
		                                     TextMap(request.headers),
		                                     QuackapiTextOrNull(request.body),
		                                     Value::BOOLEAN(request.signed_in),
		                                     TextMap(request.claims),
		                                     Value::INTEGER(request.status),
		                                     QuackapiTextOrNull(request.answer_type),
		                                     request.has_answer ? Value(request.answer) : Value(LogicalType::VARCHAR),
		                                     QuackapiTextOrNull(request.answer_sha256),
		                                     Value::BIGINT(request.answer_bytes),
		                                     QuackapiTextOrNull(request.location),
		                                     Value::DOUBLE(request.duration_ms),
		                                     QuackapiTextList(request.left_out)};
	                             }));
}

} // namespace duckdb
