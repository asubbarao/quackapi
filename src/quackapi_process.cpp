#include "quackapi_process.hpp"

#ifdef _WIN32

namespace duckdb {

QuackapiProcess::~QuackapiProcess() {
}

string QuackapiProcess::Start(const QuackapiProgram &) {
	return "running programs is not supported on Windows";
}

bool QuackapiProcess::Run(const string &, const Watch &) {
	return false;
}

} // namespace duckdb

#else

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdint>
#include <system_error>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/prctl.h>
#include <sys/syscall.h>
#ifndef SYS_close_range
#define SYS_close_range 436
#endif
#endif

namespace duckdb {

namespace {

constexpr int TICK_MS = 10;
//! After the program ended, only what its pipes still hold is read. Linux allows pipes of up to 1 MiB.
constexpr size_t MAX_LEFT_OVER_BYTES = 1024 * 1024;

string ErrorText(int error) {
	return std::generic_category().message(error);
}

//! What the child needs, all of it made before there is a child.
struct ChildPlan {
	const char *path;
	char *const *argv;
	char *const *envp;
	const char *directory;
	int stdin_fd;
	int stdout_fd;
	int stderr_fd;
	int report_fd;
	int max_fd;
};

struct ChildFailure {
	int error;
	bool in_directory;
};

//===--------------------------------------------------------------------===//
// In the child. The other threads of the server do not exist here, and may have held any lock, so nothing may allocate,
// lock or throw: only async-signal-safe calls until exec. On Linux it also still uses the memory of the parent.
//===--------------------------------------------------------------------===//

#ifdef __linux__
bool CloseListedFrom(int first) {
	const int listing = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (listing < 0) {
		return false;
	}
	// struct linux_dirent64: 8 bytes inode, 8 offset, 2 length of the entry, 1 type, then the name.
	alignas(8) char buffer[4096];
	long size;
	while ((size = syscall(SYS_getdents64, listing, buffer, sizeof(buffer))) > 0) {
		for (long at = 0; at < size;) {
			const auto length = *reinterpret_cast<const unsigned short *>(buffer + at + 16);
			int fd = 0;
			const char *name = buffer + at + 19;
			for (; *name >= '0' && *name <= '9'; name++) {
				fd = fd * 10 + (*name - '0');
			}
			if (fd >= first && fd != listing) {
				close(fd);
			}
			at += length;
		}
	}
	close(listing);
	return size == 0;
}
#endif

//! Not every file and socket of the server is close-on-exec.
void CloseFrom(int first, int max_fd) {
#ifdef __linux__
	if (syscall(SYS_close_range, static_cast<unsigned int>(first), ~0U, 0U) == 0 || CloseListedFrom(first)) {
		return;
	}
#endif
	for (int fd = first; fd < max_fd; fd++) {
		close(fd);
	}
}

[[noreturn]] void Fail(int report_fd, bool in_directory) {
	const ChildFailure failure {errno, in_directory};
	auto written = write(report_fd, &failure, sizeof(failure));
	(void)written;
	_exit(127);
}

[[noreturn]] void BecomeProgram(const ChildPlan &plan) {
	// Also without a terminal, so that a program that asks for a password there fails and does not wait.
	setsid();
	// What the server ignores would stay ignored. Before any signal can arrive, because its handlers are not for here.
	struct sigaction by_default;
	sigemptyset(&by_default.sa_mask);
	by_default.sa_flags = 0;
	by_default.sa_handler = SIG_DFL;
	for (int number = 1; number < NSIG; number++) {
		sigaction(number, &by_default, nullptr);
	}
#ifdef __linux__
	// For a server that is killed and cannot clean up.
	prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
	constexpr int REPORT = 3;
	if (dup2(plan.stdin_fd, 0) < 0 || dup2(plan.stdout_fd, 1) < 0 || dup2(plan.stderr_fd, 2) < 0 ||
	    dup2(plan.report_fd, REPORT) < 0) {
		Fail(plan.report_fd, false);
	}
	fcntl(REPORT, F_SETFD, FD_CLOEXEC);
	CloseFrom(REPORT + 1, plan.max_fd);
	if (plan.directory && chdir(plan.directory) != 0) {
		Fail(REPORT, true);
	}
	sigset_t none;
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, nullptr);
	execve(plan.path, plan.argv, plan.envp);
	Fail(REPORT, false);
}

//===--------------------------------------------------------------------===//
// In the server
//===--------------------------------------------------------------------===//

//! Its own function, so that no variable of the caller is live in both processes.
__attribute__((noinline)) pid_t StartChild(const ChildPlan &plan) {
	sigset_t all;
	sigset_t before;
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &before);
#ifdef __linux__
	// fork() copies the page tables of the whole database first, which takes longer the more memory it uses.
	const pid_t pid = vfork();
#else
	const pid_t pid = fork();
#endif
	if (pid == 0) {
		BecomeProgram(plan);
	}
	const int error = errno;
	pthread_sigmask(SIG_SETMASK, &before, nullptr);
	errno = error;
	return pid;
}

