/* vera-contract-host: a C host of the device contract (runtime/vams_model.h, ABI 6).
 *
 * It loads a library built by `vera --emit=shared` with dlopen, finds a model in
 * `vams_models`, and drives it through vams_model.contract as a simulator would. It uses
 * vams_model.h only: nothing of the compiler, nothing of the run-time libraries.
 *
 *   vera-contract-host LIB [--model NAME] [SETTING...] [ACTION...]
 *
 * Settings (before the first action):
 *   NAME=VALUE        a card parameter (a string parameter takes the text)
 *   inst.NAME=VALUE   an instance override; inst.$mfactor=VALUE
 *   host.FIELD=VALUE  temperature, tnom, gmin, ports (the port mask), connected (ports connected)
 *   x.NODE=VALUE      the value of an unknown (node names as the descriptor gives them)
 *   ramp.NODE=SLOPE   tran: the unknown is x + SLOPE * t
 * Actions, in order:
 *   describe          every table of the descriptor
 *   eval              one evaluation at x: residuals, charges, Jacobian, limiting rhs
 *   checks            the contract's own rules, checked against itself (exit 1 on a failure):
 *                     version string, Jacobian against central differences, $mfactor scales
 *                     every row, the resistive evaluation, constant entries,
 *                     revert and commit of state
 *   newton N          N limited Newton iterates of the device alone at x (VAMS_EVAL_INIT_LIM
 *                     first, then VAMS_EVAL_LIMIT; advance_iteration between)
 *   tran DT N         N accepted transient points at x, DT apart (update_state, commit): the
 *                     state, op-vars, breakpoints, bound step, display text, status
 *   noise F           power spectral densities at F Hz (after an eval)
 *   ac                AC stimuli
 *   acdyn W           the frequency-dependent terms (absdelay) at angular frequency W
 *   collapse          which node each node merges into
 *   static            an `analog initial` static point, committed
 * A model with an event-driven digital part (vams_digital: `vera --emit=shared design.v`)
 * takes these actions instead; of a model with both parts (Verilog-AMS), after the word `digital`:
 *   ports             the top module's ports
 *   set NAME BITS     the port takes BITS (MSB first, 0 1 x z) now; set NAME BITS@T: at time T
 *   run T             every time slot at times <= T
 *   next              the earliest pending time
 *   get NAME          the port's value
 *   transcript        what the design printed so far; diagnostics: its run-time diagnostics
 * Prints with %.9g. Exit status: 0, 1 a check failed, 2 usage, 3 the card or the instance
 * was refused (the report is printed).
 */
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../runtime/vams_model.h"

static const vams_model* M;
static const vams_contract* C;
static int failures;
static double mfactor = 1.0; /* the instance's, as set */
static double* ramp;         /* tran: x[i] + ramp[i] * t */

static void fail(const char* what) {
  printf("FAIL %s\n", what);
  ++failures;
}
static const char* node_name(uint32_t n) {
  return n == VAMS_GROUND ? "gnd" : n < M->num_nodes ? M->node_names[n] : "?";
}
static int find_node(const char* name) {
  for (uint32_t i = 0; i < M->num_nodes; ++i)
    if (strcmp(M->node_names[i], name) == 0) return (int)i;
  return -1;
}
static int find_param(const char* name) {
  for (uint32_t i = 0; i < M->num_params; ++i)
    if (strcmp(M->param_names[i], name) == 0) return (int)i;
  return -1;
}
static void* zalloc(size_t n) {
  void* p = NULL;
  if (posix_memalign(&p, 16, n ? n : 16) != 0) exit(2);
  memset(p, 0, n ? n : 16);
  return p;
}
static const char* time_name(uint32_t t) {
  static const char* const names[] = {"const", "param", "temp", "bias"};
  return names[t & 3u];
}

