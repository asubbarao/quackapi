// Fuzzes a real quackapi_serve() over a loopback socket: one input is the raw bytes one client
// sends. The server runs in this process, so libFuzzer sees its coverage and a crash on any of
// its threads saves the input that was in flight. See README.md.
//
// Besides crashes and sanitizer reports, these answers are failures:
//   - no answer within ANSWER_TIMEOUT_SEC
//   - bytes that are not a well-formed HTTP response
//   - a 500: no route in routes.sql can fail, so client input got through as a server error
//   - an application/json or application/problem+json body that is not JSON (which includes text that is not UTF-8)
//   - another response after one that said Connection: close
//   - a redirect to another host that the client's path chose

#include "duckdb.hpp"
#include "yyjson.hpp"

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>

extern "C" void __sanitizer_print_stack_trace();
extern "C" size_t LLVMFuzzerMutate(uint8_t *data, size_t size, size_t max_size);

namespace {

constexpr int ANSWER_TIMEOUT_SEC = 8;
constexpr int STREAM_PAUSE_MS = 50;

duckdb::DuckDB *database = nullptr;
//! What ResetState() uses. Not a static of its own: that would hold the database until after StopServer().
duckdb::unique_ptr<duckdb::Connection> reset_connection;
sockaddr_in server_address;
//! The same routes with the options that change every answer: error_format := 'problem' and hide_errors.
sockaddr_in problem_address;

std::atomic<bool> stack_printed(false);

void PrintStack(int) {
	__sanitizer_print_stack_trace();
	stack_printed = true;
}

//! Print where each thread is, so a server that hangs on one machine only can be understood from the log.
//! Printing from a signal handler can deadlock in turn, so each thread gets a second and the process ends after this.
void PrintAllStacks() {
	struct sigaction action {};
	action.sa_handler = PrintStack;
	sigaction(SIGUSR2, &action, nullptr);
	auto threads = opendir("/proc/self/task");
	while (auto entry = threads ? readdir(threads) : nullptr) {
		const auto thread = atoi(entry->d_name);
		if (thread <= 0 || thread == syscall(SYS_gettid)) {
			continue;
		}
		fprintf(stderr, "--- thread %d ---\n", thread);
		stack_printed = false;
		syscall(SYS_tgkill, getpid(), thread, SIGUSR2);
		for (int i = 0; i < 100 && !stack_printed; i++) {
			usleep(10000);
		}
	}
}

[[noreturn]] void Fail(const std::string &reason, const std::string &answer = std::string()) {
	fprintf(stderr, "\n==FUZZ FAILURE== %s\n", reason.c_str());
	if (!answer.empty()) {
		fprintf(stderr, "--- answer (%zu bytes) ---\n", answer.size());
		fwrite(answer.data(), 1, std::min<size_t>(answer.size(), 4096), stderr);
		fprintf(stderr, "\n---\n");
	}
	abort();
}

std::string Lower(std::string text) {
	for (auto &ch : text) {
		if (ch >= 'A' && ch <= 'Z') {
			ch = static_cast<char>(ch - 'A' + 'a');
		}
	}
	return text;
}

bool Contains(const uint8_t *data, size_t size, const std::string &text) {
	return std::search(data, data + size, text.begin(), text.end()) != data + size;
}

void Run(duckdb::Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		Fail("setup: " + result->GetError());
	}
}

int FreePort() {
	int sock = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in address {};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	if (sock < 0 || bind(sock, reinterpret_cast<sockaddr *>(&address), length) != 0 ||
	    getsockname(sock, reinterpret_cast<sockaddr *>(&address), &length) != 0) {
		Fail("setup: no free port");
	}
	close(sock);
	return ntohs(address.sin_port);
}

