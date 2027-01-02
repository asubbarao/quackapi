#include "quackapi_reload.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/attach_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/storage/object_cache.hpp"

#include "quackapi_clause.hpp"
#include "quackapi_dependencies.hpp"
#include "quackapi_function_docs.hpp"
#include "quackapi_limits.hpp"
#include "quackapi_listing.hpp"
#include "quackapi_login.hpp"
#include "quackapi_middleware.hpp"
#include "quackapi_query_log.hpp"
#include "quackapi_saved.hpp"
#include "quackapi_staging.hpp"
#include "quackapi_state.hpp"
#include "quackapi_statement.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// Reading files
//===--------------------------------------------------------------------===//

struct FileStatement {
	QuackapiFilePlace place;
	string text;
};

//! A mistake at a place in a file.
struct LoadError : public std::runtime_error {
	LoadError(QuackapiFilePlace place_p, ErrorData error_p)
	    : std::runtime_error(error_p.RawMessage()), place(std::move(place_p)), error(std::move(error_p)) {
	}
	QuackapiFilePlace place;
	ErrorData error;

	string Text() const {
		return (place.line == 0 ? place.shown : place.ToString()) + ": " + error.RawMessage();
	}
};

bool IsNameByte(char c) {
	return StringUtil::CharacterIsAlphaNumeric(c) || c == '_' || static_cast<unsigned char>(c) >= 128;
}

//! Takes a file apart the way DuckDB's shell does: at each ; that is not in quotes, a comment or a $$ text, with lines
//! that start with a dot apart from them.
class FileSplitter {
public:
	explicit FileSplitter(const string &text) : text(text) {
	}

	//! Calls the first for each statement and the second for each dot command, with the line it starts on.
	void Split(const std::function<void(string, idx_t)> &statement,
	           const std::function<void(string, idx_t)> &dot_command) {
		while (SkipBlank(), at < text.size()) {
			const auto start = at;
			const auto start_line = line;
			if (text[at] == '.' && (at == 0 || text[at - 1] == '\n')) {
				while (at < text.size() && text[at] != '\n') {
					Step();
				}
				dot_command(QuackapiTrim(text.substr(start, at - start)), start_line);
				continue;
			}
			while (at < text.size() && text[at] != ';') {
				if (!SkipComment() && !SkipQuoted()) {
					Step();
				}
			}
			const auto end = at;
			if (at < text.size()) {
				Step();
			}
			if (end > start) {
				statement(text.substr(start, end - start), start_line);
			}
		}
	}

private:
	void Step() {
		line += text[at] == '\n' ? 1 : 0;
		at++;
	}
	bool Next(const char *what) const {
		return text.compare(at, strlen(what), what) == 0;
	}
	void SkipBlank() {
		while (at < text.size() && (StringUtil::CharacterIsSpace(text[at]) || SkipComment())) {
			if (at < text.size() && StringUtil::CharacterIsSpace(text[at])) {
				Step();
			}
		}
	}
	bool SkipComment() {
		if (Next("--")) {
			while (at < text.size() && text[at] != '\n') {
				Step();
			}
			return true;
		}
		if (!Next("/*")) {
			return false;
		}
		idx_t depth = 0;
		do {
			const bool opens = Next("/*");
			const bool closes = Next("*/");
			depth += opens ? 1 : 0;
			depth -= closes ? 1 : 0;
			Step();
			if (opens || closes) {
				Step();
			}
		} while (depth > 0 && at < text.size());
		return true;
	}
	bool SkipQuoted() {
		const auto quote = text[at];
		const bool in_name = at > 0 && IsNameByte(text[at - 1]);
		if (quote == '$' && !in_name) {
			auto end = at + 1;
			while (end < text.size() && IsNameByte(text[end])) {
				end++;
			}
			if (end >= text.size() || text[end] != '$' || StringUtil::CharacterIsDigit(text[at + 1])) {
				return false;
			}
			const auto tag = text.substr(at, end + 1 - at);
			const auto close = text.find(tag, end + 1);
			SkipTo(close == string::npos ? text.size() : close + tag.size());
			return true;
		}
		if (quote != '\'' && quote != '"') {
			return false;
		}
		// E'...' has escapes, and an E that ends a name does not start one.
		const bool escapes = quote == '\'' && at > 0 && (text[at - 1] == 'e' || text[at - 1] == 'E') &&
		                     (at < 2 || !IsNameByte(text[at - 2]));
		Step();
		while (at < text.size() && text[at] != quote) {
			if (escapes && text[at] == '\\' && at + 1 < text.size()) {
				Step();
			}
			Step();
		}
		if (at < text.size()) {
			Step();
		}
		return true;
	}
	void SkipTo(idx_t end) {
		while (at < end) {
			Step();
		}
	}

	const string &text;
	idx_t at = 0;
	idx_t line = 1;
};

//! Without . and .. in it, so that one file has one name. Links stay: a deploy can move a link to a new release.
string AbsolutePath(FileSystem &fs, const string &path) {
	if (FileSystem::IsRemoteFile(path)) {
		return path;
	}
	auto full = fs.ExpandPath(path);
	if (!fs.IsPathAbsolute(full)) {
		full = fs.JoinPath(FileSystem::GetWorkingDirectory(), full);
	}
	full = StringUtil::Replace(full, "\\", "/");
	vector<string> parts;
	for (auto &part : StringUtil::Split(full, "/")) {
		if (part == ".." && !parts.empty()) {
			parts.pop_back();
		} else if (part != "." && part != ".." && !part.empty()) {
			parts.push_back(part);
		}
	}
	return (full[0] == '/' ? "/" : "") + StringUtil::Join(parts, "/");
}

//! A file that can't be read has a state too: when it is back, it has another one.
constexpr idx_t MAX_FILE_BYTES = 64 * 1024 * 1024;

string ReadText(FileHandle &file, idx_t size) {
	string text;
	text.resize(size);
	idx_t done = 0;
	while (done < size) {
		const auto count = file.Read(&text[done], size - done);
		if (count <= 0) {
			break;
		}
		done += NumericCast<idx_t>(count);
	}
	text.resize(done);
	return text;
}

//! Differs when the file does. DuckDB knows the time of a change to the second only, so that alone misses a second
//! save.
string StateOf(FileSystem &fs, const string &path) {
	try {
		auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		const auto size = NumericCast<idx_t>(fs.GetFileSize(*file));
		const auto text = size > MAX_FILE_BYTES ? string() : ReadText(*file, size);
		return std::to_string(size) + " " + std::to_string(fs.GetLastModifiedTime(*file).value) + " " +
		       std::to_string(Hash(text.c_str(), text.size()));
	} catch (const std::exception &ex) {
		return "missing";
	}
}

