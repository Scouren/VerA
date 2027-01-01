/* eval_nodes_batch of a module that reads or writes vams_env (vams_batch.h). The instances' environments
 * become arrays, a group of instances goes through the vector kernel, and its results go back. What a
 * lane cannot do is done again by eval_nodes, on its own environment: an evaluation that printed, ended
 * or failed (the status says so), an instance at another analysis or iterate than its group, a host with
 * limiting functions of its own or that wants domain errors. Results are eval_nodes' either way. */
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vams_batch.h"
#include "vams_pool.h"
#include "vams_sim.h"

enum { GROUP = 64, STACK = 2048 /* doubles */ };

/* The bits that mean more than numbers: the context has to hear of it from eval_nodes. */
#define AGAIN                                                                                             \
  (VAMS_STATUS_INDEX | VAMS_STATUS_RUNAWAY | VAMS_STATUS_FATAL | VAMS_STATUS_ERROR | VAMS_STATUS_FINISH | \
   VAMS_STATUS_STOP | VAMS_STATUS_DISCONTINUITY | VAMS_STATUS_VETO | VAMS_STATUS_TEXT)

/* Instance i by itself. */
static uint32_t one(const vams_batch_kernel* k, uint64_t i, uint64_t stride, const double* V, const double* P,
                    const double* cache, double temperature, double abstime, double* RES, double* CHG, double* JR,
                    double* JQ, const double* prev, double* next, vams_env* env) {
  const uint64_t N = k->num_nodes, E = k->num_entries, S = k->num_state,
                 total = 3 * N + k->num_params + 2 * E + 2 * S + k->num_cache + 1;
  double small[STACK], *x = total <= STACK ? small : (double*)malloc(total * sizeof(double));
  if (!x) return VAMS_STATUS_FATAL;
  double *v = x, *p = v + N, *r = p + k->num_params, *q = r + N, *jr = q + N, *jq = jr + E, *s = jq + E, *t = s + S,
         *known = t + S;
  for (uint64_t c = 0; c < N; ++c) v[c] = V[c * stride + i];
  for (uint64_t c = 0; c < k->num_params; ++c) p[c] = P[c * stride + i];
  for (uint64_t c = 0; c < S; ++c) s[c] = prev[c * stride + i];
  for (uint64_t c = 0; c < k->num_cache; ++c) known[c] = cache[c * stride + i];
  const uint32_t status = k->one(v, p, known, temperature, abstime, r, q, jr, jq, s, t, env);
  for (uint64_t c = 0; c < N; ++c) RES[c * stride + i] = r[c], CHG[c * stride + i] = q[c];
  for (uint64_t c = 0; c < E; ++c) {
    if (k->parts[c] & VAMS_JAC_RESIST) JR[c * stride + i] = jr[c];
    if (k->parts[c] & VAMS_JAC_REACT) JQ[c * stride + i] = jq[c];
  }
  for (uint64_t c = 0; c < S; ++c) next[c * stride + i] = t[c];
  if (x != small) free(x);
  return status;
}

static void take(double* to, const double* column, uint64_t count) { /* a lane's column into an instance's array */
  if (to)
    for (uint64_t c = 0; c < count; ++c) to[c] = column[c * GROUP];
}

