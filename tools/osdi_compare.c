/* Two OSDI libraries of one Verilog-A source, built by different compilers: the same device?
 *
 *   cc -O2 -Iruntime tools/osdi_compare.c -ldl -lm -o osdi_compare
 *   ./osdi_compare [options] A.osdi B.osdi          (0.3, 0.4 and 0.5 libraries, in any mix)
 *
 *     --module NAME        the descriptor to take (default: the first of each library)
 *     --card FILE[:NAME]   a SPICE .model card (`+` lines, SPICE suffixes); repeatable: each is compared
 *     --set "k=v ..."      model parameters over the card; --inst "k=v ...": instance parameters
 *     --points N           bias points per card and temperature (default 200); --seed N
 *     --span V             the terminals are drawn from -V .. V (default 1.2)
 *     --temps T,T,...      Celsius (default 27)
 *     --vary N             N more cards with every given real parameter scaled by 0.8 .. 1.25
 *     --switches           also: every integer parameter at 0 .. 3, one at a time
 *     --connect N          connect only the first N terminals
 *     --rtol R             what counts as a difference (default 1e-9)
 *     --time               ns per iterate of both, in turns: eval and load_* apart
 *     --instances N,N,...  with --time: a circuit of N instances instead, each evaluated once per round, in the
 *                          order they were made; ns per instance and iterate, eval and loads together, and
 *                          the bytes an instance takes: the simulator's part, and what its set-up allocated
 *     --unlike P,P,...     ... whose instances differ in these (real) instance parameters; `card`: each has a model
 *                          of its own, every real parameter of which differs a little (the sixth digit)
 *     --heat V             ... the thermal nodes at V (default 0: no self-heating) while timing
 *     --describe           the unknowns of both, what collapsed, and their terminal currents at the first bias
 *     --at V,V,...         --describe at these potentials of the common nets; with --verbose the op-vars that differ
 *     --verbose            every difference, not only the first ones
 *
 * Two compilers choose different unknowns for one model: which nets collapse, which branch
 * currents and which `ddt` get an unknown of their own. So nothing here depends on that choice.
 * The unknowns are split into kept ones, whose value is imposed, and the others, which each
 * library solves for by Newton's method. Two splits are used in turn: the terminals are
 * kept (what a circuit sees), or every net that both libraries have as an unknown (which looks
 * inside). Compared are, for the kept unknowns:
 *   I     the current out of the node into the device (static)
 *   Y     the small-signal admittance at two frequencies: G + j w C reduced to the kept unknowns
 *   T     the current of a backward-Euler step from the previous point (the charges)
 *   N     the noise current correlation at three frequencies
 *   L     Newton iterates with limiting on ($limit), where both libraries have the same unknowns
 * and, by name: O operating-point variables, P parameter defaults as the library reports them.
 * Where Y differs, each library's Jacobian is checked against differences of its own residual,
 * which tells who is wrong: such points are counted apart (`wrong Jacobian A B`), not under Y and N.
 * A terminal that the card shorts to ground (the thermal node without self-heating) stays at 0 V. */
#define _GNU_SOURCE
#include <complex.h>
#undef I
#include <ctype.h>
#include <dlfcn.h>
#include <math.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "osdi_0_4.h"

/* The structs a host allocates grew in 0.5; the larger ones serve every version. */
typedef struct {
  OsdiSimInfo info;
  double dt, room[4];
} sim_info;
typedef struct {
  OsdiInitInfo info;
  uint32_t entity_seed, room[7];
} init_info;

static char* sim_names[] = {"iniLim", "gmin",  "gdev",   "tnom", "simulatorVersion", "sourceScaleFactor", "epsmin",
                            "reltol", "vntol", "abstol", NULL};
static double sim_vals[] = {0, 1e-12, 1e-12, 27.0, 47.0, 1.0, 1e-28, 1e-3, 1e-6, 1e-12};
static char* sim_names_str[] = {NULL};

#define MAXN 160
#define MAXSRC 400
typedef double complex cplx;

typedef struct {
  const char* path;
  const OsdiDescriptor* d;
  char *model, *inst;
  uint32_t* map;         /* node -> unknown (0: ground) */
  uint32_t n;            /* unknowns 1 .. n */
  const char** names;    /* [n + 1]: the node an unknown is named after */
  bool* flow;            /* [n + 1]: a branch flow or an implicit unknown, no potential */
  double *f, *q, *G, *C; /* [n + 1], [(n + 1)^2]; row and column 0 is ground */
  double *state, *noise;
  sim_info sim;
  uint32_t connected, ret;
  int kept[MAXN]; /* kept[k]: the unknown of kept position k */
  int others[MAXN], num_others;
  char* last_log;
} device;

static device dev[2];
static int verbose;
static double rtol = 1e-9;

static void die(const char* format, ...) {
  va_list a;
  va_start(a, format);
  vfprintf(stderr, format, a);
  va_end(a);
  fputc('\n', stderr);
  exit(2);
}
static void* zeroed(size_t bytes) {
  char* p = aligned_alloc(64, (bytes + 127) / 64 * 64);
  if (!p) die("out of memory");
  return memset(p, 0, (bytes + 127) / 64 * 64);
}
static void on_log(void* handle, const char* msg, uint32_t level) {
  device* v = handle;
  if ((level & 7u) < LOG_LVL_ERR || !v) return;
  free(v->last_log);
  v->last_log = strdup(msg);
}

/* ---- limiting functions, as a SPICE simulator provides them -------------------------------------- */
static double lim_pnj(bool init, bool* check, double vnew, double vold, double vt, double vcrit) {
  if (init) return *check = true, vcrit;
  if (vnew > vcrit && fabs(vnew - vold) > 2 * vt) {
    if (vold > 0) {
      double arg = (vnew - vold) / vt;
      vnew = arg > 0 ? vold + vt * (2 + log(arg - 2)) : vold - vt * (2 + log(2 - arg));
    } else {
      vnew = vt * log(vnew / vt);
    }
    *check = true;
  } else if (vnew < 0) {
    double low = vold > 0 ? -vold - 1 : 2 * vold - 1;
    if (vnew < low) vnew = low, *check = true;
  }
  return vnew;
}
static double lim_vds(bool init, bool* check, double vnew, double vold) {
  if (init) return *check = true, 0.1;
  double v = vnew;
  if (vold >= 3.5)
    v = vnew > vold ? fmin(vnew, 3 * vold + 2) : vnew < 3.5 ? fmax(vnew, 2) : vnew;
  else
    v = vnew > vold ? fmin(vnew, 4) : fmax(vnew, -0.5);
  if (v != vnew) *check = true;
  return v;
}
static double lim_fet(bool init, bool* check, double vnew, double vold, double vto) {
  if (init) return *check = true, vto + 0.1;
  const double high = fabs(2 * (vold - vto)) + 2, low = high / 2 + 2, vtox = vto + 3.5, delv = vnew - vold;
  double v = vnew;
  if (vold >= vtox) {
    if (delv <= 0)
      v = vnew >= vtox ? (-delv > low ? vold - low : vnew) : fmax(vnew, vto + 2);
    else if (delv >= high)
      v = vold + high;
  } else if (vold >= vto) {
    v = delv <= 0 ? fmax(vnew, vto - 0.5) : fmin(vnew, vto + 4);
  } else if (delv <= 0) {
    if (-delv > high) v = vold - high;
  } else {
    v = vnew <= vto + 0.5 ? (delv > low ? vold + low : vnew) : vto + 0.5;
  }
  if (v != vnew) *check = true;
  return v;
}
static double lim_log(bool init, bool* check, double vnew, double vold, double tol) {
  if (init) return *check = true, 0.0;
  if (isnan(vnew) || isnan(vold)) return *check = true, 0.0;
  if (vnew > vold + tol) return *check = true, vold + tol + log10((vnew - vold) / tol);
  if (vnew < vold - tol) return *check = true, vold - tol - log10((vold - vnew) / tol);
  return vnew;
}

/* ---- parameters --------------------------------------------------------------------------------- */
typedef struct {
  char name[64], text[64];
} setting;
typedef struct {
  setting s[2048];
  int n;
  char title[160];
} card;

