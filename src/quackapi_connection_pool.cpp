#include "quackapi_connection_pool.hpp"
#include "quackapi_memory.hpp"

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

//! A worker that has been on one request for longer than this is held up, and another thread stands in.
static constexpr int HELD_UP_MS = 250;
//! The same for one that reads the body of a request, which takes longer than this only when the client is slow.
static constexpr int RECEIVING_MS = 25;
//! How long a worker that is no longer needed stays, in case the next stream needs it. It takes no requests then.
static constexpr int REST_MS = 250;
//! How often to look for workers that are held up.
static constexpr int STAFF_INTERVAL_MS = 50;
//! Files that the process needs besides its connections: databases, temporary files, outgoing requests.
static constexpr size_t OTHER_FILES = 256;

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

//! How many of `wanted` files the process may have open, after raising its own limit as far as it may.
//! Shells often start a process with 1024 (Linux) or 256 (macOS) although the system allows far more.
static size_t AllowFiles(size_t wanted) {
	rlimit files {};
	if (getrlimit(RLIMIT_NOFILE, &files) != 0 || files.rlim_cur == RLIM_INFINITY || files.rlim_cur >= wanted) {
		return wanted;
	}
	const auto before = static_cast<size_t>(files.rlim_cur);
	files.rlim_cur = files.rlim_max == RLIM_INFINITY || files.rlim_max >= wanted ? wanted : files.rlim_max;
	return setrlimit(RLIMIT_NOFILE, &files) == 0 ? static_cast<size_t>(files.rlim_cur) : before;
}

//! The pool and thread that serve the current request.
static thread_local std::function<void()> *start_stream = nullptr;
static thread_local std::function<void(bool)> *receive_body = nullptr;
static thread_local QuackapiConnection *current_connection = nullptr;

QuackapiConnectionPool::QuackapiConnectionPool(QuackapiPoolLimits limits_p, size_t max_requests,
                                               time_t idle_timeout_sec, ServeRequest serve_p,
                                               std::shared_ptr<QuackapiConnectionTable> table_p)
    : limits(limits_p), max_connections(limits.workers + limits.max_pending), max_requests(max_requests),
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
	const auto files = AllowFiles(max_connections + limits.max_streams + OTHER_FILES);
	// Better to refuse a connection than to leave DuckDB without a file it needs.
	max_connections = std::min(max_connections, files > 2 * OTHER_FILES ? files - OTHER_FILES : files / 2);
	try {
		if (!ready) {
			throw std::runtime_error("quackapi: cannot create the HTTP connection poller");
		}
		Staff();
		manager = std::thread([this]() {
			while (!stopping.load(std::memory_order_acquire)) {
				std::this_thread::sleep_for(std::chrono::milliseconds(STAFF_INTERVAL_MS));
				try {
					Staff();
				} catch (...) {
					// The system has no thread to spare. The workers that are there carry on.
				}
			}
			std::unique_lock<std::mutex> guard(staff_mutex);
			manager_done = true;
			recall.notify_all();
			// WHY: a client that sends a byte now and then would hold its worker, and with it the stop, for good.
			for (std::chrono::milliseconds wait = limits.last_words;
			     !recall.wait_for(guard, wait, [this]() { return workers_done; });
			     wait = std::chrono::milliseconds(STAFF_INTERVAL_MS)) {
				HangUp();
			}
		});
	} catch (...) {
		shutdown();
		throw;
	}
}

QuackapiConnectionPool::~QuackapiConnectionPool() {
	shutdown();
}

constexpr std::chrono::seconds QuackapiConnectionPool::HELD_UP;

size_t QuackapiConnectionPool::Most() const {
	return limits.max_workers + (HeldUp() ? limits.reserve : 0);
}

size_t QuackapiConnectionPool::Wanted() {
	const auto open_streams = streams.load(std::memory_order_acquire);
	size_t held_up = 0, receiving = 0, hung = 0;
	const auto now = Now();
	for (auto &worker : staff) {
		const auto busy_since = worker.busy_since.load(std::memory_order_relaxed);
		if (busy_since == 0 || worker.streaming.load(std::memory_order_relaxed)) {
			continue;
		}
		if (worker.receiving.load(std::memory_order_relaxed)) {
			receiving += busy_since < now - Ticks(std::chrono::milliseconds(RECEIVING_MS));
		} else {
			held_up += busy_since < now - Ticks(std::chrono::milliseconds(HELD_UP_MS));
			hung += busy_since < now - Ticks(HELD_UP);
		}
	}
	// Threads that wait for a client do no work, so there may be as many of them as there may be streams.
	receiving = std::min(receiving, limits.max_streams - std::min(open_streams, limits.max_streams));
	const bool all_hang = limits.reserve > 0 && hung >= limits.max_workers;
	hanging.store(all_hang, std::memory_order_relaxed);
	return std::min(limits.workers + held_up, Most()) + open_streams + receiving;
}

