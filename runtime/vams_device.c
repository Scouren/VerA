/* libvamsdev: the device contract (vams_model.h, "the device contract") over a module's
 * generated kernels and tables. See vams_device.h for the layering.
 *
 * Cards and instances are bytes the host allocates; vams_dev_layout_of places the arrays.
 * An instance keeps what VerA's contract keeps per instance: its parameter row and setup
 * cache, the state the last accepted point left (memory variables, operator sites, the
 * run-time library's context), the limited values of the last iterate, and what the last
 * evaluation produced for the host (limiting right-hand sides, noise and AC coefficients,
 * the flow modes that decide collapsing, the status latch).
 *
 * $mfactor: every row (currents and charges, the Jacobian, the limiting right-hand sides),
 * AC stimuli and noise power are multiplied by it. A flow or implicit row is an equation
 * of the device, which the factor does not change (VerA leaves those rows unscaled; the
 * solution is the same). Op-vars are reported without it.
 */
#include "vams_device.h"
#include "vams_gm.h"
#include "vams_pool.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define AT(type, base, offset) ((type*)((char*)(base) + (offset)))
#define CAT(type, base, offset) ((const type*)((const char*)(base) + (offset)))
typedef const char*
    text_ptr; /* CAT(text_ptr, ...) is `const char* const*`; a `const char*` type argument would repeat the const */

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
             "`%s`: parameter `%s` = %.17g: its value %.17g was used at compile time (`vamsc --param %s=%.17g` builds "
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

/* Prepare the card: (dependent defaults: the descriptor holds constants, see the notes),
 * shape, type and range checks. The first problem's code is returned; every problem is
 * reported. */
