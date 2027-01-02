#include "quackapi_graphql_operation.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "duckdb/common/string_util.hpp"

namespace duckdb {

namespace {

constexpr idx_t MAX_REPORTED_ERRORS = 20;
//! Counts fields each time a fragment repeats them, so a small document cannot expand into a huge one.
constexpr idx_t MAX_SELECTED_FIELDS = 5000;
//! Enough for the introspection queries of the usual tools, which nest about 14 levels.
constexpr idx_t MAX_INTROSPECTION_DEPTH = 25;
constexpr idx_t MAX_MERGE_DEPTH = 200;
constexpr idx_t MAX_FRAGMENT_DEPTH = 50;
//! Fields, uses of variables and values compared, over every operation of the document.
constexpr idx_t MAX_CHECKS = 200000;
//! Beside the variables that were sent, which may be used twice in full.
constexpr idx_t MAX_ARGUMENT_BYTES = idx_t(64) * 1024 * 1024;
constexpr double MAX_EXACT_DOUBLE = 9007199254740992.0;

string Quote(const string &text) {
	return "\"" + text + "\"";
}

GraphqlValue DefaultValue(const GraphqlInput &input) {
	GraphqlValue value;
	value.text = input.default_value;
	value.kind = StringUtil::CharacterIsDigit(value.text[0]) ? GraphqlValueKind::INT : GraphqlValueKind::BOOLEAN;
	return value;
}

//! JSON has one kind of number, so 3.0 is a whole number there.
bool IsWholeNumber(const GraphqlValue &value) {
	if (value.kind == GraphqlValueKind::INT) {
		return true;
	}
	if (value.kind != GraphqlValueKind::FLOAT || !value.from_json) {
		return false;
	}
	auto number = std::strtod(value.text.c_str(), nullptr);
	return std::abs(number) < MAX_EXACT_DOUBLE && number == std::floor(number);
}

string WholeNumberText(const GraphqlValue &value) {
	return value.kind == GraphqlValueKind::INT
	           ? value.text
	           : std::to_string(static_cast<int64_t>(std::strtod(value.text.c_str(), nullptr)));
}

bool FitsInt(const string &text) {
	// Anything longer than -2147483648 is out of range; strtoll takes the rest.
	if (text.size() > 11) {
		return false;
	}
	auto number = std::strtoll(text.c_str(), nullptr, 10);
	return number >= NumericLimits<int32_t>::Minimum() && number <= NumericLimits<int32_t>::Maximum();
}

idx_t SizeOf(const GraphqlValue &value) {
	idx_t size = sizeof(value) + value.text.size();
	for (auto &item : value.items) {
		size += SizeOf(item);
	}
	for (auto &field : value.fields) {
		size += field.first.size() + SizeOf(field.second);
	}
	return size;
}

//! What preparing one request may cost. Fragments and variables let a short document ask for a lot of it.
class PrepareBudget {
public:
	explicit PrepareBudget(const GraphqlValue &sent_variables)
	    : argument_bytes(MAX_ARGUMENT_BYTES + 2 * SizeOf(sent_variables)) {
	}

	void Check(GraphqlLocation location, idx_t count = 1) {
		if (count > checks) {
			throw GraphqlException("The document takes too long to check. Send fewer operations, or shorter ones.",
			                       location, GRAPHQL_TOO_COMPLEX);
		}
		checks -= count;
	}

	void Copy(GraphqlLocation location, idx_t bytes) {
		if (bytes > argument_bytes) {
			throw GraphqlException(
			    "The arguments of this query are too large, counting a variable each time it is used.", location,
			    GRAPHQL_TOO_COMPLEX);
		}
		argument_bytes -= bytes;
	}

private:
	idx_t checks = MAX_CHECKS;
	idx_t argument_bytes;
};

struct VariableUse {
	string name;
	//! What the place accepts. No name inside a JSON value, which accepts anything.
	GraphqlTypeRef type;
	bool place_has_default;
	GraphqlLocation location;
};

//! Checks a value against an input type, and reports each problem.
class ValueChecker {
public:
	ValueChecker(const GraphqlSchema &schema_p, const std::function<void(string, GraphqlLocation)> &report_p)
	    : schema(schema_p), report(report_p) {
	}

	//! Variables found in the value.
	vector<VariableUse> uses;

