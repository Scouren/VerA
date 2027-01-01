/* The device contract's run-time library (libvamsdev.a, vams_device.c): the functions of
 * vams_contract (vams_model.h) over a module's kernels and tables, written once in C.
 *
 * A host sees cards and instances as bytes it allocates (vams_model.card_size,
 * instance_size). Their layout is computed here, by one function that the C library and
 * the emitter (src/backend) both use, so the sizes in a descriptor and the offsets the
 * library uses cannot disagree. EXTEND(contract): more per-instance data is a field of
 * vams_dev_layout and a line in vams_dev_layout_of.
 *
 * The OSDI callbacks (vams_osdi.c) are a client of this library: an OSDI model blob holds
 * a card, an instance blob an instance.
 *
 * Also here: the limiting functions of $limit (pnjlim, fetlim, limvds, limitlog), with the
 * signature OSDI uses for the simulator's own (vams_dev_limit_fn).
 */
#ifndef VAMS_DEVICE_H
#define VAMS_DEVICE_H
#include <stdbool.h>
#include <stddef.h>

#include "vams_model.h"
#include "vams_sim.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The counts a layout depends on (all from the descriptor). */
typedef struct vams_dev_counts {
  uint32_t params, cache, state, limits, nodes, entries, noise, ac, flows, collapsible, op_sites, terminals, ac_dyn,
      ac_dyn_sites, simparams;
  uint32_t share;      /* VAMS_DEV_SHARE | VAMS_DEV_SHARE_*: instances as an OSDI library has them */
  uint32_t card_cache; /* with VAMS_DEV_SHARE: the first cells of the cache, which no instance parameter changes */
} vams_dev_counts;
/* What the set-up of an instance leaves and no evaluation changes (the set-up cache, the given flags, the connected
 * ports, the parameter row where the kernels read it) is a block of its own, one for all the instances it is the same
 * for (vams_dev_shared). A simulator has thousands of instances and few different ones, and an evaluation in a large
 * circuit waits for memory. An instance of the contract's own hosts, who free it, may keep all of it inside.
 * Instances of one model that differ in their geometry still share what follows from its card alone (card_cache): a
 * block of its own then, whose address stands in the cell before the others'. */
#define VAMS_DEV_SHARE 1u
#define VAMS_DEV_SHARE_ROW 2u     /* the kernels read parameters from the row */
#define VAMS_DEV_NO_CTX 4u        /* no kernel does anything with the run-time library's context */
#define VAMS_DEV_SIMPARAM 32u     /* ... but one reads numbers of the simulator's: vams_env.simparam alone */
#define VAMS_DEV_DENSE_REACT 16u  /* JQ has the entries with a reactive part only, in their order */
#define VAMS_DEV_OBSERVED 8u      /* the noise arguments belong to an observer (vams_osdi_module.observe) */
#define VAMS_DEV_NOISE_LATER 64u  /* ... to vams_model.eval_nodes_noise: the instance keeps the point for it */
#define VAMS_DEV_NOISE_STATE 128u /* ... which reads what the last accepted point left */

/* Byte offsets inside a card and an instance. */
typedef struct vams_dev_layout {
  uint32_t card_values; /* double[params]: given values, then (card_prepare) the values the model uses */
  uint32_t card_text;   /* const char*[params] */
  uint32_t card_given;  /* uint8_t[params] */
  /* double[params]: after card_prepare, the values the model uses (dependent defaults evaluated) */
  uint32_t card_out;
  uint32_t card_out_text; /* const char*[params] */
  uint32_t card_size;
  uint32_t inst_row;                      /* double[params]: P, as the kernels read it */
  uint32_t inst_text;                     /* const char*[params]: string parameters */
  uint32_t inst_over;                     /* double[params + 2]: instance overrides, then $mfactor, the temperature */
  uint32_t inst_over_text;                /* const char*[params] */
  uint32_t inst_over_given;               /* uint8_t[params + 2] */
  uint32_t inst_given;                    /* uint8_t[params]: given by the card or the instance ($param_given) */
  uint32_t inst_cache;                    /* double[cache] */
  uint32_t inst_prev, inst_next;          /* double[state] */
  uint32_t inst_lim_prev, inst_lim_next;  /* double[limits] */
  uint32_t inst_lim_rhs, inst_lim_rhs_q;  /* double[nodes] */
  uint32_t inst_res, inst_chg;            /* double[nodes]: scratch of update_state, const_jacobian */
  uint32_t inst_jr, inst_jq;              /* double[entries] */
  uint32_t inst_noise, inst_ac;           /* double[3 * noise], double[3 * ac] */
  uint32_t inst_noise_at;                 /* double[nodes]: the last point evaluated (VAMS_DEV_NOISE_LATER) */
  uint32_t inst_flow_mode;                /* uint8_t[flows] */
  uint32_t inst_collapsed;                /* uint8_t[collapsible] */
  uint32_t inst_ports;                    /* uint8_t[terminals] */
  uint32_t inst_op_acc, inst_op_next;     /* vams_op_state[op_sites] */
  uint32_t inst_ac_dyn, inst_ac_dyn_site; /* double[ac_dyn], double[2 * ac_dyn_sites] */
  uint32_t inst_simparam;                 /* double[simparams]: vams_env.simparam */
  uint32_t inst_texts;                    /* vams_dev_texts */
  uint32_t inst_size;
  /* as in the counts; then inst_row, inst_text, inst_given, inst_ports and inst_cache are offsets in the block */
  uint32_t share;
  uint32_t shared_size;
  /* cells of the card's own block, 0: there is none. Else the pointer to it stands at inst_cache */
  uint32_t shared_card;
} vams_dev_layout;

