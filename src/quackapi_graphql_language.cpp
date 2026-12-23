#include "quackapi_graphql_language.hpp"

#include "duckdb/common/string_util.hpp"

#include "quackapi_util.hpp"

namespace duckdb {

namespace {

//! Guards the parser's own recursion. The limits on a query's depth and cost come later and are much lower.
constexpr idx_t MAX_NESTING = 200;

bool IsNameStart(char c) {
	return StringUtil::CharacterIsAlpha(c) || c == '_';
}

bool IsNameContinue(char c) {
	return IsNameStart(c) || StringUtil::CharacterIsDigit(c);
}

enum class TokenKind : uint8_t { END, PUNCTUATOR, NAME, INT, FLOAT, STRING };

struct Token {
	TokenKind kind = TokenKind::END;
	string text;
	GraphqlLocation location;

	string Describe() const {
		switch (kind) {
		case TokenKind::END:
			return "end of document";
		case TokenKind::STRING:
			return "a string";
		default:
			return "\"" + text + "\"";
		}
	}
};

class Lexer {
public:
	explicit Lexer(const string &text_p) : text(text_p) {
		if (StringUtil::StartsWith(text, "\xEF\xBB\xBF")) {
			position = line_start = 3;
		}
	}

	Token Next() {
		SkipIgnored();
		Token token;
		token.location = Here();
		if (position >= text.size()) {
			return token;
		}
		auto c = text[position];
		if (IsNameStart(c)) {
			token.kind = TokenKind::NAME;
			token.text = TakeWhile(IsNameContinue);
		} else if (c == '-' || StringUtil::CharacterIsDigit(c)) {
			ReadNumber(token);
		} else if (c == '"') {
			token.kind = TokenKind::STRING;
			token.text = text.compare(position, 3, "\"\"\"") == 0 ? ReadBlockString() : ReadString();
		} else if (text.compare(position, 3, "...") == 0) {
			token.kind = TokenKind::PUNCTUATOR;
			token.text = "...";
			position += 3;
		} else if (string("!$&():=@[]{}|").find(c) != string::npos) {
			token.kind = TokenKind::PUNCTUATOR;
			token.text = string(1, c);
			position++;
		} else {
			Fail("Unexpected character");
		}
		return token;
	}

private:
	GraphqlLocation Here() const {
		GraphqlLocation location;
		location.line = line;
		location.column = UnsafeNumericCast<uint32_t>(position - line_start + 1);
		return location;
	}

	[[noreturn]] void Fail(const string &message) const {
		throw GraphqlException("Syntax Error: " + message, Here(), GRAPHQL_PARSE_FAILED);
	}

	char Peek(idx_t offset = 0) const {
		return position + offset < text.size() ? text[position + offset] : '\0';
	}

	string TakeWhile(bool (*accept)(char)) {
		auto start = position;
		while (position < text.size() && accept(text[position])) {
			position++;
		}
		return text.substr(start, position - start);
	}

	//! At a line break. \r\n is one.
	void TakeLineBreak() {
		position += Peek() == '\r' && Peek(1) == '\n' ? 2 : 1;
		line++;
		line_start = position;
	}

	void SkipIgnored() {
		while (position < text.size()) {
			auto c = text[position];
			if (c == '\n' || c == '\r') {
				TakeLineBreak();
			} else if (c == ' ' || c == '\t' || c == ',') {
				position++;
			} else if (c == '#') {
				while (position < text.size() && text[position] != '\n' && text[position] != '\r') {
					position++;
				}
			} else {
				return;
			}
		}
	}

	void ReadDigits(string &out) {
		auto digits = TakeWhile(StringUtil::CharacterIsDigit);
		if (digits.empty()) {
			Fail("Invalid number, expected a digit");
		}
		out += digits;
	}

	void ReadNumber(Token &token) {
		token.kind = TokenKind::INT;
		if (Peek() == '-') {
			token.text = "-";
			position++;
		}
		if (Peek() == '0' && StringUtil::CharacterIsDigit(Peek(1))) {
			Fail("Invalid number, unexpected digit after 0");
		}
		ReadDigits(token.text);
		if (Peek() == '.') {
			token.kind = TokenKind::FLOAT;
			token.text += '.';
			position++;
			ReadDigits(token.text);
		}
		if (Peek() == 'e' || Peek() == 'E') {
			token.kind = TokenKind::FLOAT;
			token.text += 'e';
			position++;
			if (Peek() == '+' || Peek() == '-') {
				token.text += Peek();
				position++;
			}
			ReadDigits(token.text);
		}
		if (Peek() == '.' || IsNameStart(Peek())) {
			Fail("Invalid number");
		}
	}