struct NamedFile {
	string path;
	string shown;
};

vector<NamedFile> FindFiles(FileSystem &fs, const string &pattern) {
	if (!FileSystem::HasGlob(pattern)) {
		return {{AbsolutePath(fs, pattern), pattern}};
	}
	vector<NamedFile> files;
	for (auto &file : fs.Glob(pattern)) {
		files.push_back({AbsolutePath(fs, file.path), file.path});
	}
	std::sort(files.begin(), files.end(),
	          [](const NamedFile &left, const NamedFile &right) { return left.path < right.path; });
	return files;
}

QuackapiFileStates LookAtFiles(FileSystem &fs, const vector<string> &patterns, const QuackapiFileStates &included) {
	QuackapiFileStates states;
	for (auto &pattern : patterns) {
		for (auto &file : FindFiles(fs, pattern)) {
			states[file.path] = StateOf(fs, file.path);
		}
	}
	for (auto &file : included) {
		if (states.count(file.first) == 0 && file.second != "missing") {
			states[file.first] = StateOf(fs, file.first);
		}
	}
	return states;
}

//! What the files hold now.
struct FileSet {
	//! The files that were asked for, with the patterns that found them.
	vector<std::pair<NamedFile, std::set<string>>> files;
	vector<FileStatement> statements;
	//! With those that .read includes.
	QuackapiFileStates states;

	void Read(FileSystem &fs, const vector<string> &patterns) {
		for (auto &pattern : patterns) {
			auto found = FindFiles(fs, pattern);
			if (found.empty()) {
				throw LoadError({"", pattern, 0}, ErrorData(ExceptionType::IO, "no file has such a name"));
			}
			for (auto &file : found) {
				auto known = std::find_if(files.begin(), files.end(),
				                          [&](const auto &other) { return other.first.path == file.path; });
				if (known != files.end()) {
					known->second.insert(AbsolutePath(fs, pattern));
					continue;
				}
				files.push_back({file, {AbsolutePath(fs, pattern)}});
				vector<string> open;
				ReadFile(fs, {file.path, file.shown, 0}, file.path, open);
			}
		}
	}

private:
	//! `place` is the .read, or without a line the file itself.
	void ReadFile(FileSystem &fs, const QuackapiFilePlace &place, const string &path, vector<string> &open) {
		constexpr idx_t MAX_DEPTH = 32;
		const auto shown = open.empty() ? place.shown : ShownInclude(place, path);
		if (open.size() >= MAX_DEPTH || std::find(open.begin(), open.end(), path) != open.end()) {
			throw LoadError(place, ErrorData(ExceptionType::INVALID_INPUT, shown + " reads itself with .read"));
		}
		string text;
		try {
			// First, so that a write during the read shows as a change.
			states[path] = StateOf(fs, path);
			auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
			const auto size = NumericCast<idx_t>(fs.GetFileSize(*file));
			if (size > MAX_FILE_BYTES) {
				throw InvalidInputException("%s has more than %llu bytes", shown, (unsigned long long)MAX_FILE_BYTES);
			}
			text = ReadText(*file, size);
		} catch (const std::exception &ex) {
			throw LoadError(place, ErrorData(ex));
		}
		if (StringUtil::StartsWith(text, "\xEF\xBB\xBF")) {
			text = text.substr(3);
		}
		if (QuackapiValidUtf8(text) != text || text.find('\0') != string::npos) {
			throw LoadError({place.path, shown, 0}, ErrorData(ExceptionType::INVALID_INPUT, "it is not UTF-8 text"));
		}
		open.push_back(path);
		FileSplitter(text).Split(
		    [&](string statement, idx_t line) {
			    statements.push_back({{place.path, shown, line}, std::move(statement)});
		    },
		    [&](const string &command, idx_t line) {
			    // The shell's other commands only change the shell.
			    if (!StringUtil::StartsWith(command, ".read ") && !StringUtil::StartsWith(command, ".read\t")) {
				    return;
			    }
			    auto name = QuackapiTrim(command.substr(5));
			    if (name.size() > 1 && (name[0] == '\'' || name[0] == '"') && name.back() == name[0]) {
				    name = name.substr(1, name.size() - 2);
			    }
			    if (StringUtil::StartsWith(name, "|")) {
				    throw LoadError({place.path, shown, line},
				                    ErrorData(ExceptionType::INVALID_INPUT,
				                              "only DuckDB's shell can .read the output of a program"));
			    }
			    include_names[AbsolutePath(fs, name)] = name;
			    ReadFile(fs, {place.path, shown, line}, AbsolutePath(fs, name), open);
		    });
		open.pop_back();
	}
	string ShownInclude(const QuackapiFilePlace &, const string &path) const {
		return include_names.at(path);
	}

	std::map<string, string> include_names;
};

//===--------------------------------------------------------------------===//
// What the files of a database have made
//===--------------------------------------------------------------------===//

//! One file that was loaded, or could not be.
struct LoadedFile {
	string shown;
	//! What found it. When such a pattern finds it no longer, its definitions go.
	std::set<string> patterns;
	std::set<QuackapiDefinitionKey> definitions;
	//! Macros and views, each with the statement that drops it.
	std::map<string, string> objects;
	//! Statements that have been considered, to know which ones are new.
	std::set<string> statements;
	timestamp_t loaded_at = timestamp_t(0);
	idx_t loads = 0;
	string error;
	idx_t error_line = 0;
	timestamp_t error_at = timestamp_t(0);
};

class LoadedFiles : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "quackapi_loaded_files";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
	static shared_ptr<LoadedFiles> Get(DatabaseInstance &db) {
		auto files = db.GetObjectCache().GetOrCreate<LoadedFiles>("quackapi_loaded_files");
		if (!files) {
			throw InternalException("quackapi: failed to create the list of loaded files");
		}
		return files;
	}

	//! Held for as long as a load takes.
	std::timed_mutex loading;
	//! Guards what follows. Only the holder of `loading` changes `files`.
	std::mutex mutex;
	std::map<string, LoadedFile> files;
	//! The patterns that running servers watch.
	std::multiset<string> watched;
};

//! On the connection of a load, so that SQL in the file can't start another one, which would wait for it.
struct LoadingState : public ClientContextState {
	static constexpr const char *KEY = "quackapi.loading";
};

//===--------------------------------------------------------------------===//
// Loading
//===--------------------------------------------------------------------===//

//! One row of quackapi_load().
struct LoadRow {
	//! created, replaced, dropped, skipped or broken.
	string action;
	string kind;
	string name;
	QuackapiFilePlace place;
	string detail;
};

