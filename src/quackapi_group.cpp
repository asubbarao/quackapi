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

const string &OwnOr(const string &own, const string &group) {
	return own.empty() ? group : own;
}

//! With another sign-in than the group's, a member does not take the group's scopes: they belong to other credentials.
string MemberScope(const QuackapiGroup &group, const string &require_auth, const QuackapiMemberAccess &own) {
	return StringUtil::CIEquals(require_auth, group.require_auth)
	           ? QuackapiNormalizeScopes(own.require_scope + " " + group.require_scope)
	           : own.require_scope;
}

template <class MEMBER>
void Join(QuackapiState &state, MEMBER &member) {
	QuackapiGroup group;
	if (!state.GetGroup(member.group_name, group)) {
		throw InvalidInputException("Group \"%s\" does not exist", member.group_name);
	}
	member.group_name = group.name;
	QuackapiApplyGroup(group, member);
}

} // namespace

void QuackapiApplyGroup(const QuackapiGroup &group, QuackapiRoute &route) {
	auto &own = route.own;
	route.pattern = QuackapiJoinGroupPrefix(group.prefix, own.path);
	route.require_auth = OwnOr(own.require_auth, group.require_auth);
	route.require_scope = MemberScope(group, route.require_auth, own);
	route.docs.tags = OwnOr(own.tags, group.tags);
	route.cors = OwnOr(own.cors, group.cors);
	// policy seam: group.policy reserved for future shared policy; unused in v1.
}

void QuackapiApplyGroup(const QuackapiGroup &group, QuackapiStream &stream) {
	auto &own = stream.own;
	stream.pattern = QuackapiJoinGroupPrefix(group.prefix, own.path);
	stream.require_auth = OwnOr(own.require_auth, group.require_auth);
	stream.require_scope = MemberScope(group, stream.require_auth, own);
	stream.cors = OwnOr(own.cors, group.cors);
}

void QuackapiApplyGroup(const QuackapiGroup &group, QuackapiStaticFolder &folder) {
	auto &own = folder.own;
	auto prefix = group.prefix;
	while (!prefix.empty() && prefix.back() == '/') {
		prefix.pop_back();
	}
	folder.prefix = own.path == "/" && !prefix.empty() ? prefix : prefix + own.path;
	folder.require_auth = OwnOr(own.require_auth, group.require_auth);
	folder.require_scope = QuackapiNormalizeScopes(own.require_scope + " " + group.require_scope);
}

void QuackapiJoinGroup(QuackapiState &state, QuackapiRoute &route) {
	route.own = {route.pattern, route.require_auth, route.require_scope, route.cors, route.docs.tags};
	Join(state, route);
}

void QuackapiJoinGroup(QuackapiState &state, QuackapiStream &stream) {
	stream.own = {stream.pattern, stream.require_auth, stream.require_scope, stream.cors, string()};
	Join(state, stream);
}

void QuackapiJoinGroup(QuackapiState &state, QuackapiStaticFolder &folder) {
	folder.own = {folder.prefix, folder.require_auth, folder.require_scope, string(), string()};
	Join(state, folder);
}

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
			if (!group.require_auth.empty()) {
				return "auth specified more than once";
			}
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
	QuackapiClausesSeen seen;
	while (!rest.empty()) {
		auto repeated = seen.Repeats(rest);
		if (!repeated.empty()) {
			return repeated;
		}
		if (QuackapiConsumeKeyword(rest, "TAGS")) {
			if (!QuackapiConsumeQuoted(rest, group.tags)) {
				return "TAGS expects a quoted string";
			}
		} else if (QuackapiConsumeKeyword(rest, "REQUIRE")) {
			auto error = QuackapiConsumeName(rest, "REQUIRE", group.require_auth);
			if (!error.empty()) {
				return error;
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
		auto error = QuackapiConsumeLastName(rest, "DROP GROUP", group.name);
		if (!error.empty()) {
			return ParserExtensionParseResult(error);
		}
		statement.drop = true;
		return QuackapiStatement<GroupStatement>::Parsed(std::move(statement));
	}
	if (!QuackapiConsumeCreate(rest, "API GROUP", statement.or_replace) &&
	    !QuackapiConsumeCreate(rest, "GROUP", statement.or_replace)) {
		return ParserExtensionParseResult();
	}

	auto error = QuackapiConsumeName(rest, "CREATE GROUP", group.name);
	if (!error.empty()) {
		return ParserExtensionParseResult(error);
	}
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
		auto members = state.GroupMembers(group.name);
		if (!state.DropGroup(group.name)) {
			throw InvalidInputException("Group \"%s\" does not exist", group.name);
		}
		return StringUtil::Format("Dropped group %s", group.name) +
		       (members.empty() ? "" : ". What was in it keeps its path and sign-in: " + QuackapiJoinNames(members));
	}
	if (group.require_auth.empty() && !group.require_scope.empty()) {
		throw InvalidInputException("Group \"%s\": a scope needs an auth scheme too", group.name);
	}
	// With a segment after it, because that is how routes use it.
	QuackapiCheckPath(group.prefix + "/...");
	state.AddGroup(*context.db, group, or_replace);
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
			if (StringUtil::CIEquals(route.group_name, group.name)) {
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