/* The fixed part of an instance; the arrays follow it. What every evaluation reads and writes stands together: the end of
 * env (from step on), what follows it here, and the first arrays (vams_dev_layout_of). What only set-up, a
 * message or a model with operators needs is in front, so that a large circuit leaves it out of the caches. */
typedef struct vams_dev_instance {
  /* few */
  const vams_model* m;
  double retry_at, breakpoint;
  uint32_t ready;     /* instance_init succeeded */
  uint32_t restart;   /* VAMS_STATE_COMMIT_WAVEFORMS since the last commit */
  uint32_t where_new; /* the context has not heard of report_at and analysis_name yet */
  uint32_t reject;    /* the last update_state asked to reject the step */
  uint32_t connected;
  uint32_t noise_due; /* inst_noise is not that of the last point yet */
  const void* card;
  vams_ctx* ctx;                /* null unless the model needs the run-time library */
  struct vams_dev_texts* texts; /* in the instance, or null until there is something to say */
  struct vams_dev_owned* owned; /* VAMS_DEV_SHARE: what the instance has outside itself */
  vams_step step;
  vams_env env;
  /* every evaluation */
  double temperature, mfactor;
  double t_accepted, t_eval, bound_step;
  /* what the kernels read: in the instance or in the shared block; row: null where no kernel reads it */
  const double *row, *cache;
  uint32_t has_accepted;
  uint32_t last_status; /* of the last eval */
  uint32_t failed;      /* vams_dev_texts.failure says why the last eval could not be completed */
  uint32_t latch;       /* VAMS_STATUS_* since the last status(clear) */
} vams_dev_instance;
typedef struct vams_dev_texts {
  char failure[320];                      /* VAMS_TEXT_FAILURE of the last eval (ABI 8) */
  char report_at[160], analysis_name[96]; /* set_where (ABI 8) */
} vams_dev_texts;

/* VAMS_DEV_SHARE: the memory outside an instance, by the instance's address. OSDI has no call that ends an instance:
 * the simulator frees its memory, and a later instance may lie there. What the old one had is freed then (its place
 * overlaps), or when the library is unloaded; so what is held never exceeds what the simulator's memory had room
 * for. */
typedef struct vams_dev_owned {
  struct vams_dev_owned* next;
  char* at;
  uint32_t size;
  struct vams_dev_shared* shared;
  vams_ctx* ctx;
  void* parts; /* further memory (vams_dev_own_part), freed with the rest */
  double* row; /* vams_dev_keep_row's */
} vams_dev_owned;
/* Makes [at, at + size) an instance's place and returns its record. `known` is what the instance took for its record
 * so far: it is that only if it is still the record of this place (not where the simulator copied an instance's
 * bytes). Any other record that overlaps is an instance's that has gone. Null: no memory. */
