#include "quackapi_stack.hpp"

#include "duckdb/common/exception.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>

#if defined(_WIN32)
#include "duckdb/common/windows.hpp"
#include <intrin.h>
#include <process.h>
#elif !defined(__EMSCRIPTEN__)
#include <pthread.h>
#endif

namespace duckdb {

namespace {

constexpr size_t LOW_STACK_BYTES = 400 * 1024;
constexpr size_t NEW_STACK_BYTES = 8 * 1024 * 1024;

//! The lowest address of this thread's stack, or 0 when the system does not tell. Stacks grow downwards.
uintptr_t StackEnd() {
#if defined(_WIN32)
	ULONG_PTR low = 0, high = 0;
	GetCurrentThreadStackLimits(&low, &high);
	return low;
#elif defined(__APPLE__)
	auto self = pthread_self();
	return reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self)) - pthread_get_stacksize_np(self);
#elif defined(__linux__) && !defined(__EMSCRIPTEN__)
	pthread_attr_t attributes;
	if (pthread_getattr_np(pthread_self(), &attributes) != 0) {
		return 0;
	}
	void *low = nullptr;
	size_t size = 0;
	const bool known = pthread_attr_getstack(&attributes, &low, &size) == 0;
	pthread_attr_destroy(&attributes);
	return known ? reinterpret_cast<uintptr_t>(low) : 0;
#else
	return 0;
#endif
}

struct Work {
	const std::function<void()> &run;
	std::exception_ptr error;

	void Run() {
		try {
			run();
		} catch (...) {
			error = std::current_exception();
		}
	}
};

#if defined(_WIN32)
unsigned __stdcall RunWork(void *work) {
	static_cast<Work *>(work)->Run();
	return 0;
}
#elif !defined(__EMSCRIPTEN__)
void *RunWork(void *work) {
	static_cast<Work *>(work)->Run();
	return nullptr;
}
#endif

} // namespace

bool QuackapiStackRunsLow() {
	static thread_local const uintptr_t end = StackEnd();
	if (end == 0) {
		return false;
	}
#if defined(_WIN32)
	const auto here = reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
#else
	const auto here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#endif
	return here < end + LOW_STACK_BYTES;
}

void QuackapiRunOnNewStack(const std::function<void()> &work) {
	Work wrapped {work, nullptr};
	bool started = false;
#if defined(_WIN32)
	auto thread = reinterpret_cast<HANDLE>(
	    _beginthreadex(nullptr, NEW_STACK_BYTES, RunWork, &wrapped, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
	if (thread) {
		started = true;
		WaitForSingleObject(thread, INFINITE);
		CloseHandle(thread);
	}
#elif !defined(__EMSCRIPTEN__)
	pthread_attr_t attributes;
	pthread_attr_init(&attributes);
	pthread_attr_setstacksize(&attributes, NEW_STACK_BYTES);
	pthread_t thread;
	started = pthread_create(&thread, &attributes, RunWork, &wrapped) == 0;
	pthread_attr_destroy(&attributes);
	if (started) {
		pthread_join(thread, nullptr);
	}
#endif
	if (!started) {
		throw InvalidInputException("quackapi: no thread could be started for a nested request");
	}
	if (wrapped.error) {
		std::rethrow_exception(wrapped.error);
	}
}

} // namespace duckdb