const char *ObjectKind(CatalogType type) {
	switch (type) {
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		return "macro";
	case CatalogType::VIEW_ENTRY:
		return "view";
	case CatalogType::TABLE_ENTRY:
		return "table";
	case CatalogType::INDEX_ENTRY:
		return "index";
	case CatalogType::SEQUENCE_ENTRY:
		return "sequence";
	case CatalogType::TYPE_ENTRY:
		return "type";
	case CatalogType::SCHEMA_ENTRY:
		return "schema";
	case CatalogType::SECRET_ENTRY:
		return "secret";
	default:
		return "object";
	}
}

class FileLoad {
public:
	FileLoad(DatabaseInstance &db, Connection &con, std::function<bool()> stopped)
	    : db(db), con(con), context(*con.context), stopped(std::move(stopped)), loaded(LoadedFiles::Get(db)) {
	}

	vector<LoadRow> rows;
	FileSet files;

	//! Throws LoadError, and what stops a load that has no mistake.
	void Run(const vector<string> &patterns) {
		const QuackapiLiveDefinitions live;
		std::unique_lock<std::timed_mutex> loading(loaded->loading, std::defer_lock);
		while (!loading.try_lock_for(std::chrono::milliseconds(10))) {
			CheckGoOn();
		}
		try {
			LoadFiles(patterns);
		} catch (LoadError &error) {
			NoteError(patterns, error);
			throw;
		} catch (const std::exception &ex) {
			ErrorData error(ex);
			if (stopped() || error.Type() == ExceptionType::INTERRUPT || files.files.empty()) {
				throw;
			}
			// Such as a full disk at the commit.
			const LoadError failed(WholeFile(), ErrorData(error.Type(), error.RawMessage()));
			NoteError(patterns, failed);
			throw failed;
		}
	}

private:
	void CheckGoOn() {
		if (stopped()) {
			throw InterruptException();
		}
	}

	//! Runs `work` for one statement, and says where it was when it fails.
	template <class WORK>
	void At(const FileStatement &statement, WORK work) {
		CheckGoOn();
		try {
			work();
		} catch (const std::exception &ex) {
			ErrorData error(ex);
			if (stopped() || error.Type() == ExceptionType::INTERRUPT) {
				throw InterruptException();
			}
			auto place = statement.place;
			auto message = error.RawMessage();
			place.line += TakeLine(statement.text, message);
			throw LoadError(std::move(place), ErrorData(error.Type(), message));
		}
	}

	//! DuckDB ends a message with "LINE 2: <that line>" and a caret below it. That number counts from the start of the
	//! SQL it was given, so it goes, and the lines of the statement before the mistake are returned.
	static idx_t TakeLine(const string &statement, string &message) {
		const auto label = message.rfind("\n\nLINE ");
		const auto colon = label == string::npos ? label : message.find(": ", label);
		if (colon == string::npos) {
			return 0;
		}
		const auto start = label + 2;
		const auto width = colon + 2 - start;
		auto quoted = message.substr(colon + 2, message.find('\n', colon) - colon - 2);
		const auto caret = message.find('\n', colon);
		message.erase(start, width);
		if (caret != string::npos && message.compare(caret + 1 - width, width, string(width, ' ')) == 0) {
			message.erase(caret + 1 - width, width);
		}
		if (StringUtil::StartsWith(quoted, "...")) {
			quoted = quoted.substr(3);
		}
		if (StringUtil::EndsWith(quoted, "...")) {
			quoted.resize(quoted.size() - 3);
		}
		// The SQL of a definition reaches DuckDB on one line, so it may not be there as it was written.
		const auto found = quoted.empty() ? string::npos : statement.find(quoted);
		if (found == string::npos || statement.find(quoted, found + 1) != string::npos) {
			return 0;
		}
		return NumericCast<idx_t>(std::count(statement.begin(), statement.begin() + NumericCast<int64_t>(found), '\n'));
	}

	void Execute(unique_ptr<SQLStatement> statement) {
		auto result = con.Query(std::move(statement));
		if (result->HasError()) {
			result->ThrowError();
		}
	}

	bool IsNew(const FileStatement &statement) const {
		auto file = loaded->files.find(statement.place.path);
		return file == loaded->files.end() || file->second.statements.count(statement.text) == 0;
	}

	static string FirstWord(const string &text) {
		idx_t end = 0;
		while (end < text.size() && IsNameByte(text[end])) {
			end++;
		}
		return StringUtil::Upper(text.substr(0, end));
	}

	//! LOAD, SET and ATTACH work on the process and cannot be taken back, so they come before the transaction. They are
	//! also what the rest of the file may need to be read at all.
	void PrepareProcess() {
		for (auto &statement : files.statements) {
			const auto word = FirstWord(statement.text);
			if ((word != "LOAD" && word != "INSTALL" && word != "FORCE" && word != "SET" && word != "ATTACH") ||
			    !IsNew(statement)) {
				continue;
			}
			At(statement, [&]() {
				for (auto &parsed : con.ExtractStatements(statement.text)) {
					if (parsed->type == StatementType::SET_STATEMENT) {
						auto &set = parsed->Cast<SetStatement>();
						if (IsOfConnection(set)) {
							continue;
						}
						if (IsNumberOfThreads(set)) {
							if (!IsSet(set)) {
								rows.push_back({"skipped", "statement", "SET", statement.place,
								                "the number of threads does not change while queries run"});
							}
							continue;
						}
					} else if (parsed->type == StatementType::ATTACH_STATEMENT) {
						parsed->Cast<AttachStatement>().info->on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
					}
					try {
						Execute(std::move(parsed));
					} catch (const std::exception &ex) {
						// The file itself may have locked it when it ran.
						if (!StringUtil::Contains(ErrorData(ex).RawMessage(), "configuration has been locked")) {
							throw;
						}
					}
				}
			});
		}
	}

	//! DuckDB waits for its threads to end when their number changes, and one of them may be running this load.
	static bool IsNumberOfThreads(const SetStatement &set) {
		return set.name == Identifier("threads") || set.name == Identifier("worker_threads") ||
		       set.name == Identifier("external_threads") || set.name == Identifier("async_threads");
	}

	bool IsSet(const SetStatement &set) const {
		Value now;
		return set.set_type == SetType::SET && context.TryGetCurrentSetting(set.name, now) &&
		       now.ToString() == StringUtil::Replace(set.Cast<SetVariableStatement>().value->ToString(), "'", "");
	}

	//! SET VARIABLE and USE: the next statements may depend on them, and nobody else sees them.
	static bool IsOfConnection(const SetStatement &set) {
		return set.scope == SetScope::VARIABLE || set.name == Identifier("schema") ||
		       set.name == Identifier("search_path");
	}

	struct ParsedStatement {
		const FileStatement *source;
		unique_ptr<SQLStatement> statement;
	};

