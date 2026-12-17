/* libvamsrt: the runtime linked into executables produced by `vamsc --emit=exe`.
 * It provides main(), which evaluates the top model (vams_top) at an operating point:
 *
 *   ./model [name=value]... [--ddt X] [--batch N] [--bench N] [--raw] [--list]
 *
 *   name=value   a net potential or a parameter; $temperature and $abstime also work
 *   --ddt X      value of every ddt() state derivative (default 0: DC)
 *   --batch N    evaluate N instances with the SIMD batch kernel (instance i gets every
 *                potential shifted by i * 1e-3), check each against the scalar kernel,
 *                and print instance 0
 *   --bench N    time N evaluations with the scalar and the batch kernel
 *   --raw        print C, JR and JQ as plain numbers, one per line (for tests)
 *   --list       list the models linked into this program
 *
 * The default output has the same format as `vamsc --eval`.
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

static double now_seconds(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + 1e-9 * (double)ts.tv_nsec;
}

static void* xcalloc(size_t n, size_t size) {
  void* p = calloc(n ? n : 1, size);
  if (!p) {
    fprintf(stderr, "out of memory\n");
    exit(2);
  }
  return p;
}

static const char* net_name(const vams_model* m, int32_t net) { return net < 0 ? "gnd" : m->net_names[net]; }

/* Shortest decimal text that reads back as the same double (what vamsc prints). */
static void print_real(double v) {
  char buf[40];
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

int main(int argc, char** argv) {
  const vams_model* m = vams_top;
  if (m->abi_version != VAMS_ABI_VERSION) {
    fprintf(stderr, "model ABI %u, runtime ABI %u\n", m->abi_version, VAMS_ABI_VERSION);
    return 2;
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
  double* V = xcalloc(nets, sizeof(double));
  double* P = xcalloc(params, sizeof(double));
  for (uint32_t i = 0; i < params; ++i) P[i] = m->param_defaults[i];
  double temperature = 300.15, abstime = 0.0, ddt = 0.0;
  long batch = 0, bench = 0;
  int raw = 0;
  for (int a = 1; a < argc; ++a) {
    const char* arg = argv[a];
    const char* eq = strchr(arg, '=');
    if (strcmp(arg, "--raw") == 0) raw = 1;
    else if (strcmp(arg, "--digital") == 0) {
    } else if (strcmp(arg, "--ddt") == 0 && a + 1 < argc) ddt = strtod(argv[++a], NULL);
    else if (strcmp(arg, "--batch") == 0 && a + 1 < argc) batch = strtol(argv[++a], NULL, 10);
    else if (strcmp(arg, "--bench") == 0 && a + 1 < argc) bench = strtol(argv[++a], NULL, 10);
    else if (eq) {
      size_t len = (size_t)(eq - arg);
      double value = strtod(eq + 1, NULL);
      int found = 0;
      for (uint32_t i = 0; i < nets; ++i)
        if (strlen(m->net_names[i]) == len && strncmp(m->net_names[i], arg, len) == 0) V[i] = value, found = 1;
      for (uint32_t i = 0; i < params; ++i)
        if (strlen(m->param_names[i]) == len && strncmp(m->param_names[i], arg, len) == 0) P[i] = value, found = 1;
      if (len == 12 && strncmp(arg, "$temperature", len) == 0) temperature = value, found = 1;
      if (len == 8 && strncmp(arg, "$abstime", len) == 0) abstime = value, found = 1;
      if (!found) {
        fprintf(stderr, "%s: `%.*s` is not a net or parameter of module `%s`\n", argv[0], (int)len, arg, m->name);
        return 2;
      }
    } else {
      fprintf(stderr, "usage: %s [name=value]... [--ddt X] [--batch N] [--bench N] [--raw] [--list]\n", argv[0]);
      return 2;
    }
  }

  /* One instance: setup once, then eval. */
  size_t jac = (size_t)contribs * nets;
  double* cache = xcalloc(m->num_cache, sizeof(double));
  double* DDT = xcalloc(states, sizeof(double));
  double* Q = xcalloc(states, sizeof(double));
  double* C = xcalloc(contribs, sizeof(double));
  double* JR = xcalloc(jac, sizeof(double));
  double* JQ = xcalloc(jac, sizeof(double));
  for (uint32_t i = 0; i < states; ++i) DDT[i] = ddt;
  m->setup(P, temperature, cache);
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
      if (diff > worst || diff != diff) worst = diff != diff ? 1.0 : diff;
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