static double number(const char* s) {
  char* end;
  double v = strtod(s, &end);
  switch (tolower((unsigned char)*end)) {
    case 't': return v * 1e12;
    case 'g': return v * 1e9;
    case 'm': return strncasecmp(end, "meg", 3) == 0 ? v * 1e6 : v * 1e-3;
    case 'k': return v * 1e3;
    case 'u': return v * 1e-6;
    case 'n': return v * 1e-9;
    case 'p': return v * 1e-12;
    case 'f': return v * 1e-15;
    case 'a': return v * 1e-18;
    default: return v;
  }
}
static void put(card* c, const char* name, const char* text) {
  int i = 0;
  while (i < c->n && strcasecmp(c->s[i].name, name) != 0) ++i;
  if (i == 2048) die("a card has more than 2048 parameters");
  if (i == c->n) snprintf(c->s[c->n++].name, 64, "%s", name);
  snprintf(c->s[i].text, 64, "%s", text);
}
static void parse_settings(card* c, const char* p) {
  char name[64], text[64];
  for (;;) {
    while (*p && !(isalpha((unsigned char)*p) || *p == '_' || *p == '$')) ++p;
    if (!*p) return;
    int n = 0;
    for (; *p && !isspace((unsigned char)*p) && !strchr("=()", *p); ++p)
      if (n < 63) name[n++] = *p;
    name[n] = 0;
    while (isspace((unsigned char)*p)) ++p;
    if (*p != '=') continue; /* a word without a value */
    ++p;
    while (isspace((unsigned char)*p) || *p == '(') ++p;
    n = 0;
    for (; *p && !isspace((unsigned char)*p) && *p != ')'; ++p)
      if (n < 63 && !strchr("'{}\"", *p)) text[n++] = *p;
    text[n] = 0;
    put(c, name, text);
  }
}
/* the .model card NAME (or the first) of a file; comments are `*` lines and what follows `$ ` or `;` */
static void read_card(card* c, const char* arg) {
  char path[400], want[100] = "", line[4096];
  snprintf(path, sizeof path, "%s", arg);
  char* colon = strrchr(path, ':');
  if (colon) *colon = 0, snprintf(want, sizeof want, "%s", colon + 1);
  FILE* in = fopen(path, "r");
  if (!in) die("cannot read %s", path);
  int inside = 0, found = 0, first = 1;
  while (fgets(line, sizeof line, in)) {
    char* p = line;
    for (char* k = p; *k; ++k)
      if (*k == ';' || (*k == '$' && (k == p || isspace((unsigned char)k[-1])))) {
        *k = 0;
        break;
      }
    while (isspace((unsigned char)*p)) ++p;
    if (first && *p == '+' && !want[0])
      inside = found = 1,
      snprintf(c->title, sizeof c->title, "card"); /* the lines of a card without its head (ngspice's tests) */
    if (*p && *p != '*') first = 0;
    if (strncasecmp(p, ".model", 6) == 0) {
      char name[100] = "", type[100] = "";
      int used = 0;
      sscanf(p + 6, "%99s %99[^ \t\n(]%n", name, type, &used);
      inside = !found && (!want[0] || strcasecmp(name, want) == 0);
      if (inside) found = 1, snprintf(c->title, sizeof c->title, "%s", name), parse_settings(c, p + 6 + used);
    } else if (*p == '+') {
      if (inside) parse_settings(c, p + 1);
    } else if (*p && *p != '*') {
      inside = 0;
    }
  }
  fclose(in);
  if (!found) die("no .model card %s in %s", want, path);
}

static int named(const OsdiParamOpvar* p,
                 const char* name) { /* `m` is $mfactor for a model without a parameter m of its own: find_param */
  for (uint32_t k = 0; k <= p->num_alias; ++k) {
    const char* own = p->name[k];
    if (strcasecmp(own, name) == 0 || (own[0] == '$' && strcasecmp(own + 1, name) == 0)) return 1;
  }
  return 0;
}
/* The id a simulator would set for `name` on a card (on_instance 0) or on an instance; -1: none. */
static int find_param(const OsdiDescriptor* d, const char* name, int on_instance) {
  if (on_instance)
    for (uint32_t i = 0; i < d->num_instance_params; ++i)
      if (named(&d->param_opvar[i], name)) return (int)i;
  for (uint32_t i = d->num_instance_params; i < d->num_params; ++i)
    if (named(&d->param_opvar[i], name)) return (int)i;
  if (!on_instance) /* an instance parameter given on the card: the model's default of it */
    for (uint32_t i = 0; i < d->num_instance_params; ++i)
      if (named(&d->param_opvar[i], name)) return (int)i;
  return strcasecmp(name, "m") == 0 ? find_param(d, "$mfactor", on_instance) : -1;
}
static int unknown_params;
static void set_param(device* v, const setting* s, int on_instance) {
  const OsdiDescriptor* d = v->d;
  const int id = find_param(d, s->name, on_instance);
  if (id < 0) {
    ++unknown_params;
    if (verbose) printf("  %s: no parameter %s\n", v->path, s->name);
    return;
  }
  const int instance = on_instance && (uint32_t)id < d->num_instance_params;
  void* p = d->access(instance ? v->inst : NULL, v->model, (uint32_t)id,
                      ACCESS_FLAG_SET | (instance ? ACCESS_FLAG_INSTANCE : 0u));
  if (!p) return;
  switch (d->param_opvar[id].flags & PARA_TY_MASK) {
    case PARA_TY_REAL: *(double*)p = number(s->text); break;
    case PARA_TY_INT: *(int32_t*)p = (int32_t)lrint(number(s->text)); break;
    default: *(char**)p = strdup(s->text); break;
  }
}

/* ---- one device --------------------------------------------------------------------------------- */
static void open_library(device* v, const char* path, const char* module) {
  void* lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!lib) die("%s", dlerror());
  const uint32_t *count = dlsym(lib, "OSDI_NUM_DESCRIPTORS"), *size = dlsym(lib, "OSDI_DESCRIPTOR_SIZE");
  const char* at = dlsym(lib, "OSDI_DESCRIPTORS");
  if (!count || !at) die("%s: not an OSDI library", path);
  v->path = path;
  for (uint32_t i = 0; i < *count; ++i, at += size ? *size : OSDI_0_3_DESCRIPTOR_SIZE) {
    const OsdiDescriptor* d = (const OsdiDescriptor*)at;
    if (!v->d && (!module || strcmp(d->name, module) == 0)) v->d = d;
  }
  if (!v->d) die("%s: no module %s", path, module ? module : "");
  void (**logger)(void*, const char*, uint32_t) = dlsym(lib, "osdi_log");
  if (logger) *logger = on_log;
  struct lim {
    char* name;
    uint32_t num_args;
    void* func;
  }* table = dlsym(lib, "OSDI_LIM_TABLE");
  const uint32_t* entries = dlsym(lib, "OSDI_LIM_TABLE_LEN");
  for (uint32_t i = 0; table && entries && i < *entries; ++i) {
    if (strcmp(table[i].name, "pnjlim") == 0)
      table[i].func = (void*)lim_pnj;
    else if (strcmp(table[i].name, "limvds") == 0)
      table[i].func = (void*)lim_vds;
    else if (strcmp(table[i].name, "fetlim") == 0)
      table[i].func = (void*)lim_fet;
    else if (strcmp(table[i].name, "limitlog") == 0)
      table[i].func = (void*)lim_log;
    else
      printf("  %s: unknown limiting function %s\n", path, table[i].name);
  }
  v->state = zeroed(8 * (v->d->num_states + 1));
  v->noise = zeroed(8 * (v->d->num_noise_src + 1));
  v->map = zeroed(4 * (v->d->num_nodes + 1));
}

static uint32_t root_of(const uint32_t* parent, uint32_t i) {
  while (parent[i] != i) i = parent[i];
  return i;
}
/* Sets the device up with a card; 0 when a set-up call refuses it. */
static int set_up(device* v, const card* model, const card* inst, double celsius, uint32_t connected) {
  const OsdiDescriptor* d = v->d;
  free(v->model), free(v->inst);
  v->model = zeroed(d->model_size), v->inst = zeroed(d->instance_size);
  v->connected = connected < d->num_terminals ? connected : d->num_terminals;
  for (int i = 0; i < model->n; ++i) set_param(v, &model->s[i], 0);
  for (int i = 0; i < inst->n; ++i) set_param(v, &inst->s[i], 1);
  OsdiSimParas paras = {sim_names, sim_vals, sim_names_str, NULL};
  init_info init;
  memset(&init, 0, sizeof init);
  free(v->last_log), v->last_log = NULL;
  d->setup_model(v, v->model, &paras, &init.info);
  if ((init.info.flags & EVAL_RET_FLAG_FATAL) || init.info.num_errors) return 0;
  memset(&init, 0, sizeof init);
  d->setup_instance(v, v->inst, v->model, celsius + 273.15, v->connected, &paras, &init.info);
  if ((init.info.flags & EVAL_RET_FLAG_FATAL) || init.info.num_errors) return 0;

  /* collapsing, by the rule of ngspice: two of {connected terminals, ground} never merge */
  const uint32_t nodes = d->num_nodes, ground = nodes;
  uint32_t *parent = malloc(4 * (nodes + 1)), *unknown = calloc(nodes + 1, 4);
  for (uint32_t i = 0; i <= nodes; ++i) parent[i] = i;
  const bool* collapsed = (const bool*)(v->inst + d->collapsed_offset);
  for (uint32_t k = 0; k < d->num_collapsible; ++k) {
    if (!collapsed[k]) continue;
    const uint32_t a = root_of(parent, d->collapsible[k].node_1),
                   b = d->collapsible[k].node_2 == OSDI_NO_OFFSET ? ground : root_of(parent, d->collapsible[k].node_2);
    const int fa = a < v->connected || a == ground, fb = b < v->connected || b == ground;
    if (a == b || (fa && fb)) continue;
    if (fa || (!fb && a < b))
      parent[b] = a;
    else
      parent[a] = b;
  }
  v->n = 0;
  free(v->names), v->names = calloc(nodes + 1, sizeof(char*));
  free(v->flow), v->flow = calloc(nodes + 1, sizeof(bool));
  for (uint32_t i = 0; i < nodes; ++i)
    if (parent[i] == i) {
      const OsdiNode* node = &d->nodes[i];
      unknown[i] = ++v->n, v->names[v->n] = node->name;
      v->flow[v->n] = i >= d->num_terminals && (node->is_flow || !node->units || !node->units[0] ||
                                                strncmp(node->name, "implicit_equation", 17) == 0);
    }
  uint32_t* mapping = (uint32_t*)(v->inst + d->node_mapping_offset);
  for (uint32_t i = 0; i < nodes; ++i) v->map[i] = mapping[i] = unknown[root_of(parent, i)];
  free(parent), free(unknown);
  if (v->n >= MAXN) die("%s: more than %d unknowns", v->path, MAXN - 1);

  const size_t w = v->n + 1;
  free(v->f), free(v->q), free(v->G), free(v->C);
  v->f = zeroed(8 * w), v->q = zeroed(8 * w), v->G = zeroed(8 * w * w), v->C = zeroed(8 * w * w);
  double** ptr = (double**)(v->inst + d->jacobian_ptr_resist_offset);
  for (uint32_t k = 0; k < d->num_jacobian_entries; ++k) {
    const OsdiJacobianEntry* j = &d->jacobian_entries[k];
    const size_t at = v->map[j->nodes.node_1] * w + v->map[j->nodes.node_2];
    ptr[k] = &v->G[at];
    if (j->react_ptr_off != OSDI_NO_OFFSET) *(double**)(v->inst + j->react_ptr_off) = &v->C[at];
  }
  uint32_t* state = (uint32_t*)(v->inst + d->state_idx_off);
  for (uint32_t k = 0; k < d->num_states; ++k) state[k] = k;
  memset(v->state, 0, 8 * (d->num_states + 1));
  memset(&v->sim, 0, sizeof v->sim);
  v->sim.info.paras = paras;
  v->sim.info.prev_state = v->sim.info.next_state = v->state; /* one vector, as ngspice does it */
  return 1;
}

