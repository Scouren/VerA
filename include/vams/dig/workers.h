// Threads that share one piece of work at a time (the tiles of a component: src/dig/cycle.cpp).
#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace vams::dig {

class Workers {
 public:
  explicit Workers(unsigned threads) {
    for (unsigned i = 1; i < threads; ++i) threads_.emplace_back([this, i] { serve(i); });
  }
  ~Workers() {
    {
      std::lock_guard<std::mutex> hold(lock_);
      ++round_;
      work_ = nullptr;
    }
    wake_.notify_all();
    for (std::thread& t : threads_) t.join();
  }
  Workers(const Workers&) = delete;
  Workers& operator=(const Workers&) = delete;
  unsigned size() const { return static_cast<unsigned>(threads_.size()) + 1; }

  // work(0) .. work(size() - 1), each on a thread of its own (0: the caller's); back when all are done.
  void run(const std::function<void(unsigned)>& work) {
    {
      std::lock_guard<std::mutex> hold(lock_);
      ++round_;
      work_ = &work;
      busy_ = threads_.size();
    }
    wake_.notify_all();
    work(0);
    std::unique_lock<std::mutex> hold(lock_);
    done_.wait(hold, [this] { return busy_ == 0; });
  }

 private:
  void serve(unsigned number) {
    for (unsigned long seen = 0;;) {
      const std::function<void(unsigned)>* work;
      {
        std::unique_lock<std::mutex> hold(lock_);
        wake_.wait(hold, [&] { return round_ != seen; });
        seen = round_;
        work = work_;
      }
      if (!work) return;
      (*work)(number);
      std::lock_guard<std::mutex> hold(lock_);
      if (--busy_ == 0) done_.notify_one();
    }
  }
  std::mutex lock_;
  std::condition_variable wake_, done_;
  const std::function<void(unsigned)>* work_ = nullptr;
  unsigned long round_ = 0;
  size_t busy_ = 0;
  std::vector<std::thread> threads_;   // last: they use the others
};

}  // namespace vams::dig
