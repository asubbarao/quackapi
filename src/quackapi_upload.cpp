#include "quackapi_upload.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/vector_operations/generic_executor.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mbedtls_wrapper.hpp"
#include "quackapi_answer.hpp"
#include "quackapi_body_format.hpp"
#include "quackapi_jobs.hpp"
#include "quackapi_param.hpp"
#include "quackapi_state.hpp"
#include "quackapi_util.hpp"
#include "quackapi_validation.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace duckdb {

static constexpr const char *FOLDER_PREFIX = "quackapi-uploads-";
static constexpr const char *LOCK_NAME = "lock";
//! A folder without a lock file is either being made, or was left by a process killed while it made it.
static constexpr int64_t UNLOCKED_FOLDER_SECONDS = 3600;
//! Uploads leave this much of the disk to the database.
static constexpr idx_t DISK_RESERVE = idx_t(64) << 20;
//! How much arrives between two looks at the free space. Many uploads at once must not use up the reserve between them.
static constexpr idx_t ROOM_CHECK_BYTES = idx_t(256) << 10;
//! A form with more parts than this is refused, as it is when it is kept in memory.
static constexpr idx_t MAX_PARTS = 1024;

//===--------------------------------------------------------------------===//
// The folder
//===--------------------------------------------------------------------===//

//! Deletes a folder of ours, and the lock in it last.
static void RemoveFolder(FileSystem &fs, const string &path) {
	vector<string> names;
	fs.ListFiles(path, [&](const string &name, bool is_directory) {
		if (!is_directory && name != LOCK_NAME) {
			names.push_back(name);
		}
	});
	for (auto &name : names) {
		fs.TryRemoveFile(fs.JoinPath(path, name));
	}
}

#ifdef _WIN32

static FileOpenFlags LockFlags() {
	return FileOpenFlags(FileOpenFlags::FILE_FLAGS_READ | FileOpenFlags::FILE_FLAGS_WRITE) | FileLockType::WRITE_LOCK;
}

bool QuackapiUploadFolder::TryMake() {
	fs->CreateDirectory(path);
	lock = fs->OpenFile(fs->JoinPath(path, LOCK_NAME), LockFlags() | FileOpenFlags::FILE_FLAGS_FILE_CREATE_NEW);
	return true;
}

QuackapiUploadFolder::~QuackapiUploadFolder() {
	try {
		RemoveFolder(*fs, path);
		lock.reset();
		fs->RemoveDirectory(path);
		if (made_parent) {
			fs->RemoveDirectoryExtended(parent, RemoveDirectoryOptions());
		}
	} catch (std::exception &) { // NOLINT: the next start tries again
	}
}

static void RemoveIfAbandoned(FileSystem &fs, const string &path) {
	try {
		// Fails while the process that made it holds it.
		auto lock = fs.OpenFile(fs.JoinPath(path, LOCK_NAME), LockFlags());
		RemoveFolder(fs, path);
		lock.reset();
		fs.RemoveDirectory(path);
	} catch (std::exception &) { // NOLINT: in use
	}
}

#else

//! Takes the lock of an open lock file. False when another process has it, or has deleted it meanwhile.
static bool TakeLock(int file) {
	struct stat info;
	return flock(file, LOCK_EX | LOCK_NB) == 0 && fstat(file, &info) == 0 && info.st_nlink > 0;
}

