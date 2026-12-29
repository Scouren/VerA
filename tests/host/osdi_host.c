/* vamsc-osdi-host: a minimal OSDI 0.4 host. It loads a library built by
 * `vamsc --emit=osdi` with dlopen and drives one device the way a circuit simulator
 * does, with nothing but the OSDI interface (runtime/osdi_0_4.h):
 *
 *   1. read the exported symbols and the descriptor; check the descriptor's own rules
 *   2. allocate a model and an instance (zero-filled, 16-byte aligned)
 *   3. write parameters through access()
 *   4. setup_model, setup_instance (temperature, connected terminals)
 *   5. write the node mapping (ground is unknown 0, node i is unknown i + 1)
 *   6. hand out one matrix slot per Jacobian entry: resistive pointers at
 *      jacobian_ptr_resist_offset, reactive ones at each entry's react_ptr_off
 *   7. eval at the given node voltages
 *   8. load_residual_resist / _react into right-hand-side vectors and
 *      load_jacobian_resist / _react into dense matrices, and print them
 *
 * and then checks the rest of the interface against what step 8 produced: the transient
 * Jacobian, write_jacobian_array_*, the SPICE right-hand side, the limiting right-hand
 * sides, the given flags, parameter read-back, a resistive-only eval, and the Jacobian
 * against central differences of the residuals.
 *
 *   vamsc-osdi-host LIB [options] [name=value]...
 *     name=value        a node voltage, or a model parameter (set on the model card)
 *     inst.name=value   an instance parameter (inst.$mfactor=2 for the multiplicity)
 *     --device NAME     which descriptor (default: the first)
 *     --describe        print the descriptor's tables and stop
 *     --raw             results as `R node value`, `Q node value`, `JR row col value`,
 *                       `JQ row col value` lines (for the test runner)
 *     --temperature T   kelvin (default 300.15)
 *     --terminals N     how many terminals are connected (default: all)
 *     --flags N         OsdiSimInfo.flags of the eval (default: every CALC_* flag, DC)
 *     --no-fd           skip the finite-difference check (a point on a kink)
 *     --limit N         then N Newton iterates of the device alone with limiting: INIT_LIM
 *                       first, ENABLE_LIM after it; the library's OSDI_LIM_TABLE gets this
 *                       host's own pnjlim (which counts its calls); prints the limited
 *                       residuals and the limiting right-hand sides, and checks that
 *                       load_spice_rhs_dc is J x - I + lim_rhs
 *     --noise F         then the noise densities load_noise gives at F Hz
 * After a successful eval (not --raw) the host also prints the collapsed pairs and the
 * op-vars (read through access()), when the device has them.
 *
 * Exit status: 0 fine, 1 a check failed, 2 usage or load error, 3 a setup call
 * reported an error (what it reported is printed), 4 eval reported a fatal error.
 *
 * This is test equipment for vamsc, not a simulator. It shows that a library is self-consistent
 * and follows the interface as documented in runtime/osdi_0_4.h; that ngspice agrees is shown by
 * tools/osdi_ac.py and tools/real_models.py.
 */
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../runtime/osdi_0_4.h"

static int failures = 0, checks = 0, raw = 0;

static void check(int ok, const char* what) {
  ++checks;
  if (ok) return;
  ++failures;
  fprintf(raw ? stderr : stdout, "CHECK FAILED: %s\n", what);
}

/* Two values that should be the same number computed two ways. `scale`: the size of
 * the numbers involved (so that a difference of sums is judged against its terms). */
static int close_to(double a, double b, double scale, double tolerance) {
  if (isnan(a) || isnan(b)) return isnan(a) && isnan(b);
  if (isinf(a) || isinf(b)) return a == b;
  double m = fabs(a) > fabs(b) ? fabs(a) : fabs(b);
  if (scale > m) m = scale;
  return fabs(a - b) <= tolerance * m;
}

/* Everything the host allocates is released when it exits, whichever way it exits (the
 * sanitizer builds of vamsc run this program under a leak checker). */
static void* owned[256];
static int num_owned = 0;
static void release_all(void) {
  while (num_owned > 0) free(owned[--num_owned]);
}
static void* keep(void* p) {
  if (!p || num_owned == (int)(sizeof owned / sizeof owned[0])) {
    fprintf(stderr, "out of memory\n");
    exit(2);
  }
  if (num_owned == 0) atexit(release_all);
  return owned[num_owned++] = p;
}
/* A model or instance: zero-filled and aligned to 16, as a simulator allocates them. */
static void* blob(uint32_t size) {
  void* p = NULL;
  size_t bytes = size ? size : 16;
  if (posix_memalign(&p, 16, bytes) != 0) p = NULL;
  keep(p);
  memset(p, 0, bytes);
  return p;
}
static void* xcalloc(size_t n, size_t size) {
  return keep(calloc(n ? n : 1, size));
}

static void print_real(double v) {
  char buf[40];
  if (isnan(v)) {
    fputs("nan", stdout);
    return;
  }
  if (isinf(v)) {
    fputs(v < 0 ? "-inf" : "inf", stdout);
    return;
  }
  for (int precision = 1; precision <= 17; ++precision) {
    snprintf(buf, sizeof buf, "%.*g", precision, v);
    if (strtod(buf, NULL) == v) break;
  }
  fputs(buf, stdout);
}

/* The simulator's logger: the library calls it through its exported osdi_log pointer. */
static void host_log(void* handle, const char* msg, uint32_t lvl) {
  const char* level = lvl == LOG_LVL_FATAL  ? "fatal"
                      : lvl == LOG_LVL_ERR  ? "error"
                      : lvl == LOG_LVL_WARN ? "warning"
                                            : "info";
  (void)handle;
  fprintf(raw ? stderr : stdout, "  log[%s]: %s", level, msg);
  size_t n = strlen(msg);
  if (n == 0 || msg[n - 1] != '\n') fputc('\n', raw ? stderr : stdout);
}

