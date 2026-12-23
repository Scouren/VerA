/* libvamsrt: the runtime linked into executables produced by `vamsc --emit=exe`.
 * It provides main(), which evaluates the top model (vams_top) at an operating point:
 *
 *   ./model [name=value]... [--batch N] [--bench N] [--raw] [--branch [--ddt X]] [--list]
 *   ./model [--param NAME=VALUE]...   a program built from a source with `//!` lines runs
 *                that testbench, as `vamsc --run` does (runtime/vams_tb.cpp)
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
 *   --nodes      insist on the node form: exit status 4 if the model has none (without
 *                this flag such a model is evaluated in the branch form)
 *   --list       list the models linked into this program
 *
 * The branch form (eval, eval_batch: one value per contribution, dense Jacobian tables,
 * the derivative of every ddt() given) exists in a program built with --branch-form, and
 * for a module that has no node form yet:
 *
 *   --branch     evaluate, --batch and --bench in the branch form; the output has the
 *                format of `vamsc --eval`, with --raw C, JR and JQ as plain numbers.
 *                Exit status 4 if the program has no branch-form kernels
 *   --ddt X      value of every ddt() state derivative (default 0: DC)
 *
 * A top module with digital processes and no analog contributions (or any module, with
 * --digital) is run as a compiled cycle-based model instead:
 *
 *   ./model [signal=0|1]... [: signal=0|1 ...]... [--batch N]
 *
 * Each group between `:` is one step: the signals are set, the model is evaluated, and
 * every signal is printed. With --batch N the same steps drive N instances through the
 * SIMD batch kernel; each instance gets some of the assigned values inverted (a
 * different subset per instance), and every instance is checked against the
 * single-instance kernel after every step.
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
static vams_env** envs_made;   /* make_env's: their contexts and operator states */
static size_t num_envs, cap_envs;
static uint32_t env_sites;
static void free_owned(void) {
  for (size_t k = 0; k < num_envs; ++k) {
    vams_ctx_free(envs_made[k]->ctx);
    for (uint32_t s = 0; s < env_sites; ++s) vams_op_state_free((vams_op_state*)&envs_made[k]->op_acc[s]), vams_op_state_free(&envs_made[k]->op_next[s]);   /* op_acc: ours (make_env) */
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
    envs_made[num_envs - 1] = &envs[i];   /* the copy is the one evaluated */
  }
  return envs;
}

static const char* net_name(const vams_model* m, int32_t net) { return net < 0 ? "gnd" : m->net_names[net]; }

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

static void print_result(const vams_model* m, const double* C, const double* JR, const double* JQ, size_t stride, int raw) {
  uint32_t nets = m->num_nets, contribs = m->num_contribs;
  if (raw) {
    for (uint32_t i = 0; i < contribs; ++i) printf("%.17g\n", C[i * stride]);
    for (uint32_t i = 0; i < contribs * nets; ++i) printf("%.17g\n", JR[i * stride]);
    for (uint32_t i = 0; i < contribs * nets; ++i) printf("%.17g\n", JQ[i * stride]);
    return;
  }
  printf("module %s\n", m->name);
  for (uint32_t i = 0; i < contribs; ++i) {
    const vams_contribution* c = &m->contribs[i];
    printf("  %s(%s, %s) <+ ", c->flow ? "I" : "V", net_name(m, c->pos), net_name(m, c->neg));
    print_real(C[i * stride]);
    putchar('\n');
    for (int reactive = 0; reactive < 2; ++reactive)
      for (uint32_t n = 0; n < nets; ++n) {
        double j = (reactive ? JQ : JR)[(i * nets + n) * stride];
        if (j == 0.0) continue;
        printf("    %s(%s) = ", reactive ? "d(charge)/dV" : "d/dV", m->net_names[n]);
        print_real(j);
        putchar('\n');
      }
  }
}

static int signal_index(const vams_model* m, const char* name, size_t len) {
  for (uint32_t i = 0; i < m->num_signals; ++i)
    if (strlen(m->signal_names[i]) == len && strncmp(m->signal_names[i], name, len) == 0) return (int)i;
  return -1;
}

