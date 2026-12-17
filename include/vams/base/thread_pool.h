// Worker pool with a deterministic parallelFor. Tasks write their results into
// per-index slots, so the output never depends on scheduling order; diagnostics are
// collected per task and merged in index order by the caller.
//
// Work is handed out in chunks through one atomic counter: taking work is a single
// fetch_add, with no lock on the hot path, so the pool scales even when a task is a few
// microseconds long (one small module). Chunks are small enough (about eight per
// thread) that uneven task sizes still balance.
#pragma once
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#include "vams/base/config.h"

namespace vams {

class ThreadPool {
 public:
  explicit ThreadPool(unsigned threads) {
    for (unsigned i = 1; i < threads; ++i) workers_.emplace_back([this] { workerLoop(); });
  }
  ~ThreadPool() {
    {
      std::lock_guard<std::mutex> lock(m_);
      stop_ = true;
    }
    wake_.notify_all();
    for (std::thread& t : workers_) t.join();
  }
  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  unsigned size() const { return static_cast<unsigned>(workers_.size()) + 1; }

  // Runs fn(i) for every i in [0, n); the calling thread takes part. Not re-entrant.
  // `grain` is the number of consecutive indices a thread takes at once (0 = automatic).
  template <class Fn>
  void parallelFor(size_t n, Fn&& fn, size_t grain = 0) {
    if (n == 0) return;
    if (workers_.empty() || n == 1) {
      for (size_t i = 0; i < n; ++i) fn(i);
      return;
    }
    Job job;
    job.n = n;
    job.chunk = grain != 0 ? grain : std::max<size_t>(1, n / (size_t(size()) * 8));
    job.context = const_cast<void*>(static_cast<const void*>(std::addressof(fn)));
    job.run = [](void* context, size_t begin, size_t end) {
      auto& f = *static_cast<std::remove_reference_t<Fn>*>(context);
      for (size_t i = begin; i < end; ++i) f(i);
    };
    {
      std::lock_guard<std::mutex> lock(m_);
      job_ = &job;
      ++generation_;
    }
    wake_.notify_all();
    drain(job);
    std::unique_lock<std::mutex> lock(m_);
    job_ = nullptr;   // late wakers see no job
    done_.wait(lock, [&] { return job.running == 0; });
  }

 private:
  struct Job {
    size_t n = 0, chunk = 1;
    void* context = nullptr;
    void (*run)(void*, size_t, size_t) = nullptr;
    std::atomic<size_t> next{0};
    unsigned running = 0;   // workers inside drain(); guarded by m_
  };

  static void drain(Job& job) {
    for (;;) {
      size_t begin = job.next.fetch_add(job.chunk, std::memory_order_relaxed);
      if (begin >= job.n) return;
      job.run(job.context, begin, std::min(job.n, begin + job.chunk));
    }
  }
  void workerLoop() {
    uint64_t seen = 0;
    for (;;) {
      Job* job;
      {
        std::unique_lock<std::mutex> lock(m_);
        wake_.wait(lock, [&] { return stop_ || (job_ != nullptr && generation_ != seen); });
        if (stop_) return;
        seen = generation_;
        job = job_;
        ++job->running;
      }
      drain(*job);
      {
        std::lock_guard<std::mutex> lock(m_);
        if (--job->running == 0) done_.notify_all();
      }
    }
  }

  std::vector<std::thread> workers_;
  std::mutex m_;
  std::condition_variable wake_, done_;
  Job* job_ = nullptr;
  uint64_t generation_ = 0;
  bool stop_ = false;
};

}  // namespace vams
