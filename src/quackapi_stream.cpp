#include "quackapi_stream.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/prepared_statement.hpp"

#include "quackapi_auth.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_edge.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

const char *StreamTransportName(QuackapiStreamTransport transport) {
	return transport == QuackapiStreamTransport::WS ? "WS" : "SSE";
}

//! CREATE [OR REPLACE] STREAM / DROP STREAM.
struct StreamStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_stream";

	bool drop = false;
	bool or_replace = false;
	QuackapiStream stream;

	string ToString() const {
		return (drop ? "DROP STREAM " : "CREATE STREAM ") + stream.name;
	}
	string Apply(ClientContext &context);
};

//! WITH (interval = 30 | '30s' | '500ms' | '1m' | '1h')
string ParseStreamOptions(string &rest, QuackapiStream &stream) {
	static const int64_t DAY_MS = 86400LL * 1000;
	static const QuackapiDurationRule RULE {"interval", "interval must be non-negative", true, DAY_MS};
	return QuackapiConsumeOptions(rest, [&](const string &key, const string &value) -> string {
		if (key != "interval") {
			return "Unknown STREAM option \"" + key + "\" — expected interval";
		}
		string error;
		if (!QuackapiParseDuration(value, RULE, stream.interval_ms, error)) {
			return "interval: " + error;
		}
		return stream.interval_ms > DAY_MS ? "interval: interval max is 24 hours" : string();
	});
}

//! Reads REQUIRE <auth> [OPTIONAL], SCOPE '<scopes>', CORS '<origins>' and [IN] GROUP <group>, in any order. Returns
//! an error, or "".
string ParseStreamAccess(string &rest, QuackapiStream &stream) {
	while (true) {
		if (QuackapiConsumeKeyword(rest, "SCOPE")) {
			auto error = QuackapiConsumeScopes(rest, stream.require_scope);
			if (!error.empty()) {
				return error;
			}
			continue;
		}
		if (QuackapiConsumeKeyword(rest, "CORS")) {
			auto error = QuackapiParseCors(rest, stream.cors);
			if (!error.empty()) {
				return error;
			}
			continue;
		}
		const bool require = QuackapiConsumeKeyword(rest, "REQUIRE");
		if (!require && !QuackapiConsumePrefix(rest, "IN GROUP") && !QuackapiConsumeKeyword(rest, "GROUP")) {
			return "";
		}
		const string keyword = require ? "REQUIRE" : "GROUP";
		auto &target = require ? stream.require_auth : stream.group_name;
		auto value = QuackapiConsumeToken(rest);
		if (value.empty() || StringUtil::CIEquals(value, "AS")) {
			return keyword + " expects a name";
		}
		if (!target.empty()) {
			return keyword + " specified more than once";
		}
		target = value;
		if (require) {
			stream.auth_optional = QuackapiConsumeKeyword(rest, "OPTIONAL");
		}
	}
}

//! Grammar:
//!   CREATE [OR REPLACE] STREAM <name> GET | WS '<path>'
//!     [WITH (interval='1s'|1000)] [REQUIRE <auth> [OPTIONAL]] [SCOPE '<scopes>'] [GROUP <group> | IN GROUP <group>]
//!     [CORS '<origins>'|'none']
//!     AS <select>
//!   DROP STREAM <name>
ParserExtensionParseResult StreamDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	StreamStatement statement;
	auto &stream = statement.stream;
	if (QuackapiConsumePrefix(rest, "DROP STREAM")) {
		if (!QuackapiIsSingleName(rest)) {
			return ParserExtensionParseResult("DROP STREAM expects a single stream name");
		}
		statement.drop = true;
		stream.name = rest;
		return QuackapiStatement<StreamStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiConsumeCreate(rest, "STREAM", statement.or_replace)) {
		return ParserExtensionParseResult();
	}

	// <name> <METHOD>
	stream.name = QuackapiConsumeToken(rest);
	if (rest.empty()) {
		return ParserExtensionParseResult("CREATE STREAM <name> GET | WS '<path>' AS <select>");
	}
	if (!QuackapiIsDashedName(stream.name)) {
		return ParserExtensionParseResult("Stream name must be an identifier ([A-Za-z0-9_-]+)");
	}
	auto method = StringUtil::Upper(QuackapiConsumeToken(rest));
	if (rest.empty()) {
		return ParserExtensionParseResult("Expected GET or WS '<path>' after stream name");
	}
	if (method == "WEBSOCKET") {
		method = "WS";
	}
	if (method == "WSS") {
		return ParserExtensionParseResult("Use WS: wss:// is TLS in front of the same WebSocket stream");
	}
	if (method != "GET" && method != "WS") {
		return ParserExtensionParseResult("CREATE STREAM supports GET (Server-Sent Events) or WS (WebSocket). "
		                                  "Unknown method \"" +
		                                  method + "\"");
	}
	stream.method = method;
	stream.transport = method == "WS" ? QuackapiStreamTransport::WS : QuackapiStreamTransport::SSE;

	if (!QuackapiConsumeQuoted(rest, stream.pattern)) {
		return ParserExtensionParseResult("Expected quoted '<path>' after " + method);
	}
	// A stream in a group may leave the slash out, as a route may; checked again at CREATE.
	if (stream.pattern.empty()) {
		return ParserExtensionParseResult("Stream path must start with '/'");
	}
	auto access_error = ParseStreamAccess(rest, stream);
	if (!access_error.empty()) {
		return ParserExtensionParseResult(access_error);
	}
	if (QuackapiConsumeKeyword(rest, "WITH")) {
		auto error = ParseStreamOptions(rest, stream);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
	}
	access_error = ParseStreamAccess(rest, stream);
	if (!access_error.empty()) {
		return ParserExtensionParseResult(access_error);
	}
	if (!QuackapiConsumeKeyword(rest, "AS") || rest.empty()) {
		return ParserExtensionParseResult("Expected AS <select> in CREATE STREAM");
	}
	stream.handler_sql = rest;
	return QuackapiStatement<StreamStatement>::Parsed(std::move(statement));
}

string StreamStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (drop) {
		if (!state.DropStream(stream.name)) {
			throw InvalidInputException("Stream \"%s\" does not exist", stream.name);
		}
		return StringUtil::Format("Dropped stream %s", stream.name);
	}
	if (!stream.group_name.empty()) {
		QuackapiGroup group;
		if (!state.GetGroup(stream.group_name, group)) {
			throw InvalidInputException("Group \"%s\" does not exist", stream.group_name);
		}
		stream.pattern = QuackapiJoinGroupPrefix(group.prefix, stream.pattern);
		if (stream.require_auth.empty()) {
			stream.require_auth = group.require_auth;
		}
		if (StringUtil::CIEquals(stream.require_auth, group.require_auth)) {
			stream.require_scope = QuackapiNormalizeScopes(stream.require_scope + " " + group.require_scope);
		}
		if (stream.cors.empty()) {
			stream.cors = group.cors;
		}
	} else if (stream.pattern[0] != '/') {
		throw InvalidInputException("Stream path must start with '/'");
	}
	QuackapiCheckPath(stream.pattern);
	Connection con(*context.db);
	QuackapiEnterExampleTenant(con, stream.require_auth);
	auto prepared = con.Prepare(stream.handler_sql);
	if (prepared->HasError()) {
		throw InvalidInputException("Invalid handler SQL for stream \"%s\": %s", stream.name, prepared->GetError());
	}
	state.AddStream(stream, or_replace);
	auto message = StringUtil::Format("Stream %s: %s %s %s", stream.name, stream.method, stream.pattern,
	                                  StreamTransportName(stream.transport));
	if (stream.interval_ms > 0) {
		message += " interval=" + std::to_string(stream.interval_ms) + "ms";
	}
	return message;
}

} // namespace

ParserExtension StreamDdlParserExtension() {
	return QuackapiStatement<StreamStatement>::Extension<StreamDdlParse>();
}

void RegisterQuackapiStreamFunctions(ExtensionLoader &loader) {
	QuackapiRegister(loader, QuackapiListing<QuackapiStream>::Function(
	                             "quackapi_streams", {},
	                             {{"name", LogicalType::VARCHAR},
	                              {"method", LogicalType::VARCHAR},
	                              {"pattern", LogicalType::VARCHAR},
	                              {"transport", LogicalType::VARCHAR},
	                              {"interval_ms", LogicalType::BIGINT},
	                              {"handler", LogicalType::VARCHAR},
	                              {"require_auth", LogicalType::VARCHAR},
	                              {"group_name", LogicalType::VARCHAR},
	                              {"require_scope", LogicalType::VARCHAR},
	                              {"cors", LogicalType::VARCHAR},
	                              {"auth_optional", LogicalType::BOOLEAN}},
	                             [](ClientContext &context, const vector<Value> &) {
		                             return QuackapiState::Get(*context.db).SnapshotStreams();
	                             },
	                             [](const QuackapiStream &stream) -> vector<Value> {
		                             return {Value(stream.name),
		                                     Value(stream.method),
		                                     Value(stream.pattern),
		                                     Value(StringUtil::Lower(StreamTransportName(stream.transport))),
		                                     Value::BIGINT(stream.interval_ms),
		                                     Value(stream.handler_sql),
		                                     Value(stream.require_auth),
		                                     Value(stream.group_name),
		                                     Value(stream.require_scope),
		                                     Value(stream.cors),
		                                     Value::BOOLEAN(stream.auth_optional)};
	                             }));
}

} // namespace duckdb
