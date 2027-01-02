/* libvamsdev: the device contract (vams_model.h, "the device contract") over a module's
 * generated kernels and tables. See vams_device.h for the layering.
 *
 * Cards and instances are bytes the host allocates; vams_dev_layout_of places the arrays.
 * An instance keeps what VerA 0.23's contract keeps per instance: its parameter row and setup
 * cache, the state the last accepted point left (memory variables, operator sites, the
 * run-time library's context), the limited values of the last iterate, and what the last
 * evaluation produced for the host (limiting right-hand sides, noise and AC coefficients,
 * the flow modes that decide collapsing, the status latch).
 *
 * $mfactor: every row (currents and charges, the Jacobian, the limiting right-hand sides),
 * AC stimuli and noise power are multiplied by it. A flow or implicit row is an equation
 * of the device, which the factor does not change (VerA 0.23 leaves those rows unscaled; the
 * solution is the same). Op-vars are reported without it.
 */
#include "vams_batch.h"
#include "vams_device.h"
#include "vams_gm.h"
#include "vams_owned.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AT(type, base, offset) ((type*)((char*)(base) + (offset)))
#define CAT(type, base, offset) ((const type*)((const char*)(base) + (offset)))
/* CAT(text_ptr, ...) is `const char* const*`; a `const char*` type argument would repeat the const */
typedef const char* text_ptr;

static vams_dev_layout layout_of(const vams_model* m) {
  if (m->dev_layout) return *m->dev_layout;
  vams_dev_counts c = vams_dev_counts_of(m);
  return vams_dev_layout_of(&c);
}

static void say(char* report, uint32_t size, const char* text) {
  if (!report || size == 0) return;
  size_t have = strlen(report);
  if (have + 1 >= size) return;
  snprintf(report + have, size - have, "%s", text);
}

static int is_string(const vams_model* m, uint32_t i) {
  return m->param_info && (m->param_info[i].flags & VAMS_PARAM_STRING);
}
static int is_integer(const vams_model* m, uint32_t i) {
  return m->param_info && (m->param_info[i].flags & VAMS_PARAM_INTEGER);
}
/* A 64-bit integer parameter (VAMS_PARAM_LONG): the cards hold the bits of its value, the
 * host gives and reads the number (realToInt64 of base/int_semantics.h: rounded half away
 * from zero, saturating, NaN 0). */
static int is_long(const vams_model* m, uint32_t i) {
  return m->param_info && (m->param_info[i].flags & VAMS_PARAM_LONG);
}
static double long_bits(double v) {
  int64_t k = isnan(v)                             ? 0
              : round(v) >= 9223372036854775807.0  ? INT64_MAX
              : round(v) <= -9223372036854775808.0 ? INT64_MIN
                                                   : (int64_t)round(v);
  double slot;
  memcpy(&slot, &k, sizeof slot);
  return slot;
}
static double long_number(double slot) {
  int64_t k;
  memcpy(&k, &slot, sizeof k);
  return (double)k;
}
static int in_range(const vams_model* m, uint32_t i, double v) {
  if (!m->param_info || !(m->param_info[i].flags & VAMS_PARAM_RANGE)) return 1;
  const vams_param_info* p = &m->param_info[i];
  int above = (p->flags & VAMS_PARAM_LO_INCLUSIVE) ? v >= p->lo : v > p->lo;
  int below = (p->flags & VAMS_PARAM_HI_INCLUSIVE) ? v <= p->hi : v < p->hi;
  return above && below; /* a NaN is in no range */
}
static void bound_text(char* buf, size_t size, double v) {
  if (isinf(v))
    snprintf(buf, size, "%sinf", v < 0 ? "-" : "");
  else
    snprintf(buf, size, "%.17g", v);
}
/* "parameter `r` = -1 is outside its range (0:inf)" */
static void range_report(const vams_model* m, uint32_t i, double v, char* report, uint32_t size) {
  char lo[40], hi[40], text[400];
  const vams_param_info* p = &m->param_info[i];
  bound_text(lo, sizeof lo, p->lo);
  bound_text(hi, sizeof hi, p->hi);
  snprintf(text, sizeof text, "`%s`: parameter `%s` = %.17g is outside its range %c%s:%s%c\n", m->name,
           m->param_names[i], v, (p->flags & VAMS_PARAM_LO_INCLUSIVE) ? '[' : '(', lo, hi,
           (p->flags & VAMS_PARAM_HI_INCLUSIVE) ? ']' : ')');
  say(report, size, text);
}
/* An integer parameter holds a whole number that fits 32 bits (Verilog-A `integer`). */
static int integral(double v) {
  return v == floor(v) && v >= -2147483648.0 && v <= 2147483647.0;
}

/* ---- cards ---------------------------------------------------------------------------------- */

static void card_init(const vams_model* m, void* card) {
  vams_dev_layout l = layout_of(m);
  memset(card, 0, l.card_size);
  vams_dev_card* c = (vams_dev_card*)card;
  c->m = m;
  c->host[VAMS_HOST_TEMPERATURE] = 300.15;
  c->host[VAMS_HOST_TNOM] = 27.0;
  c->host[VAMS_HOST_RELTOL] = 1e-3;
  c->host[VAMS_HOST_ABSTOL] = 1e-12;
  c->host[VAMS_HOST_VNTOL] = 1e-6;
  c->host[VAMS_HOST_GMIN] = 1e-12;
  c->host[VAMS_HOST_SOURCE_SCALE] = 1.0;
  c->host[VAMS_HOST_PORTS] = -1.0; /* every port connected */
  double* values = AT(double, card, l.card_values);
  const char** text = AT(const char*, card, l.card_text);
  for (uint32_t i = 0; i < m->num_params; ++i) {
    values[i] = m->param_defaults[i];
    text[i] = m->param_text_defaults ? m->param_text_defaults[i] : NULL;
    AT(double, card, l.card_out)[i] = values[i];
    AT(const char*, card, l.card_out_text)[i] = text[i];
  }
}

static int card_set(void* card, uint32_t i, double v) {
  vams_dev_card* c = (vams_dev_card*)card;
  if (i >= c->m->num_params || is_string(c->m, i)) return -1;
  vams_dev_layout l = layout_of(c->m);
  AT(double, card, l.card_values)[i] = v;
  AT(uint8_t, card, l.card_given)[i] = 1;
  c->prepared = 0;
  return 0;
}
static int card_set_text(void* card, uint32_t i, const char* text) {
  vams_dev_card* c = (vams_dev_card*)card;
  if (i >= c->m->num_params || !is_string(c->m, i)) return -1;
  vams_dev_layout l = layout_of(c->m);
  AT(const char*, card, l.card_text)[i] = text;
  AT(uint8_t, card, l.card_given)[i] = 1;
  c->prepared = 0;
  return 0;
}
static void card_set_host(void* card, uint32_t field, double v) {
  vams_dev_card* c = (vams_dev_card*)card;
  if (field < VAMS_HOST_FIELDS) c->host[field] = v;
  c->prepared = 0;
}
static double card_get(const void* card, uint32_t i) {
  const vams_dev_card* c = (const vams_dev_card*)card;
  if (i >= c->m->num_params) return NAN;
  double v = CAT(double, card, layout_of(c->m).card_out)[i];
  return is_long(c->m, i) ? long_number(v) : v;
}
static const char* card_get_text(const void* card, uint32_t i) {
  const vams_dev_card* c = (const vams_dev_card*)card;
  if (i >= c->m->num_params) return NULL;
  return CAT(text_ptr, card, layout_of(c->m).card_out_text)[i];
}
static int card_given(const void* card, uint32_t i) {
  const vams_dev_card* c = (const vams_dev_card*)card;
  if (i >= c->m->num_params) return 0;
  return CAT(uint8_t, card, layout_of(c->m).card_given)[i] != 0;
}

/* Checks one value of parameter i (shape, type, and range unless the set-up code checks
 * ranges); 0 or VAMS_CARD_*. */