static const char* type_name(uint32_t flags) {
  switch (flags & PARA_TY_MASK) {
    case PARA_TY_REAL: return "real";
    case PARA_TY_INT: return "integer";
    case PARA_TY_STR: return "string";
  }
  return "?";
}

/* The rules a descriptor must satisfy (the report on VerA, section 2.1). */
static void check_descriptor(const OsdiDescriptor* d) {
  uint32_t size = d->instance_size, resist = 0, react = 0;
  check(d->num_terminals <= d->num_nodes, "num_terminals <= num_nodes");
  check(d->num_instance_params <= d->num_params, "num_instance_params <= num_params");
  check(d->instance_size % 16 == 0 && d->model_size % 16 == 0, "blob sizes are multiples of 16");
  check((uint64_t)d->node_mapping_offset + 4ull * d->num_nodes <= size, "node_mapping lies inside the instance");
  check((uint64_t)d->jacobian_ptr_resist_offset + sizeof(double*) * (uint64_t)d->num_jacobian_entries <= size,
        "the Jacobian pointers lie inside the instance");
  check((uint64_t)d->collapsed_offset + (d->num_collapsible ? d->num_collapsible : 1) <= size,
        "the collapsed flags lie inside the instance");
  check((uint64_t)d->state_idx_off + 4ull * (d->num_states ? d->num_states : 1) <= size,
        "state_idx lies inside the instance");
  check(d->bound_step_offset == OSDI_NO_OFFSET || (uint64_t)d->bound_step_offset + 8 <= size,
        "bound_step lies inside the instance");
  for (uint32_t i = 0; i < d->num_nodes; ++i) {
    const OsdiNode* n = &d->nodes[i];
    check(n->name && n->units && n->residual_units, "a node has a name and units");
    check((uint64_t)n->resist_residual_off + 8 <= size, "a resistive residual lies inside the instance");
    check(n->react_residual_off == OSDI_NO_OFFSET || (uint64_t)n->react_residual_off + 8 <= size,
          "a reactive residual lies inside the instance");
    check(n->resist_limit_rhs_off == OSDI_NO_OFFSET || (uint64_t)n->resist_limit_rhs_off + 8 <= size,
          "a resistive limit rhs lies inside the instance");
    check(n->react_limit_rhs_off == OSDI_NO_OFFSET || (uint64_t)n->react_limit_rhs_off + 8 <= size,
          "a reactive limit rhs lies inside the instance");
  }
  for (uint32_t k = 0; k < d->num_jacobian_entries; ++k) {
    const OsdiJacobianEntry* e = &d->jacobian_entries[k];
    check(e->nodes.node_1 < d->num_nodes && e->nodes.node_2 < d->num_nodes,
          "a Jacobian entry names nodes of the device");
    check((e->flags & (JACOBIAN_ENTRY_RESIST | JACOBIAN_ENTRY_REACT)) != 0,
          "a Jacobian entry has a resistive or a reactive part");
    check(((e->flags & JACOBIAN_ENTRY_REACT) != 0) == (e->react_ptr_off != OSDI_NO_OFFSET),
          "an entry has a reactive pointer exactly when it has a reactive part");
    check(e->react_ptr_off == OSDI_NO_OFFSET || (uint64_t)e->react_ptr_off + sizeof(double*) <= size,
          "a reactive pointer lies inside the instance");
    resist += (e->flags & JACOBIAN_ENTRY_RESIST) != 0;
    react += (e->flags & JACOBIAN_ENTRY_REACT) != 0;
    for (uint32_t j = 0; j < k; ++j)
      check(d->jacobian_entries[j].nodes.node_1 != e->nodes.node_1 ||
                d->jacobian_entries[j].nodes.node_2 != e->nodes.node_2,
            "no (row, column) pair is listed twice");
  }
  check(resist == d->num_resistive_jacobian_entries,
        "num_resistive_jacobian_entries counts the entries with a resistive part");
  check(react == d->num_reactive_jacobian_entries,
        "num_reactive_jacobian_entries counts the entries with a reactive part");
  for (uint32_t k = 0; k < d->num_collapsible; ++k)
    check(d->collapsible[k].node_2 == OSDI_NO_OFFSET || d->collapsible[k].node_2 < d->collapsible[k].node_1,
          "a collapsible pair merges into ground or into an earlier node");
  for (uint32_t i = 0; i < d->num_params + d->num_opvars; ++i) {
    const OsdiParamOpvar* p = &d->param_opvar[i];
    check(p->name && p->name[0] && p->description && p->units, "a parameter has a name, a description and units");
    if (i < d->num_params)
      check(((p->flags & PARA_KIND_MASK) == PARA_KIND_INST) == (i < d->num_instance_params),
            "the instance parameters come first");
  }
  check(d->access && d->setup_model && d->setup_instance && d->eval && d->load_noise && d->load_residual_resist &&
            d->load_residual_react && d->load_limit_rhs_resist && d->load_limit_rhs_react && d->load_spice_rhs_dc &&
            d->load_spice_rhs_tran && d->load_jacobian_resist && d->load_jacobian_react && d->load_jacobian_tran,
        "every OSDI 0.3 callback is present");
  check(
      d->given_flag_model && d->given_flag_instance && d->write_jacobian_array_resist && d->write_jacobian_array_react,
      "the OSDI 0.4 callbacks vamsc implements are present");
}

