/* How a vamsc model is presented through OSDI 0.4 (osdi_0_4.h).
 *
 * An OSDI library built by `vamsc --emit=osdi` has three layers:
 *   1. the generated kernels of each module (setup, eval_nodes, eval_nodes_resist) and
 *      its vams_model descriptor (vams_model.h), exactly as in any other vamsc library;
 *   2. libvamsosdi.a (vams_osdi.c): the OSDI callbacks, written once in C. They keep the
 *      model and instance blobs, the parameter slots and given flags, check ranges, call
 *      the kernels and do the load_* loops;
 *   3. generated per module (src/backend/osdi.cpp): the OSDI tables (nodes, Jacobian
 *      entries, parameters), one `vams_osdi_module` and one small function per callback
 *      that passes that module to layer 2 (OSDI callbacks get no handle that says which
 *      descriptor they belong to); and once per library the exported OSDI symbols.
 *
 * This header is shared by layers 2 and 3: the blob layouts are computed by one
 * function, so the offsets in the descriptor and the ones the callbacks use cannot
 * disagree. EXTEND(osdi): to keep more per-instance data, add a field here.
 *
 * Parameter ids, as VerA numbers them (n = the module's parameter count):
 *   0 .. n-1      every parameter, as an instance parameter
 *   n             $mfactor (instance)
 *   n+1 .. 2n     every parameter again, as a model parameter
 *   2n+1 ...      the op-vars (read-only, in the instance)
 * A value is taken from the instance if given there, else from the model card if given
 * there, else it is the declared default.
 */
#ifndef VAMS_OSDI_H
#define VAMS_OSDI_H
#include "osdi_0_4.h"
#include "vams_model.h"
#include "vams_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Offsets, in bytes, inside the two blobs the simulator allocates (zero-filled,
 * aligned to 16). Every member is a uint32_t: the emitter copies the struct as an
 * array of them. The model blob holds a contract card (vams_device.h), the instance blob
 * a contract instance: OSDI is a client of the device contract. */
typedef struct vams_osdi_layout {
  /* model blob */
  /* [n + 1] 8-byte slots (the last: $mfactor given on the model card) the simulator reads and writes through
   * access() */
  uint32_t model_slots;
  uint32_t model_given; /* uint8_t[n + 1] */
  uint32_t model_card;  /* the contract's card (vams_model.card_size bytes) */
  uint32_t model_size;
  /* instance blob */
  uint32_t inst_slots;        /* vams_osdi_slots: the parameters the simulator gave the instance or asked it for */
  uint32_t inst_dev;          /* the contract's instance (vams_model.instance_size bytes) */
  uint32_t inst_x;            /* double[num_nodes]: the point of the last eval */
  uint32_t inst_res;          /* double[num_nodes]: resistive residual (OsdiNode.resist_residual_off) */
  uint32_t inst_q;            /* double[num_nodes]: reactive residual, a charge */
  uint32_t inst_lim_res;      /* double[num_nodes]: limiting right-hand sides ($limit) */
  uint32_t inst_lim_q;        /* double[num_nodes] */
  uint32_t inst_jac;          /* double[num_jac]: dI/dV per Jacobian entry */
  uint32_t inst_jac_q;        /* double[num_jac]: dQ/dV */
  uint32_t inst_jac_ptr;      /* double*[num_jac]: written by the simulator (jacobian_ptr_resist_offset) */
  uint32_t inst_react_ptr;    /* double*[num_jac]: written by the simulator (OsdiJacobianEntry.react_ptr_off) */
  uint32_t inst_node_mapping; /* uint32_t[num_nodes]: written by the simulator (node_mapping_offset) */
  /* uint32_t[max(num_states, 1)]: written by the simulator: where each $limit keeps its last value (the variables
   * that keep theirs are in inst_dev) */
  uint32_t inst_state_idx;
  uint32_t inst_collapsed; /* bool[max(num_collapsible, 1)]: written by setup_instance (collapsed_offset) */
  /* uint32_t: VAMS_OSDI_READY once setup_instance succeeded, VAMS_OSDI_EVALUATED after an eval */
  uint32_t inst_status;
  uint32_t inst_flags;  /* uint32_t: OsdiSimInfo.flags of the last eval, without CALC_OP */
  uint32_t inst_t_eval; /* double: abstime of the last eval */
  uint32_t inst_bound;  /* double: the largest next step the device allows (bound_step_offset), +inf */
  /* vams_osdi_paras: what of OsdiSimInfo.paras the instance has heard of (vams_osdi_publish) */
  uint32_t inst_published;
  /* double*: [num_observed] the variables as the observer left them, then the noise arguments; null until something
   * asks */
  uint32_t inst_observed;
  uint32_t inst_size;
} vams_osdi_layout;
#define VAMS_OSDI_LAYOUT_WORDS (sizeof(vams_osdi_layout) / sizeof(uint32_t))
#define VAMS_OSDI_READY 1u
#define VAMS_OSDI_EVALUATED 2u
/* the host marks its accepted points with CALC_OP (simparam vamsc_calc_op_accepts): commit only there */
#define VAMS_OSDI_OP_COMMITS 4u
#define VAMS_OSDI_ACCEPTS 8u   /* the host calls accept (0.5): commit only what it accepted */
#define VAMS_OSDI_ACCEPTED 16u /* ... and it accepted the last evaluation: committed when the next one begins */
#define VAMS_OSDI_OBSERVED 32u /* the op-vars and noise arguments are those of the last evaluation */
/* the card makes every matrix entry behind the first vams_osdi_module.dense 0: nothing stores or adds them */
#define VAMS_OSDI_NARROW 128u
/* the simulator has an op-var's address, or commits within eval: every evaluation is observed */
#define VAMS_OSDI_WATCHED 64u

