#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"

#include "quackapi_api_keys.hpp"
#include "quackapi_clause.hpp"
#include "quackapi_ddl.hpp"
#include "quackapi_edge.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"

namespace duckdb {

namespace {

//! CREATE [OR REPLACE] GROUP / DROP GROUP.
struct GroupStatement {
	static constexpr const char *FUNCTION = "quackapi_apply_group";

	bool drop = false;
	bool or_replace = false;
	QuackapiGroup group;

	string ToString() const {
		return (drop ? "DROP GROUP " : "CREATE GROUP ") + group.name;
	}
	string Apply(ClientContext &context);
};

//! WITH (prefix='/abs', auth=<name>, tags='csv', policy=<name>)
string ParseGroupOptions(string &rest, QuackapiGroup &group) {
	auto error = QuackapiConsumeOptions(rest, [&](const string &key, const string &value) -> string {
		if (key == "prefix") {
			group.prefix = value;
			return value.empty() || value[0] != '/' ? "GROUP prefix must start with '/'" : string();
		}
		if (key == "auth" || key == "require" || key == "require_auth") {
			group.require_auth = value;
		} else if (key == "scope") {
			auto literal = QuackapiQuoteLiteral(value);
			return QuackapiConsumeScopes(literal, group.require_scope);
		} else if (key == "tags") {
			group.tags = value;
		} else if (key == "cors") {
			group.cors = value;
			auto error = StringUtil::CIEquals(value, "none") ? string() : QuackapiCheckOrigins(value);
			return error.empty() ? error : "GROUP cors: " + error;
		} else if (key == "policy") {
			// Seam for future shared policy; stored, unused at request time in v1.
			group.policy = value;
		} else {
			return "Unknown GROUP option \"" + key + "\" — expected prefix, auth, scope, tags, cors, policy";
		}
		return string();
	});
	if (!error.empty()) {
		return error;
	}
	if (!rest.empty()) {
		return "Unexpected tokens after GROUP WITH (...)";
	}
	return group.prefix.empty() ? "CREATE GROUP requires prefix='/...'" : string();
}

//! PREFIX '/p' [TAGS 't'] [REQUIRE auth] [SCOPE '<scopes>']
string ParseGroupKeywords(string &rest, QuackapiGroup &group) {
	if (!QuackapiConsumeQuoted(rest, group.prefix)) {
		return "PREFIX expects a quoted path";
	}
	if (group.prefix.empty() || group.prefix[0] != '/') {
		return "GROUP prefix must start with '/'";
	}
	while (!rest.empty()) {
		if (QuackapiConsumeKeyword(rest, "TAGS")) {
			if (!QuackapiConsumeQuoted(rest, group.tags)) {
				return "TAGS expects a quoted string";
			}
		} else if (QuackapiConsumeKeyword(rest, "REQUIRE")) {
			group.require_auth = QuackapiConsumeToken(rest);
			if (group.require_auth.empty()) {
				return "REQUIRE expects an auth name";
			}
		} else if (QuackapiConsumeKeyword(rest, "SCOPE")) {
			auto error = QuackapiConsumeScopes(rest, group.require_scope);
			if (!error.empty()) {
				return error;
			}
		} else if (QuackapiConsumeKeyword(rest, "CORS")) {
			auto error = QuackapiParseCors(rest, group.cors);
			if (!error.empty()) {
				return error;
			}
		} else {
			return "Unexpected token in CREATE GROUP — expected TAGS, REQUIRE, SCOPE or CORS";
		}
	}
	return string();
}

//! Grammar:
//!   CREATE [OR REPLACE] [API] GROUP <name> WITH (
//!     prefix='/abs', [auth=<name>|require=<name>], [scope='<scopes>'], [tags='csv'], [cors='<origins>'],
//!     [policy=<name>]
//!   )
//!   DROP [API] GROUP <name>
//!
//! Also accepts positional-ish keywords without WITH for SPEC compatibility:
//!   CREATE API GROUP <name> PREFIX '/p' [TAGS 't'] [REQUIRE <auth>] [SCOPE '<scopes>'] [CORS '<origins>']
ParserExtensionParseResult GroupDdlParse(ParserExtensionInfo *, const string &query) {
	auto rest = QuackapiTrim(query);
	GroupStatement statement;
	auto &group = statement.group;
	if (QuackapiConsumePrefix(rest, "DROP API GROUP") || QuackapiConsumePrefix(rest, "DROP GROUP")) {
		if (!QuackapiIsSingleName(rest)) {
			return ParserExtensionParseResult("DROP GROUP expects a single group name");
		}
		statement.drop = true;
		group.name = rest;
		return QuackapiStatement<GroupStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiConsumeCreate(rest, "API GROUP", statement.or_replace) &&
	    !QuackapiConsumeCreate(rest, "GROUP", statement.or_replace)) {
		return ParserExtensionParseResult();
	}

	group.name = QuackapiConsumeToken(rest);
	string error;
	if (QuackapiConsumeKeyword(rest, "WITH")) {
		error = ParseGroupOptions(rest, group);
	} else if (QuackapiConsumeKeyword(rest, "PREFIX")) {
		error = ParseGroupKeywords(rest, group);
	} else {
		error = "CREATE GROUP requires WITH (prefix='...') or PREFIX '...'";
	}
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
	return QuackapiStatement<GroupStatement>::Parsed(std::move(statement));
}

string GroupStatement::Apply(ClientContext &context) {
	auto &state = QuackapiState::Get(*context.db);
	if (drop) {
		if (!state.DropGroup(group.name)) {
			throw InvalidInputException("Group \"%s\" does not exist", group.name);
		}
		return StringUtil::Format("Dropped group %s", group.name);
	}
	if (group.require_auth.empty() && !group.require_scope.empty()) {
		throw InvalidInputException("Group \"%s\": a scope needs an auth scheme too", group.name);
	}
	// With a segment after it, because that is how routes use it.
	QuackapiCheckPath(group.prefix + "/...");
	state.AddGroup(group, or_replace);
	return StringUtil::Format("Group %s: %s", group.name, group.prefix);
}

//! One row of quackapi_groups().
struct GroupEntry {
	QuackapiGroup group;
	//! Comma-separated names of the routes that joined this group.
	string members;
};

vector<GroupEntry> SnapshotGroupEntries(ClientContext &context, const vector<Value> &) {
	auto &state = QuackapiState::Get(*context.db);
	auto groups = state.SnapshotGroups();
	auto routes = state.SnapshotRoutes();
	vector<GroupEntry> entries;
	for (auto &group : groups) {
		vector<string> members;
		for (auto &route : routes) {
			if (route.group_name == group.name) {
				members.push_back(route.name);
			}
		}
		entries.push_back({group, StringUtil::Join(members, ",")});
	}
	return entries;
}

} // namespace

ParserExtension GroupDdlParserExtension() {
	return QuackapiStatement<GroupStatement>::Extension<GroupDdlParse>();
}

TableFunction GetQuackapiGroupsFunction() {
	return QuackapiListing<GroupEntry>::Function(
	    "quackapi_groups", {},
	    {{"name", LogicalType::VARCHAR},
	     {"prefix", LogicalType::VARCHAR},
	     {"require_auth", LogicalType::VARCHAR},
	     {"tags", LogicalType::VARCHAR},
	     {"members", LogicalType::VARCHAR},
	     {"require_scope", LogicalType::VARCHAR},
	     {"cors", LogicalType::VARCHAR}},
	    SnapshotGroupEntries, [](const GroupEntry &entry) -> vector<Value> {
		    return {Value(entry.group.name), Value(entry.group.prefix), Value(entry.group.require_auth),
		            Value(entry.group.tags), Value(entry.members),      Value(entry.group.require_scope),
		            Value(entry.group.cors)};
	    });
}

} // namespace duckdb