static void describe(const OsdiDescriptor* d) {
  printf("device %s\n", d->name);
  printf("  nodes: %u, of which terminals: %u\n", d->num_nodes, d->num_terminals);
  for (uint32_t i = 0; i < d->num_nodes; ++i) {
    const OsdiNode* n = &d->nodes[i];
    printf("    %u %s  units %s  residual %s  %s%s%s\n", i, n->name, n->units, n->residual_units,
           i < d->num_terminals ? "terminal" : "internal", n->is_flow ? "  flow" : "",
           n->react_residual_off == OSDI_NO_OFFSET ? "" : "  charge");
  }
  printf("  Jacobian entries: %u (%u resistive, %u reactive)\n", d->num_jacobian_entries,
         d->num_resistive_jacobian_entries, d->num_reactive_jacobian_entries);
  for (uint32_t k = 0; k < d->num_jacobian_entries; ++k) {
    const OsdiJacobianEntry* e = &d->jacobian_entries[k];
    printf("    (%s, %s) %s%s  flags %u\n", d->nodes[e->nodes.node_1].name, d->nodes[e->nodes.node_2].name,
           (e->flags & JACOBIAN_ENTRY_RESIST) ? " resist" : "", (e->flags & JACOBIAN_ENTRY_REACT) ? " react" : "",
           e->flags);
  }
  printf("  parameters: %u, of which instance parameters: %u; op-vars: %u\n", d->num_params, d->num_instance_params,
         d->num_opvars);
  for (uint32_t i = 0; i < d->num_params + d->num_opvars; ++i) {
    const OsdiParamOpvar* p = &d->param_opvar[i];
    printf("    %u %s  %s  %s%s%s\n", i, p->name[0], type_name(p->flags),
           i < d->num_instance_params ? "instance"
           : i < d->num_params        ? "model"
                                      : "opvar",
           p->description[0] ? "  " : "", p->description);
  }
  printf("  collapsible pairs: %u, noise sources: %u, states: %u, step bound: %s\n", d->num_collapsible,
         d->num_noise_src, d->num_states, d->bound_step_offset == OSDI_NO_OFFSET ? "none" : "yes");
  printf("  instance: %u bytes, model: %u bytes\n", d->instance_size, d->model_size);
}

/* Prints what a setup call reported; returns non-zero if it reported anything. */
static int report_init(const OsdiDescriptor* d, const char* call, OsdiInitInfo* info) {
  int bad = info->flags != 0 || info->num_errors != 0;
  if (!bad) return 0;
  FILE* out = raw ? stderr : stdout;
  fprintf(out, "%s reported: flags %u%s, %u error(s)\n", call, info->flags,
          (info->flags & EVAL_RET_FLAG_FATAL) ? " (fatal)" : "", info->num_errors);
  for (uint32_t i = 0; i < info->num_errors; ++i) {
    const OsdiInitError* e = &info->errors[i];
    if (e->code == INIT_ERR_OUT_OF_BOUNDS && e->parameter_id < d->num_params)
      fprintf(out, "  parameter %u `%s` (%s) is out of bounds\n", e->parameter_id,
              d->param_opvar[e->parameter_id].name[0], e->parameter_id < d->num_instance_params ? "instance" : "model");
    else
      fprintf(out, "  error code %u, parameter %u\n", e->code, e->parameter_id);
  }
  free(info->errors); /* allocated by the library with malloc (see runtime/vams_osdi.c) */
  info->errors = NULL;
  return 1;
}

typedef struct Setting {
  const char* name;
  size_t len;
  double value;
  int instance, used;
} Setting;

/* The simulator's pnjlim (SPICE3's DEVpnjlim; the seed at INIT_LIM is vcrit), handed to
 * the library through OSDI_LIM_TABLE. */
static int pnjlim_calls;
static double host_pnjlim(bool init, bool* check, double vnew, double vold, double vt, double vcrit) {
  ++pnjlim_calls;
  if (init) {
    *check = true;
    return vcrit;
  }
  *check = false;
  if (vnew > vcrit && fabs(vnew - vold) > vt + vt) {
    if (vold > 0) {
      double arg = 1 + (vnew - vold) / vt;
      vnew = arg > 0 ? vold + vt * log(arg) : vcrit;
    } else {
      vnew = vt * log(vnew / vt);
    }
    *check = true;
  }
  return vnew;
}
typedef struct {
  char* name;
  uint32_t num_args;
  void* func_ptr;
} host_lim_function;

/* ---- what the command line asks for ------------------------------------------------------------ */
static const char *program, *path, *device;
static int describe_only, finite_differences = 1, limit_iterates, want_noise, num_settings;
static double temperature = 300.15, noise_freq;
static long terminals = -1, flags_arg = -1;
static Setting* settings;

/* ---- the device on the bench ------------------------------------------------------------------ */
static void* lib;
static const OsdiDescriptor* d;
static uint32_t N, E; /* nodes, Jacobian entries */
static size_t U;      /* unknowns of the "circuit": ground, then the device's nodes */
static void *model, *inst;
static int handle;
static uint32_t connected;
static OsdiSimParas paras;
static OsdiSimInfo info;
static uint32_t* node_mapping;
static double** jac_ptr;
static double *potential, *solution, *prev_state, *next_state;
static double *I, *Q, *G, *C;             /* what the evaluation loaded: residuals, charges, dI/dV, dQ/dV */
static double inorm, qnorm, gnorm, cnorm; /* their largest magnitudes */
static uint32_t eval_status;
static const uint32_t calc_all = CALC_RESIST_RESIDUAL | CALC_REACT_RESIDUAL | CALC_RESIST_JACOBIAN |
                                 CALC_REACT_JACOBIAN | CALC_RESIST_LIM_RHS | CALC_REACT_LIM_RHS;
static const uint32_t analysis_dc = ANALYSIS_DC | ANALYSIS_STATIC;

static size_t slot_of(const OsdiJacobianEntry* e) {
  return (size_t)node_mapping[e->nodes.node_1] * U + node_mapping[e->nodes.node_2];
}
/* Matrix pointers that point into `from` point into `to` afterwards. */
static void move_resistive(const double* from, double* to) {
  for (uint32_t k = 0; k < E; ++k) jac_ptr[k] = to + (jac_ptr[k] - from);
}
static void move_reactive(const double* from, double* to) {
  for (uint32_t k = 0; k < E; ++k)
    if (d->jacobian_entries[k].react_ptr_off != OSDI_NO_OFFSET) {
      double** p = (double**)((char*)inst + d->jacobian_entries[k].react_ptr_off);
      *p = to + (*p - from);
    }
}

