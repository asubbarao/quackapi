#include "quackapi_fetch_threads.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

namespace duckdb {

namespace {

constexpr idx_t MAX_THREADS = 512;
constexpr idx_t MAX_THREADS_PER_CALL = 64;
//! For calls that no thread works for yet.
constexpr idx_t RESERVED_THREADS = 64;
constexpr std::chrono::seconds IDLE_TIME {10};

//! The pieces of one call. All but `work` is guarded by the threads' mutex.
struct Pieces {
	Pieces(idx_t count_p, std::function<void(idx_t)> work_p) : count(count_p), work(std::move(work_p)) {
	}

	const idx_t count;
	const std::function<void(idx_t)> work;
	idx_t next = 0;
	idx_t ended = 0;
	//! Threads of the pool that work for it.
	idx_t threads = 0;
	std::condition_variable all_ended;
};
using pieces_ptr_t = std::shared_ptr<Pieces>;

//! A thread without work. Each has a condition of its own: many threads that wait for one hold up those who wake them.
struct Sleeper {
	std::condition_variable wake;
	bool awake = false;
};

class Threads {
public:
	static Threads &Get() {
		// Never deleted: the threads outlive every static object.
		static auto &threads = *new Threads();
		return threads;
	}

	//! With at most this many threads. False when the system gives none: nothing was added then.
	bool Add(const pieces_ptr_t &pieces, idx_t wanted) {
		std::unique_lock<std::mutex> guard(mutex);
		waiting.push_back(pieces);
		open += pieces->count;
		wanted = std::min(wanted, MAX_THREADS_PER_CALL);
		const auto free = started - busy;
		auto missing = std::min({wanted, open > free ? open - free : 0, MAX_THREADS - started});
		started += missing;
		std::vector<std::shared_ptr<Sleeper>> woken;
		while (missing + woken.size() < wanted && !asleep.empty()) {
			woken.push_back(std::move(asleep.back()));
			asleep.pop_back();
			woken.back()->awake = true;
		}
		guard.unlock();
		for (auto &sleeper : woken) {
			sleeper->wake.notify_one();
		}
		try {
			for (; missing > 0; missing--) {
				std::thread([this]() { Run(); }).detach();
			}
		} catch (const std::system_error &) {
			// The system has no more threads. The ones there are go on.
		}
		guard.lock();
		started -= missing;
		if (started > 0 || pieces->next > 0) {
			return true;
		}
		waiting.erase(std::remove(waiting.begin(), waiting.end(), pieces), waiting.end());
		open -= pieces->count;
		return false;
	}

	//! For the calling thread: works on its own call until every piece has been taken.
	void TakePart(const pieces_ptr_t &pieces) {
		std::unique_lock<std::mutex> guard(mutex);
		while (pieces->next < pieces->count) {
			RunOne(guard, *pieces);
		}
	}

	void Wait(const pieces_ptr_t &pieces) {
		std::unique_lock<std::mutex> guard(mutex);
		pieces->all_ended.wait(guard, [&]() { return pieces->ended == pieces->count; });
		// When the calling thread took the last piece, nobody else has.
		waiting.erase(std::remove(waiting.begin(), waiting.end(), pieces), waiting.end());
	}

private:
	void RunOne(std::unique_lock<std::mutex> &guard, Pieces &pieces) {
		const auto piece = pieces.next++;
		open--;
		guard.unlock();
		pieces.work(piece);
		guard.lock();
		if (++pieces.ended == pieces.count) {
			pieces.all_ended.notify_all();
		}
	}

	//! The next call in turn that may have a thread, which goes to the back when it has more pieces.
	pieces_ptr_t Next() {
		for (idx_t turns = waiting.size(); turns > 0; turns--) {
			auto pieces = std::move(waiting.front());
			waiting.pop_front();
			if (pieces->next == pieces->count) {
				continue;
			}
			if (pieces->threads == 0 ||
			    (pieces->threads < MAX_THREADS_PER_CALL && busy < MAX_THREADS - RESERVED_THREADS)) {
				if (pieces->next + 1 < pieces->count) {
					waiting.push_back(pieces);
				}
				return pieces;
			}
			waiting.push_back(std::move(pieces));
		}
		return nullptr;
	}

	void Run() {
		auto self = std::make_shared<Sleeper>();
		std::unique_lock<std::mutex> guard(mutex);
		while (true) {
			auto pieces = Next();
			if (!pieces) {
				self->awake = false;
				asleep.push_back(self);
				if (!self->wake.wait_for(guard, IDLE_TIME, [&]() { return self->awake; })) {
					asleep.erase(std::find(asleep.begin(), asleep.end(), self));
					if (waiting.empty()) {
						started--;
						return;
					}
				}
				continue;
			}
			busy++;
			pieces->threads++;
			RunOne(guard, *pieces);
			pieces->threads--;
			busy--;
		}
	}

	std::mutex mutex;
	std::deque<pieces_ptr_t> waiting;
	//! Whoever fell asleep last is woken first, so that the ones there is no need for end.
	std::vector<std::shared_ptr<Sleeper>> asleep;
	//! Pieces that nobody has taken yet.
	idx_t open = 0;
	idx_t started = 0;
	idx_t busy = 0;
};

} // namespace

void QuackapiFetchAtOnce(idx_t count, const std::function<void(idx_t)> &work) {
	auto &threads = Threads::Get();
	auto pieces = std::make_shared<Pieces>(count, work);
	if (count > 1 && threads.Add(pieces, count - 1)) {
		threads.TakePart(pieces);
		threads.Wait(pieces);
		return;
	}
	for (idx_t i = 0; i < count; i++) {
		work(i);
	}
}

struct QuackapiFetchInBackground::Shared : public Pieces {
	using Pieces::Pieces;
};

bool QuackapiFetchInBackground::Start(std::function<void()> work) {
	auto pieces = std::make_shared<Shared>(1, [work](idx_t) { work(); });
	if (!Threads::Get().Add(pieces, 1)) {
		return false;
	}
	shared = std::move(pieces);
	return true;
}

void QuackapiFetchInBackground::Wait() {
	if (shared) {
		Threads::Get().Wait(shared);
		shared.reset();
	}
}

} // namespace duckdb
