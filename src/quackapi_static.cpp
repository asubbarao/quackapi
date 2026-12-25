#include "quackapi_static.hpp"

#include "quackapi_live.hpp"
#include "quackapi_api_keys.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_response_cache.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"

#include "httplib.hpp"

#ifdef _WIN32
// After httplib, which needs winsock2.h before windows.h.
#include "duckdb/common/windows_util.hpp"
#endif

namespace duckdb {

namespace {

//! Text files up to this size are loaded, so that they can be compressed.
constexpr idx_t MAX_TEXT_IN_BODY = 2 * 1024 * 1024;
constexpr idx_t MAX_IN_BODY = 64 * 1024;
constexpr idx_t SEND_PIECE = 256 * 1024;

FileSystem &LocalFiles() {
	static const auto files = FileSystem::CreateLocal();
	return *files;
}

//! Turns the decoded URL path after the prefix into a path below the folder. False for anything but plain names:
//! no "..", no hidden files (.git, .env), nothing that another platform reads as a separator, a drive or another
//! spelling of a name. A doubled slash is refused too: /files//private/x would miss a folder at /files/private that
//! asks for a sign-in.
bool RelativePath(const string &url_path, string &relative) {
	if (url_path.find("//") != string::npos) {
		return false;
	}
	for (auto &segment : StringUtil::Split(url_path, '/')) {
		if (segment.empty()) {
			continue;
		}
		if (segment.back() == '.' || segment.back() == ' ') {
			return false;
		}
		if (segment[0] == '.' && segment != ".well-known") {
			return false;
		}
		for (auto c : segment) {
			if (static_cast<unsigned char>(c) < 0x20 || c == '\\' || c == ':' || c == 0x7f) {
				return false;
			}
		}
		relative += "/" + segment;
	}
	return true;
}

//! The path as the disk spells it: absolute, symbolic links resolved. False when nothing is there.
bool RealPath(const string &path, string &resolved) {
#ifdef _WIN32
	// httplib asks _fullpath here, which never looks at the disk: links, short names (PRIVAT~1) and the case of the
	// letters would stay as asked.
	auto wide = quackapi_httplib::detail::u8string_to_wstring(path.c_str());
	auto file = CreateFileW(wide.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
	                        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		return false;
	}
	std::wstring name(32768, L'\0');
	const auto length =
	    GetFinalPathNameByHandleW(file, &name[0], static_cast<DWORD>(name.size()), FILE_NAME_NORMALIZED);
	CloseHandle(file);
	if (length == 0 || length >= name.size()) {
		return false;
	}
	name.resize(length);
	resolved = WindowsUtil::UnicodeToUTF8(name.c_str());
	if (StringUtil::StartsWith(resolved, "\\\\?\\UNC\\")) {
		resolved = "\\\\" + resolved.substr(8);
	} else if (StringUtil::StartsWith(resolved, "\\\\?\\")) {
		resolved = resolved.substr(4);
	}
	return true;
#else
	return quackapi_httplib::detail::canonicalize_path(path.c_str(), resolved);
#endif
}

//! Resolves symbolic links; false when the file does not exist or a link leads out of the folder.
bool ResolveInside(const string &directory, const string &relative, string &path) {
	string resolved;
	if (!RealPath(directory + relative, resolved)) {
		return false;
	}
	// On a disk that ignores case, /files/PRIVATE would miss a folder at /files/private in the same way.
	const auto spelled = StringUtil::Replace(resolved, "\\", "/");
	const auto asked = StringUtil::Replace(directory, "\\", "/") + relative;
	if (spelled != asked && StringUtil::CIEquals(spelled, asked)) {
		return false;
	}
#ifdef _WIN32
	// So would its short name, /files/PRIVAT~1.
	if (spelled != asked && relative.find('~') != string::npos) {
		return false;
	}
#endif
	const bool root = directory == "/";
	if (resolved != directory && !root &&
	    (!StringUtil::StartsWith(resolved, directory) ||
	     (resolved[directory.size()] != '/' && resolved[directory.size()] != '\\'))) {
		return false;
	}
	path = resolved;
	return true;
}

bool IsFile(const string &path) {
	return quackapi_httplib::detail::FileStat(path).is_file();
}

string ContentType(const string &path) {
	static const std::map<std::string, std::string> MORE {{"map", "application/json"},
	                                                      {"webmanifest", "application/manifest+json"},
	                                                      {"md", "text/markdown"},
	                                                      {"parquet", "application/vnd.apache.parquet"},
	                                                      {"ndjson", "application/x-ndjson"},
	                                                      {"mp3", "audio/mpeg"},
	                                                      {"wav", "audio/wav"},
	                                                      {"jxl", "image/jxl"},
	                                                      {"ogg", "audio/ogg"},
	                                                      {"mov", "video/quicktime"},
	                                                      {"yaml", "application/yaml"},
	                                                      {"yml", "application/yaml"}};
	auto type = quackapi_httplib::detail::find_content_type(StringUtil::Lower(path), MORE, "application/octet-stream");
	return StringUtil::StartsWith(type, "text/") ? type + "; charset=utf-8" : type;
}

bool IsText(const string &type) {
	return StringUtil::StartsWith(type, "text/") || StringUtil::Contains(type, "json") ||
	       StringUtil::Contains(type, "xml") || StringUtil::Contains(type, "yaml") || type == "application/wasm";
}

//! attachment, with the file's name for every browser (RFC 6266).
string Attachment(const string &name) {
	string plain, encoded;
	for (auto c : name) {
		const bool simple = StringUtil::CharacterIsAlphaNumeric(c) || c == '.' || c == '-' || c == '_';
		plain += simple || c == ' ' ? c : '_';
		encoded += simple ? string(1, c) : StringUtil::Format("%%%02X", static_cast<unsigned char>(c));
	}
	return "attachment; filename=\"" + plain + "\"; filename*=UTF-8''" + encoded;
}

void NotFound(quackapi_httplib::Response &res) {
	res.status = 404;
	res.set_content("{\"detail\":\"Not Found\"}", "application/json");
}

//! Finds the page for a path that has no file. Only for someone opening a page: a missing script or picture is a 404.
bool FindFallback(const QuackapiStaticFolder &folder, const quackapi_httplib::Request &req, string &path, int &status) {
	if (!folder.fallback || !StringUtil::Contains(StringUtil::Lower(req.get_header_value("Accept")), "text/html")) {
		return false;
	}
	if (ResolveInside(folder.directory, "/404.html", path) && IsFile(path)) {
		status = 404;
		return true;
	}
	return ResolveInside(folder.directory, "/index.html", path) && IsFile(path);
}

//! Whether the client's copy is current (RFC 9110, section 13).
bool NotModified(const quackapi_httplib::Request &req, const string &etag, time_t modified) {
	if (req.has_header("If-None-Match")) {
		return QuackapiETagMatches(req.get_header_value("If-None-Match"), etag);
	}
	if (!req.has_header("If-Modified-Since")) {
		return false;
	}
	auto since = quackapi_httplib::detail::parse_http_date(req.get_header_value("If-Modified-Since"));
	return since != static_cast<time_t>(-1) && modified <= since;
}

//! Whether the ranges asked for are of this version of the file.
bool RangeIsCurrent(const quackapi_httplib::Request &req, const quackapi_httplib::Response &res) {
	if (!req.has_header("If-Range")) {
		return true;
	}
	auto wanted = req.get_header_value("If-Range");
	return !wanted.empty() && !StringUtil::StartsWith(wanted, "W/") &&
	       (wanted == res.get_header_value("ETag") || wanted == res.get_header_value("Last-Modified"));
}

} // namespace

void QuackapiServeRanges(const quackapi_httplib::Request &req, quackapi_httplib::Response &res) {
	if (res.status != 200 || res.has_header("Accept-Ranges") || res.has_header("Content-Encoding") ||
	    (req.method != "GET" && req.method != "HEAD")) {
		return;
	}
	res.set_header("Accept-Ranges", "bytes");
	if (req.ranges.empty() || !RangeIsCurrent(req, res)) {
		return;
	}
	res.status = 206;
	quackapi_httplib::Request ranges;
	ranges.ranges = req.ranges;
	if (!quackapi_httplib::detail::range_error(ranges, res)) {
		res.serve_ranges = true;
		return;
	}
	const auto size = res.content_length_ ? res.content_length_ : res.body.size();
	for (auto &name : {"ETag", "Last-Modified", "Cache-Control", "Content-Disposition"}) {
		res.headers.erase(name);
	}
	res.content_provider_ = nullptr;
	res.content_length_ = 0;
	res.status = 416;
	res.set_header("Content-Range", "bytes */" + std::to_string(size));
	res.set_content("{\"detail\":\"Range not satisfiable: there are " + std::to_string(size) + " bytes\"}",
	                "application/json");
}

string QuackapiStaticDirectory(const string &path) {
	string resolved;
	if (!RealPath(path, resolved) || !quackapi_httplib::detail::FileStat(resolved).is_dir()) {
		throw IOException("quackapi: \"%s\" is not a directory", path);
	}
	while (resolved.size() > 1 && (resolved.back() == '/' || resolved.back() == '\\')) {
		resolved.pop_back();
	}
	return resolved;
}

bool QuackapiStaticFolder::Covers(const string &path) const {
	return prefix == "/" ||
	       (StringUtil::StartsWith(path, prefix) && (path.size() == prefix.size() || path[prefix.size()] == '/'));
}

bool QuackapiStaticHasFile(const QuackapiStaticFolder &folder, const string &path) {
	string relative, file;
	if (!RelativePath(folder.prefix == "/" ? path : path.substr(folder.prefix.size()), relative) ||
	    !ResolveInside(folder.directory, relative, file)) {
		return false;
	}
	if (quackapi_httplib::detail::FileStat(file).is_dir()) {
		return ResolveInside(folder.directory, relative + "/index.html", file) && IsFile(file);
	}
	return path.back() != '/' && IsFile(file);
}

bool QuackapiServeStaticFile(const QuackapiStaticFolder &folder, const quackapi_httplib::Request &req,
                             quackapi_httplib::Response &res, idx_t max_body, bool in_memory, bool everyone) {
	string relative, path;
	int status = 200;
	auto below = folder.prefix == "/" ? req.path : req.path.substr(folder.prefix.size());
	const bool plain = RelativePath(below, relative);
	bool found = plain && ResolveInside(folder.directory, relative, path);
	const bool slash = !below.empty() && below.back() == '/';
	if (found && quackapi_httplib::detail::FileStat(path).is_dir()) {
		if (!slash) {
			// Relative links in the directory's index.html only work with the slash.
			string location;
			for (auto &segment : StringUtil::Split(folder.prefix + relative, '/')) {
				if (!segment.empty()) {
					location += "/" + quackapi_httplib::encode_uri_component(segment);
				}
			}
			auto query = req.target.find('?');
			res.status = 307;
			res.set_header("Location", location + "/" + (query == string::npos ? string() : req.target.substr(query)));
			return true;
		}
		found = ResolveInside(folder.directory, relative + "/index.html", path);
	} else if (slash) {
		// file.txt/ names no file.
		found = false;
	}
	if (!found || !IsFile(path)) {
		if (!plain || !FindFallback(folder, req, path, status)) {
			NotFound(res);
			return false;
		}
	}

	shared_ptr<FileHandle> file;
	idx_t size;
	int64_t modified_micros;
	try {
		file = LocalFiles().OpenFile(path, FileOpenFlags::FILE_FLAGS_READ);
		size = NumericCast<idx_t>(LocalFiles().GetFileSize(*file));
		modified_micros = LocalFiles().GetLastModifiedTime(*file).value;
	} catch (std::exception &) {
		// Deleted meanwhile, or not readable by this process.
		NotFound(res);
		return false;
	}
	const auto type = ContentType(path);
	const bool load = size <= max_body && (in_memory || size <= (IsText(type) ? MAX_TEXT_IN_BODY : MAX_IN_BODY));
	// A loaded file may be compressed on its way, so its bytes can differ under one ETag: a weak one.
	const auto etag = StringUtil::Format("%s\"%llx-%llx\"", load ? "W/" : "", static_cast<uint64_t>(modified_micros),
	                                     static_cast<uint64_t>(size));
	const auto modified = static_cast<time_t>(modified_micros / 1000000);
	const auto modified_text = quackapi_httplib::detail::file_mtime_to_http_date(modified);

	res.set_header("X-Content-Type-Options", "nosniff");
	if (status == 200) {
		res.set_header("ETag", etag);
		if (!modified_text.empty()) {
			res.set_header("Last-Modified", modified_text);
		}
	}
	// A page names the scripts it needs, so an old page would ask for files that a new version no longer has.
	if (folder.max_age_sec > 0 && status == 200 && !StringUtil::StartsWith(type, "text/html")) {
		res.set_header("Cache-Control",
		               string(everyone ? "public" : "private") + ", max-age=" + std::to_string(folder.max_age_sec));
	} else {
		res.set_header("Cache-Control", everyone ? "no-cache" : "private, no-cache");
	}
	if (folder.download) {
		res.set_header("Content-Disposition", Attachment(path.substr(path.find_last_of("/\\") + 1)));
	}
	if (status == 200 && NotModified(req, etag, modified)) {
		res.status = 304;
		return true;
	}
	res.status = status;
	if (load || size == 0) {
		string body(size, '\0');
		try {
			LocalFiles().Read(*file, &body[0], NumericCast<int64_t>(size), 0);
		} catch (std::exception &) {
			res.headers.clear();
			NotFound(res);
			return false;
		}
		res.set_content(std::move(body), type);
		QuackapiServeRanges(req, res);
		return true;
	}
	auto buffer = make_shared_ptr<string>();
	res.set_content_provider(
	    size, type, [file, buffer](size_t offset, size_t length, quackapi_httplib::DataSink &sink) -> bool {
		    if (QuackapiServingScope::Cancelled()) {
			    return false;
		    }
		    buffer->resize(MinValue<size_t>(length, SEND_PIECE));
		    try {
			    LocalFiles().Read(*file, &(*buffer)[0], NumericCast<int64_t>(buffer->size()), offset);
		    } catch (std::exception &) {
			    // Cut short meanwhile. Closing the connection tells the client that bytes are missing.
			    return false;
		    }
		    return sink.write(buffer->data(), buffer->size());
	    });
	QuackapiServeRanges(req, res);
	return true;
}

//===--------------------------------------------------------------------===//
// CREATE [OR REPLACE] STATIC / DROP STATIC / quackapi_statics()
//===--------------------------------------------------------------------===//

namespace {

struct StaticStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_static";