static void read_arguments(int argc, char** argv) {
  program = argv[0];
  settings = xcalloc((size_t)argc, sizeof(Setting));
  for (int a = 1; a < argc; ++a) {
    const char* arg = argv[a];
    const char* eq = strchr(arg, '=');
    if (strcmp(arg, "--raw") == 0)
      raw = 1;
    else if (strcmp(arg, "--describe") == 0)
      describe_only = 1;
    else if (strcmp(arg, "--no-fd") == 0)
      finite_differences = 0;
    else if (strcmp(arg, "--limit") == 0 && a + 1 < argc)
      limit_iterates = atoi(argv[++a]);
    else if (strcmp(arg, "--noise") == 0 && a + 1 < argc)
      noise_freq = strtod(argv[++a], NULL), want_noise = 1;
    else if (strcmp(arg, "--device") == 0 && a + 1 < argc)
      device = argv[++a];
    else if (strcmp(arg, "--temperature") == 0 && a + 1 < argc)
      temperature = strtod(argv[++a], NULL);
    else if (strcmp(arg, "--terminals") == 0 && a + 1 < argc)
      terminals = strtol(argv[++a], NULL, 0);
    else if (strcmp(arg, "--flags") == 0 && a + 1 < argc)
      flags_arg = strtol(argv[++a], NULL, 0);
    else if (eq && arg[0] != '-') {
      Setting* s = &settings[num_settings++];
      s->instance = strncmp(arg, "inst.", 5) == 0;
      s->name = arg + (s->instance ? 5 : 0);
      s->len = (size_t)(eq - s->name);
      s->value = strtod(eq + 1, NULL);
      if (s->len == 12 && strncmp(s->name, "$temperature", 12) == 0) temperature = s->value, s->used = 1;
    } else if (!path && arg[0] != '-')
      path = arg;
    else {
      fprintf(stderr,
              "usage: %s LIB [--device NAME] [--describe] [--raw] [--temperature T] [--terminals N] [--flags N] "
              "[--no-fd] [name=value]... [inst.name=value]...\n",
              program);
      exit(2);
    }
  }
  if (!path) {
    fprintf(stderr, "%s: no library given\n", program);
    exit(2);
  }
}

static void describe_all(const char* table, uint32_t count, uint32_t stride) {
  for (uint32_t i = 0; i < count; ++i) {
    const OsdiDescriptor* each = (const OsdiDescriptor*)(table + (size_t)i * stride);
    if (device && each != d) continue;
    if (each != d) check_descriptor(each);
    describe(each);
  }
  printf("checks: %d passed, %d failed\n", checks - failures, failures);
  exit(failures ? 1 : 0);
}

/* 1. The library, its exported symbols, and the descriptor asked for. */
static void open_library(void) {
  char* file = xcalloc(strlen(path) + 3, 1); /* a bare name would be searched for in the system's library directories */
  strcpy(file, strchr(path, '/') ? "" : "./");
  strcat(file, path);
  lib = dlopen(file, RTLD_NOW | RTLD_LOCAL);
  if (!lib) {
    fprintf(stderr, "%s: %s\n", program, dlerror());
    exit(2);
  }
  const uint32_t* major = (const uint32_t*)dlsym(lib, "OSDI_VERSION_MAJOR");
  const uint32_t* minor = (const uint32_t*)dlsym(lib, "OSDI_VERSION_MINOR");
  const uint32_t* count = (const uint32_t*)dlsym(lib, "OSDI_NUM_DESCRIPTORS");
  const uint32_t* stride = (const uint32_t*)dlsym(lib, "OSDI_DESCRIPTOR_SIZE");
  const char* table = (const char*)dlsym(lib, "OSDI_DESCRIPTORS");
  osdi_log_ptr* logger = (osdi_log_ptr*)dlsym(lib, "osdi_log");
  if (!major || !minor || !count || !stride || !table || !logger) {
    fprintf(stderr, "%s: `%s` does not export the OSDI symbols\n", program, path);
    exit(2);
  }
  if (*major != 0 || *minor < 4 || *minor > 5) { /* a 0.5 descriptor begins with the 0.4 one */
    fprintf(stderr, "%s: `%s` is OSDI %u.%u, this host reads 0.4 and 0.5\n", program, path, *major, *minor);
    exit(2);
  }
  check(*stride == (*minor == 4 ? sizeof(OsdiDescriptor) : sizeof(OsdiDescriptor_0_5)),
        "OSDI_DESCRIPTOR_SIZE is the size of the version's descriptor");
  check(*logger == NULL, "osdi_log is NULL until the simulator sets it");
  *logger = host_log;
  /* Step through the array by the exported stride, as a host that knows an older, shorter descriptor would. */
  for (uint32_t i = 0; i < *count; ++i) {
    const OsdiDescriptor* candidate = (const OsdiDescriptor*)(table + (size_t)i * *stride);
    if (!device ? i == 0 : strcmp(candidate->name, device) == 0) d = candidate;
  }
  if (!d) {
    fprintf(stderr, "%s: `%s` has no device `%s`\n", program, path, device ? device : "(first)");
    exit(2);
  }
  if (!raw) printf("OSDI %u.%u library, %u descriptor(s) of %u bytes\n", *major, *minor, *count, *stride);
  check_descriptor(d);
  if (describe_only) describe_all(table, *count, *stride);
}

static uint8_t *given_model, *given_inst; /* the parameters that were set */

/* A node voltage, or a parameter through access(). */
static void apply(Setting* st) {
  for (uint32_t i = 0; i < N && !st->instance; ++i)
    if (strlen(d->nodes[i].name) == st->len && strncmp(d->nodes[i].name, st->name, st->len) == 0)
      potential[i] = st->value, st->used = 1;
  for (uint32_t id = 0; id < d->num_params; ++id) {
    const OsdiParamOpvar* p = &d->param_opvar[id];
    int instance_side = id < d->num_instance_params;
    if (instance_side != st->instance || strlen(p->name[0]) != st->len || strncmp(p->name[0], st->name, st->len) != 0)
      continue;
    void* slot = d->access(inst, model, id, ACCESS_FLAG_SET | (instance_side ? ACCESS_FLAG_INSTANCE : 0u));
    if (!slot) {
      check(0, "access() returns a slot for a parameter of the table");
      continue;
    }
    if ((p->flags & PARA_TY_MASK) == PARA_TY_INT)
      *(int32_t*)slot = (int32_t)st->value;
    else
      *(double*)slot = st->value;
    (instance_side ? given_inst : given_model)[id] = 1;
    st->used = 1;
  }
  if (!st->used) {
    fprintf(stderr, "%s: `%.*s` is not a node or a%s parameter of device `%s`\n", program, (int)st->len, st->name,
            st->instance ? "n instance" : " model", d->name);
    exit(2);
  }
}

