#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "httplib.hpp"

//! Readiness-driven workers need epoll or kqueue. Other platforms (Windows) keep
//! httplib's thread pool, where each open connection holds a worker.
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
#define QUACKAPI_EVENT_CONNECTIONS 1
#endif

#ifdef QUACKAPI_EVENT_CONNECTIONS
namespace duckdb {

//! One accepted keep-alive connection. Its stream outlives a single request, so bytes
//! of a pipelined request that arrived with the previous one are not lost.
struct QuackapiConnection {
	QuackapiConnection(socket_t sock, time_t read_sec, time_t read_usec, time_t write_sec, time_t write_usec)
	    : sock(sock), stream(sock, read_sec, read_usec, write_sec, write_usec) {
	}

	const socket_t sock;
	quackapi_httplib::detail::SocketStream stream;
	std::string remote_addr, local_addr;
	int remote_port = 0, local_port = 0;
	size_t requests_served = 0;
	//! Bytes that must be waiting before the poller reports the socket; above 1 while a request is arriving.
	std::atomic<size_t> low_water {1};
	//! steady_clock ticks since the connection went idle, or one of the states below.
	std::atomic<int64_t> idle_since {ACTIVE};
	//! Its worker waits for the client: for the rest of a request body, or for a WebSocket message.
	std::atomic<bool> receiving {false};

	static constexpr int64_t ACTIVE = -1;
	static constexpr int64_t EXPIRED = -2;
};

//! The open connections. Shared, so a server can count them while its pool starts or stops.
struct QuackapiConnectionTable {
	std::mutex mutex;
	std::unordered_map<QuackapiConnection *, std::unique_ptr<QuackapiConnection>> connections;
	//! Connections closed unanswered because the pool was full.
	size_t rejected = 0;

	//! Connections whose next request has arrived and that no worker has taken yet.
	size_t CountWaiting();
};

//! How many threads a pool runs.
struct QuackapiPoolLimits {
	//! Threads that answer requests.
	size_t workers;
	//! The most there may be while others stand in for workers that a slow request holds up.
	size_t max_workers;
	//! On top of those, once all of them have hung for long: something they wait for does not answer, and no
	//! interrupt reaches them. These still answer what does not wait for it, and refuse the rest (HeldUp).
	size_t reserve = 0;
	//! Connections beyond the workers.
	size_t max_pending;
	//! Open streams, which are on top of both.
	size_t max_streams;
	//! How long after a stop a client may go on sending what it has begun.
	std::chrono::seconds last_words;
};

//! Worker threads that wait for *requests*, not for connections. An idle
//! keep-alive connection sits in epoll/kqueue and costs no thread; when bytes arrive,
//! exactly one worker takes the connection, answers, and hands it back.
//!
//! A stream or WebSocket keeps its thread until it ends, and so does a slow query. Neither may
//! use up the workers: another thread starts for each, and threads leave again when it is over.
//!
//! Installed as httplib's TaskQueue only for its lifecycle: httplib's accept loop
//! calls enqueue() with a task that registers the socket here, which never blocks.
class QuackapiConnectionPool final : public quackapi_httplib::TaskQueue {
public:
	//! Serves one request; false closes the connection. `last` asks for Connection: close.
	using ServeRequest = std::function<bool(QuackapiConnection &connection, bool last)>;

	//! At most `limits.workers + limits.max_pending` connections stay open besides the streams, fewer if the
	//! process may not open that many files.
	QuackapiConnectionPool(QuackapiPoolLimits limits, size_t max_requests, time_t idle_timeout_sec, ServeRequest serve,
	                       std::shared_ptr<QuackapiConnectionTable> table);
	~QuackapiConnectionPool() override;

	//! Takes ownership of the socket. False when the pool is full; the socket is closed.
	bool Add(std::unique_ptr<QuackapiConnection> connection);

	//! Called by a worker whose request became a stream: it no longer counts as one of the workers.
	static void CurrentRequestStreams();
	//! Called by a worker when it starts to read a request body, and when it has all of it. A client that takes long to
	//! send one holds its thread, but not the place of a worker. Also called when a WebSocket session begins.
	static void CurrentRequestReceives(bool receiving);

