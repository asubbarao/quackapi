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
#include "quackapi_ddl.hpp"
#include "quackapi_edge.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

const char *StreamTransportName(QuackapiStreamTransport transport) {
	return transport == QuackapiStreamTransport::WS ? "WS" : "SSE";
}

//! WITH (interval = 30 | '30s' | '500ms' | '1m' | '1h')
string ParseStreamOptions(string &rest, QuackapiStream &stream) {
	static const int64_t DAY_MS = 86400LL * 1000;
	static const QuackapiDurationRule RULE {"interval", "interval must be non-negative", true, DAY_MS};
	return QuackapiConsumeOptions(rest, [&](const string &key, const string &value) -> string {
		if (key != "interval") {
			return "Unknown STREAM option \"" + key + "\" — expected interval";
		}
		auto error = QuackapiParseDuration(value, RULE, stream.interval_ms);
		if (!error.empty()) {
			return "interval: " + error;
		}
		return stream.interval_ms > DAY_MS ? "interval: interval max is 24 hours" : string();
	});
}

//! Reads REQUIRE <auth> [OPTIONAL], SCOPE '<scopes>', CORS '<origins>' and [IN] GROUP <group>, in any order. Returns
//! an error, or "".
string ParseStreamAccess(string &rest, QuackapiStream &stream, QuackapiClausesSeen &seen) {
	while (true) {
		auto repeated = seen.Repeats(rest);
		if (!repeated.empty()) {
			return repeated;
		}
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
		auto error = QuackapiConsumeName(rest, keyword, target);
		if (!error.empty()) {
			return error;
		}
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
string ParseStream(string &rest, QuackapiStream &stream) {
	if (rest.empty()) {
		return "CREATE STREAM <name> GET | WS '<path>' AS <select>";
	}
	if (!QuackapiIsDashedName(stream.name)) {
		return "Stream name must be an identifier ([A-Za-z0-9_-]+)";
	}
	auto method = StringUtil::Upper(QuackapiConsumeToken(rest));
	if (rest.empty()) {
		return "Expected GET or WS '<path>' after stream name";
	}
	if (method == "WEBSOCKET") {
		method = "WS";
	}
	if (method == "WSS") {
		return "Use WS: wss:// is TLS in front of the same WebSocket stream";
	}
	if (method != "GET" && method != "WS") {
		return "CREATE STREAM supports GET (Server-Sent Events) or WS (WebSocket). "
		       "Unknown method \"" +
		       method + "\"";
	}
	stream.method = method;
	stream.transport = method == "WS" ? QuackapiStreamTransport::WS : QuackapiStreamTransport::SSE;

	if (!QuackapiConsumeQuoted(rest, stream.pattern)) {
		return "Expected quoted '<path>' after " + method;
	}
	// A stream in a group may leave the slash out, as a route may; checked again at CREATE.
	if (stream.pattern.empty()) {
		return "Stream path must start with '/'";
	}
	QuackapiClausesSeen seen;
	auto access_error = ParseStreamAccess(rest, stream, seen);
	if (!access_error.empty()) {
		return access_error;
	}
	if (QuackapiConsumeKeyword(rest, "WITH")) {
		auto error = ParseStreamOptions(rest, stream);
		if (!error.empty()) {
			return error;
		}
		access_error = ParseStreamAccess(rest, stream, seen);
		if (!access_error.empty()) {
			return access_error;
		}
	}
	if (!QuackapiConsumeKeyword(rest, "AS")) {
		return QuackapiUnexpectedClause(rest, "CREATE STREAM");
	}
	if (rest.empty()) {
		return "Expected AS <select> in CREATE STREAM";
	}
	stream.handler_sql = rest;
	return string();
}

string CreateStream(ClientContext &context, QuackapiStream &stream, bool or_replace) {
	auto &state = QuackapiState::Get(*context.db);
	if (!stream.group_name.empty()) {
		QuackapiJoinGroup(state, stream);
	} else if (stream.pattern[0] != '/') {
		throw InvalidInputException("Stream path must start with '/'");
	}
	QuackapiCheckPath(stream.pattern);
	QuackapiCheckConnection check(*context.db, stream.require_auth);
	auto prepared = (*check).Prepare(stream.handler_sql);
	if (prepared->HasError()) {
		throw InvalidInputException("Invalid handler SQL for stream \"%s\": %s", stream.name, prepared->GetError());
	}
	state.Add(stream, or_replace);
	auto message = StringUtil::Format("Stream %s: %s %s %s", stream.name, stream.method, stream.pattern,
	                                  StreamTransportName(stream.transport));
	if (stream.interval_ms > 0) {
		message += " interval=" + std::to_string(stream.interval_ms) + "ms";
	}
	return message;
}

} // namespace

ParserExtension StreamDdlParserExtension() {
	return QuackapiNamedStatement<QuackapiStream, ParseStream, CreateStream>::Extension();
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
		                             return QuackapiState::Get(*context.db).Snapshot<QuackapiStream>();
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
