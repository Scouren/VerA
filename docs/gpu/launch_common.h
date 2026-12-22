/* Shared by the launcher examples: a device-contract library, a batch of random instances with a
 * few shared cards, and the comparison of a GPU's results with eval_nodes, bit for bit. */
#ifndef LAUNCH_COMMON_H
#define LAUNCH_COMMON_H
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vams_model.h"

enum { CARDS = 4 };
typedef struct batch {
  const vams_model* m;
  uint64_t n, stride;                      /* instances; the arrays' stride (at least n and CARDS) */
  double T;
  double *V, *P, *cache;                   /* [nodes], [params], [cache] rows of `stride` */
  uint32_t* card;                          /* [n]: the lane of P and cache an instance uses */
  double *RES, *CHG, *JR, *JQ;             /* what the GPU gives */
  uint32_t* status;
  vams_lane_env env;                       /* the point eval_nodes takes without a vams_env: a dc analysis, no limiting, nothing given.
                                            * The pointers a host fills in are device addresses */
} batch;

static double* rows(uint64_t count, uint64_t stride) { return (double*)calloc((count ? count : 1) * stride, sizeof(double)); }
static double between(double a, double b) { return a + (b - a) * (double)rand() / RAND_MAX; }

static const vams_gpu_image* find_image(const vams_model* m, uint32_t target) {
  for (uint32_t k = 0; k < m->num_gpu_images; ++k)
    if (m->gpu_images[k]->target == target) return m->gpu_images[k];
  fprintf(stderr, "%s has no such GPU image%s%s\n", m->name, m->gpu_missing ? ": it uses " : "", m->gpu_missing ? m->gpu_missing : "");
  exit(1);
}

static batch make_batch(const char* library, uint64_t n) {
  void* lib = dlopen(library, RTLD_NOW);
  if (!lib) { fprintf(stderr, "%s\n", dlerror()); exit(1); }
  const vams_model* const* models = (const vams_model* const*)dlsym(lib, "vams_models");
  batch b;
  memset(&b, 0, sizeof b);
  b.m = models[0];
  if (b.m->abi_version != VAMS_ABI_VERSION) { fprintf(stderr, "another ABI\n"); exit(1); }
  b.n = n;
  b.stride = (n > CARDS ? n : CARDS) + 3; /* need not be n */
  b.T = 300.15;
  b.env.analysis = VAMS_SIM_DC;
  b.env.initial_step = 1;
  b.env.iteration = 1;
  b.V = rows(b.m->num_nodes, b.stride);
  b.P = rows(b.m->num_params, b.stride);
  b.cache = rows(b.m->num_cache, b.stride);
  b.RES = rows(b.m->num_nodes, b.stride);
  b.CHG = rows(b.m->num_nodes, b.stride);
  b.JR = rows(b.m->num_jac_entries, b.stride);
  b.JQ = rows(b.m->num_jac_entries, b.stride);
  b.card = (uint32_t*)calloc(n, sizeof(uint32_t));
  b.status = (uint32_t*)calloc(n, sizeof(uint32_t));
  for (uint32_t k = 0; k < b.m->num_nodes; ++k)
    for (uint64_t i = 0; i < n; ++i) b.V[k * b.stride + i] = between(-1, 1);
  for (uint32_t k = 0; k < b.m->num_params; ++k)
    for (int j = 0; j < CARDS; ++j) b.P[k * b.stride + j] = b.m->param_defaults[k];
  for (uint64_t i = 0; i < n; ++i) b.card[i] = (uint32_t)(i % CARDS);
  if (b.m->num_state) { fprintf(stderr, "this example evaluates models without state only\n"); exit(1); }
  return b;
}

/* Every double of the GPU against eval_nodes on this CPU. Returns the exit status. */
static int compare(const batch* b) {
  const vams_model* m = b->m;
  uint64_t compared = 0, differ = 0;
  double worst = 0;
  double *v = rows(m->num_nodes, 1), *p = rows(m->num_params, 1), *c = rows(m->num_cache, 1), *out[4] = {rows(m->num_nodes, 1), rows(m->num_nodes, 1), rows(m->num_jac_entries, 1), rows(m->num_jac_entries, 1)};
  const double* gpu[4] = {b->RES, b->CHG, b->JR, b->JQ};
  for (uint64_t i = 0; i < b->n; ++i) {
    for (uint32_t k = 0; k < m->num_nodes; ++k) v[k] = b->V[k * b->stride + i];
    for (uint32_t k = 0; k < m->num_params; ++k) p[k] = b->P[k * b->stride + b->card[i]];
    if (m->setup) m->setup(p, b->T, c);
    m->eval_nodes(v, p, c, b->T, 0.0, out[0], out[1], out[2], out[3], NULL, NULL, NULL);
    for (int a = 0; a < 4; ++a)
      for (uint32_t k = 0; k < (a < 2 ? m->num_nodes : m->num_jac_entries); ++k) {
        if (a >= 2 && !(m->jac_entries[k].flags & (a == 2 ? VAMS_JAC_RESIST : VAMS_JAC_REACT))) continue; /* not written */
        const double x = out[a][k], y = gpu[a][k * b->stride + i];
        ++compared;
        if (memcmp(&x, &y, sizeof x) == 0) continue;
        ++differ;
        if (fabs(x - y) > worst * fabs(x)) worst = fabs(x - y) / fabs(x);
      }
  }
  printf("%s: %llu instances, %llu doubles compared with eval_nodes, %llu differ (worst relative %.3g)\n", m->name, (unsigned long long)b->n, (unsigned long long)compared,
         (unsigned long long)differ, worst);
  return differ != 0;
}
#endif
