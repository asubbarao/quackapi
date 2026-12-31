#include "quackapi_hook.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/prepared_statement.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_query_log.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

constexpr const char *HOOK_STATE = "quackapi.hook";

//! Marks the connection a hook runs on.
struct HookState : public ClientContextState {
	bool by_operator = false;
};

void RunHook(DatabaseInstance &db, const QuackapiHook &hook, const string &host, int port, bool by_operator) {
	Connection con(db);
	con.context->registered_state->GetOrCreate<HookState>(HOOK_STATE)->by_operator = by_operator;
	// As in a request: quackapi_stop() must not wait for the server that is waiting for this hook.
	con.context->registered_state->GetOrCreate<QuackapiHttpRequestState>("quackapi.http_request");
	auto prepared = con.Prepare(hook.sql);
	if (prepared->HasError()) {
		throw InvalidInputException(ErrorData(prepared->GetError()).RawMessage());
	}
	identifier_map_t<BoundParameterData> values;
	for (auto &parameter : prepared->GetNamedParameterMap()) {
		auto name = StringUtil::Lower(parameter.first.GetIdentifierName());
		if (name == "host") {
			values[parameter.first] = BoundParameterData(Value(host));
		} else if (name == "port") {
			values[parameter.first] = BoundParameterData(Value::INTEGER(port));
		} else if (name == "url") {
			values[parameter.first] = BoundParameterData(Value(StringUtil::Format("http://%s:%d", host, port)));
		} else {
			throw InvalidInputException("a hook has $host, $port and $url, not $%s", name);
		}
	}
	auto result = prepared->Execute(values);
	while (!result->HasError() && result->Fetch()) {
	}
	if (result->HasError()) {
		result->ThrowError();
	}
}

//! CREATE [OR REPLACE] HOOK / DROP HOOK.
struct HookStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_hook";

	bool drop = false;
	bool or_replace = false;
	QuackapiHook hook;

	string ToString() const {
		return (drop ? "DROP HOOK " : "CREATE HOOK ") + hook.name;
	}
	string Apply(ClientContext &context) {
		auto &state = QuackapiState::Get(*context.db);
		if (drop) {
			if (!state.DropHook(hook.name)) {
				throw InvalidInputException("Hook \"%s\" does not exist", hook.name);
			}
			return StringUtil::Format("Dropped hook %s", hook.name);
		}
		// Only the syntax: an earlier hook may create the table that this one uses.
		if (Connection(*context.db).ExtractStatements(hook.sql).size() != 1) {
			throw InvalidInputException("A hook is one statement; create another hook for the next one");
		}
		auto added = hook;
		added.from_request = QuackapiInsideRequest(context);
		state.AddHook(added, or_replace);
		return StringUtil::Format("Hook %s: on %s", hook.name, hook.on_stop ? "stop" : "start");
	}
};

//! CREATE [OR REPLACE] HOOK <name> ON START|STOP AS <statement>
//! DROP HOOK <name>
ParserExtensionParseResult HookDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	HookStatement statement;
	auto &hook = statement.hook;
	if (QuackapiConsumePrefix(rest, "DROP HOOK")) {
		auto error = QuackapiConsumeLastName(rest, "DROP HOOK", hook.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		statement.drop = true;
	} else if (QuackapiConsumeCreate(rest, "HOOK", statement.or_replace)) {
		auto error = QuackapiConsumeName(rest, "CREATE HOOK", hook.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		const bool start = QuackapiConsumeKeyword(rest, "ON START");
		if ((!start && !QuackapiConsumeKeyword(rest, "ON STOP")) || !QuackapiConsumeKeyword(rest, "AS") ||
		    rest.empty()) {
			return ParserExtensionParseResult("Expected CREATE HOOK <name> ON START|STOP AS <statement>");
		}
		hook.on_stop = !start;
		hook.sql = rest;
	} else {
		return ParserExtensionParseResult();
	}
	return QuackapiStatement<HookStatement>::Parsed(std::move(statement));
}

} // namespace

void QuackapiRunStartHooks(ClientContext &context, const string &host, int port) {
	if (context.registered_state->Get<HookState>(HOOK_STATE)) {
		return;
	}
	for (auto &hook : QuackapiState::Get(*context.db).SnapshotHooks()) {
		if (hook.on_stop) {
			continue;
		}
		try {
			RunHook(*context.db, hook, host, port, !hook.from_request && !QuackapiInsideRequest(context));
		} catch (std::exception &ex) {
			throw InvalidInputException("quackapi: hook \"%s\" failed, so the server did not start: %s", hook.name,
			                            ErrorData(ex).RawMessage());
		}
	}
}

void QuackapiRunStopHooks(DatabaseInstance &db, const string &host, int port) {
	auto hooks = QuackapiState::Get(db).SnapshotHooks();
	for (auto hook = hooks.rbegin(); hook != hooks.rend(); ++hook) {
		if (!hook->on_stop) {
			continue;
		}
		try {
			RunHook(db, *hook, host, port, false);
		} catch (std::exception &ex) {
			fprintf(stderr, "quackapi: hook \"%s\" failed: %s\n", hook->name.c_str(),
			        ErrorData(ex).RawMessage().c_str());
		}
	}
}

bool QuackapiInOperatorHook(ClientContext &context) {
	auto hook = context.registered_state->Get<HookState>(HOOK_STATE);
	return hook && hook->by_operator;
}

ParserExtension HookDdlParserExtension() {
	return QuackapiStatement<HookStatement>::Extension<HookDdlParse>();
}

TableFunction GetQuackapiHooksFunction() {
	return QuackapiListing<QuackapiHook>::Function(
	    "quackapi_hooks", {},
	    {{"name", LogicalType::VARCHAR}, {"event", LogicalType::VARCHAR}, {"sql", LogicalType::VARCHAR}},
	    [](ClientContext &context, const vector<Value> &) { return QuackapiState::Get(*context.db).SnapshotHooks(); },
	    [](const QuackapiHook &hook) -> vector<Value> {
		    return {Value(hook.name), Value(hook.on_stop ? "stop" : "start"), Value(hook.sql)};
	    });
}

} // namespace duckdb