static uint32_t card_prepare(void* card, char* report, uint32_t size) {
  vams_dev_card* c = (vams_dev_card*)card;
  const vams_model* m = c->m;
  vams_dev_layout l = layout_of(m);
  const double* values = AT(double, card, l.card_values);
  const uint8_t* given = AT(uint8_t, card, l.card_given);
  if (report && size) report[0] = 0;
  uint32_t result = VAMS_CARD_OK;
  for (uint32_t i = 0; i < m->num_params; ++i) {
    uint32_t r = check_value(m, i, values[i], given[i], report, size);
    if (r && !result) result = r;
  }
  if (!result)
    result = compute_card(m, values, AT(const char*, card, l.card_text), given, AT(double, card, l.card_out),
                          AT(const char*, card, l.card_out_text), report, size);
  c->prepared = result == VAMS_CARD_OK;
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

/* The run-time library's contexts of the instances, kept so that the library can free the
 * ones no host freed: OSDI 0.4 has no call that ends an instance (the simulator frees the
 * instance's memory itself), so an OSDI device's context is freed when the library is
 * unloaded (or the program ends). A host of the contract frees it with instance_free. */
static struct {
  atomic_flag lock;
  vams_ctx** list;
  size_t count, cap;
} live_ctx = {ATOMIC_FLAG_INIT, NULL, 0, 0};
static void live_lock(void) {
  while (atomic_flag_test_and_set_explicit(&live_ctx.lock, memory_order_acquire)) {
  }
}
static void live_unlock(void) {
  atomic_flag_clear_explicit(&live_ctx.lock, memory_order_release);
}
static vams_ctx* ctx_new_tracked(void) {
  vams_ctx* c = vams_ctx_new();
  live_lock();
  if (live_ctx.count == live_ctx.cap) {
    size_t cap = live_ctx.cap ? 2 * live_ctx.cap : 16;
    vams_ctx** grown = (vams_ctx**)realloc(live_ctx.list, cap * sizeof *grown);
    if (grown) live_ctx.list = grown, live_ctx.cap = cap;
  }
  if (live_ctx.count < live_ctx.cap) live_ctx.list[live_ctx.count++] = c;
  live_unlock();
  return c;
}
static void ctx_free_tracked(vams_ctx* c) {
  live_lock();
  for (size_t k = live_ctx.count; k-- > 0;)
    if (live_ctx.list[k] == c) {
      live_ctx.list[k] = live_ctx.list[--live_ctx.count];
      break;
    }
  live_unlock();
  vams_ctx_free(c);
}
__attribute__((destructor)) static void free_untracked_contexts(void) {
  live_lock();
  for (size_t k = 0; k < live_ctx.count; ++k) vams_ctx_free(live_ctx.list[k]);
  free(live_ctx.list);
  live_ctx.list = NULL, live_ctx.count = live_ctx.cap = 0;
  live_unlock();
}

/* ---- what instances share, and have outside themselves (VAMS_DEV_SHARE) ------------------------------
 * Two hash tables under one lock, which is held for a few loads and stores: the blocks by their contents, the
 * instances' records by the 512 bytes their place begins in. */
typedef struct vams_dev_shared {
  struct vams_dev_shared* next;
  struct vams_dev_shared* card; /* the block this one points to, and holds */
  const vams_model* m;
  uint64_t hash;
  uint32_t refs, size;
  /* the block follows, at a multiple of 64 */
} vams_dev_shared;
#define SHARED_HEAD 64u
#define PLACE_SHIFT 9u
typedef struct vams_dev_part {
  struct vams_dev_part* next;
  double align;
} vams_dev_part;
static struct {
  atomic_flag lock;
  vams_dev_shared** blocks;
  vams_dev_owned** places;
  size_t block_slots, num_blocks, place_slots, num_places;
  uint32_t longest; /* place, in bytes */
} pooled = {ATOMIC_FLAG_INIT, NULL, NULL, 0, 0, 0, 0, 0};
static void pooled_lock(void) {
  while (atomic_flag_test_and_set_explicit(&pooled.lock, memory_order_acquire)) {
  }
}
static void pooled_unlock(void) {
  atomic_flag_clear_explicit(&pooled.lock, memory_order_release);
}
static size_t place_slot(uintptr_t granule) {
  return (size_t)((uint64_t)granule * 0x9e3779b97f4a7c15ull >> 20) & (pooled.place_slots - 1);
}
static uint64_t mix(uint64_t h, uint64_t v) {
  h = (h ^ v) * 0xbf58476d1ce4e5b9ull;
  return h ^ h >> 29;
}
static uint64_t contents_hash(const void* bytes, uint32_t size) { /* size: a multiple of 8 */
  uint64_t a = 0x9e3779b97f4a7c15ull, b = size, v;
  for (uint32_t k = 0; k < size; k += 8) {
    memcpy(&v, (const char*)bytes + k, 8);
    if (k & 8)
      a = mix(a, v);
    else
      b = mix(b, v);
  }
  return mix(a, b);
}
/* with the lock held */
static void block_drop(vams_dev_shared* b) {
  while (b && --b->refs == 0) {
    vams_dev_shared **at = &pooled.blocks[b->hash & (pooled.block_slots - 1)], *card = b->card;
    while (*at != b) at = &(*at)->next;
    *at = b->next;
    --pooled.num_blocks;
    free(b);
    b = card;
  }
}
/* Out of the table, with the lock held; its memory is freed by `record_free`, without. */
static void record_unlink(vams_dev_owned* o) {
  vams_dev_owned** at = &pooled.places[place_slot((uintptr_t)o->at >> PLACE_SHIFT)];
  while (*at != o) at = &(*at)->next;
  *at = o->next;
  --pooled.num_places;
  block_drop(o->shared);
  o->shared = NULL;
}
static void ctx_free_tracked(vams_ctx* c);
static void record_free(vams_dev_owned* o) {
  if (o->ctx) ctx_free_tracked(o->ctx);
  for (vams_dev_part *p = (vams_dev_part*)o->parts, *next; p; p = next) next = p->next, free(p);
  free(o);
}
vams_dev_owned* vams_dev_own(void* place, uint32_t size, vams_dev_owned* known) {
  char* at = (char*)place;
  int found = 0;
  vams_dev_owned *stale = NULL, *mine = (vams_dev_owned*)calloc(1, sizeof *mine);
  if (!mine) return NULL;
  pooled_lock();
  if (pooled.num_places >= pooled.place_slots) { /* twice the slots */
    const size_t was = pooled.place_slots, slots = was ? 2 * was : 64;
    vams_dev_owned **old = pooled.places, **grown = (vams_dev_owned**)calloc(slots, sizeof *grown);
    if (!grown && !was) {
      pooled_unlock();
      free(mine);
      return NULL;
    }
    if (grown) {
      pooled.places = grown, pooled.place_slots = slots;
      for (size_t k = 0; k < was; ++k)
        for (vams_dev_owned *o = old[k], *next; o; o = next) {
          next = o->next;
          vams_dev_owned** to = &grown[place_slot((uintptr_t)o->at >> PLACE_SHIFT)];
          o->next = *to, *to = o;
        }
      free(old);
    }
  }
  if (size > pooled.longest) pooled.longest = size;
  /* every record whose place overlaps: it begins less than the longest place before this one, or inside it */
  const uintptr_t first = ((uintptr_t)at - (pooled.longest < (uintptr_t)at ? pooled.longest : (uintptr_t)at)) >>
                          PLACE_SHIFT,
                  last = ((uintptr_t)at + size - 1) >> PLACE_SHIFT;
  for (uintptr_t g = first; g <= last; ++g)
    for (vams_dev_owned *o = pooled.places[place_slot(g)], *next; o; o = next) {
      next = o->next;
      if ((uintptr_t)o->at >> PLACE_SHIFT != g || o->at + o->size <= at || at + size <= o->at) continue;
      if (o == known && o->at == at) {
        found = 1;
        continue;
      }
      record_unlink(o);
      o->next = stale, stale = o;
    }
  if (found) {
    pooled_unlock();
    free(mine);
    for (vams_dev_owned* next; stale; stale = next) next = stale->next, record_free(stale);
    return known;
  }
  mine->at = at, mine->size = size;
  vams_dev_owned** to = &pooled.places[place_slot((uintptr_t)at >> PLACE_SHIFT)];
  mine->next = *to, *to = mine;
  ++pooled.num_places;
  pooled_unlock();
  for (vams_dev_owned* next; stale; stale = next) next = stale->next, record_free(stale);
  return mine;
}
void* vams_dev_own_part(vams_dev_owned* o, size_t bytes) {
  vams_dev_part* p = o ? (vams_dev_part*)calloc(1, sizeof *p + bytes) : NULL;
  if (!p) return NULL;
  p->next = (vams_dev_part*)o->parts; /* one thread at a time works on an instance */
  o->parts = p;
  return p + 1;
}
void vams_dev_disown(vams_dev_owned* o) {
  if (!o) return;
  pooled_lock();
  record_unlink(o);
  pooled_unlock();
  record_free(o);
}
/* The block with these contents, held once more: `b` itself, or an equal one and `b` is freed, with its hold on its card. */
static vams_dev_shared* block_take(vams_dev_shared* b) {
  b->hash = contents_hash((char*)b + SHARED_HEAD, b->size) ^ (uint64_t)(uintptr_t)b->m;
  pooled_lock();
  if (pooled.num_blocks >= pooled.block_slots) {
    const size_t was = pooled.block_slots, slots = was ? 2 * was : 64;
    vams_dev_shared** grown = (vams_dev_shared**)calloc(slots, sizeof *grown);
    if (!grown && !was) {
      pooled_unlock();
      free(b);
      return NULL;
    }
    if (grown) {
      for (size_t k = 0; k < was; ++k)
        for (vams_dev_shared *q = pooled.blocks[k], *next; q; q = next) {
          next = q->next;
          vams_dev_shared** to = &grown[q->hash & (slots - 1)];
          q->next = *to, *to = q;
        }
      free(pooled.blocks);
      pooled.blocks = grown, pooled.block_slots = slots;
    }
  }
  vams_dev_shared **slot = &pooled.blocks[b->hash & (pooled.block_slots - 1)], *q = *slot;
  while (q && !(q->hash == b->hash && q->m == b->m && q->size == b->size &&
                memcmp((char*)q + SHARED_HEAD, (char*)b + SHARED_HEAD, b->size) == 0))
    q = q->next;
  if (!q) {
    q = b, b = NULL;
    q->refs = 0;
    q->next = *slot, *slot = q;
    ++pooled.num_blocks;
  }
  ++q->refs;
  if (b) block_drop(b->card);
  pooled_unlock();
  free(b);
  return q;
}
__attribute__((destructor)) static void free_pooled(
    void) { /* (before free_untracked_contexts, or after it: both find what is left) */
  pooled_lock();
  for (size_t k = 0; k < pooled.place_slots; ++k)
    for (vams_dev_owned *o = pooled.places[k], *next; o; o = next) next = o->next, o->ctx = NULL, record_free(o);
  for (size_t k = 0; k < pooled.block_slots; ++k)
    for (vams_dev_shared *b = pooled.blocks[k], *next; b; b = next) next = b->next, free(b);
  free(pooled.places), free(pooled.blocks);
  pooled.places = NULL, pooled.blocks = NULL;
  pooled.place_slots = pooled.num_places = pooled.block_slots = pooled.num_blocks = 0;
  pooled_unlock();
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
    ctx_free_tracked(d->ctx);
  }
  d->ctx = NULL;
  d->ready = 0;
}