static uint32_t check_value(const vams_model* m, uint32_t i, double v, int given, char* report, uint32_t size) {
  char text[400];
  if (is_string(m, i)) return VAMS_CARD_OK;
  if (is_long(m, i) && !given) v = long_number(v); /* the default card's bits */
  if (given && m->param_info && (m->param_info[i].flags & VAMS_PARAM_SHAPE) && !(v == m->param_defaults[i])) {
    snprintf(text, sizeof text,
             "`%s`: parameter `%s` = %.17g: its value %.17g was used at compile time (`vera --param %s=%.17g` builds "
             "the model with this one)\n",
             m->name, m->param_names[i], v, m->param_defaults[i], m->param_names[i], v);
    say(report, size, text);
    return VAMS_CARD_SHAPE;
  }
  if (is_integer(m, i) && !integral(v)) {
    snprintf(text, sizeof text, "`%s`: parameter `%s` = %.17g is not a 32-bit integer\n", m->name, m->param_names[i],
             v);
    say(report, size, text);
    return VAMS_CARD_TYPE;
  }
  if (!m->param_setup && !in_range(m, i, v)) {
    range_report(m, i, v, report, size);
    return VAMS_CARD_RANGE;
  }
  return VAMS_CARD_OK;
}

/* The values a model uses from the ones given: the module's set-up code (dependent
 * defaults, range checks) if it has one, else the given values and constant defaults.
 * An integer that is given is reduced to 32 bits as the interpreter does it (a whole
 * number keeps its low 32 bits, a fraction rounds and saturates). */
static uint32_t compute_card(const vams_model* m, const double* in, const char* const* in_text, const uint8_t* given,
                             double* out, const char** out_text, char* report, uint32_t size) {
  uint32_t n = m->num_params;
  if (!m->param_setup) {
    for (uint32_t i = 0; i < n; ++i)
      out[i] = is_long(m, i) && given[i] ? long_bits(in[i]) : in[i], out_text[i] = in_text[i];
    return VAMS_CARD_OK;
  }
  double* reduced = (double*)calloc(n ? n : 1, sizeof(double));
  uint8_t* refused = (uint8_t*)calloc(n ? n : 1, 1);
  if (!reduced || !refused) {
    free(reduced), free(refused);
    say(report, size, "out of memory\n");
    return VAMS_CARD_TYPE;
  }
  for (uint32_t i = 0; i < n; ++i) {
    double v = in[i];
    if (is_integer(m, i) && given[i]) {
      if (v == trunc(v) && fabs(v) < 9.2e18)
        v = (double)(int32_t)(uint32_t)(uint64_t)(int64_t)v;
      else
        v = isnan(v)                    ? 0.0
            : round(v) >= 2147483647.0  ? 2147483647.0
            : round(v) <= -2147483648.0 ? -2147483648.0
                                        : round(v);
    }
    if (is_long(m, i) && given[i]) v = long_bits(v);
    reduced[i] = v;
    out[i] = m->param_defaults[i];
    out_text[i] = m->param_text_defaults ? m->param_text_defaults[i] : NULL;
  }
  uint32_t status = m->param_setup(reduced, in_text, given, out, out_text, refused);
  uint32_t result = VAMS_CARD_OK;
  if (status) {
    char text[300];
    snprintf(text, sizeof text, "`%s`: the parameters cannot be evaluated\n", m->name);
    say(report, size, text);
    result = VAMS_CARD_RANGE;
  }
  for (uint32_t i = 0; i < n; ++i)
    if (refused[i]) {
      range_report(m, i, is_long(m, i) ? long_number(out[i]) : out[i], report, size);
      result = VAMS_CARD_RANGE;
    }
  free(reduced), free(refused);
  return result;
}

/* The simulator parameters (LRM 9.15) a host gives with its card. */
static const struct {
  const char* name;
  uint32_t field;
} host_simparams[] = {{"gmin", VAMS_HOST_GMIN},     {"reltol", VAMS_HOST_RELTOL},
                      {"abstol", VAMS_HOST_ABSTOL}, {"vntol", VAMS_HOST_VNTOL},
                      {"tnom", VAMS_HOST_TNOM},     {"sourceScaleFactor", VAMS_HOST_SOURCE_SCALE}};
enum { HOST_SIMPARAMS = sizeof host_simparams / sizeof *host_simparams };
/* ... those that the default of a parameter reads: parameters of the model, `$simparam.tnom`, unless the card gives them.
 * A cell of `given` is 2 where the host has given it: the next card_prepare asks again. */
enum { GIVEN_BY_HOST = 2 };
static void parameters_of_host(vams_dev_card* c, double* values, uint8_t* given) {
  static const char prefix[] = "$simparam.";
  for (uint32_t i = 0; i < c->m->num_params; ++i) {
    if (given[i] == 1 || strncmp(c->m->param_names[i], prefix, sizeof prefix - 1) != 0) continue;
    for (uint32_t j = 0; j < HOST_SIMPARAMS; ++j)
      if (strcmp(c->m->param_names[i] + sizeof prefix - 1, host_simparams[j].name) == 0)
        values[i] = c->host[host_simparams[j].field], given[i] = GIVEN_BY_HOST;
  }
}

/* Prepare the card: (dependent defaults: the descriptor holds constants, see the notes),
 * shape, type and range checks. The first problem's code is returned; every problem is
 * reported. */
static uint32_t card_prepare(void* card, char* report, uint32_t size) {
  vams_dev_card* c = (vams_dev_card*)card;
  const vams_model* m = c->m;
  vams_dev_layout l = layout_of(m);
  double* values = AT(double, card, l.card_values);
  uint8_t* given = AT(uint8_t, card, l.card_given);
  if (report && size) report[0] = 0;
  parameters_of_host(c, values, given);
  uint32_t result = VAMS_CARD_OK;
  for (uint32_t i = 0; i < m->num_params; ++i) {
    uint32_t r = check_value(m, i, values[i], given[i], report, size);
    if (r && !result) result = r;
  }
  if (!result)
    result = compute_card(m, values, AT(const char*, card, l.card_text), given, AT(double, card, l.card_out),
                          AT(const char*, card, l.card_out_text), report, size);
  c->prepared = result == VAMS_CARD_OK;
  static atomic_uint_least64_t editions;
  const uint64_t edition = atomic_fetch_add_explicit(&editions, 1, memory_order_relaxed) + 1;
  c->edition = edition <= UINT32_MAX ? (uint32_t)edition : 0;
  return result;
}

/* ---- instances ------------------------------------------------------------------------------ */

static vams_dev_layout inst_layout(const vams_dev_instance* d) {
  return layout_of(d->m);
}

static void instance_create(const vams_model* m, void* inst) {
  memset(inst, 0, layout_of(m).inst_size);
  ((vams_dev_instance*)inst)->m = m;
}

static int instance_set(void* inst, uint32_t i, double v) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  if (!d->m || (inst_layout(d).share & VAMS_DEV_SHARE) || i > d->m->num_params + 1 ||
      (i < d->m->num_params && is_string(d->m, i)))
    return -1;
  vams_dev_layout l = inst_layout(d);
  AT(double, inst, l.inst_over)[i] = v;
  AT(uint8_t, inst, l.inst_over_given)[i] = 1;
  return 0;
}
static int instance_set_text(void* inst, uint32_t i, const char* text) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  if (!d->m || (inst_layout(d).share & VAMS_DEV_SHARE) || i >= d->m->num_params || !is_string(d->m, i)) return -1;
  vams_dev_layout l = inst_layout(d);
  AT(const char*, inst, l.inst_over_text)[i] = text;
  AT(uint8_t, inst, l.inst_over_given)[i] = 1;
  return 0;
}

static void op_states_clear(vams_dev_instance* d, const vams_dev_layout* l) {
  vams_op_state* acc = AT(vams_op_state, d, l->inst_op_acc);
  vams_op_state* next = AT(vams_op_state, d, l->inst_op_next);
  for (uint32_t k = 0; k < d->m->num_op_sites; ++k) {
    vams_op_state_free(&acc[k]);
    vams_op_state_free(&next[k]);
    memset(&acc[k], 0, sizeof acc[k]);
    memset(&next[k], 0, sizeof next[k]);
  }
}

