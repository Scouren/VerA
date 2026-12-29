/* Two OSDI libraries of one model: do they do the same to the last bit, and which is faster?
 *
 *   cc -O2 -Iruntime tools/measure/ab_osdi.c -ldl -lm -o ab_osdi
 *   ./ab_osdi check A.osdi B.osdi [SPAN]                       every callback, bit for bit
 *   ./ab_osdi time  A.osdi B.osdi [SPAN ROUNDS INSTANCES]      ns per iterate, in turns
 *   ./ab_osdi run   A.osdi ITERATES [INSTANCES dc|tran]        nothing but iterates (callgrind, perf)
 *
 * An iterate is what a SPICE-like simulator does with a device: eval, then the residual, the Jacobian and
 * the right-hand side. dc: resistive; tran: everything, with load_*_tran. The two libraries run in turns
 * in slices of some microseconds; the figure to trust on a busy machine is the median of B / A over
 * neighbouring slices (docs/notes/mathlib.md). Offsets inside the blobs come from each library's own
 * descriptor, so libraries with different layouts can be compared. */
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "osdi_0_4.h"

enum {
  CALC_ALL = CALC_RESIST_RESIDUAL | CALC_REACT_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_REACT_JACOBIAN |
             CALC_RESIST_LIM_RHS | CALC_REACT_LIM_RHS
};
enum { CALC_DC = CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_RESIST_LIM_RHS };

/* what a simulator publishes, as ngspice names them */
static char* names[] = {"gmin", "tnom", "scale", "reltol", "vntol", "abstol", "sourceScaleFactor", "iteration", NULL};
static double vals[] = {1e-12, 27.0, 1.0, 1e-3, 1e-6, 1e-12, 1.0, 1.0};
static char* names_str[] = {NULL};
static char* vals_str[] = {NULL};

typedef struct {
  const OsdiDescriptor* d;
  const char* path;
  char** inst;
  char* model;
  size_t unknowns;
  double *solution, *rhs, *G, *C, *prev, *next, *noise;
  OsdiSimInfo info;
  uint64_t log_hash;
  uint32_t log_lines;
} host;