static void describe(void) {
  printf("model %s  abi %u  version %s  compatible %d\n", M->name, M->abi_version, M->version,
         vams_contract_compatible(M));
  printf("flags%s%s%s%s%s%s\n", (M->flags & VAMS_FLAG_NEEDS_ENV) ? " needs-env" : "",
         (M->flags & VAMS_FLAG_SIMPARAM) ? " simparam" : "", (M->flags & VAMS_FLAG_TEMPERATURE) ? " temperature" : "",
         (M->flags & VAMS_FLAG_BATCH_OK) ? " batch-ok" : "", (M->flags & VAMS_FLAG_MFACTOR) ? " mfactor" : "",
         (M->node_form_flags & VAMS_NODES_ONE_BY_ONE) ? " one-by-one" : "");
  printf("unknowns %u (ports %u)\n", M->num_nodes, M->num_terminals);
  for (uint32_t i = 0; i < M->num_nodes; ++i) {
    uint8_t f = M->node_flags[i];
    const char* kind = (f & VAMS_NODE_FLOW) ? "flow" : (f & VAMS_NODE_IMPLICIT) ? "implicit" : "potential";
    printf("  %u %s %s%s abstol %.9g", i, M->node_names[i], kind, (f & VAMS_NODE_TERMINAL) ? " port" : "",
           M->node_abstol[i]);
    if (!isnan(M->node_nodeset[i])) printf(" nodeset %.9g", M->node_nodeset[i]);
    printf("\n");
  }
  printf("params %u\n", M->num_params);
  for (uint32_t i = 0; i < M->num_params; ++i) {
    uint32_t f = M->param_info[i].flags;
    printf("  %u %s %s", i, M->param_names[i],
           (f & VAMS_PARAM_STRING)    ? "string"
           : (f & VAMS_PARAM_INTEGER) ? "integer"
                                      : "real");
    if (f & VAMS_PARAM_STRING)
      printf(" default \"%s\"", M->param_text_defaults && M->param_text_defaults[i] ? M->param_text_defaults[i] : "");
    else
      printf(" default %.9g", M->param_defaults[i]);
    if (f & VAMS_PARAM_RANGE)
      printf(" range %c%.9g:%.9g%c", (f & VAMS_PARAM_LO_INCLUSIVE) ? '[' : '(', M->param_info[i].lo,
             M->param_info[i].hi, (f & VAMS_PARAM_HI_INCLUSIVE) ? ']' : ')');
    if (f & VAMS_PARAM_SHAPE) printf(" shape");
    printf("\n");
  }
  printf("entries %u\n", M->num_jac_entries);
  for (uint32_t k = 0; k < M->num_jac_entries; ++k) {
    const vams_jacobian_entry* e = &M->jac_entries[k];
    printf("  (%s, %s)", node_name(e->row), node_name(e->col));
    if (e->flags & VAMS_JAC_RESIST) printf(" G:%s", time_name(VAMS_JAC_RESIST_TIME(e->flags)));
    if (e->flags & VAMS_JAC_REACT) printf(" C:%s", time_name(VAMS_JAC_REACT_TIME(e->flags)));
    printf("\n");
  }
  printf("charge sites %u\n", M->num_charge_sites);
  for (uint32_t k = 0; k < M->num_charge_sites; ++k)
    printf("  %s sign %d%s\n", node_name(M->charge_sites[k].row), M->charge_sites[k].sign,
           (M->charge_sites[k].flags & VAMS_SITE_LTE) ? " lte" : "");
  printf("limits %u\n", M->num_limits);
  for (uint32_t k = 0; k < M->num_limits; ++k)
    printf("  %u \"%s\" kind %u args %u\n", k, M->limits[k].function, M->limits[k].kind, M->limits[k].nargs);
  printf("collapsible %u\n", M->num_collapsible);
  for (uint32_t k = 0; k < M->num_collapsible; ++k)
    printf("  %s into %s, %s into gnd\n", node_name(M->collapsible[k].node), node_name(M->collapsible[k].into),
           node_name(M->collapsible[k].flow));
  printf("noise %u\n", M->num_noise);
  for (uint32_t k = 0; k < M->num_noise; ++k)
    printf("  \"%s\" (%s, %s) %s site %u\n", M->noise[k].name, node_name(M->noise[k].pos), node_name(M->noise[k].neg),
           M->noise[k].kind == VAMS_NOISE_FLICKER ? "flicker" : "white", M->noise[k].site);
  printf("ac %u\n", M->num_ac);
  for (uint32_t k = 0; k < M->num_ac; ++k)
    printf("  \"%s\" (%s, %s)\n", M->ac[k].analysis, node_name(M->ac[k].pos), node_name(M->ac[k].neg));
  printf("ac_dyn %u (%u sites)\n", M->num_ac_dyn, M->num_ac_dyn_sites);
  for (uint32_t k = 0; k < M->num_ac_dyn; ++k)
    printf("  (%s, %s) site %u\n", node_name(M->ac_dyn[k].row), node_name(M->ac_dyn[k].col), M->ac_dyn[k].site);
  printf("opvars %u\n", M->num_opvars);
  for (uint32_t k = 0; k < M->num_opvars; ++k)
    printf("  %s cell %u%s\n", M->opvars[k].name, M->opvars[k].cell,
           (M->opvars[k].flags & VAMS_PARAM_INTEGER) ? " integer" : "");
}

/* ---- the instance under test -------------------------------------------------------------- */
static void* card;
static void* inst;
static double* x;
static double *RES, *CHG, *JR, *JQ, *LR, *LQ;
static uint32_t N, E;

static vams_sim_state dc(uint32_t iteration) {
  vams_sim_state s;
  memset(&s, 0, sizeof s);
  s.kind = VAMS_SIM_DC;
  s.iteration = iteration;
  return s;
}
static uint32_t evaluate(const double* at, vams_sim_state sim, uint32_t flags) {
  memset(RES, 0, 8u * N), memset(CHG, 0, 8u * N), memset(JR, 0, 8u * E), memset(JQ, 0, 8u * E);
  return C->eval(inst, at, sim, flags, RES, CHG, JR, JQ);
}
static void print_status(uint32_t s) {
  printf("status");
  if (!s) printf(" 0");
  if (s & VAMS_STATUS_LIMITED) printf(" limited");
  if (s & VAMS_STATUS_FATAL) printf(" fatal");
  if (s & VAMS_STATUS_ERROR) printf(" error");
  if (s & VAMS_STATUS_FINISH) printf(" finish");
  if (s & VAMS_STATUS_STOP) printf(" stop");
  if (s & VAMS_STATUS_DISCONTINUITY) printf(" discontinuity");
  if (s & VAMS_STATUS_INDEX) printf(" index");
  if (s & VAMS_STATUS_UNSETTLED) printf(" unsettled");
  printf("\n");
}
static void print_eval(void) {
  for (uint32_t i = 0; i < N; ++i) printf("  RES %s %.9g  CHG %.9g\n", M->node_names[i], RES[i], CHG[i]);
  for (uint32_t k = 0; k < E; ++k) {
    const vams_jacobian_entry* e = &M->jac_entries[k];
    printf("  J (%s, %s)", node_name(e->row), node_name(e->col));
    if (e->flags & VAMS_JAC_RESIST) printf(" G %.9g", JR[k]);
    if (e->flags & VAMS_JAC_REACT) printf(" C %.9g", JQ[k]);
    printf("\n");
  }
  if (M->num_limits) {
    C->limit_rhs(inst, LR, LQ);
    for (uint32_t i = 0; i < N; ++i)
      if (LR[i] != 0.0 || LQ[i] != 0.0) printf("  lim_rhs %s %.9g  %.9g\n", M->node_names[i], LR[i], LQ[i]);
  }
}

