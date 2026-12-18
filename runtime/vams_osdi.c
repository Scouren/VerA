/* libvamsosdi: the OSDI 0.4 callbacks of every model in a library built by
 * `vamsc --emit=osdi` (see vams_osdi.h for the layering). Each function here is reached
 * through a generated per-module function that passes `mod`.
 *
 * What a simulator does with them, in order:
 *   access(SET)       writes model and instance parameters into their slots
 *   setup_model       builds the model card: defaults, then the given slots; checks ranges
 *   setup_instance    builds the instance's parameter row from the card and its own
 *                     given slots, checks ranges, runs the generated setup (everything
 *                     that depends on parameters and temperature only)
 *   (the simulator writes node_mapping and the Jacobian pointers into the instance)
 *   eval              reads the node voltages, runs a node kernel, keeps the residuals
 *                     and Jacobian values in the instance
 *   load_*            add what eval kept to the simulator's vectors and matrix
 *
 * Sign conventions (vams_model.h, node form): the residual of a node is the current
 * flowing out of the node into the device; the reactive residual is a charge that the
 * simulator differentiates.
 *
 * Not modelled yet, because the front end has no construct that needs them: $limit
 * (lim_rhs is zero and eval never returns EVAL_RET_FLAG_LIM), noise sources, node
 * collapsing, $simparam (the simulator's parameter list is not read), op-vars.
 */
#include "vams_osdi.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__)
#define VAMS_EXPORT __attribute__((visibility("default")))
#else
#define VAMS_EXPORT
#endif

/* The simulator stores its logger here when it loads the library; it may stay NULL. */
VAMS_EXPORT osdi_log_ptr osdi_log = NULL;

typedef union vams_slot {
  double real;
  int32_t integer;
  char* str;
} vams_slot;

#define AT(type, blob, offset) ((type*)((char*)(blob) + (offset)))

static int is_integer(const vams_model* m, uint32_t i) { return m->param_info && (m->param_info[i].flags & VAMS_PARAM_INTEGER); }
static double slot_get(const vams_model* m, uint32_t i, const vams_slot* s) { return is_integer(m, i) ? (double)s->integer : s->real; }
static void slot_put(const vams_model* m, uint32_t i, vams_slot* s, double v) {
  if (!is_integer(m, i)) s->real = v;
  else s->integer = isnan(v) ? 0 : v >= 2147483647.0 ? INT32_MAX : v <= -2147483648.0 ? INT32_MIN : (int32_t)v;
}
static int in_range(const vams_model* m, uint32_t i, double v) {
  if (!m->param_info || !(m->param_info[i].flags & VAMS_PARAM_RANGE)) return 1;
  const vams_param_info* p = &m->param_info[i];
  int above = (p->flags & VAMS_PARAM_LO_INCLUSIVE) ? v >= p->lo : v > p->lo;
  int below = (p->flags & VAMS_PARAM_HI_INCLUSIVE) ? v <= p->hi : v < p->hi;
  return above && below; /* a NaN is in no range */
}

static void log_message(void* handle, uint32_t level, const char* text) {
  if (osdi_log) osdi_log(handle, text, level);
}

static void format_bound(char* buf, size_t size, double v) {
  if (isinf(v)) snprintf(buf, size, "%sinf", v < 0 ? "-" : "");
  else snprintf(buf, size, "%g", v);
}

/* A parameter outside its declared range: fatal, as in VerA (a log line and
 * EVAL_RET_FLAG_FATAL in the init info), and additionally recorded the way OpenVAF's
 * libraries do it, as an OsdiInitError. `errors` is allocated with malloc; the convention
 * that the simulator frees it is UNCONFIRMED (osdi_0_4.h, U1/U5). */