#define CALC_DC (CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_OP | ANALYSIS_DC | ANALYSIS_STATIC)
#define CALC_BOTH (CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN)
#define CALC_TRAN (CALC_BOTH | CALC_OP | ANALYSIS_TRAN)
#define CALC_AC (CALC_BOTH | CALC_NOISE | CALC_OP | ANALYSIS_AC)

/* f, q, G and C at x (x[0] = 0) */
static int evaluate(device* v, double* x, uint32_t flags, double time) {
  const size_t w = v->n + 1;
  memset(v->f, 0, 8 * w), memset(v->q, 0, 8 * w), memset(v->G, 0, 8 * w * w), memset(v->C, 0, 8 * w * w);
  x[0] = 0;
  v->sim.info.prev_solve = x, v->sim.info.flags = flags, v->sim.info.abstime = time;
  v->ret = v->d->eval(v, v->inst, v->model, &v->sim.info);
  if (v->ret & EVAL_RET_FLAG_FATAL) return 0;
  v->d->load_residual_resist(v->inst, v->model, v->f);
  v->d->load_jacobian_resist(v->inst, v->model);
  if (flags & CALC_REACT_RESIDUAL) v->d->load_residual_react(v->inst, v->model, v->q);
  if (flags & CALC_REACT_JACOBIAN) v->d->load_jacobian_react(v->inst, v->model, 1.0);
  return 1;
}

/* ---- dense linear algebra ------------------------------------------------------------------------ */
/* A (n x n, row-major, destroyed) X = B (n x m, replaced by X); 0 when singular */
static int solve(int n, cplx* A, int m, cplx* B) {
  for (int i = 0; i < n; ++i) { /* row scaling: the rows of a device span 20 orders of magnitude */
    double big = 0;
    for (int j = 0; j < n; ++j) big = fmax(big, cabs(A[i * n + j]));
    if (!(big > 0)) return 0;
    for (int j = 0; j < n; ++j) A[i * n + j] /= big;
    for (int j = 0; j < m; ++j) B[i * m + j] /= big;
  }
  for (int k = 0; k < n; ++k) {
    int p = k;
    for (int i = k + 1; i < n; ++i)
      if (cabs(A[i * n + k]) > cabs(A[p * n + k])) p = i;
    if (!(cabs(A[p * n + k]) > 0)) return 0;
    if (p != k) {
      for (int j = 0; j < n; ++j) {
        cplx t = A[k * n + j];
        A[k * n + j] = A[p * n + j], A[p * n + j] = t;
      }
      for (int j = 0; j < m; ++j) {
        cplx t = B[k * m + j];
        B[k * m + j] = B[p * m + j], B[p * m + j] = t;
      }
    }
    for (int i = k + 1; i < n; ++i) {
      const cplx l = A[i * n + k] / A[k * n + k];
      if (l == 0) continue;
      for (int j = k + 1; j < n; ++j) A[i * n + j] -= l * A[k * n + j];
      for (int j = 0; j < m; ++j) B[i * m + j] -= l * B[k * m + j];
    }
  }
  for (int k = n - 1; k >= 0; --k)
    for (int j = 0; j < m; ++j) {
      cplx s = B[k * m + j];
      for (int i = k + 1; i < n; ++i) s -= A[k * n + i] * B[i * m + j];
      B[k * m + j] = s / A[k * n + k];
    }
  return 1;
}

/* Solves the rows of v->others for their unknowns, the kept ones held: static, or a
 * backward-Euler step from the charges q0 when dt > 0. x is the start and the result. */
static int newton(device* v, double* x, const double* q0, double dt, uint32_t flags, double time) {
  const int n = v->num_others, w = (int)v->n + 1;
  static cplx A[MAXN * MAXN], b[MAXN];
  double best = INFINITY;
  int still = 0, last = 0;
  for (int it = 0; it < 400; ++it) {
    if (!evaluate(v, x, flags, time)) return 0;
    if (n == 0 || last) return 1;
    for (int i = 0; i < n; ++i) {
      const int r = v->others[i];
      b[i] = v->f[r] + (dt > 0 ? (v->q[r] - q0[r]) / dt : 0);
      for (int j = 0; j < n; ++j)
        A[i * n + j] = v->G[r * w + v->others[j]] + (dt > 0 ? v->C[r * w + v->others[j]] / dt : 0);
    }
    if (!solve(n, A, 1, b)) return 0;
    double step = 0;
    for (int i = 0; i < n; ++i) {
      if (isnan(creal(b[i]))) return 0;
      if (!v->flow[v->others[i]]) step = fmax(step, fabs(creal(b[i])) / (1 + fabs(x[v->others[i]])));
    }
    /* One step more once the potentials stand still: the currents and time derivatives among
     * the unknowns are linear in the rest, and too small for a tolerance in volts. */
    if (step < 1e-13) last = 1;
    if (step < 1e-8) { /* the rounding floor of an ill-conditioned device: polish until it stops falling */
      if (step >= 0.5 * best && ++still >= 3) last = 1;
      best = fmin(best, step);
    }
    const double most = it < 40 ? 0.5 : it < 200 ? 0.1 : 0.02, scale = step > most ? most / step : 1;
    for (int i = 0; i < n; ++i) x[v->others[i]] -= scale * creal(b[i]);
  }
  return 0;
}
static int into(const device* v, uint32_t source, int unknown) { /* +1, -1 or 0: how a noise source meets a row */
  const OsdiNodePair* p = &v->d->noise_sources[source].nodes;
  return (v->map[p->node_1] == (uint32_t)unknown) -
         (p->node_2 != OSDI_NO_OFFSET && v->map[p->node_2] == (uint32_t)unknown);
}
/* Y (k x k) = J_kk - J_ko J_oo^-1 J_ok with J = G + s C as `evaluate` left them, and per
 * noise source the current it drives into the kept nodes (k x sources) */
static int reduce(device* v, int k, cplx s, cplx* Y, cplx* T) {
  const int n = v->num_others, w = (int)v->n + 1, src = T ? (int)v->d->num_noise_src : 0, wide = k + src;
  static cplx A[MAXN * MAXN];
  cplx* B = malloc(sizeof(cplx) * (size_t)(n + 1) * (size_t)wide);
#define J(r, c) (v->G[(r) * w + (c)] + s * v->C[(r) * w + (c)])
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) A[i * n + j] = J(v->others[i], v->others[j]);
    for (int j = 0; j < k; ++j) B[i * wide + j] = J(v->others[i], v->kept[j]);
    for (int u = 0; u < src; ++u) B[i * wide + k + u] = into(v, (uint32_t)u, v->others[i]);
  }
  if (n && !solve(n, A, wide, B)) return free(B), 0;
  for (int i = 0; i < k; ++i) {
    for (int j = 0; j < k; ++j) {
      cplx y = J(v->kept[i], v->kept[j]);
      for (int o = 0; o < n; ++o) y -= J(v->kept[i], v->others[o]) * B[o * wide + j];
      Y[i * k + j] = y;
    }
    for (int u = 0; u < src; ++u) {
      cplx t = into(v, (uint32_t)u, v->kept[i]);
      for (int o = 0; o < n; ++o) t -= J(v->kept[i], v->others[o]) * B[o * wide + k + u];
      T[i * src + u] = t;
    }
  }
