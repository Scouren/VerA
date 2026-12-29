/* Two libraries of one design, compared bit by bit at random points and timed in turns:
 *   VAMSC_REROLL=0 vamsc d.va --emit=shared -o a.so;  vamsc d.va --emit=shared -o b.so
 *   cc -O2 -Iruntime tools/reroll/ab_large.c -ldl -lm -o ab_large;  ./ab_large a.so b.so POINTS [ROUNDS]
 * Exit status 1 if a bit differs. Everything a library publishes about its size is printed. */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include "vams_model.h"
static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e9 + t.tv_nsec;
}
static double* vec(size_t n) {
  double* p = aligned_alloc(64, (n * 8 + 127) / 64 * 64);
  memset(p, 0, n * 8);
  return p;
}
static size_t bad;
static void same(const char* what, const double* a, const double* b, size_t n) {
  for (size_t i = 0; i < n; ++i)
    if (memcmp(a + i, b + i, 8) && !(a[i] != a[i] && b[i] != b[i]) && bad++ < 10)
      printf("  %s[%zu]: %.17g is not %.17g\n", what, i, b[i], a[i]);
}
int main(int argc, char** argv) {
  const struct rlimit stack = {1ul << 28, RLIM_INFINITY};
  if (!getenv("AB_LARGE")) {
    setrlimit(RLIMIT_STACK, &stack);
    setenv("AB_LARGE", "1", 1);
    execv("/proc/self/exe", argv);
  }
  int points = atoi(argv[3]), rounds = argc > 4 ? atoi(argv[4]) : 0;
  const vams_model* m[2];
  for (int w = 0; w < 2; ++w) {
    void* h = dlopen(argv[1 + w], RTLD_NOW | RTLD_LOCAL);
    if (!h) {
      puts(dlerror());
      return 2;
    }
    m[w] = ((const vams_model* const*)dlsym(h, "vams_models"))[0];
  }
  size_t n = m[0]->num_nodes, e = m[0]->num_jac_entries, p = m[0]->num_params;
  if (n != m[1]->num_nodes || e != m[1]->num_jac_entries || p != m[1]->num_params ||
      memcmp(m[0]->jac_entries, m[1]->jac_entries, e * sizeof *m[0]->jac_entries)) {
    puts("not the same design");
    return 2;
  }
  double *V = vec(n), *P = vec(p), *cache[2], *r[2], *q[2], *g[2], *c[2];
  for (int w = 0; w < 2; ++w)
    cache[w] = vec(m[w]->num_cache + 1), r[w] = vec(n), q[w] = vec(n), g[w] = vec(e), c[w] = vec(e);
  srand48(7);
  for (int k = 0; k < points; ++k) {
    double t = 250 + 150 * drand48(), span = k % 3 ? 1.5 : 1e-3;
    for (size_t i = 0; i < n; ++i) V[i] = k == 0 ? 0 : span * (2 * drand48() - 1);
    for (size_t i = 0; i < p; ++i) P[i] = m[0]->param_defaults[i] * (k < 2 ? 1 : 1 + 0.5 * drand48());
    for (int w = 0; w < 2; ++w) {
      if (m[w]->setup) m[w]->setup(P, t, cache[w]);
      memset(r[w], 77, n * 8), memset(q[w], 77, n * 8), memset(g[w], 0, e * 8), memset(c[w], 0, e * 8);
      m[w]->eval_nodes(V, P, cache[w], t, 0, r[w], q[w], g[w], c[w], 0, 0, 0);
    }
    same("RES", r[0], r[1], n), same("CHG", q[0], q[1], n), same("JR", g[0], g[1], e), same("JQ", c[0], c[1], e);
    for (int w = 0; w < 2; ++w)
      memset(r[w], 77, n * 8), memset(g[w], 0, e * 8),
          m[w]->eval_nodes_resist(V, P, cache[w], t, 0, r[w], g[w], 0, 0, 0);
    same("resist RES", r[0], r[1], n), same("resist JR", g[0], g[1], e);
    if (k > 2) continue;
    size_t W = m[1]->vector_width,
           N = (3 + W - 1) / W * W; /* the batch kernel against eval_nodes of the same library */
    for (int w = 0; w < 2; ++w) {
      size_t nc = m[w]->num_cache;
      double *bV = vec(n * N), *bP = vec(p * N), *bC = vec((nc + 1) * N), *bR = vec(n * N), *bQ = vec(n * N),
             *bG = vec(e * N), *bJ = vec(e * N), *one = vec(e + n);
      for (size_t i = 0; i < N; ++i) {
        for (size_t j = 0; j < n; ++j) bV[j * N + i] = V[j] * (1 + 0.1 * i);
        for (size_t j = 0; j < p; ++j) bP[j * N + i] = P[j];
        for (size_t j = 0; j < nc; ++j) bC[j * N + i] = cache[w][j];
      }
      m[w]->eval_nodes_batch(3, N, bV, bP, bC, t, 0, bR, bQ, bG, bJ, 0, 0, 0);
      for (size_t i = 0; i < 3; ++i) {
        for (size_t j = 0; j < n; ++j) one[j] = V[j] * (1 + 0.1 * i);
        memset(g[w], 0, e * 8), memset(c[w], 0, e * 8);
        m[w]->eval_nodes(one, P, cache[w], t, 0, r[w], q[w], g[w], c[w], 0, 0, 0);
        for (size_t j = 0; j < n; ++j)
          same("batch RES", r[w] + j, bR + j * N + i, 1), same("batch CHG", q[w] + j, bQ + j * N + i, 1);
        for (size_t j = 0; j < e; ++j)
          same("batch JR", g[w] + j, bG + j * N + i, 1), same("batch JQ", c[w] + j, bJ + j * N + i, 1);
      }
      free(bV), free(bP), free(bC), free(bR), free(bQ), free(bG), free(bJ), free(one);
    }
  }
  if (m[0]->param_setup && m[1]->param_setup) { /* the card: values given at random, some of them refused */
    double *in = vec(p), *o[2] = {vec(p), vec(p)};
    uint8_t *given = calloc(p + 1, 1), *no[2] = {calloc(p + 1, 1), calloc(p + 1, 1)};
    const char **text = calloc(p + 1, sizeof *text), **none = calloc(p + 1, sizeof *none);
    for (int k = 0; k < points; ++k) {
      for (size_t i = 0; i < p; ++i)
        given[i] = drand48() < 0.05 * k, in[i] = m[0]->param_defaults[i] * (3 * drand48() - 0.2);
      for (int w = 0; w < 2; ++w) memset(no[w], 0, p), m[w]->param_setup(in, none, given, o[w], text, no[w]);
      same("param_setup", o[0], o[1], p);
      if (memcmp(no[0], no[1], p)) printf("  refused[] differs\n"), ++bad;
    }
  } else if (!m[0]->param_setup != !m[1]->param_setup)
    printf("only one has param_setup\n"), ++bad;
  printf("%zu nodes, %zu entries, %zu parameters, cache %u / %u; %d points: %zu bits differ\n", n, e, p,
         m[0]->num_cache, m[1]->num_cache, points, bad);
  double best[3][2] = {{1e30, 1e30}, {1e30, 1e30}, {1e30, 1e30}};
  for (int k = 0; k < rounds; ++k)
    for (int x = 0; x < 2; ++x) {
      int w = (x + k) & 1;
      double a = now();
      m[w]->eval_nodes(V, P, cache[w], 300, 0, r[w], q[w], g[w], c[w], 0, 0, 0);
      double b = now();
      m[w]->eval_nodes_resist(V, P, cache[w], 300, 0, r[w], g[w], 0, 0, 0);
      double d = now();
      if (m[w]->setup) m[w]->setup(P, 300, cache[w]);
      double f = now();
      if (b - a < best[0][w]) best[0][w] = b - a;
      if (d - b < best[1][w]) best[1][w] = d - b;
      if (f - d < best[2][w]) best[2][w] = f - d;
    }
  if (rounds)
    printf("ns  eval_nodes %.0f / %.0f   resist %.0f / %.0f   setup %.0f / %.0f\n", best[0][0], best[0][1], best[1][0],
           best[1][1], best[2][0], best[2][1]);
  return bad != 0;
}