static void out_of_range(const vams_model* m, void* handle, OsdiInitInfo* res, uint32_t i, uint32_t id, double v, const char* where) {
  char lo[32], hi[32], text[320];
  const vams_param_info* p = &m->param_info[i];
  format_bound(lo, sizeof lo, p->lo);
  format_bound(hi, sizeof hi, p->hi);
  snprintf(text, sizeof text, "%s `%s`: parameter `%s` = %g is outside its range %c%s:%s%c\n", where, m->name, m->param_names[i], v,
           (p->flags & VAMS_PARAM_LO_INCLUSIVE) ? '[' : '(', lo, hi, (p->flags & VAMS_PARAM_HI_INCLUSIVE) ? ']' : ')');
  log_message(handle, LOG_LVL_FATAL, text);
  res->flags |= EVAL_RET_FLAG_FATAL;
  OsdiInitError* grown = (OsdiInitError*)realloc(res->errors, (size_t)(res->num_errors + 1) * sizeof(OsdiInitError));
  if (!grown) return;
  grown[res->num_errors].code = INIT_ERR_OUT_OF_BOUNDS;
  grown[res->num_errors].parameter_id = id;
  res->errors = grown;
  res->num_errors += 1;
}

void* vams_osdi_access(const vams_osdi_module* mod, void* inst, void* model, uint32_t id, uint32_t flags) {
  const vams_model* m = mod->model;
  const vams_osdi_layout* l = &mod->layout;
  uint32_t n = m->num_params;
  int set = (flags & ACCESS_FLAG_SET) != 0;
  if (id == n || (id < n && (flags & ACCESS_FLAG_INSTANCE))) { /* the instance's own value; $mfactor exists only there */
    if (!inst) return NULL;
    if (set) AT(uint8_t, inst, l->inst_given)[id] = 1;
    return AT(vams_slot, inst, l->inst_slots) + id;
  }
  if (id > 2 * n) return NULL;
  uint32_t i = id < n ? id : id - n - 1; /* an instance parameter asked without the instance flag: the model card's value of it */
  if (!model) return NULL;
  if (set) AT(uint8_t, model, l->model_given)[i] = 1;
  return AT(vams_slot, model, l->model_slots) + i;
}

void vams_osdi_setup_model(const vams_osdi_module* mod, void* handle, void* model, OsdiSimParas* sim_params, OsdiInitInfo* res) {
  const vams_model* m = mod->model;
  const vams_osdi_layout* l = &mod->layout;
  (void)sim_params;
  res->flags = 0;
  res->num_errors = 0;
  res->errors = NULL;
  if (!model) {
    log_message(handle, LOG_LVL_FATAL, "setup_model: no model data\n");
    res->flags |= EVAL_RET_FLAG_FATAL;
    return;
  }
  vams_slot* slots = AT(vams_slot, model, l->model_slots);
  double* card = AT(double, model, l->model_card);
  const uint8_t* given = AT(uint8_t, model, l->model_given);
  for (uint32_t i = 0; i < m->num_params; ++i) {
    if (!given[i]) slot_put(m, i, &slots[i], m->param_defaults[i]); /* the simulator reads defaults back through access() */
    card[i] = slot_get(m, i, &slots[i]);
    if (!in_range(m, i, card[i])) out_of_range(m, handle, res, i, m->num_params + 1 + i, card[i], "model of");
  }
}