	uint32_t ReadHex(idx_t digits) {
		uint32_t value = 0;
		for (idx_t i = 0; i < digits; i++, position++) {
			auto c = Peek();
			if (!StringUtil::CharacterIsHex(c)) {
				Fail("Invalid Unicode escape sequence");
			}
			value = value * 16 + UnsafeNumericCast<uint32_t>(StringUtil::GetHexValue(c));
		}
		return value;
	}

	//! After `\u`.
	uint32_t ReadUnicodeEscape() {
		if (Peek() != '{') {
			return ReadHex(4);
		}
		position++;
		uint32_t value = 0;
		idx_t digits = 0;
		while (Peek() != '}') {
			value = value * 16 + ReadHex(1);
			if (++digits > 6) {
				Fail("Invalid Unicode escape sequence");
			}
		}
		position++;
		if (digits == 0) {
			Fail("Invalid Unicode escape sequence");
		}
		return value;
	}

	static bool IsLeadingSurrogate(uint32_t value) {
		return value >= 0xD800 && value <= 0xDBFF;
	}
	static bool IsTrailingSurrogate(uint32_t value) {
		return value >= 0xDC00 && value <= 0xDFFF;
	}

	static void AppendUtf8(uint32_t value, string &out) {
		auto add = [&](uint32_t byte) {
			out += static_cast<char>(static_cast<unsigned char>(byte));
		};
		if (value < 0x80) {
			add(value);
		} else if (value < 0x800) {
			add(0xC0 | (value >> 6));
			add(0x80 | (value & 0x3F));
		} else if (value < 0x10000) {
			add(0xE0 | (value >> 12));
			add(0x80 | ((value >> 6) & 0x3F));
			add(0x80 | (value & 0x3F));
		} else {
			add(0xF0 | (value >> 18));
			add(0x80 | ((value >> 12) & 0x3F));
			add(0x80 | ((value >> 6) & 0x3F));
			add(0x80 | (value & 0x3F));
		}
	}

	void ReadEscape(string &out) {
		position++;
		auto c = Peek();
		position++;
		switch (c) {
		case '"':
		case '\\':
		case '/':
			out += c;
			return;
		case 'b':
			out += '\b';
			return;
		case 'f':
			out += '\f';
			return;
		case 'n':
			out += '\n';
			return;
		case 'r':
			out += '\r';
			return;
		case 't':
			out += '\t';
			return;
		case 'u':
			break;
		default:
			position--;
			Fail("Invalid character escape sequence");
		}
		const bool fixed_width = Peek() != '{';
		auto value = ReadUnicodeEscape();
		if (fixed_width && IsLeadingSurrogate(value) && Peek() == '\\' && Peek(1) == 'u' && Peek(2) != '{') {
			position += 2;
			auto trailing = ReadHex(4);
			if (!IsTrailingSurrogate(trailing)) {
				Fail("Invalid Unicode escape sequence");
			}
			value = 0x10000 + ((value - 0xD800) << 10) + (trailing - 0xDC00);
		}
		if (IsLeadingSurrogate(value) || IsTrailingSurrogate(value) || value > 0x10FFFF) {
			Fail("Invalid Unicode escape sequence");
		}
		AppendUtf8(value, out);
	}

	string ReadString() {
		string out;
		position++;
		while (true) {
			if (position >= text.size() || text[position] == '\n' || text[position] == '\r') {
				Fail("Unterminated string");
			}
			auto c = text[position];
			if (c == '"') {
				position++;
				return out;
			}
			if (c == '\\') {
				ReadEscape(out);
			} else {
				out += c;
				position++;
			}
		}
	}