static void init_state(void* inst) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  const vams_model* m = d->m;
  vams_dev_layout l = inst_layout(d);
  double* prev = AT(double, inst, l.inst_prev);
  double* next = AT(double, inst, l.inst_next);
  for (uint32_t k = 0; k < m->num_state; ++k) prev[k] = m->state_init ? m->state_init[k] : 0.0;
  if (m->num_state) memcpy(next, prev, 8u * m->num_state);
  op_states_clear(d, &l);
  if (d->ctx) vams_ctx_reset(d->ctx);
  memset(AT(double, inst, l.inst_lim_prev), 0, 8u * m->num_limits);
  memset(AT(double, inst, l.inst_lim_next), 0, 8u * m->num_limits);
  d->has_accepted = 0;
  d->restart = 0;
  d->t_accepted = d->t_eval = 0.0;
  d->env.analog_initial = 1; /* the analog initial blocks run until the first accepted point (LRM 5.2.1) */
  d->reject = 0;
  d->retry_at = NAN;
  d->breakpoint = INFINITY;
  d->bound_step = INFINITY;
  d->last_status = 0;
}

static void instance_free(void* inst) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  if (!d->m) return;
  vams_dev_layout l = inst_layout(d);
  op_states_clear(d, &l);
  if (d->owned) {
    vams_dev_disown(d->owned); /* the context too */
    d->owned = NULL, d->texts = NULL, d->row = d->cache = NULL;
  } else if (d->ctx) {
    vams_ctx_free(d->ctx);
  }
  d->ctx = NULL;
  d->ready = 0;
}

static uint32_t run(vams_dev_instance* d, const double* x, vams_sim_state sim, uint32_t flags, double* RES, double* CHG,
                    double* JR, double* JQ);

/* VAMS_DEV_NOISE_LATER: the noise at the last evaluated point, computed when a host asks (noise_psd), and before anything
 * changes that the evaluation had: the accepted state, the step, the card, what the simulator publishes. */
static void noise_later(vams_dev_instance* d) {
  if (!d->noise_due) return;
  d->noise_due = 0;
  const vams_dev_layout l = inst_layout(d);
  d->env.noise = AT(double, d, l.inst_noise);
  d->m->eval_nodes_noise(AT(double, d, l.inst_noise_at), d->row, d->cache, d->temperature, d->t_eval,
                         AT(double, d, l.inst_prev), &d->env);
  d->env.noise = NULL;
}

/* The parameters as an instance uses them: the card's, with its own over them. */
static uint32_t row_values(const vams_model* m, const void* card, const vams_dev_override* over, uint32_t num_over,
                           uint8_t* given, double* row, const char** row_text, char* report, uint32_t size) {
  const vams_dev_layout l = layout_of(m);
  const uint32_t n = m->num_params;
  uint32_t result = VAMS_CARD_OK;
  double* in = (double*)malloc(8u * (n ? n : 1));
  const char** in_text = (const char**)malloc(sizeof(char*) * (n ? n : 1));
  if (!in || !in_text) {
    free(in), free((void*)in_text);
    return VAMS_CARD_TYPE;
  }
  memcpy(in, CAT(double, card, l.card_values), 8u * n);
  memcpy((void*)in_text, CAT(text_ptr, card, l.card_text), sizeof(char*) * n);
  memcpy(given, CAT(uint8_t, card, l.card_given), n);
  for (uint32_t i = 0; i < n; ++i) given[i] = given[i] != 0;
  for (uint32_t k = 0; k < num_over; ++k) {
    const uint32_t i = over[k].param;
    if (is_string(m, i))
      in_text[i] = over[k].text ? over[k].text : in_text[i];
    else
      in[i] = over[k].value;
    given[i] = 1;
    uint32_t r = check_value(m, i, in[i], 1, report, size);
    if (r && !result) result = r;
  }
  if (!result) result = compute_card(m, in, in_text, given, row, row_text, report, size);
  free(in), free((void*)in_text);
  return result;
}

/* What evaluations only read, while a set-up computes it: in the instance, or (VAMS_DEV_SHARE) in new blocks that
 * become the instance's or go. */
typedef struct setup_work {
  vams_dev_shared *block, *of_card; /* the instance's block, and the part of the cache its card has; or null */
  void* scratch;                    /* the row and its texts where no kernel reads them; or null */
  double *row, *cache;
  const char** text;
  uint8_t *given, *ports;
  void* recipe; /* what the block is computed from (recipe_of); or null */
  uint32_t recipe_size;
} setup_work;
static void work_drop(setup_work* w) {
  free(w->block), free(w->of_card), free(w->scratch), free(w->recipe);
}
static int work_begin(setup_work* w, vams_dev_instance* d, const vams_model* m, const vams_dev_layout* l) {
  char* into = (char*)d;
  if (l->share & VAMS_DEV_SHARE) {
    const int keeps_row = (l->share & VAMS_DEV_SHARE_ROW) != 0;
    w->block = vams_dev_block_new(m, l->shared_size);
    if (l->shared_card) w->of_card = vams_dev_block_new(m, 8u * m->num_cache); /* the whole cache first */
    if (!keeps_row) w->scratch = malloc((8u + sizeof(char*)) * ((size_t)m->num_params + 1));
    if (!d->owned || !w->block || (l->shared_card && !w->of_card) || (!keeps_row && !w->scratch)) return -1;
    into = vams_dev_block_bytes(w->block);
  }
  w->row = w->scratch ? (double*)w->scratch : AT(double, into, l->inst_row);
  w->text = w->scratch ? (const char**)(w->row + m->num_params) : AT(const char*, into, l->inst_text);
  w->given = AT(uint8_t, into, l->inst_given);
  w->ports = AT(uint8_t, into, l->inst_ports);
  w->cache = w->of_card ? (double*)vams_dev_block_bytes(w->of_card) : AT(double, into, l->inst_cache);
  return 0;
}
/* The instance reads this block from now on, and holds it. */
static void take_block(vams_dev_instance* d, const vams_dev_layout* l, vams_dev_shared* block) {
  vams_dev_own_block(d->owned, block);
  char* into = vams_dev_block_bytes(block);
  d->row = (l->share & VAMS_DEV_SHARE_ROW) ? AT(double, into, l->inst_row) : NULL;
  d->cache = AT(double, into, l->inst_cache);
  d->env.param_given = AT(uint8_t, into, l->inst_given);
  d->env.port_connected = AT(uint8_t, into, l->inst_ports);
  d->env.param_text = d->row ? AT(const char*, into, l->inst_text) : NULL;
}
/* The computed values become the instance's: equal blocks are one. */
static int work_adopt(setup_work* w, vams_dev_instance* d, const vams_model* m, const vams_dev_layout* l) {
  if (!w->block) {
    d->row = w->row, d->cache = w->cache;
    return 0;
  }
  char* into = vams_dev_block_bytes(w->block);
  double* cache = AT(double, into, l->inst_cache);
  if (w->of_card) { /* the card's part in a block of its own, by its address in cell 0 */
    memcpy(cache + 1, w->cache + l->shared_card, 8u * (size_t)(m->num_cache - l->shared_card));
    vams_dev_shared* of_card = vams_dev_block_share(w->of_card, 8u * l->shared_card, NULL);
    w->of_card = NULL;
    if (!of_card) return -1;
    const void* at = vams_dev_block_bytes(of_card);
    memcpy(cache, &at, sizeof at);
    w->block = vams_dev_block_share(w->block, l->shared_size, of_card);
  } else {
    w->block = vams_dev_block_share(w->block, l->shared_size, NULL);
  }
  if (!w->block) return -1;
  take_block(d, l, w->block);
  if (w->recipe) vams_dev_block_remember(w->block, w->recipe, w->recipe_size);
  w->block = NULL;
  return 0;
}
/* All that a shared block follows from: the card as card_prepare left it, and what is the instance's own. Not where a text is given
 * per instance (null then, or without memory). */