	bool drop = false;
	bool or_replace = false;
	QuackapiStaticFolder folder;

	string ToString() const {
		return (drop ? "DROP STATIC " : "CREATE STATIC ") + folder.name;
	}
	string Apply(ClientContext &context);
};

//! <name> '<prefix>' FROM '<directory>' [REQUIRE <auth>] [SCOPE '<scopes>'] [GROUP <name>]
//! [WITH (fallback = true, download = true, max_age = '1h')]
string ParseStatic(string &rest, QuackapiStaticFolder &folder) {
	const string expected = "CREATE STATIC <name> '/prefix' FROM '<directory>'";
	folder.name = QuackapiConsumeToken(rest);
	if (!QuackapiConsumeQuoted(rest, folder.prefix)) {
		return "Expected " + expected;
	}
	if (folder.prefix.empty() || folder.prefix[0] != '/') {
		return "The prefix of a static folder must start with '/'";
	}
	while (folder.prefix.size() > 1 && folder.prefix.back() == '/') {
		folder.prefix.pop_back();
	}
	if (folder.prefix.find_first_of(":{}?#%\\") != string::npos || StringUtil::Contains(folder.prefix, "//")) {
		return "The prefix of a static folder is a plain path, such as '/assets'";
	}
	if (!QuackapiConsumeKeyword(rest, "FROM") || !QuackapiConsumeQuoted(rest, folder.directory)) {
		return "Expected " + expected;
	}
	while (!rest.empty()) {
		if (QuackapiConsumeKeyword(rest, "REQUIRE")) {
			folder.require_auth = QuackapiConsumeToken(rest);
			if (folder.require_auth.empty()) {
				return "REQUIRE expects an auth name";
			}
		} else if (QuackapiConsumeKeyword(rest, "SCOPE")) {
			auto error = QuackapiConsumeScopes(rest, folder.require_scope);
			if (!error.empty()) {
				return error;
			}
		} else if (QuackapiConsumeKeyword(rest, "GROUP") || QuackapiConsumeKeyword(rest, "IN GROUP")) {
			folder.group_name = QuackapiConsumeToken(rest);
			if (folder.group_name.empty()) {
				return "GROUP expects a group name";
			}
		} else if (QuackapiConsumeKeyword(rest, "WITH")) {
			auto error = QuackapiConsumeOptions(rest, [&](const string &key, const string &value) -> string {
				if (key == "fallback") {
					return QuackapiParseFlag(key, value, folder.fallback);
				}
				if (key == "download") {
					return QuackapiParseFlag(key, value, folder.download);
				}
				if (key == "max_age") {
					static const QuackapiDurationRule RULE {"max_age", "max_age must not be negative", false,
					                                        366 * 86400};
					int64_t milliseconds = 0;
					string reason;
					if (!QuackapiParseDuration(value, RULE, milliseconds, reason)) {
						return reason;
					}
					folder.max_age_sec = milliseconds / 1000;
					return string();
				}
				return "Unknown STATIC option \"" + key + "\" — expected fallback, download or max_age";
			});
			if (!error.empty()) {
				return error;
			}
		} else {
			return "Unexpected \"" + QuackapiConsumeToken(rest) + "\" — expected REQUIRE, SCOPE, GROUP or WITH";
		}
	}
	return string();
}

ParserExtensionParseResult StaticDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	StaticStatement statement;
	if (QuackapiConsumePrefix(rest, "DROP STATIC")) {
		if (!QuackapiIsSingleName(rest)) {
			return ParserExtensionParseResult("DROP STATIC expects a single name");
		}
		statement.drop = true;
		statement.folder.name = rest;
	} else if (QuackapiConsumeCreate(rest, "STATIC", statement.or_replace)) {
		auto error = ParseStatic(rest, statement.folder);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
	} else {
		return ParserExtensionParseResult();
	}
	return QuackapiStatement<StaticStatement>::Parsed(std::move(statement));
}

string StaticStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (drop) {
		if (!state.DropStatic(folder.name)) {
			throw InvalidInputException("Static folder \"%s\" does not exist", folder.name);
		}
		return StringUtil::Format("Dropped static folder %s", folder.name);
	}
	// Refuses what the session's own SQL may not read: enable_external_access, allowed_directories,
	// disabled_filesystems.
	if (!FileSystem::GetFileSystem(context).DirectoryExists(folder.directory)) {
		throw IOException("quackapi: \"%s\" is not a directory", folder.directory);
	}
	folder.directory = QuackapiStaticDirectory(folder.directory);
	if (!folder.group_name.empty()) {
		QuackapiGroup group;
		if (!state.GetGroup(folder.group_name, group)) {
			throw InvalidInputException("Group \"%s\" does not exist", folder.group_name);
		}
		auto prefix = group.prefix;
		while (!prefix.empty() && prefix.back() == '/') {
			prefix.pop_back();
		}
		folder.prefix = folder.prefix == "/" && !prefix.empty() ? prefix : prefix + folder.prefix;
		if (folder.require_auth.empty()) {
			folder.require_auth = group.require_auth;
		}
		folder.require_scope = QuackapiNormalizeScopes(folder.require_scope + " " + group.require_scope);
		folder.cors = group.cors;
	}
	state.AddStatic(folder, or_replace);
	return StringUtil::Format("Static folder %s: %s from %s", folder.name, folder.prefix, folder.directory);
}

} // namespace