/* 2, 3. Model and instance, and their parameters. */
static void allocate(void) {
  N = d->num_nodes, E = d->num_jacobian_entries, U = (size_t)N + 1;
  model = blob(d->model_size);
  inst = blob(d->instance_size);
  given_model = xcalloc(d->num_params, 1);
  given_inst = xcalloc(d->num_params, 1);
  potential = xcalloc(N, sizeof(double));
  for (int s = 0; s < num_settings; ++s) apply(&settings[s]);
  check(d->access(inst, model, d->num_params + d->num_opvars, ACCESS_FLAG_SET) == NULL,
        "access() returns NULL for an id past the table");
}

/* 4. Setup. */
static void set_up(void) {
  static char* no_names[1] = {NULL};
  static double no_values[1] = {0.0};
  paras = (OsdiSimParas){no_names, no_values, no_names, no_names};
  OsdiInitInfo init = {123u, 456u, (OsdiInitError*)no_values}; /* garbage: the library must overwrite all of it */
  d->setup_model(&handle, model, &paras, &init);
  if (report_init(d, "setup_model", &init)) exit(3);
  connected = terminals < 0 ? d->num_terminals : (uint32_t)terminals;
  init.flags = 123u, init.num_errors = 456u, init.errors = (OsdiInitError*)no_values;
  d->setup_instance(&handle, inst, model, temperature, connected, &paras, &init);
  if (report_init(d, "setup_instance", &init)) exit(3);
}

/* The given flags, and the values the library resolved, read back through access(). */
static void read_back(void) {
  for (uint32_t id = 0; id < d->num_params; ++id) {
    int instance_side = id < d->num_instance_params;
    check(d->given_flag_instance(inst, id) == (uint32_t)(instance_side && given_inst[id]),
          "given_flag_instance reports exactly the instance parameters that were set");
    check(d->given_flag_model(model, id) == (uint32_t)(!instance_side && given_model[id]),
          "given_flag_model reports exactly the model parameters that were set");
  }
  if (!raw) {
    printf("device %s at %g K, %u of %u terminals connected\n", d->name, temperature, connected, d->num_terminals);
    for (uint32_t id = 0; id < d->num_params; ++id) {
      const OsdiParamOpvar* p = &d->param_opvar[id];
      int instance_side = id < d->num_instance_params;
      void* slot = d->access(inst, model, id, instance_side ? ACCESS_FLAG_INSTANCE : 0u);
      printf("  %s parameter %s = ", instance_side ? "instance" : "model", p->name[0]);
      if (!slot)
        fputs("?", stdout);
      else if ((p->flags & PARA_TY_MASK) == PARA_TY_INT)
        printf("%d", *(int32_t*)slot);
      else
        print_real(*(double*)slot);
      printf("%s\n", (instance_side ? given_inst : given_model)[id] ? "  (given)" : "");
    }
  }
}

/* 5, 6. The node mapping and the matrix slots. */
static void connect_nodes(void) {
  node_mapping = (uint32_t*)((char*)inst + d->node_mapping_offset);
  for (uint32_t i = 0; i < N; ++i) node_mapping[i] = i + 1;
  G = xcalloc(U * U, sizeof(double));
  C = xcalloc(U * U, sizeof(double));
  jac_ptr = (double**)((char*)inst + d->jacobian_ptr_resist_offset);
  for (uint32_t k = 0; k < E; ++k) {
    const OsdiJacobianEntry* e = &d->jacobian_entries[k];
    const size_t at = slot_of(e);
    jac_ptr[k] = &G[at];
    if (e->react_ptr_off != OSDI_NO_OFFSET) *(double**)((char*)inst + e->react_ptr_off) = &C[at];
  }
}

/* 7. The evaluation. */
static void evaluate(void) {
  solution = xcalloc(U, sizeof(double));
  for (uint32_t i = 0; i < N; ++i) solution[i + 1] = potential[i];
  memset(&info, 0, sizeof info);
  info.paras = paras;
  info.abstime = 0.0;
  info.prev_solve = solution;
  /* States: the simulator's two vectors (here one device, offset 3 to show the indices
   * are used), the device's indices written where state_idx_off says. */
  prev_state = xcalloc((size_t)d->num_states + 3, sizeof(double));
  next_state = xcalloc((size_t)d->num_states + 3, sizeof(double));
  for (uint32_t k = 0; k < d->num_states; ++k) ((uint32_t*)((char*)inst + d->state_idx_off))[k] = k + 3;
  info.prev_state = prev_state;
  info.next_state = next_state;
  info.flags = flags_arg >= 0 ? (uint32_t)flags_arg : (calc_all | analysis_dc);
  eval_status = d->eval(&handle, inst, model, &info);
  if (eval_status & EVAL_RET_FLAG_FATAL) {
    fprintf(raw ? stderr : stdout, "eval reported a fatal error (flags %u)\n", eval_status);
    exit(4);
  }
}

/* 8. What the evaluation gives: into vectors and dense matrices. */
static void load(void) {
  I = xcalloc(U, sizeof(double));
  Q = xcalloc(U, sizeof(double));
  d->load_residual_resist(inst, model, I);
  d->load_residual_react(inst, model, Q);
  d->load_jacobian_resist(inst, model);
  d->load_jacobian_react(inst, model, 1.0);
  for (size_t i = 0; i < U; ++i) inorm = fmax(inorm, fabs(I[i])), qnorm = fmax(qnorm, fabs(Q[i]));
  for (size_t i = 0; i < U * U; ++i) gnorm = fmax(gnorm, fabs(G[i])), cnorm = fmax(cnorm, fabs(C[i]));
}