	void Check(const GraphqlValue &value, const GraphqlTypeRef &type, bool place_has_default = false,
	           const string &path = string()) {
		if (value.kind == GraphqlValueKind::VARIABLE) {
			uses.push_back({value.text, type, place_has_default, value.location});
			return;
		}
		if (value.IsNull()) {
			if (type.non_null) {
				Wrong(value, type, path);
			}
			return;
		}
		if (type.IsList()) {
			if (value.kind != GraphqlValueKind::LIST) {
				Check(value, type.item[0], false, path);
				return;
			}
			for (idx_t i = 0; i < value.items.size(); i++) {
				Check(value.items[i], type.item[0], false, path + "[" + std::to_string(i) + "]");
			}
			return;
		}
		auto &named = schema.Get(type.name);
		if (named.kind == GraphqlTypeKind::INPUT_OBJECT) {
			CheckObject(value, named, type, path);
		} else if (named.kind == GraphqlTypeKind::ENUM ? !IsEnumValue(value, named) : !IsScalar(value, named.name)) {
			Wrong(value, type, path);
		}
	}

private:
	void Wrong(const GraphqlValue &value, const GraphqlTypeRef &type, const string &path) {
		auto text = value.ToString();
		if (text.size() > 80) {
			text = "a longer value";
		}
		report("Expected value of type " + Quote(type.ToString()) + ", found " + text + At(path), value.location);
	}

	static string At(const string &path) {
		return path.empty() ? "." : " at " + Quote(path) + ".";
	}

	void CheckObject(const GraphqlValue &value, const GraphqlType &named, const GraphqlTypeRef &type,
	                 const string &path) {
		if (value.kind != GraphqlValueKind::OBJECT) {
			Wrong(value, type, path);
			return;
		}
		unordered_set<string> seen;
		for (auto &field : value.fields) {
			auto field_path = path.empty() ? field.first : path + "." + field.first;
			auto input = named.FindInput(field.first);
			if (!seen.insert(field.first).second) {
				report("There can be only one input field named " + Quote(field.first) + ".", field.second.location);
			} else if (!input) {
				report("Field " + Quote(field.first) + " is not defined by type " + Quote(named.name) + ".",
				       field.second.location);
			} else {
				Check(field.second, input->type, !input->default_value.empty(), field_path);
			}
		}
		for (auto &input : named.inputs) {
			if (input.type.non_null && input.default_value.empty() && !seen.count(input.name)) {
				report("Field " + Quote(named.name + "." + input.name) + " of required type " +
				           Quote(input.type.ToString()) + " was not provided" + At(path),
				       value.location);
			}
		}
	}

	static bool IsEnumValue(const GraphqlValue &value, const GraphqlType &named) {
		if (value.kind != (value.from_json ? GraphqlValueKind::STRING : GraphqlValueKind::ENUM)) {
			return false;
		}
		return std::any_of(named.values.begin(), named.values.end(),
		                   [&](const GraphqlEnumValue &entry) { return entry.name == value.text; });
	}

	bool IsScalar(const GraphqlValue &value, const string &name) {
		if (name == "JSON") {
			FindVariables(value);
			return true;
		}
		const bool is_number = value.kind == GraphqlValueKind::INT || value.kind == GraphqlValueKind::FLOAT;
		if (name == "Int") {
			return IsWholeNumber(value) && FitsInt(WholeNumberText(value));
		}
		if (name == "Float") {
			return is_number && std::isfinite(std::strtod(value.text.c_str(), nullptr));
		}
		if (name == "Boolean") {
			return value.kind == GraphqlValueKind::BOOLEAN;
		}
		// The numbers a client may be unable to write exactly can also be sent as text. The rest travel as text only.
		// Whether the text is a date, say, is checked against the column's own type later.
		return value.kind == GraphqlValueKind::STRING || (name == "BigInt" && IsWholeNumber(value)) ||
		       (name == "Decimal" && is_number);
	}

	void FindVariables(const GraphqlValue &value) {
		if (value.kind == GraphqlValueKind::VARIABLE) {
			uses.push_back({value.text, GraphqlTypeRef(), false, value.location});
		}
		for (auto &item : value.items) {
			FindVariables(item);
		}
		for (auto &field : value.fields) {
			FindVariables(field.second);
		}
	}

	const GraphqlSchema &schema;
	const std::function<void(string, GraphqlLocation)> &report;
};

class DocumentValidator {
public:
	DocumentValidator(const GraphqlSchema &schema_p, const GraphqlDocument &document_p, const GraphqlLimits &limits_p,
	                  PrepareBudget &budget_p)
	    : schema(schema_p), document(document_p), limits(limits_p), budget(budget_p),
	      report([this](string message, GraphqlLocation location) { Report(std::move(message), location); }) {
	}