typedef struct vams_dev_recipe {
  const vams_model* m;
  uint64_t edition, ports;
  uint32_t connected, num_over;
  double temperature, mfactor;
  struct {
    uint64_t param;
    double value;
  } over[];
} vams_dev_recipe;
static vams_dev_recipe* recipe_of(const vams_dev_card* c, uint32_t connected, uint64_t ports, double temperature,
                                  double mfactor, const vams_dev_override* over, uint32_t num_over, uint32_t* size) {
  for (uint32_t k = 0; k < num_over; ++k)
    if (is_string(c->m, over[k].param)) return NULL;
  *size = (uint32_t)(sizeof(vams_dev_recipe) + num_over * sizeof(((vams_dev_recipe*)0)->over[0]));
  vams_dev_recipe* r = c->edition ? (vams_dev_recipe*)malloc(*size) : NULL;
  if (!r) return NULL;
  r->m = c->m, r->edition = c->edition, r->ports = ports, r->connected = connected, r->num_over = num_over;
  r->temperature = temperature, r->mfactor = mfactor;
  for (uint32_t k = 0; k < num_over; ++k) r->over[k].param = over[k].param, r->over[k].value = over[k].value;
  return r;
}

static void make_context(vams_dev_instance* d, const vams_model* m) {
  d->ctx = vams_ctx_new();
  if (d->owned) d->owned->ctx = d->ctx;
  char cell[256];
  snprintf(cell, sizeof cell, "work.%s", m->name);
  vams_str hier = {m->name, strlen(m->name)}, lib = {cell, strlen(cell)};
  vams_ctx_set_names(d->ctx, hier, lib);
}
/* The run-time library's view, fixed for the instance's life. */
static void make_env(vams_dev_instance* d, const vams_dev_card* c, const vams_dev_layout* l, const setup_work* w) {
  const vams_model* m = c->m;
  vams_env* e = &d->env;
  memset(e, 0, sizeof *e);
  e->step = &d->step;
  e->ctx = d->ctx;
  e->op_acc = AT(vams_op_state, d, l->inst_op_acc);
  e->op_next = AT(vams_op_state, d, l->inst_op_next);
  e->param_given = w->given;
  e->port_connected = w->ports;
  e->mfactor = d->mfactor;
  e->param_text = w->text;
  e->lim_prev = AT(double, d, l->inst_lim_prev);
  e->lim_next = AT(double, d, l->inst_lim_next);
  e->ac = m->num_ac ? AT(double, d, l->inst_ac) : NULL;
  e->ac_dyn = m->num_ac_dyn ? AT(double, d, l->inst_ac_dyn) : NULL;
  e->ac_dyn_site = m->num_ac_dyn_sites ? AT(double, d, l->inst_ac_dyn_site) : NULL;
  /* the noise belongs to an observer, or to noise_later */
  const int own_noise = m->num_noise && !(l->share & (VAMS_DEV_OBSERVED | VAMS_DEV_NOISE_LATER));
  e->noise = own_noise ? AT(double, d, l->inst_noise) : NULL;
  if (!(l->share & VAMS_DEV_SHARE)) {
    e->lim_rhs = AT(double, d, l->inst_lim_rhs);
    e->lim_rhs_q = AT(double, d, l->inst_lim_rhs_q);
    e->flow_mode = m->num_flows ? AT(uint8_t, d, l->inst_flow_mode) : NULL;
    d->texts = AT(vams_dev_texts, d, l->inst_texts);
  }
  e->domain_errors = c->host[VAMS_HOST_DOMAIN_ERRORS] != 0.0;
  e->retry_at = NAN;
  e->breakpoint = INFINITY;
}

static double* simparam_cells(vams_dev_instance* d, const vams_model* m, const vams_dev_layout* l) {
  double* table = AT(double, d, l->inst_simparam);
  const uint64_t absent = VAMS_SIMPARAM_ABSENT;
  for (uint32_t k = 0; k < m->num_simparams; ++k) memcpy(&table[k], &absent, sizeof absent);
  d->env.simparam = table;
  return table;
}
/* The names the model reads, without a context. */
static void simparams_of_host(vams_dev_instance* d, const vams_dev_card* c, const vams_dev_layout* l) {
  double* table = simparam_cells(d, c->m, l);
  for (uint32_t k = 0; k < c->m->num_simparams; ++k)
    for (uint32_t j = 0; j < HOST_SIMPARAMS; ++j)
      if (strcmp(host_simparams[j].name, c->m->simparams[k]) == 0) table[k] = c->host[host_simparams[j].field];
}
/* ... and with one, which may know more of them from before. */
static void simparams_of_context(vams_dev_instance* d, const vams_dev_card* c, const vams_dev_layout* l) {
  for (uint32_t j = 0; j < HOST_SIMPARAMS; ++j) {
    vams_str name = {host_simparams[j].name, strlen(host_simparams[j].name)};
    vams_ctx_set_simparam(d->ctx, name, c->host[host_simparams[j].field]);
  }
  double* table = simparam_cells(d, c->m, l);
  for (uint32_t k = 0; k < c->m->num_simparams; ++k) (void)vams_ctx_get_simparam(d->ctx, c->m->simparams[k], &table[k]);
  d->env.ctx_used = 1; /* what the instance's last life left in the context */
}

/* Collapsing: a branch whose potential contribution is a constant 0 V under conditions the card decides
 * (vams_collapsible) is a short if, at one static evaluation, it is a potential source. The evaluation leaves no trace
 * (init_state again). */
static int decide_collapsing(vams_dev_instance* d, const vams_model* m, const vams_dev_layout* l) {
  enum { ZERO_POTENTIAL = 4 }; /* of vams_env.flow_mode */
  uint8_t* collapsed = AT(uint8_t, d, l->inst_collapsed);
  memset(collapsed, 0, m->num_collapsible);
  if (!m->num_collapsible) return 0;
  const size_t nodes = m->num_nodes ? m->num_nodes : 1;
  /* the point, then what an evaluation writes */
  double* x = (double*)calloc(4 * nodes + m->num_jac_entries + m->num_flows, sizeof(double));
  if (!x) return -1;
  vams_env* e = &d->env;
  const int shared = (l->share & VAMS_DEV_SHARE) != 0;
  if (shared) {
    e->lim_rhs = x + 2 * nodes, e->lim_rhs_q = x + 3 * nodes;
    e->flow_mode = (uint8_t*)(x + 4 * nodes + m->num_jac_entries);
  }
  const vams_sim_state sim = {0.0, 0.0, VAMS_SIM_STATIC, 1, 0, 1, 1};
  run(d, x, sim, VAMS_EVAL_RESIST_ONLY, x + nodes, NULL, x + 4 * nodes, NULL);
  for (uint32_t k = 0; k < m->num_collapsible; ++k) {
    const uint32_t flow = m->collapsible[k].flow, f = flow >= m->num_nets ? flow - m->num_nets : 0;
    collapsed[k] = f < m->num_flows && e->flow_mode[f] == ZERO_POTENTIAL;
  }
  if (shared) e->lim_rhs = e->lim_rhs_q = NULL, e->flow_mode = NULL;
  free(x);
  init_state(d);
  d->latch = 0;
  return 0;
}

/* The card's values into the instance (instance_init; instance_rebind with keep = 1: the
 * state, the analysis and the collapsing decision stay as they are). */