static void print_raw(void) {
  for (uint32_t i = 0; i < N; ++i) printf("R %u %.17g\n", i, I[i + 1]);
  for (uint32_t i = 0; i < N; ++i) printf("Q %u %.17g\n", i, Q[i + 1]);
  for (uint32_t k = 0; k < E; ++k) {
    const OsdiJacobianEntry* e = &d->jacobian_entries[k];
    const size_t at = slot_of(e);
    if (e->flags & JACOBIAN_ENTRY_RESIST) printf("JR %u %u %.17g\n", e->nodes.node_1, e->nodes.node_2, G[at]);
    if (e->flags & JACOBIAN_ENTRY_REACT) printf("JQ %u %u %.17g\n", e->nodes.node_1, e->nodes.node_2, C[at]);
  }
}

static void print_loaded(void) {
  printf("eval(flags %u) returned %u\n", info.flags, eval_status);
  for (uint32_t i = 0; i < N; ++i) {
    printf("  node %s: V = ", d->nodes[i].name);
    print_real(potential[i]);
    fputs(", I = ", stdout);
    print_real(I[i + 1]);
    fputs(", Q = ", stdout);
    print_real(Q[i + 1]);
    putchar('\n');
  }
  for (uint32_t k = 0; k < E; ++k) {
    const OsdiJacobianEntry* e = &d->jacobian_entries[k];
    const size_t at = slot_of(e);
    printf("  d(%s)/dV(%s):", d->nodes[e->nodes.node_1].name, d->nodes[e->nodes.node_2].name);
    if (e->flags & JACOBIAN_ENTRY_RESIST) {
      fputs(" dI = ", stdout);
      print_real(G[at]);
    }
    if (e->flags & JACOBIAN_ENTRY_REACT) {
      fputs(" dQ = ", stdout);
      print_real(C[at]);
    }
    putchar('\n');
  }
}

/* The residuals in the instance, at the offsets the descriptor names. */
static void check_offsets(void) {
  check(I[0] == 0.0 && Q[0] == 0.0, "nothing is loaded into an unknown the device has no node for");
  for (uint32_t i = 0; i < N; ++i) {
    const OsdiNode* n = &d->nodes[i];
    check(*(double*)((char*)inst + n->resist_residual_off) == I[i + 1],
          "load_residual_resist adds the value at resist_residual_off");
    if (n->react_residual_off != OSDI_NO_OFFSET)
      check(*(double*)((char*)inst + n->react_residual_off) == Q[i + 1],
            "load_residual_react adds the value at react_residual_off");
    else
      check(Q[i + 1] == 0.0, "a node without react_residual_off gets no charge");
  }
}

/* G + alpha C into the resistive slots, alpha C into the reactive ones. */
static void check_transient_jacobian(void) {
  const double alpha = 2.5e3;
  double* T = xcalloc(U * U, sizeof(double));
  move_resistive(G, T);
  d->load_jacobian_tran(inst, model, alpha);
  move_resistive(T, G);
  int ok = 1;
  for (size_t i = 0; i < U * U; ++i) ok = ok && close_to(T[i], G[i] + alpha * C[i], 0.0, 1e-12);
  check(ok, "load_jacobian_tran(alpha) adds dI/dV + alpha dQ/dV");
  /* load_jacobian_react scales by alpha */
  double* C2 = xcalloc(U * U, sizeof(double));
  move_reactive(C, C2);
  d->load_jacobian_react(inst, model, alpha);
  ok = 1;
  for (size_t i = 0; i < U * U; ++i) ok = ok && close_to(C2[i], alpha * C[i], 0.0, 1e-12);
  check(ok, "load_jacobian_react(alpha) adds alpha dQ/dV");
  move_reactive(C2, C);
}

/* A NULL matrix pointer is skipped. */
static void check_null_pointer(void) {
  double* keep = jac_ptr[0];
  double before = *keep;
  jac_ptr[0] = NULL;
  d->load_jacobian_resist(inst, model);
  d->load_jacobian_tran(inst, model, 1.0);
  jac_ptr[0] = keep;
  check(*keep == before || (isnan(*keep) && isnan(before)), "a NULL Jacobian pointer is skipped");
  for (size_t i = 0; i < U * U; ++i) G[i] = 0.0; /* load again, cleanly */
  d->load_jacobian_resist(inst, model);
}

/* write_jacobian_array_*: the same values, entries without the part left out. */
static void check_jacobian_arrays(void) {
  double* dense_r = xcalloc(d->num_resistive_jacobian_entries + 1, sizeof(double));
  double* dense_q = xcalloc(d->num_reactive_jacobian_entries + 1, sizeof(double));
  dense_r[d->num_resistive_jacobian_entries] = dense_q[d->num_reactive_jacobian_entries] =
      12345.0; /* a canary behind each array */
  d->write_jacobian_array_resist(inst, model, dense_r);
  d->write_jacobian_array_react(inst, model, dense_q);
  uint32_t r = 0, q = 0;
  int ok = 1;
  for (uint32_t k = 0; k < E; ++k) {
    const OsdiJacobianEntry* e = &d->jacobian_entries[k];
    const size_t at = slot_of(e);
    if (e->flags & JACOBIAN_ENTRY_RESIST) ok = ok && dense_r[r++] == G[at];
    if (e->flags & JACOBIAN_ENTRY_REACT) ok = ok && dense_q[q++] == C[at];
  }
  check(ok && dense_r[r] == 12345.0 && dense_q[q] == 12345.0,
        "write_jacobian_array_resist/react write the entries that have the part, in order");
}