#undef J
  free(B);
  return 1;
}

/* ---- the comparison ------------------------------------------------------------------------------ */
typedef struct {
  const char* what;
  long compared, differ;
  double worst;
} tally;
enum { TI, TY, TT, TN, TL, TO, TP, KINDS };
static tally tallies[KINDS] = {{"I", 0, 0, 0}, {"Y", 0, 0, 0}, {"T", 0, 0, 0}, {"N", 0, 0, 0},
                               {"L", 0, 0, 0}, {"O", 0, 0, 0}, {"P", 0, 0, 0}};
static long points, unsolved[2], refused_both, refused_one, shown;
static char where[600];
static int quiet; /* same() only answers */
static long
    flawed[2]; /* points where the admittances differ and this library's Jacobian contradicts its own residual */

/* |a - b| against the values, and against what rounding of the inputs does to them (`noise_floor`) */
static int same(int kind, double a, double b, double noise_floor, const char* format, ...) {
  tally* t = &tallies[kind];
  t->compared += !quiet;
  if (a == b || (isnan(a) && isnan(b))) return 1;
  const double diff = fabs(a - b), size = fmax(fabs(a), fabs(b));
  const double rel = isnan(diff) ? INFINITY : diff <= noise_floor ? 0 : diff / size;
  if (quiet) return rel <= rtol;
  if (rel > t->worst) t->worst = rel;
  if (rel <= rtol) return 1;
  ++t->differ;
  if (verbose || shown < 12) {
    char text[300];
    va_list ap;
    va_start(ap, format);
    vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    printf("  %s %s: %.15g and %.15g (%.2g) at %s\n", t->what, text, a, b, rel, where);
  }
  ++shown;
  return 0;
}

static int among(const int* list, int n, int u) {
  for (int j = 0; j < n; ++j)
    if (list[j] == u) return 1;
  return 0;
}
/* A net that appears in the small signal only: openvaf-r leaves the noise networks of a model out of
 * the large-signal residual but keeps their Jacobian. Its potential is 0 in both; it is not kept. */
static int small_signal_only(device* v, int u) {
  double* x = calloc(v->n + 1, 8);
  const size_t at = (size_t)u * (v->n + 1) + (size_t)u;
  int silent = 1;
  for (int at_zero = 1; at_zero >= 0 && silent; --at_zero) {
    for (uint32_t j = 1; j <= v->n; ++j) x[j] = at_zero ? 0 : 0.05 * (1 + j % 5);
    if (!evaluate(v, x, CALC_AC, 0)) {
      silent = 0;
      break;
    }
    const double f = v->f[u], slope = v->G[at];
    x[u] += 1e-3;
    silent = slope != 0 && evaluate(v, x, CALC_AC, 0) && fabs(v->f[u] - f) < 1e-9 * fabs(slope);
  }
  free(x);
  return silent;
}
static int split(int terminals_only) { /* fills kept and others of both; the number of kept unknowns */
  int k = 0;
  for (uint32_t i = 0; i < dev[0].connected; ++i, ++k)
    for (int w = 0; w < 2; ++w) dev[w].kept[k] = (int)dev[w].map[i];
  for (uint32_t a = 1; !terminals_only && a <= dev[0].n; ++a)
    for (uint32_t b = 1; b <= dev[1].n; ++b)
      if (strcmp(dev[0].names[a], dev[1].names[b]) == 0 && !among(dev[0].kept, k, (int)a) &&
          !among(dev[1].kept, k, (int)b) && !small_signal_only(&dev[0], (int)a) &&
          !small_signal_only(&dev[1], (int)b)) {
        dev[0].kept[k] = (int)a, dev[1].kept[k++] = (int)b;
        break;
      }
  for (int w = 0; w < 2; ++w) {
    dev[w].num_others = 0;
    for (uint32_t u = 1; u <= dev[w].n; ++u)
      if (!among(dev[w].kept, k, (int)u)) dev[w].others[dev[w].num_others++] = (int)u;
  }
  return k;
}
static int held[MAXN]; /* kept terminals a card shorts together or to ground: they stay at 0 V */
static const char* kept_name(int i) {
  return dev[0].names[dev[0].kept[i]];
}

/* How far the library's own Jacobian is from differences of its own residual and charge. */
static double self_check(device* v, double* x, int tell) {
  const int w = (int)v->n + 1;
  const size_t square = 8 * (size_t)w * (size_t)w, row = 8 * (size_t)w;
  double *G = malloc(square), *C = malloc(square), *f = malloc(row), *q = malloc(row);
  evaluate(v, x, CALC_AC, 0);
  memcpy(G, v->G, square), memcpy(C, v->C, square);
  double worst[2] = {0, 0}, *known = calloc((size_t)w, 8);
  int at[2][2] = {{0, 0}, {0, 0}};
  for (int j = 1; j < w; ++j) known[j] = !small_signal_only(v, j);
  for (int j = 1; j < w; ++j) {
    const double h = 1e-5, keep = x[j];
    if (!known[j]) continue;
    x[j] = keep + h, evaluate(v, x, CALC_AC, 0), memcpy(f, v->f, row), memcpy(q, v->q, row);
    x[j] = keep - h, evaluate(v, x, CALC_AC, 0), x[j] = keep;
    int moves = 0; /* no row does: an unknown of a noise network */
    for (int i = 1; i < w; ++i) moves |= f[i] != v->f[i] || q[i] != v->q[i];
    if (!moves) continue;
    for (int i = 1; i < w; ++i) {
      double row_g = 1e-30, row_c = 1e-40;
      if (!known[i]) continue;
      for (int c = 1; c < w; ++c) row_g = fmax(row_g, fabs(G[i * w + c])), row_c = fmax(row_c, fabs(C[i * w + c]));
      const double eg = fmax(0, fabs((f[i] - v->f[i]) / (2 * h) - G[i * w + j]) - 1e-14 / h * row_g -
                                    1e-15 / h * fabs(f[i]) - 1e-19) /
                        row_g;
      const double ec = fmax(0, fabs((q[i] - v->q[i]) / (2 * h) - C[i * w + j]) - 1e-14 / h * row_c -
                                    1e-15 / h * fabs(q[i]) - 1e-26) /
                        row_c;
      if (eg > worst[0]) worst[0] = eg, at[0][0] = i, at[0][1] = j;
      if (ec > worst[1]) worst[1] = ec, at[1][0] = i, at[1][1] = j;
    }
  }
#define NAME(u) ((u) ? v->names[u] : "-")
  if (tell)
    printf("    %s: Jacobian against its own differences: G %.1e of the row at (%s, %s), C %.1e at (%s, %s)\n", v->path,
           worst[0], NAME(at[0][0]), NAME(at[0][1]), worst[1], NAME(at[1][0]), NAME(at[1][1]));
#undef NAME
  free(G), free(C), free(f), free(q), free(known);
  return fmax(worst[0], worst[1]);
}

static double random_in(double low, double high) {
  return low + (high - low) * drand48();
}

static double read_value(const device* v, const OsdiParamOpvar* p, uint32_t id, uint32_t flags, int* ok) {
  const void* x = v->d->access(v->inst, v->model, id, flags);
  *ok = *ok && x && (p->flags & PARA_TY_MASK) != PARA_TY_STR && p->len == 0;
  if (!*ok) return 0;
  return (p->flags & PARA_TY_MASK) == PARA_TY_INT ? *(const int32_t*)x : *(const double*)x;
}
static void compare_opvars(void) {
  const OsdiDescriptor *a = dev[0].d, *b = dev[1].d;
  for (uint32_t i = a->num_params; i < a->num_params + a->num_opvars; ++i)
    for (uint32_t j = b->num_params; j < b->num_params + b->num_opvars; ++j) {
      if (strcmp(a->param_opvar[i].name[0], b->param_opvar[j].name[0]) != 0) continue;
      int ok = 1;
      const double u = read_value(&dev[0], &a->param_opvar[i], i, ACCESS_FLAG_READ, &ok),
                   v = read_value(&dev[1], &b->param_opvar[j], j, ACCESS_FLAG_READ, &ok);
      if (ok) same(TO, u, v, 1e-22, "op-var %s", a->param_opvar[i].name[0]);
      break;
    }
}
static void compare_defaults(void) {
  const OsdiDescriptor *a = dev[0].d, *b = dev[1].d;
  for (uint32_t i = 0; i < a->num_params; ++i) {
    const char* name = a->param_opvar[i].name[0];
    const int instance = i < a->num_instance_params;
    if (name[0] == '$') continue;
    for (uint32_t j = instance ? 0 : b->num_instance_params; j < (instance ? b->num_instance_params : b->num_params);
         ++j) {
      if (strcmp(b->param_opvar[j].name[0], name) != 0) continue;
      int ok = 1;
      const uint32_t flags = instance ? ACCESS_FLAG_INSTANCE : ACCESS_FLAG_READ;
      const double u = read_value(&dev[0], &a->param_opvar[i], i, flags, &ok),
                   v = read_value(&dev[1], &b->param_opvar[j], j, flags, &ok);
      if (ok) same(TP, u, v, 1e-15 * fabs(u), "%s parameter %s", instance ? "instance" : "model", name);
      break;
    }
  }
}