static uint32_t bind_instance(vams_dev_instance* d, const void* card, uint32_t connected, const vams_dev_override* over,
                              uint32_t num_over, double mfactor, double temperature, char* report, uint32_t size,
                              int keep) {
  const vams_dev_card* c = (const vams_dev_card*)card;
  const vams_model* m = c->m;
  const vams_dev_layout l = layout_of(m);
  noise_later(d);
  d->card = card;
  d->ready = 0;
  if (!c->prepared) {
    say(report, size, "instance_init: the card was not prepared (card_prepare)\n");
    return VAMS_CARD_UNPREPARED;
  }
  if (connected > m->num_terminals) {
    char text[300];
    snprintf(text, sizeof text, "`%s`: %u ports connected, the module has %u\n", m->name, connected, m->num_terminals);
    say(report, size, text);
    return VAMS_CARD_PORTS;
  }
  const double host_ports = c->host[VAMS_HOST_PORTS];
  const uint64_t mask = host_ports < 0 ? ~(uint64_t)0 : (uint64_t)host_ports;
  setup_work w;
  memset(&w, 0, sizeof w);
  if ((l.share & VAMS_DEV_SHARE) && d->owned)
    w.recipe = recipe_of(c, connected, mask, temperature, mfactor, over, num_over, &w.recipe_size);
  vams_dev_shared* made = w.recipe ? vams_dev_block_made_of(w.recipe, w.recipe_size) : NULL;
  const int room = made || work_begin(&w, d, m, &l) == 0;
  const uint32_t result = made   ? VAMS_CARD_OK
                          : room ? row_values(m, card, over, num_over, w.given, w.row, w.text, report, size)
                                 : VAMS_CARD_TYPE;
  if (result) {
    work_drop(&w);
    if (!room) say(report, size, "out of memory\n");
    return result;
  }
  d->mfactor = mfactor;
  d->temperature = temperature;
  d->connected = connected;
  for (uint32_t i = 0; !made && i < m->num_terminals; ++i)
    w.ports[i] = i < connected && (i >= 64 || ((mask >> i) & 1u));
  if ((m->flags & VAMS_FLAG_NEEDS_ENV) && !(l.share & VAMS_DEV_NO_CTX) && !d->ctx) make_context(d, m);
  make_env(d, c, &l, &w);
  if (d->ctx) vams_ctx_new_card(d->ctx);
  if (l.share & VAMS_DEV_SIMPARAM) simparams_of_host(d, c, &l);
  if (made)
    take_block(d, &l, made);
  else if (m->setup_env)
    m->setup_env(w.row, d->temperature, w.cache, &d->env);
  else if (m->setup)
    m->setup(w.row, d->temperature, w.cache);
  const int adopted = made || work_adopt(&w, d, m, &l) == 0;
  work_drop(&w);
  if (adopted) {
    if (d->ctx) simparams_of_context(d, c, &l);
    d->ready = 1;
    if (keep) { /* a new card runs the analog initial blocks again (LRM 5.2.1), as a reset does */
      d->env.analog_initial = 1;
      return VAMS_CARD_OK;
    }
    init_state(d);
    if (decide_collapsing(d, m, &l) == 0) return VAMS_CARD_OK;
  }
  d->ready = 0;
  say(report, size, "out of memory\n");
  return VAMS_CARD_TYPE;
}

uint32_t vams_dev_bind(vams_dev_instance* d, const void* card, uint32_t connected, const vams_dev_override* over,
                       uint32_t num_over, double mfactor, double temperature, char* report, uint32_t size) {
  if (report && size) report[0] = 0;
  return bind_instance(d, card, connected, over, num_over, mfactor, temperature, report, size, 0);
}
void vams_dev_row(const vams_dev_instance* d, const vams_dev_override* over, uint32_t num_over, double* row,
                  const char** text) {
  const vams_model* m = d->m;
  const uint32_t n = m->num_params;
  if (d->row) {
    memcpy(row, d->row, 8u * n);
    if (text) memcpy((void*)text, (const void*)d->env.param_text, sizeof(char*) * n);
    return;
  }
  uint8_t* given = (uint8_t*)malloc((size_t)n + 1);
  const char** texts = text ? text : (const char**)malloc(sizeof(char*) * ((size_t)n + 1));
  /* it went well when the instance was set up */
  if (given && texts) (void)row_values(m, d->card, over, num_over, given, row, texts, NULL, 0);
  free(given);
  if (!text) free((void*)texts);
}

int vams_dev_keep_row(vams_dev_instance* d, const vams_dev_override* over, uint32_t num_over) {
  if (d->row) return 0;
  if (!d->owned) return -1;
  if (!d->owned->row)
    d->owned->row = (double*)vams_dev_own_part(d->owned, (8u + sizeof(char*)) * ((size_t)d->m->num_params + 1));
  double* row = d->owned->row;
  if (!row) return -1;
  const char** text = (const char**)(row + d->m->num_params);
  vams_dev_row(d, over, num_over, row, text);
  d->row = row;
  d->env.param_text = text;
  return 0;
}

/* The contract's own instances have their overrides in arrays, everything else inside. */
static uint32_t init_instance(void* inst, const void* card, uint32_t connected, char* report, uint32_t size, int keep) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  const vams_dev_card* c = (const vams_dev_card*)card;
  const vams_model* m = c->m;
  if (report && size) report[0] = 0;
  if (keep && (d->m != m || !d->ready)) keep = 0; /* nothing to keep */
  if (d->m != m) {                                /* not created for this model: start from nothing */
    if (d->m) instance_free(inst);
    instance_create(m, inst);
  }
  const vams_dev_layout l = layout_of(m);
  const uint32_t n = m->num_params;
  if (l.share & VAMS_DEV_SHARE) return VAMS_CARD_TYPE; /* vams_dev_bind's */
  const double* over = AT(double, inst, l.inst_over);
  const char* const* over_text = AT(const char*, inst, l.inst_over_text);
  const uint8_t* over_given = AT(uint8_t, inst, l.inst_over_given);
  vams_dev_override* list = (vams_dev_override*)malloc(sizeof *list * ((size_t)n + 1));
  uint32_t count = 0;
  if (!list) return VAMS_CARD_TYPE;
  for (uint32_t i = 0; i < n; ++i)
    if (over_given[i]) list[count++] = (vams_dev_override){i, over[i], over_text[i]};
  const uint32_t result =
      bind_instance(d, card, connected, list, count, over_given[n] ? over[n] : 1.0,
                    over_given[n + 1] ? over[n + 1] : c->host[VAMS_HOST_TEMPERATURE], report, size, keep);
  free(list);
  return result;
}
static uint32_t instance_init(void* inst, const void* card, uint32_t connected, char* report, uint32_t size) {
  return init_instance(inst, card, connected, report, size, 0);
}
static uint32_t instance_rebind(void* inst, const void* card, char* report, uint32_t size) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  uint32_t connected = d->m && d->ready ? d->connected : ((const vams_dev_card*)card)->m->num_terminals;
  return init_instance(inst, card, connected, report, size, 1);
}

static void collapse(const void* inst, uint32_t* target) {
  const vams_dev_instance* d = (const vams_dev_instance*)inst;
  const vams_model* m = d->m;
  const uint8_t* collapsed = CAT(uint8_t, inst, inst_layout(d).inst_collapsed);
  const uint32_t n = m->num_nodes;
  for (uint32_t i = 0; i < n; ++i) target[i] = i;
  /* A node can be in several shorts (d-fp4, fp4-fp3, ...): every group of nodes gets one
   * representative, ground or its lowest node. target[] stays resolved throughout. */
  for (uint32_t k = 0; k < m->num_collapsible; ++k) {
    const vams_collapsible* c = &m->collapsible[k];
    if (c->flow < n && (collapsed[k] || (c->flags & VAMS_COLLAPSE_FLOW))) target[c->flow] = VAMS_GROUND;
    if (!collapsed[k]) continue;
    if (c->node >= n) continue;
    const uint32_t a = target[c->node], b = c->into < n ? target[c->into] : VAMS_GROUND;
    if (a == b) continue;
    const uint32_t into = a == VAMS_GROUND || b == VAMS_GROUND ? VAMS_GROUND : a < b ? a : b, from = into == a ? b : a;
    for (uint32_t i = 0; i < n; ++i)
      if (target[i] == from) target[i] = into;
  }
}