	void Parse() {
		for (auto &statement : files.statements) {
			At(statement, [&]() {
				for (auto &parsed : con.ExtractStatements(statement.text)) {
					NoteObjects(statement, *parsed);
					statements.push_back({&statement, std::move(parsed)});
				}
			});
		}
	}

	static string ObjectKey(CatalogType type, const QualifiedName &name) {
		return string(ObjectKind(type)) + " " + StringUtil::Lower(name.ToString());
	}
	static bool IsReplaceable(CatalogType type) {
		return type == CatalogType::MACRO_ENTRY || type == CatalogType::TABLE_MACRO_ENTRY ||
		       type == CatalogType::VIEW_ENTRY;
	}

	void NoteObjects(const FileStatement &source, SQLStatement &statement) {
		if (statement.type == StatementType::CREATE_STATEMENT) {
			auto &info = *statement.Cast<CreateStatement>().info;
			dropped_by_file.erase(ObjectKey(info.type, info.GetQualifiedName()));
			if (IsReplaceable(info.type) && !info.temporary) {
				const auto kind = info.type == CatalogType::VIEW_ENTRY          ? "VIEW"
				                  : info.type == CatalogType::TABLE_MACRO_ENTRY ? "MACRO TABLE"
				                                                                : "MACRO";
				objects[ObjectKey(info.type, info.GetQualifiedName())] = {
				    source.place.path, string("DROP ") + kind + " IF EXISTS " + info.GetQualifiedName().ToString()};
			}
		} else if (statement.type == StatementType::DROP_STATEMENT) {
			auto &info = *statement.Cast<DropStatement>().info;
			dropped_by_file.insert(ObjectKey(info.type, info.GetQualifiedName()));
		} else if (statement.type == StatementType::ALTER_STATEMENT) {
			auto &info = *statement.Cast<AlterStatement>().info;
			if (info.type == AlterType::ALTER_TABLE &&
			    info.Cast<AlterTableInfo>().alter_table_type == AlterTableType::RENAME_TABLE) {
				dropped_by_file.insert(ObjectKey(CatalogType::TABLE_ENTRY, info.GetQualifiedName()));
			}
		}
	}