/* One point: x[w] holds the start of both devices' unknowns, the kept ones set. */
static int one_point(int k, double* x[2], double* q0[2], int have_q0, double time) {
  static cplx Y[2][MAXN * MAXN], T[2][MAXN * MAXSRC];
  static double cur[2][MAXN], cond[2][MAXN], N[2][MAXN * MAXN];
  const double dt = 1e-9;
  int solved[2];
  for (int w = 0; w < 2; ++w) {
    solved[w] = newton(&dev[w], x[w], NULL, 0, CALC_DC, 0);
    if (w == 0 && solved[0]) /* the same start for the other: the nets both have */
      for (int i = 0; i < dev[0].num_others; ++i)
        for (int j = 0; j < dev[1].num_others; ++j)
          if (strcmp(dev[0].names[dev[0].others[i]], dev[1].names[dev[1].others[j]]) == 0)
            x[1][dev[1].others[j]] = x[0][dev[0].others[i]];
  }
  for (int w = 0; w < 2; ++w)
    if (!solved[w] && (++unsolved[w] <= 3 || verbose))
      printf("  not solved by %s: %s\n", solved[!w] ? dev[w].path : "either", where);
  if (!solved[0] || !solved[1]) return 0;
  if (tallies[TO].compared < 500000) compare_opvars();
  for (int w = 0; w < 2; ++w) {
    if (!evaluate(&dev[w], x[w], CALC_AC, 0)) return ++unsolved[w], 0;
    const int width = (int)dev[w].n + 1;
    for (int i = 0; i < k; ++i) {
      cur[w][i] = dev[w].f[dev[w].kept[i]];
      cond[w][i] = 0;
      for (int j = 1; j < width; ++j)
        cond[w][i] += fabs(dev[w].G[dev[w].kept[i] * width + j]) * fmax(fabs(x[w][j]), 0.03);
    }
  }
  int lost[2] = {0, 0}; /* a card the model divides by zero for */
  for (int w = 0; w < 2; ++w)
    for (int i = 0; i < k; ++i) lost[w] |= isnan(cur[w][i]);
  if (lost[0] && lost[1]) {
    ++unsolved[0], ++unsolved[1];
    if (verbose) printf("  NaN in either: %s\n", where);
    return 0;
  }
  for (int i = 0; i < k; ++i)
    if (!held[i])
      same(TI, cur[0][i], cur[1][i], 1e-20 + 4e-14 * fmax(cond[0][i], cond[1][i]), "current of %s", kept_name(i));
  static const double freq[] = {1e3, 1e9, 1e6};
  const uint32_t sources[2] = {dev[0].d->num_noise_src, dev[1].d->num_noise_src};
  const int noise = sources[0] && sources[1] && sources[0] < MAXSRC && sources[1] < MAXSRC;
  int bad = 0, judged = 0;
again:
  quiet = !judged; /* first: is there a difference, and is it a wrong Jacobian of one of them? */
  for (int fr = 0; fr < 3; ++fr) {
    const double omega = 2 * M_PI * freq[fr];
    int ok = 1;
    for (int w = 0; w < 2; ++w) ok = ok && reduce(&dev[w], k, CMPLX(0, omega), Y[w], noise ? T[w] : NULL);
    if (!ok) break;
    for (int i = 0; fr < 2 && i < k; ++i) {
      double big_g = 0, big_b = 0,
             raw = 0; /* the largest conductance and susceptance of the row; the largest element it is made from */
      for (int w = 0; w < 2; ++w)
        for (uint32_t j = 1; j <= dev[w].n; ++j)
          raw = fmax(raw, fabs(dev[w].G[(uint32_t)dev[w].kept[i] * (dev[w].n + 1) + j]) * (dev[w].num_others != 0));
      for (int w = 0; w < 2; ++w)
        for (int j = 0; j < k; ++j)
          big_g = fmax(big_g, fabs(creal(Y[w][i * k + j]))), big_b = fmax(big_b, fabs(cimag(Y[w][i * k + j])));
      for (int j = 0; j < k && !held[i]; ++j) {
        if (held[j]) continue;
        const cplx a = Y[0][i * k + j], b = Y[1][i * k + j];
        bad |= !same(TY, creal(a), creal(b), 3e-20 + 1e-11 * big_g + 1e-13 * big_b + 4e-15 * raw,
                     "conductance (%s, %s) at %g Hz", kept_name(i), kept_name(j), freq[fr]);
        bad |=
            !same(TY, cimag(a) / omega, cimag(b) / omega, 1e-24 + (1e-11 * big_b + 1e-13 * big_g + 4e-15 * raw) / omega,
                  "capacitance (%s, %s) at %g Hz", kept_name(i), kept_name(j), freq[fr]);
      }
    }
    if (!noise || quiet) continue;
    for (int w = 0; w < 2; ++w) {
      const int src = (int)sources[w];
      memset(dev[w].noise, 0, 8 * (size_t)src);
      dev[w].d->load_noise(dev[w].inst, dev[w].model, freq[fr], dev[w].noise);
      for (int i = 0; i < k; ++i)
        for (int j = 0; j <= i; ++j) {
          double s = 0;
          for (int u = 0; u < src; ++u) s += fabs(dev[w].noise[u]) * creal(T[w][i * src + u] * conj(T[w][j * src + u]));
          N[w][i * k + j] = s;
        }
    }
    for (int i = 0; i < k; ++i)
      for (int j = 0; j <= i; ++j)
        if (!held[i] && !held[j])
          same(TN, N[0][i * k + j], N[1][i * k + j], 1e-40 + 1e-10 * sqrt(fabs(N[0][i * k + i] * N[0][j * k + j])),
               "noise (%s, %s) at %g Hz", kept_name(i), kept_name(j), freq[fr]);
  }
  quiet = 0;
  if (!judged) {
    judged = 1;
    int wrong = -1;
    if (bad) {
      double off[2];
      for (int w = 0; w < 2; ++w) off[w] = self_check(&dev[w], x[w], verbose || shown < 40);
      if (off[0] > 1e-7 && off[1] < 0.1 * off[0]) wrong = 0;
      if (off[1] > 1e-7 && off[0] < 0.1 * off[1]) wrong = 1;
      for (int w = 0; w < 2; ++w) evaluate(&dev[w], x[w], CALC_AC, 0);
      if (wrong >= 0 && ++flawed[wrong] <= 3)
        printf("  the Jacobian of %s contradicts its own residual (%.1e of the row): %s\n", dev[wrong].path, off[wrong],
               where);
    }
    bad = 0;
    if (wrong < 0) goto again;
  }
  /* a step in time from the previous point */
  if (have_q0) {
    int ok = 1;
    for (int w = 0; w < 2 && ok; ++w) {
      const int width = (int)dev[w].n + 1;
      double* y = malloc(8 * (size_t)width);
      memcpy(y, x[w], 8 * (size_t)width);
      ok = newton(&dev[w], y, q0[w], dt, CALC_TRAN, time);
      for (int i = 0; ok && i < k; ++i) {
        const int r = dev[w].kept[i];
        cur[w][i] = dev[w].f[r] + (dev[w].q[r] - q0[w][r]) / dt;
        cond[w][i] = (fabs(dev[w].q[r]) + fabs(q0[w][r])) / dt;
        for (int j = 1; j < width; ++j)
          cond[w][i] += (fabs(dev[w].G[r * width + j]) + fabs(dev[w].C[r * width + j]) / dt) * fmax(fabs(y[j]), 0.03);
      }
      free(y);
    }
    for (int i = 0; ok && i < k; ++i)
      if (!held[i])
        same(TT, cur[0][i], cur[1][i], 1e-20 + 4e-13 * fmax(cond[0][i], cond[1][i]), "transient current of %s",
             kept_name(i));
  }
  for (int w = 0; w < 2; ++w) { /* the static point's charges start the next step */
    evaluate(&dev[w], x[w], CALC_AC, 0);
    memcpy(q0[w], dev[w].q, 8 * (size_t)(dev[w].n + 1));
  }
  return 1;
}

static double heat; /* --heat: what a thermal node has while timing */
static int temperature_like(int i) {
  const char* name = kept_name(i);
  return strcasestr(name, "temp") || strcasecmp(name, "dt") == 0 || strcasecmp(name, "t") == 0 ||
         strcasecmp(name, "tnode") == 0;
}