	void Validate() {
		CheckNames();
		for (auto &fragment : document.fragments) {
			current = &uses[fragment.name];
			auto type = schema.Find(fragment.type_condition);
			CheckDirectives(fragment.directives, "FRAGMENT_DEFINITION");
			if (!type) {
				Report("Unknown type " + Quote(fragment.type_condition) + ".", fragment.location);
			} else if (type->kind != GraphqlTypeKind::OBJECT) {
				Report("Fragment " + Quote(fragment.name) + " cannot condition on non composite type " +
				           Quote(type->name) + ".",
				       fragment.location);
			} else {
				CheckSelections(*type, fragment.selections);
			}
		}
		CheckFragmentCycles();
		unordered_set<string> used_fragments;
		for (auto &operation : document.operations) {
			CheckOperation(operation, used_fragments);
		}
		for (auto &fragment : document.fragments) {
			if (!used_fragments.count(fragment.name)) {
				Report("Fragment " + Quote(fragment.name) + " is never used.", fragment.location);
			}
		}
		if (!errors.empty()) {
			throw GraphqlException(std::move(errors));
		}
	}

private:
	//! What one definition refers to.
	struct Uses {
		vector<VariableUse> variables;
		vector<const GraphqlSelection *> fragments;
	};

	void Report(string message, GraphqlLocation location) {
		if (errors.size() < MAX_REPORTED_ERRORS) {
			errors.push_back({std::move(message), location, string(), GRAPHQL_VALIDATION_FAILED});
		}
	}

	void CheckNames() {
		if (document.operations.empty()) {
			Report("The document has no operation.", document.fragments[0].location);
		}
		unordered_set<string> names;
		for (auto &operation : document.operations) {
			if (operation.name.empty()) {
				if (document.operations.size() > 1) {
					Report("This anonymous operation must be the only defined operation.", operation.location);
				}
			} else if (!names.insert(operation.name).second) {
				Report("There can be only one operation named " + Quote(operation.name) + ".", operation.location);
			}
		}
		names.clear();
		for (auto &fragment : document.fragments) {
			if (!names.insert(fragment.name).second) {
				Report("There can be only one fragment named " + Quote(fragment.name) + ".", fragment.location);
			}
		}
	}

	void CheckOperation(const GraphqlDefinition &operation, unordered_set<string> &used_fragments) {
		Uses operation_uses;
		current = &operation_uses;
		CheckVariableDefinitions(operation);
		CheckDirectives(operation.directives, StringUtil::Upper(operation.kind).c_str());
		auto root = schema.Root(operation.kind);
		if (root) {
			CheckSelections(*root, operation.selections);
		} else {
			Report("This API has no " + operation.kind + " fields.", operation.location);
		}
		// Variables belong to the operation, wherever in its fragments they are used.
		unordered_set<string> reached;
		vector<const Uses *> todo {&operation_uses};
		unordered_set<string> used_variables;
		while (!todo.empty()) {
			auto next = todo.back();
			todo.pop_back();
			for (auto &use : next->variables) {
				budget.Check(use.location);
				CheckVariableUse(operation, use);
				used_variables.insert(use.name);
			}
			for (auto spread : next->fragments) {
				budget.Check(spread->location);
				if (reached.insert(spread->name).second) {
					todo.push_back(&uses[spread->name]);
				}
			}
		}
		used_fragments.insert(reached.begin(), reached.end());
		for (auto &variable : operation.variables) {
			if (!used_variables.count(variable.name)) {
				Report("Variable " + Quote("$" + variable.name) + " is never used.", variable.location);
			}
		}
	}

	void CheckVariableDefinitions(const GraphqlDefinition &operation) {
		unordered_set<string> names;
		for (auto &variable : operation.variables) {
			if (!names.insert(variable.name).second) {
				Report("There can be only one variable named " + Quote("$" + variable.name) + ".", variable.location);
			}
			CheckDirectives(variable.directives, "VARIABLE_DEFINITION");
			auto type = schema.Find(variable.type.BaseName());
			if (!type) {
				Report("Unknown type " + Quote(variable.type.BaseName()) + ".", variable.location);
			} else if (type->kind == GraphqlTypeKind::OBJECT) {
				Report("Variable " + Quote("$" + variable.name) + " cannot be non-input type " +
				           Quote(variable.type.ToString()) + ".",
				       variable.location);
			} else if (variable.has_default) {
				ValueChecker(schema, report).Check(variable.default_value, variable.type);
			}
		}
	}