/* The SPICE right-hand side: J x - I(x); the transient one adds alpha Jq x. */
static void check_spice_rhs(void) {
  const double alpha = 3.0e2;
  double* rhs = xcalloc(U, sizeof(double));
  double* rhs_tran = xcalloc(U, sizeof(double));
  d->load_spice_rhs_dc(inst, model, rhs, solution);
  d->load_spice_rhs_tran(inst, model, rhs_tran, solution, alpha);
  int ok = 1, ok_tran = 1;
  for (size_t row = 0; row < U; ++row) {
    double want = -I[row], want_tran = -I[row], scale = fabs(I[row]);
    for (size_t col = 0; col < U; ++col) {
      want += G[row * U + col] * solution[col];
      want_tran += (G[row * U + col] + alpha * C[row * U + col]) * solution[col];
      scale += fabs(G[row * U + col] * solution[col]) + fabs(alpha * C[row * U + col] * solution[col]);
    }
    ok = ok && close_to(rhs[row], want, scale, 1e-12);
    ok_tran = ok_tran && close_to(rhs_tran[row], want_tran, scale, 1e-12);
  }
  check(ok, "load_spice_rhs_dc adds J x - I(x)");
  check(ok_tran, "load_spice_rhs_tran adds J x - I(x) + alpha Jq x");
}

/* No limiting happened, so the limiting right-hand sides are zero. */
static void check_no_limiting(void) {
  double* lim = xcalloc(2 * U, sizeof(double));
  d->load_limit_rhs_resist(inst, model, lim);
  d->load_limit_rhs_react(inst, model, lim + U);
  int ok = (eval_status & EVAL_RET_FLAG_LIM) == 0;
  for (size_t i = 0; i < 2 * U; ++i) ok = ok && lim[i] == 0.0;
  check(ok, "without limiting, eval does not return EVAL_RET_FLAG_LIM and the limit right-hand sides are zero");
}

/* A resistive-only eval gives the same resistive part and leaves the charges alone. */
static void check_resistive_only(void) {
  double* I2 = xcalloc(U, sizeof(double));
  double* Q2 = xcalloc(U, sizeof(double));
  double* G2 = xcalloc(U * U, sizeof(double));
  info.flags = CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | analysis_dc;
  uint32_t st = d->eval(&handle, inst, model, &info);
  move_resistive(G, G2);
  d->load_residual_resist(inst, model, I2);
  d->load_residual_react(inst, model, Q2);
  d->load_jacobian_resist(inst, model);
  move_resistive(G2, G);
  int ok = st == eval_status, same_q = 1;
  for (size_t i = 0; i < U; ++i)
    ok = ok && close_to(I2[i], I[i], inorm, 1e-9), same_q = same_q && (Q2[i] == Q[i] || (isnan(Q2[i]) && isnan(Q[i])));
  for (size_t i = 0; i < U * U; ++i) ok = ok && close_to(G2[i], G[i], gnorm, 1e-9);
  check(ok, "an eval that asks for the resistive part only computes the same residual and Jacobian");
  check(same_q, "an eval that asks for the resistive part only leaves the stored charges alone");
}

/* An eval with no CALC_* flag computes everything. */
static void check_no_flags(void) {
  double* I2 = xcalloc(U, sizeof(double));
  double* Q2 = xcalloc(U, sizeof(double));
  info.flags = 0;
  d->eval(&handle, inst, model, &info);
  d->load_residual_resist(inst, model, I2);
  d->load_residual_react(inst, model, Q2);
  int ok = 1;
  for (size_t i = 0; i < U; ++i) ok = ok && close_to(I2[i], I[i], inorm, 1e-9) && close_to(Q2[i], Q[i], qnorm, 1e-9);
  check(ok, "an eval with flags = 0 computes the residuals and the charges");
}

/* The Jacobian is the derivative of the residuals: central differences in every node voltage. */
static void check_finite_differences(void) {
  double* Ip = xcalloc(U, sizeof(double));
  double* Im = xcalloc(U, sizeof(double));
  double* Qp = xcalloc(U, sizeof(double));
  double* Qm = xcalloc(U, sizeof(double));
  double worst = 0.0;
  int ok = 1, finite = 1;
  for (size_t i = 0; i < U; ++i) finite = finite && isfinite(I[i]) && isfinite(Q[i]);
  for (size_t i = 0; i < U * U; ++i) finite = finite && isfinite(G[i]) && isfinite(C[i]);
  info.flags = calc_all | analysis_dc;
  for (size_t col = 1; col < U && finite; ++col) {
    double keep = solution[col], h = 1e-6 * fmax(1.0, fabs(keep));
    memset(Ip, 0, U * sizeof(double)), memset(Im, 0, U * sizeof(double)), memset(Qp, 0, U * sizeof(double)),
        memset(Qm, 0, U * sizeof(double));
    solution[col] = keep + h;
    d->eval(&handle, inst, model, &info);
    d->load_residual_resist(inst, model, Ip);
    d->load_residual_react(inst, model, Qp);
    solution[col] = keep - h;
    d->eval(&handle, inst, model, &info);
    d->load_residual_resist(inst, model, Im);
    d->load_residual_react(inst, model, Qm);
    solution[col] = keep;
    for (size_t row = 0; row < U; ++row) {
      double fd_g = (Ip[row] - Im[row]) / (2 * h), fd_c = (Qp[row] - Qm[row]) / (2 * h);
      /* the difference quotient cannot be better than rounding in the residual divided by the step */
      double floor_g = 1e-9 * inorm / h, floor_c = 1e-9 * qnorm / h;
      double eg =
          fabs(fd_g - G[row * U + col]) / fmax(fmax(fabs(fd_g), fabs(G[row * U + col])), fmax(1e-3 * gnorm, floor_g));
      double ec =
          fabs(fd_c - C[row * U + col]) / fmax(fmax(fabs(fd_c), fabs(C[row * U + col])), fmax(1e-3 * cnorm, floor_c));
      if (G[row * U + col] == 0.0 && fd_g == 0.0) eg = 0.0;
      if (C[row * U + col] == 0.0 && fd_c == 0.0) ec = 0.0;
      worst = fmax(worst, fmax(eg, ec));
      ok = ok && eg <= 1e-4 && ec <= 1e-4;
    }
  }
  d->eval(&handle, inst, model, &info); /* back at the point */
  if (finite) check(ok, "the Jacobian equals central differences of the residuals (relative 1e-4)");
  if (finite && !ok) fprintf(raw ? stderr : stdout, "finite differences: largest relative deviation %.2g\n", worst);
}

