/* libvamsosdi: the OSDI 0.4 callbacks of every model in a library built by
 * `vera --emit=osdi` (see vams_osdi.h for the layering). Each function here is reached
 * through a generated per-module function that passes `mod`.
 *
 * OSDI is a client of the device contract (vams_model.h, vams_device.c): the model blob
 * holds a contract card, the instance blob a contract instance, and every callback is a
 * few lines over the contract's functions. What OSDI adds:
 *   access            typed 8-byte parameter slots and given flags the simulator writes
 *   setup_model       slots -> card (card_set), card_prepare; defaults written back
 *   setup_instance    instance slots, $mfactor and the temperature -> instance_init;
 *                     collapsed pairs from the contract's collapse
 *   eval              node voltages through node_mapping; the analysis from the flags;
 *                     $limit history in the simulator's state vectors (state_idx), the
 *                     simulator's own limiting functions (OSDI_LIM_TABLE); the contract's
 *                     state is committed when the simulator moves on (below)
 *   load_*            add what eval kept to the simulator's vectors and matrix
 *
 * Committing state. What a point leaves behind (the variables that keep their value,
 * operator histories, the run-time library's files and random sequence) stays in the
 * instance and is committed when the point is accepted. The variables cannot live in the
 * simulator's state vectors: ngspice passes one vector as prev_state and next_state, so
 * every Newton iterate would build on the one before. 0.3 and 0.4 have no "point accepted"
 * call, so:
 *   * in a transient, the last evaluation at the previous time is the accepted one when an
 *     evaluation at a later time comes (a rejected step is evaluated again at an earlier
 *     time). What that point printed goes to osdi_log at LOG_LVL_DISPLAY;
 *   * a static solve commits nothing until a transient follows it: every iterate starts from
 *     the same state, so the solution does not depend on the way to it. Its text appears
 *     when the simulator evaluates the solution for a small-signal analysis (derivatives and
 *     no residual: ngspice does so at the end of every .op, .ac and .noise);
 *   * a 0.5 host calls accept: then exactly the accepted evaluations are committed;
 *   * a host that sends the simparam `vera_calc_op_accepts` = 1 to setup_instance says that
 *     an evaluation with CALC_OP is an accepted point (VerA's own testbench runner).
 *     Without it CALC_OP means nothing here: ngspice sets it in every evaluation.
 * $debug output goes to osdi_log at LOG_LVL_DEBUG at every evaluation (LRM 9.4: every
 * iteration); the run-time warnings of a committed point at LOG_LVL_WARN.
 *
 * Sign conventions (vams_model.h, node form): the residual of a node is the current
 * flowing out of the node into the device; the reactive residual is a charge that the
 * simulator differentiates.
 */
#include "vams_osdi.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vams_device.h"

#if defined(__GNUC__)
#define VAMS_EXPORT __attribute__((visibility("default")))
#define VAMS_WEAK_HIDDEN __attribute__((weak, visibility("hidden")))
#else
#define VAMS_EXPORT
#define VAMS_WEAK_HIDDEN
#endif

/* The simulator stores its logger here when it loads the library; it may stay NULL. */
VAMS_EXPORT osdi_log_ptr osdi_log = NULL;

/* Defined by the generated registry only when a module uses $limit with a function the
 * simulator may provide. */
extern vams_osdi_lim_function* vams_osdi_lim_table VAMS_WEAK_HIDDEN; /* = OSDI_LIM_TABLE */
extern const uint32_t vams_osdi_lim_table_len VAMS_WEAK_HIDDEN;

typedef union vams_slot {
  double real;
  int32_t integer;
  char* str;
} vams_slot;

#define AT(type, blob, offset) ((type*)((char*)(blob) + (offset)))

static int is_integer(const vams_model* m, uint32_t i) {
  return m->param_info && (m->param_info[i].flags & VAMS_PARAM_INTEGER);
}
static int is_string(const vams_model* m, uint32_t i) {
  return m->param_info && (m->param_info[i].flags & VAMS_PARAM_STRING);
}
static double slot_get(const vams_model* m, uint32_t i, const vams_slot* s) {
  return is_integer(m, i) ? (double)s->integer : s->real;
}
static void slot_put(const vams_model* m, uint32_t i, vams_slot* s, double v) {
  if (is_string(m, i))
    s->str = NULL; /* a default string reads back as NULL (VerA 0.23) */
  else if (!is_integer(m, i))
    s->real = v;
  else
    s->integer = isnan(v) ? 0 : v >= 2147483647.0 ? INT32_MAX : v <= -2147483648.0 ? INT32_MIN : (int32_t)v;
}
static int in_range(const vams_model* m, uint32_t i, double v) {
  if (is_string(m, i) || !m->param_info || !(m->param_info[i].flags & VAMS_PARAM_RANGE)) return 1;
  const vams_param_info* p = &m->param_info[i];
  int above = (p->flags & VAMS_PARAM_LO_INCLUSIVE) ? v >= p->lo : v > p->lo;
  int below = (p->flags & VAMS_PARAM_HI_INCLUSIVE) ? v <= p->hi : v < p->hi;
  return above && below; /* a NaN is in no range */
}

static void log_message(void* handle, uint32_t level, const char* text) {
  if (osdi_log) osdi_log(handle, text, level);
}
/* `len` bytes of text (not NUL-terminated) as one message */
static void log_text(void* handle, uint32_t level, const char* text, uint32_t len) {
  if (!osdi_log) return;
  char* copy = (char*)malloc((size_t)len + 1);
  if (!copy) return;
  memcpy(copy, text, len);
  copy[len] = 0;
  osdi_log(handle, copy, level);
  free(copy);
}

/* A refusal of the contract: its report through osdi_log at LOG_LVL_FATAL and
 * EVAL_RET_FLAG_FATAL (as VerA 0.23); a parameter outside its range is also recorded as an
 * OsdiInitError {INIT_ERR_OUT_OF_BOUNDS, id} (as OpenVAF's libraries do). `errors` is
 * allocated with malloc; ngspice reads it and does not free it. */
static void refused(void* handle, OsdiInitInfo* res, const char* where, const char* report) {
  /* one log line per line of the report; the contract starts each with "`module`: " */
  const char* line = report[0] ? report : "refused\n";
  while (*line) {
    const char* end = strchr(line, '\n');
    size_t len = end ? (size_t)(end - line) : strlen(line);
    const char* text = line;
    if (*text == '`') { /* drop the module name: `where` names it */
      const char* after = strstr(text, "`: ");
      if (after && after < text + len) len -= (size_t)(after + 3 - text), text = after + 3;
    }
    char out[2400];
    snprintf(out, sizeof out, "%s: %.*s\n", where, (int)len, text);
    log_message(handle, LOG_LVL_FATAL, out);
    line = end ? end + 1 : line + strlen(line);
  }
  res->flags |= EVAL_RET_FLAG_FATAL;
}
static void out_of_range(OsdiInitInfo* res, uint32_t id) {
  OsdiInitError* grown = (OsdiInitError*)realloc(res->errors, (size_t)(res->num_errors + 1) * sizeof(OsdiInitError));
  if (!grown) return;
  grown[res->num_errors].code = INIT_ERR_OUT_OF_BOUNDS;
  grown[res->num_errors].parameter_id = id;
  res->errors = grown;
  res->num_errors += 1;
}