	void CheckVariableUse(const GraphqlDefinition &operation, const VariableUse &use) {
		auto variable = std::find_if(operation.variables.begin(), operation.variables.end(),
		                             [&](const GraphqlVariable &entry) { return entry.name == use.name; });
		if (variable == operation.variables.end()) {
			Report("Variable " + Quote("$" + use.name) + " is not defined" +
			           (operation.name.empty() ? "." : " by operation " + Quote(operation.name) + "."),
			       use.location);
			return;
		}
		if (use.type.BaseName().empty()) {
			return;
		}
		auto place = use.type;
		if (place.non_null && !variable->type.non_null &&
		    (use.place_has_default || (variable->has_default && !variable->default_value.IsNull()))) {
			place.non_null = false;
		}
		if (!Accepts(place, variable->type)) {
			Report("Variable " + Quote("$" + use.name) + " of type " + Quote(variable->type.ToString()) +
			           " used in position expecting type " + Quote(use.type.ToString()) + ".",
			       use.location);
		}
	}

	static bool Accepts(const GraphqlTypeRef &place, const GraphqlTypeRef &type) {
		if ((place.non_null && !type.non_null) || place.IsList() != type.IsList()) {
			return false;
		}
		return place.IsList() ? Accepts(place.item[0], type.item[0]) : place.name == type.name;
	}

	//! Before anything follows a spread, because what does so recurses.
	void CheckFragmentCycles() {
		unordered_map<string, idx_t> depths;
		for (auto &fragment : document.fragments) {
			vector<string> path;
			FragmentDepth(fragment.name, path, depths);
		}
	}

	//! How many fragments are inside one another from this one on.
	idx_t FragmentDepth(const string &name, vector<string> &path, unordered_map<string, idx_t> &depths) {
		auto known = depths.find(name);
		if (known != depths.end()) {
			return known->second;
		}
		path.push_back(name);
		idx_t depth = 1;
		for (auto spread : uses[name].fragments) {
			if (std::find(path.begin(), path.end(), spread->name) != path.end()) {
				Report("Cannot spread fragment " + Quote(spread->name) + " within itself.", spread->location);
			} else if (path.size() < MAX_FRAGMENT_DEPTH) {
				depth = MaxValue(depth, FragmentDepth(spread->name, path, depths) + 1);
			} else {
				depth = MAX_FRAGMENT_DEPTH + 1;
			}
			if (depth > MAX_FRAGMENT_DEPTH) {
				throw GraphqlException("Fragments may be nested " + std::to_string(MAX_FRAGMENT_DEPTH) + " deep.",
				                       spread->location, GRAPHQL_TOO_COMPLEX);
			}
		}
		path.pop_back();
		return depths[name] = depth;
	}

	void CheckSelections(const GraphqlType &type, const vector<GraphqlSelection> &selections) {
		for (auto &selection : selections) {
			switch (selection.kind) {
			case GraphqlSelectionKind::FIELD:
				CheckField(type, selection);
				break;
			case GraphqlSelectionKind::FRAGMENT_SPREAD: {
				CheckDirectives(selection.directives, "FRAGMENT_SPREAD");
				auto fragment = document.FindFragment(selection.name);
				if (!fragment) {
					Report("Unknown fragment " + Quote(selection.name) + ".", selection.location);
					break;
				}
				current->fragments.push_back(&selection);
				CheckFragmentFits(type, fragment->type_condition, selection);
				break;
			}
			case GraphqlSelectionKind::INLINE_FRAGMENT:
				CheckDirectives(selection.directives, "INLINE_FRAGMENT");
				if (selection.type_condition.empty() || CheckFragmentFits(type, selection.type_condition, selection)) {
					CheckSelections(type, selection.selections);
				}
				break;
			}
		}
	}

	//! There are no interfaces and unions, so a fragment fits its own type only.
	bool CheckFragmentFits(const GraphqlType &type, const string &condition, const GraphqlSelection &selection) {
		if (condition == type.name) {
			return true;
		}
		if (!schema.Find(condition)) {
			// Reported once, where the fragment is defined.
			if (selection.kind == GraphqlSelectionKind::INLINE_FRAGMENT) {
				Report("Unknown type " + Quote(condition) + ".", selection.location);
			}
			return false;
		}
		Report("Fragment " + (selection.name.empty() ? string() : Quote(selection.name) + " ") +
		           "cannot be spread here as objects of type " + Quote(type.name) + " can never be of type " +
		           Quote(condition) + ".",
		       selection.location);
		return false;
	}