static int set_simparam(void* inst, const char* name, double v) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  noise_later(d);
  if (d->ctx) {
    vams_str n = {name, strlen(name)};
    double was;
    if (vams_ctx_get_simparam(d->ctx, name, &was) && memcmp(&was, &v, sizeof v) == 0) return 0;
    vams_ctx_set_simparam(d->ctx, n, v);
  } else if (!d->env.simparam) {
    return -1;
  }
  for (uint32_t k = 0; k < d->m->num_simparams; ++k)
    if (strcmp(d->m->simparams[k], name) == 0) AT(double, inst, inst_layout(d).inst_simparam)[k] = v;
  return 0;
}
static int set_simparam_text(void* inst, const char* name, const char* text) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  if (!d->ctx) return -1;
  noise_later(d);
  vams_str n = {name, strlen(name)}, t = {text, strlen(text)};
  vams_ctx_set_simparam_str(d->ctx, n, t);
  return 0;
}

/* ---- evaluation ----------------------------------------------------------------------------- */

static void tell_where(vams_dev_instance* d) {
  const vams_dev_texts* t = d->texts;
  if (!t) return;
  vams_str at = {t->report_at, strlen(t->report_at)}, name = {t->analysis_name, strlen(t->analysis_name)};
  d->where_new = 0;
  vams_ctx_set_report_at(d->ctx, at);
  vams_ctx_set_analysis_name(d->ctx, name);
}

void vams_dev_ctx_use(vams_env* env) {
  if (env->ctx_used) return;
  env->ctx_used = 1;
  vams_ctx_begin(env->ctx, env->step);
}

/* A kernel's status with what the evaluation did in the context, and why it could not be completed, in
 * the reference runner's words. */
static uint32_t judge(vams_dev_instance* d, uint32_t status) {
  const vams_env* e = &d->env;
  vams_ctx* ctx = e->ctx_used ? d->ctx : NULL; /* else the evaluation did nothing with it */
  if (status & (VAMS_STATUS_INDEX | VAMS_STATUS_RUNAWAY)) status |= VAMS_STATUS_FATAL;
  vams_str why = ctx ? vams_ctx_failure(ctx) : (vams_str){"", 0};
  d->failed = why.len || (status & VAMS_STATUS_FATAL);
  if (d->failed && !d->texts) d->texts = (vams_dev_texts*)vams_dev_own_part(d->owned, sizeof(vams_dev_texts));
  if (d->failed && d->texts) {
    char* text = d->texts->failure;
    const size_t size = sizeof d->texts->failure;
    if (why.len)
      snprintf(text, size, "%.*s", (int)why.len, why.ptr);
    else if (status & VAMS_STATUS_RUNAWAY)
      snprintf(text, size, "evaluation did not finish within 200000000 instructions (a loop that never ends?)");
    else if (e->index_name)
      snprintf(text, size, "index %lld is outside array `%s`", (long long)e->index_value, e->index_name);
    else
      snprintf(text, size, "an array index is outside its variable");
  }
  if (!ctx) return status;
  const vams_outcome o = vams_ctx_outcome(ctx);
  if (o.fatal || why.len) status |= VAMS_STATUS_FATAL;
  if (o.fatal == 2) status |= VAMS_STATUS_FATAL2;
  if (o.errors) status |= VAMS_STATUS_ERROR;
  if (o.finish) status |= VAMS_STATUS_FINISH;
  if (o.stop) status |= VAMS_STATUS_STOP;
  if (o.unknown) status |= VAMS_STATUS_UNKNOWN;
  if (o.outside_domain && !o.fatal && !(status & (VAMS_STATUS_INDEX | VAMS_STATUS_RUNAWAY)))
    status |= VAMS_STATUS_DOMAIN;
  if (o.no_run) status |= VAMS_STATUS_NO_RUN;
  return status;
}

uint32_t vams_dev_evaluated(vams_dev_instance* d, uint32_t status, double t) {
  const vams_env* e = &d->env;
  status = judge(d, status);
  if (e->limited) status |= VAMS_STATUS_LIMITED;
  d->bound_step = INFINITY;
  if (e->ctx_used && d->ctx) {
    const vams_outcome o = vams_ctx_outcome(d->ctx);
    if (o.discontinuity) status |= VAMS_STATUS_DISCONTINUITY;
    if (o.veto) status |= VAMS_STATUS_VETO;
    d->bound_step = o.bound_step;
  }
  d->retry_at = e->retry_at;
  d->breakpoint = e->breakpoint;
  d->t_eval = t;
  d->last_status = status;
  d->latch |= status;
  return status;
}

static void set_step(vams_dev_instance* d, vams_sim_state sim) {
  vams_step* s = &d->step;
  s->abstime = sim.t;
  s->dt = sim.dt;
  s->t_accepted = d->t_accepted;
  s->temperature = d->temperature;
  s->has_accepted = (uint8_t)d->has_accepted;
  s->initial_step = sim.initial_step;
  s->final_step = sim.final_step;
  s->analysis = sim.kind;
  s->iteration = (int32_t)sim.iteration;
}

/* One evaluation into the given arrays, $mfactor applied, status latched. */
static uint32_t run(vams_dev_instance* d, const double* x, vams_sim_state sim, uint32_t flags, double* RES, double* CHG,
                    double* JR, double* JQ) {
  const vams_model* m = d->m;
  if (!d->ready) return VAMS_STATUS_FATAL;
  const vams_dev_layout l = inst_layout(d);
  set_step(d, sim);
  d->step.event_dt = d->restart ? sim.t - d->t_accepted : 0.0;
  vams_env* e = &d->env;
  if (d->where_new && d->ctx) tell_where(d);
  e->index_name = NULL;
  d->failed = 0;
  e->lim_flags =
      ((flags & VAMS_EVAL_INIT_LIM) ? VAMS_LIM_INIT : 0u) | ((flags & VAMS_EVAL_LIMIT) ? VAMS_LIM_ENABLE : 0u);
  e->limited = 0;
  e->retry_at = NAN;
  e->breakpoint = INFINITY;
  const int keep_q = (flags & VAMS_DEV_KEEP_LIM_Q) && (flags & VAMS_EVAL_RESIST_ONLY);
  /* a kernel with $limit writes the limiting right-hand sides whole: the reactive one only when it is reactive */
  const int resistive = (flags & VAMS_EVAL_RESIST_ONLY) || !CHG || !JQ;
  if (m->num_limits && resistive && !keep_q) memset(e->lim_rhs_q, 0, 8u * m->num_nodes);
  /* without limiting, every site keeps its access: lim_next is what the kernel writes */
  const double *row = d->row, *cache = d->cache;
  const double* prev = AT(double, d, l.inst_prev);
  double* next = AT(double, d, l.inst_next);
  uint32_t status;
  if (resistive)
    status = m->eval_nodes_resist(x, row, cache, d->temperature, sim.t, RES, JR, prev, next, e);
  else
    status = m->eval_nodes(x, row, cache, d->temperature, sim.t, RES, CHG, JR, JQ, prev, next, e);
  /* every row: the nets' (currents of mfactor devices) and the device's own equations alike */
  if (d->mfactor != 1.0) {
    double mf = d->mfactor;
    int react = !(flags & VAMS_EVAL_RESIST_ONLY) && CHG && JQ;
    for (uint32_t i = 0; i < m->num_nodes; ++i) {
      RES[i] *= mf;
      if (m->num_limits) e->lim_rhs[i] *= mf;
      if (m->num_limits && !keep_q) e->lim_rhs_q[i] *= mf;
      if (react) CHG[i] *= mf;
    }
    for (uint32_t k = 0, q = 0; k < m->num_jac_entries; ++k) {
      const vams_jacobian_entry* en = &m->jac_entries[k];
      if (en->flags & VAMS_JAC_RESIST) JR[k] *= mf;
      if (react && (en->flags & VAMS_JAC_REACT)) JQ[(l.share & VAMS_DEV_DENSE_REACT) ? q++ : k] *= mf;
    }
  }
  if (l.share & VAMS_DEV_NOISE_LATER) {
    memcpy(AT(double, d, l.inst_noise_at), x, 8u * m->num_nodes);
    d->noise_due = 1;
    if (d->env.domain_errors) noise_later(d); /* errors of the evaluation, those of the noise's arguments too */
  }
  return vams_dev_evaluated(d, status, sim.t);
}