	void LoadFiles(const vector<string> &patterns) {
		asked_for = patterns;
		// In a transaction, because a remote file can need a secret.
		context.RunFunctionInTransaction([&]() { files.Read(FileSystem::GetFileSystem(context), patterns); });
		PrepareProcess();
		Parse();

		std::unique_lock<std::recursive_mutex> statement_lock(QuackapiState::Live(db).StatementMutex(),
		                                                      std::defer_lock);
		while (!statement_lock.try_lock()) {
			CheckGoOn();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		QuackapiCheckNoOpenChange(db);
		const auto before = QuackapiDescribeDefinitions(db);
		con.BeginTransaction();
		try {
			QuackapiDefinitionCopy copy(db);
			const auto after = RunStatements(copy);
			DescribeChanges(before, after);
			CheckBroken();
			CheckGoOn();
			Publish(copy, before, after);
		} catch (...) {
			if (context.transaction.HasActiveTransaction() && !context.transaction.IsAutoCommit()) {
				con.Rollback();
			}
			throw;
		}
	}

	//! The files this load speaks for: those it read, and those that its patterns found the last time.
	std::set<string> Covered(const FileSet &set) const {
		std::set<string> covered;
		std::set<string> patterns;
		for (auto &file : set.files) {
			covered.insert(file.first.path);
			patterns.insert(file.second.begin(), file.second.end());
		}
		for (auto &file : loaded->files) {
			for (auto &pattern : file.second.patterns) {
				if (patterns.count(pattern) > 0) {
					covered.insert(file.first);
				}
			}
		}
		return covered;
	}

	vector<QuackapiDescribedDefinition> RunStatements(QuackapiDefinitionCopy &copy) {
		QuackapiStaging staging(db, con, copy);
		std::set<QuackapiDefinitionKey> owned;
		const auto covered = Covered(files);
		for (auto &file : loaded->files) {
			if (covered.count(file.first) > 0) {
				owned.insert(file.second.definitions.begin(), file.second.definitions.end());
				DropObjects(file.second);
			} else {
				for (auto &key : file.second.definitions) {
					staging.others[key] = file.second.shown;
				}
			}
		}
		QuackapiDefinitionPlaces places(staging, owned);
		for (auto &statement : statements) {
			staging.place = statement.source->place;
			At(*statement.source, [&]() { RunStatement(*statement.source, std::move(statement.statement)); });
		}
		places.Restore();
		CheckLeftBehind(*copy.state);
		made = staging.made;
		FindBroken();
		return QuackapiDescribeDefinitions(db);
	}

	//! Drops the macros and views that the file made before and no longer has. The first, because a table may have the
	//! name now.
	void DropObjects(const LoadedFile &file) {
		for (auto &object : file.objects) {
			if (objects.count(object.first) > 0) {
				continue;
			}
			auto result = con.Query(object.second);
			// Somebody may have put something else in its place.
			if (!result->HasError()) {
				catalog_changed = true;
				const auto space = object.first.find(' ');
				rows.push_back({"dropped",
				                object.first.substr(0, space),
				                object.first.substr(space + 1),
				                {string(), file.shown, 0},
				                string()});
			}
		}
	}

	void Skip(const FileStatement &source, const string &detail) {
		if (IsNew(source)) {
			rows.push_back({"skipped", "statement", FirstWord(source.text), source.place, detail});
		}
	}

	void RunStatement(const FileStatement &source, unique_ptr<SQLStatement> statement) {
		switch (statement->type) {
		case StatementType::EXTENSION_STATEMENT: {
			auto definition =
			    dynamic_cast<QuackapiDefinitionStatement *>(statement->Cast<ExtensionStatement>().parse_data.get());
			if (!definition) {
				break;
			}
			// Requests find tables without the USE of the file.
			const QuackapiFreshSearchPath search_path(context, string());
			try {
				definition->Apply(context);
			} catch (const std::exception &) {
				// What the file drops may be gone since the last time.
				if (FirstWord(source.text) != "DROP") {
					throw;
				}
			}
			return;
		}
		case StatementType::CREATE_STATEMENT:
			Create(source, std::move(statement));
			return;
		case StatementType::SET_STATEMENT:
			if (IsOfConnection(statement->Cast<SetStatement>())) {
				Execute(std::move(statement));
			}
			return;
		case StatementType::LOAD_STATEMENT:
		case StatementType::ATTACH_STATEMENT:
		case StatementType::TRANSACTION_STATEMENT:
			return;
		default:
			break;
		}
		Skip(source, "a load only defines; it does not run what could change data");
	}

	//! The statement that would create what has this name now. Empty when nothing of that kind has it.
	string DefinitionNow(CatalogType type, const QualifiedName &name) {
		string sql;
		context.RunFunctionInTransaction([&]() {
			try {
				CatalogEntryRetriever retriever(context);
				auto entry = retriever.GetEntry(EntryLookupInfo(type, name), OnEntryNotFound::RETURN_NULL);
				if (entry && entry->type == type) {
					sql = entry->ToSQL();
				}
			} catch (const std::exception &) {
				// Its schema or database is not there either, or something else has the name.
			}
		});
		return sql;
	}

	void Create(const FileStatement &source, unique_ptr<SQLStatement> statement) {
		auto &info = *statement->Cast<CreateStatement>().info;
		const auto type = info.type;
		const auto name = info.GetQualifiedName();
		const auto key = ObjectKey(type, name);
		if (info.temporary) {
			// Only the rest of the file sees it.
			info.on_conflict =
			    IsReplaceable(type) ? OnCreateConflict::REPLACE_ON_CONFLICT : OnCreateConflict::IGNORE_ON_CONFLICT;
			Execute(std::move(statement));
			return;
		}
		const auto kind = ObjectKind(type);
		const auto shown = name.Name().GetIdentifierName();
		if (type == CatalogType::SECRET_ENTRY) {
			if (IsNew(source)) {
				info.on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
				Execute(std::move(statement));
			}
			return;
		}
		if (IsReplaceable(type)) {
			const auto before = DefinitionNow(type, name);
			// What comes later may have the columns of this one in it.
			replacing = replacing || IsNew(source) || before.empty();
			if (!replacing) {
				return;
			}
			info.on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
			Execute(std::move(statement));
			catalog_changed = true;
			if (DefinitionNow(type, name) != before) {
				rows.push_back({before.empty() ? "created" : "replaced", kind, shown, source.place, string()});
			}
			return;
		}
		if (dropped_by_file.count(key) > 0) {
			return;
		}
		const bool exists = !DefinitionNow(type, name).empty();
		info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
		Execute(std::move(statement));
		const bool known =
		    type == CatalogType::TABLE_ENTRY || type == CatalogType::SEQUENCE_ENTRY || type == CatalogType::TYPE_ENTRY;
		if (!exists && known) {
			rows.push_back({"created", kind, shown, source.place, string()});
		} else if (exists && known && loaded->files.count(source.place.path) > 0 &&
		           loaded->files.at(source.place.path).loads > 0) {
			Skip(source, string("the ") + kind + " " + shown +
			                 " exists, and a load does not change it: ALTER it, or drop it first");
		}
	}

	//! Refuses to take away what something outside the files needs, or what no file can bring back.
	void CheckLeftBehind(QuackapiState &state) {
		auto refuse = [&](const string &message) {
			throw LoadError(WholeFile(), ErrorData(ExceptionType::INVALID_INPUT, message));
		};
		auto check = [&](auto bindings, auto has_policy, const char *kind) {
			for (auto &binding : bindings) {
				if (!has_policy(binding.policy_name)) {
					refuse(StringUtil::Format("the %s policy \"%s\" is gone, and the table %s still has it. Drop it "
					                          "from the table first",
					                          kind, binding.policy_name, binding.table_name));
				}
			}
		};
		check(
		    state.SnapshotRowAccessBindings(),
		    [&](const string &name) {
			    QuackapiRowAccessPolicy policy;
			    return state.GetRowAccessPolicy(name, policy);
		    },
		    "row access");
		check(
		    state.SnapshotMaskingBindings(),
		    [&](const string &name) {
			    QuackapiMaskingPolicy policy;
			    return state.GetMaskingPolicy(name, policy);
		    },
		    "masking");
		for (auto &queue : state.SnapshotQueues()) {
			if (!queue.lane.empty() && !state.Lanes().Find(queue.lane) &&
			    QuackapiState::Live(db).Lanes().Find(queue.lane)) {
				refuse(StringUtil::Format("the lane \"%s\" is gone, and the queue \"%s\" runs in it. Drop or replace "
				                          "the queue first",
				                          queue.lane, queue.name));
			}
		}
		for (auto &key : QuackapiState::Live(db).ApiKeys().Snapshot()) {
			QuackapiAuth auth;
			if (!state.GetAuth(key.auth_name, auth) || auth.kind != QuackapiAuthKind::API_KEY) {
				refuse(StringUtil::Format("the auth \"%s\" is gone, and it has API keys, which would be deleted with "
				                          "it. DROP AUTH %s if that is what you want",
				                          key.auth_name, key.auth_name));
			}
		}
	}

	QuackapiFilePlace WholeFile() const {
		return {files.files[0].first.path, files.files[0].first.shown, 0};
	}

	struct BrokenHandler {
		QuackapiHandler handler;
		string problem;
	};

	//! Why each request to a handler would fail, or an empty string.
	string Problem(Connection &connection, const QuackapiHandler &handler) {
		string sql, error;
		if (!QuackapiRequestSql(connection, handler, true, sql, error)) {
			return error;
		}
		QuackapiHandlerPlan plan;
		connection.context->RunFunctionInTransaction(
		    [&]() { plan = QuackapiPlanHandler(*connection.context, handler, sql); });
		return plan.status == QuackapiPlanStatus::BROKEN ? plan.detail : string();
	}

	//! Every handler, because a macro, a view or a policy of the file can break one of another file.
	void FindBroken() {
		for (auto &handler : QuackapiRegisteredHandlers(db)) {
			CheckGoOn();
			auto problem = Problem(con, handler);
			if (!problem.empty()) {
				broken.push_back({handler, problem});
			}
		}
		auto &state = QuackapiState::Get(db);
		auto check_auth = [&](const char *kind, const auto &list) {
			for (auto &entry : list) {
				QuackapiAuth auth;
				if (!entry.require_auth.empty() && !state.GetAuth(entry.require_auth, auth) &&
				    QuackapiState::Live(db).GetAuth(entry.require_auth, auth)) {
					QuackapiHandler handler;
					handler.kind = kind;
					handler.name = entry.name;
					broken.push_back({handler, "the auth \"" + entry.require_auth + "\" is gone"});
				}
			}
		};
		check_auth("route", *state.LiveRoutes());
		check_auth("stream", *state.LiveStreams());
		check_auth("static folder", *state.LiveStatics());
		check_auth("mount", state.SnapshotMounts());
		check_auth("graphql", state.SnapshotGraphqlRoutes());
	}

	//! Refuses the load when it broke something. What was broken before does not stop anyone.
	void CheckBroken() {
		if (broken.empty()) {
			return;
		}
		Connection requests(db);
		const auto live = QuackapiRegisteredHandlers(db);
		vector<string> names;
		QuackapiFilePlace place;
		for (auto &entry : broken) {
			auto now = std::find_if(live.begin(), live.end(), [&](const QuackapiHandler &handler) {
				return handler.kind == entry.handler.kind && handler.name == entry.handler.name;
			});
			auto text =
			    entry.handler.kind + " " + entry.handler.name +
			    (entry.handler.path.empty() ? "" : " (" + entry.handler.method + " " + entry.handler.path + ")");
			if (now != live.end() && !Problem(requests, *now).empty()) {
				rows.push_back({"broken", entry.handler.kind, entry.handler.name, WholeFile(), entry.problem});
				continue;
			}
			names.push_back(text + ": " + entry.problem);
		}
		if (!names.empty()) {
			throw LoadError(WholeFile(), ErrorData(ExceptionType::INVALID_INPUT,
			                                       "this would break " + StringUtil::Join(names, "; ")));
		}
	}

	void DescribeChanges(const vector<QuackapiDescribedDefinition> &before,
	                     const vector<QuackapiDescribedDefinition> &after) {
		std::map<QuackapiDefinitionKey, const QuackapiDescribedDefinition *> old;
		for (auto &definition : before) {
			old[definition.key] = &definition;
		}
		vector<LoadRow> changes;
		auto note = [&](const QuackapiDescribedDefinition &definition) {
			changed.insert(definition.key);
			if (definition.key.first == typeid(QuackapiRoute)) {
				changed_routes.push_back(definition.name);
			}
		};
		for (auto &definition : after) {
			auto existing = old.find(definition.key);
			const bool created = existing == old.end();
			if (created || existing->second->text != definition.text) {
				auto place = made.find(definition.key);
				changes.push_back({created ? "created" : "replaced", definition.kind, definition.name,
				                   place == made.end() ? WholeFile() : place->second, string()});
				note(definition);
			}
			if (!created) {
				old.erase(existing);
			}
		}
		for (auto &definition : before) {
			if (old.count(definition.key) > 0) {
				changes.push_back({"dropped", definition.kind, definition.name, WholeFile(), string()});
				note(definition);
			}
		}
		rows.insert(rows.begin(), changes.begin(), changes.end());
	}

	void Publish(QuackapiDefinitionCopy &copy, const vector<QuackapiDescribedDefinition> &before,
	             const vector<QuackapiDescribedDefinition> &after) {
		auto &live = QuackapiState::Live(db);
		const bool same =
		    before.size() == after.size() &&
		    std::equal(before.begin(), before.end(), after.begin(),
		               [](const QuackapiDescribedDefinition &left, const QuackapiDescribedDefinition &right) {
			               return left.key == right.key && left.text == right.text;
		               });
		std::set<string> same_logins;
		vector<string> names;
		for (auto &definition : before) {
			if (definition.key.first == typeid(QuackapiRoute)) {
				names.push_back(definition.name);
			}
			if (changed.count(definition.key) > 0) {
				continue;
			}
			if (definition.key.first == typeid(QuackapiAuth)) {
				copy.state->KeepAuthVersion(definition.name, live);
			} else if (definition.key.first == typeid(QuackapiMount)) {
				copy.state->KeepMountTargets(definition.name, live);
			} else if (definition.key.first == typeid(QuackapiLoginOptions)) {
				same_logins.insert(definition.key.second);
			}
		}
		if (!same || catalog_changed) {
			auto old = std::make_unique<QuackapiDefinitionCopy>(db);
			old->state->Lanes().Share(live.Lanes());
			auto &gate = *live.DefinitionGate();
			struct Opener {
				QuackapiDefinitionGate &gate;
				~Opener() {
					gate.Open();
				}
			} opener {gate};
			if (catalog_changed) {
				// A macro has no older version to go on with, so no request may be between two reads of it. One that
				// takes longer than this reads the new one.
				gate.Close();
				gate.WaitForRequests(std::chrono::seconds(1));
			}
			con.Commit();
			gate.Retire(std::move(old));
			for (auto &auth : copy.state->SnapshotAuths()) {
				live.ApiKeys().RenameScheme(auth.name, auth.name);
			}
			live.CopyDefinitions(*copy.state);
			QuackapiMiddlewareRegistry::Get(db).CopyDefinitions(*copy.middlewares);
			QuackapiPutLogins(db, *copy.logins, same_logins);
			gate.Renew();
		} else {
			con.Commit();
		}
		for (auto &route : changed_routes) {
			live.ClearRouteRateLimit(route);
			live.ResponseCache().Clear(route);
		}
		if (catalog_changed || !changed.empty()) {
			if (catalog_changed || changed.size() > changed_routes.size()) {
				live.ResponseCache().Clear(string());
			}
			live.TellServersOfReload(names);
			// Jobs may have been waiting for a route.
			live.JobSignal()->Notify();
		}
		Remember();
		if (!same) {
			try {
				QuackapiKeepSaved(context);
			} catch (const std::exception &ex) {
				rows.push_back({"broken", "saved definitions", string(), WholeFile(), ErrorData(ex).RawMessage()});
			}
		}
	}

	void Remember() {
		std::lock_guard<std::mutex> lock(loaded->mutex);
		std::map<string, idx_t> loads;
		for (auto &path : Covered(files)) {
			loads[path] = loaded->files[path].loads;
			loaded->files.erase(path);
		}
		// A pattern that found nothing the last time has its error under its own name.
		for (auto &pattern : asked_for) {
			auto record = loaded->files.find(pattern);
			if (record != loaded->files.end() && record->second.loads == 0) {
				loaded->files.erase(record);
			}
		}
		bool ran_before = false;
		for (auto &file : files.files) {
			auto &record = loaded->files[file.first.path];
			record.shown = file.first.shown;
			record.patterns = file.second;
			record.loads = loads[file.first.path] + 1;
			record.loaded_at = Timestamp::GetCurrentTimestamp();
			ran_before = ran_before || record.loads > 1;
		}
		for (auto &definition : made) {
			loaded->files[definition.second.path].definitions.insert(definition.first);
		}
		for (auto &statement : files.statements) {
			loaded->files[statement.place.path].statements.insert(statement.text);
		}
		for (auto &object : objects) {
			loaded->files[object.second.first].objects[object.first] = object.second.second;
		}
		// The shell has just run the file, with everything that a load leaves out.
		const bool made_something =
		    std::any_of(rows.begin(), rows.end(), [](const LoadRow &row) { return row.action == "created"; });
		if (!ran_before && !made_something) {
			rows.erase(
			    std::remove_if(rows.begin(), rows.end(), [](const LoadRow &row) { return row.action == "skipped"; }),
			    rows.end());
		}
	}

	void NoteError(const vector<string> &patterns, const LoadError &error) {
		std::lock_guard<std::mutex> lock(loaded->mutex);
		const auto path = !error.place.path.empty() ? error.place.path : patterns.empty() ? string() : patterns[0];
		auto &record = loaded->files[path];
		if (record.shown.empty()) {
			record.shown = error.place.shown;
		}
		record.error = error.Text();
		record.error_line = error.place.line;
		record.error_at = Timestamp::GetCurrentTimestamp();
	}

	DatabaseInstance &db;
	Connection &con;
	ClientContext &context;
	std::function<bool()> stopped;
	shared_ptr<LoadedFiles> loaded;

	vector<string> asked_for;
	vector<ParsedStatement> statements;
	//! The macros and views of the files now, each with its file and the statement that drops it.
	std::map<string, std::pair<string, string>> objects;
	//! What the files drop or rename again after they created it.
	std::set<string> dropped_by_file;
	std::map<QuackapiDefinitionKey, QuackapiFilePlace> made;
	std::set<QuackapiDefinitionKey> changed;
	vector<string> changed_routes;
	vector<BrokenHandler> broken;
	bool replacing = false;
	bool catalog_changed = false;
};

string ErrorText(const std::exception &ex) {
	auto mistake = dynamic_cast<const LoadError *>(&ex);
	return mistake ? mistake->Text() : ErrorData(ex).RawMessage();
}

//! Another change was under way. The same load can work a moment later.
bool IsConflict(const std::exception &ex) {
	auto mistake = dynamic_cast<const LoadError *>(&ex);
	return (mistake ? mistake->error.Type() : ErrorData(ex).Type()) == ExceptionType::TRANSACTION;
}

//! What a server says about a load: one line on what changed, and one for each statement that needs attention.
void PrintLoad(const FileLoad &load, bool always) {
	string counts;
	for (auto action : {"created", "replaced", "dropped"}) {
		const auto count =
		    std::count_if(load.rows.begin(), load.rows.end(), [&](const LoadRow &row) { return row.action == action; });
		if (count > 0) {
			counts += (counts.empty() ? "" : ", ") + std::to_string(count) + " " + action;
		}
	}
	vector<string> names;
	for (auto &file : load.files.files) {
		names.push_back(file.first.shown);
	}
	if (!counts.empty() || always) {
		fprintf(stderr, "quackapi: loaded %s: %s\n", QuackapiJoinNames(names).c_str(),
		        counts.empty() ? "nothing changed" : counts.c_str());
	}
	for (auto &row : load.rows) {
		if (row.action == "skipped") {
			fprintf(stderr, "quackapi: %s: %s did not run: %s\n", row.place.ToString().c_str(), row.name.c_str(),
			        row.detail.c_str());
		} else if (row.action == "broken") {
			fprintf(stderr, "quackapi: %s %s does not work: %s\n", row.kind.c_str(), row.name.c_str(),
			        row.detail.c_str());
		}
	}
}

//! Loads files for a query. The load has a connection of its own, and stops when the query does.
void LoadInQuery(ClientContext &query, const char *function, const vector<string> &patterns,
                 const std::function<void(FileLoad &)> &use) {
	if (query.registered_state->Get<LoadingState>(LoadingState::KEY)) {
		throw InvalidInputException("%s: a file that is being loaded cannot load another one. Use .read, or name both "
		                            "files",
		                            function);
	}
	auto request = query.registered_state->Get<QuackapiHttpRequestState>("quackapi.http_request");
	if (!request && !query.transaction.IsAutoCommit()) {
		throw InvalidInputException("%s takes effect at once and cannot be rolled back, so it does not work after "
		                            "BEGIN",
		                            function);
	}
	if (request && request->definitions) {
		request->definitions->LetGo();
	}
	Connection con(*query.db);
	con.context->registered_state->GetOrCreate<LoadingState>(LoadingState::KEY);
	if (QuackapiInsideRequest(query)) {
		// The client may have written the file.
		con.context->registered_state->GetOrCreate<QuackapiHttpRequestState>("quackapi.http_request");
	}
	QuackapiQueryDeadline deadline(con, QuackapiContextDeadline(query), &query, false);
	FileLoad load(*query.db, con, [&]() { return query.IsInterrupted() || deadline.Expired(); });
	try {
		load.Run(patterns);
	} catch (const LoadError &error) {
		if (request) {
			// The client may be anyone, and the reason holds SQL and paths.
			fprintf(stderr, "quackapi: %s\nquackapi: the API stays as it was\n", error.Text().c_str());
			throw InvalidInputException("%s: the API stays as it was. quackapi_reloads() has the reason", function);
		}
		throw InvalidInputException(error.Text());
	}
	use(load);
}

vector<LoadRow> LoadRows(ClientContext &context, const vector<Value> &arguments) {
	vector<LoadRow> rows;
	LoadInQuery(context, "quackapi_load", QuackapiReadFileNames("quackapi_load", arguments[0]),
	            [&](FileLoad &load) { rows = std::move(load.rows); });
	return rows;
}

struct FileRow {
	LoadedFile file;
	bool watched;
};

vector<FileRow> FileRows(ClientContext &context, const vector<Value> &) {
	auto loaded = LoadedFiles::Get(*context.db);
	std::lock_guard<std::mutex> lock(loaded->mutex);
	vector<FileRow> rows;
	for (auto &file : loaded->files) {
		const bool watched = loaded->watched.count(file.first) > 0 ||
		                     std::any_of(file.second.patterns.begin(), file.second.patterns.end(),
		                                 [&](const string &pattern) { return loaded->watched.count(pattern) > 0; });
		rows.push_back({file.second, watched});
	}
	return rows;
}

Value LineOrNull(idx_t line) {
	return line == 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(NumericCast<int64_t>(line));
}
Value TimeOrNull(timestamp_t time) {
	return time.value == 0 ? Value(LogicalType::TIMESTAMP_TZ) : Value::TIMESTAMPTZ(timestamp_tz_t(time.value));
}

} // namespace

