// Vanilla Water: a few helper threads that share out loops over separate things. GPL-2.0
// (see LICENSE).
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

namespace workpool {

// One caller at a time. A Pool with helpers must be resized to 1 before its module is
// unloaded (not from DllMain, where threads cannot be waited for).
class Pool {
public:
	static constexpr int kMax = 8;  // threads at most, the caller's among them

	Pool() = default;
	Pool(const Pool&) = delete;
	Pool& operator=(const Pool&) = delete;
	~Pool() { resize(1); }

	// Threads in all, the caller's among them.
	int size() const { return static_cast<int>(helpers_.size()) + 1; }

	void resize(int threads) {
		threads = std::clamp(threads, 1, kMax);
		if (threads == size()) return;
		{
			std::lock_guard lock(mutex_);
			quit_ = true;
		}
		wake_.notify_all();
		for (std::thread& t : helpers_) t.join();
		helpers_.clear();
		quit_ = false;
		for (int i = 1; i < threads; ++i) helpers_.emplace_back([this, i, seen = job_] { serve(i, seen); });
	}

	// Calls f(first, last, worker) until [0, n) is done, in pieces of `grain`, on as many
	// threads as come; worker is 0 (the caller) to size() - 1. Returns when all of it is done.
	template <class F>
	void run(int n, int grain, F&& f) {
		if (n <= 0) return;
		if (helpers_.empty() || n <= grain) {
			f(0, n, 0);
			return;
		}
		{
			std::lock_guard lock(mutex_);
			call_ = [](void* of, int first, int last, int worker) {
				(*static_cast<std::remove_reference_t<F>*>(of))(first, last, worker);
			};
			of_ = const_cast<void*>(static_cast<const void*>(&f));
			count_ = n;
			grain_ = std::max(grain, 1);
			next_ = 0;
			open_ = true;
			++job_;
		}
		wake_.notify_all();
		take(0);
		// nothing is left to take: wait for those still at theirs, not for any yet to wake
		std::unique_lock lock(mutex_);
		open_ = false;
		done_.wait(lock, [this] { return inside_ == 0; });
	}

private:
	void take(int worker) {
		for (;;) {
			const int first = next_.fetch_add(grain_);
			if (first >= count_) return;
			call_(of_, first, std::min(first + grain_, count_), worker);
		}
	}

	void serve(int worker, unsigned seen) {
		std::unique_lock lock(mutex_);
		for (;;) {
			wake_.wait(lock, [&] { return quit_ || (open_ && job_ != seen); });
			if (quit_) return;
			seen = job_;
			++inside_;
			lock.unlock();
			take(worker);
			lock.lock();
			if (--inside_ == 0) done_.notify_one();
		}
	}

	std::vector<std::thread> helpers_;
	std::mutex mutex_;
	std::condition_variable wake_, done_;
	void (*call_)(void*, int, int, int) = nullptr;
	void* of_ = nullptr;
	int count_ = 0, grain_ = 1, inside_ = 0;
	std::atomic<int> next_ { 0 };
	unsigned job_ = 0;
	bool open_ = false, quit_ = false;
};

}  // namespace workpool