void StopServer() {
	// This runs from exit(), when the main thread's thread-locals are gone, and DuckDB keeps settings in one.
	std::thread([] {
		{
			duckdb::Connection con(*database);
			Run(con, "SELECT * FROM quackapi_stop(wait := true)");
		}
		reset_connection.reset();
		duckdb::weak_ptr<duckdb::DatabaseInstance> instance(database->instance);
		delete database;
		database = nullptr;
		if (!instance.expired()) {
			Fail("shutdown: something still holds the database, which would close later, on the main thread");
		}
	}).join();
}

//! Undo what the routes under /state/ change, so that an input does the same on its own as in a long run.
void ResetState() {
	if (!reset_connection) {
		reset_connection = duckdb::make_uniq<duckdb::Connection>(*database);
	}
	auto &con = *reset_connection;
	static size_t resets = 0;
	// A request whose client went away may still hold a row. Then the next reset puts it back.
	con.Query("BEGIN; DELETE FROM rows; INSERT INTO rows FROM reset.rows; DELETE FROM lines; "
	          "INSERT INTO lines SELECT i, i % 4, NULL, i, NULL, NULL FROM range(6) t(i); DELETE FROM done; "
	          "DELETE FROM quackapi_idempotency_keys; COMMIT");
	if (!con.IsAutoCommit()) {
		con.Query("ROLLBACK");
	}
	if (++resets % 1000 == 0) {
		con.Query("CHECKPOINT"); // Deleted rows take space until then.
	}
}

//! Repeat a socket call that a signal interrupts. libFuzzer has a timer signal for its time limit, and the kernel does
//! not restart a call on a socket that has a timeout.
template <class CALL>
auto Uninterrupted(CALL call) -> decltype(call()) {
	while (true) {
		auto result = call();
		if (result >= 0 || errno != EINTR) {
			return result;
		}
	}
}

//! Connect to the server. A connect() that a signal interrupts goes on in the background, so wait for how it ends.
bool Connect(int sock, sockaddr_in &address) {
	if (connect(sock, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0) {
		return true;
	}
	if (errno != EINTR) {
		return false;
	}
	pollfd writable {sock, POLLOUT, 0};
	auto ready = Uninterrupted([&] { return poll(&writable, 1, ANSWER_TIMEOUT_SEC * 1000); });
	if (ready <= 0) {
		errno = ready == 0 ? ETIMEDOUT : errno;
		return false;
	}
	int error = 0;
	socklen_t length = sizeof(error);
	if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &error, &length) != 0) {
		return false;
	}
	errno = error;
	return error == 0;
}

//! Send all of `request`, say there is no more, and read until the server closes.
//! A stream is read until it pauses first, because the server ends one when its client stops sending.
std::string Exchange(const uint8_t *request, size_t size) {
	int sock = socket(AF_INET, SOCK_STREAM, 0);
	if (sock < 0) {
		Fail("client: socket() failed");
	}
	timeval timeout {};
	timeout.tv_sec = ANSWER_TIMEOUT_SEC;
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	if (!Connect(sock, Contains(request, size, "problem") ? problem_address : server_address)) {
		Fail(std::string("the server stopped accepting connections: ") + strerror(errno));
	}
	size_t sent = 0;
	while (sent < size) {
		auto count = Uninterrupted([&] { return send(sock, request + sent, size - sent, MSG_NOSIGNAL); });
		if (count <= 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				PrintAllStacks();
				Fail("the server stopped reading");
			}
			break; // It answered and closed before reading everything, which it may.
		}
		sent += static_cast<size_t>(count);
	}
	std::string answer;
	char buffer[65536];
	if (Contains(request, size, "/stream/")) {
		pollfd readable {sock, POLLIN, 0};
		while (Uninterrupted([&] { return poll(&readable, 1, STREAM_PAUSE_MS); }) > 0) {
			auto count = Uninterrupted([&] { return recv(sock, buffer, sizeof(buffer), 0); });
			if (count <= 0) {
				break;
			}
			answer.append(buffer, static_cast<size_t>(count));
		}
	}
	shutdown(sock, SHUT_WR);
	while (true) {
		auto count = Uninterrupted([&] { return recv(sock, buffer, sizeof(buffer), 0); });
		if (count > 0) {
			answer.append(buffer, static_cast<size_t>(count));
			continue;
		}
		if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			PrintAllStacks();
			Fail("the server neither answered nor closed the connection", answer);
		}
		break;
	}
	close(sock);
	return answer;
}