	string ReadBlockString() {
		vector<string> lines(1);
		position += 3;
		while (true) {
			if (position >= text.size()) {
				Fail("Unterminated string");
			}
			if (text.compare(position, 3, "\"\"\"") == 0) {
				position += 3;
				return JoinBlockLines(lines);
			}
			if (text.compare(position, 4, "\\\"\"\"") == 0) {
				lines.back() += "\"\"\"";
				position += 4;
			} else if (text[position] == '\n' || text[position] == '\r') {
				TakeLineBreak();
				lines.emplace_back();
			} else {
				lines.back() += text[position++];
			}
		}
	}

	//! Drops the indentation all lines but the first share, and blank lines at both ends.
	static string JoinBlockLines(vector<string> &lines) {
		idx_t common = DConstants::INVALID_INDEX;
		idx_t first = lines.size();
		idx_t last = 0;
		for (idx_t i = 0; i < lines.size(); i++) {
			auto indent = lines[i].find_first_not_of(" \t");
			if (indent == string::npos) {
				continue;
			}
			first = MinValue(first, i);
			last = i;
			if (i > 0) {
				common = MinValue<idx_t>(common, indent);
			}
		}
		string out;
		for (idx_t i = first; i <= last && i < lines.size(); i++) {
			if (i > first) {
				out += '\n';
			}
			const idx_t drop =
			    i == 0 || common == DConstants::INVALID_INDEX ? 0 : MinValue<idx_t>(common, lines[i].size());
			out += lines[i].substr(drop);
		}
		return out;
	}

	const string &text;
	idx_t position = 0;
	idx_t line_start = 0;
	uint32_t line = 1;
};

class Parser {
public:
	explicit Parser(const string &text) : lexer(text), token(lexer.Next()) {
	}

	GraphqlDocument ParseDocument() {
		GraphqlDocument document;
		do {
			auto definition = ParseDefinition();
			(definition.kind == "fragment" ? document.fragments : document.operations).push_back(std::move(definition));
		} while (token.kind != TokenKind::END);
		return document;
	}

	GraphqlTypeRef ParseWholeType() {
		auto type = ParseType();
		if (token.kind != TokenKind::END) {
			Unexpected();
		}
		return type;
	}

private:
	//! Counts one level of recursion for as long as it lives.
	class Level {
	public:
		explicit Level(Parser &parser_p) : parser(parser_p) {
			if (++parser.nesting > MAX_NESTING) {
				throw GraphqlException("Syntax Error: Document is nested too deeply", parser.token.location,
				                       GRAPHQL_PARSE_FAILED);
			}
		}
		~Level() {
			parser.nesting--;
		}

	private:
		Parser &parser;
	};

	[[noreturn]] void Unexpected(const string &expected = string()) const {
		auto message = expected.empty() ? "Unexpected " + token.Describe()
		                                : "Expected " + expected + ", found " + token.Describe();
		throw GraphqlException("Syntax Error: " + message, token.location, GRAPHQL_PARSE_FAILED);
	}

	bool Is(const char *punctuator) const {
		return token.kind == TokenKind::PUNCTUATOR && token.text == punctuator;
	}
	bool IsWord(const char *word) const {
		return token.kind == TokenKind::NAME && token.text == word;
	}
	void Advance() {
		token = lexer.Next();
	}
	bool Take(const char *punctuator) {
		if (!Is(punctuator)) {
			return false;
		}
		Advance();
		return true;
	}
	void Expect(const char *punctuator) {
		if (!Take(punctuator)) {
			Unexpected("\"" + string(punctuator) + "\"");
		}
	}
	string TakeName() {
		if (token.kind != TokenKind::NAME) {
			Unexpected("Name");
		}
		auto name = std::move(token.text);
		Advance();
		return name;
	}

	GraphqlDefinition ParseDefinition() {
		GraphqlDefinition definition;
		definition.location = token.location;
		if (Is("{")) {
			definition.kind = "query";
			definition.selections = ParseSelections();
			return definition;
		}
		if (!IsWord("query") && !IsWord("mutation") && !IsWord("subscription") && !IsWord("fragment")) {
			Unexpected();
		}
		definition.kind = TakeName();
		if (definition.kind == "fragment") {
			if (IsWord("on")) {
				Unexpected();
			}
			definition.name = TakeName();
			if (!IsWord("on")) {
				Unexpected("\"on\"");
			}
			Advance();
			definition.type_condition = TakeName();
		} else {
			if (token.kind == TokenKind::NAME) {
				definition.name = TakeName();
			}
			if (Take("(")) {
				do {
					definition.variables.push_back(ParseVariable());
				} while (!Take(")"));
			}
		}
		definition.directives = ParseDirectives(false);
		definition.selections = ParseSelections();
		return definition;
	}