/* ---- the self checks ---------------------------------------------------------------------- */
static int near(double a, double b, double rel, double abs_) {
  return fabs(a - b) <= abs_ + rel * fmax(fabs(a), fabs(b));
}

static void checks(void) {
  /* the version rule */
  {
    vams_model copy = *M;
    if (!vams_contract_compatible(M)) fail("version: the model is not compatible with this header");
    copy.version = "vera-contract-0.4.9";
    if (vams_contract_compatible(&copy)) fail("version: another string was accepted");
    printf("check version: ok\n");
  }
  vams_sim_state sim = dc(1);
  evaluate(x, sim, 0);
  double* r0 = calloc(N + 1, 8);
  double* q0 = calloc(N + 1, 8);
  double* j0 = calloc(E + 1, 8);
  double* jq0 = calloc(E + 1, 8);
  memcpy(r0, RES, 8u * N), memcpy(q0, CHG, 8u * N), memcpy(j0, JR, 8u * E), memcpy(jq0, JQ, 8u * E);
  /* every derivative against a central difference; nothing outside the pattern */
  {
    double* xp = calloc(N + 1, 8);
    double* rp = calloc(N + 1, 8);
    double* qp = calloc(N + 1, 8);
    int bad = 0;
    for (uint32_t col = 0; col < N; ++col) {
      double h = 1e-6 * fmax(1.0, fabs(x[col]));
      memcpy(xp, x, 8u * N);
      xp[col] = x[col] + h;
      evaluate(xp, sim, 0);
      memcpy(rp, RES, 8u * N), memcpy(qp, CHG, 8u * N);
      xp[col] = x[col] - h;
      evaluate(xp, sim, 0);
      for (uint32_t row = 0; row < N; ++row) {
        double g = (rp[row] - RES[row]) / (2 * h), c = (qp[row] - CHG[row]) / (2 * h), wg = 0.0, wc = 0.0;
        for (uint32_t k = 0; k < E; ++k)
          if (M->jac_entries[k].row == row && M->jac_entries[k].col == col) wg = j0[k], wc = jq0[k];
        double scale = fabs(r0[row]) / fmax(1e-3, fabs(x[col])) + fabs(wg);
        if (!near(g, wg, 1e-4, 1e-9 * scale + 1e-15)) {
          printf("  dRES[%s]/d%s: kernel %.9g, difference %.9g\n", M->node_names[row], M->node_names[col], wg, g);
          bad = 1;
        }
        double cscale = fabs(q0[row]) / fmax(1e-3, fabs(x[col])) + fabs(wc);
        if (!near(c, wc, 1e-4, 1e-9 * cscale + 1e-24)) {
          printf("  dCHG[%s]/d%s: kernel %.9g, difference %.9g\n", M->node_names[row], M->node_names[col], wc, c);
          bad = 1;
        }
      }
    }
    if (bad)
      fail("jacobian: differs from central differences");
    else
      printf("check jacobian: ok\n");
    free(xp), free(rp), free(qp);
  }
  /* the resistive evaluation computes RES and JR as the full one does, and leaves CHG alone */
  {
    memset(CHG, 0x7f, 8u * N);
    memset(RES, 0, 8u * N), memset(JR, 0, 8u * E);
    C->eval(inst, x, sim, VAMS_EVAL_RESIST_ONLY, RES, CHG, JR, JQ);
    int bad = 0;
    for (uint32_t i = 0; i < N; ++i) bad |= RES[i] != r0[i] && !(isnan(RES[i]) && isnan(r0[i]));
    for (uint32_t k = 0; k < E; ++k)
      bad |= (M->jac_entries[k].flags & VAMS_JAC_RESIST) && JR[k] != j0[k] && !(isnan(JR[k]) && isnan(j0[k]));
    unsigned char probe[8];
    memset(probe, 0x7f, 8);
    for (uint32_t i = 0; i < N; ++i) bad |= memcmp(&CHG[i], probe, 8) != 0;
    if (bad)
      fail("resist-only: differs from the full evaluation or wrote a charge");
    else
      printf("check resist-only: ok\n");
  }
  /* the entries that are not VAMS_TIME_BIAS: what const_jacobian gives, the full evaluation's */
  {
    double* g = calloc(E + 1, 8);
    double* c = calloc(E + 1, 8);
    C->const_jacobian(inst, g, c);
    int bad = 0;
    for (uint32_t k = 0; k < E; ++k) {
      uint32_t f = M->jac_entries[k].flags;
      if ((f & VAMS_JAC_RESIST) && VAMS_JAC_RESIST_TIME(f) != VAMS_TIME_BIAS && !near(g[k], j0[k], 1e-12, 0)) bad = 1;
      if ((f & VAMS_JAC_REACT) && VAMS_JAC_REACT_TIME(f) != VAMS_TIME_BIAS && !near(c[k], jq0[k], 1e-12, 0)) bad = 1;
    }
    if (bad)
      fail("const-jacobian: an entry that does not depend on the unknowns changed");
    else
      printf("check const-jacobian: ok\n");
    free(g), free(c);
  }
  /* $mfactor 3: every row times 3 (a model that reads $mfactor itself changes in other
   * ways too) */
  if (!(M->flags & VAMS_FLAG_MFACTOR)) {
    void* other = zalloc(M->instance_size);
    C->instance_create(M, other);
    C->instance_set(other, M->num_params, 3.0);
    char report[512];
    if (C->instance_init(other, card, M->num_terminals, report, sizeof report) != VAMS_CARD_OK) {
      fail("mfactor: instance_init");
    } else {
      memset(RES, 0, 8u * N), memset(CHG, 0, 8u * N), memset(JR, 0, 8u * E), memset(JQ, 0, 8u * E);
      C->eval(other, x, sim, 0, RES, CHG, JR, JQ);
      int bad = 0;
      for (uint32_t i = 0; i < N; ++i) {
        double f = 3.0 / mfactor;
        if (!near(RES[i], f * r0[i], 1e-12, 0) || !near(CHG[i], f * q0[i], 1e-12, 0)) {
          printf("  row %s: %.9g %.9g, expected %.9g %.9g\n", M->node_names[i], RES[i], CHG[i], f * r0[i], f * q0[i]);
          bad = 1;
        }
      }
      for (uint32_t k = 0; k < E; ++k) {
        double f = 3.0 / mfactor;
        if (!near(JR[k], f * j0[k], 1e-12, 0) || !near(JQ[k], f * jq0[k], 1e-12, 0)) {
          printf("  entry (%s, %s): %.9g %.9g, expected %.9g %.9g\n", node_name(M->jac_entries[k].row),
                 node_name(M->jac_entries[k].col), JR[k], JQ[k], f * j0[k], f * jq0[k]);
          bad = 1;
        }
      }
      if (bad)
        fail("mfactor: rows not scaled as the contract says");
      else
        printf("check mfactor: ok\n");
    }
    C->instance_free(other);
    free(other);
  }
  /* state: an update that is reverted leaves no trace; a committed one does */
  if (M->num_state || M->num_op_sites) {
    C->init_state(inst);
    vams_sim_state t1 = {1e-9, 1e-9, VAMS_SIM_TRAN, 0, 0, 0, 1};
    C->update_state(inst, x, t1);
    C->state_ctl(inst, VAMS_STATE_REVERT);
    double* a = calloc(N + 1, 8);
    evaluate(x, t1, 0);
    memcpy(a, RES, 8u * N);
    C->update_state(inst, x, t1);
    C->state_ctl(inst, VAMS_STATE_REVERT);
    evaluate(x, t1, 0);
    int bad = memcmp(a, RES, 8u * N) != 0;
    if (bad)
      fail("state: a reverted update changed the next evaluation");
    else
      printf("check revert: ok\n");
    C->init_state(inst);
    free(a);
  }
  C->status(inst, 1);
  free(r0), free(q0), free(j0), free(jq0);
}

