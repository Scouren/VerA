#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "vams_model.h"
/* Two libraries of one model in turns, for differences of a percent on a busy machine (docs/notes/mathlib.md):
 * cc -O2 -Iruntime tools/gm/ab_kernels.c -ldl -o ab; ./ab A.so B.so SPAN ROUNDS [INSTANCES]. Per kernel: the least
 * and the lower-quartile ns per instance, and the median of B/A over neighbouring slices. */
static double now() {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e9 + t.tv_nsec;
}
static int cmp(const void* a, const void* b) {
  double x = *(double*)a, y = *(double*)b;
  return x < y ? -1 : x > y;
}
int N = 64;
int main(int c, char** v) {
  double span = atof(v[3]);
  int rounds = atoi(v[4]);
  if (c > 5) N = atoi(v[5]);
  const vams_model* M[2];
  for (int w = 0; w < 2; w++) {
    void* h = dlopen(v[1 + w], RTLD_NOW | RTLD_LOCAL);
    if (!h) {
      puts(dlerror());
      return 1;
    }
    M[w] = ((const vams_model* const*)dlsym(h, "vams_models"))[0];
  }
  const vams_model* m = M[0];
  unsigned nn = m->num_nodes, ne = m->num_jac_entries,
           nc = M[0]->num_cache > M[1]->num_cache ? M[0]->num_cache : M[1]->num_cache, st = m->num_state;
#define A(k) aligned_alloc(64, ((8ul * N * ((k) + 8)) + 63) / 64 * 64)
  double *V = A(nn), *P = A(m->num_params), *C[2] = {A(nc), A(nc)}, *R = A(nn), *Q = A(nn), *J = A(ne), *K = A(ne),
         *prev = calloc(N * (st + 8), 8), *next = calloc(N * (st + 8), 8);
  static double cache[2][65536], vi[4096], r[4096], q[4096], j[65536], k2[65536], ps[4096], pn[4096];
  srand48(3);
  for (int w = 0; w < 2; w++) {
    if (M[w]->setup) M[w]->setup(m->param_defaults, 300.15, cache[w]);
    for (unsigned k = 0; k < M[w]->num_cache; k++)
      for (int i = 0; i < N; i++) C[w][(size_t)k * N + i] = cache[w][k];
  }
  for (int i = 0; i < N; i++) {
    for (unsigned k = 0; k < nn; k++) V[(size_t)k * N + i] = span * (drand48() * 2 - 1);
    for (unsigned k = 0; k < m->num_params; k++) P[(size_t)k * N + i] = m->param_defaults[k];
  }
  double* T[3][2];
  for (int f = 0; f < 3; f++)
    for (int w = 0; w < 2; w++) T[f][w] = malloc(8 * rounds);
  int S = N > 64 ? 64 : N;
  for (int t = 0; t < rounds; t++)
    for (int x = 0; x < 2; x++) {
      int w = (x + t) & 1;
      const vams_model* z = M[w];
      double a = now();
      for (int i = 0; i < S; i++) {
        for (unsigned k = 0; k < nn; k++) vi[k] = V[(size_t)k * N + i];
        z->eval_nodes(vi, z->param_defaults, cache[w], 300.15, 0, r, q, j, k2, ps, pn, 0);
      }
      double b = now();
      for (int i = 0; i < S; i++) {
        for (unsigned k = 0; k < nn; k++) vi[k] = V[(size_t)k * N + i];
        z->eval_nodes_resist(vi, z->param_defaults, cache[w], 300.15, 0, r, j, ps, pn, 0);
      }
      double d = now();
      z->eval_nodes_batch(N, N, V, P, C[w], 300.15, 0, R, Q, J, K, prev, next, 0);
      double e = now();
      T[0][w][t] = (b - a) / S;
      T[1][w][t] = (d - b) / S;
      T[2][w][t] = (e - d) / N;
    }
  const char* nm[] = {"nodes", "resist", "batch"};
  for (int f = 0; f < 3; f++) {
    double* x = malloc(8 * rounds);
    for (int t = 0; t < rounds; t++) x[t] = T[f][1][t] / T[f][0][t];
    qsort(x, rounds, 8, cmp);
    qsort(T[f][0], rounds, 8, cmp);
    qsort(T[f][1], rounds, 8, cmp);
    printf("%-7s min %8.2f %8.2f (%.3f)  p25 %8.2f %8.2f (%.3f)  median ratio %.3f\n", nm[f], T[f][0][0], T[f][1][0],
           T[f][1][0] / T[f][0][0], T[f][0][rounds / 4], T[f][1][rounds / 4], T[f][1][rounds / 4] / T[f][0][rounds / 4],
           x[rounds / 2]);
  }
}