/* Newton iterates with limiting: the right-hand side a SPICE simulator loads, and the convergence flag. */
static void limited_walk(int k, double span) {
  double *x[2], base[MAXN];
  for (int w = 0; w < 2; ++w) x[w] = calloc(dev[w].n + 1, 8), memset(dev[w].state, 0, 8 * dev[w].d->num_states);
  for (int i = 0; i < k; ++i) base[i] = temperature_like(i) ? 0 : random_in(-span, span);
  int ok = 1;
  for (int it = 0; it < 12 && ok; ++it) {
    for (int i = 0; i < k; ++i) {
      const double v = base[i] * (1 + (drand48() - 0.5) * 4 * pow(0.6, it));
      for (int w = 0; w < 2; ++w) x[w][dev[w].kept[i]] = v;
    }
    for (int w = 0; w < 2 && ok; ++w) {
      ok = evaluate(&dev[w], x[w], CALC_DC | CALC_RESIST_LIM_RHS | ENABLE_LIM | (it ? 0u : INIT_LIM), 0);
      if (ok)
        dev[w].d->load_spice_rhs_dc(dev[w].inst, dev[w].model, dev[w].q, x[w]); /* q is 0 after a static evaluation */
    }
    if (!ok) break;
    snprintf(where, sizeof where, "limited iterate %d", it);
    for (int i = 0; i < k; ++i) {
      double size = 0;
      for (uint32_t j = 1; j <= dev[0].n; ++j) size += fabs(dev[0].G[(uint32_t)dev[0].kept[i] * (dev[0].n + 1) + j]);
      same(TL, dev[0].q[dev[0].kept[i]], dev[1].q[dev[1].kept[i]], 1e-20 + 1e-12 * size * (1 + span),
           "right-hand side of %s", kept_name(i));
    }
    same(TL, dev[0].ret & EVAL_RET_FLAG_LIM, dev[1].ret & EVAL_RET_FLAG_LIM, 0, "limiting flag");
  }
  for (int w = 0; w < 2; ++w) free(x[w]), memset(dev[w].state, 0, 8 * dev[w].d->num_states);
}

static void compare_card(const card* model, const card* inst, double celsius, uint32_t connected, int count,
                         double span) {
  int ok[2];
  for (int w = 0; w < 2; ++w) ok[w] = set_up(&dev[w], model, inst, celsius, connected);
  if (!ok[0] || !ok[1]) {
    if (ok[0] == ok[1]) {
      ++refused_both;
      if (verbose) printf("  %s: refused by both\n", model->title);
      return;
    }
    if (++refused_one <= 6 || verbose) {
      const char* why = dev[ok[0] ? 1 : 0].last_log;
      printf("  %s: refused by %s only: %s\n", model->title, dev[ok[0] ? 1 : 0].path, why ? why : "(no message)");
    }
    return;
  }
  snprintf(where, sizeof where, "%s", model->title);
  compare_defaults();
  double *x[2], *q0[2];
  for (int w = 0; w < 2; ++w) x[w] = calloc(dev[w].n + 1, 8), q0[w] = calloc(dev[w].n + 1, 8);
  memset(held, 0, sizeof held);
  for (int off = 0; off < 2; ++off) { /* at 0 V and, where a device's matrix is singular there, off it */
    const int k = split(1);
    static cplx Y[MAXN * MAXN];
    for (int w = 0; w < 2; ++w)
      for (int i = 0; i < k; ++i) x[w][dev[w].kept[i]] = off ? 0.1 * (1 + i % 4) : 0;
    for (int w = 0; w < 2; ++w)
      if (newton(&dev[w], x[w], NULL, 0, CALC_DC, 0) && evaluate(&dev[w], x[w], CALC_AC, 0) &&
          reduce(&dev[w], k, 0, Y, NULL))
        for (int i = 0; i < k; ++i) held[i] |= cabs(Y[i * k + i]) >= 1e10;
  }
  for (int mode = 0; mode < 2; ++mode) { /* 0: the terminals are kept, 1: all common nets */
    const int k = split(mode == 0), all = dev[0].num_others + dev[1].num_others == 0;
    if (mode == 0 || k > (int)dev[0].connected) {
      int have_q0 = 0;
      for (int p = 0; p < (mode ? count / 3 + 1 : count); ++p) {
        double v[MAXN], mean = 0;
        const double s = p % 5 == 0 ? 0.03 * span : p % 5 == 1 ? 0.3 * span : span; /* near the origin, small, large */
        for (int i = 0; i < k; ++i) {
          if (temperature_like(i))
            v[i] = p ? random_in(0, 5) : 0;
          else if (i < (int)dev[0].connected)
            v[i] = p == 0 ? 0 : p % 4 ? random_in(-s, s) : drand48() < 0.5 ? 0 : s, mean += v[i] / dev[0].connected;
          else
            v[i] = mean + random_in(-0.1, 0.1) * s;
        }
        for (int i = 0; i < k; ++i)
          if (held[i]) v[i] = 0;
        size_t used = (size_t)snprintf(where, sizeof where, "%s, %g C,", model->title, celsius);
        for (int w = 0; w < 2; ++w) memset(x[w], 0, 8 * (size_t)(dev[w].n + 1));
        for (int i = 0; i < k; ++i) {
          for (int w = 0; w < 2; ++w) x[w][dev[w].kept[i]] = v[i];
          if (used < sizeof where)
            used += (size_t)snprintf(where + used, sizeof where - used, " %s=%.17g", kept_name(i), v[i]);
        }
        ++points;
        have_q0 = one_point(k, x, q0, have_q0, 1e-9 * (p + 1));
      }
    }
    if (mode == 1 && all && dev[0].d->num_states && dev[1].d->num_states)
      for (int r = 0; r < 20; ++r) limited_walk(k, span);
  }
  for (int w = 0; w < 2; ++w) free(x[w]), free(q0[w]);
}

static const char* at_values; /* --at: the potentials of the common nets, in their order */
static void describe(const card* model, const card* inst, uint32_t connected, double span) {
  for (int w = 0; w < 2; ++w)
    if (!set_up(&dev[w], model, inst, 27, connected))
      die("%s refuses the card: %s", dev[w].path, dev[w].last_log ? dev[w].last_log : "");
  const int k = split(1);
  double v[MAXN];
  for (int i = 0; i < k; ++i) v[i] = at_values ? 0 : random_in(-span, span);
  if (at_values)
    for (int i = 0; i < k && *at_values; ++i) {
      char* end;
      v[i] = strtod(at_values, &end);
      at_values = *end ? end + 1 : end;
    }
  for (int w = 0; w < 2; ++w) {
    const OsdiDescriptor* d = dev[w].d;
    printf("%s: %u terminals, %u nodes, %u unknowns, %u Jacobian entries, %u states, %u collapsible pairs\n",
           dev[w].path, d->num_terminals, d->num_nodes, dev[w].n, d->num_jacobian_entries, d->num_states,
           d->num_collapsible);
    double* x = calloc(dev[w].n + 1, 8);
    for (int i = 0; i < k; ++i) x[dev[w].kept[i]] = v[i];
    const int ok = newton(&dev[w], x, NULL, 0, CALC_DC, 0);
    evaluate(&dev[w], x, CALC_AC, 0);
    for (uint32_t i = 0; i < d->num_nodes; ++i) {
      const uint32_t u = dev[w].map[i];
      printf("  %-24s -> %-20s", d->nodes[i].name, u ? dev[w].names[u] : "ground");
      if (u && strcmp(dev[w].names[u], d->nodes[i].name) == 0)
        printf(" x %14.7g  f %14.7g  q %14.7g", x[u], dev[w].f[u], dev[w].q[u]);
      putchar('\n');
    }
    if (!ok) puts("  not solved");
    free(x);
  }
  if (verbose) { /* the op-vars both have and that differ */
    const OsdiDescriptor *a = dev[0].d, *b = dev[1].d;
    for (uint32_t i = a->num_params; i < a->num_params + a->num_opvars; ++i)
      for (uint32_t j = b->num_params; j < b->num_params + b->num_opvars; ++j) {
        if (strcmp(a->param_opvar[i].name[0], b->param_opvar[j].name[0]) != 0) continue;
        int have = 1;
        const double u = read_value(&dev[0], &a->param_opvar[i], i, ACCESS_FLAG_READ, &have),
                     t = read_value(&dev[1], &b->param_opvar[j], j, ACCESS_FLAG_READ, &have);
        if (have && !(fabs(u - t) <= 1e-9 * fmax(fabs(u), fabs(t))))
          printf("  op-var %-24s %.17g %.17g\n", a->param_opvar[i].name[0], u, t);
      }
  }
}