static uint32_t run(vams_dev_instance* d, const double* x, vams_sim_state sim, uint32_t flags, double* RES, double* CHG,
                    double* JR, double* JQ);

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

/* The card's values into the instance (instance_init; instance_rebind with keep = 1: the
 * state, the analysis and the collapsing decision stay as they are). */
static uint32_t bind_instance(vams_dev_instance* d, const void* card, uint32_t connected, const vams_dev_override* over,
                              uint32_t num_over, double mfactor, double temperature, char* report, uint32_t size,
                              int keep) {
  void* inst = d;
  const vams_dev_card* c = (const vams_dev_card*)card;
  const vams_model* m = c->m;
  char text[300];
  d->card = card;
  d->ready = 0;
  const vams_dev_layout l = layout_of(m);
  const int shared = (l.share & VAMS_DEV_SHARE) != 0;
  if (!c->prepared) {
    say(report, size, "instance_init: the card was not prepared (card_prepare)\n");
    return VAMS_CARD_UNPREPARED;
  }
  if (connected > m->num_terminals) {
    snprintf(text, sizeof text, "`%s`: %u ports connected, the module has %u\n", m->name, connected, m->num_terminals);
    say(report, size, text);
    return VAMS_CARD_PORTS;
  }
  /* What evaluations only read is computed in the instance, or in a block that becomes the instance's or goes. */
  vams_dev_shared *block = NULL, *of_card = NULL;
  char* into = (char*)inst;
  double* row = NULL;
  const char** row_text = NULL;
  void* scratch = NULL;
  if (shared) {
    block = (vams_dev_shared*)calloc(1, SHARED_HEAD + (size_t)l.shared_size);
    if (!(l.share & VAMS_DEV_SHARE_ROW)) scratch = malloc((8u + sizeof(char*)) * ((size_t)m->num_params + 1));
    if (l.shared_card)
      of_card = (vams_dev_shared*)calloc(1, SHARED_HEAD + 8u * (size_t)m->num_cache); /* the whole cache first */
    if (!d->owned || !block || (!scratch && !(l.share & VAMS_DEV_SHARE_ROW)) || (!of_card && l.shared_card)) {
      free(block), free(scratch), free(of_card);
      say(report, size, "out of memory\n");
      return VAMS_CARD_TYPE;
    }
    block->m = m, block->size = l.shared_size;
    into = (char*)block + SHARED_HEAD;
  }
  if (scratch)
    row = (double*)scratch, row_text = (const char**)(row + m->num_params);
  else
    row = AT(double, into, l.inst_row), row_text = AT(const char*, into, l.inst_text);
  uint8_t *given = AT(uint8_t, into, l.inst_given), *ports = AT(uint8_t, into, l.inst_ports);
  double* cache = of_card ? AT(double, of_card, SHARED_HEAD) : AT(double, into, l.inst_cache);
  const uint32_t result = row_values(m, card, over, num_over, given, row, row_text, report, size);
  if (result) {
    free(block), free(scratch), free(of_card);
    return result;
  }
  d->mfactor = mfactor;
  d->temperature = temperature;
  d->connected = connected;
  uint64_t mask = c->host[VAMS_HOST_PORTS] < 0 ? ~(uint64_t)0 : (uint64_t)c->host[VAMS_HOST_PORTS];
  for (uint32_t i = 0; i < m->num_terminals; ++i) ports[i] = i < connected && (i >= 64 || ((mask >> i) & 1u));
  if ((m->flags & VAMS_FLAG_NEEDS_ENV) && !(l.share & VAMS_DEV_NO_CTX) && !d->ctx) {
    d->ctx = ctx_new_tracked();
    if (d->owned) d->owned->ctx = d->ctx;
    char cell[256];
    snprintf(cell, sizeof cell, "work.%s", m->name);
    vams_str hier = {m->name, strlen(m->name)}, lib = {cell, strlen(cell)};
    vams_ctx_set_names(d->ctx, hier, lib);
  }
  /* the run-time library's view, fixed for the instance's life */
  vams_env* e = &d->env;
  memset(e, 0, sizeof *e);
  e->step = &d->step;
  e->ctx = d->ctx;
  e->op_acc = AT(vams_op_state, inst, l.inst_op_acc);
  e->op_next = AT(vams_op_state, inst, l.inst_op_next);
  e->param_given = given;
  e->port_connected = ports;
  e->mfactor = d->mfactor;
  e->param_text = row_text;
  e->lim_prev = AT(double, inst, l.inst_lim_prev);
  e->lim_next = AT(double, inst, l.inst_lim_next);
  e->ac = m->num_ac ? AT(double, inst, l.inst_ac) : NULL;
  e->ac_dyn = m->num_ac_dyn ? AT(double, inst, l.inst_ac_dyn) : NULL;
  e->ac_dyn_site = m->num_ac_dyn_sites ? AT(double, inst, l.inst_ac_dyn_site) : NULL;
  e->noise = m->num_noise && !(l.share & VAMS_DEV_OBSERVED) ? AT(double, inst, l.inst_noise) : NULL;
  if (!shared) {
    e->lim_rhs = AT(double, inst, l.inst_lim_rhs);
    e->lim_rhs_q = AT(double, inst, l.inst_lim_rhs_q);
    e->flow_mode = m->num_flows ? AT(uint8_t, inst, l.inst_flow_mode) : NULL;
    d->texts = AT(vams_dev_texts, inst, l.inst_texts);
  }
  e->domain_errors = c->host[VAMS_HOST_DOMAIN_ERRORS] != 0.0;
  e->retry_at = NAN;
  e->breakpoint = INFINITY;
  if (d->ctx) vams_ctx_new_card(d->ctx);
  if (l.share & VAMS_DEV_SIMPARAM) { /* what vams_ctx would know, without one */
    static const struct {
      const char* name;
      uint32_t field;
    } known[] = {{"gmin", VAMS_HOST_GMIN},     {"reltol", VAMS_HOST_RELTOL},
                 {"abstol", VAMS_HOST_ABSTOL}, {"vntol", VAMS_HOST_VNTOL},
                 {"tnom", VAMS_HOST_TNOM},     {"sourceScaleFactor", VAMS_HOST_SOURCE_SCALE}};
    double* table = AT(double, inst, l.inst_simparam);
    const uint64_t absent = VAMS_SIMPARAM_ABSENT;
    for (uint32_t k = 0; k < m->num_simparams; ++k) {
      memcpy(&table[k], &absent, sizeof absent);
      for (uint32_t j = 0; j < sizeof known / sizeof *known; ++j)
        if (strcmp(known[j].name, m->simparams[k]) == 0) table[k] = c->host[known[j].field];
    }
    e->simparam = table;
  }
  if (m->setup_env)
    m->setup_env(row, d->temperature, cache, e);
  else if (m->setup)
    m->setup(row, d->temperature, cache);
  if (shared) {
    if (of_card) {
      double* own = AT(double, into, l.inst_cache);
      memcpy(own + 1, cache + l.shared_card, 8u * (size_t)(m->num_cache - l.shared_card));
      vams_dev_shared* cut = (vams_dev_shared*)realloc(of_card, SHARED_HEAD + 8u * (size_t)l.shared_card);
      if (cut) of_card = cut;
      of_card->m = m, of_card->size = 8u * l.shared_card;
      block->card = of_card = block_take(of_card);
      const void* at = of_card ? (char*)of_card + SHARED_HEAD : NULL;
      memcpy(own, &at, sizeof at);
      if (!of_card) free(block), block = NULL;
    }
    if (block) block = block_take(block);
    if (!block) {
      free(scratch);
      say(report, size, "out of memory\n");
      return VAMS_CARD_TYPE;
    }
    pooled_lock();
    block_drop(d->owned->shared);
    d->owned->shared = block;
    pooled_unlock();
    into = (char*)block + SHARED_HEAD;
    row = (l.share & VAMS_DEV_SHARE_ROW) ? AT(double, into, l.inst_row) : NULL;
    cache = AT(double, into, l.inst_cache);
    e->param_given = AT(uint8_t, into, l.inst_given);
    e->port_connected = AT(uint8_t, into, l.inst_ports);
    e->param_text = row ? AT(const char*, into, l.inst_text) : NULL;
    free(scratch);
  }
  d->row = row, d->cache = cache;
  if (d->ctx) {
    for (int k = 0; k < 4; ++k) {
      static const char* const names[] = {"gmin", "reltol", "abstol", "vntol"};
      static const uint32_t fields[] = {VAMS_HOST_GMIN, VAMS_HOST_RELTOL, VAMS_HOST_ABSTOL, VAMS_HOST_VNTOL};
      vams_str n = {names[k], strlen(names[k])};
      vams_ctx_set_simparam(d->ctx, n, c->host[fields[k]]);
    }
    vams_str tnom = {"tnom", 4}, scale = {"sourceScaleFactor", 17};
    vams_ctx_set_simparam(d->ctx, tnom, c->host[VAMS_HOST_TNOM]);
    vams_ctx_set_simparam(d->ctx, scale, c->host[VAMS_HOST_SOURCE_SCALE]);
    double* table = AT(double, inst, l.inst_simparam);
    const uint64_t absent = VAMS_SIMPARAM_ABSENT;
    for (uint32_t k = 0; k < m->num_simparams; ++k)
      if (!vams_ctx_get_simparam(d->ctx, m->simparams[k], &table[k])) memcpy(&table[k], &absent, sizeof absent);
    e->simparam = table;
    e->ctx_used = 1; /* what the instance's last life left in the context */
  }
  d->ready = 1;
  if (keep) { /* a new card runs the analog initial blocks again (LRM 5.2.1), as a reset does */
    e->analog_initial = 1;
    return VAMS_CARD_OK;
  }
  init_state(inst);
  /* Collapsing: a branch whose potential contribution is a constant 0 V under conditions
   * the card decides (vams_collapsible) is a short if, at one static evaluation, it is a
   * potential source. The evaluation leaves no trace (init_state again). */
  uint8_t* collapsed = AT(uint8_t, inst, l.inst_collapsed);
  memset(collapsed, 0, m->num_collapsible);
  if (m->num_collapsible) {
    const size_t nodes = m->num_nodes ? m->num_nodes : 1;
    double* x = (double*)calloc(4 * nodes + m->num_jac_entries + m->num_flows,
                                sizeof(double)); /* the point, then what an evaluation writes */
    vams_sim_state sim = {0.0, 0.0, VAMS_SIM_STATIC, 1, 0, 1, 1};
    if (x) {
      if (shared)
        e->lim_rhs = x + 2 * nodes, e->lim_rhs_q = x + 3 * nodes,
        e->flow_mode = (uint8_t*)(x + 4 * nodes + m->num_jac_entries);
      run(d, x, sim, VAMS_EVAL_RESIST_ONLY, x + nodes, NULL, x + 4 * nodes, NULL);
      const uint8_t* mode = e->flow_mode;
      for (uint32_t k = 0; k < m->num_collapsible; ++k) {
        uint32_t flow = m->collapsible[k].flow;
        uint32_t f = flow >= m->num_nets ? flow - m->num_nets : 0;
        collapsed[k] = f < m->num_flows && mode[f] == 4;
      }
      if (shared) e->lim_rhs = e->lim_rhs_q = NULL, e->flow_mode = NULL;
      free(x);
    }
    init_state(inst);
    d->latch = 0;
  }
  return VAMS_CARD_OK;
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
  if (given && texts)
    (void)row_values(m, d->card, over, num_over, given, row, texts, NULL,
                     0); /* it went well when the instance was set up */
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

void vams_dev_clear_cells(double* cache, const uint32_t* cells, uint32_t n) {
  for (uint32_t k = 0; k < n; ++k) cache[cells[k]] = 0.0;
}
uint32_t vams_dev_same_cells(const double* a, const double* b, const uint32_t* cells, uint32_t n) {
  uint32_t same = 1;
  for (uint32_t k = 0; k < n; ++k) same &= memcmp(&a[cells[k]], &b[cells[k]], sizeof *a) == 0;
  return same;
}
uint32_t vams_dev_narrow(const double* cache, const vams_dev_set_op* ops, uint32_t num_ops, const uint64_t* sets) {
  uint64_t* v = (uint64_t*)malloc(8u * (size_t)num_ops);
  if (!v || !num_ops) return free(v), 0;
  for (uint32_t k = 0; k < num_ops; ++k) {
    const uint32_t b = ops[k].b;
    uint64_t word = 0;
    if (ops[k].what == VAMS_SET_IS) {
      v[k] = sets[ops[k].a];
      continue;
    }
    const uint64_t a = v[ops[k].a];
    switch (ops[k].what) {
      case VAMS_SET_OR: v[k] = a | v[b]; break;
      case VAMS_SET_AND: v[k] = a & v[b]; break;
      case VAMS_SET_UNLESS_ZERO: v[k] = cache[b] == 0.0 ? 0 : a; break;
      default:
        memcpy(&word, &cache[b / 64], sizeof word);
        v[k] = ((word >> (b % 64) & 1) != 0) == (ops[k].what == VAMS_SET_IF) ? a : 0;
    }
  }
  const uint32_t narrow = v[num_ops - 1] == 0;
  free(v);
  return narrow;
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
  if (d->mfactor != 1.0) { /* every row: the nets' (currents of mfactor devices) and the device's own equations alike */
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
  sim.dt = 0.0;
  set_step(d, sim);
  vams_env* e =
      d->ctx ? &d->env : NULL; /* a model without the run-time library: none (domain checks: the scratch env) */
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
  const double* prev = AT(double, d, l.inst_prev);
  uint32_t status = m->eval_small_signal(x, row, d->temperature, sim.t, 2.0 * 3.14159265358979323846 * freq, mode, prev,
                                         next, residual, jac, e);
  free(next);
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
    case VAMS_STATE_REVERT:
      if (m->num_state) memcpy(next, prev, 8u * m->num_state);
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
  const vams_dev_instance* d = (const vams_dev_instance*)inst;
  const vams_model* m = d->m;
  const double* n = d->env.noise;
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
  const double* accepted =
      CAT(double, inst, inst_layout(d).inst_prev); /* before the first point: the variables' initial values */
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

/* ---- eval_nodes_batch over a pool of threads --------------------------------------------------- */

typedef struct batch_job {
  const vams_model* m;
  uint64_t n, stride, chunk;
  const double *V, *P, *cache, *prev;
  double temperature, abstime;
  double *RES, *CHG, *JR, *JQ, *next;
  vams_env* envs;
  atomic_uint status;
} batch_job;

/* What an instance of a model takes, in ns, from the calls so far: instances say little (a
 * diode 0.02 us, a compact model 3). It decides who does the work, not what comes out. A
 * place may be taken over by another model: that one is then timed anew. */
static struct {
  _Atomic(const vams_model*) model;
  _Atomic(double) ns;
} batch_cost[64];
static unsigned batch_place(const vams_model* m) {
  return (unsigned)(((uintptr_t)m >> 4) * 0x9E3779B97F4A7C15u >> 58);
}
static double batch_clock(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}
static double batch_each(const vams_model* m) {
  const unsigned at = batch_place(m);
  return atomic_load(&batch_cost[at].model) == m ? atomic_load(&batch_cost[at].ns) : 0.0;
}
/* n instances since `start`. The shortest time seen counts, forgotten slowly: longer ones are other programs'. */
static void batch_learn(const vams_model* m, uint64_t n, double start) {
  if (n == 0) return;
  const unsigned at = batch_place(m);
  const double ns = (batch_clock() - start) / (double)n, each = batch_each(m);
  atomic_store(&batch_cost[at].ns, each > 0.0 && ns > 1.1 * each ? 1.1 * each : ns);
  atomic_store(&batch_cost[at].model, m);
}

static void batch_chunk(void* job, uint64_t c) {
  batch_job* j = job;
  const uint64_t first = c * j->chunk, count = j->n - first < j->chunk ? j->n - first : j->chunk;
  /* element k of instance first + i is at k * stride + first + i: the arrays from `first` on */
  const double start = batch_clock();
  uint32_t st = j->m->eval_nodes_batch(count, j->stride, j->V + first, j->P + first, j->cache ? j->cache + first : NULL,
                                       j->temperature, j->abstime, j->RES + first, j->CHG ? j->CHG + first : NULL,
                                       j->JR + first, j->JQ ? j->JQ + first : NULL, j->prev ? j->prev + first : NULL,
                                       j->next ? j->next + first : NULL, j->envs ? j->envs + first : NULL);
  batch_learn(j->m, count, start);
  if (st) atomic_fetch_or(&j->status, st);
}
static unsigned cores(void) {
  const char* env = getenv("VAMS_THREADS");
  return env && atoi(env) > 0 ? (unsigned)atoi(env) : vams_pool_cores();
}

static uint32_t batch_parallel(const vams_model* m, uint32_t threads, uint64_t n, uint64_t stride, const double* V,
                               const double* P, const double* cache, double temperature, double abstime, double* RES,
                               double* CHG, double* JR, double* JQ, const double* prev, double* next, vams_env* envs) {
  if (threads == 0) threads = cores();
  /* without per-instance environments a model that needs one shares the library's scratch env */
  if ((m->flags & VAMS_FLAG_NEEDS_ENV) && !envs) threads = 1;
  if (threads <= 1)
    return m->eval_nodes_batch(n, stride, V, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, envs);
  const double work = batch_each(m) * (double)n;
  /* chunks of whole vectors, four for each thread; one of less than a quarter of a job worth sharing is too small */
  const uint64_t W = m->vector_width ? m->vector_width : 1;
  uint64_t parts = 4 * (uint64_t)threads;
  if ((double)parts * (VAMS_POOL_SHARE_NS / 4) > work) parts = (uint64_t)(work / (VAMS_POOL_SHARE_NS / 4));
  const uint64_t chunk = parts > 1 ? ((n + parts - 1) / parts + W - 1) / W * W : n;
  if (!(work >= VAMS_POOL_SHARE_NS) || n <= chunk) {
    static atomic_uint calls; /* two looks at the clock are much for a tiny job: one call in 16 */
    const int timed = !(work > 0.0) || work > VAMS_POOL_SHARE_NS / 2 ||
                      atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed) % 16 == 0;
    const double start = timed ? batch_clock() : 0.0;
    const uint32_t st =
        m->eval_nodes_batch(n, stride, V, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, envs);
    if (timed) batch_learn(m, n, start);
    return st;
  }
  batch_job j;
  j.m = m, j.n = n, j.stride = stride, j.chunk = chunk, j.V = V, j.P = P, j.cache = cache, j.prev = prev,
  j.temperature = temperature, j.abstime = abstime;
  j.RES = RES, j.CHG = CHG, j.JR = JR, j.JQ = JQ, j.next = next, j.envs = envs;
  atomic_init(&j.status, 0);
  vams_pool_run(threads, (n + chunk - 1) / chunk, work, batch_chunk, &j);
  return atomic_load(&j.status);
}

const vams_contract vams_dev_contract = {
    card_init,         card_set,          card_set_text, card_set_host,   card_get,
    card_get_text,     card_given,        card_prepare,  instance_create, instance_set,
    instance_set_text, instance_init,     instance_free, collapse,        set_simparam,
    set_simparam_text, init_state,        eval,          limit_rhs,       seed,
    advance_iteration, check_convergence, update_state,  state_ctl,       next_breakpoint,
    bound_step,        display,           status,        noise_psd,       ac_stim,
    op_vars,           const_jacobian,    ac_dyn,        instance_rebind, set_where,
    eval_text,         retry_at,          state,         small_signal,    noise_probe,
    batch_parallel,
};

/* ---- $limit --------------------------------------------------------------------------------- */

/* SPICE3's junction voltage limiting (DEVpnjlim). */
double vams_dev_pnjlim(bool init, bool* check, double vnew, double vold, double vt, double vcrit) {
  if (init) {
    *check = true;
    return vcrit;
  }
  *check = false;
  if (vnew > vcrit && fabs(vnew - vold) > vt + vt) {
    if (vold > 0.0) {
      double arg = 1.0 + (vnew - vold) / vt;
      vnew = arg > 0.0 ? vold + vt * vams_gm_log(arg) : vcrit;
    } else {
      vnew = vt * vams_gm_log(vnew / vt);
    }
    *check = true;
  }
  return vnew;
}
/* SPICE3's gate voltage limiting of a FET (DEVfetlim). */
double vams_dev_fetlim(bool init, bool* check, double vnew, double vold, double vto) {
  if (init) {
    *check = true;
    return vto;
  }
  double in = vnew;
  double vtsthi = fabs(2.0 * (vold - vto)) + 2.0, vtstlo = vtsthi / 2.0 + 2.0, vtox = vto + 3.5, delv = vnew - vold;
  if (vold >= vto) {
    if (vold >= vtox) {
      if (delv <= 0.0) {
        if (vnew >= vtox) {
          if (-delv > vtstlo) vnew = vold - vtstlo;
        } else if (vnew < vto + 2.0) {
          vnew = vto + 2.0;
        }
      } else if (delv >= vtsthi) {
        vnew = vold + vtsthi;
      }
    } else if (delv <= 0.0) {
      if (vnew < vto - 0.5) vnew = vto - 0.5;
    } else if (vnew > vto + 4.0) {
      vnew = vto + 4.0;
    }
  } else if (delv <= 0.0) {
    if (-delv > vtsthi) vnew = vold - vtsthi;
  } else {
    double vtemp = vto + 0.5;
    if (vnew <= vtemp) {
      if (delv > vtstlo) vnew = vold + vtstlo;
    } else {
      vnew = vtemp;
    }
  }
  *check = vnew != in;
  return vnew;
}
/* SPICE3's drain-source voltage limiting (DEVlimvds). */
double vams_dev_limvds(bool init, bool* check, double vnew, double vold) {
  if (init) {
    *check = true;
    return 0.0;
  }
  double in = vnew;
  if (vold >= 3.5) {
    if (vnew > vold) {
      if (vnew > 3.0 * vold + 2.0) vnew = 3.0 * vold + 2.0;
    } else if (vnew < 3.5 && vnew < 2.0) {
      vnew = 2.0;
    }
  } else if (vnew > vold) {
    if (vnew > 4.0) vnew = 4.0;
  } else if (vnew < -0.5) {
    vnew = -0.5;
  }
  *check = vnew != in;
  return vnew;
}
/* ngspice's logarithmic limiting (DEVlimitlog). */
double vams_dev_limitlog(bool init, bool* check, double vnew, double vold, double lim_tol) {
  if (init) {
    *check = true;
    return 0.0;
  }
  *check = false;
  if (isnan(vnew) || isnan(vold)) {
    *check = true;
    return 0.0;
  }
  if (vnew > vold + lim_tol) {
    vnew = vold + lim_tol + vams_gm_log10((vnew - vold) / lim_tol);
    *check = true;
  } else if (vnew < vold - lim_tol) {
    vnew = vold - lim_tol - vams_gm_log10((vold - vnew) / lim_tol);
    *check = true;
  }
  return vnew;
}

double vams_dev_limit(vams_env* env, uint32_t site, uint32_t kind, double access, const double* args, uint32_t nargs) {
  double v = access;
  if (env && (env->lim_flags & (VAMS_LIM_INIT | VAMS_LIM_ENABLE)) && kind < VAMS_LIM_KINDS) {
    static const uint32_t needs[VAMS_LIM_KINDS] = {2, 1, 0, 1};
    bool init = (env->lim_flags & VAMS_LIM_INIT) != 0, check = false;
    double old = env->lim_prev ? env->lim_prev[site] : 0.0;
    void* f = env->lim_fns ? env->lim_fns[kind] : NULL;
    if (nargs >= needs[kind]) {
      /* the simulator's function if it gave one (an object pointer converted as POSIX allows) */
      vams_dev_pnjlim_fn* pnj = vams_dev_pnjlim;
      vams_dev_fetlim_fn* fet = vams_dev_fetlim;
      vams_dev_limvds_fn* vds = vams_dev_limvds;
      vams_dev_limitlog_fn* lg = vams_dev_limitlog;
      if (f) {
        if (kind == VAMS_LIM_PNJLIM)
          memcpy(&pnj, &f, sizeof f);
        else if (kind == VAMS_LIM_FETLIM)
          memcpy(&fet, &f, sizeof f);
        else if (kind == VAMS_LIM_LIMVDS)
          memcpy(&vds, &f, sizeof f);
        else
          memcpy(&lg, &f, sizeof f);
      }
      switch (kind) {
        case VAMS_LIM_PNJLIM: v = pnj(init, &check, access, old, args[0], args[1]); break;
        case VAMS_LIM_FETLIM: v = fet(init, &check, access, old, args[0]); break;
        case VAMS_LIM_LIMVDS: v = vds(init, &check, access, old); break;
        default: v = lg(init, &check, access, old, args[0]); break;
      }
      if (isnan(v)) v = access;
      if (check || v != access) env->limited = 1;
    }
  }
  if (env && env->lim_next) env->lim_next[site] = v;
  return v;
}

/* A kernel that needs the run-time library and is called with env == NULL (vams_model.h
 * allows it for callers that only want numbers) uses this one: a static DC point at
 * t = 0, no accepted history, a context of its own, fresh operator states. One per
 * thread, freed when the thread ends (a pthread key) or the library is unloaded (the
 * library's destructor, which also deletes the key: a thread that ends later must not
 * call into an unloaded library). */
typedef struct scratch_env {
  vams_env env;
  vams_step step;
  vams_op_state *acc, *next;
  uint32_t cap;
  struct scratch_env *prev_live, *next_live;
} scratch_env;
static struct {
  atomic_flag lock;
  pthread_once_t once;
  pthread_key_t key;
  int have_key;
  scratch_env* live;
} scratch = {ATOMIC_FLAG_INIT, PTHREAD_ONCE_INIT, 0, 0, NULL};
static void scratch_lock(void) {
  while (atomic_flag_test_and_set_explicit(&scratch.lock, memory_order_acquire)) vams_pool_relax();
}
static void scratch_unlock(void) {
  atomic_flag_clear_explicit(&scratch.lock, memory_order_release);
}
static void scratch_release(scratch_env* s) { /* with the lock held */
  if (s->prev_live)
    s->prev_live->next_live = s->next_live;
  else
    scratch.live = s->next_live;
  if (s->next_live) s->next_live->prev_live = s->prev_live;
  for (uint32_t k = 0; k < s->cap; ++k) vams_op_state_free(&s->acc[k]), vams_op_state_free(&s->next[k]);
  free(s->acc);
  free(s->next);
  if (s->env.ctx) vams_ctx_free(s->env.ctx);
  free(s);
}
static void scratch_thread_end(void* p) {
  scratch_lock();
  scratch_release((scratch_env*)p);
  scratch_unlock();
}
static void scratch_make_key(void) {
  scratch.have_key = pthread_key_create(&scratch.key, scratch_thread_end) == 0;
}
__attribute__((destructor)) static void scratch_unload(void) {
  scratch_lock();
  if (scratch.have_key) pthread_key_delete(scratch.key), scratch.have_key = 0;
  while (scratch.live) scratch_release(scratch.live);
  scratch_unlock();
}

vams_env* vams_dev_scratch_env(uint32_t num_op_sites) {
  pthread_once(&scratch.once, scratch_make_key);
  scratch_env* s = scratch.have_key ? (scratch_env*)pthread_getspecific(scratch.key) : NULL;
  if (!s) {
    s = (scratch_env*)calloc(1, sizeof *s);
    if (!s) {
      fputs("vams_dev_scratch_env: out of memory\n", stderr);
      abort();
    }
    scratch_lock();
    s->next_live = scratch.live;
    if (scratch.live) scratch.live->prev_live = s;
    scratch.live = s;
    scratch_unlock();
    if (scratch.have_key) pthread_setspecific(scratch.key, s);
  }
  if (num_op_sites > s->cap) {
    vams_op_state* a = (vams_op_state*)realloc(s->acc, sizeof(vams_op_state) * num_op_sites);
    if (a) s->acc = a;
    vams_op_state* n = a ? (vams_op_state*)realloc(s->next, sizeof(vams_op_state) * num_op_sites) : NULL;
    if (n) s->next = n;
    if (a && n) {
      memset(s->acc + s->cap, 0, sizeof(vams_op_state) * (num_op_sites - s->cap));
      memset(s->next + s->cap, 0, sizeof(vams_op_state) * (num_op_sites - s->cap));
      s->cap = num_op_sites;
    }
  }
  for (uint32_t k = 0; k < s->cap; ++k) {
    vams_op_state_free(&s->acc[k]);
    vams_op_state_free(&s->next[k]);
    memset(&s->acc[k], 0, sizeof s->acc[k]);
    memset(&s->next[k], 0, sizeof s->next[k]);
  }
  memset(&s->step, 0, sizeof s->step);
  s->step.temperature = 300.15;
  s->step.analysis = VAMS_ANALYSIS_DC;
  s->step.initial_step = 1;
  s->step.iteration = 1;
  vams_ctx* ctx = s->env.ctx ? s->env.ctx : vams_ctx_new();
  if (ctx) vams_ctx_reset(ctx);
  memset(&s->env, 0, sizeof s->env);
  s->env.step = &s->step;
  s->env.ctx = ctx;
  s->env.op_acc = s->acc;
  s->env.op_next = s->next;
  s->env.ctx_used = 1;
  return &s->env;
}

/* Integer `**` (base/int_semantics.h powInt32): a negative exponent gives 0 except for a
 * base of 1 or -1; the result wraps to 32 bits. */
double vams_dev_pow_int32(double xd, double yd) {
  int64_t x = (int64_t)xd, y = (int64_t)yd;
  if (y < 0) {
    if (x == 1) return 1.0;
    if (x == -1) return (y % 2) ? -1.0 : 1.0;
    return 0.0;
  }
  uint32_t result = 1, base = (uint32_t)(uint64_t)x;
  for (uint64_t e = (uint64_t)y; e != 0; e >>= 1) {
    if (e & 1) result *= base;
    base *= base;
  }
  return (double)(int32_t)result;
}
/* Strings by their characters, as std::string_view::compare: <0, 0, >0. */
int vams_dev_strcmp(const char* a, uint64_t la, const char* b, uint64_t lb) {
  size_t n = la < lb ? (size_t)la : (size_t)lb;
  int r = n ? memcmp(a, b, n) : 0;
  if (r != 0) return r < 0 ? -1 : 1;
  return la < lb ? -1 : la > lb ? 1 : 0;
}

/* System tasks and functions with an effect, called by the kernels (cfg_kernel.cpp
 * argCells): the cells of the call are a constant template; a template cell's `reserved`
 * says where its value is computed: 1 a number in num[k], 2 a string in str[k], 3 the bits of a
 * 64-bit integer in num[k]. */
static vams_arg* assemble(vams_arg* local, uint32_t room, const vams_arg* tmpl, uint32_t n, const double* num,
                          const vams_str* str) {
  vams_arg* cells = n <= room ? local : (vams_arg*)malloc(sizeof(vams_arg) * n);
  if (!cells) return NULL;
  for (uint32_t k = 0; k < n; ++k) {
    cells[k] = tmpl[k];
    if (tmpl[k].reserved == 1) {
      double v = num[k];
      cells[k].real = v;
      if (cells[k].kind == VAMS_ARG_INTEGER) /* finite: the saturating conversion of fptosi.sat; else 0 */
        cells[k].integer = !isfinite(v)                  ? 0
                           : v >= 9.2233720368547758e18  ? INT64_MAX
                           : v <= -9.2233720368547758e18 ? INT64_MIN
                                                         : (int64_t)v;
    } else if (tmpl[k].reserved == 3) { /* a 64-bit integer: num[k] holds its bits */
      memcpy(&cells[k].integer, &num[k], sizeof(int64_t));
      cells[k].real = (double)cells[k].integer;
    } else if (tmpl[k].reserved == 2) {
      cells[k].string = str[k];
    }
    cells[k].reserved = 0;
  }
  return cells;
}
void vams_dev_task(vams_sys_task_fn* fn, vams_ctx* ctx, uint32_t what, const vams_arg* tmpl, uint32_t n,
                   const double* num, const vams_str* str) {
  vams_arg local[32];
  vams_arg* cells = assemble(local, 32, tmpl, n, num, str);
  if (!cells) return;
  fn(ctx, what, cells, n);
  if (cells != local) free(cells);
}
void vams_dev_task_wrapped(vams_task_wrapper* wrap, vams_sys_task_fn* fn, vams_ctx* ctx, uint32_t what,
                           const vams_arg* tmpl, uint32_t n, const double* num, const vams_str* str) {
  vams_arg local[32];
  vams_arg* cells = assemble(local, 32, tmpl, n, num, str);
  if (!cells) return;
  wrap(ctx, fn, what, cells, n);
  if (cells != local) free(cells);
}
double vams_dev_call(vams_sys_fn* fn, vams_ctx* ctx, const vams_arg* tmpl, uint32_t n, const double* num,
                     const vams_str* str) {
  vams_arg local[32];
  vams_arg* cells = assemble(local, 32, tmpl, n, num, str);
  if (!cells) return NAN;
  double r = fn(ctx, cells, n);
  if (cells != local) free(cells);
  return r;
}
double vams_dev_table(vams_table_fn* fn, vams_ctx* ctx, const vams_step* step, const vams_op_state* acc,
                      vams_op_state* next, const vams_arg* tmpl, uint32_t n, const double* num, const vams_str* str,
                      double* partials) {
  vams_arg local[32];
  vams_arg* cells = assemble(local, 32, tmpl, n, num, str);
  if (!cells) return NAN;
  double r = fn(ctx, step, acc, next, cells, n, partials);
  if (cells != local) free(cells);
  return r;
}
vams_str vams_dev_call_str(vams_sys_str_fn* fn, vams_ctx* ctx, const vams_arg* tmpl, uint32_t n, const double* num,
                           const vams_str* str) {
  vams_arg local[32];
  vams_arg* cells = assemble(local, 32, tmpl, n, num, str);
  vams_str empty = {"", 0};
  if (!cells) return empty;
  vams_str r = fn(ctx, cells, n);
  if (cells != local) free(cells);
  return r;
}