uint32_t vams_dev_batch(const vams_batch_kernel* k, uint64_t n, uint64_t stride, const double* V, const double* P,
                        const double* cache, double temperature, double abstime, double* RES, double* CHG, double* JR,
                        double* JQ, const double* prev, double* next, vams_env* envs) {
  const uint64_t N = k->num_nodes, L = k->num_limits,
                 rows = 3 + k->num_given + k->num_ports + 2 * L + 2 * N + 3ull * k->num_noise + 3ull * k->num_ac +
                        k->num_flows;
  double* block = (double*)aligned_alloc(64, (rows * GROUP + k->num_simparams + 7) / 8 * 8 * sizeof(double));
  uint32_t all = 0;
  if (!block) { /* no memory for the arrays */
    for (uint64_t i = 0; i < n; ++i)
      all |= one(k, i, stride, V, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, envs ? &envs[i] : NULL);
    return all;
  }
  double *mfactor = block, *bound = mfactor + GROUP, *status = bound + GROUP, *given = status + GROUP,
         *ports = given + GROUP * k->num_given, *lim_prev = ports + GROUP * k->num_ports,
         *lim_next = lim_prev + GROUP * L, *rhs = lim_next + GROUP * L, *rhs_q = rhs + GROUP * N,
         *noise = rhs_q + GROUP * N, *ac = noise + 3 * GROUP * k->num_noise, *mode = ac + 3 * GROUP * k->num_ac,
         *simparam = mode + GROUP * k->num_flows;
  /* without environments: the point the library's scratch one stands for (vams_dev_scratch_env) */
  vams_step dc;
  memset(&dc, 0, sizeof dc);
  dc.analysis = VAMS_ANALYSIS_DC;
  dc.initial_step = 1;
  dc.iteration = 1;
  if (!envs) {
    for (uint64_t c = 0; c < GROUP; ++c) mfactor[c] = 1.0;
    memset(given, 0, sizeof(double) * GROUP * k->num_given);
    for (uint64_t c = 0; c < GROUP * (uint64_t)k->num_ports; ++c) ports[c] = 1.0;
    memset(lim_prev, 0, sizeof(double) * GROUP * L);
    for (uint32_t c = 0; c < k->num_simparams; ++c) simparam[c] = NAN;
  }
  for (uint64_t from = 0; from < n; from += GROUP) {
    const uint64_t count = n - from < GROUP ? n - from : GROUP;
    const vams_step* step = &dc;
    uint32_t lim_flags = 0, initial = 0;
    uint8_t alone[GROUP] = {0}; /* the instances eval_nodes does */
    if (envs) {
      const vams_env* first = &envs[from];
      const vams_ctx* ctx = first->ctx;
      step = first->step ? first->step : &dc;
      lim_flags = first->lim_flags;
      initial = first->analog_initial;
      for (uint32_t c = 0; c < k->num_simparams; ++c)
        if (!ctx || !vams_ctx_get_simparam(ctx, k->simparams[c], &simparam[c])) simparam[c] = NAN;
      const uint64_t told = k->num_simparams && ctx ? vams_ctx_simparams_id(ctx) : 0;
      for (uint64_t l = 0; l < count; ++l) {
        const vams_env* e = &envs[from + l];
        const vams_step* s = e->step ? e->step : &dc;
        int differs = e->domain_errors != 0 || (L && e->lim_fns) || e->lim_flags != lim_flags ||
                      e->analog_initial != initial ||
                      (s != step && (s->analysis != step->analysis || s->initial_step != step->initial_step ||
                                     s->final_step != step->final_step || s->iteration != step->iteration));
        if (k->num_simparams) differs = differs || (e->ctx ? vams_ctx_simparams_id(e->ctx) : 0) != told;
        alone[l] = (uint8_t)differs;
        mfactor[l] = e->mfactor == 0.0 ? 1.0 : e->mfactor;
        for (uint32_t c = 0; c < k->num_given; ++c)
          given[c * GROUP + l] = e->param_given && e->param_given[k->given[c]] ? 1.0 : 0.0;
        for (uint32_t c = 0; c < k->num_ports; ++c)
          ports[c * GROUP + l] = !e->port_connected || e->port_connected[c] ? 1.0 : 0.0;
        for (uint64_t c = 0; c < L; ++c) lim_prev[c * GROUP + l] = e->lim_prev ? e->lim_prev[c] : 0.0;
      }
    }
    k->group(count, stride, V + from, P + from, cache ? cache + from : NULL, temperature, abstime, RES + from,
             CHG + from, JR + from, JQ + from, prev + from, next + from, GROUP, n, step->analysis,
             step->initial_step != 0, step->final_step != 0, initial != 0, (uint32_t)step->iteration, lim_flags,
             simparam, mfactor, given, ports, lim_prev, lim_next, rhs, rhs_q, noise, ac, bound, mode, status);
    for (uint64_t l = 0; l < count; ++l) {
      const uint32_t s = (uint32_t)status[l];
      if (!envs) { /* the scratch context's text goes nowhere */
        all |= s & (VAMS_STATUS_INDEX | VAMS_STATUS_UNSETTLED | VAMS_STATUS_RUNAWAY);
        continue;
      }
      vams_env* e = &envs[from + l];
      if (alone[l] || (s & AGAIN)) {
        all |= one(k, from + l, stride, V, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, e);
        continue;
      }
      all |= s & VAMS_STATUS_UNSETTLED;
      if (s & VAMS_STATUS_LIMITED) e->limited = 1;
      if (k->flags & VAMS_GROUP_ENV) e->retry_at = NAN, e->breakpoint = INFINITY;
      if ((k->flags & VAMS_GROUP_CTX) && e->ctx && (e->ctx_used || bound[l] != INFINITY)) {
        vams_ctx_begin(e->ctx, e->step);
        vams_ctx_quiet(e->ctx, e->step, bound[l]);
        e->ctx_used = bound[l] != INFINITY;
      }
      take(e->lim_next, lim_next + l, L);
      if (L) take(e->lim_rhs, rhs + l, N), take(e->lim_rhs_q, rhs_q + l, N);
      take(e->noise, noise + l, 3ull * k->num_noise);
      take(e->ac, ac + l, 3ull * k->num_ac);
      if (e->flow_mode)
        for (uint32_t c = 0; c < k->num_flows; ++c) e->flow_mode[c] = (uint8_t)mode[c * GROUP + l];
    }
  }
  free(block);
  return all;
}

/* ---- eval_nodes_batch over a pool of threads --------------------------------------------------- */