vector<string> QuackapiReadFileNames(const string &function, const Value &argument) {
	vector<string> names;
	auto add = [&](const Value &value) {
		if (value.IsNull() || value.type().id() != LogicalTypeId::VARCHAR || StringValue::Get(value).empty()) {
			throw InvalidInputException("%s expects the path of a SQL file, a pattern such as 'api/*.sql', or a list "
			                            "of them",
			                            function);
		}
		names.push_back(StringValue::Get(value));
	};
	if (!argument.IsNull() && argument.type().id() == LogicalTypeId::LIST &&
	    !ListValue::GetChildren(argument).empty()) {
		for (auto &child : ListValue::GetChildren(argument)) {
			add(child);
		}
	} else {
		add(argument);
	}
	return names;
}

QuackapiFileStates QuackapiLoadForServer(ClientContext &context, const vector<string> &files) {
	for (auto &file : files) {
		if (FileSystem::IsRemoteFile(file)) {
			throw InvalidInputException("quackapi_serve: reload watches local files, and %s is not one. "
			                            "quackapi_load() can load it",
			                            file);
		}
	}
	QuackapiFileStates states;
	LoadInQuery(context, "quackapi_serve(reload := ...)", files, [&](FileLoad &load) {
		PrintLoad(load, false);
		states = load.files.states;
	});
	return states;
}