	GraphqlVariable ParseVariable() {
		GraphqlVariable variable;
		variable.location = token.location;
		Expect("$");
		variable.name = TakeName();
		Expect(":");
		variable.type = ParseType();
		if (Take("=")) {
			variable.has_default = true;
			variable.default_value = ParseValue(true);
		}
		variable.directives = ParseDirectives(true);
		return variable;
	}

	GraphqlTypeRef ParseType() {
		Level level(*this);
		GraphqlTypeRef type;
		if (Take("[")) {
			type.item.push_back(ParseType());
			Expect("]");
		} else {
			type.name = TakeName();
		}
		type.non_null = Take("!");
		return type;
	}

	vector<GraphqlSelection> ParseSelections() {
		Level level(*this);
		vector<GraphqlSelection> selections;
		Expect("{");
		do {
			selections.push_back(ParseSelection());
		} while (!Take("}"));
		return selections;
	}

	GraphqlSelection ParseSelection() {
		GraphqlSelection selection;
		selection.location = token.location;
		if (Take("...")) {
			if (token.kind == TokenKind::NAME && token.text != "on") {
				selection.kind = GraphqlSelectionKind::FRAGMENT_SPREAD;
				selection.name = TakeName();
				selection.directives = ParseDirectives(false);
				return selection;
			}
			selection.kind = GraphqlSelectionKind::INLINE_FRAGMENT;
			if (token.kind == TokenKind::NAME) {
				Advance();
				selection.type_condition = TakeName();
			}
			selection.directives = ParseDirectives(false);
			selection.has_selections = true;
			selection.selections = ParseSelections();
			return selection;
		}
		selection.name = TakeName();
		if (Take(":")) {
			selection.alias = std::move(selection.name);
			selection.name = TakeName();
		}
		selection.arguments = ParseArguments(false);
		selection.directives = ParseDirectives(false);
		if (Is("{")) {
			selection.has_selections = true;
			selection.selections = ParseSelections();
		}
		return selection;
	}

	vector<GraphqlArgument> ParseArguments(bool constant) {
		vector<GraphqlArgument> arguments;
		if (!Take("(")) {
			return arguments;
		}
		do {
			GraphqlArgument argument;
			argument.location = token.location;
			argument.name = TakeName();
			Expect(":");
			argument.value = ParseValue(constant);
			arguments.push_back(std::move(argument));
		} while (!Take(")"));
		return arguments;
	}

	vector<GraphqlDirective> ParseDirectives(bool constant) {
		vector<GraphqlDirective> directives;
		while (Is("@")) {
			GraphqlDirective directive;
			directive.location = token.location;
			Advance();
			directive.name = TakeName();
			directive.arguments = ParseArguments(constant);
			directives.push_back(std::move(directive));
		}
		return directives;
	}

	GraphqlValue ParseValue(bool constant) {
		Level level(*this);
		GraphqlValue value;
		value.location = token.location;
		switch (token.kind) {
		case TokenKind::INT:
			value.kind = GraphqlValueKind::INT;
			break;
		case TokenKind::FLOAT:
			value.kind = GraphqlValueKind::FLOAT;
			break;
		case TokenKind::STRING:
			value.kind = GraphqlValueKind::STRING;
			break;
		case TokenKind::NAME:
			value.kind = token.text == "true" || token.text == "false" ? GraphqlValueKind::BOOLEAN
			             : token.text == "null"                        ? GraphqlValueKind::NULL_VALUE
			                                                           : GraphqlValueKind::ENUM;
			break;
		default:
			ParseCompositeValue(value, constant);
			return value;
		}
		value.text = std::move(token.text);
		Advance();
		return value;
	}