/* The simulator's limiting functions by vams_lim_kind (null: the built-in ones). Set up by every model, on any
 * thread, always to the same values. */
static void* lim_fns[VAMS_LIM_KINDS];
static void find_lim_fns(void) {
  static const char* const names[VAMS_LIM_KINDS] = {"pnjlim", "fetlim", "limvds", "limitlog"};
  if (!&vams_osdi_lim_table || !&vams_osdi_lim_table_len || !vams_osdi_lim_table) return;
  for (uint32_t k = 0; k < vams_osdi_lim_table_len; ++k)
    for (uint32_t j = 0; j < VAMS_LIM_KINDS; ++j)
      if (vams_osdi_lim_table[k].name && strcmp(vams_osdi_lim_table[k].name, names[j]) == 0)
        __atomic_store_n(&lim_fns[j], vams_osdi_lim_table[k].func_ptr, __ATOMIC_RELAXED);
}

static void* card_of(const vams_osdi_module* mod, void* model) {
  return AT(char, model, mod->layout.model_card);
}
static vams_dev_instance* dev_of(const vams_osdi_module* mod, void* inst) {
  return AT(vams_dev_instance, inst, mod->layout.inst_dev);
}
static vams_dev_layout dev_layout(const vams_model* m) {
  return *m->dev_layout;
}

static int told_of_simparams(const vams_osdi_module* mod, const vams_dev_instance* dev) {
  return dev->ctx || (mod->model->dev_layout->share & VAMS_DEV_SIMPARAM);
}

/* What the instance has outside its blob, by its address (vams_device.h). */
static vams_dev_owned* owned_of(const vams_osdi_module* mod, void* inst) {
  vams_dev_instance* dev = dev_of(mod, inst);
  if (!dev->owned) dev->owned = vams_dev_own(inst, mod->layout.inst_size, NULL);
  return dev->owned;
}
/* The same before a set-up, for an instance whose bytes the simulator may have copied from another's: that one's memory
 * is not its own. (Of the parameters it was given, a copy has the first VAMS_OSDI_SLOTS.) */
static vams_dev_owned* owned_anew(const vams_osdi_module* mod, void* inst) {
  vams_dev_instance* dev = dev_of(mod, inst);
  vams_dev_owned* owned = vams_dev_own(inst, mod->layout.inst_size, dev->owned);
  if (owned != dev->owned) {
    if (dev->owned) {
      AT(vams_osdi_slots, inst, mod->layout.inst_slots)->next = NULL;
      *AT(double*, inst, mod->layout.inst_observed) = NULL;
      dev->m = NULL;
    }
    dev->owned = owned;
  }
  return owned;
}

/* The slot of parameter `id` of an instance; null: it has none, and `make` is 0 or there is no memory. */
static vams_slot* slot_of(const vams_osdi_module* mod, void* inst, uint32_t id, int make, uint8_t** given) {
  for (vams_osdi_slots* s = AT(vams_osdi_slots, inst, mod->layout.inst_slots);; s = s->next) {
    for (uint32_t k = 0; k < VAMS_OSDI_SLOTS; ++k) {
      if (s->id[k] == 0) {
        if (!make) return NULL;
        s->id[k] = id + 1;
      }
      if (s->id[k] != id + 1) continue;
      if (given) *given = &s->given[k];
      return (vams_slot*)&s->value[k];
    }
    if (!s->next && (!make || !(s->next = (vams_osdi_slots*)vams_dev_own_part(owned_of(mod, inst), sizeof *s))))
      return NULL;
  }
}
/* The parameters given per instance ($mfactor apart), in order; free() it. `other`: whether a slot shows a value
 * that is not given. */
static vams_dev_override* overrides(const vams_osdi_module* mod, void* inst, uint32_t* count, int* other) {
  const vams_model* m = mod->model;
  uint32_t n = 0, room = 0;
  for (const vams_osdi_slots* s = AT(vams_osdi_slots, inst, mod->layout.inst_slots); s; s = s->next)
    room += VAMS_OSDI_SLOTS;
  vams_dev_override* list = (vams_dev_override*)malloc(sizeof *list * room);
  *count = 0;
  for (const vams_osdi_slots* s = AT(vams_osdi_slots, inst, mod->layout.inst_slots); s && list; s = s->next)
    for (uint32_t k = 0; k < VAMS_OSDI_SLOTS && s->id[k]; ++k) {
      const uint32_t id = s->id[k] - 1;
      if (other && !s->given[k]) *other = 1;
      if (!s->given[k] || id >= m->num_params) continue;
      const vams_slot* v = (const vams_slot*)&s->value[k];
      uint32_t at = n++;
      for (; at && list[at - 1].param > id; --at) list[at] = list[at - 1];
      list[at].param = id;
      list[at].value = is_string(m, id) ? 0.0 : slot_get(m, id, v);
      list[at].text = is_string(m, id) ? (v->str ? v->str : "") : NULL;
    }
  *count = n;
  return list;
}
/* The slots that show a value: what the instance uses. A default may follow a parameter given to the instance. */
static void show_values(const vams_osdi_module* mod, void* inst, const vams_dev_override* over, uint32_t num_over) {
  const vams_model* m = mod->model;
  vams_dev_instance* dev = dev_of(mod, inst);
  if (vams_dev_keep_row(dev, over, num_over) != 0) return;
  for (vams_osdi_slots* s = AT(vams_osdi_slots, inst, mod->layout.inst_slots); s; s = s->next)
    for (uint32_t k = 0; k < VAMS_OSDI_SLOTS && s->id[k]; ++k) {
      if (s->given[k]) continue;
      if (s->id[k] - 1 == m->num_params)
        s->value[k] = dev->mfactor;
      else if (!is_string(m, s->id[k] - 1))
        slot_put(m, s->id[k] - 1, (vams_slot*)&s->value[k], dev->row[s->id[k] - 1]);
    }
}

/* Op-vars and noise arguments are computed when something reads them, from what the last evaluation left in the
 * instance: its point, time, analysis (dev->step) and limiting history, and the state it started from, which the
 * next evaluation is the first to change. An op-var's address stays with the simulator, so from the first one on
 * every evaluation of the instance is observed. */