static host* logging;
static void on_log(void* handle, const char* msg, uint32_t level) {
  (void)handle;
  if (!logging) return;
  logging->log_lines++;
  logging->log_hash = logging->log_hash * 31u + level;
  for (; *msg; ++msg) logging->log_hash = logging->log_hash * 1099511628211u + (unsigned char)*msg;
}
static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}
static void* zeroed(size_t bytes) { /* as a simulator's calloc gives it: aligned to 16, not to 64 */
  char* p = aligned_alloc(64, (bytes + 64 + 63) / 64 * 64);
  if (!p) exit(2);
  memset(p, 0, bytes + 64);
  return p + 16;
}
/* instance i, afresh: its memory, set-up, places in the matrix and the vectors */
static void make_instance(host* h, int i, double temperature) {
  const OsdiDescriptor* d = h->d;
  const size_t n = d->num_nodes, e = d->num_jacobian_entries, per = n * n;
  OsdiSimParas paras = {names, vals, names_str, vals_str};
  OsdiInitInfo init;
  char* inst = h->inst[i] = zeroed(d->instance_size);
  d->setup_instance(h, inst, h->model, temperature, d->num_terminals, &paras, &init);
  if (init.flags || init.num_errors)
    printf("%s: setup_instance: flags %u, %u errors\n", h->path, init.flags, init.num_errors), exit(2);
  uint32_t* map = (uint32_t*)(inst + d->node_mapping_offset);
  for (uint32_t k = 0; k < n; ++k) map[k] = (uint32_t)(n * (size_t)i + k + 1);
  const bool* collapsed = (const bool*)(inst + d->collapsed_offset);
  for (uint32_t k = 0; k < d->num_collapsible; ++k)
    if (collapsed[k])
      map[d->collapsible[k].node_1] = d->collapsible[k].node_2 == OSDI_NO_OFFSET ? 0 : map[d->collapsible[k].node_2];
  double** ptr = (double**)(inst + d->jacobian_ptr_resist_offset);
  for (uint32_t k = 0; k < e; ++k) {
    const OsdiJacobianEntry* j = &d->jacobian_entries[k];
    const size_t at = per * (size_t)i + (size_t)j->nodes.node_1 * n + j->nodes.node_2;
    ptr[k] = &h->G[at];
    if (j->react_ptr_off != OSDI_NO_OFFSET) *(double**)(inst + j->react_ptr_off) = &h->C[at];
  }
  uint32_t* state = (uint32_t*)(inst + d->state_idx_off);
  for (uint32_t k = 0; k < d->num_states; ++k) state[k] = d->num_states * (uint32_t)i + k;
}
static void open_library(host* h, const char* path, int instances) {
  void* lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!lib) {
    puts(dlerror());
    exit(2);
  }
  const OsdiDescriptor* d = h->d = dlsym(lib, "OSDI_DESCRIPTORS");
  osdi_log_ptr* logger = dlsym(lib, "osdi_log");
  *logger = on_log;
  OsdiSimParas paras = {names, vals, names_str, vals_str};
  OsdiInitInfo init;
  logging = h;
  h->model = zeroed(d->model_size);
  d->setup_model(h, h->model, &paras, &init);
  if (init.flags || init.num_errors)
    printf("%s: setup_model: flags %u, %u errors\n", path, init.flags, init.num_errors), exit(2);
  h->inst = calloc((size_t)instances, sizeof(char*));
  const size_t n = d->num_nodes, per = n * n;
  h->unknowns = n * (size_t)instances + 1;
  h->solution = zeroed(8 * h->unknowns), h->rhs = zeroed(8 * h->unknowns);
  h->G = zeroed(8 * per * (size_t)instances), h->C = zeroed(8 * per * (size_t)instances);
  h->prev = zeroed(8 * ((size_t)d->num_states * (size_t)instances + 1)),
  h->next = zeroed(8 * ((size_t)d->num_states * (size_t)instances + 1));
  h->noise = zeroed(8 * (d->num_noise_src + 1));
  h->path = path;
  for (int i = 0; i < instances; ++i) make_instance(h, i, 300.15);
  memset(&h->info, 0, sizeof h->info);
  h->info.paras = paras;
  h->info.prev_solve = h->solution, h->info.prev_state = h->prev, h->info.next_state = h->next;
  logging = NULL;
}

/* ---- check ---------------------------------------------------------------------------------------- */