void QuackapiConnectionPool::Staff() {
	std::list<Worker> gone;
	{
		std::lock_guard<std::mutex> guard(staff_mutex);
		gone.swap(left);
	}
	// First, because hiring throws when the system has no thread to spare. These make room, too.
	for (auto &worker : gone) {
		worker.thread.join();
	}
	{
		std::lock_guard<std::mutex> guard(staff_mutex);
		if (!stopping.load(std::memory_order_acquire)) {
			for (auto wanted = Wanted(); staff.size() < wanted;) {
				if (!resting.empty()) {
					// A worker that has just stepped aside is still there: it comes back.
					resting.front().recalled = true;
					staff.splice(staff.end(), resting, resting.begin());
					recall.notify_all();
					continue;
				}
				staff.emplace_back();
				auto &worker = staff.back();
				try {
					worker.thread = std::thread([this, &worker]() { Work(worker); });
				} catch (...) {
					staff.pop_back();
					throw;
				}
			}
			extra.store(staff.size() > limits.workers, std::memory_order_release);
			staffed.store(staff.size(), std::memory_order_release);
		}
	}
}

bool QuackapiConnectionPool::Leave(Worker &self) {
	if (!extra.load(std::memory_order_acquire)) {
		return false;
	}
	std::lock_guard<std::mutex> guard(staff_mutex);
	// shutdown() joins the threads that are still in `staff`.
	if (stopping.load(std::memory_order_acquire) || staff.size() <= Wanted()) {
		return false;
	}
	for (auto entry = staff.begin(); entry != staff.end(); ++entry) {
		if (&*entry == &self) {
			self.recalled = false;
			resting.splice(resting.end(), staff, entry);
			staffed.store(staff.size(), std::memory_order_release);
			break;
		}
	}
	return true;
}

bool QuackapiConnectionPool::Rest(Worker &self) {
	std::unique_lock<std::mutex> guard(staff_mutex);
	recall.wait_for(guard, std::chrono::milliseconds(REST_MS),
	                [&]() { return self.recalled || stopping.load(std::memory_order_acquire); });
	if (self.recalled) {
		return true;
	}
	if (stopping.load(std::memory_order_acquire)) {
		// shutdown() joins the threads that are still in `resting`.
		return false;
	}
	for (auto entry = resting.begin(); entry != resting.end(); ++entry) {
		if (&*entry == &self) {
			left.splice(left.end(), resting, entry);
			break;
		}
	}
	return false;
}

void QuackapiConnectionPool::CurrentRequestStreams() {
	if (start_stream) {
		(*start_stream)();
	}
}

void QuackapiConnectionPool::CurrentRequestReceives(bool receiving) {
	if (receive_body) {
		(*receive_body)(receiving);
	}
}

