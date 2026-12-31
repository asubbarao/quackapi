#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

#include <functional>

namespace duckdb {

//! What to start. There is no shell: the program gets `args` as they are.
struct QuackapiProgram {
	//! Absolute. Never looked up in PATH.
	string path;
	vector<string> args;
	string input;
	//! Empty: the server's own.
	string directory;
	//! NAME=value, all that the program gets.
	vector<string> environment;
};

//! A program in a session and process group of its own. It never outlives this object, and neither do the programs it
//! started, unless one of them left the group. Not on Windows, where Start() only returns an error.
class QuackapiProcess {
public:
	struct Watch {
		//! Asked at least every 10 ms. True ends the program.
		std::function<bool()> stop;
		//! Gets the output as it arrives.
		std::function<void(bool is_stderr, const char *data, size_t size)> output;
		//! False while there is no room for more output. The program then waits.
		std::function<bool()> has_room;
	};

	QuackapiProcess() = default;
	~QuackapiProcess();
	QuackapiProcess(const QuackapiProcess &) = delete;
	QuackapiProcess &operator=(const QuackapiProcess &) = delete;

	//! Returns why the program could not start, or nothing.
	string Start(const QuackapiProgram &program);
	//! Feeds the program its input and passes on its output until it ends. False when `watch.stop` ended it.
	bool Run(const string &input, const Watch &watch);
	//! After Run() returned true: the exit code, 128 + n after signal n as in a shell, or -1 when it is not known.
	int ExitCode() const {
		return exit_code;
	}

private:
#ifndef _WIN32
	void Close(int &fd);
	bool HasExited();
	void KillAndReap();
	//! Passes on what is there now. False at the end of the output.
	bool Read(int &fd, bool is_stderr, const Watch &watch);

	int pid = -1;
	int stdin_fd = -1;
	int stdout_fd = -1;
	int stderr_fd = -1;
#endif
	int exit_code = -1;
};

} // namespace duckdb