vams_dev_owned* vams_dev_own(void* at, uint32_t size, vams_dev_owned* known);
void* vams_dev_own_part(vams_dev_owned* o, size_t bytes); /* zeroed; null: no memory */
void vams_dev_disown(vams_dev_owned* o);                  /* the instance has ended */
/* instance_init for VAMS_DEV_SHARE, with the overrides as a list. */
typedef struct vams_dev_override {
  uint32_t param;
  double value;
  const char* text; /* of a string parameter */
} vams_dev_override;
uint32_t vams_dev_bind(vams_dev_instance* d, const void* card, uint32_t connected, const vams_dev_override* over,
                       uint32_t num_over, double mfactor, double temperature, char* report, uint32_t size);
/* The values of the parameters as the instance uses them, wherever they are: into row[params] (and text[params], if
 * not null). */
/* ... and from now on in the instance (until it is bound again), for a kernel that reads them: 0, or -1: no memory. */
int vams_dev_keep_row(vams_dev_instance* d, const vams_dev_override* over, uint32_t num_over);
void vams_dev_row(const vams_dev_instance* d, const vams_dev_override* over, uint32_t num_over, double* row,
                  const char** text);

typedef struct vams_dev_card {
  const vams_model* m;
  uint32_t prepared;
  uint32_t edition; /* no two calls of card_prepare in a process give the same number; 0: they are used up */
  double host[VAMS_HOST_FIELDS];
} vams_dev_card;

static inline vams_dev_counts vams_dev_counts_of(const vams_model* m) {
  vams_dev_counts c;
  c.params = m->num_params;
  c.cache = m->num_cache;
  c.state = m->num_state;
  c.limits = m->num_limits;
  c.nodes = m->num_nodes;
  c.entries = m->num_jac_entries;
  c.noise = m->num_noise;
  c.ac = m->num_ac;
  c.flows = m->num_flows;
  c.collapsible = m->num_collapsible;
  c.op_sites = m->num_op_sites;
  c.terminals = m->num_terminals;
  c.ac_dyn = m->num_ac_dyn;
  c.ac_dyn_sites = m->num_ac_dyn_sites;
  c.simparams = (m->flags & VAMS_FLAG_NEEDS_ENV) ? m->num_simparams : 0;
  c.share = c.card_cache = 0;
  return c;
}

/* What every function asks at every call is in the descriptor (vams_model.dev_layout); this is how the
 * compiler, or a descriptor older than ABI 16, comes by it. */