void QuackapiConnectionPool::TakePlace(Worker &self) {
	// The manager counted this one out and may have started another thread instead. What works on requests at the same
	// time stays within the limit all the same. The wait is no longer than for any request: a worker that finds one
	// thread too many leaves after its request.
	self.busy_since.store(Now(), std::memory_order_relaxed);
	while (!stopping.load(std::memory_order_acquire)) {
		{
			std::lock_guard<std::mutex> guard(staff_mutex);
			// From here on no thread stands in for this one.
			self.receiving.store(false, std::memory_order_relaxed);
			self.waiting = true;
			size_t working = 0;
			for (auto &worker : staff) {
				working += !worker.waiting && worker.busy_since.load(std::memory_order_relaxed) != 0 &&
				           !worker.receiving.load(std::memory_order_relaxed) &&
				           !worker.streaming.load(std::memory_order_relaxed);
			}
			const bool free = working < Most();
			if (free) {
				self.waiting = false;
				break;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	std::lock_guard<std::mutex> guard(staff_mutex);
	self.waiting = false;
	self.busy_since.store(Now(), std::memory_order_relaxed);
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
		full = table->connections.size() >= max_connections + streams.load();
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

void QuackapiConnectionPool::Work(Worker &self) {
	std::function<void()> become_stream = [this, &self]() {
		if (self.streaming.exchange(true)) {
			return;
		}
		streams.fetch_add(1);
		if (busy.load(std::memory_order_acquire) < staffed.load(std::memory_order_acquire)) {
			// Another worker is free to take the next request. The manager starts a thread to stand in at its
			// next look, if the stream is still open then: most streams send what a query returns and end
			// sooner, and a thread for each would cost more than it gives.
			return;
		}
		try {
			Staff();
		} catch (...) {
			// No thread to stand in. The stream still runs, on one of the workers.
		}
	};
	start_stream = &become_stream;
	std::function<void(bool)> receive = [this, &self](bool receiving) {
		current_connection->receiving.store(receiving, std::memory_order_relaxed);
		if (receiving) {
			self.receiving.store(true, std::memory_order_relaxed);
		} else if (self.receiving.load(std::memory_order_relaxed)) {
			if (Now() - self.busy_since.load(std::memory_order_relaxed) >
			    Ticks(std::chrono::milliseconds(RECEIVING_MS))) {
				TakePlace(self);
			}
			self.receiving.store(false, std::memory_order_relaxed);
		}
	};
	receive_body = &receive;
	const size_t cores = std::max<size_t>(1, std::thread::hardware_concurrency());
	ReadyConnection ready[2];
	while (!stopping.load(std::memory_order_acquire) && (!Leave(self) || Rest(self))) {
		// One at a time: a second connection would wait behind this one's query.
		if (Wait(ready, 1, EXPIRY_INTERVAL_MS) > 0) {
			self.busy_since.store(Now(), std::memory_order_relaxed);
			busy.fetch_add(1, std::memory_order_acq_rel);
			Serve(*ready[0].connection, ready[0].client_done);
			busy.fetch_sub(1, std::memory_order_acq_rel);
			self.busy_since.store(0, std::memory_order_relaxed);
			self.receiving.store(false, std::memory_order_relaxed);
			if (self.streaming.exchange(false)) {
				streams.fetch_sub(1);
			}
			// With more ready requests than cores, a worker that kept taking new ones would
			// hold its core while others, preempted halfway through a query, wait for it. While the others
			// that are at work fit on the remaining cores, nobody waits and the switch would only cost time.
			if (busy.load(std::memory_order_relaxed) >= cores) {
				std::this_thread::yield();
			}
		}
		ExpireIdle();
		QuackapiReturnThreadMemory(self.memory_releases);
	}
	// Requests that arrived before the stop still get an answer, with Connection: close.
	// Room for two, because the wake-up event stays ready next to them.
	for (int count; stopping.load(std::memory_order_acquire) && (count = Wait(ready, 2, 0)) > 0;) {
		for (int i = 0; i < count; i++) {
			Serve(*ready[i].connection, ready[i].client_done);
		}
	}
}

void QuackapiConnectionPool::Serve(QuackapiConnection &connection, bool client_done) {
	current_connection = &connection;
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

void QuackapiConnectionPool::HangUp() {
	std::lock_guard<std::mutex> guard(table->mutex);
	for (auto &entry : table->connections) {
		if (entry.second->receiving.load(std::memory_order_relaxed)) {
			// Only what comes in: the client may still get an answer.
			::shutdown(entry.first->sock, SHUT_RD);
		}
	}
}

void QuackapiConnectionPool::ExpireIdle() {
	const auto now = Now();
	auto due = next_expiry.load(std::memory_order_relaxed);
	if (now < due || !next_expiry.compare_exchange_strong(
	                     due, now + Ticks(std::chrono::milliseconds(EXPIRY_INTERVAL_MS)), std::memory_order_relaxed)) {
		return;
	}
	QuackapiReturnFreedMemory();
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
	{
		std::lock_guard<std::mutex> guard(staff_mutex);
		stopping.store(true, std::memory_order_release);
	}
	recall.notify_all();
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
	if (manager.joinable()) {
		std::unique_lock<std::mutex> guard(staff_mutex);
		recall.wait(guard, [this]() { return manager_done; });
	}
	// Nobody starts or leaves any more.
	for (auto workers : {&staff, &left, &resting}) {
		for (auto &worker : *workers) {
			worker.thread.join();
		}
		workers->clear();
	}
	if (manager.joinable()) {
		{
			std::lock_guard<std::mutex> guard(staff_mutex);
			workers_done = true;
		}
		recall.notify_all();
		manager.join();
	}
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