//===--------------------------------------------------------------------===//
// Watching
//===--------------------------------------------------------------------===//

//! Shared with the thread, which may outlive the reloader: see the destructor.
struct QuackapiReloader::Shared {
	weak_ptr<DatabaseInstance> db;
	QuackapiReloadOptions options;
	vector<string> watched;

	std::mutex mutex;
	std::condition_variable wake;
	bool stopping = false;

	//! What the last load read, whether it worked or not.
	QuackapiFileStates tried;
	QuackapiFileStates seen;
	string printed;
	idx_t conflicts = 0;

	bool Stopping() {
		std::lock_guard<std::mutex> lock(mutex);
		return stopping;
	}

	void Look() {
		auto live = db.lock();
		if (!live) {
			return;
		}
		Connection con(*live);
		con.context->registered_state->GetOrCreate<LoadingState>(LoadingState::KEY);
		auto states = LookAtFiles(FileSystem::GetFileSystem(*con.context), options.files, tried);
		// The same twice: an editor may be halfway through writing it, or between removing and renaming it.
		const bool settled = states == seen;
		seen = states;
		if (!settled || states == tried) {
			return;
		}
		QuackapiQueryDeadline deadline(con, std::chrono::steady_clock::now() + std::chrono::hours(24), nullptr, false);
		deadline.WatchDisconnect([this]() { return Stopping(); });
		FileLoad load(*live, con, [this]() { return Stopping(); });
		try {
			load.Run(options.files);
			tried = load.files.states;
			seen = tried;
			conflicts = 0;
			PrintLoad(load, !printed.empty());
			printed.clear();
		} catch (const std::exception &ex) {
			constexpr idx_t PATIENCE = 10;
			if (Stopping() || (IsConflict(ex) && ++conflicts < PATIENCE)) {
				return;
			}
			if (!IsConflict(ex)) {
				tried = states;
				// A file that .read names is part of it, also when the mistake is in there.
				for (auto &file : load.files.states) {
					tried.insert(file);
				}
				seen = tried;
				conflicts = 0;
			}
			const auto text = ErrorText(ex);
			if (text != printed) {
				fprintf(stderr, "quackapi: %s\nquackapi: the API stays as it was\n", text.c_str());
				printed = text;
			}
		}
	}
};