static inline vams_dev_layout vams_dev_layout_of(const vams_dev_counts* c) {
  vams_dev_layout l;
  uint32_t at = (uint32_t)((sizeof(vams_dev_card) + 15u) & ~(size_t)15u);
#define VAMS_DEV_ARRAY(field, bytes) (l.field = at, at = (at + (uint32_t)(bytes) + 7u) & ~7u)
  VAMS_DEV_ARRAY(card_values, 8u * c->params);
  VAMS_DEV_ARRAY(card_text, sizeof(char*) * c->params);
  VAMS_DEV_ARRAY(card_given, c->params);
  VAMS_DEV_ARRAY(card_out, 8u * c->params);
  VAMS_DEV_ARRAY(card_out_text, sizeof(char*) * c->params);
  l.card_size = (at + 15u) & ~15u;
  l.share = c->share;
  /* arrays a shared instance has elsewhere, or for the time of its set-up */
  const uint32_t own = (c->share & VAMS_DEV_SHARE) ? 0u : 1u;
  at = 0;
  if (!own) {
    VAMS_DEV_ARRAY(inst_cache, 8u * (c->card_cache ? c->cache - c->card_cache + 1u : c->cache));
    VAMS_DEV_ARRAY(inst_row, (c->share & VAMS_DEV_SHARE_ROW) ? 8u * c->params : 0u);
    VAMS_DEV_ARRAY(inst_text, (c->share & VAMS_DEV_SHARE_ROW) ? sizeof(char*) * c->params : 0u);
    VAMS_DEV_ARRAY(inst_given, c->params);
    VAMS_DEV_ARRAY(inst_ports, c->terminals);
  }
  l.shared_size = at;
  l.shared_card = own ? 0u : c->card_cache;
  at = (uint32_t)((sizeof(vams_dev_instance) + 15u) & ~(size_t)15u);
  /* what an evaluation touches */
  VAMS_DEV_ARRAY(inst_prev, 8u * c->state);
  VAMS_DEV_ARRAY(inst_next, 8u * c->state);
  VAMS_DEV_ARRAY(inst_lim_prev, 8u * c->limits);
  VAMS_DEV_ARRAY(inst_lim_next, 8u * c->limits);
  VAMS_DEV_ARRAY(inst_simparam, 8u * c->simparams);
  if (own) {
    VAMS_DEV_ARRAY(inst_cache, 8u * c->cache);
    VAMS_DEV_ARRAY(inst_row, 8u * c->params);
    VAMS_DEV_ARRAY(inst_given, c->params);
    VAMS_DEV_ARRAY(inst_ports, c->terminals);
  }
  VAMS_DEV_ARRAY(inst_flow_mode, own * c->flows);
  VAMS_DEV_ARRAY(inst_noise, (c->share & VAMS_DEV_OBSERVED) ? 0u : 24u * c->noise);
  VAMS_DEV_ARRAY(inst_noise_at, (c->share & VAMS_DEV_NOISE_LATER) ? 8u * c->nodes : 0u);
  VAMS_DEV_ARRAY(inst_ac, 24u * c->ac);
  VAMS_DEV_ARRAY(inst_op_acc, sizeof(vams_op_state) * c->op_sites);
  VAMS_DEV_ARRAY(inst_op_next, sizeof(vams_op_state) * c->op_sites);
  VAMS_DEV_ARRAY(inst_lim_rhs, own * 8u * c->nodes);
  VAMS_DEV_ARRAY(inst_lim_rhs_q, own * 8u * c->nodes);
  VAMS_DEV_ARRAY(inst_ac_dyn, 8u * c->ac_dyn);
  VAMS_DEV_ARRAY(inst_ac_dyn_site, 16u * c->ac_dyn_sites);
  /* what set-up, a commit or a message touches */
  VAMS_DEV_ARRAY(inst_res, own * 8u * c->nodes);
  VAMS_DEV_ARRAY(inst_chg, own * 8u * c->nodes);
  VAMS_DEV_ARRAY(inst_jr, own * 8u * c->entries);
  VAMS_DEV_ARRAY(inst_jq, own * 8u * c->entries);
  VAMS_DEV_ARRAY(inst_collapsed, c->collapsible);
  if (own) VAMS_DEV_ARRAY(inst_text, sizeof(char*) * c->params);
  VAMS_DEV_ARRAY(inst_over, own * 8u * (c->params + 2u));
  VAMS_DEV_ARRAY(inst_over_text, own * sizeof(char*) * c->params);
  VAMS_DEV_ARRAY(inst_over_given, own * (c->params + 2u));
  VAMS_DEV_ARRAY(inst_texts, own * sizeof(vams_dev_texts));
#undef VAMS_DEV_ARRAY
  l.inst_size = (at + 15u) & ~15u;
  return l;
}

/* The contract's functions, one table for every model (vams_model.contract points here). */
extern const vams_contract vams_dev_contract;

/* The kernels' entry for $limit (src/backend/kernel/): the value `access` limited at site
 * `site` as env says (lim_flags, lim_prev, lim_fns), recorded in env->lim_next. `kind` is
 * vams_lim_kind; args are the arguments after the access. */
double vams_dev_limit(vams_env* env, uint32_t site, uint32_t kind, double access, const double* args, uint32_t nargs);
/* ... where the kernel has an environment and knows the function, with the arguments that function takes. */
double vams_dev_limit_pnjlim(vams_env* env, uint32_t site, double access, double vt, double vcrit);
double vams_dev_limit_fetlim(vams_env* env, uint32_t site, double access, double vto);
double vams_dev_limit_limvds(vams_env* env, uint32_t site, double access);
double vams_dev_limit_limitlog(vams_env* env, uint32_t site, double access, double tol);
/* ... in eval_nodes_noise: the value the evaluation had. */
double vams_dev_limited(vams_env* env, uint32_t site, uint32_t kind, double access, const double* args, uint32_t nargs);

/* What the kernels call for the language's own arithmetic. */
double vams_dev_pow_int32(double x, double y);
int vams_dev_strcmp(const char* a, uint64_t la, const char* b, uint64_t lb);

/* The end of eval_point of a circuit made of loops (src/backend/reroll_point.cpp): `failed[k]` is not 0 where check k,
 * of fn[k] (VAMS_DOMAIN_*), failed; vams_sys_domain_error is told if env asks for that. */
void vams_dev_failed_checks(vams_env* env, uint32_t n, const uint8_t* fn, const double* failed);

/* System tasks and functions with an effect, from a constant template of their cells. */
void vams_dev_task(vams_sys_task_fn* fn, vams_ctx* ctx, uint32_t what, const vams_arg* tmpl, uint32_t n,
                   const double* num, const vams_str* str);
