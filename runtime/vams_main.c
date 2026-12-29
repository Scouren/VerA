/* libvamsrt: the runtime linked into executables produced by `vamsc --emit=exe`.
 * It provides main(), which evaluates the top model (vams_top) at an operating point:
 *
 *   ./model [name=value]... [--batch N] [--bench N] [--raw] [--list]
 *   ./model [--param NAME=VALUE]...   a program built from a source with `//!` lines runs
 *                that testbench, as `vamsc --run` does (runtime/vams_tb.cpp); --tolerance=... as there
 *   ./model --device=lib:LIB.so | --device=osdi:LIB.osdi [--param ...]   the same testbench
 *                through a library built from the same source (runtime/vams_tb_lib.cpp)
 *
 *   name=value   a node (a net potential, a branch flow `I(a,b)`, an implicit unknown)
 *                or a parameter; $temperature and $abstime also work
 *
 * It prints the node form (eval_nodes): the current and the charge flowing into the
 * device at every node, and the sparse Jacobian. It also runs eval_nodes_resist and
 * checks it against the resistive part, and checks that no element outside the Jacobian
 * pattern was written.
 *
 *   --batch N    N instances go through the SIMD kernel eval_nodes_batch (instance i gets
 *                every potential shifted by i * 1e-3), each is checked against
 *                eval_nodes, and instance 0 is printed
 *   --bench N    time N evaluations with eval_nodes and with eval_nodes_batch
 *   --instances K  the batch of --bench has K instances (default 256: the arrays stay in cache)
 *   --threads T  --bench also times the batch on T threads (the device contract's
 *                batch_parallel; 0: one per core)
 *   --raw        `R node value`, `Q node value`, `JR row col value`, `JQ row col value`
 *                lines (for tests)
 *   --nodes      the default; for scripts that say so
 *   --list       list the models linked into this program
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vams_model.h"
#include "vams_sim.h"

static double now_seconds(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + 1e-9 * (double)ts.tv_nsec;
}

/* Every buffer of the run is freed when the program ends (atexit), whichever way main
 * returns: nothing is left for a leak checker to report. */
static void** owned;
static size_t num_owned, cap_owned;
static vams_env** envs_made; /* make_env's: their contexts and operator states */
static size_t num_envs, cap_envs;
static uint32_t env_sites;
static void free_owned(void) {
  for (size_t k = 0; k < num_envs; ++k) {
    vams_ctx_free(envs_made[k]->ctx);
    /* op_acc: ours (make_env) */
    for (uint32_t s = 0; s < env_sites; ++s)
      vams_op_state_free((vams_op_state*)&envs_made[k]->op_acc[s]), vams_op_state_free(&envs_made[k]->op_next[s]);
  }
  free(envs_made);
  envs_made = NULL, num_envs = cap_envs = 0;
  while (num_owned > 0) free(owned[--num_owned]);
  free(owned);
  owned = NULL;
  cap_owned = 0;
}
static void* xcalloc(size_t n, size_t size) {
  if (!owned) atexit(free_owned);
  if (num_owned == cap_owned) {
    void** grown = (void**)realloc(owned, sizeof(void*) * (cap_owned ? 2 * cap_owned : 64));
    if (!grown) {
      fprintf(stderr, "out of memory\n");
      exit(2);
    }
    owned = grown;
    cap_owned = cap_owned ? 2 * cap_owned : 64;
  }
  void* p = calloc(n ? n : 1, size);
  if (!p) {
    fprintf(stderr, "out of memory\n");
    exit(2);
  }
  owned[num_owned++] = p;
  return p;
}

/* The run-time library's view of one evaluation, for a model whose kernels call it
 * (VAMS_FLAG_NEEDS_ENV): a static point of a DC analysis, a fresh context, every operator
 * site as after a reset. NULL for any other model. */
