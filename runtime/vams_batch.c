/* eval_nodes_batch of a module that reads or writes vams_env (vams_batch.h). The instances' environments
 * become arrays, a group of instances goes through the vector kernel, and its results go back. What a
 * lane cannot do is done again by eval_nodes, on its own environment: an evaluation that printed, ended
 * or failed (the status says so), an instance at another analysis or iterate than its group, a host with
 * limiting functions of its own or that wants domain errors. Results are eval_nodes' either way. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "vams_batch.h"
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