static int run_digital(const vams_model* m, int argc, char** argv) {
  long batch = 0;
  for (int a = 1; a + 1 < argc; ++a)
    if (strcmp(argv[a], "--batch") == 0) batch = strtol(argv[a + 1], NULL, 10);
  uint32_t signals = m->num_signals, bytes = m->digital_state_bytes, W = m->digital_vector_width;
  size_t n = batch > 0 ? (size_t)batch : 0, stride = (n + W - 1) / W * W;
  uint8_t* state = xcalloc(bytes, 1);
  uint8_t* columns = xcalloc((size_t)bytes * (stride ? stride : 1), 1); /* byte k of instance i: columns[k * stride + i] */
  uint8_t* each = xcalloc((size_t)bytes * (n ? n : 1), 1);              /* the same instances, one at a time */
  m->digital_init(state);
  for (size_t i = 0; i < n; ++i)
    for (uint32_t k = 0; k < bytes; ++k) columns[k * stride + i] = each[i * bytes + k] = state[k];
  printf("module %s\n", m->name);
  int step = 0, assigned = 0, mismatches = 0;
  for (int a = 1; a <= argc; ++a) {
    const char* arg = a < argc ? argv[a] : ":"; /* the end of the arguments ends the last step */
    const char* eq = strchr(arg, '=');
    if (strcmp(arg, "--digital") == 0) continue;
    if (strcmp(arg, "--batch") == 0) {
      ++a;
      continue;
    }
    if (eq) {
      int s = signal_index(m, arg, (size_t)(eq - arg));
      if (s < 0) {
        fprintf(stderr, "%s: `%.*s` is not a signal of module `%s`\n", argv[0], (int)(eq - arg), arg, m->name);
        return 2;
      }
      uint8_t value = (uint8_t)(strtol(eq + 1, NULL, 0) & 1);
      state[s] = value;
      for (size_t i = 0; i < n; ++i) /* instance i inverts a different subset of the assignments */
        columns[(size_t)s * stride + i] = each[i * bytes + (size_t)s] = (uint8_t)(value ^ ((i >> (assigned % 5)) & 1));
      ++assigned;
      continue;
    }
    if (strcmp(arg, ":") != 0) {
      fprintf(stderr, "usage: %s [signal=0|1]... [: signal=0|1 ...]... [--batch N]\n", argv[0]);
      return 2;
    }
    m->digital_eval(state);
    printf("step %d:", step++);
    for (uint32_t s = 0; s < signals; ++s) printf(" %s=%u", m->signal_names[s], state[s]);
    putchar('\n');
    if (n == 0) continue;
    m->digital_eval_batch(n, stride, columns);
    for (size_t i = 0; i < n; ++i) {
      m->digital_eval(each + i * bytes);
      for (uint32_t k = 0; k < bytes; ++k) mismatches += columns[k * stride + i] != each[i * bytes + k];
    }
  }
  if (n != 0) printf("batch of %zu instances, %u per vector: %d byte(s) differ from the single-instance kernel\n", n, W, mismatches);
  return mismatches ? 1 : 0;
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
/* --bench in the node form: eval_nodes against eval_nodes_batch, as bench_branch does for the branch form. */
static int bench_nodes(const vams_model* m, const double* V, const double* P, const double* cache, double temperature, double abstime, long bench, long instances,
                       long threads) {
  uint32_t nets = m->num_nodes, entries = m->num_jac_entries, W = m->vector_width, S = m->num_state;
  vams_env* env = make_env(m);
  size_t n = instances > 0 ? (size_t)instances : 256, stride = vams_batch_stride(n, W); /* 256: small enough that every array stays in the L1/L2 cache */
  vams_env* envs = make_envs(m, n);
  double* prev = xcalloc(S, sizeof(double));
  double* next = xcalloc(S, sizeof(double));
  double* bPrev = xcalloc(S * stride, sizeof(double));
  double* bNext = xcalloc(S * stride, sizeof(double));
  double* bV = xcalloc(nets * stride, sizeof(double));
  double* bP = xcalloc(m->num_params * stride, sizeof(double));
  double* bCache = xcalloc(m->num_cache * stride, sizeof(double));
  double* bRES = xcalloc(nets * stride, sizeof(double));
  double* bCHG = xcalloc(nets * stride, sizeof(double));
  double* bJR = xcalloc(entries * stride, sizeof(double));
  double* bJQ = xcalloc(entries * stride, sizeof(double));
  double* vi = xcalloc(nets, sizeof(double));
  double* RES = xcalloc(nets, sizeof(double));
  double* CHG = xcalloc(nets, sizeof(double));
  double* JR = xcalloc(entries, sizeof(double));
  double* JQ = xcalloc(entries, sizeof(double));
  for (size_t i = 0; i < n; ++i) {
    for (uint32_t k = 0; k < nets; ++k) bV[k * stride + i] = V[k] + 1e-3 * (double)i;
    for (uint32_t k = 0; k < m->num_params; ++k) bP[k * stride + i] = P[k];
    for (uint32_t k = 0; k < m->num_cache; ++k) bCache[k * stride + i] = cache[k];
  }
  long rounds = bench / (long)n + 1;
  double t0 = now_seconds(), sink = 0.0;
  for (long r = 0; r < rounds; ++r)
    for (size_t i = 0; i < n; ++i) {
      for (uint32_t k = 0; k < nets; ++k) vi[k] = bV[k * stride + i];
      m->eval_nodes(vi, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, env);
      sink += nets ? RES[0] : 0.0;
    }
  double scalar = now_seconds() - t0;
  t0 = now_seconds();
  for (long r = 0; r < rounds; ++r) {
    m->eval_nodes_batch(n, stride, bV, bP, bCache, temperature, abstime, bRES, bCHG, bJR, bJQ, bPrev, bNext, envs);
    sink += nets ? bRES[0] : 0.0;
  }
  double vector = now_seconds() - t0;
  double evals = (double)rounds * (double)n;
  printf("module %s: %.0f evaluations\n  scalar kernel  %8.2f ns per instance\n  batch kernel   %8.2f ns per instance  (%u instances per vector, %.2fx)\n",
         m->name, evals, 1e9 * scalar / evals, 1e9 * vector / evals, W, scalar / vector);
  if (threads != 1 && m->abi_version >= 11u && m->contract && m->contract->batch_parallel) {
    t0 = now_seconds();
    for (long r = 0; r < rounds; ++r) {
      m->contract->batch_parallel(m, (uint32_t)threads, n, stride, bV, bP, bCache, temperature, abstime, bRES, bCHG, bJR, bJQ, bPrev, bNext, envs);
      sink += nets ? bRES[0] : 0.0;
    }
    double parallel = now_seconds() - t0;
    printf("  batch, threads %8.2f ns per instance  (%ld threads, %.2fx the batch kernel)\n", 1e9 * parallel / evals, threads, vector / parallel);
  }
  return sink != sink ? 3 : 0; /* NaN check keeps the loops from being optimised away */
}

static int run_nodes(const vams_model* m, const double* V, const double* P, const double* cache, double temperature, double abstime, int raw, long batch) {
  static const char* const when[] = {"const", "param", "temp", "bias"};
  uint32_t nets = m->num_nodes, entries = m->num_jac_entries, S = m->num_state;
  vams_env* env = make_env(m);
  double* prev = xcalloc(S, sizeof(double)); /* a fresh instance: the state of a reset */
  for (uint32_t k = 0; k < S && m->state_init; ++k) prev[k] = m->state_init[k];
  double* next = xcalloc(S, sizeof(double));
  double* RES = xcalloc(nets, sizeof(double));
  double* CHG = xcalloc(nets, sizeof(double));
  double* JR = xcalloc(entries, sizeof(double));
  double* JQ = xcalloc(entries, sizeof(double));
  double* RES2 = xcalloc(nets, sizeof(double));
  double* JR2 = xcalloc(entries, sizeof(double));
  for (uint32_t k = 0; k < entries; ++k) JR[k] = JQ[k] = JR2[k] = 777.0; /* an element whose flag is clear must not be written */
  uint32_t status = m->eval_nodes(V, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, env);
  uint32_t status2 = m->eval_nodes_resist(V, P, cache, temperature, abstime, RES2, JR2, prev, next, env);
  int bad = status != status2;
  double rnorm = 0.0, jnorm = 0.0;
  for (uint32_t i = 0; i < nets; ++i) rnorm = fabs(RES[i]) > rnorm ? fabs(RES[i]) : rnorm;
  for (uint32_t k = 0; k < entries; ++k)
    if ((m->jac_entries[k].flags & VAMS_JAC_RESIST) && fabs(JR[k]) > jnorm) jnorm = fabs(JR[k]);
  for (uint32_t i = 0; i < nets; ++i) bad += !same_value(RES[i], RES2[i], rnorm, 1e-9);
  for (uint32_t k = 0; k < entries; ++k) {
    uint32_t flags = m->jac_entries[k].flags;
    if (flags & VAMS_JAC_RESIST) bad += !same_value(JR[k], JR2[k], jnorm, 1e-9);
    else bad += JR[k] != 777.0 || JR2[k] != 777.0;
    if (!(flags & VAMS_JAC_REACT)) bad += JQ[k] != 777.0;
  }
  /* --batch: n instances as a struct of arrays through the SIMD kernel, each against the
   * scalar kernel; then instance 0 (the unshifted point) is what gets printed. */
  if (batch > 0) {
    size_t n = (size_t)batch, W = m->vector_width, stride = (n + W - 1) / W * W;
    double* bV = xcalloc(nets * stride, sizeof(double));
    double* bP = xcalloc(m->num_params * stride, sizeof(double));
    double* bCache = xcalloc(m->num_cache * stride, sizeof(double));
    double* bRES = xcalloc(nets * stride, sizeof(double));
    double* bCHG = xcalloc(nets * stride, sizeof(double));
    double* bJR = xcalloc(entries * stride, sizeof(double));
    double* bJQ = xcalloc(entries * stride, sizeof(double));
    double* bPrev = xcalloc(S * stride, sizeof(double));
    double* bNext = xcalloc(S * stride, sizeof(double));
    for (uint32_t k = 0; k < S && m->state_init; ++k)
      for (size_t i = 0; i < stride; ++i) bPrev[k * stride + i] = m->state_init[k];
    double* vi = xcalloc(nets, sizeof(double));
    double* r1 = xcalloc(nets, sizeof(double));
    double* q1 = xcalloc(nets, sizeof(double));
    double* jr1 = xcalloc(entries, sizeof(double));
    double* jq1 = xcalloc(entries, sizeof(double));
    for (size_t i = 0; i < n; ++i) {
      for (uint32_t k = 0; k < nets; ++k) bV[k * stride + i] = V[k] + 1e-3 * (double)i;
      for (uint32_t k = 0; k < m->num_params; ++k) bP[k * stride + i] = P[k];
      for (uint32_t k = 0; k < m->num_cache; ++k) bCache[k * stride + i] = cache[k];
    }
    for (size_t i = 0; i < entries * stride; ++i) bJR[i] = bJQ[i] = 777.0;
    uint32_t batchStatus = m->eval_nodes_batch(n, stride, bV, bP, bCache, temperature, abstime, bRES, bCHG, bJR, bJQ, bPrev, bNext, make_envs(m, n)), scalarStatus = 0;
    int differ = 0;
    for (size_t i = 0; i < n; ++i) {
      for (uint32_t k = 0; k < nets; ++k) vi[k] = bV[k * stride + i];
      scalarStatus |= m->eval_nodes(vi, P, cache, temperature, abstime, r1, q1, jr1, jq1, prev, next, env);
      for (uint32_t k = 0; k < S; ++k) differ += bNext[k * stride + i] != next[k] && !(next[k] != next[k] && bNext[k * stride + i] != bNext[k * stride + i]);
      double rn = 0.0, qn = 0.0, jn = 0.0, cn = 0.0;
      for (uint32_t k = 0; k < nets; ++k) rn = fabs(r1[k]) > rn ? fabs(r1[k]) : rn, qn = fabs(q1[k]) > qn ? fabs(q1[k]) : qn;
      for (uint32_t k = 0; k < entries; ++k) {
        if ((m->jac_entries[k].flags & VAMS_JAC_RESIST) && fabs(jr1[k]) > jn) jn = fabs(jr1[k]);
        if ((m->jac_entries[k].flags & VAMS_JAC_REACT) && fabs(jq1[k]) > cn) cn = fabs(jq1[k]);
      }
      for (uint32_t k = 0; k < nets; ++k) differ += !same_value(bRES[k * stride + i], r1[k], rn, 1e-9) + !same_value(bCHG[k * stride + i], q1[k], qn, 1e-9);
      for (uint32_t k = 0; k < entries; ++k) {
        uint32_t flags = m->jac_entries[k].flags;
        differ += (flags & VAMS_JAC_RESIST) ? !same_value(bJR[k * stride + i], jr1[k], jn, 1e-9) : bJR[k * stride + i] != 777.0;
        differ += (flags & VAMS_JAC_REACT) ? !same_value(bJQ[k * stride + i], jq1[k], cn, 1e-9) : bJQ[k * stride + i] != 777.0;
      }
    }
    differ += batchStatus != scalarStatus;
    if (differ) {
      fprintf(stderr, "node form: eval_nodes_batch disagrees with eval_nodes in %d value(s) over %zu instances\n", differ, n);
      return 1;
    }
    for (uint32_t k = 0; k < nets; ++k) RES[k] = bRES[k * stride], CHG[k] = bCHG[k * stride];
    for (uint32_t k = 0; k < entries; ++k) JR[k] = bJR[k * stride], JQ[k] = bJQ[k * stride];
  }
  if (raw) {
    if (status) printf("status %u\n", status);
    for (uint32_t i = 0; i < nets; ++i) printf("R %u %.17g\n", i, RES[i]);
    for (uint32_t i = 0; i < nets; ++i) printf("Q %u %.17g\n", i, CHG[i]);
    for (uint32_t k = 0; k < entries; ++k) {
      const vams_jacobian_entry* e = &m->jac_entries[k];
      if (e->flags & VAMS_JAC_RESIST) printf("JR %u %u %.17g\n", e->row, e->col, JR[k]);
      if (e->flags & VAMS_JAC_REACT) printf("JQ %u %u %.17g\n", e->row, e->col, JQ[k]);
    }
  } else {
    printf("module %s, node form: %u nodes (%u terminals", m->name, nets, m->num_terminals);
    if (m->num_flows) printf(", %u branch flows", m->num_flows);
    if (m->num_implicit) printf(", %u implicit", m->num_implicit);
    printf("), %u Jacobian entries\n", entries);
    if (status) printf("  status %u%s%s\n", status, status & VAMS_STATUS_INDEX ? ": an array index was outside its variable" : "",
                       status & VAMS_STATUS_UNSETTLED ? ": a probed branch flow did not settle" : "");
    for (uint32_t i = 0; i < nets; ++i) {
      printf("  node %s: I = ", m->node_names[i]);
      print_real(RES[i]);
      fputs(", Q = ", stdout);
      print_real(CHG[i]);
      putchar('\n');
    }
    for (uint32_t k = 0; k < entries; ++k) {
      const vams_jacobian_entry* e = &m->jac_entries[k];
      printf("  d(%s)/dV(%s):", m->node_names[e->row], m->node_names[e->col]);
      if (e->flags & VAMS_JAC_RESIST) {
        fputs(" dI = ", stdout);
        print_real(JR[k]);
        printf(" [%s]", when[VAMS_JAC_RESIST_TIME(e->flags)]);
      }
      if (e->flags & VAMS_JAC_REACT) {
        fputs(" dQ = ", stdout);
        print_real(JQ[k]);
        printf(" [%s]", when[VAMS_JAC_REACT_TIME(e->flags)]);
      }
      putchar('\n');
    }
  }
  if (bad) {
    fprintf(stderr, "node form: eval_nodes_resist disagrees with eval_nodes, or an element outside the pattern was written (%d value(s))\n", bad);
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
   * only --param NAME=VALUE goes with it. */
  if (&vams_top_testbench != NULL && vams_top_testbench.run) {
    int testbench = 1;
    for (int a = 1; a < argc; ++a) {
      if (strcmp(argv[a], "--param") == 0 && a + 1 < argc) ++a;
      else if (strncmp(argv[a], "--param=", 8) != 0 && strncmp(argv[a], "--device=", 9) != 0) testbench = 0;
    }
    if (testbench) return vams_top_testbench.run(&vams_top_testbench, m, argc, argv);
  }
  int digital = m->num_contribs == 0;
  for (int a = 1; a < argc; ++a) {
    digital = digital || strcmp(argv[a], "--digital") == 0;
    if (strcmp(argv[a], "--list") == 0) {
      for (uint32_t i = 0; i < vams_model_count; ++i)
        printf("%s: %u nets, %u parameters, %u contributions, %u cached values; %u digital signals, %u state bytes%s\n",
               vams_models[i]->name, vams_models[i]->num_nets, vams_models[i]->num_params, vams_models[i]->num_contribs,
               vams_models[i]->num_cache, vams_models[i]->num_signals, vams_models[i]->digital_state_bytes, vams_models[i] == m ? " (top)" : "");
      return 0;
    }
  }
  if (digital && m->num_signals != 0 && m->digital_eval) return run_digital(m, argc, argv);
  uint32_t nets = m->num_nets, params = m->num_params, states = m->num_states, contribs = m->num_contribs, W = m->vector_width;
  uint32_t nodes = m->num_nodes > nets ? m->num_nodes : nets; /* the node form's unknowns: nets, branch flows, implicit */
  double* V = xcalloc(nodes, sizeof(double));
  double* P = xcalloc(params, sizeof(double));
  for (uint32_t i = 0; i < params; ++i) P[i] = m->param_defaults[i];
  double temperature = 300.15, abstime = 0.0, ddt = 0.0;
  long batch = 0, bench = 0, instances = 0, threads = 1;
  int raw = 0, node_form = 0, branch_form = 0;
  for (int a = 1; a < argc; ++a) {
    const char* arg = argv[a];
    const char* eq = strchr(arg, '=');
    if (strcmp(arg, "--raw") == 0) raw = 1;
    else if (strcmp(arg, "--nodes") == 0) node_form = 1;
    else if (strcmp(arg, "--branch") == 0) branch_form = 1;
    else if (strcmp(arg, "--digital") == 0) {
    } else if (strcmp(arg, "--ddt") == 0 && a + 1 < argc) ddt = strtod(argv[++a], NULL);
    else if (strcmp(arg, "--batch") == 0 && a + 1 < argc) batch = strtol(argv[++a], NULL, 10);
    else if (strcmp(arg, "--bench") == 0 && a + 1 < argc) bench = strtol(argv[++a], NULL, 10);
    else if (strcmp(arg, "--instances") == 0 && a + 1 < argc) instances = strtol(argv[++a], NULL, 10);
    else if (strcmp(arg, "--threads") == 0 && a + 1 < argc) threads = strtol(argv[++a], NULL, 10);
    else if (eq) {
      size_t len = (size_t)(eq - arg);
      double value = strtod(eq + 1, NULL);
      int found = 0;
      for (uint32_t i = 0; i < nodes; ++i) {
        const char* name = i < nets ? m->net_names[i] : m->node_names[i];
        if (strlen(name) == len && strncmp(name, arg, len) == 0) V[i] = value, found = 1;
      }
      for (uint32_t i = 0; i < params; ++i)
        if (strlen(m->param_names[i]) == len && strncmp(m->param_names[i], arg, len) == 0) {
          P[i] = value, found = 1;
          if (m->param_info && (m->param_info[i].flags & VAMS_PARAM_LONG)) { /* a 64-bit integer: its bits (VAMS_PARAM_LONG) */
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
      fprintf(stderr, "usage: %s [name=value]... [--batch N] [--bench N [--instances K] [--threads T]] [--raw] [--nodes] [--branch [--ddt X]] [--list]\n", argv[0]);
      return 2;
    }
  }

  /* One instance: setup once, then eval. The node form unless the branch form was asked
   * for, or is all the model has. */
  double* cache = xcalloc(m->num_cache, sizeof(double));
  if (m->setup) m->setup(P, temperature, cache);
  if (node_form && !m->eval_nodes) {
    fprintf(stderr, "module %s has no node form: %s\n", m->name, m->node_form_missing ? m->node_form_missing : "(no reason recorded)");
    return 4;
  }
  if (branch_form && !m->eval) {
    fprintf(stderr, "module %s has no branch-form kernels (build with --branch-form)\n", m->name);
    return 4;
  }
  if (!branch_form && m->eval_nodes) {
    if (bench > 0) return bench_nodes(m, V, P, cache, temperature, abstime, bench, instances, threads);
    return run_nodes(m, V, P, cache, temperature, abstime, raw, batch);
  }
  if (!m->eval) {
    fprintf(stderr, "module %s has no analog kernels\n", m->name);
    return 4;
  }
  size_t jac = (size_t)contribs * nets;
  double* DDT = xcalloc(states, sizeof(double));
  double* Q = xcalloc(states, sizeof(double));
  double* C = xcalloc(contribs, sizeof(double));
  double* JR = xcalloc(jac, sizeof(double));
  double* JQ = xcalloc(jac, sizeof(double));
  for (uint32_t i = 0; i < states; ++i) DDT[i] = ddt;
  m->eval(V, P, cache, DDT, temperature, abstime, Q, C, JR, JQ);
  if (batch <= 0 && bench <= 0) {
    print_result(m, C, JR, JQ, 1, raw);
    return 0;
  }

  /* Many instances as a struct of arrays: element k of instance i is X[k * stride + i]. */
  size_t n = (size_t)(batch > 0 ? batch : 256); /* --bench: small enough that every array stays in the L1/L2 cache */
  size_t stride = (n + W - 1) / W * W; /* whole SIMD groups; the padding lanes stay zero */
  double* bV = xcalloc(nets * stride, sizeof(double));
  double* bP = xcalloc(params * stride, sizeof(double));
  double* bCache = xcalloc(m->num_cache * stride, sizeof(double));
  double* bDDT = xcalloc(states * stride, sizeof(double));
  double* bQ = xcalloc(states * stride, sizeof(double));
  double* bC = xcalloc(contribs * stride, sizeof(double));
  double* bJR = xcalloc(jac * stride, sizeof(double));
  double* bJQ = xcalloc(jac * stride, sizeof(double));
  double* vi = xcalloc(nets, sizeof(double));
  for (size_t i = 0; i < n; ++i) {
    for (uint32_t k = 0; k < nets; ++k) bV[k * stride + i] = V[k] + 1e-3 * (double)i;
    for (uint32_t k = 0; k < params; ++k) bP[k * stride + i] = P[k];
    for (uint32_t k = 0; k < states; ++k) bDDT[k * stride + i] = ddt;
    for (uint32_t k = 0; k < m->num_cache; ++k) bCache[k * stride + i] = cache[k]; /* same parameters: same cache */
  }
  m->eval_batch(n, stride, bV, bP, bCache, bDDT, temperature, abstime, bQ, bC, bJR, bJQ);

  if (bench > 0) {
    long rounds = bench / (long)n + 1;
    double t0 = now_seconds(), sink = 0.0;
    for (long r = 0; r < rounds; ++r)
      for (size_t i = 0; i < n; ++i) {
        for (uint32_t k = 0; k < nets; ++k) vi[k] = bV[k * stride + i];
        m->eval(vi, P, cache, DDT, temperature, abstime, Q, C, JR, JQ);
        sink += contribs ? C[0] : 0.0;
      }
    double scalar = now_seconds() - t0;
    t0 = now_seconds();
    for (long r = 0; r < rounds; ++r) {
      m->eval_batch(n, stride, bV, bP, bCache, bDDT, temperature, abstime, bQ, bC, bJR, bJQ);
      sink += contribs ? bC[0] : 0.0;
    }
    double vector = now_seconds() - t0;
    double evals = (double)rounds * (double)n;
    printf("module %s: %.0f evaluations\n  scalar kernel  %8.2f ns per instance\n  batch kernel   %8.2f ns per instance  (%u instances per vector, %.2fx)\n",
           m->name, evals, 1e9 * scalar / evals, 1e9 * vector / evals, W, scalar / vector);
    return sink != sink ? 3 : 0; /* NaN check keeps the loops from being optimised away */
  }

  /* --batch: every instance of the batch kernel against the scalar kernel. */
  double worst = 0.0;
  for (size_t i = 0; i < n; ++i) {
    for (uint32_t k = 0; k < nets; ++k) vi[k] = bV[k * stride + i];
    m->eval(vi, P, cache, DDT, temperature, abstime, Q, C, JR, JQ);
    for (size_t k = 0; k < contribs + 2 * jac; ++k) {
      double want = k < contribs ? C[k] : k < contribs + jac ? JR[k - contribs] : JQ[k - contribs - jac];
      double got = k < contribs ? bC[k * stride + i] : k < contribs + jac ? bJR[(k - contribs) * stride + i] : bJQ[(k - contribs - jac) * stride + i];
      double scale = fabs(want) > fabs(got) ? fabs(want) : fabs(got);
      double diff = scale > 0.0 ? fabs(want - got) / scale : 0.0;
      if (want != want || got != got) diff = want != want && got != got ? 0.0 : 1.0;           /* NaN agrees with NaN only */
      else if (want - want != 0.0 || got - got != 0.0) diff = want == got ? 0.0 : 1.0;          /* an infinity with itself only */
      if (diff > worst) worst = diff;
    }
  }
  print_result(m, bC, bJR, bJQ, stride, raw);
  if (!raw) printf("batch of %zu instances, %u per vector: largest relative difference from the scalar kernel %.3g\n", n, W, worst);
  if (worst > 1e-9) {
    fprintf(stderr, "batch kernel disagrees with the scalar kernel (relative difference %.3g)\n", worst);
    return 1;
  }
  return 0;
}