static double* observed_of(const vams_osdi_module* mod, void* inst) {
  const vams_model* m = mod->model;
  double** at = AT(double*, inst, mod->layout.inst_observed);
  if (!*at && (*at = (double*)vams_dev_own_part(owned_of(mod, inst),
                                                8u * ((size_t)mod->num_observed + 3 * (size_t)m->num_noise + 1))))
    for (uint32_t k = 0; k < mod->num_observed; ++k) (*at)[k] = m->state_init ? m->state_init[k] : 0.0;
  if (*at) dev_of(mod, inst)->env.noise = *at + mod->num_observed;
  return *at;
}
void vams_osdi_observe(const vams_osdi_module* mod, void* inst) {
  uint32_t* status = AT(uint32_t, inst, mod->layout.inst_status);
  if (!mod->observe || (*status & VAMS_OSDI_OBSERVED)) return;
  double* to = observed_of(mod, inst);
  if (!to || !(*status & VAMS_OSDI_EVALUATED)) return;
  vams_dev_instance* dev = dev_of(mod, inst);
  mod->observe(AT(double, inst, mod->layout.inst_x), dev->row, dev->cache, dev->temperature,
               *AT(double, inst, mod->layout.inst_t_eval), AT(double, dev, mod->model->dev_layout->inst_prev), to,
               &dev->env);
  *status |= VAMS_OSDI_OBSERVED;
}

/* What the instance allocated goes; what was given to it stays, in memory of its own again if it is much. */
static void release(const vams_osdi_module* mod, void* inst) {
  vams_dev_instance* dev = dev_of(mod, inst);
  vams_osdi_slots *first = AT(vams_osdi_slots, inst, mod->layout.inst_slots), *kept = NULL, **to = &kept;
  for (const vams_osdi_slots* s = first->next; s; s = s->next)
    if ((*to = (vams_osdi_slots*)malloc(sizeof *s))) **to = *s, (*to)->next = NULL, to = &(*to)->next;
  first->next = NULL;
  *AT(double*, inst, mod->layout.inst_observed) = NULL;
  *AT(uint32_t, inst, mod->layout.inst_status) = 0;
  if (dev->m)
    mod->model->contract->instance_free(dev);
  else if (dev->owned)
    vams_dev_disown(dev->owned), dev->owned = NULL;
  for (vams_osdi_slots *s = kept, *next; s; s = next) {
    next = s->next;
    for (uint32_t k = 0; k < VAMS_OSDI_SLOTS && s->id[k]; ++k) {
      uint8_t* given = NULL;
      vams_slot* slot = slot_of(mod, inst, s->id[k] - 1, 1, &given);
      if (slot) memcpy(slot, &s->value[k], sizeof *slot), *given = s->given[k];
    }
    free(s);
  }
}

void* vams_osdi_access(const vams_osdi_module* mod, void* inst, void* model, uint32_t id, uint32_t flags) {
  const vams_model* m = mod->model;
  const vams_osdi_layout* l = &mod->layout;
  uint32_t n = m->num_params;
  int set = (flags & ACCESS_FLAG_SET) != 0;
  if (id == VAMS_OSDI_RELEASE_ID && flags == VAMS_OSDI_ACCESS_RELEASE) { /* VerA's extension (vams_osdi.h) */
    if (inst) release(mod, inst);
    return NULL;
  }
  if (id == VAMS_OSDI_NOISE_ID && flags == VAMS_OSDI_ACCESS_NOISE) { /* VerA's extension (vams_osdi.h) */
    static _Thread_local vams_osdi_noise ext;
    if (!inst) return NULL;
    vams_dev_instance* dev = dev_of(mod, inst);
    if (dev->ready && !dev->row) { /* its kernel reads the parameters themselves */
      uint32_t count = 0;
      vams_dev_override* over = overrides(mod, inst, &count, NULL);
      if (over) (void)vams_dev_keep_row(dev, over, count);
      free(over);
    }
    ext.model = m;
    ext.dev = dev;
    return &ext;
  }
  /* the instance's own value ($mfactor: also what a reader without the flag wants) */
  if (id <= n && (flags & ACCESS_FLAG_INSTANCE || (id == n && !set && inst))) {
    if (!inst) return NULL;
    uint8_t* given = NULL;
    vams_slot* slot = slot_of(mod, inst, id, 0, &given);
    const int asked = slot != NULL;
    if (!slot && !(slot = slot_of(mod, inst, id, 1, &given))) return NULL;
    if (set) *given = 1;
    if (!set && !asked && dev_of(mod, inst)->ready) {
      uint32_t count = 0;
      vams_dev_override* over = overrides(mod, inst, &count, NULL);
      if (over) show_values(mod, inst, over, count);
      free(over);
    }
    return slot;
  }
  if (id > 2 * n) { /* an op-var: what the last evaluation left in the variable */
    uint32_t k = id - 2 * n - 1;
    if (!inst || k >= m->num_opvars || set) return NULL;
    if (!mod->observe) return AT(double, dev_of(mod, inst), dev_layout(m).inst_next) + m->opvars[k].cell;
    *AT(uint32_t, inst, l->inst_status) |= VAMS_OSDI_WATCHED;
    vams_osdi_observe(mod, inst);
    double* observed = observed_of(mod, inst);
    return observed ? observed + m->opvars[k].cell : NULL;
  }
  /* an instance parameter asked without the instance flag: the model card's value of it */
  uint32_t i = id <= n ? id : id - n - 1;
  if (!model) return NULL;
  if (set) AT(uint8_t, model, l->model_given)[i] = 1;
  return AT(vams_slot, model, l->model_slots) + i;
}

/* A number that tells two sets of simulator parameters apart, in what `told` says the instance depends
 * on: where the names are, the numbers (of "iteration", which changes at every iterate, only that it is
 * there) and the text. The products do not wait for each other. */