	string Suggestion(const GraphqlType &type, const string &name) const {
		if (!limits.introspection) {
			return string();
		}
		idx_t best = 3;
		string result;
		for (auto &field : type.fields) {
			auto distance = StringUtil::LevenshteinDistance(field.name, name);
			if (distance < best && distance < name.size()) {
				best = distance;
				result = " Did you mean " + Quote(field.name) + "?";
			}
		}
		return result;
	}

	void CheckField(const GraphqlType &type, const GraphqlSelection &selection) {
		CheckDirectives(selection.directives, "FIELD");
		auto field = schema.FindField(type, selection.name);
		if (!field) {
			Report("Cannot query field " + Quote(selection.name) + " on type " + Quote(type.name) + "." +
			           Suggestion(type, selection.name),
			       selection.location);
			return;
		}
		CheckArguments(field->arguments, selection.arguments, "field " + Quote(type.name + "." + field->name),
		               selection.location);
		auto &answer = schema.Get(field->type.BaseName());
		if (answer.kind != GraphqlTypeKind::OBJECT) {
			if (selection.has_selections) {
				Report("Field " + Quote(field->name) + " must not have a selection since type " +
				           Quote(field->type.ToString()) + " has no subfields.",
				       selection.location);
			}
		} else if (!selection.has_selections) {
			Report("Field " + Quote(field->name) + " of type " + Quote(field->type.ToString()) +
			           " must have a selection of subfields. Did you mean " + Quote(field->name + " { ... }") + "?",
			       selection.location);
		} else {
			CheckSelections(answer, selection.selections);
		}
	}

	void CheckArguments(const vector<GraphqlInput> &definitions, const vector<GraphqlArgument> &arguments,
	                    const string &owner, GraphqlLocation location) {
		unordered_set<string> seen;
		for (auto &argument : arguments) {
			auto definition = std::find_if(definitions.begin(), definitions.end(),
			                               [&](const GraphqlInput &input) { return input.name == argument.name; });
			if (!seen.insert(argument.name).second) {
				Report("There can be only one argument named " + Quote(argument.name) + ".", argument.location);
			} else if (definition == definitions.end()) {
				Report("Unknown argument " + Quote(argument.name) + " on " + owner + ".", argument.location);
			} else {
				ValueChecker checker(schema, report);
				checker.Check(argument.value, definition->type, !definition->default_value.empty());
				current->variables.insert(current->variables.end(), checker.uses.begin(), checker.uses.end());
			}
		}
		for (auto &definition : definitions) {
			if (definition.type.non_null && definition.default_value.empty() && !seen.count(definition.name)) {
				Report("Argument " + Quote(definition.name) + " of type " + Quote(definition.type.ToString()) +
				           " is required on " + owner + ", but it was not provided.",
				       location);
			}
		}
	}

	void CheckDirectives(const vector<GraphqlDirective> &directives, const char *location) {
		unordered_set<string> seen;
		for (auto &directive : directives) {
			auto definition =
			    std::find_if(schema.directives.begin(), schema.directives.end(),
			                 [&](const GraphqlDirectiveDefinition &entry) { return entry.name == directive.name; });
			auto name = Quote("@" + directive.name);
			if (definition == schema.directives.end()) {
				Report("Unknown directive " + name + ".", directive.location);
				continue;
			}
			auto &places = definition->locations;
			if (std::find(places.begin(), places.end(), location) == places.end()) {
				Report("Directive " + name + " may not be used on " + location + ".", directive.location);
			}
			if (!seen.insert(directive.name).second) {
				Report("The directive " + name + " can only be used once at this location.", directive.location);
			}
			CheckArguments(definition->arguments, directive.arguments, "directive " + name, directive.location);
		}
	}

	const GraphqlSchema &schema;
	const GraphqlDocument &document;
	const GraphqlLimits &limits;
	PrepareBudget &budget;
	const std::function<void(string, GraphqlLocation)> report;
	vector<GraphqlError> errors;
	unordered_map<string, Uses> uses;
	//! Of the definition being checked.
	Uses *current = nullptr;
};

class FieldCollector {
public:
	FieldCollector(const GraphqlSchema &schema_p, const GraphqlDocument &document_p, const GraphqlLimits &limits_p,
	               PrepareBudget &budget_p, const unordered_map<string, GraphqlValue> *variables_p)
	    : schema(schema_p), document(document_p), limits(limits_p), budget(budget_p), variables(variables_p) {
	}

	//! Without variables: only checks that fields with the same response key can be merged, whatever @skip says.
	vector<GraphqlSelected> Collect(const GraphqlType &type, const vector<GraphqlSelection> &selections) {
		return Collect(type, {&selections}, 1, false);
	}

private:
	struct Group {
		const GraphqlField *field;
		vector<const GraphqlSelection *> selections;
	};
	struct Groups {
		vector<Group> list;
		unordered_map<string, idx_t> by_key;
		unordered_set<string> fragments;
	};

