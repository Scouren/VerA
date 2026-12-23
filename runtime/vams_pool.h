/* Threads that share one piece of work at a time: one pool for a process (or a library),
 * made at the first job that asks for more than one thread.
 *
 * The work is cut into chunks that write disjoint memory. Every thread, the caller
 * included, claims the next chunk from a counter: a helper that does not come costs
 * nothing, as the caller then does all chunks itself. After a job helpers spin for about
 * 20 us and then sleep. Waking one costs 17 to 35 us, so the caller says whether the job is
 * worth it (docs/notes/sim-run.md).
 */
#ifndef VAMS_POOL_H
#define VAMS_POOL_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef void vams_pool_fn(void* job, uint64_t chunk);

#define VAMS_POOL_SHARE_NS 4000.0 /* a job of less is done by the caller alone */
#define VAMS_POOL_WAKE_NS 80000.0 /* a job of this is worth waking helpers */

/* fn(job, c) once for every c in [0, chunks), on at most `threads` threads; back when all are
 * done. `work_ns`: what the whole job takes on one thread, by the caller's estimate. While
 * another thread's job has the pool, or inside a job, the caller does its chunks alone. */
void vams_pool_run(unsigned threads, uint64_t chunks, double work_ns, vams_pool_fn* fn, void* job);
/* The processors this process may use (its affinity mask), at least 1. */
unsigned vams_pool_cores(void);

/* One turn of a loop that waits for another thread. */
static inline void vams_pool_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__)
  __asm__ volatile("yield");
#endif
}

#ifdef __cplusplus
}
#endif
#endif