__extension__ typedef unsigned __int128 vams_u128;
static uint64_t fold(uint64_t a, uint64_t b) {
  vams_u128 p = (vams_u128)a * b;
  return (uint64_t)p ^ (uint64_t)(p >> 64);
}
static uint64_t one_id(const char* name, uint64_t v, uint32_t k) {
  return fold((uint64_t)(uintptr_t)name ^ 0xa0761d6478bd642full,
              v ^ (0xe7037ed1a0b428dbull + 0x8ebc6af09c88c6e3ull * k));
}
static uint64_t text_id(const OsdiSimParas* p) {
  uint64_t h = 0;
  for (uint32_t j = 0; p->names_str && p->names_str[j] && j < 256; ++j) {
    const char* const texts[2] = {p->names_str[j], p->vals_str[j] ? p->vals_str[j] : ""};
    for (int t = 0; t < 2; ++t)
      for (const char* c = texts[t];; ++c) {
        h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
        if (!*c) break;
      }
  }
  return h;
}
static uint64_t paras_id(const OsdiSimParas* p, const vams_osdi_paras* told) {
  uint64_t h = 0x9e3779b97f4a7c15ull + text_id(p), v;
  if (told->num_read <= VAMS_OSDI_PARAS_READ) {
    if (p->names != told->names || (p->names && p->names[told->count])) return 0;
    for (uint32_t k = 0; k < told->num_read; ++k) {
      memcpy(&v, &p->vals[told->read[k]], sizeof v);
      h += one_id(p->names[told->read[k]], v, k);
    }
    if (told->iteration != 0xffffu) h += one_id(p->names[told->iteration], 0, 256);
  } else {
    uint32_t k = 0;
    for (; p->names && p->names[k] && k < 256; ++k) {
      memcpy(&v, &p->vals[k], sizeof v);
      h += one_id(p->names[k], k == told->iteration ? 0 : v, k);
    }
    h = fold(h ^ k, 0x589965cc75374cc3ull);
  }
  return h ? h : 1u;
}
static uint32_t name_index(const OsdiSimParas* p, const char* name) {
  for (uint32_t k = 0; p->names && p->names[k] && k < 256; ++k)
    if (strcmp(p->names[k], name) == 0) return k;
  return 0xffffu;
}
/* Where the names lie that the instance depends on; the numbers under them are compared with the instance's own
 * (vams_env.simparam). Not where there is text. */
static uint64_t iteration_name(const OsdiSimParas* p, const vams_osdi_paras* told) {
  return told->iteration != 0xffffu ? (uint64_t)(uintptr_t)p->names[told->iteration] : 1u;
}
static uint64_t names_at(const OsdiSimParas* p, const vams_osdi_paras* told) {
  uint64_t h = iteration_name(p, told);
  for (uint32_t k = 0; k < told->num_read; ++k) h = 3u * h + (uint64_t)(uintptr_t)p->names[told->read[k]];
  return h;
}
static uint32_t iteration_of(const OsdiSimParas* p, const vams_osdi_paras* told) {
  return told->iteration != 0xffffu && p->vals[told->iteration] >= 1.0 ? (uint32_t)p->vals[told->iteration] : 1u;
}
static __attribute__((noinline)) uint32_t publish_anew(const vams_osdi_module* mod, void* inst, const OsdiSimParas* p) {
  const vams_model* m = mod->model;
  vams_osdi_paras* told = AT(vams_osdi_paras, inst, mod->layout.inst_published);
  const int silent = !p->names_str || !p->names_str[0];
  if (told->id == 0 || told->plain || paras_id(p, told) != told->id) {
    void* dev = dev_of(mod, inst); /* $simparam, and the names the run-time library reads ("module", "path") */
    uint32_t count = 0;
    for (; p->names && p->names[count] && count < 256; ++count)
      m->contract->set_simparam(dev, p->names[count], p->vals[count]);
    for (uint32_t k = 0; p->names_str && p->names_str[k] && k < 256; ++k)
      m->contract->set_simparam_text(dev, p->names_str[k], p->vals_str[k] ? p->vals_str[k] : "");
    told->names = p->names;
    told->count = (uint16_t)count;
    told->iteration = (uint16_t)name_index(p, "iteration");
    told->num_read = m->num_simparams <= VAMS_OSDI_PARAS_READ && count < 256 ? (uint16_t)m->num_simparams : 0xffffu;
    for (uint32_t k = 0; told->num_read <= VAMS_OSDI_PARAS_READ && k < told->num_read; ++k) {
      told->read[k] = (uint16_t)name_index(p, m->simparams[k]);
      /* it may appear; a name that is not constant is "" here */
      if (told->read[k] == 0xffffu) told->num_read = 0xffffu;
    }
    told->plain = silent && p->names && told->num_read <= VAMS_OSDI_PARAS_READ;
    told->id = told->plain ? names_at(p, told) : paras_id(p, told);
  }
  return iteration_of(p, told);
}
uint32_t vams_osdi_publish(const vams_osdi_module* mod, void* inst, const OsdiSimParas* p) {
  if (!p) return 1;
  const vams_osdi_paras* told = AT(vams_osdi_paras, inst, mod->layout.inst_published);
  if (!told->plain || (p->names_str && p->names_str[0]) || p->names != told->names || p->names[told->count])
    return publish_anew(mod, inst, p);
  const double* known = AT(vams_dev_instance, inst, mod->layout.inst_dev)->env.simparam;
  uint64_t names = iteration_name(p, told), differ = 0;
  for (uint32_t k = 0; k < told->num_read; ++k) {
    const uint32_t at = told->read[k];
    uint64_t a, b;
    memcpy(&a, &p->vals[at], sizeof a), memcpy(&b, &known[k], sizeof b);
    names = 3u * names + (uint64_t)(uintptr_t)p->names[at];
    differ |= a ^ b;
  }
  return (differ | (names ^ told->id)) == 0 ? iteration_of(p, told) : publish_anew(mod, inst, p);
}

void vams_osdi_setup_model(const vams_osdi_module* mod, void* handle, void* model, OsdiSimParas* sim_params,
                           OsdiInitInfo* res) {
  const vams_model* m = mod->model;
  const vams_contract* C = m->contract;
  const vams_osdi_layout* l = &mod->layout;
  (void)sim_params;
  res->flags = 0;
  res->num_errors = 0;
  res->errors = NULL;
  find_lim_fns();
  if (!model) {
    log_message(handle, LOG_LVL_FATAL, "setup_model: no model data\n");
    res->flags |= EVAL_RET_FLAG_FATAL;
    return;
  }
  vams_slot* slots = AT(vams_slot, model, l->model_slots);
  const uint8_t* given = AT(uint8_t, model, l->model_given);
  void* card = card_of(mod, model);
  C->card_init(m, card);
  for (uint32_t i = 0; i < m->num_params; ++i) {
    if (!given[i]) {
      /* the simulator reads defaults back through access() (a 64-bit integer as its number) */
      slot_put(m, i, &slots[i], C->card_get(card, i));
      continue;
    }
    if (is_string(m, i))
      C->card_set_text(card, i, slots[i].str ? slots[i].str : "");
    else
      C->card_set(card, i, slot_get(m, i, &slots[i]));
    if (!in_range(m, i, slot_get(m, i, &slots[i]))) out_of_range(res, m->num_params + 1 + i);
  }
  char report[2048];
  char where[300];
  if (C->card_prepare(card, report, sizeof report) != VAMS_CARD_OK) {
    snprintf(where, sizeof where, "model of `%s`", m->name);
    refused(handle, res, where, report);
  }
}