	//! All of the workers have been on their requests for longer than HELD_UP. Another request of a kind that hangs
	//! would only take one more.
	bool HeldUp() const {
		return hanging.load(std::memory_order_relaxed);
	}
	static constexpr std::chrono::seconds HELD_UP = std::chrono::seconds(5);

	bool enqueue(std::function<void()> fn) override;
	//! Answers the requests that already arrived, then joins the workers and closes the rest.
	void shutdown() override;

private:
	struct ReadyConnection {
		QuackapiConnection *connection = nullptr;
		//! The client closed its side, so no more bytes will come.
		bool client_done = false;
	};

	struct Worker {
		std::thread thread;
		//! steady_clock ticks since it took its request. 0 = waiting for one.
		std::atomic<int64_t> busy_since {0};
		std::atomic<bool> streaming {false};
		std::atomic<bool> receiving {false};
		//! Set when a resting worker is put back to work. Guarded by staff_mutex.
		bool recalled = false;
		//! The memory releases this thread took part in; see QuackapiReturnThreadMemory. Only the thread reads it.
		uint64_t memory_releases = 0;
		//! Has read a body that took long to arrive, and waits for its turn. Guarded by staff_mutex.
		bool waiting = false;
	};

	void Work(Worker &self);
	//! Waits until one more thread may work on a request, after `self` has read a body that took long to arrive.
	void TakePlace(Worker &self);
	//! Starts the threads that are missing, and joins the ones that left.
	void Staff();
	//! True when there are more threads than needed and this one is to end.
	bool Leave(Worker &self);
	//! Waits a moment after leaving, away from the requests. True when it was put back to work, false when
	//! the thread is to end. Short streams that follow one another would otherwise start a thread each.
	bool Rest(Worker &self);
	//! Threads to have now. The caller holds staff_mutex.
	size_t Wanted();
	//! The most threads there may be on requests now, besides streams.
	size_t Most() const;
	//! Collects up to `capacity` (at most 2) readable connections; 0 on timeout, wake-up or error.
	int Wait(ReadyConnection *ready, int capacity, int timeout_ms);
	void Serve(QuackapiConnection &connection, bool client_done);
	//! Watch for the next request. After this returns another worker may own the connection.
	bool Arm(QuackapiConnection &connection, bool first);
	//! Watch until `bytes` are waiting, so a request that trickles in holds no worker meanwhile.
	//! `idle_since` is when the connection went idle.
	bool Watch(QuackapiConnection &connection, bool first, size_t bytes, int64_t idle_since);
	void Close(QuackapiConnection &connection);
	//! Ends the reading of every worker that still waits for its client.
	void HangUp();
	void ExpireIdle();

	const QuackapiPoolLimits limits;
	size_t max_connections;
	const size_t max_requests;
	const int64_t idle_timeout;
	const ServeRequest serve;

	int poller = -1;
	int wake_fd = -1;
	std::atomic<bool> stopping {false};
	std::atomic<int64_t> next_expiry {0};
	const std::shared_ptr<QuackapiConnectionTable> table;

	std::mutex staff_mutex;
	//! Working, ended and to be joined, and resting after leaving.
	std::list<Worker> staff, left, resting;
	std::condition_variable recall;
	//! The steps of a stop: the manager starts and joins no more threads, and all workers are gone. Guarded by
	//! staff_mutex.
	bool manager_done = false, workers_done = false;
	//! Workers in `staff`, and how many of them are on a request. A stream reads both to see whether a
	//! worker is free without taking staff_mutex.
	std::atomic<size_t> staffed {0}, busy {0};
	std::atomic<size_t> streams {0};
	//! More threads than `limits.workers` are running, so workers check whether to leave.
	std::atomic<bool> extra {false};
	std::atomic<bool> hanging {false};
	std::thread manager;
};

} // namespace duckdb
#endif