struct ResponseHead {
	int status = 0;
	std::string content_type;
	std::string location;
	bool chunked = false;
	bool encoded = false;
	bool last = false;
	size_t content_length = 0;
};

ResponseHead ParseHead(const std::string &head, const std::string &answer) {
	ResponseHead result;
	auto line_end = head.find("\r\n");
	auto status_line = head.substr(0, line_end);
	if (status_line.size() < 12 || status_line.compare(0, 9, "HTTP/1.1 ") != 0 ||
	    !std::all_of(status_line.begin() + 9, status_line.begin() + 12,
	                 [](char ch) { return ch >= '0' && ch <= '9'; })) {
		Fail("not an HTTP status line: " + status_line, answer);
	}
	result.status = std::stoi(status_line.substr(9, 3));
	while (line_end < head.size()) {
		auto start = line_end + 2;
		line_end = std::min(head.find("\r\n", start), head.size());
		auto line = head.substr(start, line_end - start);
		if (line.empty()) {
			continue;
		}
		auto colon = line.find(": ");
		if (colon == std::string::npos || colon == 0) {
			Fail("not a header line: " + line, answer);
		}
		for (unsigned char ch : line) {
			if (ch < 0x20 && ch != '\t') {
				Fail("a control character in a header: " + line, answer);
			}
		}
		auto name = Lower(line.substr(0, colon));
		auto value = line.substr(colon + 2);
		if (name == "content-type") {
			result.content_type = Lower(value);
		} else if (name == "location") {
			result.location = value;
		} else if (name == "transfer-encoding") {
			result.chunked = Lower(value) == "chunked";
		} else if (name == "connection") {
			result.last = Lower(value) == "close";
		} else if (name == "content-encoding") {
			result.encoded = true;
		} else if (name == "content-length") {
			result.content_length = std::stoull(value);
		}
	}
	return result;
}

void CheckBody(const ResponseHead &head, const std::string &body, const std::string &answer) {
	if (head.encoded || (head.content_type.compare(0, 16, "application/json") != 0 &&
	                     head.content_type.compare(0, 24, "application/problem+json") != 0)) {
		return;
	}
	auto document = duckdb_yyjson::yyjson_read(body.data(), body.size(), 0);
	if (!document) {
		Fail("an application/json body that is not JSON", answer);
	}
	duckdb_yyjson::yyjson_doc_free(document);
}

//! Check every response in `answer`. `request` says which responses have no body.
void CheckAnswer(const std::string &request, const std::string &answer) {
	const bool any_head = request.find("HEAD ") != std::string::npos;
	const bool route_redirect = request.find("redirect") != std::string::npos;
	size_t position = 0;
	while (position < answer.size()) {
		auto head_end = answer.find("\r\n\r\n", position);
		if (head_end == std::string::npos) {
			return; // The connection was reset part way.
		}
		auto head = ParseHead(answer.substr(position, head_end - position), answer);
		position = head_end + 4;
		if (head.status == 500) {
			Fail("client input caused a 500", answer);
		}
		// /redirect sends the client where its handler says; every other Location is our own.
		if (!route_redirect && head.location.size() > 1 && head.location[0] == '/' &&
		    (head.location[1] == '/' || head.location[1] == '\\')) {
			Fail("a redirect to another host: " + head.location, answer);
		}
		if (head.status == 100) {
			continue;
		}
		if (head.status == 101 || head.chunked) {
			return; // WebSocket frames or a stream until the end.
		}
		if (any_head) {
			return; // Cannot tell which of several responses has no body.
		}
		if (head.status == 204 || head.status == 304) {
			continue;
		}
		if (head.content_length > answer.size() - position) {
			return; // Reset part way.
		}
		CheckBody(head, answer.substr(position, head.content_length), answer);
		position += head.content_length;
		if (head.last && position < answer.size()) {
			Fail("more after a response that said Connection: close", answer);
		}
	}
}

