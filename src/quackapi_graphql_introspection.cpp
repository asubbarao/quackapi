#include "quackapi_graphql_execute.hpp"

#include "duckdb/common/exception.hpp"

namespace duckdb {

namespace {

//! Answers the fields of the spec's introspection types (section 4) from the schema itself.
class Introspector {
public:
	Introspector(const GraphqlSchema &schema_p, idx_t max_bytes_p) : schema(schema_p), max_bytes(max_bytes_p) {
	}

	string out;

	void Answer(const GraphqlSelected &selected) {
		if (selected.field->name == "__schema") {
			Object(selected, [&](const GraphqlSelected &field) { SchemaField(field); });
			return;
		}
		auto type = schema.Find(selected.Argument("name")->text);
		if (type) {
			TypeObject(selected, GraphqlTypeRef::Named(type->name));
		} else {
			out += "null";
		}
	}

private:
	void Object(const GraphqlSelected &selected, const std::function<void(const GraphqlSelected &)> &write) {
		// Types refer to each other in circles, so a short query can ask for a very long answer.
		if (out.size() > max_bytes) {
			throw GraphqlException("The answer is larger than this server allows.", selected.location,
			                       GRAPHQL_TOO_COMPLEX);
		}
		const char *separator = "";
		out += "{";
		for (auto &field : selected.selections) {
			out += separator;
			separator = ",";
			out += QuackapiQuoteJson(field.key) + ":";
			if (field.field->kind == GraphqlFieldKind::TYPENAME) {
				out += QuackapiQuoteJson(field.parent);
			} else {
				write(field);
			}
		}
		out += "}";
	}

	template <class T>
	void List(const vector<T> &items, const std::function<void(const T &)> &write) {
		out += "[";
		for (idx_t i = 0; i < items.size(); i++) {
			out += i ? "," : "";
			write(items[i]);
		}
		out += "]";
	}

	void Text(const string &text) {
		out += text.empty() ? "null" : QuackapiQuoteJson(text);
	}

	void SchemaField(const GraphqlSelected &selected) {
		auto &name = selected.field->name;
		if (name == "types") {
			List<GraphqlType>(schema.types,
			                  [&](const GraphqlType &type) { TypeObject(selected, GraphqlTypeRef::Named(type.name)); });
		} else if (name == "directives") {
			List<GraphqlDirectiveDefinition>(schema.directives, [&](const GraphqlDirectiveDefinition &directive) {
				Object(selected, [&](const GraphqlSelected &field) { DirectiveField(directive, field); });
			});
		} else if (name == "queryType" || (name == "mutationType" && schema.has_mutations)) {
			TypeObject(selected, GraphqlTypeRef::Named(name == "queryType" ? "Query" : "Mutation"));
		} else {
			out += "null";
		}
	}

	void TypeObject(const GraphqlSelected &selected, const GraphqlTypeRef &type) {
		Object(selected, [&](const GraphqlSelected &field) {
			if (type.non_null || type.IsList()) {
				WrapperField(type, field);
			} else {
				TypeField(schema.Get(type.name), field);
			}
		});
	}

	void WrapperField(const GraphqlTypeRef &type, const GraphqlSelected &selected) {
		auto &name = selected.field->name;
		if (name == "kind") {
			out += type.non_null ? "\"NON_NULL\"" : "\"LIST\"";
		} else if (name == "ofType") {
			TypeObject(selected, type.non_null ? type.Nullable() : type.item[0]);
		} else {
			out += "null";
		}
	}

	void TypeField(const GraphqlType &type, const GraphqlSelected &selected) {
		auto &name = selected.field->name;
		const bool is_object = type.kind == GraphqlTypeKind::OBJECT;
		if (name == "kind") {
			static const char *const KINDS[] = {"\"SCALAR\"", "\"OBJECT\"", "\"ENUM\"", "\"INPUT_OBJECT\""};
			out += KINDS[static_cast<uint8_t>(type.kind)];
		} else if (name == "name") {
			Text(type.name);
		} else if (name == "description") {
			Text(type.description);
		} else if (name == "fields" && is_object) {
			List<GraphqlField>(type.fields, [&](const GraphqlField &field) {
				Object(selected, [&](const GraphqlSelected &child) { FieldField(field, child); });
			});
		} else if (name == "interfaces" && is_object) {
			out += "[]";
		} else if (name == "enumValues" && type.kind == GraphqlTypeKind::ENUM) {
			List<GraphqlEnumValue>(type.values, [&](const GraphqlEnumValue &value) {
				Object(selected, [&](const GraphqlSelected &child) { NamedField(value.name, string(), child); });
			});
		} else if (name == "inputFields" && type.kind == GraphqlTypeKind::INPUT_OBJECT) {
			Inputs(type.inputs, selected);
		} else if (name == "isOneOf" && type.kind == GraphqlTypeKind::INPUT_OBJECT) {
			out += "false";
		} else {
			out += "null";
		}
	}

	void Inputs(const vector<GraphqlInput> &inputs, const GraphqlSelected &selected) {
		List<GraphqlInput>(inputs, [&](const GraphqlInput &input) {
			Object(selected, [&](const GraphqlSelected &child) {
				if (child.field->name == "type") {
					TypeObject(child, input.type);
				} else if (child.field->name == "defaultValue") {
					Text(input.default_value);
				} else {
					NamedField(input.name, input.description, child);
				}
			});
		});
	}

	void FieldField(const GraphqlField &field, const GraphqlSelected &selected) {
		if (selected.field->name == "args") {
			Inputs(field.arguments, selected);
		} else if (selected.field->name == "type") {
			TypeObject(selected, field.type);
		} else {
			NamedField(field.name, field.description, selected);
		}
	}

	void DirectiveField(const GraphqlDirectiveDefinition &directive, const GraphqlSelected &selected) {
		if (selected.field->name == "args") {
			Inputs(directive.arguments, selected);
		} else if (selected.field->name == "isRepeatable") {
			out += "false";
		} else if (selected.field->name == "locations") {
			List<string>(directive.locations, [&](const string &location) { Text(location); });
		} else {
			NamedField(directive.name, directive.description, selected);
		}
	}

	//! What fields, inputs, enum values and directives have in common.
	void NamedField(const string &name, const string &description, const GraphqlSelected &selected) {
		if (selected.field->name == "name") {
			Text(name);
		} else if (selected.field->name == "description") {
			Text(description);
		} else {
			out += selected.field->name == "isDeprecated" ? "false" : "null";
		}
	}

	const GraphqlSchema &schema;
	const idx_t max_bytes;
};

} // namespace

string GraphqlIntrospect(const GraphqlSchema &schema, const GraphqlSelected &selected, idx_t max_bytes) {
	Introspector introspector(schema, max_bytes);
	introspector.Answer(selected);
	return std::move(introspector.out);
}

} // namespace duckdb