void vams_osdi_setup_instance(const vams_osdi_module* mod, void* handle, void* inst, void* model, double temperature, uint32_t num_terminals,
                              OsdiSimParas* sim_params, OsdiInitInfo* res) {
  const vams_model* m = mod->model;
  const vams_osdi_layout* l = &mod->layout;
  uint32_t n = m->num_params, nodes = m->num_nodes, jac = m->num_jac_entries;
  (void)sim_params;
  res->flags = 0;
  res->num_errors = 0;
  res->errors = NULL;
  if (!inst || !model) {
    log_message(handle, LOG_LVL_FATAL, "setup_instance: no instance or model data\n");
    res->flags |= EVAL_RET_FLAG_FATAL;
    return;
  }
  *AT(uint32_t, inst, l->inst_status) = 0;
  if (num_terminals > m->num_terminals) {
    char text[200];
    snprintf(text, sizeof text, "instance of `%s`: %u terminals connected, the module has %u\n", m->name, num_terminals, m->num_terminals);
    log_message(handle, LOG_LVL_FATAL, text);
    res->flags |= EVAL_RET_FLAG_FATAL;
    return;
  }
  vams_slot* slots = AT(vams_slot, inst, l->inst_slots);
  const uint8_t* given = AT(uint8_t, inst, l->inst_given);
  const double* card = AT(double, model, l->model_card);
  double* row = AT(double, inst, l->inst_row);
  for (uint32_t i = 0; i < n; ++i) {
    if (!given[i]) slot_put(m, i, &slots[i], card[i]);
    row[i] = slot_get(m, i, &slots[i]);
    if (!in_range(m, i, row[i])) out_of_range(m, handle, res, i, i, row[i], "instance of");
  }
  if (!given[n]) slots[n].real = 1.0; /* $mfactor */
  *AT(double, inst, l->inst_mfactor) = slots[n].real;
  *AT(double, inst, l->inst_temperature) = temperature;
  *AT(uint32_t, inst, l->inst_connected) = num_terminals;
  *AT(bool, inst, l->inst_collapsed) = false;
  /* A fresh start every time: the simulator may set an instance up again. */
  memset(AT(double, inst, l->inst_x), 0, 8u * nodes);
  memset(AT(double, inst, l->inst_res), 0, 8u * nodes);
  memset(AT(double, inst, l->inst_q), 0, 8u * nodes);
  memset(AT(double, inst, l->inst_lim_res), 0, 8u * nodes);
  memset(AT(double, inst, l->inst_lim_q), 0, 8u * nodes);
  memset(AT(double, inst, l->inst_jac), 0, 8u * jac);
  memset(AT(double, inst, l->inst_jac_q), 0, 8u * jac);
  if (res->flags & EVAL_RET_FLAG_FATAL) return; /* not set up: eval refuses the instance */
  if (m->setup) m->setup(row, temperature, AT(double, inst, l->inst_cache)); /* a module compiled from its control-flow graph has none */
  *AT(uint32_t, inst, l->inst_status) = VAMS_OSDI_READY;
}

#define VAMS_CALC_RESIST (CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_RESIST_LIM_RHS)
#define VAMS_CALC_REACT (CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN | CALC_REACT_LIM_RHS)

/* Which kernel runs depends on the CALC_* flags: if nothing reactive is asked for, the
 * resistive slice is evaluated and the stored charges and dQ/dV keep the values of the
 * last evaluation that computed them. A call with no CALC_* flag at all computes
 * everything (VerA's own hosts call eval with flags = 0 for a DC point). Within the
 * resistive or the reactive part, residual and Jacobian are always computed together.
 * Which of the flag values mean "reactive" rests on names that could not be confirmed
 * (osdi_0_4.h, U2); a library built with --osdi-calc=all does not look at the flags. */
uint32_t vams_osdi_eval(const vams_osdi_module* mod, void* handle, void* inst, void* model, OsdiSimInfo* info) {
  const vams_model* m = mod->model;
  const vams_osdi_layout* l = &mod->layout;
  uint32_t nodes = m->num_nodes, jac = m->num_jac_entries, states = m->num_state;
  (void)model;
  if (!inst || !info || !info->prev_solve || !(*AT(uint32_t, inst, l->inst_status) & VAMS_OSDI_READY)) {
    log_message(handle, LOG_LVL_FATAL, "eval: the instance was not set up (setup_instance failed or was not called)\n");
    return EVAL_RET_FLAG_FATAL;
  }
  const uint32_t* node_mapping = AT(uint32_t, inst, l->inst_node_mapping);
  double* x = AT(double, inst, l->inst_x);
  for (uint32_t i = 0; i < nodes; ++i) x[i] = info->prev_solve[node_mapping[i]];
  const double* row = AT(double, inst, l->inst_row);
  const double* cache = AT(double, inst, l->inst_cache);
  double temperature = *AT(double, inst, l->inst_temperature), mfactor = *AT(double, inst, l->inst_mfactor);
  double* res = AT(double, inst, l->inst_res);
  double* q = AT(double, inst, l->inst_q);
  double* jr = AT(double, inst, l->inst_jac);
  double* jq = AT(double, inst, l->inst_jac_q);
  uint32_t calc = info->flags & (VAMS_CALC_RESIST | VAMS_CALC_REACT);
  int reactive = calc == 0 || (calc & VAMS_CALC_REACT) != 0 || (mod->options & VAMS_OSDI_CALC_ALL) != 0;
  /* States: the variables that keep their value. The simulator keeps two vectors and
   * makes next the new prev when it accepts a point; state_idx says where ours are. */
  const uint32_t* state_idx = AT(uint32_t, inst, l->inst_state_idx);
  double* prev = AT(double, inst, l->inst_state_prev);
  double* next = AT(double, inst, l->inst_state_next);
  for (uint32_t k = 0; k < states; ++k) prev[k] = info->prev_state ? info->prev_state[state_idx[k]] : 0.0;
  uint32_t status;
  if (reactive) status = m->eval_nodes(x, row, cache, temperature, info->abstime, res, q, jr, jq, prev, next, NULL);
  else status = m->eval_nodes_resist(x, row, cache, temperature, info->abstime, res, jr, prev, next, NULL);
  if (info->next_state)
    for (uint32_t k = 0; k < states; ++k) info->next_state[state_idx[k]] = next[k];
  if (status & VAMS_STATUS_INDEX) {
    char text[200];
    snprintf(text, sizeof text, "instance of `%s`: an array index is outside its variable\n", m->name);
    log_message(handle, LOG_LVL_FATAL, text);
    return EVAL_RET_FLAG_FATAL;
  }
  if (status & VAMS_STATUS_UNSETTLED) {
    char text[200];
    snprintf(text, sizeof text, "instance of `%s`: a branch flow that is read depends on itself and did not settle\n", m->name);
    log_message(handle, LOG_LVL_WARN, text);
  }
  if (mfactor != 1.0) { /* $mfactor: that many devices in parallel */
    for (uint32_t i = 0; i < nodes; ++i) res[i] *= mfactor;
    for (uint32_t k = 0; k < jac; ++k) jr[k] *= mfactor; /* an element without a resistive part stays zero */
    if (reactive) {
      for (uint32_t i = 0; i < nodes; ++i) q[i] *= mfactor;
      for (uint32_t k = 0; k < jac; ++k) jq[k] *= mfactor;
    }
  }
  return 0;
}