/* ---- time ----------------------------------------------------------------------------------------- */
static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}
static int ascending(const void* a, const void* b) {
  const double x = *(const double*)a, y = *(const double*)b;
  return x < y ? -1 : x > y;
}
static void circuit_timing(int count, const char* unlike, double* const* a, double* const* b, int num_places);
static void timing(const card* model, const card* inst, uint32_t connected, double span, const char* instances,
                   const char* unlike) {
  enum { ROUNDS = 400, SLICE = 20, PLACES = 8 };
  for (int w = 0; w < 2; ++w)
    if (!set_up(&dev[w], model, inst, 27, connected)) die("%s refuses the card", dev[w].path);
  const int k = split(1);
  double* x[2][PLACES];
  for (int w = 0; w < 2; ++w)
    for (int p = 0; p < PLACES; ++p) x[w][p] = calloc(dev[w].n + 1, 8);
  /* Only where both libraries have a solution: what Newton's method left of a failed one is a point no simulator
   * stays at, another one per library, and can be full of subnormal numbers (some 150 cycles an operation). */
  for (int p = 0, tries = 0; p < PLACES; ++tries) {
    double v[MAXN];
    int solved = 1;
    if (tries == 50 * PLACES) die("%s: no bias points that both libraries solve", dev[0].path);
    for (int i = 0; i < k; ++i) v[i] = temperature_like(i) ? heat : random_in(0, span);
    for (int w = 0; w < 2; ++w) {
      memset(x[w][p], 0, 8 * (dev[w].n + 1));
      for (int i = 0; i < k; ++i) x[w][p][dev[w].kept[i]] = v[i];
      solved &= newton(&dev[w], x[w][p], NULL, 0, CALC_DC, 0) != 0;
    }
    p += solved;
  }
  for (const char* at = instances; at && *at; at += strspn(at, ",")) {
    char* end;
    const long count = strtol(at, &end, 10);
    if (end == at || count < 1 || count > 1000000) die("--instances takes numbers separated by commas");
    circuit_timing((int)count, unlike, x[0], x[1], PLACES);
    at = end;
  }
  if (instances) return;
  for (int mode = 0; mode < 4;
       ++mode) { /* dc and tran, each with CALC_OP and CALC_NOISE (as ngspice always asks) and without */
    static double t[2][2][ROUNDS], ratio[ROUNDS];
    const int tran = mode & 1, extra = mode < 2;
    const uint32_t flags = CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_RESIST_LIM_RHS | ENABLE_LIM |
                           (extra ? CALC_OP | CALC_NOISE : 0u) |
                           (tran ? CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN | CALC_REACT_LIM_RHS | ANALYSIS_TRAN
                                 : ANALYSIS_DC | ANALYSIS_STATIC);
    for (int r = 0; r < ROUNDS; ++r) {
      for (int side = 0; side < 2; ++side) {
        const int w = (r + side) & 1;
        device* v = &dev[w];
        double spent[2] = {0, 0};
        for (int i = 0; i < SLICE; ++i) {
          double* at = x[w][(r + i) % PLACES];
          v->sim.info.prev_solve = at, v->sim.info.flags = flags, v->sim.info.abstime = tran ? 1e-9 * (r + 1) : 0;
          const double t0 = now();
          v->d->eval(v, v->inst, v->model, &v->sim.info);
          const double t1 = now();
          if (tran)
            v->d->load_jacobian_tran(v->inst, v->model, 1e9),
                v->d->load_spice_rhs_tran(v->inst, v->model, v->q, at, 1e9);
          else
            v->d->load_jacobian_resist(v->inst, v->model), v->d->load_spice_rhs_dc(v->inst, v->model, v->q, at);
          spent[0] += t1 - t0, spent[1] += now() - t1;
        }
        t[w][0][r] = spent[0] / SLICE, t[w][1][r] = spent[1] / SLICE;
      }
      ratio[r] = (t[1][0][r] + t[1][1][r]) / (t[0][0][r] + t[0][1][r]);
    }
    for (int w = 0; w < 2; ++w)
      for (int part = 0; part < 2; ++part) qsort(t[w][part], ROUNDS, 8, ascending);
    qsort(ratio, ROUNDS, 8, ascending);
    printf("time %-4s %-14s eval %9.1f %9.1f  load %7.1f %7.1f ns (p25)  median ratio B/A %.3f\n", tran ? "tran" : "dc",
           extra ? "op+noise" : "", t[0][0][ROUNDS / 4], t[1][0][ROUNDS / 4], t[0][1][ROUNDS / 4], t[1][1][ROUNDS / 4],
           ratio[ROUNDS / 2]);
  }
}

/* A circuit of `count` like or unlike instances per library. What a simulator allocates per instance (the instance, its
 * part of the matrix and of the vectors) is allocated per instance here. */
typedef struct {
  char **inst, **model;
  double *x, *rhs, *state;
  OsdiSimInfo info;
  double heap; /* bytes per instance that setup_instance allocated */
} circuit;
static double allocated(void) {
#ifdef __GLIBC__
  const struct mallinfo2 m = mallinfo2();
  return (double)(m.uordblks + m.hblkhd);
#else
  return 0;
#endif
}
static void differ_a_little(const device* v, char* model, int k) {
  const OsdiDescriptor* d = v->d;
  for (uint32_t i = 0; i < d->num_params; ++i) {
    if ((d->param_opvar[i].flags & PARA_TY_MASK) != PARA_TY_REAL || d->param_opvar[i].len) continue;
    if (strcmp(d->param_opvar[i].name[0], "$mfactor") == 0) continue;
    const double* now = d->access(NULL, model, i, 0); /* what setup_model left there: the default or the card's */
    if (!now || *now == 0 || *now == rint(*now) || !isfinite(*now)) continue;
    const double value = *now * (1 + 1e-6 * (k + 1));
    double* to = d->access(NULL, model, i, ACCESS_FLAG_SET);
    if (to) *to = value;
  }
}
static circuit make_circuit(device* v, int count, const char* unlike, double* const* places, int num_places) {
  const OsdiDescriptor* d = v->d;
  const size_t w = v->n + 1, states = d->num_states;
  const int own_models = unlike && strcmp(unlike, "card") == 0;
  circuit c = {calloc((size_t)count, sizeof(char*)),
               calloc((size_t)count, sizeof(char*)),
               zeroed(8 * (v->n * (size_t)count + 1)),
               zeroed(8 * (v->n * (size_t)count + 1)),
               zeroed(8 * (states * (size_t)count + 1)),
               v->sim.info,
               0};
  init_info init;
  for (int k = 0; k < count; ++k) {
    c.model[k] = v->model;
    if (own_models) {
      char* model = c.model[k] = zeroed(d->model_size);
      memcpy(model, v->model, d->model_size); /* the given values and flags */
      differ_a_little(v, model, k);
      memset(&init, 0, sizeof init);
      d->setup_model(v, model, &c.info.paras, &init.info);
    }
    char* inst = c.inst[k] = zeroed(d->instance_size);
    for (uint32_t i = 0; i < d->num_instance_params;
         ++i) { /* the instance parameters of the first instance, and what differs */
      const OsdiParamOpvar* p = &d->param_opvar[i];
      if ((p->flags & PARA_TY_MASK) != PARA_TY_REAL || p->len) continue;
      int differs = 0;
      const size_t len = strlen(p->name[0]);
      for (const char* at = unlike; at && !own_models && (at = strcasestr(at, p->name[0])); ++at)
        differs |= (at == unlike || at[-1] == ',') && (at[len] == ',' || !at[len]);
      if (!differs && !d->given_flag_instance(v->inst, i)) continue;
      const double* first = d->access(v->inst, v->model, i, ACCESS_FLAG_INSTANCE);
      const double value = first ? *first * (differs ? 1 + 1e-6 * (k + 1) : 1) : 0;
      double* to = d->access(inst, c.model[k], i, ACCESS_FLAG_SET | ACCESS_FLAG_INSTANCE);
      if (first && to) *to = value;
    }
    memset(&init, 0, sizeof init);
    const double before = allocated();
    d->setup_instance(v, inst, c.model[k], 300.15, v->connected, &c.info.paras, &init.info);
    c.heap += (allocated() - before) / count;
    if ((init.info.flags & EVAL_RET_FLAG_FATAL) || init.info.num_errors)
      die("%s: setup_instance refuses instance %d", v->path, k);
    double *G = zeroed(8 * w * w), *C = zeroed(8 * w * w);
    uint32_t* mapping = (uint32_t*)(inst + d->node_mapping_offset);
    for (uint32_t i = 0; i < d->num_nodes; ++i) mapping[i] = v->map[i] ? (uint32_t)(v->n * (size_t)k) + v->map[i] : 0;
    double** ptr = (double**)(inst + d->jacobian_ptr_resist_offset);
    for (uint32_t e = 0; e < d->num_jacobian_entries; ++e) {
      const OsdiJacobianEntry* j = &d->jacobian_entries[e];
      const size_t at = v->map[j->nodes.node_1] * w + v->map[j->nodes.node_2];
      ptr[e] = &G[at];
      if (j->react_ptr_off != OSDI_NO_OFFSET) *(double**)(inst + j->react_ptr_off) = &C[at];
    }
    uint32_t* state = (uint32_t*)(inst + d->state_idx_off);
    for (uint32_t i = 0; i < states; ++i) state[i] = (uint32_t)(states * (size_t)k) + i;
    for (uint32_t i = 1; i <= v->n; ++i) c.x[v->n * (size_t)k + i] = places[k % num_places][i];
  }
  c.info.prev_solve = c.x, c.info.prev_state = c.info.next_state = c.state;
  return c;
}
static void circuit_timing(int count, const char* unlike, double* const* a, double* const* b, int num_places) {
  enum { ROUNDS = 600 };
  static double t[2][ROUNDS], ratio[ROUNDS];
  circuit c[2] = {make_circuit(&dev[0], count, unlike, a, num_places),
                  make_circuit(&dev[1], count, unlike, b, num_places)};
  printf("circuit %5d %-9s bytes held per instance: %u + %.0f and %u + %.0f\n", count, unlike ? unlike : "alike",
         dev[0].d->instance_size, c[0].heap, dev[1].d->instance_size, c[1].heap);
  const int slice = count < 64 ? count : 64, repeat = count < 8 ? 8 : 1;
  for (int mode = 0; mode < 4; ++mode) {
    const int tran = mode & 1, extra = mode < 2;
    const uint32_t flags = CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_RESIST_LIM_RHS | ENABLE_LIM |
                           (extra ? CALC_OP | CALC_NOISE : 0u) |
                           (tran ? CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN | CALC_REACT_LIM_RHS | ANALYSIS_TRAN
                                 : ANALYSIS_DC | ANALYSIS_STATIC);
    int at = 0, passes = 0;
    for (int r = 0; r < ROUNDS; ++r) {
      for (int side = 0; side < 2; ++side) {
        const int w = (r + side) & 1;
        const OsdiDescriptor* d = dev[w].d;
        c[w].info.flags = flags, c[w].info.abstime = tran ? 1e-9 * (1 + passes / 4) : 0;
        const double t0 = now();
        for (int again = 0; again < repeat; ++again)
          for (int k = at; k < at + slice; ++k) {
            char *inst = c[w].inst[k], *model = c[w].model[k];
            d->eval(&dev[w], inst, model, &c[w].info);
            if (tran)
              d->load_jacobian_tran(inst, model, 1e9), d->load_spice_rhs_tran(inst, model, c[w].rhs, c[w].x, 1e9);
            else
              d->load_jacobian_resist(inst, model), d->load_spice_rhs_dc(inst, model, c[w].rhs, c[w].x);
          }
        t[w][r] = (now() - t0) / (slice * repeat);
      }
      ratio[r] = t[1][r] / t[0][r];
      at += slice;
      if (at + slice > count) at = 0, ++passes;
    }
    for (int w = 0; w < 2; ++w) qsort(t[w], ROUNDS, 8, ascending);
    qsort(ratio, ROUNDS, 8, ascending);
    printf("circuit %5d %-9s %-4s %-8s p10 %9.1f %9.1f  p50 %9.1f %9.1f ns  median ratio B/A %.3f\n", count,
           unlike ? unlike : "alike", tran ? "tran" : "dc", extra ? "op+noise" : "", t[0][ROUNDS / 10],
           t[1][ROUNDS / 10], t[0][ROUNDS / 2], t[1][ROUNDS / 2], ratio[ROUNDS / 2]);
    fflush(stdout);
  }
}

