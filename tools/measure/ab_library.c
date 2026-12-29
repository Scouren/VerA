/* Two contract libraries of one model: do they compute the same bits, and which is faster?
 *
 *   cc -O2 -Iruntime tools/measure/ab_library.c -ldl -lm -o ab_library
 *   ./ab_library check A.so B.so [POINTS]                     every kernel, bit for bit; exit status 1 if one differs
 *   ./ab_library time  A.so B.so [SPAN ROUNDS INSTANCES]      ns per instance and kernel, in turns
 *
 * Made with `vamsc model.va --emit=shared -o A.so`. The libraries run in turns, in slices of some
 * microseconds: on a busy machine the figure to trust is the median of B / A over neighbouring slices.
 * The same for OSDI libraries: ab_osdi.c. */
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "vams_model.h"

typedef struct {
  const vams_model* model;
  double *cache, *res, *chg, *jr, *jq; /* what its kernels write */
} side;
static side sides[2];
static size_t nodes, entries, params;
static size_t differ;

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e9 + t.tv_nsec;
}
static double* vec(size_t n) { /* zeroed, aligned as the batch kernels ask */
  const size_t bytes = (n * sizeof(double) + 127) / 64 * 64;
  double* p = aligned_alloc(64, bytes);
  memset(p, 0, bytes);
  return p;
}
static double within(double span) {
  return span * (2 * drand48() - 1);
}

static void same(const char* what, const double* a, const double* b, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    if (!memcmp(a + i, b + i, sizeof *a) || (isnan(a[i]) && isnan(b[i]))) continue;
    if (differ++ < 10) printf("  %s[%zu]: %.17g is not %.17g\n", what, i, b[i], a[i]);
  }
}

static int load(const char* path, side* s) {
  void* h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!h) return fprintf(stderr, "%s\n", dlerror()), 0;
  s->model = ((const vams_model* const*)dlsym(h, "vams_models"))[0];
  return 1;
}

/* ---- check ---- */
static void nodes_kernel(side* s, const double* V, const double* P, double temperature) {
  memset(s->res, 77, nodes * 8), memset(s->chg, 77, nodes * 8);
  memset(s->jr, 0, entries * 8), memset(s->jq, 0, entries * 8);
  s->model->eval_nodes(V, P, s->cache, temperature, 0, s->res, s->chg, s->jr, s->jq, 0, 0, 0);
}

/* The batch kernel against eval_nodes of the same library, for three instances. */
static void check_batch(side* s, const double* V, const double* P, double temperature) {
  enum { INSTANCES = 3 };
  const size_t W = s->model->vector_width, N = (INSTANCES + W - 1) / W * W, cached = s->model->num_cache;
  double *bV = vec(nodes * N), *bP = vec(params * N), *bC = vec((cached + 1) * N), *one = vec(nodes);
  double *bR = vec(nodes * N), *bQ = vec(nodes * N), *bG = vec(entries * N), *bJ = vec(entries * N);
  for (size_t i = 0; i < N; ++i) {
    for (size_t j = 0; j < nodes; ++j) bV[j * N + i] = V[j] * (1 + 0.1 * i);
    for (size_t j = 0; j < params; ++j) bP[j * N + i] = P[j];
    for (size_t j = 0; j < cached; ++j) bC[j * N + i] = s->cache[j];
  }
  s->model->eval_nodes_batch(INSTANCES, N, bV, bP, bC, temperature, 0, bR, bQ, bG, bJ, 0, 0, 0);
  for (size_t i = 0; i < INSTANCES; ++i) {
    for (size_t j = 0; j < nodes; ++j) one[j] = V[j] * (1 + 0.1 * i);
    nodes_kernel(s, one, P, temperature);
    for (size_t j = 0; j < nodes; ++j) same("batch RES", s->res + j, bR + j * N + i, 1);
    for (size_t j = 0; j < nodes; ++j) same("batch CHG", s->chg + j, bQ + j * N + i, 1);
    for (size_t j = 0; j < entries; ++j) same("batch JR", s->jr + j, bG + j * N + i, 1);
    for (size_t j = 0; j < entries; ++j) same("batch JQ", s->jq + j, bJ + j * N + i, 1);
  }
  free(bV), free(bP), free(bC), free(one), free(bR), free(bQ), free(bG), free(bJ);
}