//! Both ends close on exec, and are never one of the descriptors 0 to 2, which a server without a terminal may have
//! free and the child needs for itself.
bool MakePipe(int (&ends)[2]) {
	int made[2];
#ifdef __linux__
	if (pipe2(made, O_CLOEXEC) != 0) {
#else
	if (pipe(made) != 0) {
#endif
		return false;
	}
	bool ok = true;
	for (int i = 0; i < 2; i++) {
		ends[i] = made[i];
		if (made[i] < 3) {
			ends[i] = fcntl(made[i], F_DUPFD_CLOEXEC, 3);
			close(made[i]);
		} else {
			fcntl(made[i], F_SETFD, FD_CLOEXEC);
		}
		ok = ok && ends[i] >= 0;
	}
	return ok;
}

struct Pipes {
	//! stdin, stdout, stderr, and the child's report that it could not start.
	int ends[4][2] = {{-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}};
	~Pipes() {
		for (auto &pipe_ends : ends) {
			for (auto fd : pipe_ends) {
				if (fd >= 0) {
					close(fd);
				}
			}
		}
	}
	int Take(int pipe_index, int end) {
		const int fd = ends[pipe_index][end];
		ends[pipe_index][end] = -1;
		return fd;
	}
};

vector<char *> Pointers(const vector<string> &texts) {
	vector<char *> result;
	for (auto &text : texts) {
		result.push_back(const_cast<char *>(text.c_str()));
	}
	result.push_back(nullptr);
	return result;
}

//! A program that ends before it has read its input makes write() raise SIGPIPE, which ends a process that does not
//! expect it. On Linux the signal goes to the thread that writes, so this thread takes it back. macOS sends it to any
//! thread that does not block it, so there the pipe is told not to raise it (see Start).
class WithoutBrokenPipeSignal {
public:
	WithoutBrokenPipeSignal() {
		sigemptyset(&broken_pipe);
		sigaddset(&broken_pipe, SIGPIPE);
		pending_before = Pending();
		pthread_sigmask(SIG_BLOCK, &broken_pipe, &before);
	}
	~WithoutBrokenPipeSignal() {
		if (!pending_before && Pending()) {
			int number;
			sigwait(&broken_pipe, &number);
		}
		pthread_sigmask(SIG_SETMASK, &before, nullptr);
	}

private:
	static bool Pending() {
		sigset_t pending;
		sigpending(&pending);
		return sigismember(&pending, SIGPIPE) == 1;
	}
	sigset_t broken_pipe;
	sigset_t before;
	bool pending_before;
};

} // namespace

QuackapiProcess::~QuackapiProcess() {
	KillAndReap();
	Close(stdin_fd);
	Close(stdout_fd);
	Close(stderr_fd);
}

void QuackapiProcess::Close(int &fd) {
	if (fd >= 0) {
		close(fd);
		fd = -1;
	}
}

string QuackapiProcess::Start(const QuackapiProgram &program) {
	Pipes pipes;
	for (auto &ends : pipes.ends) {
		if (!MakePipe(ends)) {
			return "could not start: " + ErrorText(errno);
		}
	}
	const auto argv = Pointers(program.args);
	const auto envp = Pointers(program.environment);
	const auto max_fd = sysconf(_SC_OPEN_MAX);
	ChildPlan plan;
	plan.path = program.path.c_str();
	plan.argv = argv.data();
	plan.envp = envp.data();
	plan.directory = program.directory.empty() ? nullptr : program.directory.c_str();
	plan.stdin_fd = pipes.ends[0][0];
	plan.stdout_fd = pipes.ends[1][1];
	plan.stderr_fd = pipes.ends[2][1];
	plan.report_fd = pipes.ends[3][1];
	plan.max_fd = max_fd > 0 && max_fd < INT_MAX ? static_cast<int>(max_fd) : 65536;
	const auto child = StartChild(plan);
	if (child < 0) {
		return "could not start: " + ErrorText(errno);
	}
	close(pipes.Take(3, 1));
	ChildFailure failure;
	ssize_t size;
	do {
		size = read(pipes.ends[3][0], &failure, sizeof(failure));
	} while (size < 0 && errno == EINTR);
	pid = child;
	if (size == static_cast<ssize_t>(sizeof(failure))) {
		return string("could not start: ") + (failure.in_directory ? "cwd: " : "") + ErrorText(failure.error);
	}
	stdin_fd = pipes.Take(0, 1);
	stdout_fd = pipes.Take(1, 0);
	stderr_fd = pipes.Take(2, 0);
	for (auto fd : {stdin_fd, stdout_fd, stderr_fd}) {
		fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	}
#ifdef F_SETNOSIGPIPE
	fcntl(stdin_fd, F_SETNOSIGPIPE, 1);
#endif
	return string();
}