static vams_step env_step;
static vams_env* make_env(const vams_model* m) {
  if (!(m->flags & VAMS_FLAG_NEEDS_ENV)) return NULL;
  vams_env* env = xcalloc(1, sizeof(vams_env));
  env_step.analysis = VAMS_ANALYSIS_DC;
  env_step.temperature = 300.15;
  env_step.iteration = 1;
  env->step = &env_step;
  env->ctx = vams_ctx_new();
  env->op_acc = xcalloc(m->num_op_sites, sizeof(vams_op_state));
  env->op_next = xcalloc(m->num_op_sites, sizeof(vams_op_state));
  if (num_envs == cap_envs) {
    vams_env** grown = (vams_env**)realloc(envs_made, sizeof(vams_env*) * (cap_envs ? 2 * cap_envs : 16));
    if (!grown) {
      fprintf(stderr, "out of memory\n");
      exit(2);
    }
    envs_made = grown;
    cap_envs = cap_envs ? 2 * cap_envs : 16;
  }
  envs_made[num_envs++] = env;
  env_sites = m->num_op_sites;
  return env;
}
static vams_env* make_envs(const vams_model* m, size_t n) {
  if (!(m->flags & VAMS_FLAG_NEEDS_ENV)) return NULL;
  vams_env* envs = xcalloc(n, sizeof(vams_env));
  for (size_t i = 0; i < n; ++i) {
    envs[i] = *make_env(m);
    envs_made[num_envs - 1] = &envs[i]; /* the copy is the one evaluated */
  }
  return envs;
}

/* Shortest decimal text that reads back as the same double (what vamsc prints). */
static void print_real(double v) {
  char buf[40];
  if (v != v) {
    fputs("nan", stdout);
    return;
  }
  if (v - v != 0.0) { /* infinite */
    fputs(v < 0 ? "-inf" : "inf", stdout);
    return;
  }
  for (int precision = 1; precision <= 17; ++precision) {
    snprintf(buf, sizeof buf, "%.*g", precision, v);
    if (strtod(buf, NULL) == v) break;
  }
  fputs(buf, stdout);
}

/* Are two results of the same computation equal? NaN equals NaN, an infinity only itself;
 * otherwise the difference is judged against the larger of the two and `scale`. */
static int same_value(double a, double b, double scale, double tolerance) {
  if (a != a || b != b) return a != a && b != b;
  if (a - a != 0.0 || b - b != 0.0) return a == b;
  double m = fabs(a) > fabs(b) ? fabs(a) : fabs(b);
  if (scale > m) m = scale;
  return fabs(a - b) <= tolerance * m;
}

/* --nodes: the node form (vams_model.h). */
/* n instances as a struct of arrays: instance i gets every potential shifted by i * 1e-3, the same parameters and
 * cache. */