	vector<GraphqlSelected> Collect(const GraphqlType &type, const vector<const vector<GraphqlSelection> *> &sets,
	                                idx_t depth, bool in_introspection) {
		Groups groups;
		for (auto set : sets) {
			AddSelections(type, *set, groups);
		}
		vector<GraphqlSelected> result;
		for (auto &group : groups.list) {
			auto &first = *group.selections[0];
			const bool introspection = in_introspection || group.field->kind == GraphqlFieldKind::INTROSPECTION;
			CheckDepth(first, depth, introspection);
			GraphqlSelected selected;
			selected.key = first.ResponseKey();
			selected.field = group.field;
			selected.parent = type.name;
			selected.location = first.location;
			if (variables) {
				selected.arguments = CoerceArguments(group.field->arguments, first.arguments, first.location);
			}
			vector<const vector<GraphqlSelection> *> children;
			for (auto selection : group.selections) {
				if (selection->has_selections) {
					children.push_back(&selection->selections);
				}
			}
			if (!children.empty()) {
				selected.selections =
				    Collect(schema.Get(group.field->type.BaseName()), children, depth + 1, introspection);
			}
			result.push_back(std::move(selected));
		}
		return result;
	}

	void CheckDepth(const GraphqlSelection &selection, idx_t depth, bool introspection) const {
		idx_t limit = !variables ? MAX_MERGE_DEPTH : introspection ? MAX_INTROSPECTION_DEPTH : limits.max_depth;
		if (depth > limit) {
			throw GraphqlException("Fields may be nested " + std::to_string(limit) + " levels deep here.",
			                       selection.location, GRAPHQL_TOO_COMPLEX);
		}
		if (introspection && !limits.introspection && variables) {
			throw GraphqlException("Introspection is switched off for this API.", selection.location,
			                       GRAPHQL_VALIDATION_FAILED);
		}
	}

	void AddSelections(const GraphqlType &type, const vector<GraphqlSelection> &selections, Groups &groups) {
		for (auto &selection : selections) {
			budget.Check(selection.location);
			if (++visited > MAX_SELECTED_FIELDS) {
				throw GraphqlException("The query selects more than " + std::to_string(MAX_SELECTED_FIELDS) +
				                           " fields, counting fragments each time they are used.",
				                       selection.location, GRAPHQL_TOO_COMPLEX);
			}
			if (variables && !IsIncluded(selection.directives)) {
				continue;
			}
			if (selection.kind == GraphqlSelectionKind::INLINE_FRAGMENT) {
				AddSelections(type, selection.selections, groups);
			} else if (selection.kind == GraphqlSelectionKind::FRAGMENT_SPREAD) {
				if (groups.fragments.insert(selection.name).second) {
					AddSelections(type, document.FindFragment(selection.name)->selections, groups);
				}
			} else {
				AddField(type, selection, groups);
			}
		}
	}

	void AddField(const GraphqlType &type, const GraphqlSelection &selection, Groups &groups) {
		auto &key = selection.ResponseKey();
		auto entry = groups.by_key.emplace(key, groups.list.size());
		if (entry.second) {
			groups.list.push_back({schema.FindField(type, selection.name), {}});
		}
		auto &group = groups.list[entry.first->second];
		group.selections.push_back(&selection);
		auto &first = *group.selections[0];
		string conflict;
		if (first.name != selection.name) {
			conflict = Quote(first.name) + " and " + Quote(selection.name) + " are different fields";
		} else if (!SameArguments(first.arguments, selection.arguments)) {
			conflict = "they have differing arguments";
		}
		if (!conflict.empty()) {
			throw GraphqlException("Fields " + Quote(key) + " conflict because " + conflict +
			                           ". Use different aliases on the fields to fetch both if this was intentional.",
			                       selection.location, GRAPHQL_VALIDATION_FAILED);
		}
	}

	bool SameValue(const GraphqlValue &a, const GraphqlValue &b) const {
		budget.Check(b.location);
		if (a.kind != b.kind || a.text != b.text || a.items.size() != b.items.size() ||
		    a.fields.size() != b.fields.size()) {
			return false;
		}
		for (idx_t i = 0; i < a.items.size(); i++) {
			if (!SameValue(a.items[i], b.items[i])) {
				return false;
			}
		}
		for (idx_t i = 0; i < a.fields.size(); i++) {
			auto &field = a.fields[i];
			auto other = &b.fields[i].second;
			if (b.fields[i].first != field.first) {
				budget.Check(b.location, b.fields.size());
				other = b.Find(field.first);
			}
			if (!other || !SameValue(field.second, *other)) {
				return false;
			}
		}
		return true;
	}

