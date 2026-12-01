#ifndef KYTY_COMMON_PARALLELFOR_H_
#define KYTY_COMMON_PARALLELFOR_H_

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <thread>
#include <vector>

namespace Common {

inline size_t HardwareThreads() {
	return std::max<size_t>(1u, std::thread::hardware_concurrency());
}

// Half the hardware threads, at least one.
inline size_t ParallelThreads() {
	return std::max<size_t>(1u, HardwareThreads() / 2);
}

// Multi-compile uses every logical processor except one, which stays free for the render and
// UI threads. A CPU with fewer than four logical processors keeps a single compile thread.
inline size_t CompileThreads() {
	const auto available = HardwareThreads();
	if (available < 4) {
		return 1;
	}
	return available - 1;
}

// Calls job(i) for every i below count on up to `threads` threads, the caller included.
template <typename Job>
void ParallelFor(size_t count, size_t threads, const Job& job) {
	std::atomic_size_t next = 0;
	const auto         work = [&] {
		for (auto i = next++; i < count; i = next++) {
			job(i);
		}
	};
	std::vector<std::jthread> helpers;
	for (auto i = std::min(count, std::max<size_t>(threads, 1)); i > 1; i--) {
		helpers.emplace_back(work);
	}
	work();
}

// Calls job(i) for every i below count on up to ParallelThreads() threads, the caller included.
template <typename Job>
void ParallelFor(size_t count, const Job& job) {
	ParallelFor(count, ParallelThreads(), job);
}

} // namespace Common

#endif // KYTY_COMMON_PARALLELFOR_H_