static uint32_t eval(void* inst, const double* x, vams_sim_state sim, uint32_t flags, double* RES, double* CHG,
                     double* JR, double* JQ) {
  return run((vams_dev_instance*)inst, x, sim, flags, RES, CHG, JR, JQ);
}

/* An ac analysis around x (vams_model.eval_small_signal through the instance's card, state
 * and context): the state is read, never committed; the memory cells go to a scratch copy. */
static uint32_t small_signal(void* inst, const double* x, vams_sim_state sim, double freq, uint32_t mode,
                             double* residual, double* jac) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  const vams_model* m = d->m;
  if (!d->ready || !m->eval_small_signal) return VAMS_STATUS_FATAL;
  vams_dev_layout l = inst_layout(d);
  noise_later(d);
  sim.dt = 0.0;
  set_step(d, sim);
  /* a model without the run-time library: none (domain checks: the scratch env) */
  vams_env* e = d->ctx ? &d->env : NULL;
  if (d->where_new && d->ctx) tell_where(d);
  if (e) {
    e->index_name = NULL;
    e->retry_at = NAN;
    e->breakpoint = INFINITY;
  }
  d->failed = 0;
  const uint32_t U = m->num_nets + m->num_flows,
                 cells = (m->num_state > m->point_num_state ? m->num_state : m->point_num_state) + 1;
  double* next = (double*)calloc(cells, sizeof(double));
  if (!next) return VAMS_STATUS_FATAL;
  const double* row = d->row;
  double* cache = m->point_setup ? (double*)malloc(8u * ((size_t)m->point_num_cache + 1)) : NULL;
  if (m->point_setup && !cache) {
    free(next);
    return VAMS_STATUS_FATAL;
  }
  if (cache) m->point_setup(row, d->temperature, cache);
  const double* prev = AT(double, d, l.inst_prev);
  uint32_t status = m->eval_small_signal(x, row, cache, d->temperature, sim.t, 2.0 * 3.14159265358979323846 * freq,
                                         mode, prev, next, residual, jac, e);
  free(next), free(cache);
  if (d->mfactor != 1.0) {
    for (uint32_t i = 0; i < U; ++i) residual[i] *= d->mfactor;
    for (size_t k = 0; k < (size_t)U * 2u * (U + 1u); ++k) jac[k] *= d->mfactor;
  }
  status = judge(d, status);
  d->last_status = status;
  return status;
}

/* The noise generators' values around x (vams_model.eval_noise through the instance's card,
 * state and context): nothing is committed, the memory cells go to a scratch copy. */
static uint32_t noise_probe(void* inst, const double* x, vams_sim_state sim, int32_t probe, double* sums,
                            double* args) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  const vams_model* m = d->m;
  if (!d->ready || !m->eval_noise) return VAMS_STATUS_FATAL;
  vams_dev_layout l = inst_layout(d);
  noise_later(d);
  sim.dt = 0.0;
  set_step(d, sim);
  vams_env* e = d->ctx ? &d->env : NULL;
  if (d->ctx) {
    e->index_name = NULL;
    e->retry_at = NAN;
    e->breakpoint = INFINITY;
  }
  const uint32_t U = m->num_nets + m->num_flows,
                 cells = (m->num_state > m->point_num_state ? m->num_state : m->point_num_state) + 1;
  double* next = (double*)calloc(cells, sizeof(double));
  double* res = (double*)calloc(U ? U : 1, sizeof(double));
  double* jac = (double*)calloc((size_t)U * U + 1, sizeof(double));
  if (!next || !res || !jac || !d->row) {
    free(next), free(res), free(jac);
    return VAMS_STATUS_FATAL;
  }
  const double* row = d->row;
  const double* prev = AT(double, d, l.inst_prev);
  uint32_t status = m->eval_noise(x, row, d->temperature, sim.t, 0.0, 0, prev, next, res, jac, e, probe, sums, args);
  free(next), free(res), free(jac);
  if (status & (VAMS_STATUS_INDEX | VAMS_STATUS_RUNAWAY)) status |= VAMS_STATUS_FATAL;
  if (e && e->ctx_used && vams_ctx_failure(d->ctx).len) status |= VAMS_STATUS_FATAL;
  return status;
}

static void limit_rhs(const void* inst, double* resist, double* react) {
  const vams_dev_instance* d = (const vams_dev_instance*)inst;
  if (resist) memcpy(resist, d->env.lim_rhs, 8u * d->m->num_nodes);
  if (react) memcpy(react, d->env.lim_rhs_q, 8u * d->m->num_nodes);
}
static void seed(const void* inst, double* lim) {
  const vams_dev_instance* d = (const vams_dev_instance*)inst;
  memcpy(lim, d->env.lim_next, 8u * d->m->num_limits);
}
static void advance_iteration(void* inst) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  memcpy((void*)d->env.lim_prev, d->env.lim_next, 8u * d->m->num_limits);
}
static int check_convergence(const void* inst) {
  return !(((const vams_dev_instance*)inst)->last_status & (VAMS_STATUS_LIMITED | VAMS_STATUS_VETO));
}

/* At the solution of a point: evaluate there (the state it leaves is what a commit keeps)
 * and say whether an event lies inside the step. */
static double update_state(void* inst, const double* x, vams_sim_state sim) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  vams_dev_layout l = inst_layout(d);
  run(d, x, sim, 0, AT(double, inst, l.inst_res), AT(double, inst, l.inst_chg), AT(double, inst, l.inst_jr),
      AT(double, inst, l.inst_jq));
  d->reject = sim.dt > 0.0 && isfinite(d->retry_at) && d->retry_at < sim.t;
  return d->reject ? d->retry_at : NAN;
}

static uint32_t state_ctl(void* inst, uint32_t what) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  const vams_model* m = d->m;
  vams_dev_layout l = inst_layout(d);
  double* prev = AT(double, inst, l.inst_prev);
  double* next = AT(double, inst, l.inst_next);
  switch (what) {
    case VAMS_STATE_COMMIT: {
      if (l.share & VAMS_DEV_NOISE_STATE) noise_later(d);
      if (m->num_state) memcpy(prev, next, 8u * m->num_state);
      vams_op_state* acc = AT(vams_op_state, inst, l.inst_op_acc);
      const vams_op_state* nx = AT(vams_op_state, inst, l.inst_op_next);
      for (uint32_t k = 0; k < m->num_op_sites; ++k) vams_op_state_copy(&acc[k], &nx[k]);
      if (d->ctx) vams_ctx_accept(d->ctx);
      d->t_accepted = d->t_eval;
      d->has_accepted = 1;
      d->env.analog_initial = 0;
      d->reject = 0;
      d->restart = 0;
      return 0;
    }
    case VAMS_STATE_COMMIT_WAVEFORMS: {
      vams_op_state* acc = AT(vams_op_state, inst, l.inst_op_acc);
      const vams_op_state* nx = AT(vams_op_state, inst, l.inst_op_next);
      for (uint32_t k = 0; k < m->num_op_sites; ++k)
        if (nx[k].flags & VAMS_OP_DYNAMIC) vams_op_state_copy(&acc[k], &nx[k]);
      d->restart = 1;
      return VAMS_STATE_COMMIT_WAVEFORMS;
    }
    case VAMS_STATE_KEEP_EVENTS: {
      vams_op_state* acc = AT(vams_op_state, inst, l.inst_op_acc);
      const vams_op_state* nx = AT(vams_op_state, inst, l.inst_op_next);
      for (uint32_t k = 0; k < m->num_op_sites; ++k) vams_op_keep_event(&acc[k], &nx[k]);
      return VAMS_STATE_KEEP_EVENTS;
    }
    case VAMS_STATE_REVERT:
      if (m->num_state) memcpy(next, prev, 8u * m->num_state);
      for (uint32_t k = 0; k < m->num_op_sites; ++k)
        AT(vams_op_state, inst, l.inst_op_acc)[k].flags &= (uint8_t)~VAMS_OP_HAPPENED;
      d->reject = 0;
      return 0;
    case VAMS_STATE_QUERY: return d->reject;
    default: return 0;
  }
}