static int setting(char* word, int* connected) {
  char* eq = strchr(word, '=');
  if (!eq) return 0;
  *eq = 0;
  const char* name = word;
  const char* value = eq + 1;
  double v = strtod(value, NULL);
  if (strncmp(name, "x.", 2) == 0 || strncmp(name, "ramp.", 5) == 0) {
    int r = name[0] == 'r';
    int n = find_node(name + (r ? 5 : 2));
    if (n < 0) return fprintf(stderr, "no unknown `%s`\n", name + (r ? 5 : 2)), -1;
    (r ? ramp : x)[n] = v;
  } else if (strncmp(name, "host.", 5) == 0) {
    const char* f = name + 5;
    if (strcmp(f, "connected") == 0)
      *connected = (int)v;
    else if (strcmp(f, "temperature") == 0)
      C->card_set_host(card, VAMS_HOST_TEMPERATURE, v);
    else if (strcmp(f, "tnom") == 0)
      C->card_set_host(card, VAMS_HOST_TNOM, v);
    else if (strcmp(f, "gmin") == 0)
      C->card_set_host(card, VAMS_HOST_GMIN, v);
    else if (strcmp(f, "ports") == 0)
      C->card_set_host(card, VAMS_HOST_PORTS, v);
    else
      return fprintf(stderr, "no host field `%s`\n", f), -1;
  } else if (strncmp(name, "inst.", 5) == 0) {
    int p = strcmp(name + 5, "$mfactor") == 0 ? (int)M->num_params : find_param(name + 5);
    if (p == (int)M->num_params) mfactor = v;
    if (p < 0 || C->instance_set(inst, (uint32_t)p, v) != 0)
      return fprintf(stderr, "no instance parameter `%s`\n", name + 5), -1;
  } else {
    int p = find_param(name);
    if (p < 0) return fprintf(stderr, "no parameter `%s`\n", name), -1;
    if (M->param_info[p].flags & VAMS_PARAM_STRING)
      C->card_set_text(card, (uint32_t)p, value);
    else
      C->card_set(card, (uint32_t)p, v);
  }
  return 1;
}

/* ---- the event-driven digital model (ABI 6) ---- */
static int digital_port(const vams_digital* d, const char* name) {
  for (uint32_t i = 0; i < d->num_ports; ++i)
    if (strcmp(d->port_names[i], name) == 0) return (int)i;
  fprintf(stderr, "no port `%s`\n", name);
  return -1;
}
/* `batch N CYCLES [bench]` (ABI 12): N copies in the two-state batch against the event-driven
 * model (the first 16 copies), the same stimulus per copy: a port named clk* toggles every
 * cycle (after the other inputs changed: two steps per cycle), rst* / reset* is 1 for the first four cycles and then rarely, the other inputs take
 * a hash of (copy, cycle, port). Outputs are compared where the event-driven model has no x
 * or z bit. `bench`: times both instead, in ns per copy and cycle. */