QuackapiReloader::QuackapiReloader(DatabaseInstance &db, QuackapiReloadOptions options)
    : shared(std::make_shared<Shared>()) {
	shared->db = db.shared_from_this();
	shared->tried = options.loaded;
	shared->seen = options.loaded;
	auto &fs = FileSystem::GetFileSystem(db);
	for (auto &file : options.files) {
		shared->watched.push_back(AbsolutePath(fs, file));
	}
	shared->options = std::move(options);
	{
		auto loaded = LoadedFiles::Get(db);
		std::lock_guard<std::mutex> lock(loaded->mutex);
		loaded->watched.insert(shared->watched.begin(), shared->watched.end());
	}
	worker = std::thread([shared = shared]() {
		std::unique_lock<std::mutex> lock(shared->mutex);
		while (!shared->wake.wait_for(lock, std::chrono::milliseconds(400), [&] { return shared->stopping; })) {
			lock.unlock();
			try {
				shared->Look();
			} catch (const std::exception &ex) {
				const auto text = ErrorText(ex);
				if (text != shared->printed && !shared->Stopping()) {
					fprintf(stderr, "quackapi: cannot watch for changes: %s\n", text.c_str());
					shared->printed = text;
				}
			}
			lock.lock();
		}
	});
}

void QuackapiReloader::RequestStop() {
	{
		std::lock_guard<std::mutex> lock(shared->mutex);
		shared->stopping = true;
	}
	shared->wake.notify_all();
}

QuackapiReloader::~QuackapiReloader() {
	RequestStop();
	if (worker.get_id() == std::this_thread::get_id()) {
		// A load held the last reference to the database, so the database is closing on this thread.
		worker.detach();
		return;
	}
	worker.join();
	auto db = shared->db.lock();
	if (db) {
		auto loaded = LoadedFiles::Get(*db);
		std::lock_guard<std::mutex> lock(loaded->mutex);
		for (auto &file : shared->watched) {
			auto entry = loaded->watched.find(file);
			if (entry != loaded->watched.end()) {
				loaded->watched.erase(entry);
			}
		}
	}
}

void RegisterQuackapiReload(ExtensionLoader &loader) {
	const auto text = LogicalType::VARCHAR;
	QuackapiRegister(loader, QuackapiListing<LoadRow>::Function("quackapi_load", {LogicalType::ANY},
	                                                            {{"action", text},
	                                                             {"kind", text},
	                                                             {"name", text},
	                                                             {"file", text},
	                                                             {"line", LogicalType::BIGINT},
	                                                             {"detail", text}},
	                                                            LoadRows, [](const LoadRow &row) -> vector<Value> {
		                                                            return {Value(row.action),
		                                                                    Value(row.kind),
		                                                                    QuackapiTextOrNull(row.name),
		                                                                    Value(row.place.shown),
		                                                                    LineOrNull(row.place.line),
		                                                                    QuackapiTextOrNull(row.detail)};
	                                                            }));
	QuackapiRegister(loader,
	                 QuackapiListing<FileRow>::Function("quackapi_reloads", {},
	                                                    {{"file", text},
	                                                     {"watched", LogicalType::BOOLEAN},
	                                                     {"loaded_at", LogicalType::TIMESTAMP_TZ},
	                                                     {"loads", LogicalType::BIGINT},
	                                                     {"error", text},
	                                                     {"error_line", LogicalType::BIGINT},
	                                                     {"error_at", LogicalType::TIMESTAMP_TZ}},
	                                                    FileRows, [](const FileRow &row) -> vector<Value> {
		                                                    return {Value(row.file.shown),
		                                                            Value::BOOLEAN(row.watched),
		                                                            TimeOrNull(row.file.loaded_at),
		                                                            Value::BIGINT(NumericCast<int64_t>(row.file.loads)),
		                                                            QuackapiTextOrNull(row.file.error),
		                                                            LineOrNull(row.file.error_line),
		                                                            TimeOrNull(row.file.error_at)};
	                                                    }));
}

} // namespace duckdb