bool QuackapiUploadFolder::TryMake() {
	if (mkdir(path.c_str(), 0700) != 0) {
		if (errno == EEXIST) {
			return false;
		}
		throw IOException("quackapi: cannot make the upload folder \"%s\": %s", path, strerror(errno));
	}
	lock = open((path + "/" + LOCK_NAME).c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (lock < 0) {
		const auto reason = errno;
		rmdir(path.c_str());
		throw IOException("quackapi: cannot use the upload folder \"%s\": %s", path, strerror(reason));
	}
	if (TakeLock(lock)) {
		return true;
	}
	// Another process that was cleaning up took it for an abandoned one.
	close(lock);
	lock = -1;
	return false;
}

QuackapiUploadFolder::~QuackapiUploadFolder() {
	if (lock < 0) {
		return;
	}
	try {
		RemoveFolder(*fs, path);
	} catch (std::exception &) { // NOLINT: the next start tries again
	}
	unlink((path + "/" + LOCK_NAME).c_str());
	rmdir(path.c_str());
	close(lock);
	if (made_parent) {
		// Only when it is empty.
		rmdir(parent.c_str());
	}
}

static void RemoveIfAbandoned(FileSystem &fs, const string &path) {
	struct stat info;
	if (lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid()) {
		return;
	}
	const auto lock_path = path + "/" + LOCK_NAME;
	const int lock = open(lock_path.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC);
	if (lock < 0) {
		if (errno == ENOENT && time(nullptr) - info.st_mtime > UNLOCKED_FOLDER_SECONDS) {
			RemoveFolder(fs, path);
			rmdir(path.c_str());
		}
		return;
	}
	if (TakeLock(lock)) {
		RemoveFolder(fs, path);
		unlink(lock_path.c_str());
		rmdir(path.c_str());
	}
	close(lock);
}

#endif

QuackapiUploadFolder::QuackapiUploadFolder(string parent_p)
    : fs(FileSystem::CreateLocal()), parent(std::move(parent_p)) {
	if (!fs->DirectoryExists(parent)) {
		fs->CreateDirectoriesRecursive(parent);
		made_parent = true;
	}
	for (idx_t attempt = 0; attempt < 10; attempt++) {
		path = fs->JoinPath(parent, FOLDER_PREFIX + QuackapiSecureRandomHex(16));
		if (TryMake()) {
			return;
		}
	}
	throw IOException("quackapi: cannot make an upload folder in \"%s\"", parent);
}

unique_ptr<FileHandle> QuackapiUploadFolder::NewFile() {
	return fs->OpenFile(fs->JoinPath(path, QuackapiSecureRandomHex(16)), FileOpenFlags::FILE_FLAGS_WRITE |
	                                                                         FileOpenFlags::FILE_FLAGS_FILE_CREATE_NEW |
	                                                                         FileOpenFlags::FILE_FLAGS_PRIVATE);
}

void QuackapiUploadFolder::RemoveAbandoned(const string &parent) {
	auto fs = FileSystem::CreateLocal();
	if (!fs->DirectoryExists(parent)) {
		return;
	}
	vector<string> folders;
	fs->ListFiles(parent, [&](const string &name, bool is_directory) {
		if (is_directory && StringUtil::StartsWith(name, FOLDER_PREFIX)) {
			folders.push_back(fs->JoinPath(parent, name));
		}
	});
	for (auto &folder : folders) {
		RemoveIfAbandoned(*fs, folder);
	}
}

bool QuackapiIsUploadPath(const string &path) {
	return StringUtil::Contains(path, string("/") + FOLDER_PREFIX) ||
	       StringUtil::Contains(path, string("\\") + FOLDER_PREFIX);
}

//! DuckDB's temp_directory, as a path that stays the same when the process changes its folder. Without one, the
//! system's.
static string UploadParent(DatabaseInstance &db) {
	auto fs = FileSystem::CreateLocal();
	auto parent = BufferManager::GetBufferManager(db).GetTemporaryDirectory();
	for (auto name : {"TMPDIR", "TEMP", "TMP"}) {
		if (parent.empty()) {
			parent = FileSystem::GetEnvVariable(name);
		}
	}
	if (parent.empty()) {
		parent = "/tmp";
	}
	parent = fs->ExpandPath(parent);
	return fs->IsPathAbsolute(parent) ? parent : fs->JoinPath(FileSystem::GetWorkingDirectory(), parent);
}

shared_ptr<QuackapiUploadFolder> QuackapiUploadStore::Folder(DatabaseInstance &db) {
	const auto parent = UploadParent(db);
	std::lock_guard<std::mutex> guard(mutex);
	if (!folder || folder->Parent() != parent) {
		// With enable_external_access = false DuckDB opens files in its own temp_directory and nowhere else.
		if (!DBConfig::GetConfig(db).CanAccessFile(parent, FileType::FILE_TYPE_DIR)) {
			throw IOException("quackapi: uploads are kept in \"%s\", and SQL may not read files there. SET "
			                  "temp_directory before enable_external_access = false",
			                  parent);
		}
		RemoveAbandoned(db);
		folder = make_shared_ptr<QuackapiUploadFolder>(parent);
	}
	return folder;
}

void QuackapiUploadStore::Close() {
	std::lock_guard<std::mutex> guard(mutex);
	folder.reset();
}

void QuackapiUploadStore::RemoveAbandoned(DatabaseInstance &db) {
	try {
		QuackapiUploadFolder::RemoveAbandoned(UploadParent(db));
	} catch (std::exception &) { // NOLINT: what is left there takes room, and nothing else
	}
}

QuackapiReceivedFile::~QuackapiReceivedFile() {
	try {
		FileSystem::CreateLocal()->TryRemoveFile(path);
	} catch (std::exception &) { // NOLINT: the folder is deleted later
	}
}

//===--------------------------------------------------------------------===//
// Receiving
//===--------------------------------------------------------------------===//

struct QuackapiReceivedBody::Hash {
	duckdb_mbedtls::MbedTlsWrapper::SHA256State state;

	//! With its length in front, so that no two lists of texts give the same bytes.
	void Text(const string &text) {
		state.AddString(std::to_string(text.size()) + ":" + text);
	}
};

static vector<string> FileFields(const QuackapiRoute &route) {
	vector<string> fields;
	for (auto &param : route.params) {
		if (QuackapiIsFile(param)) {
			fields.push_back(param.external_name.empty() ? param.name : param.external_name);
		}
	}
	return fields;
}

bool QuackapiRouteReceivesFiles(const QuackapiRoute &route) {
	return std::any_of(route.params.begin(), route.params.end(), QuackapiIsFile) || QuackapiBodyNeedsFile(route);
}

QuackapiReceivedBody::QuackapiReceivedBody(DatabaseInstance &db_p, const QuackapiRoute &route, idx_t expected_bytes_p,
                                           idx_t max_text_p)
    : db(db_p), fields(FileFields(route)), expected_bytes(expected_bytes_p), max_text(max_text_p),
      hash(route.idempotency_header.empty() ? nullptr : make_uniq<Hash>()) {
}

QuackapiReceivedBody::~QuackapiReceivedBody() {
	if (committed) {
		return;
	}
	for (auto &file : kept) {
		try {
			FileSystem::CreateLocal()->TryRemoveFile(file.target);
		} catch (std::exception &ex) {
			fprintf(stderr, "quackapi: cannot remove a file of a failed request: %s\n",
			        ErrorData(ex).Message().c_str());
		}
	}
}

bool QuackapiReceivedBody::Fail(int status, const string &detail) {
	error = {status, detail};
	return false;
}

bool QuackapiReceivedBody::CheckRoom(idx_t more) {
	auto available = FileSystem::GetAvailableDiskSpace(files.back()->folder->Parent());
	if (available.IsValid() && available.GetIndex() < more + DISK_RESERVE) {
		return Fail(507, "The server has no room for this body");
	}
	room_checked_at = bytes;
	return true;
}

bool QuackapiReceivedBody::BeginFile(const string &field, Value filename, Value content_type) {
	try {
		auto file = make_shared_ptr<QuackapiReceivedFile>();
		file->folder = QuackapiState::Get(db).UploadStore().Folder(db);
		file->field = field;
		file->filename = std::move(filename);
		file->content_type = std::move(content_type);
		writing = file->folder->NewFile();
		file->path = writing->GetPath();
		if (hash) {
			hash->Text(field);
			hash->Text(file->filename.ToString());
			hash->Text(file->content_type.ToString());
		}
		files.push_back(std::move(file));
	} catch (std::exception &ex) {
		fprintf(stderr, "quackapi: cannot keep an upload: %s\n", ErrorData(ex).Message().c_str());
		return Fail(500, "The server could not keep the body");
	}
	part = Part::FILE;
	return CheckRoom(expected_bytes > bytes ? expected_bytes - bytes : 0);
}

bool QuackapiReceivedBody::BeginPart(const string &field, const string &filename, const string &content_type) {
	if (++parts > MAX_PARTS) {
		return Fail(413, "The form has more than " + std::to_string(MAX_PARTS) + " parts");
	}
	writing.reset();
	if (filename.empty()) {
		part = Part::TEXT;
		text_bytes += field.size();
		return true;
	}
	if (std::none_of(fields.begin(), fields.end(),
	                 [&](const string &known) { return StringUtil::CIEquals(known, field); })) {
		part = Part::UNKNOWN;
		unknown_fields.push_back(field);
		return true;
	}
	if (!Value::StringIsValid(filename) || !Value::StringIsValid(content_type)) {
		return Fail(422, "The name and type of a file have to be UTF-8 text");
	}
	return BeginFile(field, Value(filename), Value(content_type));
}

bool QuackapiReceivedBody::Write(const char *data, idx_t size) {
	bytes += size;
	if (part == Part::TEXT) {
		text_bytes += size;
		return text_bytes <= max_text || Fail(413, "The text fields of the form are too large: the limit is " +
		                                               std::to_string(max_text) + " bytes");
	}
	if (part != Part::FILE) {
		return true;
	}
	if (bytes - room_checked_at >= ROOM_CHECK_BYTES && !CheckRoom(size)) {
		return false;
	}
	auto &file = *files.back();
	try {
		idx_t written = 0;
		while (written < size) {
			const auto count = writing->Write(const_cast<char *>(data) + written, size - written); // NOLINT
			if (count <= 0) {
				throw IOException("nothing was written");
			}
			written += NumericCast<idx_t>(count);
		}
	} catch (std::exception &ex) {
		ErrorData failed(ex);
		fprintf(stderr, "quackapi: cannot write an upload: %s\n", failed.Message().c_str());
		auto &info = failed.ExtraInfo();
		auto reason = info.find("errno");
		bool full = reason != info.end() && reason->second == std::to_string(ENOSPC);
#ifdef EDQUOT
		full = full || (reason != info.end() && reason->second == std::to_string(EDQUOT));
#endif
		return full ? Fail(507, "The server has no room for this body")
		            : Fail(500, "The server could not keep the body");
	}
	file.size += size;
	if (hash) {
		hash->state.AddBytes(const_data_ptr_cast(data), size);
	}
	return true;
}

bool QuackapiReceivedBody::Finish() {
	try {
		if (writing) {
			writing->Close();
		}
	} catch (std::exception &ex) {
		fprintf(stderr, "quackapi: cannot write an upload: %s\n", ErrorData(ex).Message().c_str());
		return Fail(500, "The server could not keep the body");
	}
	writing.reset();
	if (hash) {
		// Which bytes belong to which file.
		for (auto &file : files) {
			hash->Text(std::to_string(file->size));
		}
		digest = QuackapiHex(hash->state.Finalize());
	}
	return true;
}

//===--------------------------------------------------------------------===//
// quackapi_keep_file()
//===--------------------------------------------------------------------===//

//! Only a plain name: it can come from the client, and must not lead out of the folder or hide the file.
static bool IsPlainFileName(const string &name) {
	if (name.empty() || name.size() > 255 || name[0] == '.') {
		return false;
	}
	return std::none_of(name.begin(), name.end(), [](char c) {
		return c == '/' || c == '\\' || c == ':' || static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
	});
}

//! Copies a file to a path where there is none. False when there is one.
static bool CopyToNewFile(ClientContext &context, FileSystem &fs, const string &source, const string &target) {
	auto from = fs.OpenFile(source, FileOpenFlags::FILE_FLAGS_READ);
	auto to = fs.OpenFile(target, FileOpenFlags::FILE_FLAGS_WRITE | FileOpenFlags::FILE_FLAGS_FILE_CREATE_NEW |
	                                  FileOpenFlags::FILE_FLAGS_PRIVATE | FileOpenFlags::FILE_FLAGS_EXCLUSIVE_CREATE |
	                                  FileOpenFlags::FILE_FLAGS_NULL_IF_EXISTS);
	if (!to) {
		return false;
	}
	try {
		vector<char> buffer(idx_t(1) << 20);
		while (true) {
			context.BlockingInterruptCheck();
			const auto count = from->Read(buffer.data(), buffer.size());
			if (count <= 0) {
				break;
			}
			idx_t written = 0;
			while (written < NumericCast<idx_t>(count)) {
				written += NumericCast<idx_t>(to->Write(buffer.data() + written, NumericCast<idx_t>(count) - written));
			}
		}
		to->Close();
	} catch (...) {
		to.reset();
		fs.TryRemoveFile(target);
		throw;
	}
	return true;
}

string QuackapiReceivedBody::Keep(ClientContext &context, const string &path, const string &folder,
                                  const string &name) {
	std::lock_guard<std::mutex> guard(keep_mutex);
	auto file = std::find_if(files.begin(), files.end(),
	                         [&](const shared_ptr<QuackapiReceivedFile> &file) { return file->path == path; });
	if (file == files.end()) {
		throw InvalidInputException(
		    "quackapi_keep_file: the first argument must be the path of a file that this request "
		    "sent, as in $file.path");
	}
	if (!IsPlainFileName(name)) {
		QuackapiThrowAnswer(422, "The file needs a name of at most 255 bytes, without slashes, colons and control "
		                         "characters, that does not start with a dot");
	}
	auto fs = FileSystem::CreateLocal();
	const auto directory = fs->ExpandPath(folder);
	const auto target = fs->JoinPath(directory, name);
	for (auto &earlier : kept) {
		if (earlier.source == path && earlier.target == target) {
			return target;
		}
	}
	if (!DBConfig::GetConfig(context).CanAccessFile(target, FileType::FILE_TYPE_REGULAR)) {
		throw PermissionException("quackapi_keep_file: the folder is not one that this database may write to");
	}
	if (directory.empty() || !fs->DirectoryExists(directory)) {
		throw IOException("quackapi_keep_file: the folder does not exist");
	}
	bool exists = false;
	bool linked = false;
#ifndef _WIN32
	// The same bytes under a second name, without a copy. Not on every file system, and not from one to another.
	linked = link(path.c_str(), target.c_str()) == 0;
	exists = !linked && errno == EEXIST;
#endif
	if (!linked && !exists) {
		try {
			exists = !CopyToNewFile(context, *fs, path, target);
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &ex) {
			fprintf(stderr, "quackapi: cannot keep a file: %s\n", ErrorData(ex).Message().c_str());
			throw IOException("quackapi_keep_file: the file could not be written");
		}
	}
	if (exists) {
		QuackapiThrowAnswer(409, "There is already a file with this name");
	}
	kept.push_back({path, target});
	return target;
}

void QuackapiReceivedBody::Commit() {
	std::lock_guard<std::mutex> guard(keep_mutex);
	committed = true;
}

namespace {

struct ReceivedBodyState : public ClientContextState {
	static constexpr const char *KEY = "quackapi.received_body";
	shared_ptr<QuackapiReceivedBody> received;
};

void KeepFileFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	for (idx_t row = 0; row < args.size(); row++) {
		auto path = args.GetValue(0, row);
		if (path.IsNull()) {
			// A file that the client may leave out.
			result.SetValue(row, Value(LogicalType::VARCHAR));
			continue;
		}
		auto folder = args.GetValue(1, row);
		auto name = args.GetValue(2, row);
		if (folder.IsNull()) {
			throw InvalidInputException("quackapi_keep_file: the folder is NULL");
		}
		auto received = QuackapiGetReceivedBody(context);
		if (!received) {
			throw InvalidInputException("quackapi_keep_file() works only in the SQL of a route with PARAM ... FILE");
		}
		result.SetValue(row, Value(received->Keep(context, StringValue::Get(path), StringValue::Get(folder),
		                                          name.IsNull() ? string() : StringValue::Get(name))));
	}
}

} // namespace

constexpr const char *ReceivedBodyState::KEY;

void QuackapiSetReceivedBody(Connection &connection, shared_ptr<QuackapiReceivedBody> received) {
	connection.context->registered_state->GetOrCreate<ReceivedBodyState>(ReceivedBodyState::KEY)->received =
	    std::move(received);
}

shared_ptr<QuackapiReceivedBody> QuackapiGetReceivedBody(ClientContext &context) {
	auto state = context.registered_state->Get<ReceivedBodyState>(ReceivedBodyState::KEY);
	return state ? state->received : nullptr;
}

void RegisterQuackapiKeepFileFunction(ExtensionLoader &loader) {
	ScalarFunction keep("quackapi_keep_file", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	                    LogicalType::VARCHAR, KeepFileFunction);
	keep.SetVolatile();
	keep.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	RegisterFallible(loader, keep);
}

} // namespace duckdb
