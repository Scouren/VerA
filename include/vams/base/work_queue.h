// One queue of work for all threads, without phases: a task may add further tasks (an
// input's front end adds its codegen units, a unit adds its LLVM modules), and no thread
// waits while any task is left. The heaviest task goes first, so that one large module is
// not the last to start. Tasks are milliseconds long, so one lock is enough; results go to
// slots their tasks own, so nothing an output holds depends on the order of execution.
#pragma once
#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#include "vams/base/thread_pool.h"

namespace vams {

class WorkQueue {
 public:
  using Task = std::function<void()>;
  static constexpr uint64_t kFirst = ~0ull;  // the weight of a task that makes others

  // From any thread, also from inside a task.
  void add(uint64_t weight, Task task) {
    {
      std::lock_guard<std::mutex> lock(m_);
      heap_.push_back({weight, next_++, std::move(task)});
      std::push_heap(heap_.begin(), heap_.end(), later);
    }
    wake_.notify_one();
  }

  // Runs until no task is left and none is running, on the threads of `pool` (null: on this
  // one). Not from inside a task.
  void run(ThreadPool* pool) {
    if (pool)
      pool->parallelFor(pool->size(), [this](size_t) { work(); }, 1);
    else
      work();
  }

 private:
  struct Entry {
    uint64_t weight, order;
    Task task;
  };
  // Heaviest first; among equals, first come first served.
  static bool later(const Entry& a, const Entry& b) {
    return a.weight != b.weight ? a.weight < b.weight : a.order > b.order;
  }

  void work() {
    std::unique_lock<std::mutex> lock(m_);
    for (;;) {
      wake_.wait(lock, [this] { return !heap_.empty() || running_ == 0; });
      if (heap_.empty()) return;  // and nothing runs that could add more
      std::pop_heap(heap_.begin(), heap_.end(), later);
      Task task = std::move(heap_.back().task);
      heap_.pop_back();
      ++running_;
      lock.unlock();
      task();
      task = nullptr;  // what it holds (a module's bitcode) is freed outside the lock
      lock.lock();
      if (--running_ == 0 && heap_.empty()) wake_.notify_all();
    }
  }

  std::mutex m_;
  std::condition_variable wake_;
  std::vector<Entry> heap_;
  uint64_t next_ = 0;
  unsigned running_ = 0;
};

}  // namespace vams