	bool SameArguments(const vector<GraphqlArgument> &a, const vector<GraphqlArgument> &b) const {
		return a.size() == b.size() && std::all_of(a.begin(), a.end(), [&](const GraphqlArgument &argument) {
			       return std::any_of(b.begin(), b.end(), [&](const GraphqlArgument &other) {
				       return other.name == argument.name && SameValue(argument.value, other.value);
			       });
		       });
	}

	bool IsIncluded(const vector<GraphqlDirective> &directives) const {
		for (auto &directive : directives) {
			auto &definition = directive.name == "skip" ? schema.directives[1] : schema.directives[0];
			auto arguments = CoerceArguments(definition.arguments, directive.arguments, directive.location);
			if ((arguments[0].second.text == "true") == (directive.name == "skip")) {
				return false;
			}
		}
		return true;
	}

	vector<std::pair<string, GraphqlValue>> CoerceArguments(const vector<GraphqlInput> &definitions,
	                                                        const vector<GraphqlArgument> &arguments,
	                                                        GraphqlLocation location) const {
		vector<std::pair<string, GraphqlValue>> result;
		for (auto &definition : definitions) {
			auto argument = std::find_if(arguments.begin(), arguments.end(),
			                             [&](const GraphqlArgument &entry) { return entry.name == definition.name; });
			GraphqlValue value;
			if (argument != arguments.end() && Coerce(argument->value, definition.type, value)) {
				result.emplace_back(definition.name, std::move(value));
			} else if (!definition.default_value.empty()) {
				result.emplace_back(definition.name, DefaultValue(definition));
			} else if (definition.type.non_null) {
				throw GraphqlException("Argument " + Quote(definition.name) + " of required type " +
				                           Quote(definition.type.ToString()) + " was not provided.",
				                       location, GRAPHQL_BAD_USER_INPUT);
			}
		}
		return result;
	}

public:
	//! Replace variables and wrap single values where a list is due. The value has been checked against the type. False
	//! when it is a variable without a value, which counts as not sent.
	bool Coerce(const GraphqlValue &value, const GraphqlTypeRef &type, GraphqlValue &result) const {
		if (value.kind == GraphqlValueKind::VARIABLE) {
			auto variable = variables->find(value.text);
			if (variable == variables->end()) {
				return false;
			}
			budget.Copy(value.location, SizeOf(variable->second));
			result = variable->second;
			result.location = value.location;
			if (result.IsNull() && type.non_null) {
				throw GraphqlException("Variable " + Quote("$" + value.text) + " must not be null here.",
				                       value.location, GRAPHQL_BAD_USER_INPUT);
			}
			return true;
		}
		// Without the contents, which are coerced one by one.
		budget.Copy(value.location, sizeof(value) + value.text.size());
		result.kind = value.kind;
		result.text = value.text;
		result.location = value.location;
		result.from_json = value.from_json;
		if (value.IsNull()) {
			return true;
		}
		if (type.IsList()) {
			vector<GraphqlValue> items;
			const bool is_list = value.kind == GraphqlValueKind::LIST;
			for (idx_t i = 0; i < (is_list ? value.items.size() : 1); i++) {
				GraphqlValue item;
				auto &source = is_list ? value.items[i] : value;
				if (!Coerce(source, type.item[0], item) && type.item[0].non_null) {
					throw GraphqlException("A list item must not be null.", source.location, GRAPHQL_BAD_USER_INPUT);
				}
				items.push_back(std::move(item));
			}
			result = GraphqlValue();
			result.kind = GraphqlValueKind::LIST;
			result.location = value.location;
			result.items = std::move(items);
			return true;
		}
		auto named = schema.Find(type.name);
		if (named->kind == GraphqlTypeKind::INPUT_OBJECT || named->name == "JSON") {
			CoerceContents(value, *named, result);
		} else if (value.kind == GraphqlValueKind::FLOAT && (named->name == "Int" || named->name == "BigInt")) {
			result.kind = GraphqlValueKind::INT;
			result.text = WholeNumberText(value);
		}
		return true;
	}

private:
	void CoerceContents(const GraphqlValue &value, const GraphqlType &named, GraphqlValue &result) const {
		static const GraphqlTypeRef ANYTHING = GraphqlTypeRef::Named("JSON");
		for (auto &item : value.items) {
			result.items.emplace_back();
			Coerce(item, ANYTHING, result.items.back());
		}
		for (auto &field : value.fields) {
			auto input = named.FindInput(field.first);
			auto &type = input ? input->type : ANYTHING;
			GraphqlValue entry;
			if (Coerce(field.second, type, entry)) {
				result.fields.emplace_back(field.first, std::move(entry));
			} else if (type.non_null) {
				throw GraphqlException("Field " + Quote(field.first) + " of required type " + Quote(type.ToString()) +
				                           " was not provided.",
				                       field.second.location, GRAPHQL_BAD_USER_INPUT);
			}
		}
	}