void vams_osdi_load_noise(const vams_osdi_module* mod, void* inst, void* model, double freq, double* noise_dens) {
  (void)mod, (void)inst, (void)model, (void)freq, (void)noise_dens; /* num_noise_src is 0 */
}

static void add_per_node(const vams_osdi_module* mod, void* inst, uint32_t offset, double* dst, double sign) {
  const uint32_t* node_mapping = AT(uint32_t, inst, mod->layout.inst_node_mapping);
  const double* values = AT(double, inst, offset);
  for (uint32_t i = 0; i < mod->model->num_nodes; ++i) dst[node_mapping[i]] += sign * values[i];
}
void vams_osdi_load_residual_resist(const vams_osdi_module* mod, void* inst, void* model, double* dst) {
  (void)model;
  add_per_node(mod, inst, mod->layout.inst_res, dst, 1.0);
}
void vams_osdi_load_residual_react(const vams_osdi_module* mod, void* inst, void* model, double* dst) {
  (void)model;
  add_per_node(mod, inst, mod->layout.inst_q, dst, 1.0);
}
void vams_osdi_load_limit_rhs_resist(const vams_osdi_module* mod, void* inst, void* model, double* dst) {
  (void)model;
  add_per_node(mod, inst, mod->layout.inst_lim_res, dst, -1.0);
}
void vams_osdi_load_limit_rhs_react(const vams_osdi_module* mod, void* inst, void* model, double* dst) {
  (void)model;
  add_per_node(mod, inst, mod->layout.inst_lim_q, dst, -1.0);
}

/* The SPICE right-hand side J x - I(x) per node, at the point eval used (kept in the
 * instance; prev_solve is not read). With `alpha`, plus alpha * (Jq x): the simulator
 * subtracts its own integrated dQ/dt. */