/* Every parameter can be given per instance, and few are: slots for those that access() was asked for, the first
 * ones in the instance, further ones in memory it owns (vams_device.h). A slot's address stays. */
#define VAMS_OSDI_SLOTS 8u
typedef struct vams_osdi_slots {
  struct vams_osdi_slots* next;
  uint32_t id[VAMS_OSDI_SLOTS];   /* parameter id + 1 (num_params: $mfactor); 0: free, and so are all after it */
  uint8_t given[VAMS_OSDI_SLOTS]; /* set by the simulator; else the value the instance uses, to show */
  double value[VAMS_OSDI_SLOTS];  /* a double, an int32_t or a char*, by the parameter's type */
} vams_osdi_slots;

/* The simulator parameters an instance was told of last. A model that reads a few by constant names, all
 * of them known to the simulator, is told again when one of these, a text or the list itself changes; any
 * other model when anything but "iteration" does. */
#define VAMS_OSDI_PARAS_READ 8u
typedef struct vams_osdi_paras {
  uint64_t id;        /* 0: none yet */
  const void* names;  /* OsdiSimParas.names */
  uint16_t count;     /* its length */
  uint16_t iteration; /* where "iteration" is; 0xffff: nowhere */
  uint16_t num_read;  /* 0xffff: `id` is of all of them */
  uint16_t read[VAMS_OSDI_PARAS_READ];
  /* there was no text, and `id` is where the names lie: vams_osdi_publish compares the numbers themselves */
  uint16_t plain;
} vams_osdi_paras;