double vams_dev_call(vams_sys_fn* fn, vams_ctx* ctx, const vams_arg* tmpl, uint32_t n, const double* num,
                     const vams_str* str);
vams_str vams_dev_call_str(vams_sys_str_fn* fn, vams_ctx* ctx, const vams_arg* tmpl, uint32_t n, const double* num,
                           const vams_str* str);
/* A task through a wrapper of the library (vams_sys_initial_task), from a template. */
typedef void vams_task_wrapper(vams_ctx* ctx, vams_sys_task_fn* fn, uint32_t what, const vams_arg* args,
                               uint32_t nargs);
void vams_dev_task_wrapped(vams_task_wrapper* wrap, vams_sys_task_fn* fn, vams_ctx* ctx, uint32_t what,
                           const vams_arg* tmpl, uint32_t n, const double* num, const vams_str* str);
/* $table_model (vams_op_table_model, given as `fn`): the cells as above, the call site's
 * operator state, the partials along each argument. */
typedef double vams_table_fn(vams_ctx* ctx, const vams_step* step, const vams_op_state* acc, vams_op_state* next,
                             const vams_arg* args, uint32_t nargs, double* partials);
double vams_dev_table(vams_table_fn* fn, vams_ctx* ctx, const vams_step* step, const vams_op_state* acc,
                      vams_op_state* next, const vams_arg* tmpl, uint32_t n, const double* num, const vams_str* str,
                      double* partials);

/* What follows a kernel's call, given its status and the evaluation's time (run in vams_device.c, and an OSDI
 * library's own eval): the outcome of the context's tasks, why it failed, the latches. */
uint32_t vams_dev_evaluated(vams_dev_instance* d, uint32_t status, double t);
/* For vams_contract.eval, besides VAMS_EVAL_*: a resistive evaluation leaves the reactive limiting right-hand side
 * alone. */
#define VAMS_DEV_KEEP_LIM_Q 0x80000000u
/* Which unknowns the rows of a model's matrix can depend on under one card (kernel/card_pattern.h): a program
 * over sets of unknowns, a bit each. Operation k makes set k of earlier ones. The answer: whether the last set is
 * empty, that is, whether every entry behind the first group is 0 for the card in `cache`. No memory: 0. */
enum vams_dev_set_what {
  VAMS_SET_IS = 0 /* sets[a] */,
  VAMS_SET_OR,
  VAMS_SET_AND,
  VAMS_SET_UNLESS_ZERO /* a, where the number in cell b is not 0 */,
  VAMS_SET_IF /* a, where bit b of the cache is set */,
  VAMS_SET_UNLESS
};
typedef struct vams_dev_set_op {
  uint32_t what, a, b;
} vams_dev_set_op;
/* These cells of a cache := 0; whether they hold the same bits in two caches. */
void vams_dev_clear_cells(double* cache, const uint32_t* cells, uint32_t n);
uint32_t vams_dev_same_cells(const double* a, const double* b, const uint32_t* cells, uint32_t n);
uint32_t vams_dev_narrow(const double* cache, const vams_dev_set_op* ops, uint32_t num_ops, const uint64_t* sets);
/* The first use of the context in an evaluation (vams_env.ctx_used): vams_ctx_begin. */
void vams_dev_ctx_use(vams_env* env);

/* The environment a kernel that needs one uses when it is called with env == NULL. */
vams_env* vams_dev_scratch_env(uint32_t num_op_sites);

/* The OSDI signature of a limiting function (ngspice's osdi_pnjlim etc.):
 * init: return the seed; *check set when the value was changed. */
typedef double vams_dev_pnjlim_fn(bool init, bool* check, double vnew, double vold, double vt, double vcrit);
typedef double vams_dev_fetlim_fn(bool init, bool* check, double vnew, double vold, double vto);
typedef double vams_dev_limvds_fn(bool init, bool* check, double vnew, double vold);
typedef double vams_dev_limitlog_fn(bool init, bool* check, double vnew, double vold, double lim_tol);
vams_dev_pnjlim_fn vams_dev_pnjlim;
vams_dev_fetlim_fn vams_dev_fetlim;
vams_dev_limvds_fn vams_dev_limvds;
vams_dev_limitlog_fn vams_dev_limitlog;

#ifdef __cplusplus
}
#endif
#endif
