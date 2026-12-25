#pragma once

#include "duckdb.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_state.hpp"

namespace quackapi_httplib {
struct Request;
}

namespace duckdb {

class ExtensionLoader;

//! The answer of the server behind a mount, read as it arrives.
class QuackapiForwardedAnswer {
public:
	virtual ~QuackapiForwardedAnswer() = default;

	int status = 0;
	//! Without the ones that only concern the connection between the two servers.
	vector<std::pair<string, string>> headers;
	string content_type;
	optional_idx length;

	enum class Read : uint8_t { DATA, WAITING, DONE, FAILED };
	//! Appends what has arrived to `out`. WAITING after a tenth of a second without anything.
	virtual Read Next(string &out) = 0;
};

//! `path` is the mount's own path or below it, and holds no "..", which could leave what the mount shows.
bool QuackapiMountCovers(const QuackapiMount &mount, const string &path);

//! Sends the request on to mount.target, without the credential of the scheme `checked` when there is one. NULL when
//! that server did not answer; `timed_out` says why.
unique_ptr<QuackapiForwardedAnswer> QuackapiForward(const QuackapiMount &mount, const quackapi_httplib::Request &req,
                                                    const QuackapiAuthResult &auth,
                                                    optional_ptr<const QuackapiAuth> checked, const string &request_id,
                                                    int64_t timeout_ms, bool &timed_out);

//! CREATE [OR REPLACE] MOUNT / DROP MOUNT
ParserExtension MountDdlParserExtension();
void RegisterQuackapiMountFunctions(ExtensionLoader &loader);

} // namespace duckdb