static void spice_rhs(const vams_osdi_module* mod, void* inst, double* dst, double alpha) {
  const vams_model* m = mod->model;
  const vams_osdi_layout* l = &mod->layout;
  const uint32_t* node_mapping = AT(uint32_t, inst, l->inst_node_mapping);
  const double* x = AT(double, inst, l->inst_x);
  const double* res = AT(double, inst, l->inst_res);
  const double* jr = AT(double, inst, l->inst_jac);
  const double* jq = AT(double, inst, l->inst_jac_q);
  for (uint32_t k = 0; k < m->num_jac_entries; ++k) {
    const vams_jacobian_entry* e = &m->jac_entries[k];
    double g = (e->flags & VAMS_JAC_RESIST) ? jr[k] : 0.0;
    if (alpha != 0.0 && (e->flags & VAMS_JAC_REACT)) g += alpha * jq[k];
    dst[node_mapping[e->row]] += g * x[e->col];
  }
  for (uint32_t i = 0; i < m->num_nodes; ++i) dst[node_mapping[i]] -= res[i];
}
void vams_osdi_load_spice_rhs_dc(const vams_osdi_module* mod, void* inst, void* model, double* dst, double* prev_solve) {
  (void)model, (void)prev_solve;
  spice_rhs(mod, inst, dst, 0.0);
}
void vams_osdi_load_spice_rhs_tran(const vams_osdi_module* mod, void* inst, void* model, double* dst, double* prev_solve, double alpha) {
  (void)model, (void)prev_solve;
  spice_rhs(mod, inst, dst, alpha);
}

void vams_osdi_load_jacobian_resist(const vams_osdi_module* mod, void* inst, void* model) {
  const vams_model* m = mod->model;
  double** ptr = AT(double*, inst, mod->layout.inst_jac_ptr);
  const double* jr = AT(double, inst, mod->layout.inst_jac);
  (void)model;
  for (uint32_t k = 0; k < m->num_jac_entries; ++k)
    if ((m->jac_entries[k].flags & VAMS_JAC_RESIST) && ptr[k]) *ptr[k] += jr[k];
}
void vams_osdi_load_jacobian_react(const vams_osdi_module* mod, void* inst, void* model, double alpha) {
  const vams_model* m = mod->model;
  double** ptr = AT(double*, inst, mod->layout.inst_react_ptr);
  const double* jq = AT(double, inst, mod->layout.inst_jac_q);
  (void)model;
  for (uint32_t k = 0; k < m->num_jac_entries; ++k)
    if ((m->jac_entries[k].flags & VAMS_JAC_REACT) && ptr[k]) *ptr[k] += alpha * jq[k];
}
/* The companion matrix of a transient step goes into the resistive slots. */
void vams_osdi_load_jacobian_tran(const vams_osdi_module* mod, void* inst, void* model, double alpha) {
  const vams_model* m = mod->model;
  double** ptr = AT(double*, inst, mod->layout.inst_jac_ptr);
  const double* jr = AT(double, inst, mod->layout.inst_jac);
  const double* jq = AT(double, inst, mod->layout.inst_jac_q);
  (void)model;
  for (uint32_t k = 0; k < m->num_jac_entries; ++k) {
    uint32_t flags = m->jac_entries[k].flags;
    double g = (flags & VAMS_JAC_RESIST) ? jr[k] : 0.0;
    if (flags & VAMS_JAC_REACT) g += alpha * jq[k];
    if (ptr[k]) *ptr[k] += g;
  }
}

uint32_t vams_osdi_given_flag_model(const vams_osdi_module* mod, void* model, uint32_t id) {
  uint32_t n = mod->model->num_params;
  if (!model || id <= n || id > 2 * n) return 0;
  return AT(uint8_t, model, mod->layout.model_given)[id - n - 1] ? 1u : 0u;
}
uint32_t vams_osdi_given_flag_instance(const vams_osdi_module* mod, void* inst, uint32_t id) {
  if (!inst || id > mod->model->num_params) return 0;
  return AT(uint8_t, inst, mod->layout.inst_given)[id] ? 1u : 0u;
}

void vams_osdi_write_jacobian_array_resist(const vams_osdi_module* mod, void* inst, void* model, double* dst) {
  const vams_model* m = mod->model;
  const double* jr = AT(double, inst, mod->layout.inst_jac);
  (void)model;
  for (uint32_t k = 0; k < m->num_jac_entries; ++k)
    if (m->jac_entries[k].flags & VAMS_JAC_RESIST) *dst++ = jr[k];
}
void vams_osdi_write_jacobian_array_react(const vams_osdi_module* mod, void* inst, void* model, double* dst) {
  const vams_model* m = mod->model;
  const double* jq = AT(double, inst, mod->layout.inst_jac_q);
  (void)model;
  for (uint32_t k = 0; k < m->num_jac_entries; ++k)
    if (m->jac_entries[k].flags & VAMS_JAC_REACT) *dst++ = jq[k];
}