int main(int argc, char** argv) {
  static card cards[32], over, inst, c;
  int num_cards = 0, count = 200, vary = 0, switches = 0, time_it = 0, tell = 0, num_temps = 1, libs = 0;
  long seed = 1;
  double span = 1.2, temps[16] = {27};
  uint32_t connected = UINT32_MAX;
  const char *module = NULL, *instances = NULL, *unlike = NULL, *lib[2];
  for (int i = 1; i < argc; ++i) {
    const char* a = argv[i];
#define VALUE (++i < argc ? argv[i] : (die("%s needs a value", a), ""))
    if (strcmp(a, "--module") == 0)
      module = VALUE;
    else if (strcmp(a, "--card") == 0) {
      if (num_cards == 32) die("too many cards");
      read_card(&cards[num_cards++], VALUE);
    } else if (strcmp(a, "--set") == 0)
      parse_settings(&over, VALUE);
    else if (strcmp(a, "--inst") == 0)
      parse_settings(&inst, VALUE);
    else if (strcmp(a, "--points") == 0)
      count = atoi(VALUE);
    else if (strcmp(a, "--seed") == 0)
      seed = atol(VALUE);
    else if (strcmp(a, "--span") == 0)
      span = atof(VALUE);
    else if (strcmp(a, "--rtol") == 0)
      rtol = atof(VALUE);
    else if (strcmp(a, "--vary") == 0)
      vary = atoi(VALUE);
    else if (strcmp(a, "--switches") == 0)
      switches = 1;
    else if (strcmp(a, "--connect") == 0)
      connected = (uint32_t)atoi(VALUE);
    else if (strcmp(a, "--time") == 0)
      time_it = 1;
    else if (strcmp(a, "--instances") == 0)
      instances = VALUE;
    else if (strcmp(a, "--unlike") == 0)
      unlike = VALUE;
    else if (strcmp(a, "--heat") == 0)
      heat = atof(VALUE);
    else if (strcmp(a, "--describe") == 0)
      tell = 1;
    else if (strcmp(a, "--at") == 0)
      at_values = VALUE, tell = 1;
    else if (strcmp(a, "--verbose") == 0)
      verbose = 1;
    else if (strcmp(a, "--temps") == 0) {
      num_temps = 0;
      for (const char* p = VALUE; *p && num_temps < 16;) {
        char* end;
        temps[num_temps++] = strtod(p, &end);
        if (p == end) die("--temps takes numbers separated by commas");
        p = *end == ',' ? end + 1 : end;
      }
    } else if (libs < 2 && a[0] != '-')
      lib[libs++] = a;
    else
      die("unknown argument %s (the head of tools/osdi_compare.c lists them)", a);
  }
  if (libs != 2) die("usage: osdi_compare [options] A.osdi B.osdi");
  for (int w = 0; w < 2; ++w) open_library(&dev[w], lib[w], module);
  if (dev[0].d->num_terminals != dev[1].d->num_terminals)
    die("%u and %u terminals", dev[0].d->num_terminals, dev[1].d->num_terminals);
  if (num_cards == 0) snprintf(cards[num_cards++].title, sizeof cards[0].title, "defaults");
  for (int n = 0; n < num_cards; ++n)
    for (int i = 0; i < over.n; ++i) put(&cards[n], over.s[i].name, over.s[i].text);
  srand48(seed);
  if (tell) return describe(&cards[0], &inst, connected, span), 0;
  if (time_it) return timing(&cards[0], &inst, connected, span, instances, unlike), 0;
  for (int n = 0; n < num_cards; ++n)
    for (int t = 0; t < num_temps; ++t) compare_card(&cards[n], &inst, temps[t], connected, count, span);
  printf("unknowns %u and %u, states %u and %u, noise sources %u and %u, op-vars %u and %u\n", dev[0].n, dev[1].n,
         dev[0].d->num_states, dev[1].d->num_states, dev[0].d->num_noise_src, dev[1].d->num_noise_src,
         dev[0].d->num_opvars, dev[1].d->num_opvars);
  if (unknown_params) printf("%d settings name no parameter of a library\n", unknown_params);
  for (int n = 0; n < vary; ++n) {
    c = cards[n % num_cards];
    snprintf(c.title, sizeof c.title, "%.100s varied %d (seed %ld)", cards[n % num_cards].title, n, seed);
    for (int i = 0; i < c.n; ++i) {
      const int id = find_param(dev[0].d, c.s[i].name, 0);
      if (id < 0 || (dev[0].d->param_opvar[id].flags & PARA_TY_MASK) != PARA_TY_REAL) continue;
      const double v = number(c.s[i].text);
      if (v == rint(v) && fabs(v) < 5) continue; /* a selector, a sign, an exponent */
      snprintf(c.s[i].text, sizeof c.s[i].text, "%.17g", v * random_in(0.8, 1.25));
    }
    compare_card(&c, &inst, temps[n % num_temps], connected, count / 10 + 6, span);
  }
  for (uint32_t i = 0; switches && i < dev[0].d->num_params; ++i) {
    const OsdiParamOpvar* p = &dev[0].d->param_opvar[i];
    if ((p->flags & PARA_TY_MASK) != PARA_TY_INT || p->len || find_param(dev[0].d, p->name[0], 0) != (int)i) continue;
    for (int v = 0; v < 4; ++v) {
      char text[16];
      c = cards[0];
      snprintf(c.title, sizeof c.title, "%.60s with %.60s=%d", cards[0].title, p->name[0], v);
      snprintf(text, sizeof text, "%d", v);
      put(&c, p->name[0], text);
      compare_card(&c, &inst, 27, connected, 12, span);
    }
  }
  long differ = refused_one + flawed[0] + flawed[1];
  for (int i = 0; i < KINDS; ++i) differ += tallies[i].differ;
  printf("points %ld, unsolved %ld %ld, cards refused by both %ld, by one %ld\n", points, unsolved[0], unsolved[1],
         refused_both, refused_one);
  printf("wrong Jacobian %ld %ld\n", flawed[0], flawed[1]);
  for (int i = 0; i < KINDS; ++i)
    if (tallies[i].compared)
      printf("%s compared %ld differ %ld worst %.2g\n", tallies[i].what, tallies[i].compared, tallies[i].differ,
             tallies[i].worst);
  return differ != 0;
}