static double next_breakpoint(const void* inst, double t) {
  const vams_dev_instance* d = (const vams_dev_instance*)inst;
  return d->breakpoint > t ? d->breakpoint : INFINITY;
}
static double bound_step(const void* inst) {
  return ((const vams_dev_instance*)inst)->bound_step;
}
static const char* display(const void* inst, uint32_t* length) {
  const vams_dev_instance* d = (const vams_dev_instance*)inst;
  vams_str s = {"", 0};
  if (d->ctx) s = vams_ctx_text(d->ctx);
  if (length) *length = (uint32_t)s.len;
  return s.ptr ? s.ptr : "";
}
static uint32_t status(void* inst, int clear) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  uint32_t s = d->latch;
  if (clear) d->latch = 0;
  return s;
}

/* coefficient^2 * (white power, or flicker power / f^exponent) * $mfactor */
static void noise_psd(const void* inst, double freq, double* psd) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  const vams_model* m = d->m;
  noise_later(d);
  const vams_dev_layout l = inst_layout(d);
  const double* n = d->env.noise ? d->env.noise : AT(double, d, l.inst_noise);
  for (uint32_t k = 0; k < m->num_noise; ++k) {
    double c = n[3 * k], p = n[3 * k + 1], v = c * c * p;
    if (m->noise[k].kind == VAMS_NOISE_FLICKER) v = freq > 0.0 ? v / vams_gm_pow(freq, n[3 * k + 2]) : 0.0;
    psd[k] = v * d->mfactor;
  }
}
static void ac_stim(const void* inst, double* mag_phase) {
  const vams_dev_instance* d = (const vams_dev_instance*)inst;
  const vams_model* m = d->m;
  const double* a = d->env.ac;
  for (uint32_t k = 0; k < m->num_ac; ++k) {
    mag_phase[2 * k] = a[3 * k] * a[3 * k + 1] * d->mfactor;
    mag_phase[2 * k + 1] = a[3 * k + 2];
  }
}
static void op_vars(const void* inst, double* values) {
  const vams_dev_instance* d = (const vams_dev_instance*)inst;
  /* before the first point: the variables' initial values */
  const double* accepted = CAT(double, inst, inst_layout(d).inst_prev);
  for (uint32_t k = 0; k < d->m->num_opvars; ++k)
    values[k] = d->m->opvars[k].cell < d->m->num_state ? accepted[d->m->opvars[k].cell] : 0.0;
}
/* The entries whose value does not depend on the unknowns: one evaluation at x = 0. */
static void const_jacobian(const void* inst, double* JR, double* JQ) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  const vams_model* m = d->m;
  vams_dev_layout l = inst_layout(d);
  double* x = (double*)calloc(m->num_nodes ? m->num_nodes : 1, sizeof(double));
  if (!x) return;
  uint32_t latch = d->latch, last = d->last_status;
  vams_sim_state sim = {0.0, 0.0, VAMS_SIM_STATIC, 0, 0, 0, 1};
  double* jr = AT(double, inst, l.inst_jr);
  double* jq = AT(double, inst, l.inst_jq);
  memset(jr, 0, 8u * m->num_jac_entries);
  memset(jq, 0, 8u * m->num_jac_entries);
  run(d, x, sim, 0, AT(double, inst, l.inst_res), AT(double, inst, l.inst_chg), jr, jq);
  d->latch = latch, d->last_status = last;
  free(x);
  for (uint32_t k = 0; k < m->num_jac_entries; ++k) {
    uint32_t f = m->jac_entries[k].flags;
    if ((f & VAMS_JAC_RESIST) && VAMS_JAC_RESIST_TIME(f) != VAMS_TIME_BIAS && JR) JR[k] = jr[k];
    if ((f & VAMS_JAC_REACT) && VAMS_JAC_REACT_TIME(f) != VAMS_TIME_BIAS && JQ) JQ[k] = jq[k];
  }
}

/* absdelay in a small-signal analysis: what to add to G + j omega C at each ac_dyn entry,
 * coefficient * (e^{-j omega td} - the large-signal partial the Jacobian already has). */
static void ac_dyn(const void* inst, double omega, double* re, double* im) {
  const vams_dev_instance* d = (const vams_dev_instance*)inst;
  const vams_model* m = d->m;
  for (uint32_t k = 0; k < m->num_ac_dyn; ++k) {
    uint32_t s = m->ac_dyn[k].site;
    double a = d->env.ac_dyn[k] * d->mfactor, td = d->env.ac_dyn_site[2 * s], p = d->env.ac_dyn_site[2 * s + 1];
    re[k] = a * (vams_gm_cos(omega * td) - p);
    im[k] = -a * vams_gm_sin(omega * td);
  }
}

static void set_where(void* inst, const char* report_at, const char* analysis_name) {
  vams_dev_instance* d = (vams_dev_instance*)inst;
  vams_dev_texts* t = d->texts ? d->texts : (vams_dev_texts*)vams_dev_own_part(d->owned, sizeof(vams_dev_texts));
  if (!(d->texts = t)) return;
  snprintf(t->report_at, sizeof t->report_at, "%s", report_at ? report_at : "");
  snprintf(t->analysis_name, sizeof t->analysis_name, "%s", analysis_name ? analysis_name : "");
  d->where_new = 1;
}
static const char* eval_text(const void* inst, uint32_t what, uint32_t index, uint32_t* length) {
  const vams_dev_instance* d = (const vams_dev_instance*)inst;
  vams_str s = {NULL, 0};
  switch (what) {
    case VAMS_TEXT_DEBUG:
      if (d->ctx) s = vams_ctx_debug_text(d->ctx);
      break;
    case VAMS_TEXT_FAILURE:
      if (d->failed && d->texts) s.ptr = d->texts->failure, s.len = strlen(s.ptr);
      break;
    case VAMS_TEXT_MESSAGE: {
      uint32_t n = d->ctx ? (uint32_t)vams_ctx_message_count(d->ctx) : 0u;
      static const char unsettled[] =
          "a branch flow that is read depends on itself: its value did not settle in 8 passes";
      if (index < n)
        s = vams_ctx_message(d->ctx, index);
      else if (index == n && (d->last_status & VAMS_STATUS_UNSETTLED))
        s.ptr = unsettled, s.len = sizeof unsettled - 1;
      break;
    }
    default: break;
  }
  if (length) *length = (uint32_t)s.len;
  return s.ptr && (s.len || what == VAMS_TEXT_DEBUG) ? s.ptr : NULL;
}
static double retry_at(const void* inst) {
  return ((const vams_dev_instance*)inst)->retry_at;
}
static double* state(void* inst, uint32_t which) {
  vams_dev_layout l = inst_layout((vams_dev_instance*)inst);
  return which == 0   ? AT(double, inst, l.inst_prev)
         : which == 1 ? AT(double, inst, l.inst_next)
         : which == 2 ? (double*)(void*)((vams_dev_instance*)inst)->ctx
                      : NULL;
}

const vams_contract vams_dev_contract = {
    card_init,
    card_set,
    card_set_text,
    card_set_host,
    card_get,
    card_get_text,
    card_given,
    card_prepare,
    instance_create,
    instance_set,
    instance_set_text,
    instance_init,
    instance_free,
    collapse,
    set_simparam,
    set_simparam_text,
    init_state,
    eval,
    limit_rhs,
    seed,
    advance_iteration,
    check_convergence,
    update_state,
    state_ctl,
    next_breakpoint,
    bound_step,
    display,
    status,
    noise_psd,
    ac_stim,
    op_vars,
    const_jacobian,
    ac_dyn,
    instance_rebind,
    set_where,
    eval_text,
    retry_at,
    state,
    small_signal,
    noise_probe,
    vams_dev_batch_parallel,
};