/* num_collapsible here is OSDI's: two pairs per contract collapsible branch. */
static inline vams_osdi_layout vams_osdi_layout_of(uint32_t num_nodes, uint32_t num_params, uint32_t num_jac,
                                                   uint32_t num_states, uint32_t num_collapsible, uint32_t card_size,
                                                   uint32_t instance_size, uint32_t num_react, uint32_t share) {
  vams_osdi_layout l;
  uint32_t at = 0;
#define VAMS_OSDI_AT(field, bytes, align) \
  (at = (at + (align) - 1u) & ~((align) - 1u), l.field = at, at += (uint32_t)(bytes))
  VAMS_OSDI_AT(model_slots, 8u * (num_params + 1u), 8u);
  VAMS_OSDI_AT(model_given, num_params + 1u, 1u);
  VAMS_OSDI_AT(model_card, card_size, 16u);
  l.model_size = (at + 15u) & ~15u;
  if (l.model_size == 0) l.model_size = 16;
  at = 0;
  /* what every iterate touches; the contract's instance begins with that too (vams_dev_layout_of) */
  VAMS_OSDI_AT(inst_status, 4u, 4u);
  VAMS_OSDI_AT(inst_flags, 4u, 4u);
  VAMS_OSDI_AT(inst_t_eval, 8u, 8u);
  VAMS_OSDI_AT(inst_bound, 8u, 8u);
  VAMS_OSDI_AT(inst_observed, sizeof(double*), 8u);
  const int told = !(share & VAMS_DEV_NO_CTX) || (share & VAMS_DEV_SIMPARAM);
  if (told) VAMS_OSDI_AT(inst_published, sizeof(vams_osdi_paras), 8u);
  VAMS_OSDI_AT(inst_dev, instance_size, 8u);
  VAMS_OSDI_AT(inst_node_mapping, 4u * num_nodes, 4u);
  VAMS_OSDI_AT(inst_state_idx, 4u * (num_states ? num_states : 1u), 4u);
  VAMS_OSDI_AT(inst_x, 8u * num_nodes, 8u);
  VAMS_OSDI_AT(inst_res, 8u * num_nodes, 8u);
  VAMS_OSDI_AT(inst_lim_res, num_states ? 8u * num_nodes : 0u, 8u); /* only a model with $limit has them */
  VAMS_OSDI_AT(inst_jac, 8u * num_jac, 8u);
  VAMS_OSDI_AT(inst_jac_ptr, (uint32_t)sizeof(double*) * num_jac, 8u);
  /* ... and every reactive one */
  VAMS_OSDI_AT(inst_q, 8u * num_nodes, 8u);
  VAMS_OSDI_AT(inst_lim_q, num_states ? 8u * num_nodes : 0u, 8u);
  VAMS_OSDI_AT(inst_jac_q, 8u * num_react, 8u);
  /* (num_react: with VAMS_DEV_DENSE_REACT the entries with the part, else all) */
  VAMS_OSDI_AT(inst_react_ptr, (uint32_t)sizeof(double*) * num_react, 8u);
  /* and what few do */
  if (!told) VAMS_OSDI_AT(inst_published, 0u, 8u); /* nobody tells it anything */
  VAMS_OSDI_AT(inst_slots, sizeof(vams_osdi_slots), 8u);
  VAMS_OSDI_AT(inst_collapsed, num_collapsible ? num_collapsible : 1u, 1u);
#undef VAMS_OSDI_AT
  l.inst_size = (at + 15u) & ~15u;
  return l;
}

typedef OsdiLimFunction vams_osdi_lim_function;

/* One per module, generated. */
typedef struct vams_osdi_module {
  const vams_model* model; /* names, defaults, param_info, jac_entries, the kernels */
  vams_osdi_layout layout;
  uint32_t options; /* VAMS_OSDI_* */
  uint32_t num_observed;
  /* What no solver reads, for the point of the last evaluation: the variables (op-vars among them; all num_observed
   * cells, of which the model's num_state are the first) into `next`, the noise arguments into env->noise. Null:
   * every evaluation computes them, and num_observed is 0. */
  void (*observe)(const double* x, const double* P, const double* cache, double temperature, double abstime,
                  const double* prev, double* next, vams_env* env);
  /* The first `dense` entries are those a usual card has. Bit narrow_bit of cell narrow_cell of an instance's set-up
   * cache says that the others are 0. No such bit: narrow_cell is 0xffffffff. */
  uint32_t dense, narrow_cell, narrow_bit;
} vams_osdi_module;
/* vamsc's extension of OSDI 0.4, which has no call that ends an instance: access(inst,
 * model, VAMS_OSDI_RELEASE_ID, VAMS_OSDI_ACCESS_RELEASE) frees what the instance's set-up
 * and evaluations allocated (the run-time library's context, operator histories) and
 * returns NULL; the instance must be set up again before it is evaluated. A host that does
 * not call it leaves the context to the library's unload and the histories to leak. */
#define VAMS_OSDI_RELEASE_ID 0xFFFFFFFFu
#define VAMS_OSDI_ACCESS_RELEASE 0x80000000u
/* vamsc's extension of OSDI 0.4 for the noise generators (Device::noise; OSDI's load_noise
 * gives densities only): access(inst, model, VAMS_OSDI_NOISE_ID, VAMS_OSDI_ACCESS_NOISE)
 * returns a vams_osdi_noise (valid in the calling thread until its next such call): the
 * module's vams_model (its noise_gens, noise_sites) and the contract's noise_probe for the
 * instance (x: the point form's unknowns, the first num_nets + num_flows nodes). */
