// The thread pool of the run-time libraries (runtime/vams_pool.h).
#include <atomic>
#include <cstdlib>
#include <thread>
#include <vector>

#include "../runtime/vams_pool.h"
#include "ut.h"

namespace {
struct Marks {
  std::vector<std::atomic<int>> done;
  explicit Marks(size_t n) : done(n) {}
  static void one(void* job, uint64_t chunk) { static_cast<Marks*>(job)->done[chunk].fetch_add(1); }
  bool each(int times) const {
    for (const auto& d : done)
      if (d.load() != times) return false;
    return true;
  }
};
}  // namespace

TEST(pool_does_every_chunk_once) {
  for (double work : {0.0, 1e4, 1e6})  // the caller alone, helpers that are awake, helpers that are woken
    for (unsigned threads : {1u, 2u, 5u})
      for (uint64_t chunks : {0u, 1u, 3u, 64u}) {
        Marks m(chunks);
        for (int round = 1; round <= 50; ++round) vams_pool_run(threads, chunks, work, Marks::one, &m);
        CHECK(m.each(50));
      }
  CHECK(vams_pool_cores() >= 1);
}

// Jobs of several threads at once, and a job inside a chunk: whoever finds the pool taken works alone.
TEST(pool_is_shared_without_waiting) {
  std::vector<std::thread> hosts;
  std::atomic<int> bad{0};
  for (int h = 0; h < 3; ++h)
    hosts.emplace_back([&bad] {
      for (int round = 0; round < 200; ++round) {
        Marks outer(8);
        struct Nested {
          Marks& outer;
          std::atomic<int>& bad;
        } job{outer, bad};
        vams_pool_run(
            3, 8, 1e6,
            [](void* p, uint64_t chunk) {
              auto& j = *static_cast<Nested*>(p);
              Marks inner(4);
              vams_pool_run(3, 4, 1e6, Marks::one, &inner);
              if (!inner.each(1)) ++j.bad;
              Marks::one(&j.outer, chunk);
            },
            &job);
        if (!outer.each(1)) ++bad;
      }
    });
  for (std::thread& t : hosts) t.join();
  CHECK_EQ(bad.load(), 0);
}

// A helper that has just finished one job must not take a chunk of the next before that one is
// set up: the number of chunks grows and shrinks from job to job. (A race: a short run does not
// find every such mistake. VAMS_POOL_JOBS=3000000 makes it a long one.)
TEST(pool_chunks_change_from_job_to_job) {
  const char* env = std::getenv("VAMS_POOL_JOBS");
  const long jobs = env ? std::atol(env) : 200000;
  long bad = 0;
  Marks m(40);
  for (long job = 0; job < jobs; ++job) {
    const uint64_t chunks = job & 1 ? 40 : 3;
    for (auto& d : m.done) d.store(0, std::memory_order_relaxed);
    vams_pool_run(2, chunks, 1e9, Marks::one, &m);
    for (uint64_t c = 0; c < 40; ++c)
      if (m.done[c].load(std::memory_order_relaxed) != (c < chunks ? 1 : 0)) {
        ++bad;
        break;
      }
  }
  CHECK_EQ(bad, 0L);
}