	void ParseCompositeValue(GraphqlValue &value, bool constant) {
		if (Is("$") && !constant) {
			Advance();
			value.kind = GraphqlValueKind::VARIABLE;
			value.text = TakeName();
		} else if (Take("[")) {
			value.kind = GraphqlValueKind::LIST;
			while (!Take("]")) {
				value.items.push_back(ParseValue(constant));
			}
		} else if (Take("{")) {
			value.kind = GraphqlValueKind::OBJECT;
			while (!Take("}")) {
				auto name = TakeName();
				Expect(":");
				value.fields.emplace_back(std::move(name), ParseValue(constant));
			}
		} else {
			Unexpected();
		}
	}

	Lexer lexer;
	Token token;
	idx_t nesting = 0;
};

} // namespace

string GraphqlQuoteJson(const string &text) {
	return "\"" + QuackapiJsonEscape(text) + "\"";
}

string GraphqlError::ToJson() const {
	auto json = "{\"message\":" + GraphqlQuoteJson(message);
	if (location.line > 0) {
		json += ",\"locations\":[{\"line\":" + std::to_string(location.line) +
		        ",\"column\":" + std::to_string(location.column) + "}]";
	}
	if (!path.empty()) {
		json += ",\"path\":" + path;
	}
	if (!code.empty()) {
		json += ",\"extensions\":{\"code\":" + GraphqlQuoteJson(code) + "}";
	}
	return json + "}";
}

GraphqlTypeRef GraphqlTypeRef::Named(string name, bool non_null) {
	GraphqlTypeRef type;
	type.name = std::move(name);
	type.non_null = non_null;
	return type;
}

GraphqlTypeRef GraphqlTypeRef::List(GraphqlTypeRef item, bool non_null) {
	GraphqlTypeRef type;
	type.item.push_back(std::move(item));
	type.non_null = non_null;
	return type;
}

string GraphqlTypeRef::ToString() const {
	return (IsList() ? "[" + item[0].ToString() + "]" : name) + (non_null ? "!" : "");
}

const GraphqlValue *GraphqlValue::Find(const string &field) const {
	for (auto &entry : fields) {
		if (entry.first == field) {
			return &entry.second;
		}
	}
	return nullptr;
}

string GraphqlValue::ToString() const {
	vector<string> parts;
	switch (kind) {
	case GraphqlValueKind::VARIABLE:
		return "$" + text;
	case GraphqlValueKind::STRING:
		return GraphqlQuoteJson(text);
	case GraphqlValueKind::NULL_VALUE:
		return "null";
	case GraphqlValueKind::LIST:
		for (auto &item : items) {
			parts.push_back(item.ToString());
		}
		return "[" + StringUtil::Join(parts, ", ") + "]";
	case GraphqlValueKind::OBJECT:
		for (auto &field : fields) {
			parts.push_back(field.first + ": " + field.second.ToString());
		}
		return "{" + StringUtil::Join(parts, ", ") + "}";
	default:
		return text;
	}
}

string GraphqlValue::ToJson() const {
	vector<string> parts;
	switch (kind) {
	case GraphqlValueKind::STRING:
	case GraphqlValueKind::ENUM:
		return GraphqlQuoteJson(text);
	case GraphqlValueKind::LIST:
		for (auto &item : items) {
			parts.push_back(item.ToJson());
		}
		return "[" + StringUtil::Join(parts, ",") + "]";
	case GraphqlValueKind::OBJECT:
		for (auto &field : fields) {
			parts.push_back(GraphqlQuoteJson(field.first) + ":" + field.second.ToJson());
		}
		return "{" + StringUtil::Join(parts, ",") + "}";
	default:
		return ToString();
	}
}

const GraphqlDefinition *GraphqlDocument::FindFragment(const string &name) const {
	for (auto &fragment : fragments) {
		if (fragment.name == name) {
			return &fragment;
		}
	}
	return nullptr;
}

GraphqlDocument GraphqlParse(const string &text) {
	return Parser(text).ParseDocument();
}

GraphqlTypeRef GraphqlParseType(const string &text) {
	return Parser(text).ParseWholeType();
}

bool GraphqlIsName(const string &text) {
	if (text.empty() || !IsNameStart(text[0])) {
		return false;
	}
	for (auto c : text) {
		if (!IsNameContinue(c)) {
			return false;
		}
	}
	return true;
}

} // namespace duckdb
