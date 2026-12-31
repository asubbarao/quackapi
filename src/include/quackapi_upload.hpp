#pragma once

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector.hpp"

#include <mutex>

namespace duckdb {

class ClientContext;
class Connection;
class DatabaseInstance;
class ExtensionLoader;
struct QuackapiRoute;

//! The private folder that a database keeps the uploads of running requests in. It holds a lock on a file inside, which
//! tells the next process whether the folder was left behind by a process that is gone.
class QuackapiUploadFolder {
public:
	//! Makes a new one inside of `parent`, which is made too when it is not there.
	explicit QuackapiUploadFolder(string parent);
	~QuackapiUploadFolder();
	QuackapiUploadFolder(const QuackapiUploadFolder &) = delete;
	QuackapiUploadFolder &operator=(const QuackapiUploadFolder &) = delete;

	//! Makes an empty file that only this user can read, with a random name.
	unique_ptr<FileHandle> NewFile();
	const string &Parent() const {
		return parent;
	}
	//! Deletes the folders in `parent` whose process is gone.
	static void RemoveAbandoned(const string &parent);

private:
	bool TryMake();

	const unique_ptr<FileSystem> fs;
	const string parent;
	bool made_parent = false;
	string path;
#ifdef _WIN32
	unique_ptr<FileHandle> lock;
#else
	int lock = -1;
#endif
};

//! The upload folder of a database, made with its first upload.
class QuackapiUploadStore {
public:
	shared_ptr<QuackapiUploadFolder> Folder(DatabaseInstance &db);
	//! Deletes the folder, or lets the last request that has a file in it do so.
	void Close();
	//! For the start of a server: deletes what killed processes left.
	static void RemoveAbandoned(DatabaseInstance &db);

private:
	std::mutex mutex;
	shared_ptr<QuackapiUploadFolder> folder;
};

//! One file of a request on disk. Deleted with this object.
struct QuackapiReceivedFile {
	~QuackapiReceivedFile();

	shared_ptr<QuackapiUploadFolder> folder;
	//! The field of the form. Empty for a body that is no form.
	string field;
	//! What the client calls it, and says it is. NULL when it did not say.
	Value filename;
	Value content_type;
	idx_t size = 0;
	string path;
};

//! Why a body was not received.
struct QuackapiReceiveError {
	int status = 0;
	string detail;
};

//! The body of a request on its way to disk, and what became of it. The files live as long as this does.
class QuackapiReceivedBody {
public:
	//! `max_text` bounds the text fields of a form, which stay in memory.
	QuackapiReceivedBody(DatabaseInstance &db, const QuackapiRoute &route, idx_t expected_bytes, idx_t max_text);
	~QuackapiReceivedBody();
	QuackapiReceivedBody(const QuackapiReceivedBody &) = delete;
	QuackapiReceivedBody &operator=(const QuackapiReceivedBody &) = delete;

	//! Begins a file. False, with Error() set, when there can be none.
	bool BeginFile(const string &field, Value filename, Value content_type);
	//! Begins a part of a form: a file that the route takes, a text field, or a file that nobody asked for.
	bool BeginPart(const string &field, const string &filename, const string &content_type);
	bool Write(const char *data, idx_t size);
	//! After the last byte.
	bool Finish();

	const QuackapiReceiveError &Error() const {
		return error;
	}
	const vector<shared_ptr<QuackapiReceivedFile>> &Files() const {
		return files;
	}
	//! The fields with files that the route does not take, which are not kept.
	const vector<string> &UnknownFields() const {
		return unknown_fields;
	}
	idx_t Bytes() const {
		return bytes;
	}
	//! A hash of all files. Only for a route with IDEMPOTENT.
	const string &Digest() const {
		return digest;
	}

	//! Gives one of the files the name `name` in `folder`, where it stays if the request goes well. Again with the same
	//! arguments, it does nothing. Throws.
	string Keep(ClientContext &context, const string &path, const string &folder, const string &name);
	//! The request went well.
	void Commit();

private:
	struct Hash;
	bool Fail(int status, const string &detail);
	bool CheckRoom(idx_t more);

	enum class Part : uint8_t { NONE, FILE, TEXT, UNKNOWN };
	DatabaseInstance &db;
	const vector<string> fields;
	const idx_t expected_bytes;
	const idx_t max_text;
	Part part = Part::NONE;
	idx_t parts = 0;
	idx_t bytes = 0;
	idx_t text_bytes = 0;
	idx_t room_checked_at = 0;
	unique_ptr<FileHandle> writing;
	vector<shared_ptr<QuackapiReceivedFile>> files;
	vector<string> unknown_fields;
	QuackapiReceiveError error;
	unique_ptr<Hash> hash;
	string digest;
	struct KeptFile {
		string source;
		string target;
	};
	std::mutex keep_mutex;
	vector<KeptFile> kept;
	bool committed = false;
};

//! Whether the route has its body, or the files in it, written to disk: PARAM ... FILE, and BODY CSV, NDJSON or
//! PARQUET.
bool QuackapiRouteReceivesFiles(const QuackapiRoute &route);

//! Whether a path is that of a file in an upload folder.
bool QuackapiIsUploadPath(const string &path);

//! Lets quackapi_keep_file() on this connection keep the files of this request.
void QuackapiSetReceivedBody(Connection &connection, shared_ptr<QuackapiReceivedBody> received);
//! Null when the connection answers no request that has files.
shared_ptr<QuackapiReceivedBody> QuackapiGetReceivedBody(ClientContext &context);

//! quackapi_keep_file(path, folder, name).
void RegisterQuackapiKeepFileFunction(ExtensionLoader &loader);

} // namespace duckdb
