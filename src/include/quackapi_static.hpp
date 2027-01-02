#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_registry.hpp"

namespace quackapi_httplib {
struct Request;
struct Response;
} // namespace quackapi_httplib

namespace duckdb {

//! What a member of a group declared itself. The group adds its own to that when the member is created, and again when
//! the group is replaced.
struct QuackapiMemberAccess {
	//! Empty outside a group, and for a member that was saved before this was kept.
	string path;
	string require_auth;
	string require_scope;
	string cors;
	string tags;
};

//! One folder registered via CREATE STATIC, or the static_dir of a server.
struct QuackapiStaticFolder {
	static constexpr QuackapiKind KIND {"static folder", "Static folder", "STATIC"};

	string name;
	//! Absolute URL prefix without a slash at the end; "/" for the root.
	string prefix;
	//! Absolute path with symbolic links resolved.
	string directory;
	//! Empty = public.
	string require_auth;
	//! What the credential must be allowed to do. Empty = any accepted one.
	string require_scope;
	//! Group whose prefix, auth and middleware apply.
	string group_name;
	QuackapiMemberAccess own;
	//! A browser that opens a path without a file gets 404.html, or else index.html, as a single-page app needs.
	bool fallback = false;
	//! Ask the browser to save the file instead of showing it.
	bool download = false;
	//! How long a browser may reuse a file without asking. 0: it asks each time.
	int64_t max_age_sec = 0;
	//! The group's list of sites. Empty = the server's.
	string cors;
	//! Restored by a session that may not read it, so everything in it answers 404 until it is created again. Not part
	//! of the definition.
	bool closed = false;

	//! Whether `path` is this folder's to answer.
	bool Covers(const string &path) const;
};

//! The absolute path of a directory, with symbolic links resolved. Throws when it is not one.
string QuackapiStaticDirectory(const string &path);

//! Whether `path` names a file in the folder, or a directory in it with an index.html.
bool QuackapiStaticHasFile(const QuackapiStaticFolder &folder, const string &path);

//! Answers GET or HEAD `req` with the file its path names in `folder`: 200, 206, 304, 307 to add a slash after a
//! directory, or 404. Small files, and every file when `in_memory`, are put in the body, where they can be
//! compressed, if it may hold that many bytes; others are read while they are sent. False: 404.
bool QuackapiServeStaticFile(const QuackapiStaticFolder &folder, const quackapi_httplib::Request &req,
                             quackapi_httplib::Response &res, idx_t max_body, bool in_memory, bool everyone);

//! Answers the part of a 200 that a GET or HEAD asks for with Range: 206, or 416 when it is outside. Reads the ETag and
//! Last-Modified that `res` already has. An answer that says itself what ranges it takes is left alone.
void QuackapiServeRanges(const quackapi_httplib::Request &req, quackapi_httplib::Response &res);

//! Parser extension for CREATE [OR REPLACE] / DROP STATIC.
ParserExtension StaticDdlParserExtension();
//! quackapi_statics()
TableFunction GetQuackapiStaticsFunction();

} // namespace duckdb