static long compared, differing, signs; /* signs: +0 against -0, counted apart where a host only reads the number */
static void differ(const char* what, const double* a, const double* b, size_t n, int step, int strict) {
  for (size_t k = 0; k < n; ++k) {
    ++compared;
    if (memcmp(&a[k], &b[k], 8) == 0 || (isnan(a[k]) && isnan(b[k]))) continue;
    if (!strict && a[k] == 0 && b[k] == 0) {
      ++signs;
      continue;
    }
    if (++differing <= 20) printf("  step %d: %s[%zu]: %.17g and %.17g\n", step, what, k, a[k], b[k]);
  }
}
static void same(const char* what, const double* a, const double* b, size_t n, int step) {
  differ(what, a, b, n, step, 0);
}
/* what a host adds up in arrays it cleared (its matrix, its right-hand side): every bit, a zero's sign too */
static void summed(const char* what, const double* a, const double* b, size_t n, int step) {
  differ(what, a, b, n, step, 1);
}
static void same_u(const char* what, uint64_t a, uint64_t b, int step) {
  ++compared;
  if (a != b && ++differing <= 20)
    printf("  step %d: %s: %llu and %llu\n", step, what, (unsigned long long)a, (unsigned long long)b);
}
static int check(host* h, double span) {
  const OsdiDescriptor* d[2] = {h[0].d, h[1].d};
  const size_t n = d[0]->num_nodes, e = d[0]->num_jacobian_entries;
  if (d[1]->num_nodes != n || d[1]->num_jacobian_entries != e || d[0]->num_states != d[1]->num_states ||
      d[0]->num_params != d[1]->num_params)
    return puts("different devices"), 1;
  static const uint32_t analysis[] = {ANALYSIS_DC | ANALYSIS_STATIC, ANALYSIS_TRAN, ANALYSIS_AC, ANALYSIS_NOISE,
                                      ANALYSIS_IC | ANALYSIS_STATIC};
  static const uint32_t limiting[] = {0, INIT_LIM, ENABLE_LIM};
  static const uint32_t calc[] = {CALC_ALL, CALC_DC, 0, CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN, CALC_ALL};
  /* phase 0: one instance's life with $mfactor 1; 1: the same with 2.5; 2: a host that marks its accepted points with CALC_OP;
   * 3: many short lives, op-vars and noise read at one point of each only (a library may compute them when asked) */
  for (int phase = 0; phase < 4; ++phase) {
    double time = 0.0;
    long look = 0;
    for (int w = 0; w < 2; ++w) {
      OsdiInitInfo init;
      OsdiSimParas paras = {names, vals, names_str, vals_str};
      memset(h[w].prev, 0, 8 * d[w]->num_states), memset(h[w].next, 0, 8 * d[w]->num_states);
      const uint32_t mfactor = d[w]->num_instance_params - 1;
      if (phase)
        *(double*)d[w]->access(h[w].inst[0], h[w].model, mfactor, ACCESS_FLAG_SET | ACCESS_FLAG_INSTANCE) =
            phase & 1 ? 2.5 : 1.0;
      logging = &h[w];
      d[w]->setup_instance(&h[w], h[w].inst[0], h[w].model, 300.15 + 20 * phase, d[w]->num_terminals, &paras, &init);
    }
    for (int step = 0; step < 6000; ++step) {
      const uint32_t kind = (uint32_t)(step / 40) % 5;
      const int near = step % 7 != 0, accept = step % 4 == 3;
      uint32_t flags = analysis[kind] | limiting[step % 40 == 0 ? 1 : lrand48() % 8 ? 2 : 0] | calc[lrand48() % 5];
      if (phase == 2 && accept) flags |= CALC_OP;
      if (kind == 1 && accept) time += 1e-9;
      if (step % 40 == 0) time = 0.0;
      for (size_t k = 0; k < n; ++k) {
        const double r = 2 * drand48() - 1;
        h[0].solution[k + 1] = h[1].solution[k + 1] = near ? h[0].solution[k + 1] + 0.05 * span * r : span * r;
      }
      vals[7] = 1 + step % 4, vals[0] = step % 1000 < 500 ? 1e-12 : 1e-9;
      if (phase == 3 && step % 40 == 0) {
        look = lrand48() % 40;
        for (int w = 0; w < 2; ++w)
          free(h[w].inst[0] - 16), logging = &h[w], make_instance(&h[w], 0, 300.15 + step % 3 * 30);
      }
      const int looks = phase != 3 || step % 40 == look || step % 40 == look + 3;
      const double alpha = step % 11 ? 1e9 * drand48() : 0.0;
      uint32_t ret[2];
      for (int w = 0; w < 2; ++w) {
        logging = &h[w];
        char* inst = h[w].inst[0];
        memset(h[w].rhs, 0, 8 * h[w].unknowns), memset(h[w].G, 0, 8 * n * n), memset(h[w].C, 0, 8 * n * n);
        h[w].info.abstime = time, h[w].info.flags = flags;
        ret[w] = d[w]->eval(&h[w], inst, h[w].model, &h[w].info);
      }
      same_u("eval", ret[0], ret[1], step);
      if (ret[0] & EVAL_RET_FLAG_FATAL) continue;
      same("next_state", h[0].next, h[1].next, d[0]->num_states, step);
      if (d[0]->bound_step_offset != OSDI_NO_OFFSET)
        same("bound_step", (double*)(h[0].inst[0] + d[0]->bound_step_offset),
             (double*)(h[1].inst[0] + d[1]->bound_step_offset), 1, step);
      for (size_t k = 0; k < n; ++k) {
        const OsdiNode *a = &d[0]->nodes[k], *b = &d[1]->nodes[k];
        same("resist_residual", (double*)(h[0].inst[0] + a->resist_residual_off),
             (double*)(h[1].inst[0] + b->resist_residual_off), 1, step);
        if (a->resist_limit_rhs_off != OSDI_NO_OFFSET && b->resist_limit_rhs_off != OSDI_NO_OFFSET)
          same("resist_limit_rhs", (double*)(h[0].inst[0] + a->resist_limit_rhs_off),
               (double*)(h[1].inst[0] + b->resist_limit_rhs_off), 1, step);
        if (a->react_residual_off != OSDI_NO_OFFSET)
          same("react_residual", (double*)(h[0].inst[0] + a->react_residual_off),
               (double*)(h[1].inst[0] + b->react_residual_off), 1, step);
        if (a->react_limit_rhs_off != OSDI_NO_OFFSET && b->react_limit_rhs_off != OSDI_NO_OFFSET)
          same("react_limit_rhs", (double*)(h[0].inst[0] + a->react_limit_rhs_off),
               (double*)(h[1].inst[0] + b->react_limit_rhs_off), 1, step);
      }
#define CHECK summed
#define BOTH(callback, ...)                                                                                            \
  for (int w = 0; w < 2; ++w) d[w]->callback(h[w].inst[0], h[w].model __VA_OPT__(, ) __VA_ARGS__);                     \
  CHECK(#callback " rhs", h[0].rhs, h[1].rhs, h[0].unknowns, step), CHECK(#callback " G", h[0].G, h[1].G, n* n, step), \
      CHECK(#callback " C", h[0].C, h[1].C, n* n, step)
      BOTH(load_residual_resist, h[w].rhs);
      BOTH(load_residual_react, h[w].rhs);
      BOTH(load_limit_rhs_resist, h[w].rhs);
      BOTH(load_limit_rhs_react, h[w].rhs);
      BOTH(load_spice_rhs_dc, h[w].rhs, h[w].solution);
      BOTH(load_spice_rhs_tran, h[w].rhs, h[w].solution, alpha);
      BOTH(load_jacobian_resist);
      BOTH(load_jacobian_react, alpha);
      BOTH(load_jacobian_tran, alpha);
      memset(h[0].G, 0, 8 * n * n), memset(h[1].G, 0, 8 * n * n);
#undef CHECK
#define CHECK same
      BOTH(write_jacobian_array_resist, h[w].G);
      BOTH(write_jacobian_array_react, h[w].C);
      if (looks) BOTH(load_noise, 1e3 * (1 + step % 5), h[w].noise);
      if (looks) same("noise", h[0].noise, h[1].noise, d[0]->num_noise_src, step);
      for (uint32_t k = 0; k < d[0]->num_opvars && looks && (phase != 3 || step % 80 < 60); ++k) {
        const uint32_t id = d[0]->num_params + k;
        same("opvar", d[0]->access(h[0].inst[0], h[0].model, id, 0), d[1]->access(h[1].inst[0], h[1].model, id, 0), 1,
             step);
      }
      if (accept)
        for (int w = 0; w < 2; ++w) memcpy(h[w].prev, h[w].next, 8 * d[w]->num_states);
      same_u("log lines", h[0].log_lines, h[1].log_lines, step);
      same_u("log text", h[0].log_hash, h[1].log_hash, step);
    }
  }
  printf("%ld values compared, %ld differ, %ld zeros of another sign in the instance; %u log lines\n", compared,
         differing, signs, h[0].log_lines);
  return differing != 0;
}

/* ---- time ----------------------------------------------------------------------------------------- */

static int compare(const void* a, const void* b) {
  const double x = *(const double*)a, y = *(const double*)b;
  return x < y ? -1 : x > y;
}
static void iterate(host* h, int from, int count, int tran, double time) {
  const OsdiDescriptor* d = h->d;
  h->info.abstime = tran ? time : 0.0;
  h->info.flags = tran ? (uint32_t)(CALC_ALL | ANALYSIS_TRAN | ENABLE_LIM)
                       : (uint32_t)(CALC_DC | ANALYSIS_DC | ANALYSIS_STATIC | ENABLE_LIM);
  for (int i = from; i < from + count; ++i) {
    char* inst = h->inst[i];
    d->eval(h, inst, h->model, &h->info);
    d->load_residual_resist(inst, h->model, h->rhs);
    if (tran) {
      d->load_residual_react(inst, h->model, h->rhs);
      d->load_jacobian_tran(inst, h->model, 1e9);
      d->load_spice_rhs_tran(inst, h->model, h->rhs, h->solution, 1e9);
    } else {
      d->load_jacobian_resist(inst, h->model);
      d->load_spice_rhs_dc(inst, h->model, h->rhs, h->solution);
    }
  }
}
static void bias(host* h, double span) {
  srand48(3);
  for (size_t k = 1; k < h->unknowns; ++k) h->solution[k] = span * (2 * drand48() - 1);
}
static void timing(host* h, int instances, int rounds) {
  const int slice = instances < 64 ? instances : 64;
  double* t[2] = {malloc(8 * (size_t)rounds), malloc(8 * (size_t)rounds)};
  double* ratio = malloc(8 * (size_t)rounds);
  for (int tran = 0; tran < 2; ++tran) {
    int at = 0;
    for (int r = 0; r < rounds; ++r) {
      for (int k = 0; k < 2; ++k) {
        const int w = (r + k) & 1;
        const double a = now();
        iterate(&h[w], at, slice, tran, 1e-9 * (1 + r / 8));
        t[w][r] = (now() - a) / slice;
      }
      ratio[r] = t[1][r] / t[0][r];
      at = at + 2 * slice <= instances ? at + slice : 0;
    }
    for (int w = 0; w < 2; ++w) qsort(t[w], (size_t)rounds, 8, compare);
    qsort(ratio, (size_t)rounds, 8, compare);
    printf("%-5s p10 %8.1f %8.1f  p25 %8.1f %8.1f  median ratio %.3f\n", tran ? "tran" : "dc", t[0][rounds / 10],
           t[1][rounds / 10], t[0][rounds / 4], t[1][rounds / 4], ratio[rounds / 2]);
  }
}

int main(int argc, char** argv) {
  static host h[2];
  if (argc >= 4 && strcmp(argv[1], "run") == 0) {
    const int instances = argc > 4 ? atoi(argv[4]) : 1, tran = argc > 5 && strcmp(argv[5], "tran") == 0;
    open_library(&h[0], argv[2], instances);
    bias(&h[0], 0.5);
    for (long k = 0; k < atol(argv[3]); ++k) iterate(&h[0], 0, instances, tran, 1e-9 * (double)(1 + k / 4));
    return 0;
  }
  if (argc < 4) return puts("usage: ab_osdi check|time A.osdi B.osdi ... | run A.osdi ITERATES ..."), 2;
  const int is_check = strcmp(argv[1], "check") == 0;
  const double span = argc > 4 ? atof(argv[4]) : 0.5;
  const int rounds = argc > 5 ? atoi(argv[5]) : 2000, instances = is_check ? 1 : argc > 6 ? atoi(argv[6]) : 64;
  for (int w = 0; w < 2; ++w) open_library(&h[w], argv[2 + w], instances), bias(&h[w], span);
  if (is_check) return check(h, span);
  timing(h, instances, rounds);
  return 0;
}