typedef struct batch_job {
  const vams_model* m;
  uint64_t n, stride, chunk;
  const double *V, *P, *cache, *prev;
  double temperature, abstime;
  double *RES, *CHG, *JR, *JQ, *next;
  vams_env* envs;
  atomic_uint status;
} batch_job;

/* What an instance of a model takes, in ns, from the calls so far: instances say little (a
 * diode 0.02 us, a compact model 3). It decides who does the work, not what comes out. A
 * place may be taken over by another model: that one is then timed anew. */
static struct {
  _Atomic(const vams_model*) model;
  _Atomic(double) ns;
} batch_cost[64];
static unsigned batch_place(const vams_model* m) {
  return (unsigned)(((uintptr_t)m >> 4) * 0x9E3779B97F4A7C15u >> 58);
}
static double batch_clock(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}
static double batch_each(const vams_model* m) {
  const unsigned at = batch_place(m);
  return atomic_load(&batch_cost[at].model) == m ? atomic_load(&batch_cost[at].ns) : 0.0;
}
/* n instances since `start`. The shortest time seen counts, forgotten slowly: longer ones are other programs'. */
static void batch_learn(const vams_model* m, uint64_t n, double start) {
  if (n == 0) return;
  const unsigned at = batch_place(m);
  const double ns = (batch_clock() - start) / (double)n, each = batch_each(m);
  atomic_store(&batch_cost[at].ns, each > 0.0 && ns > 1.1 * each ? 1.1 * each : ns);
  atomic_store(&batch_cost[at].model, m);
}

static void batch_chunk(void* job, uint64_t c) {
  batch_job* j = job;
  const uint64_t first = c * j->chunk, count = j->n - first < j->chunk ? j->n - first : j->chunk;
  /* element k of instance first + i is at k * stride + first + i: the arrays from `first` on */
  const double start = batch_clock();
  uint32_t st = j->m->eval_nodes_batch(count, j->stride, j->V + first, j->P + first, j->cache ? j->cache + first : NULL,
                                       j->temperature, j->abstime, j->RES + first, j->CHG ? j->CHG + first : NULL,
                                       j->JR + first, j->JQ ? j->JQ + first : NULL, j->prev ? j->prev + first : NULL,
                                       j->next ? j->next + first : NULL, j->envs ? j->envs + first : NULL);
  batch_learn(j->m, count, start);
  if (st) atomic_fetch_or(&j->status, st);
}
static unsigned cores(void) {
  const char* env = getenv("VAMS_THREADS");
  return env && atoi(env) > 0 ? (unsigned)atoi(env) : vams_pool_cores();
}

uint32_t vams_dev_batch_parallel(const vams_model* m, uint32_t threads, uint64_t n, uint64_t stride, const double* V,
                                 const double* P, const double* cache, double temperature, double abstime, double* RES,
                                 double* CHG, double* JR, double* JQ, const double* prev, double* next,
                                 vams_env* envs) {
  if (threads == 0) threads = cores();
  /* without per-instance environments a model that needs one shares the library's scratch env */
  if ((m->flags & VAMS_FLAG_NEEDS_ENV) && !envs) threads = 1;
  if (threads <= 1)
    return m->eval_nodes_batch(n, stride, V, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, envs);
  const double work = batch_each(m) * (double)n;
  /* chunks of whole vectors, four for each thread; one of less than a quarter of a job worth sharing is too small */
  const uint64_t W = m->vector_width ? m->vector_width : 1;
  uint64_t parts = 4 * (uint64_t)threads;
  if ((double)parts * (VAMS_POOL_SHARE_NS / 4) > work) parts = (uint64_t)(work / (VAMS_POOL_SHARE_NS / 4));
  const uint64_t chunk = parts > 1 ? ((n + parts - 1) / parts + W - 1) / W * W : n;
  if (!(work >= VAMS_POOL_SHARE_NS) || n <= chunk) {
    static atomic_uint calls; /* two looks at the clock are much for a tiny job: one call in 16 */
    const int timed = !(work > 0.0) || work > VAMS_POOL_SHARE_NS / 2 ||
                      atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed) % 16 == 0;
    const double start = timed ? batch_clock() : 0.0;
    const uint32_t st =
        m->eval_nodes_batch(n, stride, V, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, envs);
    if (timed) batch_learn(m, n, start);
    return st;
  }
  batch_job j;
  j.m = m, j.n = n, j.stride = stride, j.chunk = chunk, j.V = V, j.P = P, j.cache = cache, j.prev = prev,
  j.temperature = temperature, j.abstime = abstime;
  j.RES = RES, j.CHG = CHG, j.JR = JR, j.JQ = JQ, j.next = next, j.envs = envs;
  atomic_init(&j.status, 0);
  vams_pool_run(threads, (n + chunk - 1) / chunk, work, batch_chunk, &j);
  return atomic_load(&j.status);
}