/* The collapsed pairs, two per collapsible branch (vams_model.h), as the contract decided. The simulator merges them in
 * this order, but never two nodes of its own (connected terminals, ground) with each other. Such a short stays a branch:
 * its current is an unknown, its equation V(a, b) = 0. So the merging is followed here: group[i] is the group's lowest
 * node, 0 standing for ground, i + 1 for node i. */
static int collapse_pairs(const vams_osdi_module* mod, void* inst, uint32_t num_terminals) {
  const vams_model* m = mod->model;
  const uint32_t nodes = m->num_nodes;
  bool* collapsed = AT(bool, inst, mod->layout.inst_collapsed);
  if (!m->num_collapsible) {
    collapsed[0] = false;
    return 0;
  }
  uint32_t* group = (uint32_t*)malloc(((size_t)nodes + 1) * sizeof(uint32_t));
  if (!group) return -1;
  const uint8_t* shorted = AT(uint8_t, dev_of(mod, inst), dev_layout(m).inst_collapsed);
  for (uint32_t i = 0; i <= nodes; ++i) group[i] = i;
  for (uint32_t k = 0; k < m->num_collapsible; ++k) {
    const vams_collapsible* c = &m->collapsible[k];
    const uint32_t a = group[c->node + 1], b = c->into < nodes ? group[c->into + 1] : 0;
    const uint32_t into = a < b ? a : b, from = a < b ? b : a;
    const bool merges = shorted[k] && (a == b || from > num_terminals);
    collapsed[2 * k] = merges;
    collapsed[2 * k + 1] = merges || (c->flags & VAMS_COLLAPSE_FLOW);
    for (uint32_t i = 0; merges && a != b && i <= nodes; ++i)
      if (group[i] == from) group[i] = into;
  }
  free(group);
  return 0;
}

uint64_t vams_osdi_hot;

void vams_osdi_setup_instance(const vams_osdi_module* mod, void* handle, void* inst, void* model, double temperature,
                              uint32_t num_terminals, OsdiSimParas* sim_params, OsdiInitInfo* res) {
  const vams_model* m = mod->model;
  const vams_contract* C = m->contract;
  const vams_osdi_layout* l = &mod->layout;
  uint32_t n = m->num_params, nodes = m->num_nodes, jac = m->num_jac_entries;
  res->flags = 0;
  res->num_errors = 0;
  res->errors = NULL;
  if (!inst || !model) {
    log_message(handle, LOG_LVL_FATAL, "setup_instance: no instance or model data\n");
    res->flags |= EVAL_RET_FLAG_FATAL;
    return;
  }
  const uint32_t watched = *AT(uint32_t, inst, l->inst_status) & VAMS_OSDI_WATCHED;
  *AT(uint32_t, inst, l->inst_status) = watched;
  char where[300];
  snprintf(where, sizeof where, "instance of `%s`", m->name);
  if (num_terminals > m->num_terminals) {
    char text[200];
    snprintf(text, sizeof text, "%u terminals connected, the module has %u\n", num_terminals, m->num_terminals);
    refused(handle, res, where, text);
    return;
  }
  void* card = card_of(mod, model);
  vams_dev_instance* dev = dev_of(mod, inst);
  vams_dev_owned* owned = owned_anew(mod, inst);
  if (!owned) {
    refused(handle, res, where, "out of memory\n");
    return;
  }
  if (dev->m != m) { /* a fresh blob: nothing but what access() put there */
    C->instance_create(m, dev);
    dev->owned = owned;
    __atomic_fetch_add(&vams_osdi_hot, l->inst_size, __ATOMIC_RELAXED);
  }
  uint32_t num_over = 0;
  int shows = 0;
  vams_dev_override* over = overrides(mod, inst, &num_over, &shows);
  for (uint32_t k = 0; over && k < num_over; ++k)
    if (!in_range(m, over[k].param, over[k].value)) out_of_range(res, over[k].param);
  uint8_t* mfactor_given = NULL;
  const vams_slot* mfactor = slot_of(mod, inst, n, 0, &mfactor_given);
  const double copies = mfactor && *mfactor_given ? mfactor->real
                        : AT(uint8_t, model, mod->layout.model_given)[n]
                            ? AT(vams_slot, model, mod->layout.model_slots)[n].real
                            : 1.0;
  char report[2048] = "";
  if (!over || vams_dev_bind(dev, card, num_terminals, over, num_over, copies, temperature, report, sizeof report) !=
                   VAMS_CARD_OK) {
    free(over);
    refused(handle, res, where, report);
    return; /* not set up: eval refuses the instance */
  }
  if (shows) show_values(mod, inst, over, num_over); /* a default may follow an instance's parameter */
  free(over);
  if (collapse_pairs(mod, inst, num_terminals) != 0) {
    refused(handle, res, where, "out of memory\n");
    return;
  }
  if (told_of_simparams(mod, dev)) {
    AT(vams_osdi_paras, inst, l->inst_published)->id = 0;
    (void)vams_osdi_publish(mod, inst, sim_params);
  }
  dev->env.lim_fns = lim_fns;
  if (m->num_limits) {
    dev->env.lim_rhs = AT(double, inst, l->inst_lim_res); /* the kernel writes where the simulator reads */
    dev->env.lim_rhs_q = AT(double, inst, l->inst_lim_q);
    memset(AT(double, inst, l->inst_lim_res), 0, 8u * nodes);
    memset(AT(double, inst, l->inst_lim_q), 0, 8u * nodes);
  }
  /* A fresh start every time: the simulator may set an instance up again. */
  memset(AT(double, inst, l->inst_x), 0, 8u * nodes);
  memset(AT(double, inst, l->inst_res), 0, 8u * nodes);
  memset(AT(double, inst, l->inst_q), 0, 8u * nodes);
  memset(AT(double, inst, l->inst_jac), 0, 8u * jac);
  memset(AT(double, inst, l->inst_jac_q), 0, l->inst_react_ptr - l->inst_jac_q);
  *AT(double, inst, l->inst_t_eval) = 0.0;
  *AT(double, inst, l->inst_bound) = INFINITY;
  *AT(uint32_t, inst, l->inst_status) = VAMS_OSDI_READY | watched;
  if (mod->narrow_cell != 0xffffffffu) {
    uint64_t word;
    memcpy(&word, &dev->cache[mod->narrow_cell], sizeof word);
    if (word >> mod->narrow_bit & 1) *AT(uint32_t, inst, l->inst_status) |= VAMS_OSDI_NARROW;
  }
  double* observed = *AT(double*, inst, l->inst_observed); /* an op-var's address is good for the instance's life */
  for (uint32_t k = 0; observed && k < mod->num_observed; ++k) observed[k] = m->state_init ? m->state_init[k] : 0.0;
  if (observed) (void)observed_of(mod, inst);
  /* a host that marks its accepted points with CALC_OP says so (committing state, at the top) */
  for (uint32_t k = 0; sim_params && sim_params->names && sim_params->names[k] && k < 256; ++k)
    if (strcmp(sim_params->names[k], "vera_calc_op_accepts") == 0 && sim_params->vals[k] != 0.0)
      *AT(uint32_t, inst, l->inst_status) |= VAMS_OSDI_OP_COMMITS | VAMS_OSDI_WATCHED;
}