/* Collapsing and op-vars, as the simulator would read them. */
static void print_collapsed_and_opvars(void) {
  const bool* collapsed = (const bool*)((char*)inst + d->collapsed_offset);
  for (uint32_t k = 0; k < d->num_collapsible; ++k)
    printf("collapsible (%s, %s): %s\n", d->nodes[d->collapsible[k].node_1].name,
           d->collapsible[k].node_2 == OSDI_NO_OFFSET ? "gnd" : d->nodes[d->collapsible[k].node_2].name,
           collapsed[k] ? "collapsed" : "kept");
  for (uint32_t k = 0; k < d->num_opvars; ++k) {
    const double* v = (const double*)d->access(inst, model, d->num_params + k, 0);
    check(v != NULL, "access() gives every op-var");
    if (v) printf("op-var %s = %.9g\n", d->param_opvar[d->num_params + k].name[0], *v);
  }
}

/* The noise densities at the frequency asked for. */
static void print_noise(void) {
  double* dens = xcalloc((size_t)d->num_noise_src + 1, sizeof(double));
  d->load_noise(inst, model, noise_freq, dens);
  for (uint32_t k = 0; k < d->num_noise_src; ++k)
    printf("noise %s (%s, %s) at %.9g Hz: %.9g\n", d->noise_sources[k].name,
           d->nodes[d->noise_sources[k].nodes.node_1].name,
           d->noise_sources[k].nodes.node_2 == OSDI_NO_OFFSET ? "gnd" : d->nodes[d->noise_sources[k].nodes.node_2].name,
           noise_freq, dens[k]);
}

/* The simulator's pnjlim through OSDI_LIM_TABLE (a library that has all its limiters itself needs none), INIT_LIM, then
 * ENABLE_LIM. */
static void iterate_with_limiting(void) {
  host_lim_function* table = (host_lim_function*)dlsym(lib, "OSDI_LIM_TABLE");
  const uint32_t* len = (const uint32_t*)dlsym(lib, "OSDI_LIM_TABLE_LEN");
  check(!table == !len, "OSDI_LIM_TABLE and OSDI_LIM_TABLE_LEN come together");
  if (!table) printf("no OSDI_LIM_TABLE: every limiter is the library's own\n");
  for (uint32_t k = 0; table && len && k < *len; ++k) {
    printf("OSDI_LIM_TABLE[%u] = %s, %u arguments\n", k, table[k].name, table[k].num_args);
    if (strcmp(table[k].name, "pnjlim") == 0) {
      double (*f)(bool, bool*, double, double, double, double) = host_pnjlim;
      memcpy(&table[k].func_ptr, &f, sizeof f);
    }
  }
  /* the library reads the table at setup_model */
  OsdiInitInfo r;
  d->setup_model(&handle, model, &paras, &r);
  d->setup_instance(&handle, inst, model, temperature, connected, &paras, &r);
  double* lim = xcalloc(2 * U, sizeof(double));
  double* rhs = xcalloc(U, sizeof(double));
  double* I2 = xcalloc(U, sizeof(double));
  for (int it = 0; it < limit_iterates; ++it) {
    memcpy(prev_state, next_state, ((size_t)d->num_states + 3) * sizeof(double));
    info.flags = calc_all | analysis_dc | (it == 0 ? INIT_LIM : ENABLE_LIM);
    int calls = pnjlim_calls;
    uint32_t st = d->eval(&handle, inst, model, &info);
    memset(lim, 0, 2 * U * sizeof(double)), memset(rhs, 0, U * sizeof(double)), memset(I2, 0, U * sizeof(double));
    memset(G, 0, U * U * sizeof(double));
    d->load_residual_resist(inst, model, I2);
    d->load_jacobian_resist(inst, model);
    d->load_limit_rhs_resist(inst, model, lim);
    d->load_limit_rhs_react(inst, model, lim + U);
    d->load_spice_rhs_dc(inst, model, rhs, solution);
    printf("limit iterate %d (%s): returned %u, pnjlim called %d time(s)\n", it + 1,
           it == 0 ? "INIT_LIM" : "ENABLE_LIM", st, pnjlim_calls - calls);
    for (uint32_t i = 0; i < N; ++i)
      printf("  node %s: I = %.9g, -lim_rhs = %.9g, %.9g\n", d->nodes[i].name, I2[i + 1], lim[i + 1], lim[U + i + 1]);
    for (uint32_t k = 0; k < d->num_states; ++k) printf("  state %u = %.9g\n", k, next_state[k + 3]);
    /* load_spice_rhs_dc = J x - I + lim_rhs, x the simulator's point */
    int ok = 1;
    double norm = 0;
    for (size_t i = 0; i < U; ++i) norm = fmax(norm, fabs(I2[i]) + fabs(lim[i]));
    for (size_t row = 1; row < U; ++row) {
      double want = -I2[row] - lim[row];
      for (size_t col = 1; col < U; ++col) want += G[row * U + col] * solution[col];
      ok = ok && close_to(rhs[row], want, norm, 1e-9);
    }
    check(ok, "with limiting, load_spice_rhs_dc is J x - I + lim_rhs");
  }
}

int main(int argc, char** argv) {
  read_arguments(argc, argv);
  open_library();
  allocate();
  set_up();
  read_back();
  connect_nodes();
  evaluate();
  load();
  if (raw)
    print_raw();
  else
    print_loaded();
  check_offsets();
  check_transient_jacobian();
  if (E) check_null_pointer();
  check_jacobian_arrays();
  check_spice_rhs();
  check_no_limiting();
  check_resistive_only();
  check_no_flags();
  if (finite_differences) check_finite_differences();
  if (!raw) print_collapsed_and_opvars();
  if (want_noise) print_noise();
  if (limit_iterates > 0) iterate_with_limiting();
  if (!raw) printf("checks: %d passed, %d failed\n", checks - failures, failures);
  dlclose(lib);
  return failures ? 1 : 0;
}
