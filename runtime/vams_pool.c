/* The pool of vams_pool.h. */
#define _GNU_SOURCE
#include "vams_pool.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>

enum { MAX_HELPERS = 255, CHUNK_BITS = 24 };
#define SPIN_NS 20000u
#define LINE _Alignas(128)

static struct {
  /* The job. Written before `next` names its round, read before a chunk of that round is
   * claimed: a claim that succeeds proves they were that round's. */
  _Atomic(vams_pool_fn*) fn;
  _Atomic(void*) job;
  atomic_uint_fast64_t chunks;
  atomic_uint limit;              /* helpers below this number take part */
  LINE atomic_uint_fast64_t next; /* round << CHUNK_BITS | the next chunk */
  LINE atomic_uint_fast64_t done; /* chunks finished in this round */
  LINE atomic_uint_fast64_t round;
  LINE atomic_uint sleeping;
  atomic_int stop;
  pthread_mutex_t run, lock; /* run: one job at a time; lock: for `wake` */
  pthread_cond_t wake;
  double unhelped; /* ns of the jobs done since helpers were last woken (under `run`) */
  unsigned helpers;
  pthread_t threads[MAX_HELPERS];
} pool = {.run = PTHREAD_MUTEX_INITIALIZER, .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER};

static uint64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
static void take_chunks(uint64_t round) {
  for (;;) {
    uint64_t at = atomic_load(&pool.next);
    const uint64_t chunk = at & ((1u << CHUNK_BITS) - 1);
    if (at >> CHUNK_BITS != round || chunk >= atomic_load(&pool.chunks)) return;
    vams_pool_fn* fn = atomic_load(&pool.fn);
    void* job = atomic_load(&pool.job);
    if (!atomic_compare_exchange_strong(&pool.next, &at, at + 1)) continue;
    fn(job, chunk);
    atomic_fetch_add(&pool.done, 1);
  }
}

/* The next round after `seen`; 0: the pool ends. */
static uint64_t wait_round(uint64_t seen) {
  const uint64_t start = now_ns();
  uint64_t round;
  while ((round = atomic_load(&pool.round)) == seen) {
    for (int k = 0; k < 32; ++k) vams_pool_relax();
    if (now_ns() - start < SPIN_NS) continue;
    pthread_mutex_lock(&pool.lock);
    atomic_fetch_add(&pool.sleeping, 1); /* before the last look: the caller looks here after it has set the round */
    while ((round = atomic_load(&pool.round)) == seen) pthread_cond_wait(&pool.wake, &pool.lock);
    atomic_fetch_sub(&pool.sleeping, 1);
    pthread_mutex_unlock(&pool.lock);
    break;
  }
  return atomic_load(&pool.stop) ? 0 : round;
}
static void* helper(void* number) {
  const unsigned own = (unsigned)(uintptr_t)number;
  for (uint64_t seen = 0; (seen = wait_round(seen)) != 0;)
    if (own < atomic_load(&pool.limit)) take_chunks(seen);
  return NULL;
}
static void wake_all(void) {
  pthread_mutex_lock(&pool.lock);
  pthread_cond_broadcast(&pool.wake);
  pthread_mutex_unlock(&pool.lock);
}

void vams_pool_run(unsigned threads, uint64_t chunks, double work_ns, vams_pool_fn* fn, void* job) {
  if (threads > chunks) threads = (unsigned)chunks;
  if (threads <= 1 || chunks >> CHUNK_BITS || !(work_ns >= VAMS_POOL_SHARE_NS) ||
      pthread_mutex_trylock(&pool.run) != 0) {
    for (uint64_t c = 0; c < chunks; ++c) fn(job, c);
    return;
  }
  while (pool.helpers + 1 < threads && pool.helpers < MAX_HELPERS) { /* the pool grows to what is asked, once */
    if (pthread_create(&pool.threads[pool.helpers], NULL, helper, (void*)(uintptr_t)pool.helpers) != 0) break;
    ++pool.helpers;
  }
  const uint64_t round = atomic_load(&pool.round) + 1;
  /* No chunk to give out while the job changes: a helper late from the last round would take one of the new job's
   * with the old round's number, and it would run twice. */
  atomic_store(&pool.next, (round << CHUNK_BITS) | ((1u << CHUNK_BITS) - 1));
  atomic_store(&pool.fn, fn);
  atomic_store(&pool.job, job);
  atomic_store(&pool.chunks, chunks);
  atomic_store(&pool.limit, threads - 1);
  atomic_store(&pool.done, 0);
  atomic_store(&pool.next, round << CHUNK_BITS);
  atomic_store(&pool.round, round);
  /* a stream of small jobs is worth it as well: awake, helpers spin from one to the next */
  if (atomic_load(&pool.sleeping) != 0) {
    pool.unhelped += work_ns;
    if (work_ns >= VAMS_POOL_WAKE_NS || pool.unhelped >= 4 * VAMS_POOL_WAKE_NS) pool.unhelped = 0.0, wake_all();
  }
  take_chunks(round);
  /* Chunks that helpers have claimed. One that lost its processor needs ours. */
  for (uint64_t start = now_ns(); atomic_load(&pool.done) != chunks;) {
    for (int k = 0; k < 32 && atomic_load(&pool.done) != chunks; ++k) vams_pool_relax();
    if (now_ns() - start >= SPIN_NS) sched_yield();
  }
  pthread_mutex_unlock(&pool.run);
}

unsigned vams_pool_cores(void) {
#ifdef __linux__
  cpu_set_t set;
  if (sched_getaffinity(0, sizeof set, &set) == 0 && CPU_COUNT(&set) > 0) return (unsigned)CPU_COUNT(&set);
#endif
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  return n > 0 ? (unsigned)n : 1u;
}

/* The helpers end before the library is unloaded (their code goes with it). */
__attribute__((destructor)) static void pool_end(void) {
  atomic_store(&pool.stop, 1);
  atomic_fetch_add(&pool.round, 1);
  wake_all();
  for (unsigned k = 0; k < pool.helpers; ++k) pthread_join(pool.threads[k], NULL);
  pool.helpers = 0;
}