/* The parameter card: values given at random, some of them refused. */
static void check_cards(int points) {
  const vams_model *a = sides[0].model, *b = sides[1].model;
  if (!a->param_setup != !b->param_setup) printf("  only one has param_setup\n"), ++differ;
  if (!a->param_setup || !b->param_setup) return;
  double *in = vec(params), *out[2] = {vec(params), vec(params)};
  uint8_t *given = calloc(params + 1, 1), *refused[2] = {calloc(params + 1, 1), calloc(params + 1, 1)};
  const char **text = calloc(params + 1, sizeof *text), **none = calloc(params + 1, sizeof *none);
  for (int k = 0; k < points; ++k) {
    for (size_t i = 0; i < params; ++i) {
      given[i] = drand48() < 0.05 * k;
      in[i] = a->param_defaults[i] * (3 * drand48() - 0.2);
    }
    for (int w = 0; w < 2; ++w) {
      memset(refused[w], 0, params);
      sides[w].model->param_setup(in, none, given, out[w], text, refused[w]);
    }
    same("param_setup", out[0], out[1], params);
    if (memcmp(refused[0], refused[1], params)) printf("  refused[] differs\n"), ++differ;
  }
}

static int check(int points) {
  double *V = vec(nodes), *P = vec(params);
  for (int k = 0; k < points; ++k) {
    const double temperature = 250 + 150 * drand48(), span = k % 3 ? 1.5 : 1e-3;
    for (size_t i = 0; i < nodes; ++i) V[i] = k == 0 ? 0 : within(span);
    for (size_t i = 0; i < params; ++i) P[i] = sides[0].model->param_defaults[i] * (k < 2 ? 1 : 1 + 0.5 * drand48());
    for (int w = 0; w < 2; ++w) {
      if (sides[w].model->setup) sides[w].model->setup(P, temperature, sides[w].cache);
      nodes_kernel(&sides[w], V, P, temperature);
    }
    same("RES", sides[0].res, sides[1].res, nodes), same("CHG", sides[0].chg, sides[1].chg, nodes);
    same("JR", sides[0].jr, sides[1].jr, entries), same("JQ", sides[0].jq, sides[1].jq, entries);
    for (int w = 0; w < 2; ++w) {
      side* s = &sides[w];
      memset(s->jr, 0, entries * 8);
      s->model->eval_nodes_resist(V, P, s->cache, temperature, 0, s->res, s->jr, 0, 0, 0);
    }
    same("resistive RES", sides[0].res, sides[1].res, nodes), same("resistive JR", sides[0].jr, sides[1].jr, entries);
    for (int w = 0; w < 2 && k < 3; ++w) check_batch(&sides[w], V, P, temperature);
  }
  check_cards(points);
  printf("%zu nodes, %zu entries, %zu parameters, cache %u / %u; %d points: %zu values differ\n", nodes, entries,
         params, sides[0].model->num_cache, sides[1].model->num_cache, points, differ);
  return differ != 0;
}

/* ---- time ---- */
static int ascending(const void* a, const void* b) {
  const double x = *(const double*)a, y = *(const double*)b;
  return (x > y) - (x < y);
}