/* what an accepted point printed ($strobe, $display), and its run-time warnings. Where the iterates only took a note
 * that there is something to print, the observer makes the text now, from the point of the last evaluation. */
static void say(const vams_osdi_module* mod, void* inst, void* handle) {
  const vams_contract* C = mod->model->contract;
  vams_dev_instance* dev = dev_of(mod, inst);
  uint32_t len = 0;
  if (dev->env.untold) vams_osdi_observe(mod, inst);
  const char* text = C->display(dev, &len);
  if (len) log_text(handle, LOG_LVL_DISPLAY, text, len);
  for (uint32_t k = 0; (text = C->eval_text(dev, VAMS_TEXT_MESSAGE, k, &len)) != NULL; ++k) {
    char* line = (char*)malloc(len + 2);
    if (!line) break;
    memcpy(line, text, len);
    line[len] = '\n', line[len + 1] = 0;
    log_message(handle, LOG_LVL_WARN, line);
    free(line);
  }
}

void vams_osdi_commit(const vams_osdi_module* mod, void* handle, void* inst, uint32_t aloud) {
  const vams_contract* C = mod->model->contract;
  vams_dev_instance* dev = dev_of(mod, inst);
  if (aloud) say(mod, inst, handle);
  C->state_ctl(dev, VAMS_STATE_COMMIT);
}

/* What follows an evaluation that ended with status `s`: its messages, the commit of an accepted point
 * (CALC_OP), the step bound, the answer. */
static uint32_t conclude(const vams_osdi_module* mod, void* handle, void* inst, double abstime, uint32_t s, int again,
                         int op) {
  const vams_model* m = mod->model;
  const vams_contract* C = m->contract;
  vams_dev_instance* dev = dev_of(mod, inst);
  if (!again) { /* $debug: every evaluation */
    uint32_t len = 0;
    const char* text = C->eval_text(dev, VAMS_TEXT_DEBUG, 0, &len);
    if (text && len) log_text(handle, LOG_LVL_DEBUG, text, len);
  }
  const uint32_t f = *AT(uint32_t, inst, mod->layout.inst_flags);
  if (op) {
    /* an accepted point */
    if (!C->eval_text(dev, VAMS_TEXT_FAILURE, 0, NULL)) vams_osdi_commit(mod, handle, inst, 1);
  } else if ((f & (CALC_RESIST_JACOBIAN | CALC_REACT_JACOBIAN)) && !(f & CALC_RESIST_RESIDUAL) &&
             !(f & ANALYSIS_TRAN)) {
    /* the derivatives alone: the solver has the operating point and prepares the small-signal analysis */
    say(mod, inst, handle);
  }
  /* the step bound the simulator reads (bound_step_offset): $bound_step, and the next
   * time an operator changes course (OSDI has no breakpoints; VerA 0.23 does the same) */
  double bound = C->bound_step(dev), next = C->next_breakpoint(dev, abstime);
  if (isfinite(next) && next - abstime < bound) bound = next - abstime;
  *AT(double, inst, mod->layout.inst_bound) = bound;
  uint32_t ret = 0;
  char text[300];
  /* with CALC_OP commits: among the warnings of the accepted point */
  if ((s & VAMS_STATUS_UNSETTLED) && !(*AT(uint32_t, inst, mod->layout.inst_status) & VAMS_OSDI_OP_COMMITS)) {
    snprintf(text, sizeof text, "instance of `%s`: a branch flow that is read depends on itself and did not settle\n",
             m->name);
    log_message(handle, LOG_LVL_WARN, text);
  }
  if (s & VAMS_STATUS_FATAL) {
    uint32_t len = 0;
    const char* why = C->eval_text(dev, VAMS_TEXT_FAILURE, 0, &len);
    if (why && len)
      snprintf(text, sizeof text, "instance of `%s`: %.*s\n", m->name, (int)len, why);
    else if (s & VAMS_STATUS_INDEX)
      snprintf(text, sizeof text, "instance of `%s`: an array index is outside its variable\n", m->name);
    else
      snprintf(text, sizeof text, "instance of `%s`: the evaluation failed ($fatal)\n", m->name);
    log_message(handle, LOG_LVL_FATAL, text);
    ret |= EVAL_RET_FLAG_FATAL;
  }
  if (s & (VAMS_STATUS_LIMITED | VAMS_STATUS_VETO)) ret |= EVAL_RET_FLAG_LIM; /* not converged */
  if (s & VAMS_STATUS_FINISH) ret |= EVAL_RET_FLAG_FINISH;
  if (s & VAMS_STATUS_STOP) ret |= EVAL_RET_FLAG_STOP;
  return ret;
}

#define VAMS_CALC_RESIST (CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_RESIST_LIM_RHS)
#define VAMS_CALC_REACT (CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN | CALC_REACT_LIM_RHS)

/* Which evaluation runs depends on the CALC_* flags: if nothing reactive is asked for,
 * the resistive one, and the stored charges and dQ/dV keep the values of the last
 * evaluation that computed them. A call with no CALC_* flag at all computes everything
 * (VerA 0.23's own hosts call eval with flags = 0 for a DC point); a library built with
 * --osdi-calc=all does not look at the flags. */