	const GraphqlSchema &schema;
	const GraphqlDocument &document;
	const GraphqlLimits &limits;
	PrepareBudget &budget;
	const unordered_map<string, GraphqlValue> *variables;
	idx_t visited = 0;
};

const GraphqlDefinition &PickOperation(const GraphqlDocument &document, const string &name) {
	if (name.empty()) {
		if (document.operations.size() > 1) {
			throw GraphqlException("Must provide operation name if query contains multiple operations.",
			                       GraphqlLocation(), GRAPHQL_BAD_USER_INPUT);
		}
		return document.operations[0];
	}
	for (auto &operation : document.operations) {
		if (operation.name == name) {
			return operation;
		}
	}
	throw GraphqlException("Unknown operation named " + Quote(name) + ".", GraphqlLocation(), GRAPHQL_BAD_USER_INPUT);
}

unordered_map<string, GraphqlValue> CoerceVariables(const GraphqlSchema &schema, const FieldCollector &collector,
                                                    const GraphqlDefinition &operation, const GraphqlValue &sent) {
	unordered_map<string, GraphqlValue> result;
	vector<GraphqlError> errors;
	unordered_map<string, const GraphqlValue *> values;
	for (auto &variable : operation.variables) {
		values[variable.name] = nullptr;
	}
	for (auto &field : sent.fields) {
		auto entry = values.find(field.first);
		if (entry != values.end() && !entry->second) {
			entry->second = &field.second;
		}
	}
	for (auto &variable : operation.variables) {
		auto name = Quote("$" + variable.name);
		auto value = values[variable.name];
		if (!value) {
			if (variable.has_default) {
				collector.Coerce(variable.default_value, variable.type, result[variable.name]);
			} else if (variable.type.non_null) {
				errors.push_back(
				    {"Variable " + name + " of required type " + Quote(variable.type.ToString()) + " was not provided.",
				     variable.location, string(), GRAPHQL_BAD_USER_INPUT});
			}
			continue;
		}
		const std::function<void(string, GraphqlLocation)> report = [&](string message, GraphqlLocation) {
			if (errors.size() < MAX_REPORTED_ERRORS) {
				errors.push_back({"Variable " + name + " got an invalid value. " + message, variable.location, string(),
				                  GRAPHQL_BAD_USER_INPUT});
			}
		};
		const auto errors_before = errors.size();
		ValueChecker(schema, report).Check(*value, variable.type);
		if (errors.size() == errors_before && errors.size() < MAX_REPORTED_ERRORS) {
			collector.Coerce(*value, variable.type, result[variable.name]);
		}
	}
	if (!errors.empty()) {
		throw GraphqlException(std::move(errors));
	}
	return result;
}

} // namespace

const GraphqlValue *GraphqlSelected::Argument(const string &name) const {
	for (auto &argument : arguments) {
		if (argument.first == name) {
			return &argument.second;
		}
	}
	return nullptr;
}

GraphqlOperation GraphqlPrepareOperation(const GraphqlSchema &schema, const GraphqlDocument &document,
                                         const string &operation_name, const GraphqlValue &sent_variables,
                                         const GraphqlLimits &limits) {
	PrepareBudget budget(sent_variables);
	DocumentValidator(schema, document, limits, budget).Validate();
	for (auto &definition : document.operations) {
		FieldCollector(schema, document, limits, budget, nullptr)
		    .Collect(*schema.Root(definition.kind), definition.selections);
	}
	auto &definition = PickOperation(document, operation_name);
	unordered_map<string, GraphqlValue> variables;
	FieldCollector collector(schema, document, limits, budget, &variables);
	variables = CoerceVariables(schema, collector, definition, sent_variables);
	GraphqlOperation operation;
	operation.is_mutation = definition.kind == "mutation";
	operation.fields = collector.Collect(*schema.Root(definition.kind), definition.selections);
	return operation;
}

} // namespace duckdb
