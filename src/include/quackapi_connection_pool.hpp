#pragma once

#include <atomic>
#include <functional>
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

//! Fixed worker threads that wait for *requests*, not for connections. An idle
//! keep-alive connection sits in epoll/kqueue and costs no thread; when bytes arrive,
//! exactly one worker takes the connection, answers, and hands it back.
//!
//! Installed as httplib's TaskQueue only for its lifecycle: httplib's accept loop
//! calls enqueue() with a task that registers the socket here, which never blocks.
class QuackapiConnectionPool final : public quackapi_httplib::TaskQueue {
public:
	//! Serves one request; false closes the connection. `last` asks for Connection: close.
	using ServeRequest = std::function<bool(QuackapiConnection &connection, bool last)>;

	//! At most `workers + max_pending` connections stay open, fewer if the process may not open that many files.
	QuackapiConnectionPool(size_t workers, size_t max_pending, size_t max_requests, time_t idle_timeout_sec,
	                       ServeRequest serve, std::shared_ptr<QuackapiConnectionTable> table);
	~QuackapiConnectionPool() override;

	//! Takes ownership of the socket. False when the pool is full; the socket is closed.
	bool Add(std::unique_ptr<QuackapiConnection> connection);

	bool enqueue(std::function<void()> fn) override;
	//! Answers the requests that already arrived, then joins the workers and closes the rest.
	void shutdown() override;

private:
	struct ReadyConnection {
		QuackapiConnection *connection = nullptr;
		//! The client closed its side, so no more bytes will come.
		bool client_done = false;
	};

	void Work();
	//! Collects up to `capacity` (at most 2) readable connections; 0 on timeout, wake-up or error.
	int Wait(ReadyConnection *ready, int capacity, int timeout_ms);
	void Serve(QuackapiConnection &connection, bool client_done);
	//! Watch for the next request. After this returns another worker may own the connection.
	bool Arm(QuackapiConnection &connection, bool first);
	//! Watch until `bytes` are waiting, so a request that trickles in holds no worker meanwhile.
	//! `idle_since` is when the connection went idle.
	bool Watch(QuackapiConnection &connection, bool first, size_t bytes, int64_t idle_since);
	void Close(QuackapiConnection &connection);
	void ExpireIdle();

	const size_t max_connections;
	const size_t max_requests;
	const int64_t idle_timeout;
	const ServeRequest serve;

	int poller = -1;
	int wake_fd = -1;
	std::atomic<bool> stopping {false};
	std::atomic<int64_t> next_expiry {0};
	const std::shared_ptr<QuackapiConnectionTable> table;
	std::vector<std::thread> threads;
};

} // namespace duckdb
#endif