#define VAMS_OSDI_NOISE_ID 0xFFFFFFFEu
#define VAMS_OSDI_ACCESS_NOISE 0x40000000u
typedef struct vams_osdi_noise {
  const vams_model* model;
  void* dev; /* the contract instance inside the OSDI instance */
} vams_osdi_noise;
#define VAMS_OSDI_V05 2u      /* a 0.5 library: INITIAL_STEP and FINAL_STEP are read */
#define VAMS_OSDI_CALC_ALL 1u /* --osdi-calc=all: eval ignores the CALC_* flags and always computes everything */

/* What the evaluations of the instances set up so far touch, in bytes: beyond the second-level cache, eval asks for its
 * instance's lines first. */
extern uint64_t vams_osdi_hot;

/* The callbacks of OsdiDescriptor with the module in front (vams_osdi.c). */
void* vams_osdi_access(const vams_osdi_module* mod, void* inst, void* model, uint32_t id, uint32_t flags);
void vams_osdi_setup_model(const vams_osdi_module* mod, void* handle, void* model, OsdiSimParas* sim_params,
                           OsdiInitInfo* res);
void vams_osdi_setup_instance(const vams_osdi_module* mod, void* handle, void* inst, void* model, double temperature,
                              uint32_t num_terminals, OsdiSimParas* sim_params, OsdiInitInfo* res);
uint32_t vams_osdi_eval(const vams_osdi_module* mod, void* handle, void* inst, void* model, OsdiSimInfo* info);
void vams_osdi_load_noise(const vams_osdi_module* mod, void* inst, void* model, double freq, double* noise_dens);
void vams_osdi_load_residual_resist(const vams_osdi_module* mod, void* inst, void* model, double* dst);
void vams_osdi_load_residual_react(const vams_osdi_module* mod, void* inst, void* model, double* dst);
void vams_osdi_load_limit_rhs_resist(const vams_osdi_module* mod, void* inst, void* model, double* dst);
void vams_osdi_load_limit_rhs_react(const vams_osdi_module* mod, void* inst, void* model, double* dst);
void vams_osdi_load_spice_rhs_dc(const vams_osdi_module* mod, void* inst, void* model, double* dst, double* prev_solve);
void vams_osdi_load_spice_rhs_tran(const vams_osdi_module* mod, void* inst, void* model, double* dst,
                                   double* prev_solve, double alpha);
void vams_osdi_load_jacobian_resist(const vams_osdi_module* mod, void* inst, void* model);
void vams_osdi_load_jacobian_react(const vams_osdi_module* mod, void* inst, void* model, double alpha);
void vams_osdi_load_jacobian_tran(const vams_osdi_module* mod, void* inst, void* model, double alpha);
/* The parts of vams_osdi_eval that a module's own eval (src/backend/osdi.cpp, Direct::eval) calls when an evaluation
 * needs them: publish: the simulator's parameters to the instance if they changed (the same names at the same
 * addresses with the same numbers have not), returns the Newton iteration; commit: the last evaluation's text and
 * state, when something was printed or an operator has a history; finish: what follows a kernel that ended with
 * `status` or used the context. */
uint32_t vams_osdi_publish(const vams_osdi_module* mod, void* inst, const OsdiSimParas* paras);
void vams_osdi_commit(const vams_osdi_module* mod, void* handle, void* inst, uint32_t aloud);
uint32_t vams_osdi_finish(const vams_osdi_module* mod, void* handle, void* inst, double abstime, uint32_t status);
/* The op-vars and noise arguments of the last evaluation, if they are not there yet. */
void vams_osdi_observe(const vams_osdi_module* mod, void* inst);
void vams_osdi_load_jacobian_with_offset_resist(const vams_osdi_module* mod, void* inst, void* model, size_t offset);
void vams_osdi_load_jacobian_with_offset_react(const vams_osdi_module* mod, void* inst, void* model, size_t offset);
void vams_osdi_load_noise_params(const vams_osdi_module* mod, void* inst, void* model, double* power, double* exponent);
void vams_osdi_accept(const vams_osdi_module* mod, void* inst, void* model, OsdiSimInfo* info);
uint32_t vams_osdi_given_flag_model(const vams_osdi_module* mod, void* model, uint32_t id);
uint32_t vams_osdi_given_flag_instance(const vams_osdi_module* mod, void* inst, uint32_t id);
void vams_osdi_write_jacobian_array_resist(const vams_osdi_module* mod, void* inst, void* model, double* dst);
void vams_osdi_write_jacobian_array_react(const vams_osdi_module* mod, void* inst, void* model, double* dst);

#ifdef __cplusplus
}
#endif
#endif