typedef struct batch {
  size_t n, stride; /* whole SIMD groups; the padding lanes stay zero */
  double *V, *P, *cache, *RES, *CHG, *JR, *JQ, *prev, *next;
} batch;
static batch make_batch(const vams_model* m, size_t n, const double* V, const double* P, const double* cache) {
  const size_t stride = vams_batch_stride(n, m->vector_width);
  batch b = {n, stride, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
  b.V = xcalloc(m->num_nodes * stride, sizeof(double)), b.P = xcalloc(m->num_params * stride, sizeof(double)),
  b.cache = xcalloc(m->num_cache * stride, sizeof(double));
  b.RES = xcalloc(m->num_nodes * stride, sizeof(double)), b.CHG = xcalloc(m->num_nodes * stride, sizeof(double));
  b.JR = xcalloc(m->num_jac_entries * stride, sizeof(double)),
  b.JQ = xcalloc(m->num_jac_entries * stride, sizeof(double));
  b.prev = xcalloc(m->num_state * stride, sizeof(double)), b.next = xcalloc(m->num_state * stride, sizeof(double));
  for (size_t i = 0; i < n; ++i) {
    for (uint32_t k = 0; k < m->num_nodes; ++k) b.V[k * stride + i] = V[k] + 1e-3 * (double)i;
    for (uint32_t k = 0; k < m->num_params; ++k) b.P[k * stride + i] = P[k];
    for (uint32_t k = 0; k < m->num_cache; ++k) b.cache[k * stride + i] = cache[k];
  }
  return b;
}
static uint32_t eval_batch(const vams_model* m, const batch* b, double temperature, double abstime, vams_env* envs) {
  return m->eval_nodes_batch(b->n, b->stride, b->V, b->P, b->cache, temperature, abstime, b->RES, b->CHG, b->JR, b->JQ,
                             b->prev, b->next, envs);
}

/* --bench: eval_nodes against eval_nodes_batch. */
static int bench_nodes(const vams_model* m, const double* V, const double* P, const double* cache, double temperature,
                       double abstime, long bench, long instances, long threads) {
  uint32_t nets = m->num_nodes, entries = m->num_jac_entries, W = m->vector_width, S = m->num_state;
  vams_env* env = make_env(m);
  size_t n = instances > 0 ? (size_t)instances : 256; /* 256: small enough that every array stays in the L1/L2 cache */
  vams_env* envs = make_envs(m, n);
  double* prev = xcalloc(S, sizeof(double));
  double* next = xcalloc(S, sizeof(double));
  const batch b = make_batch(m, n, V, P, cache);
  double* vi = xcalloc(nets, sizeof(double));
  double* RES = xcalloc(nets, sizeof(double));
  double* CHG = xcalloc(nets, sizeof(double));
  double* JR = xcalloc(entries, sizeof(double));
  double* JQ = xcalloc(entries, sizeof(double));
  long rounds = bench / (long)n + 1;
  double t0 = now_seconds(), sink = 0.0;
  for (long r = 0; r < rounds; ++r)
    for (size_t i = 0; i < n; ++i) {
      for (uint32_t k = 0; k < nets; ++k) vi[k] = b.V[k * b.stride + i];
      m->eval_nodes(vi, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, env);
      sink += nets ? RES[0] : 0.0;
    }
  double scalar = now_seconds() - t0;
  t0 = now_seconds();
  for (long r = 0; r < rounds; ++r) {
    eval_batch(m, &b, temperature, abstime, envs);
    sink += nets ? b.RES[0] : 0.0;
  }
  double vector = now_seconds() - t0;
  double evals = (double)rounds * (double)n;
  printf(
      "module %s: %.0f evaluations\n  scalar kernel  %8.2f ns per instance\n  batch kernel   %8.2f ns per instance  "
      "(%u instances per vector, %.2fx)\n",
      m->name, evals, 1e9 * scalar / evals, 1e9 * vector / evals, W, scalar / vector);
  if (threads != 1 && m->contract && m->contract->batch_parallel) {
    t0 = now_seconds();
    for (long r = 0; r < rounds; ++r) {
      m->contract->batch_parallel(m, (uint32_t)threads, n, b.stride, b.V, b.P, b.cache, temperature, abstime, b.RES,
                                  b.CHG, b.JR, b.JQ, b.prev, b.next, envs);
      sink += nets ? b.RES[0] : 0.0;
    }
    double parallel = now_seconds() - t0;
    printf("  batch, threads %8.2f ns per instance  (%ld threads, %.2fx the batch kernel)\n", 1e9 * parallel / evals,
           threads, vector / parallel);
  }
  return sink != sink ? 3 : 0; /* NaN check keeps the loops from being optimised away */
}

/* What one evaluation of the node form writes. The elements of a part that an entry does not have keep UNWRITTEN. */
#define UNWRITTEN 777.0
typedef struct nodes {
  double *RES, *CHG, *JR, *JQ;
} nodes;
static nodes make_nodes(const vams_model* m) {
  nodes o = {xcalloc(m->num_nodes, sizeof(double)), xcalloc(m->num_nodes, sizeof(double)),
             xcalloc(m->num_jac_entries, sizeof(double)), xcalloc(m->num_jac_entries, sizeof(double))};
  for (uint32_t k = 0; k < m->num_jac_entries; ++k) o.JR[k] = o.JQ[k] = UNWRITTEN;
  return o;
}
static double* fresh_state(const vams_model* m) { /* of an instance after a reset */
  double* state = xcalloc(m->num_state, sizeof(double));
  for (uint32_t k = 0; k < m->num_state && m->state_init; ++k) state[k] = m->state_init[k];
  return state;
}
static double largest(const double* v, uint32_t n) {
  double big = 0.0;
  for (uint32_t k = 0; k < n; ++k) big = fabs(v[k]) > big ? fabs(v[k]) : big;
  return big;
}
static double largest_part(const vams_model* m, const double* v, uint32_t part) { /* part: VAMS_JAC_RESIST or _REACT */
  double big = 0.0;
  for (uint32_t k = 0; k < m->num_jac_entries; ++k)
    if ((m->jac_entries[k].flags & part) && fabs(v[k]) > big) big = fabs(v[k]);
  return big;
}

/* How many values differ between eval_nodes and eval_nodes_resist, or were written though the pattern has them not. */
static int resist_differs(const vams_model* m, const nodes* full, const nodes* resist) {
  int bad = 0;
  const double current = largest(full->RES, m->num_nodes), slope = largest_part(m, full->JR, VAMS_JAC_RESIST);
  for (uint32_t i = 0; i < m->num_nodes; ++i) bad += !same_value(full->RES[i], resist->RES[i], current, 1e-9);
  for (uint32_t k = 0; k < m->num_jac_entries; ++k) {
    const uint32_t flags = m->jac_entries[k].flags;
    if (flags & VAMS_JAC_RESIST)
      bad += !same_value(full->JR[k], resist->JR[k], slope, 1e-9);
    else
      bad += full->JR[k] != UNWRITTEN || resist->JR[k] != UNWRITTEN;
    if (!(flags & VAMS_JAC_REACT)) bad += full->JQ[k] != UNWRITTEN;
  }
  return bad;
}

/* --batch: n instances as a struct of arrays through the SIMD kernel, each against the scalar kernel. Then instance 0
 * (the unshifted point) is what gets printed: it goes into `print`. Returns how many values differ. */
static int batch_differs(const vams_model* m, size_t n, const double* V, const double* P, const double* cache,
                         double temperature, double abstime, vams_env* env, nodes* print) {
  const uint32_t N = m->num_nodes, E = m->num_jac_entries, S = m->num_state;
  const batch b = make_batch(m, n, V, P, cache);
  const size_t stride = b.stride;
  const double* prev = fresh_state(m);
  double *next = xcalloc(S, sizeof(double)), *v = xcalloc(N, sizeof(double));
  const nodes one = make_nodes(m);
  for (uint32_t k = 0; k < S; ++k)
    for (size_t i = 0; i < stride; ++i) b.prev[k * stride + i] = prev[k];
  for (size_t i = 0; i < E * stride; ++i) b.JR[i] = b.JQ[i] = UNWRITTEN;
  const uint32_t batch_status = eval_batch(m, &b, temperature, abstime, make_envs(m, n));
  uint32_t scalar_status = 0;
  int differ = 0;
  for (size_t i = 0; i < n; ++i) {
    for (uint32_t k = 0; k < N; ++k) v[k] = b.V[k * stride + i];
    scalar_status |=
        m->eval_nodes(v, P, cache, temperature, abstime, one.RES, one.CHG, one.JR, one.JQ, prev, next, env);
    for (uint32_t k = 0; k < S; ++k) differ += !same_value(b.next[k * stride + i], next[k], 0.0, 0.0);
    const double current = largest(one.RES, N), charge = largest(one.CHG, N);
    const double slope = largest_part(m, one.JR, VAMS_JAC_RESIST),
                 capacitance = largest_part(m, one.JQ, VAMS_JAC_REACT);
    for (uint32_t k = 0; k < N; ++k)
      differ += !same_value(b.RES[k * stride + i], one.RES[k], current, 1e-9) +
                !same_value(b.CHG[k * stride + i], one.CHG[k], charge, 1e-9);
    for (uint32_t k = 0; k < E; ++k) {
      const uint32_t flags = m->jac_entries[k].flags;
      const double jr = b.JR[k * stride + i], jq = b.JQ[k * stride + i];
      differ += (flags & VAMS_JAC_RESIST) ? !same_value(jr, one.JR[k], slope, 1e-9) : jr != UNWRITTEN;
      differ += (flags & VAMS_JAC_REACT) ? !same_value(jq, one.JQ[k], capacitance, 1e-9) : jq != UNWRITTEN;
    }
  }
  for (uint32_t k = 0; k < N; ++k) print->RES[k] = b.RES[k * stride], print->CHG[k] = b.CHG[k * stride];
  for (uint32_t k = 0; k < E; ++k) print->JR[k] = b.JR[k * stride], print->JQ[k] = b.JQ[k * stride];
  return differ + (batch_status != scalar_status);
}

static void print_raw(const vams_model* m, uint32_t status, const nodes* o) {
  if (status) printf("status %u\n", status);
  for (uint32_t i = 0; i < m->num_nodes; ++i) printf("R %u %.17g\n", i, o->RES[i]);
  for (uint32_t i = 0; i < m->num_nodes; ++i) printf("Q %u %.17g\n", i, o->CHG[i]);
  for (uint32_t k = 0; k < m->num_jac_entries; ++k) {
    const vams_jacobian_entry* e = &m->jac_entries[k];
    if (e->flags & VAMS_JAC_RESIST) printf("JR %u %u %.17g\n", e->row, e->col, o->JR[k]);
    if (e->flags & VAMS_JAC_REACT) printf("JQ %u %u %.17g\n", e->row, e->col, o->JQ[k]);
  }
}
static void print_nodes(const vams_model* m, uint32_t status, const nodes* o) {
  static const char* const when[] = {"const", "param", "temp", "bias"}; /* by VAMS_TIME_* */
  printf("module %s, node form: %u nodes (%u terminals", m->name, m->num_nodes, m->num_terminals);
  if (m->num_flows) printf(", %u branch flows", m->num_flows);
  if (m->num_implicit) printf(", %u implicit", m->num_implicit);
  printf("), %u Jacobian entries\n", m->num_jac_entries);
  if (status)
    printf("  status %u%s%s\n", status, status & VAMS_STATUS_INDEX ? ": an array index was outside its variable" : "",
           status & VAMS_STATUS_UNSETTLED ? ": a probed branch flow did not settle" : "");
  for (uint32_t i = 0; i < m->num_nodes; ++i) {
    printf("  node %s: I = ", m->node_names[i]);
    print_real(o->RES[i]);
    fputs(", Q = ", stdout);
    print_real(o->CHG[i]);
    putchar('\n');
  }
  for (uint32_t k = 0; k < m->num_jac_entries; ++k) {
    const vams_jacobian_entry* e = &m->jac_entries[k];
    printf("  d(%s)/dV(%s):", m->node_names[e->row], m->node_names[e->col]);
    if (e->flags & VAMS_JAC_RESIST) {
      fputs(" dI = ", stdout);
      print_real(o->JR[k]);
      printf(" [%s]", when[VAMS_JAC_RESIST_TIME(e->flags)]);
    }
    if (e->flags & VAMS_JAC_REACT) {
      fputs(" dQ = ", stdout);
      print_real(o->JQ[k]);
      printf(" [%s]", when[VAMS_JAC_REACT_TIME(e->flags)]);
    }
    putchar('\n');
  }
}

static int run_nodes(const vams_model* m, const double* V, const double* P, const double* cache, double temperature,
                     double abstime, int raw, long instances) {
  vams_env* env = make_env(m);
  const double* prev = fresh_state(m);
  double* next = xcalloc(m->num_state, sizeof(double));
  nodes full = make_nodes(m), resist = make_nodes(m);
  const uint32_t status =
      m->eval_nodes(V, P, cache, temperature, abstime, full.RES, full.CHG, full.JR, full.JQ, prev, next, env);
  const uint32_t status2 =
      m->eval_nodes_resist(V, P, cache, temperature, abstime, resist.RES, resist.JR, prev, next, env);
  const int bad = resist_differs(m, &full, &resist) + (status != status2);
  if (instances > 0) {
    const int differ = batch_differs(m, (size_t)instances, V, P, cache, temperature, abstime, env, &full);
    if (differ) {
      fprintf(stderr, "node form: eval_nodes_batch disagrees with eval_nodes in %d value(s) over %ld instances\n",
              differ, instances);
      return 1;
    }
  }
  (raw ? print_raw : print_nodes)(m, status, &full);
  if (bad) {
    fprintf(stderr,
            "node form: eval_nodes_resist disagrees with eval_nodes, or an element outside the pattern was written (%d "
            "value(s))\n",
            bad);
    return 1;
  }
  return 0;
}

/* Defined only in a program built from a source with a testbench. */
#pragma weak vams_top_testbench

int main(int argc, char** argv) {
  const vams_model* m = vams_top;
  if (m->abi_version != VAMS_ABI_VERSION) {
    fprintf(stderr, "model ABI %u, runtime ABI %u\n", m->abi_version, VAMS_ABI_VERSION);
    return 2;
  }
  /* The testbench, unless the arguments ask for something else (a point, --nodes, ...):
   * only --param, --tolerance and --device go with it. */
  if (&vams_top_testbench != NULL && vams_top_testbench.run) {
    int testbench = 1;
    for (int a = 1; a < argc; ++a) {
      if (strcmp(argv[a], "--param") == 0 && a + 1 < argc)
        ++a;
      else if (strncmp(argv[a], "--param=", 8) != 0 && strncmp(argv[a], "--device=", 9) != 0 &&
               strncmp(argv[a], "--tolerance=", 12) != 0)
        testbench = 0;
    }
    if (testbench) return vams_top_testbench.run(&vams_top_testbench, m, argc, argv);
  }
  for (int a = 1; a < argc; ++a) {
    if (strcmp(argv[a], "--list") == 0) {
      for (uint32_t i = 0; i < vams_model_count; ++i)
        printf("%s: %u nets, %u parameters, %u contributions, %u cached values%s\n", vams_models[i]->name,
               vams_models[i]->num_nets, vams_models[i]->num_params, vams_models[i]->num_contribs,
               vams_models[i]->num_cache, vams_models[i] == m ? " (top)" : "");
      return 0;
    }
  }
  uint32_t nets = m->num_nets, params = m->num_params;
  /* the node form's unknowns: nets, branch flows, implicit */
  uint32_t nodes = m->num_nodes > nets ? m->num_nodes : nets;
  double* V = xcalloc(nodes, sizeof(double));
  double* P = xcalloc(params, sizeof(double));
  for (uint32_t i = 0; i < params; ++i) P[i] = m->param_defaults[i];
  double temperature = 300.15, abstime = 0.0;
  long batched = 0, bench = 0, instances = 0, threads = 1;
  int raw = 0;
  for (int a = 1; a < argc; ++a) {
    const char* arg = argv[a];
    const char* eq = strchr(arg, '=');
    if (strcmp(arg, "--raw") == 0)
      raw = 1;
    else if (strcmp(arg, "--nodes") == 0)
      continue;
    else if (strcmp(arg, "--batch") == 0 && a + 1 < argc)
      batched = strtol(argv[++a], NULL, 10);
    else if (strcmp(arg, "--bench") == 0 && a + 1 < argc)
      bench = strtol(argv[++a], NULL, 10);
    else if (strcmp(arg, "--instances") == 0 && a + 1 < argc)
      instances = strtol(argv[++a], NULL, 10);
    else if (strcmp(arg, "--threads") == 0 && a + 1 < argc)
      threads = strtol(argv[++a], NULL, 10);
    else if (eq) {
      size_t len = (size_t)(eq - arg);
      char* end = NULL;
      double value = strtod(eq + 1, &end);
      int found = 0;
      if (end == eq + 1 || *end) {
        fprintf(stderr, "%s: `%s`: expected name=number\n", argv[0], arg);
        return 2;
      }
      for (uint32_t i = 0; i < nodes; ++i) {
        const char* name = i < nets ? m->net_names[i] : m->node_names[i];
        if (strlen(name) == len && strncmp(name, arg, len) == 0) V[i] = value, found = 1;
      }
      for (uint32_t i = 0; i < params; ++i)
        if (strlen(m->param_names[i]) == len && strncmp(m->param_names[i], arg, len) == 0) {
          P[i] = value, found = 1;
          /* a 64-bit integer: its bits (VAMS_PARAM_LONG) */
          if (m->param_info && (m->param_info[i].flags & VAMS_PARAM_LONG)) {
            long long k = strtoll(eq + 1, NULL, 0);
            memcpy(&P[i], &k, sizeof k);
          }
        }
      if (len == 12 && strncmp(arg, "$temperature", len) == 0) temperature = value, found = 1;
      if (len == 8 && strncmp(arg, "$abstime", len) == 0) abstime = value, found = 1;
      if (!found) {
        fprintf(stderr, "%s: `%.*s` is not a net or parameter of module `%s`\n", argv[0], (int)len, arg, m->name);
        return 2;
      }
    } else {
      fprintf(stderr,
              "usage: %s [name=value]... [--batch N] [--bench N [--instances K] [--threads T]] [--raw] [--nodes] "
              "[--list]\n",
              argv[0]);
      return 2;
    }
  }

  double* cache = xcalloc(m->num_cache, sizeof(double));
  if (m->setup) m->setup(P, temperature, cache);
  if (!m->eval_nodes) {
    fprintf(stderr, "module %s has no node form: %s\n", m->name,
            m->node_form_missing ? m->node_form_missing : "(no reason recorded)");
    return 4;
  }
  if (bench > 0) return bench_nodes(m, V, P, cache, temperature, abstime, bench, instances, threads);
  return run_nodes(m, V, P, cache, temperature, abstime, raw, batched);
}