uint32_t vams_osdi_eval(const vams_osdi_module* mod, void* handle, void* inst, void* model, OsdiSimInfo* info) {
  const vams_model* m = mod->model;
  const vams_contract* C = m->contract;
  const vams_osdi_layout* l = &mod->layout;
  uint32_t nodes = m->num_nodes, limits = m->num_limits;
  (void)model;
  uint32_t* status = inst ? AT(uint32_t, inst, l->inst_status) : NULL;
  if (!inst || !info || !info->prev_solve || !(*status & VAMS_OSDI_READY)) {
    log_message(handle, LOG_LVL_FATAL, "eval: the instance was not set up (setup_instance failed or was not called)\n");
    return EVAL_RET_FLAG_FATAL;
  }
  vams_dev_instance* dev = dev_of(mod, inst);
  const vams_dev_layout* const dl = m->dev_layout;
  const uint32_t* node_mapping = AT(uint32_t, inst, l->inst_node_mapping);
  double* x = AT(double, inst, l->inst_x);
  double* t_eval = AT(double, inst, l->inst_t_eval);
  uint32_t* last_flags = AT(uint32_t, inst, l->inst_flags);
  uint32_t f = info->flags;
  const int op = (f & CALC_OP) && (*status & VAMS_OSDI_OP_COMMITS); /* an accepted point */
  /* The accepted evaluation at the point of the last one (the same unknowns, time, flags and
   * limiting history) is that evaluation: it is not repeated (a repeat would run the model's
   * effects, a $fopen, a $random, once more). */
  int again =
      op && (*status & VAMS_OSDI_EVALUATED) && *t_eval == info->abstime && *last_flags == (f & ~(uint32_t)CALC_OP);
  /* the analysis, as VerA 0.23 reads the flags */
  vams_sim_state sim;
  memset(&sim, 0, sizeof sim);
  int tran = (f & ANALYSIS_TRAN) && (f & CALC_REACT_RESIDUAL);
  sim.kind = (f & ANALYSIS_AC)      ? VAMS_SIM_AC
             : (f & ANALYSIS_NOISE) ? VAMS_SIM_NOISE
             : tran                 ? VAMS_SIM_TRAN
             : (f & ANALYSIS_IC)    ? VAMS_SIM_IC
                                    : VAMS_SIM_DC;
  sim.t = info->abstime;
  /* commit what the simulator has moved past, before anything of its point changes (an observer may look at it) */
  const int accepts = (*status & VAMS_OSDI_ACCEPTS) != 0;
  if ((*status & VAMS_OSDI_EVALUATED) && !(*status & VAMS_OSDI_OP_COMMITS) &&
      (accepts ? (*status & VAMS_OSDI_ACCEPTED) != 0 : tran && info->abstime > *t_eval))
    vams_osdi_commit(mod, handle, inst, tran || accepts);
  *status &= ~VAMS_OSDI_ACCEPTED;
  for (uint32_t i = 0; i < nodes; ++i) {
    double v = info->prev_solve[node_mapping[i]];
    if (again && memcmp(&v, &x[i], sizeof v) != 0) again = 0;
    x[i] = v;
  }
  if (tran) sim.dt = info->abstime > dev->t_accepted ? info->abstime - dev->t_accepted : 0.0;
  sim.initial_step = !dev->has_accepted; /* every iterate of the first point */
  sim.analog_initial = sim.initial_step;
  if (mod->options & VAMS_OSDI_V05) { /* a 0.5 host says where the analysis begins and ends */
    if (f & INITIAL_STEP) sim.initial_step = 1;
    if (f & FINAL_STEP) sim.final_step = 1;
  }
  sim.iteration = 1; /* or what the simulator publishes as $simparam("iteration") */
  if (told_of_simparams(mod, dev)) sim.iteration = vams_osdi_publish(mod, inst, &info->paras);
  /* The simulator's state vectors (state_idx): each $limit's value at the previous iterate.
   * The variables that keep their value: inst_prev of the contract's instance, as committed. */
  const uint32_t* state_idx = AT(uint32_t, inst, l->inst_state_idx);
  double* lim_prev = AT(double, dev, dl->inst_lim_prev);
  for (uint32_t k = 0; k < limits; ++k) {
    double v = info->prev_state ? info->prev_state[state_idx[k]] : 0.0;
    if (again && memcmp(&v, &lim_prev[k], sizeof v) != 0) again = 0;
    lim_prev[k] = v;
  }
  uint32_t calc = f & (VAMS_CALC_RESIST | VAMS_CALC_REACT);
  int reactive = calc == 0 || (calc & VAMS_CALC_REACT) != 0 || (mod->options & VAMS_OSDI_CALC_ALL) != 0;
  uint32_t flags = (reactive ? 0u : VAMS_EVAL_RESIST_ONLY) | ((f & INIT_LIM) ? VAMS_EVAL_INIT_LIM : 0u) |
                   ((f & ENABLE_LIM) ? VAMS_EVAL_LIMIT : 0u) | VAMS_DEV_KEEP_LIM_Q;
  double* res = AT(double, inst, l->inst_res);
  double* q = AT(double, inst, l->inst_q);
  double* jr = AT(double, inst, l->inst_jac);
  double* jq = AT(double, inst, l->inst_jac_q);
  uint32_t s = again ? dev->last_status : C->eval(dev, x, sim, flags, res, q, jr, jq);
  *last_flags = f & ~(uint32_t)CALC_OP;
  if (info->next_state) {
    const double* lim_next = AT(double, dev, dl->inst_lim_next);
    for (uint32_t k = 0; k < limits; ++k) info->next_state[state_idx[k]] = lim_next[k];
  }
  *t_eval = info->abstime;
  *status |= VAMS_OSDI_EVALUATED;
  if (!again) *status &= ~VAMS_OSDI_OBSERVED;
  if (*status & VAMS_OSDI_WATCHED) vams_osdi_observe(mod, inst); /* before a commit changes the state it starts from */
  const uint32_t ret = conclude(mod, handle, inst, info->abstime, s, again, op);
  if (op) *status &= ~VAMS_OSDI_EVALUATED; /* committed: the next evaluation is another one */
  return ret;
}

uint32_t vams_osdi_finish(const vams_osdi_module* mod, void* handle, void* inst, double abstime, uint32_t status) {
  return conclude(mod, handle, inst, abstime, vams_dev_evaluated(dev_of(mod, inst), status, abstime), 0, 0);
}

void vams_osdi_load_noise(const vams_osdi_module* mod, void* inst, void* model, double freq, double* noise_dens) {
  (void)model;
  vams_osdi_observe(mod, inst);
  if (mod->model->num_noise) mod->model->contract->noise_psd(dev_of(mod, inst), freq, noise_dens);
}

/* density = power / f^exponent; the density at 1 Hz and its slope, whatever kind the source is */
void vams_osdi_load_noise_params(const vams_osdi_module* mod, void* inst, void* model, double* power,
                                 double* exponent) {
  const vams_model* m = mod->model;
  (void)model;
  if (!m->num_noise) return;
  vams_osdi_observe(mod, inst);
  m->contract->noise_psd(dev_of(mod, inst), 2.0, exponent);
  m->contract->noise_psd(dev_of(mod, inst), 1.0, power);
  for (uint32_t k = 0; k < m->num_noise; ++k)
    exponent[k] = m->noise[k].kind == VAMS_NOISE_FLICKER && power[k] != 0.0 && exponent[k] != 0.0
                      ? log2(power[k] / exponent[k])
                      : 0.0;
}
/* 0.5: the point of the last eval is accepted. It is committed when the next evaluation
 * begins: what it printed needs the simulator's handle, which this call does not get. */
