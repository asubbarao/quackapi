#include "quackapi_connection_pool.hpp"

#ifdef QUACKAPI_EVENT_CONNECTIONS

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <stdexcept>

#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/epoll.h>
#include <sys/eventfd.h>
#else
#include <sys/event.h>
#endif

namespace duckdb {

//! How often idle connections are checked, and the longest a worker sleeps.
static constexpr int EXPIRY_INTERVAL_MS = 1000;

static int64_t Now() {
	return std::chrono::steady_clock::now().time_since_epoch().count();
}

//! Heads are looked for in this much of what is waiting; a longer head goes to a worker as it is.
static constexpr size_t HEAD_WINDOW_BYTES = 8192;

//! How many bytes must be waiting on the socket before a worker can read the request's head without
//! waiting for the client; 0 when it can start now. Nothing is consumed. The body is not waited for:
//! a request can be refused on its head alone (413, 404), and its client may be waiting for that.
static size_t BytesAwaited(socket_t sock) {
	char head[HEAD_WINDOW_BYTES];
	const auto waiting = recv(sock, head, sizeof(head), MSG_PEEK | MSG_DONTWAIT);
	if (waiting < 0) {
		return errno == EAGAIN || errno == EWOULDBLOCK ? 1 : 0;
	}
	// Nothing waiting means the client closed; the worker finds that out and closes our side.
	const auto size = static_cast<size_t>(waiting);
	static const char END[] = "\r\n\r\n";
	if (size == 0 || size == sizeof(head) || std::search(head, head + size, END, END + 4) != head + size) {
		return 0;
	}
	return size + 1;
}

static int64_t Ticks(std::chrono::milliseconds duration) {
	return std::chrono::duration_cast<std::chrono::steady_clock::duration>(duration).count();
}

//! Open files left for the database, its temporary files and outbound connections.
static constexpr size_t RESERVED_FILES = 64;

//! `wanted`, or fewer when the process may not open that many files. Taking the last one would make
//! queries fail, and the accept loop spin on the connection it cannot take.
static size_t ConnectionLimit(size_t wanted) {
	rlimit files {};
	if (getrlimit(RLIMIT_NOFILE, &files) != 0 || files.rlim_cur == RLIM_INFINITY) {
		return wanted;
	}
	const auto allowed = static_cast<size_t>(files.rlim_cur);
	return std::min(wanted, allowed > 2 * RESERVED_FILES ? allowed - RESERVED_FILES : allowed / 2);
}

//! True when the poller has reported the connection, or is about to: its client is waiting for a
//! busy worker and is not idle, however long that takes.
static bool HasRequest(const QuackapiConnection &connection) {
	int waiting = 0;
	return ioctl(connection.sock, FIONREAD, &waiting) == 0 && waiting > 0 &&
	       static_cast<size_t>(waiting) >= connection.low_water.load(std::memory_order_relaxed);
}

size_t QuackapiConnectionTable::CountWaiting() {
	std::lock_guard<std::mutex> guard(mutex);
	size_t waiting = 0;
	for (auto &entry : connections) {
		// Idle for the pool, but with enough bytes in the socket for a worker to take it: a request that is
		// still arriving waits for its client, not for a worker. A socket in this table is still open.
		if (entry.second->idle_since.load(std::memory_order_acquire) >= 0 && HasRequest(*entry.second)) {
			waiting++;
		}
	}
	return waiting;
}

QuackapiConnectionPool::QuackapiConnectionPool(size_t workers, size_t max_pending, size_t max_requests,
                                               time_t idle_timeout_sec, ServeRequest serve_p,
                                               std::shared_ptr<QuackapiConnectionTable> table_p)
    : max_connections(ConnectionLimit(workers + max_pending)), max_requests(max_requests),
      idle_timeout(Ticks(std::chrono::seconds(idle_timeout_sec))), serve(std::move(serve_p)),
      table(std::move(table_p)) {
	bool ready;
#ifdef __linux__
	poller = epoll_create1(EPOLL_CLOEXEC);
	wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	epoll_event event {};
	event.events = EPOLLIN;
	event.data.ptr = nullptr;
	ready = poller >= 0 && wake_fd >= 0 && epoll_ctl(poller, EPOLL_CTL_ADD, wake_fd, &event) == 0;
#else
	poller = kqueue();
	struct kevent event;
	EV_SET(&event, 0, EVFILT_USER, EV_ADD, 0, 0, nullptr);
	ready = poller >= 0 && kevent(poller, &event, 1, nullptr, 0, nullptr) == 0;
#endif
	try {
		if (!ready) {
			throw std::runtime_error("quackapi: cannot create the HTTP connection poller");
		}
		threads.reserve(workers);
		for (size_t i = 0; i < workers; i++) {
			threads.emplace_back([this]() { Work(); });
		}
	} catch (...) {
		shutdown();
		throw;
	}
}

QuackapiConnectionPool::~QuackapiConnectionPool() {
	shutdown();
}

bool QuackapiConnectionPool::enqueue(std::function<void()> fn) {
	fn();
	return true;
}

bool QuackapiConnectionPool::Add(std::unique_ptr<QuackapiConnection> connection) {
	auto &ref = *connection;
	bool full;
	{
		std::lock_guard<std::mutex> guard(table->mutex);
		full = table->connections.size() >= max_connections;
		if (full) {
			table->rejected++;
		} else {
			table->connections.emplace(&ref, std::move(connection));
		}
	}
	if (full) {
		quackapi_httplib::detail::shutdown_socket(ref.sock);
		quackapi_httplib::detail::close_socket(ref.sock);
		return false;
	}
	if (!Arm(ref, true)) {
		Close(ref);
		return false;
	}
	return true;
}

bool QuackapiConnectionPool::Arm(QuackapiConnection &connection, bool first) {
	return Watch(connection, first, 1, Now());
}

bool QuackapiConnectionPool::Watch(QuackapiConnection &connection, bool first, size_t bytes, int64_t idle_since) {
	const auto sock = connection.sock;
	connection.stream.set_readable_hint();
#ifdef __linux__
	if (bytes != connection.low_water) {
		// epoll reports the socket once this many bytes wait, and at once when the client closes.
		const int low_water = static_cast<int>(bytes);
		if (setsockopt(sock, SOL_SOCKET, SO_RCVLOWAT, &low_water, sizeof(low_water)) != 0) {
			return false;
		}
		connection.low_water = bytes;
	}
	// Hands the connection over: Serve() reads this first, so it must follow every other change.
	connection.idle_since.store(idle_since, std::memory_order_release);
	epoll_event event {};
	event.events = EPOLLIN | EPOLLRDHUP | EPOLLONESHOT;
	event.data.ptr = &connection;
	return epoll_ctl(poller, first ? EPOLL_CTL_ADD : EPOLL_CTL_MOD, sock, &event) == 0;
#else
	(void)first;
	connection.low_water = bytes;
	connection.idle_since.store(idle_since, std::memory_order_release);
	struct kevent event;
	EV_SET(&event, sock, EVFILT_READ, EV_ADD | EV_ONESHOT, bytes > 1 ? NOTE_LOWAT : 0, bytes > 1 ? bytes : 0,
	       &connection);
	return kevent(poller, &event, 1, nullptr, 0, nullptr) == 0;
#endif
}

int QuackapiConnectionPool::Wait(ReadyConnection *ready, int capacity, int timeout_ms) {
	int count = 0;
#ifdef __linux__
	epoll_event events[2] {};
	const int received = epoll_wait(poller, events, capacity, timeout_ms);
	for (int i = 0; i < received; i++) {
		if (events[i].data.ptr) {
			ready[count].connection = static_cast<QuackapiConnection *>(events[i].data.ptr);
			ready[count++].client_done = (events[i].events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) != 0;
		}
	}
#else
	struct kevent events[2];
	timespec timeout {timeout_ms / 1000, (timeout_ms % 1000) * 1000000L};
	const int received = kevent(poller, nullptr, 0, events, capacity, &timeout);
	for (int i = 0; i < received; i++) {
		if (events[i].udata) {
			ready[count].connection = static_cast<QuackapiConnection *>(events[i].udata);
			ready[count++].client_done = (events[i].flags & (EV_EOF | EV_ERROR)) != 0;
		}
	}
#endif
	return count;
}

void QuackapiConnectionPool::Work() {
	ReadyConnection ready[2];
	while (!stopping.load(std::memory_order_acquire)) {
		// One at a time: a second connection would wait behind this one's query.
		if (Wait(ready, 1, EXPIRY_INTERVAL_MS) > 0) {
			Serve(*ready[0].connection, ready[0].client_done);
			// With more ready requests than cores, a worker that kept taking new ones would
			// hold its core while others, preempted halfway through a query, wait for it.
			std::this_thread::yield();
		}
		ExpireIdle();
	}
	// Requests that arrived before the stop still get an answer, with Connection: close.
	// Room for two, because the wake-up event stays ready next to them.
	for (int count; (count = Wait(ready, 2, 0)) > 0;) {
		for (int i = 0; i < count; i++) {
			Serve(*ready[i].connection, ready[i].client_done);
		}
	}
}

void QuackapiConnectionPool::Serve(QuackapiConnection &connection, bool client_done) {
	const auto idle_since = connection.idle_since.exchange(QuackapiConnection::ACTIVE, std::memory_order_acq_rel);
	if (idle_since == QuackapiConnection::EXPIRED) {
		Close(connection);
		return;
	}
	size_t buffered;
	connection.stream.buffered_data(buffered);
	if (buffered == 0 && !client_done && !stopping.load(std::memory_order_acquire)) {
		// A worker that started reading now would wait on the client for the rest of the request,
		// and a handful of slow clients would hold every worker. The connection goes back to the
		// poller instead, and its idle clock keeps running, so a client that never finishes is closed.
		// A client that has sent its last byte is served what it sent: the poller would report it again at once.
		const auto awaited = BytesAwaited(connection.sock);
		if (awaited > 0) {
			if (!Watch(connection, false, awaited, idle_since)) {
				Close(connection);
			}
			return;
		}
	}
#ifdef __linux__
	if (connection.low_water != 1) {
		// A blocking read honours the low-water mark too, and the worker reads in smaller pieces.
		const int low_water = 1;
		setsockopt(connection.sock, SOL_SOCKET, SO_RCVLOWAT, &low_water, sizeof(low_water));
		connection.low_water = 1;
	}
#endif
	do {
		const bool last = ++connection.requests_served >= max_requests || stopping.load(std::memory_order_acquire);
		bool keep = false;
		try {
			keep = serve(connection, last);
		} catch (...) {
			// One broken request must not take the worker, and with it the process, down.
		}
		if (!keep || last) {
			Close(connection);
			return;
		}
		// A pipelining client's next request may already be in the stream's buffer,
		// where the poller cannot see it.
		connection.stream.buffered_data(buffered);
	} while (buffered > 0);
	if (!Arm(connection, false)) {
		Close(connection);
	}
}

void QuackapiConnectionPool::Close(QuackapiConnection &connection) {
	std::unique_ptr<QuackapiConnection> owned;
	{
		std::lock_guard<std::mutex> guard(table->mutex);
		auto entry = table->connections.find(&connection);
		owned = std::move(entry->second);
		table->connections.erase(entry);
	}
	quackapi_httplib::detail::shutdown_socket(owned->sock);
	quackapi_httplib::detail::close_socket(owned->sock);
}

void QuackapiConnectionPool::ExpireIdle() {
	const auto now = Now();
	auto due = next_expiry.load(std::memory_order_relaxed);
	if (now < due || !next_expiry.compare_exchange_strong(
	                     due, now + Ticks(std::chrono::milliseconds(EXPIRY_INTERVAL_MS)), std::memory_order_relaxed)) {
		return;
	}
	std::lock_guard<std::mutex> guard(table->mutex);
	for (auto &entry : table->connections) {
		auto &connection = *entry.second;
		auto since = connection.idle_since.load(std::memory_order_acquire);
		// Shutting the socket down makes it readable, so a worker claims it and closes it.
		// Closing it here could free a connection another worker was just handed.
		if (since >= 0 && now - since > idle_timeout && !HasRequest(connection) &&
		    connection.idle_since.compare_exchange_strong(since, QuackapiConnection::EXPIRED,
		                                                  std::memory_order_acq_rel)) {
			quackapi_httplib::detail::shutdown_socket(connection.sock);
		}
	}
}

void QuackapiConnectionPool::shutdown() {
	stopping.store(true, std::memory_order_release);
#ifdef __linux__
	if (wake_fd >= 0) {
		// Stays readable: every sleeping worker wakes.
		const uint64_t one = 1;
		ssize_t written = write(wake_fd, &one, sizeof(one));
		(void)written;
	}
#else
	if (poller >= 0) {
		struct kevent event;
		EV_SET(&event, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
		kevent(poller, &event, 1, nullptr, 0, nullptr);
	}
#endif
	for (auto &thread : threads) {
		thread.join();
	}
	threads.clear();
	while (!table->connections.empty()) {
		Close(*table->connections.begin()->first);
	}
	for (auto fd : {&wake_fd, &poller}) {
		if (*fd >= 0) {
			close(*fd);
			*fd = -1;
		}
	}
}

} // namespace duckdb
#endif