//! Make Content-Length match the body, so a mutated body still arrives whole.
void RepairContentLength(std::string &request) {
	auto head_end = request.find("\r\n\r\n");
	if (head_end == std::string::npos) {
		return;
	}
	const std::string name = "\r\ncontent-length:";
	auto header = Lower(request.substr(0, head_end + 2)).find(name);
	if (header == std::string::npos) {
		return;
	}
	auto start = header + name.size();
	auto end = request.find("\r\n", start);
	request.replace(start, end - start, " " + std::to_string(request.size() - head_end - 4));
}

} // namespace

extern "C" size_t LLVMFuzzerCustomMutator(uint8_t *data, size_t size, size_t max_size, unsigned int seed) {
	std::minstd_rand random(seed);
	std::string request;
	if (size > 0 && random() % 16 == 0) {
		// Repeat a short piece many times: deep nesting, long lists, many headers.
		request.assign(reinterpret_cast<char *>(data), size);
		auto start = random() % size;
		auto length = std::min<size_t>(1 + random() % 16, size - start);
		auto piece = request.substr(start, length);
		std::string repeated;
		for (size_t left = size_t(1) << (1 + random() % 13); left > 0; left--) {
			repeated += piece;
		}
		request.insert(start, repeated);
	} else {
		size = LLVMFuzzerMutate(data, size, max_size);
		request.assign(reinterpret_cast<char *>(data), size);
	}
	if (random() % 4 != 0) {
		RepairContentLength(request);
	}
	size = std::min(request.size(), max_size);
	memcpy(data, request.data(), size);
	return size;
}

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
	const std::string directory = QUACKAPI_FUZZ_DIR;
	std::ifstream routes_file(directory + "/routes.sql");
	std::stringstream routes;
	routes << routes_file.rdbuf();
	if (routes.str().empty()) {
		Fail("setup: cannot read " + directory + "/routes.sql");
	}
	duckdb::DBConfig config;
	config.SetOptionByName("threads", duckdb::Value::INTEGER(1));
	database = new duckdb::DuckDB(nullptr, &config);
	duckdb::Connection con(*database);
	Run(con, "LOAD quackapi");
	Run(con, routes.str());
	Run(con, "CREATE STATIC files '/files' FROM '" + directory + "/static' WITH (fallback = true, max_age = '1h')");
	auto serve = [&](const std::string &options) {
		const int port = FreePort();
		Run(con, "SELECT * FROM quackapi_serve(" + std::to_string(port) + ", host := '127.0.0.1', static_dir := '" +
		             directory +
		             "/static', cors_origins := '*', access_log := false, log_headers := 'user-agent,cookie', "
		             "log_query := true, request_ring := 100, compression_min_bytes := 256, "
		             "http_client := 'httplib', read_timeout_sec := 5, " +
		             options + ")");
		sockaddr_in address {};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		address.sin_port = htons(static_cast<uint16_t>(port));
		return address;
	};
	server_address = serve("worker_threads := 4");
	problem_address = serve("worker_threads := 2, job_workers := 0, error_format := 'problem', hide_errors := true");
	ResetState();
	atexit(StopServer);
	return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	auto answer = Exchange(data, size);
	CheckAnswer(std::string(reinterpret_cast<const char *>(data), size), answer);
	const bool writes = Contains(data, size, "POST ") || Contains(data, size, "PUT ") ||
	                    Contains(data, size, "PATCH ") || Contains(data, size, "DELETE ");
	if (writes && Contains(data, size, "/state/") && answer.find("HTTP/1.1 2") != std::string::npos) {
		ResetState();
	}
	return 0;
}