//! Leaves the ended program as it is, because its process ID, which is also that of the group, is free after waitpid().
bool QuackapiProcess::HasExited() {
	siginfo_t info;
	info.si_pid = 0;
	int result;
	do {
		result = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT);
	} while (result != 0 && errno == EINTR);
	// An error means that somebody else has waited for it already, or that the process ignores SIGCHLD.
	return result != 0 || info.si_pid == pid;
}

void QuackapiProcess::KillAndReap() {
	if (pid < 0) {
		return;
	}
	kill(-pid, SIGKILL);
	int status = 0;
	auto pause = std::chrono::microseconds(50);
	const auto patience = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	pid_t reaped;
	while ((reaped = waitpid(pid, &status, WNOHANG)) == 0 || (reaped < 0 && errno == EINTR)) {
		if (std::chrono::steady_clock::now() > patience) {
			// It hangs in the kernel, such as on a network drive that is gone. Nobody can wait for that.
			try {
				std::thread([left = pid]() { waitpid(left, nullptr, 0); }).detach();
			} catch (const std::system_error &) {
				// Then it stays a zombie until the server ends.
			}
			break;
		}
		std::this_thread::sleep_for(pause);
		pause = std::min(pause * 2, std::chrono::microseconds(5000));
	}
	if (reaped == pid) {
		exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
	}
	pid = -1;
}

bool QuackapiProcess::Read(int &fd, bool is_stderr, const Watch &watch) {
	char buffer[65536];
	const auto size = read(fd, buffer, sizeof(buffer));
	if (size > 0) {
		watch.output(is_stderr, buffer, static_cast<size_t>(size));
		return true;
	}
	if (size < 0 && errno == EINTR) {
		return true;
	}
	if (size == 0 || errno != EAGAIN) {
		Close(fd);
	}
	return false;
}

bool QuackapiProcess::Run(const string &input, const Watch &watch) {
	using Clock = std::chrono::steady_clock;
	WithoutBrokenPipeSignal scope;
	size_t written = 0;
	if (input.empty()) {
		Close(stdin_fd);
	}
	auto looked = Clock::now();
	// A program that has closed its output is about to end, so look often at first.
	auto pause = std::chrono::microseconds(50);
	while (true) {
		if (watch.stop()) {
			KillAndReap();
			return false;
		}
		const bool closed = stdout_fd < 0 && stderr_fd < 0;
		const auto now = Clock::now();
		if (closed || now - looked >= std::chrono::milliseconds(TICK_MS)) {
			looked = now;
			if (HasExited()) {
				break;
			}
		}
		if (closed && stdin_fd < 0) {
			std::this_thread::sleep_for(pause);
			pause = std::min(pause * 2, std::chrono::microseconds(TICK_MS * 1000));
			continue;
		}
		const bool has_room = watch.has_room();
		pollfd fds[3];
		fds[0] = {stdin_fd, POLLOUT, 0};
		// poll() skips negative descriptors, but tells about a closed pipe even when it is asked for nothing.
		fds[1] = {has_room ? stdout_fd : -1, POLLIN, 0};
		fds[2] = {has_room ? stderr_fd : -1, POLLIN, 0};
		if (poll(fds, 3, closed ? 1 : TICK_MS) <= 0) {
			continue;
		}
		if (fds[0].revents) {
			const auto size = write(stdin_fd, input.data() + written, input.size() - written);
			if (size > 0) {
				written += static_cast<size_t>(size);
			}
			// A program that does not want the rest is not a failure. Its exit code tells.
			if (written == input.size() || (size < 0 && errno != EAGAIN && errno != EINTR)) {
				Close(stdin_fd);
			}
		}
		if (fds[1].revents) {
			Read(stdout_fd, false, watch);
		}
		if (fds[2].revents) {
			Read(stderr_fd, true, watch);
		}
	}
	// Programs that it left behind can hold the pipes open for as long as they like.
	KillAndReap();
	for (size_t left = 0; stdout_fd >= 0 && left < MAX_LEFT_OVER_BYTES && Read(stdout_fd, false, watch);) {
		left += 65536;
	}
	for (size_t left = 0; stderr_fd >= 0 && left < MAX_LEFT_OVER_BYTES && Read(stderr_fd, true, watch);) {
		left += 65536;
	}
	return true;
}

} // namespace duckdb

#endif