void vams_osdi_accept(const vams_osdi_module* mod, void* inst, void* model, OsdiSimInfo* info) {
  (void)model, (void)info;
  uint32_t* status = inst ? AT(uint32_t, inst, mod->layout.inst_status) : NULL;
  if (status && (*status & VAMS_OSDI_READY))
    *status |= VAMS_OSDI_ACCEPTS | (*status & VAMS_OSDI_EVALUATED ? VAMS_OSDI_ACCEPTED : 0u);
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
  if (mod->model->num_limits) add_per_node(mod, inst, mod->layout.inst_lim_res, dst, -1.0);
}
void vams_osdi_load_limit_rhs_react(const vams_osdi_module* mod, void* inst, void* model, double* dst) {
  (void)model;
  if (mod->model->num_limits) add_per_node(mod, inst, mod->layout.inst_lim_q, dst, -1.0);
}

/* Where entry k has its reactive value and pointer; `next` counts the entries before it that have the part. */
static uint32_t react_at(const vams_osdi_module* mod, uint32_t k, uint32_t* next) {
  if (!(mod->model->dev_layout->share & VAMS_DEV_DENSE_REACT)) return k;
  return (mod->model->jac_entries[k].flags & VAMS_JAC_REACT) ? (*next)++ : 0;
}

/* The SPICE right-hand side J x - I(x) + lim_rhs per node, at the point eval used (kept
 * in the instance; prev_solve is not read). With `alpha`, plus alpha * (Jq x + lim_rhs_q):
 * the simulator subtracts its own integrated dQ/dt. */
static void spice_rhs(const vams_osdi_module* mod, void* inst, double* dst, double alpha) {
  const vams_model* m = mod->model;
  const vams_osdi_layout* l = &mod->layout;
  const uint32_t* node_mapping = AT(uint32_t, inst, l->inst_node_mapping);
  const double* x = AT(double, inst, l->inst_x);
  const double* res = AT(double, inst, l->inst_res);
  const double* jr = AT(double, inst, l->inst_jac);
  const double* jq = AT(double, inst, l->inst_jac_q);
  const double* lr = AT(double, inst, l->inst_lim_res);
  const double* lq = AT(double, inst, l->inst_lim_q);
  for (uint32_t k = 0, r = 0; k < m->num_jac_entries; ++k) {
    const vams_jacobian_entry* e = &m->jac_entries[k];
    double g = (e->flags & VAMS_JAC_RESIST) ? jr[k] : 0.0;
    const uint32_t q = react_at(mod, k, &r);
    if (alpha != 0.0 && (e->flags & VAMS_JAC_REACT)) g += alpha * jq[q];
    dst[node_mapping[e->row]] += g * x[e->col];
  }
  for (uint32_t i = 0; i < m->num_nodes; ++i) {
    double v = m->num_limits ? lr[i] - res[i] : -res[i];
    if (alpha != 0.0 && m->num_limits) v += alpha * lq[i];
    dst[node_mapping[i]] += v;
  }
}
void vams_osdi_load_spice_rhs_dc(const vams_osdi_module* mod, void* inst, void* model, double* dst,
                                 double* prev_solve) {
  (void)model, (void)prev_solve;
  spice_rhs(mod, inst, dst, 0.0);
}
void vams_osdi_load_spice_rhs_tran(const vams_osdi_module* mod, void* inst, void* model, double* dst,
                                   double* prev_solve, double alpha) {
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
  for (uint32_t k = 0, r = 0; k < m->num_jac_entries; ++k) {
    const uint32_t q = react_at(mod, k, &r);
    if ((m->jac_entries[k].flags & VAMS_JAC_REACT) && ptr[q]) *ptr[q] += alpha * jq[q];
  }
}
/* for harmonic balance: into the matrix whose elements lie `offset` doubles further on */
void vams_osdi_load_jacobian_with_offset_resist(const vams_osdi_module* mod, void* inst, void* model, size_t offset) {
  const vams_model* m = mod->model;
  double** ptr = AT(double*, inst, mod->layout.inst_jac_ptr);
  const double* jr = AT(double, inst, mod->layout.inst_jac);
  (void)model;
  for (uint32_t k = 0; k < m->num_jac_entries; ++k)
    if ((m->jac_entries[k].flags & VAMS_JAC_RESIST) && ptr[k]) ptr[k][offset] += jr[k];
}
void vams_osdi_load_jacobian_with_offset_react(const vams_osdi_module* mod, void* inst, void* model, size_t offset) {
  const vams_model* m = mod->model;
  double** ptr = AT(double*, inst, mod->layout.inst_react_ptr);
  const double* jq = AT(double, inst, mod->layout.inst_jac_q);
  (void)model;
  for (uint32_t k = 0, r = 0; k < m->num_jac_entries; ++k) {
    const uint32_t q = react_at(mod, k, &r);
    if ((m->jac_entries[k].flags & VAMS_JAC_REACT) && ptr[q]) ptr[q][offset] += jq[q];
  }
}
/* The companion matrix of a transient step goes into the resistive slots. */
void vams_osdi_load_jacobian_tran(const vams_osdi_module* mod, void* inst, void* model, double alpha) {
  const vams_model* m = mod->model;
  double** ptr = AT(double*, inst, mod->layout.inst_jac_ptr);
  const double* jr = AT(double, inst, mod->layout.inst_jac);
  const double* jq = AT(double, inst, mod->layout.inst_jac_q);
  (void)model;
  for (uint32_t k = 0, r = 0; k < m->num_jac_entries; ++k) {
    uint32_t flags = m->jac_entries[k].flags;
    double g = (flags & VAMS_JAC_RESIST) ? jr[k] : 0.0;
    const uint32_t q = react_at(mod, k, &r);
    if (flags & VAMS_JAC_REACT) g += alpha * jq[q];
    if (ptr[k]) *ptr[k] += g;
  }
}

uint32_t vams_osdi_given_flag_model(const vams_osdi_module* mod, void* model, uint32_t id) {
  uint32_t n = mod->model->num_params;
  if (!model || id <= n || id > 2 * n) return 0;
  return AT(uint8_t, model, mod->layout.model_given)[id - n - 1] ? 1u : 0u;
}
uint32_t vams_osdi_given_flag_instance(const vams_osdi_module* mod, void* inst, uint32_t id) {
  uint8_t* given = NULL;
  if (!inst || id > mod->model->num_params || !slot_of(mod, inst, id, 0, &given)) return 0;
  return *given ? 1u : 0u;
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
  for (uint32_t k = 0, r = 0; k < m->num_jac_entries; ++k) {
    const uint32_t q = react_at(mod, k, &r);
    if (m->jac_entries[k].flags & VAMS_JAC_REACT) *dst++ = jq[q];
  }
}