ParserExtension StaticDdlParserExtension() {
	return QuackapiStatement<StaticStatement>::Extension<StaticDdlParse>();
}

TableFunction GetQuackapiStaticsFunction() {
	return QuackapiListing<QuackapiStaticFolder>::Function(
	    "quackapi_statics", {},
	    {{"name", LogicalType::VARCHAR},
	     {"prefix", LogicalType::VARCHAR},
	     {"directory", LogicalType::VARCHAR},
	     {"require_auth", LogicalType::VARCHAR},
	     {"group_name", LogicalType::VARCHAR},
	     {"fallback", LogicalType::BOOLEAN},
	     {"download", LogicalType::BOOLEAN},
	     {"max_age_sec", LogicalType::BIGINT},
	     {"require_scope", LogicalType::VARCHAR}},
	    [](ClientContext &context, const vector<Value> &) { return *QuackapiState::Get(*context.db).LiveStatics(); },
	    [](const QuackapiStaticFolder &folder) -> vector<Value> {
		    return {Value(folder.name),
		            Value(folder.prefix),
		            Value(folder.directory),
		            QuackapiTextOrNull(folder.require_auth),
		            QuackapiTextOrNull(folder.group_name),
		            Value::BOOLEAN(folder.fallback),
		            Value::BOOLEAN(folder.download),
		            Value::BIGINT(folder.max_age_sec),
		            QuackapiTextOrNull(folder.require_scope)};
	    });
}

} // namespace duckdb