static uint64_t mix64(uint64_t z) {
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
  return z ^ (z >> 31);
}
static uint64_t stimulus(const vams_digital* d, uint32_t p, uint64_t copy, uint64_t cycle) {
  const char* nm = d->port_names[p];
  uint32_t w = d->port_width[p];
  uint64_t mask = w >= 64 ? ~0ull : (1ull << w) - 1;
  if (strncmp(nm, "clk", 3) == 0) return cycle & 1;
  if (strncmp(nm, "rst", 3) == 0 || strncmp(nm, "reset", 5) == 0)
    return cycle < 4 || mix64(copy * 7919 + cycle) % 97 == 0;
  return mix64(copy * 1000003u + cycle * 131u + p) & mask;
}
static double now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}
static int digital_batch(const vams_model* m, const vams_digital* d, long n, long cycles, int bench) {
  if (!d->batch_eval) return printf("batch: none (%s)\n", d->batch_refused ? d->batch_refused : "?"), 0;
  uint64_t W = d->batch_lanes, stride = ((uint64_t)n + W - 1) / W * W;
  uint64_t* state = calloc((size_t)d->batch_words * stride, 8);
  long refs = bench ? (n < 64 ? n : 64) : (n < 16 ? n : 16);
  void** inst = calloc((size_t)refs, sizeof(void*));
  uint64_t zero[64] = {0}, A[64], B[64];
  for (long i = 0; i < refs; ++i) { /* the inputs start at 0, as in the batch (not x) */
    inst[i] = d->create(d);
    for (uint32_t p = 0; p < d->num_ports; ++p)
      if (d->port_dir[p] == 1) d->set(inst[i], p, zero, zero, 0);
    d->run_until(inst[i], 0);
  }
  uint32_t status = d->batch_init((uint64_t)n, stride, state);
  long compared = 0, differ = 0;
  double tBatch = 0, tRef = 0;
  /* Per cycle two steps, as a testbench keeps data away from clock edges: the other inputs
   * change (time 2c + 1), then the clocks (2c + 2); outputs are compared after each. */
  for (long c = 0; c < cycles; ++c)
    for (int phase = 0; phase < 2; ++phase) {
      uint64_t t = 2 * (uint64_t)c + 1 + (uint64_t)phase;
      for (uint32_t p = 0; p < d->num_ports; ++p) {
        if (d->port_dir[p] != 1 || (strncmp(d->port_names[p], "clk", 3) == 0) != (phase == 1)) continue;
        for (long i = 0; i < n; ++i)
          state[(uint64_t)d->batch_port_word[p] * stride + (uint64_t)i] = stimulus(d, p, (uint64_t)i, (uint64_t)c);
      }
      double t0 = now_ns();
      status |= d->batch_eval((uint64_t)n, stride, state);
      double t1 = now_ns();
      for (long i = 0; i < refs; ++i) {
        for (uint32_t p = 0; p < d->num_ports; ++p)
          if (d->port_dir[p] == 1 && (strncmp(d->port_names[p], "clk", 3) == 0) == (phase == 1)) {
            uint64_t v = stimulus(d, p, (uint64_t)i, (uint64_t)c);
            d->set(inst[i], p, &v, zero, t);
          }
        d->run_until(inst[i], t);
      }
      double t2 = now_ns();
      tBatch += t1 - t0, tRef += t2 - t1;
      if (bench) continue;
      for (long i = 0; i < refs; ++i)
        for (uint32_t p = 0; p < d->num_ports; ++p) {
          if (d->port_dir[p] != 2 || d->port_width[p] > 64) continue;
          memset(A, 0, sizeof A), memset(B, 0, sizeof B);
          d->get(inst[i], p, A, B);
          if (B[0]) continue;
          ++compared;
          uint64_t got = state[(uint64_t)d->batch_port_word[p] * stride + (uint64_t)i];
          if (got != A[0]) {
            if (differ < 5)
              printf("batch: copy %ld cycle %ld `%s`: %llx, the event-driven model %llx\n", i, c, d->port_names[p],
                     (unsigned long long)got, (unsigned long long)A[0]);
            ++differ;
          }
        }
    }
  if (bench)
    printf(
        "batch of `%s`: %ld copies x %ld cycles: %.2f ns per copy-cycle (%llu per vector); event-driven: %.1f ns per "
        "copy-cycle (%ld copies)\n",
        m->name, n, cycles, tBatch / ((double)n * (double)cycles), (unsigned long long)W,
        tRef / ((double)refs * (double)cycles), refs);
  else
    printf(
        "batch of `%s`: %ld copies x %ld cycles, status %u: %ld output values compared with the event-driven model, "
        "%ld differ\n",
        m->name, n, cycles, status, compared, differ);
  for (long i = 0; i < refs; ++i) d->destroy(inst[i]);
  free(inst);
  free(state);
  return differ ? 1 : 0;
}
static int digital_main(const vams_model* m, int argc, char** argv, int a) {
  const vams_digital* d = m->digital;
  void* inst = d->create(d);
  if (!inst) return fprintf(stderr, "`%s`: cannot create an instance\n", m->name), 2;
  uint64_t A[64], B[64];
  for (; a < argc; ++a) {
    const char* act = argv[a];
    if (strcmp(act, "ports") == 0) {
      printf("model %s: %u ports, tick %.9g s\n", m->name, d->num_ports, d->tick);
      for (uint32_t i = 0; i < d->num_ports; ++i)
        printf("  %s [%u] %s\n", d->port_names[i], d->port_width[i],
               d->port_dir[i] == 1   ? "input"
               : d->port_dir[i] == 2 ? "output"
                                     : "inout");
    } else if (strcmp(act, "set") == 0 && a + 2 < argc) {
      int p = digital_port(d, argv[++a]);
      const char* bits = argv[++a];
      if (p < 0) return 2;
      uint64_t at = d->now(inst);
      const char* t = strchr(bits, '@');
      size_t n = t ? (size_t)(t - bits) : strlen(bits);
      if (t) at = strtoull(t + 1, NULL, 10);
      memset(A, 0, sizeof A), memset(B, 0, sizeof B);
      uint32_t w = d->port_width[p];
      for (size_t k = 0; k < n && k < w; ++k) { /* the last character is bit 0 */
        size_t bit = n - 1 - k;
        char c = bits[k];
        if (bit >= 64 * 64) continue;
        if (c == '1' || c == 'x' || c == 'X') A[bit / 64] |= 1ull << (bit % 64);
        if (c == 'z' || c == 'Z' || c == 'x' || c == 'X') B[bit / 64] |= 1ull << (bit % 64);
      }
      d->set(inst, (uint32_t)p, A, B, at);
    } else if (strcmp(act, "run") == 0 && a + 1 < argc) {
      d->run_until(inst, strtoull(argv[++a], NULL, 10));
      printf("run: now %llu%s\n", (unsigned long long)d->now(inst), d->finished(inst) ? " (finished)" : "");
    } else if (strcmp(act, "next") == 0) {
      uint64_t t = 0;
      if (d->next_time(inst, &t))
        printf("next: %llu\n", (unsigned long long)t);
      else
        printf("next: none\n");
    } else if (strcmp(act, "get") == 0 && a + 1 < argc) {
      int p = digital_port(d, argv[++a]);
      if (p < 0) return 2;
      memset(A, 0, sizeof A), memset(B, 0, sizeof B);
      d->get(inst, (uint32_t)p, A, B);
      printf("%s=", d->port_names[p]);
      for (uint32_t k = d->port_width[p]; k-- > 0;) {
        int va = (int)(A[k / 64] >> (k % 64) & 1), vb = (int)(B[k / 64] >> (k % 64) & 1);
        putchar(vb ? (va ? 'x' : 'z') : (va ? '1' : '0'));
      }
      putchar('\n');
    } else if (strcmp(act, "batch") == 0 && a + 2 < argc) {
      long n = atol(argv[a + 1]), cycles = atol(argv[a + 2]);
      a += 2;
      int bench = a + 1 < argc && strcmp(argv[a + 1], "bench") == 0;
      if (bench) ++a;
      if (digital_batch(m, d, n, cycles, bench)) return 1;
    } else if (strcmp(act, "transcript") == 0) {
      printf("transcript:\n%s", d->transcript(inst));
    } else if (strcmp(act, "diagnostics") == 0) {
      printf("diagnostics:\n%s", d->diagnostics(inst));
    } else {
      fprintf(stderr, "unknown action `%s`\n", act);
      return 2;
    }
  }
  d->destroy(inst);
  return 0;
}

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: vera-contract-host LIB [--model NAME] [SETTING...] [ACTION...]\n");
    return 2;
  }
  void* handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!handle) return fprintf(stderr, "cannot load %s: %s\n", argv[1], dlerror()), 2;
  const vams_model* const* models = (const vams_model* const*)dlsym(handle, "vams_models");
  const uint32_t* count = (const uint32_t*)dlsym(handle, "vams_model_count");
  if (!models || !count || *count == 0) return fprintf(stderr, "no vams_models in %s\n", argv[1]), 2;
  int a = 2;
  const char* want = NULL;
  if (a + 1 < argc && strcmp(argv[a], "--model") == 0) want = argv[a + 1], a += 2;
  for (uint32_t k = 0; k < *count && !M; ++k)
    if (!want || strcmp(models[k]->name, want) == 0) M = models[k];
  if (!M) return fprintf(stderr, "no model `%s`\n", want ? want : ""), 2;
  const int digital = a < argc && strcmp(argv[a], "digital") == 0;
  if (M->abi_version == VAMS_ABI_VERSION && vams_contract_compatible(M) && M->digital && (digital || !M->contract))
    return digital_main(M, argc, argv, a + digital);
  if (M->abi_version != VAMS_ABI_VERSION || !vams_contract_compatible(M) || !M->contract)
    return fprintf(stderr, "`%s`: contract %s, this host expects %s\n", M->name,
                   M->abi_version >= 5 ? M->version : "(none)", VAMS_CONTRACT_VERSION),
           2;
  C = M->contract;
  N = M->num_nodes, E = M->num_jac_entries;
  x = calloc(N + 1, 8), ramp = calloc(N + 1, 8), RES = calloc(N + 1, 8), CHG = calloc(N + 1, 8), LR = calloc(N + 1, 8),
  LQ = calloc(N + 1, 8);
  JR = calloc(E + 1, 8), JQ = calloc(E + 1, 8);
  card = zalloc(M->card_size);
  inst = zalloc(M->instance_size);
  C->card_init(M, card);
  C->instance_create(M, inst);
  int connected = (int)M->num_terminals;
  for (; a < argc; ++a) {
    int r = setting(argv[a], &connected);
    if (r < 0) return 2;
    if (r == 0) break;
  }
  char report[2048];
  uint32_t code = C->card_prepare(card, report, sizeof report);
  if (code != VAMS_CARD_OK) {
    printf("card refused (%u): %s", code, report);
    return 3;
  }
  code = C->instance_init(inst, card, (uint32_t)connected, report, sizeof report);
  if (code != VAMS_CARD_OK) {
    printf("instance refused (%u): %s", code, report);
    return 3;
  }
  for (; a < argc; ++a) {
    const char* act = argv[a];
    if (strcmp(act, "describe") == 0) {
      describe();
    } else if (strcmp(act, "eval") == 0) {
      uint32_t s = evaluate(x, dc(1), 0);
      printf("eval\n");
      print_status(s);
      print_eval();
    } else if (strcmp(act, "checks") == 0) {
      checks();
    } else if (strcmp(act, "batch-threads") == 0 &&
               a + 1 < argc) { /* the batch on threads (batch_parallel) equals it on one */
      uint64_t n = strtoull(argv[++a], NULL, 10), W = M->vector_width ? M->vector_width : 1,
               stride = (n + W - 1) / W * W;
      uint32_t P_n = M->num_params, S = M->num_state, Q = M->num_cache;
      double* bV = calloc(N * stride + 1, 8);
      double* bP = calloc(P_n * stride + 1, 8);
      double* bC = calloc(Q * stride + 1, 8);
      double* prev = calloc(S * stride + 1, 8);
      double* out[2][6];
      double* P1 = calloc(P_n + 1, 8);
      double* C1 = calloc(Q + 1, 8);
      for (uint32_t k = 0; k < P_n; ++k) P1[k] = C->card_get(card, k);
      if (M->setup) M->setup(P1, 300.15, C1);
      for (uint64_t i = 0; i < n; ++i) {
        for (uint32_t k = 0; k < N; ++k) bV[k * stride + i] = x[k] + 1e-3 * (double)i;
        for (uint32_t k = 0; k < P_n; ++k) bP[k * stride + i] = P1[k];
        for (uint32_t k = 0; k < Q; ++k) bC[k * stride + i] = C1[k];
      }
      uint32_t st[2];
      for (int r = 0; r < 2; ++r) {
        size_t sizes[6] = {N * stride, N * stride, E * stride, E * stride, S * stride, 0};
        for (int k = 0; k < 5; ++k) out[r][k] = calloc(sizes[k] + 1, 8);
        st[r] = r == 0 ? M->eval_nodes_batch(n, stride, bV, bP, bC, 300.15, 0.0, out[r][0], out[r][1], out[r][2],
                                             out[r][3], prev, out[r][4], NULL)
                       : C->batch_parallel(M, 2, n, stride, bV, bP, bC, 300.15, 0.0, out[r][0], out[r][1], out[r][2],
                                           out[r][3], prev, out[r][4], NULL);
      }
      int same = st[0] == st[1];
      size_t sizes[5] = {N * stride, N * stride, E * stride, E * stride, S * stride};
      for (int k = 0; k < 5; ++k) same = same && memcmp(out[0][k], out[1][k], sizes[k] * 8) == 0;
      printf("batch-threads %llu: %s\n", (unsigned long long)n,
             same ? "same as one thread" : "DIFFERS from one thread");
      for (int r = 0; r < 2; ++r)
        for (int k = 0; k < 5; ++k) free(out[r][k]);
      free(bV), free(bP), free(bC), free(prev), free(P1), free(C1);
    } else if (strcmp(act, "newton") == 0 && a + 1 < argc) {
      int n = atoi(argv[++a]);
      double* lim = calloc(M->num_limits + 1, 8);
      for (int k = 0; k < n; ++k) {
        uint32_t s = evaluate(x, dc((uint32_t)k + 1), k == 0 ? VAMS_EVAL_INIT_LIM : VAMS_EVAL_LIMIT);
        C->seed(inst, lim);
        printf("iterate %d: converged %d", k + 1, C->check_convergence(inst));
        for (uint32_t j = 0; j < M->num_limits; ++j) printf(" lim%u %.9g", j, lim[j]);
        printf("\n");
        print_status(s);
        print_eval();
        C->advance_iteration(inst);
      }
      free(lim);
    } else if (strcmp(act, "tran") == 0 && a + 2 < argc) {
      /* accepted points 0, DT, 2 DT, ...; a point whose update asks for a rejection is
       * reverted, the point the model asked for is solved and committed first, then the
       * rejected time again */
      double dt = strtod(argv[++a], NULL);
      int n = atoi(argv[++a]);
      double* ov = calloc(M->num_opvars + 1, 8);
      double* at = calloc(N + 1, 8);
      C->init_state(inst);
      double accepted = 0.0;
      for (int k = 0; k <= n; ++k) {
        double t = k * dt;
        for (int attempt = 0; attempt < 4; ++attempt) {
          vams_sim_state sim;
          memset(&sim, 0, sizeof sim);
          sim.t = t, sim.dt = k ? t - accepted : 0.0, sim.kind = k ? VAMS_SIM_TRAN : VAMS_SIM_STATIC,
          sim.initial_step = k == 0, sim.final_step = k == n;
          sim.analog_initial = k == 0, sim.iteration = 1;
          for (uint32_t i = 0; i < N; ++i) at[i] = x[i] + ramp[i] * t;
          double retry = C->update_state(inst, at, sim);
          uint32_t len = 0;
          const char* text = C->display(inst, &len);
          printf("t=%.9g reject=%d retry=%.9g query=%u bound=%.9g breakpoint=%.9g\n", t, !isnan(retry), retry,
                 C->state_ctl(inst, VAMS_STATE_QUERY), C->bound_step(inst), C->next_breakpoint(inst, t));
          if (!isnan(retry)) {
            C->state_ctl(inst, VAMS_STATE_REVERT);
            t = retry; /* solve the earlier point first, then come back */
            --k;
            continue;
          }
          if (len) printf("  display: %.*s", (int)len, text);
          C->state_ctl(inst, VAMS_STATE_COMMIT);
          accepted = t;
          C->op_vars(inst, ov);
          for (uint32_t j = 0; j < M->num_opvars; ++j) printf("  opvar %s = %.9g\n", M->opvars[j].name, ov[j]);
          print_status(C->status(inst, 1));
          break;
        }
      }
      free(ov), free(at);
    } else if (strcmp(act, "again") == 0) {
      /* an event at 1 ns that something outside answers: the time once more, with the input back at 0; then events of times
       * that are taken back */
      const struct {
        double t, in;
        int then[3];
      } steps[] = {{0, 0, {VAMS_STATE_COMMIT, -1}},
                   {1e-9, 1, {VAMS_STATE_KEEP_EVENTS, -1}},
                   {1e-9, 0, {VAMS_STATE_COMMIT, -1}},
                   {2e-9, 0, {VAMS_STATE_COMMIT, -1}},
                   {3e-9, 1, {VAMS_STATE_KEEP_EVENTS, VAMS_STATE_REVERT, -1}},
                   {2.5e-9, 0, {VAMS_STATE_COMMIT, -1}},
                   {3e-9, 0, {VAMS_STATE_COMMIT, -1}},
                   {4e-9, 1, {VAMS_STATE_COMMIT, -1}}};
      double* ov = calloc(M->num_opvars + 1, 8);
      double* at = calloc(N + 1, 8);
      double accepted = 0.0;
      C->init_state(inst);
      for (size_t k = 0; k < sizeof steps / sizeof *steps; ++k) {
        vams_sim_state sim;
        memset(&sim, 0, sizeof sim);
        sim.t = steps[k].t, sim.dt = k ? steps[k].t - accepted : 0.0, sim.kind = k ? VAMS_SIM_TRAN : VAMS_SIM_STATIC;
        sim.initial_step = sim.analog_initial = k == 0, sim.iteration = 1;
        at[0] = steps[k].in;
        C->update_state(inst, at, sim);
        printf("t=%.9g in=%g:", steps[k].t, steps[k].in);
        for (const int* what = steps[k].then; *what >= 0; ++what) {
          printf(" %u", C->state_ctl(inst, (uint32_t)*what));
          if (*what == VAMS_STATE_COMMIT) accepted = steps[k].t;
        }
        C->op_vars(inst, ov);
        for (uint32_t j = 0; j < M->num_opvars; ++j) printf("  %s = %.9g", M->opvars[j].name, ov[j]);
        printf("\n");
      }
      free(ov), free(at);
    } else if (strcmp(act, "static") == 0) {
      C->init_state(inst);
      vams_sim_state sim;
      memset(&sim, 0, sizeof sim);
      sim.kind = VAMS_SIM_STATIC, sim.initial_step = 1, sim.analog_initial = 1, sim.iteration = 1;
      C->update_state(inst, x, sim);
      C->state_ctl(inst, VAMS_STATE_COMMIT);
      uint32_t len = 0;
      const char* text = C->display(inst, &len);
      if (len) printf("display: %.*s", (int)len, text);
      print_status(C->status(inst, 1));
    } else if (strcmp(act, "noise") == 0 && a + 1 < argc) {
      double f = strtod(argv[++a], NULL);
      double* psd = calloc(M->num_noise + 1, 8);
      C->noise_psd(inst, f, psd);
      for (uint32_t k = 0; k < M->num_noise; ++k)
        printf("noise \"%s\" at %.9g Hz: %.9g\n", M->noise[k].name, f, psd[k]);
      free(psd);
    } else if (strcmp(act, "ac") == 0) {
      double* mp = calloc(2 * M->num_ac + 2, 8);
      C->ac_stim(inst, mp);
      for (uint32_t k = 0; k < M->num_ac; ++k)
        printf("ac \"%s\" (%s, %s): magnitude %.9g phase %.9g\n", M->ac[k].analysis, node_name(M->ac[k].pos),
               node_name(M->ac[k].neg), mp[2 * k], mp[2 * k + 1]);
      free(mp);
    } else if (strcmp(act, "acdyn") == 0 && a + 1 < argc) {
      double w = strtod(argv[++a], NULL);
      double* re = calloc(M->num_ac_dyn + 1, 8);
      double* im = calloc(M->num_ac_dyn + 1, 8);
      C->ac_dyn(inst, w, re, im);
      for (uint32_t k = 0; k < M->num_ac_dyn; ++k)
        printf("ac_dyn (%s, %s) site %u at w=%.9g: %.9g %+.9gj\n", node_name(M->ac_dyn[k].row),
               node_name(M->ac_dyn[k].col), M->ac_dyn[k].site, w, re[k], im[k]);
      free(re), free(im);
    } else if (strcmp(act, "rebind") == 0 && a + 1 < argc) {
      /* ABI 8: a new value on the card, the instance keeps its state (a parameter sweep) */
      int unused = connected;
      if (setting(argv[++a], &unused) != 1) return 2;
      char why[2048] = "";
      uint32_t r = C->card_prepare(card, why, sizeof why);
      if (r == VAMS_CARD_OK) r = C->instance_rebind(inst, card, why, sizeof why);
      printf("rebind %s: %u%s%s", argv[a], r, why[0] ? " " : "", why[0] ? why : "\n");
    } else if (strcmp(act, "where") == 0 && a + 2 < argc) {
      C->set_where(inst, argv[a + 1], argv[a + 2]); /* ABI 8: what $finish and the severity tasks name; analysis_name */
      a += 2;
    } else if (strcmp(act, "texts") == 0) {
      /* ABI 8: what the last eval said beyond its numbers */
      uint32_t len = 0;
      const char* t = C->eval_text(inst, VAMS_TEXT_FAILURE, 0, &len);
      printf("failure: %s%.*s\n", t ? "" : "(none)", (int)len, t ? t : "");
      t = C->eval_text(inst, VAMS_TEXT_DEBUG, 0, &len);
      printf("debug: %.*s%s", (int)len, t ? t : "", len && t[len - 1] == '\n' ? "" : "\n");
      for (uint32_t k = 0; (t = C->eval_text(inst, VAMS_TEXT_MESSAGE, k, &len)) != NULL; ++k)
        printf("message %u: %.*s\n", k, (int)len, t);
      printf("retry_at: %.9g\n", C->retry_at(inst));
    } else if (strcmp(act, "collapse") == 0) {
      uint32_t* target = calloc(N + 1, 4);
      C->collapse(inst, target);
      for (uint32_t i = 0; i < N; ++i)
        if (target[i] != i) printf("collapse %s into %s\n", M->node_names[i], node_name(target[i]));
      free(target);
    } else {
      fprintf(stderr, "unknown action `%s`\n", act);
      return 2;
    }
  }
  C->instance_free(inst);
  free(inst), free(card);
  return failures ? 1 : 0;
}