static void times(double span, int rounds, size_t N) {
  enum { NODES, RESIST, BATCH, SETUP, KERNELS };
  static const char* names[KERNELS] = {"nodes", "resist", "batch", "setup"};
  const double T = 300.15;
  const size_t slice = N > 64 ? 64 : N, state = sides[0].model->num_state;
  double *V = vec(nodes * N), *P = vec(params * N), *C[2], *one = vec(nodes), *taken[KERNELS][2];
  double *R = vec(nodes * N), *Q = vec(nodes * N), *G = vec(entries * N), *J = vec(entries * N);
  double *before = vec((state + 1) * N), *after = vec((state + 1) * N);
  for (size_t i = 0; i < nodes * N; ++i) V[i] = within(span);
  for (size_t i = 0; i < params * N; ++i) P[i] = sides[0].model->param_defaults[i / N];
  for (int w = 0; w < 2; ++w) {
    const vams_model* m = sides[w].model;
    if (m->setup) m->setup(m->param_defaults, T, sides[w].cache);
    C[w] = vec((m->num_cache + 1) * N);
    for (size_t i = 0; i < m->num_cache * N; ++i) C[w][i] = sides[w].cache[i / N];
    for (int k = 0; k < KERNELS; ++k) taken[k][w] = vec((size_t)rounds);
  }
  for (int t = 0; t < rounds; ++t)
    for (int turn = 0; turn < 2; ++turn) {
      const int w = (turn + t) & 1;
      const side* s = &sides[w];
      const vams_model* m = s->model;
      const double start = now();
      for (size_t i = 0; i < slice; ++i) {
        for (size_t k = 0; k < nodes; ++k) one[k] = V[k * N + i];
        m->eval_nodes(one, m->param_defaults, s->cache, T, 0, s->res, s->chg, s->jr, s->jq, before, after, 0);
      }
      const double nodes_done = now();
      for (size_t i = 0; i < slice; ++i) {
        for (size_t k = 0; k < nodes; ++k) one[k] = V[k * N + i];
        m->eval_nodes_resist(one, m->param_defaults, s->cache, T, 0, s->res, s->jr, before, after, 0);
      }
      const double resist_done = now();
      m->eval_nodes_batch(N, N, V, P, C[w], T, 0, R, Q, G, J, before, after, 0);
      const double batch_done = now();
      if (m->setup) m->setup(m->param_defaults, T, s->cache);
      taken[NODES][w][t] = (nodes_done - start) / slice;
      taken[RESIST][w][t] = (resist_done - nodes_done) / slice;
      taken[BATCH][w][t] = (batch_done - resist_done) / N;
      taken[SETUP][w][t] = now() - batch_done;
    }
  printf("ns per instance   least A, B (B/A)   lower quartile A, B (B/A)   median of B/A\n");
  for (int k = 0; k < KERNELS; ++k) {
    double *a = taken[k][0], *b = taken[k][1], *ratio = vec((size_t)rounds);
    for (int t = 0; t < rounds; ++t) ratio[t] = b[t] / a[t];
    for (int i = 0; i < 3; ++i) qsort((double*[]){a, b, ratio}[i], (size_t)rounds, sizeof *a, ascending);
    const int q = rounds / 4;
    printf("%-7s %9.2f %9.2f (%.3f)  %9.2f %9.2f (%.3f)  %.3f\n", names[k], a[0], b[0], b[0] / a[0], a[q], b[q],
           b[q] / a[q], ratio[rounds / 2]);
  }
}

int main(int argc, char** argv) {
  const int is_check = argc >= 4 && !strcmp(argv[1], "check"), is_time = argc >= 4 && !strcmp(argv[1], "time");
  if (!is_check && !is_time) {
    fprintf(stderr, "usage: ab_library check|time A.so B.so ... (see the head of the source)\n");
    return 2;
  }
  if (!getenv("AB_LIBRARY")) { /* the kernels of a flattened hierarchy have large frames */
    const struct rlimit stack = {1ul << 28, RLIM_INFINITY};
    setrlimit(RLIMIT_STACK, &stack);
    setenv("AB_LIBRARY", "1", 1);
    execv("/proc/self/exe", argv);
  }
  if (!load(argv[2], &sides[0]) || !load(argv[3], &sides[1])) return 2;
  const vams_model *a = sides[0].model, *b = sides[1].model;
  nodes = a->num_nodes, entries = a->num_jac_entries, params = a->num_params;
  if (nodes != b->num_nodes || entries != b->num_jac_entries || params != b->num_params ||
      memcmp(a->jac_entries, b->jac_entries, entries * sizeof *a->jac_entries)) {
    fprintf(stderr, "not two libraries of one model\n");
    return 2;
  }
  for (side* s = sides; s < sides + 2; ++s) {
    s->cache = vec(s->model->num_cache + 1);
    s->res = vec(nodes), s->chg = vec(nodes), s->jr = vec(entries), s->jq = vec(entries);
  }
  srand48(7);
  if (is_check) return check(argc > 4 ? atoi(argv[4]) : 20);
  times(argc > 4 ? atof(argv[4]) : 0.8, argc > 5 ? atoi(argv[5]) : 1000, argc > 6 ? (size_t)atoi(argv[6]) : 64);
  return 0;
}
