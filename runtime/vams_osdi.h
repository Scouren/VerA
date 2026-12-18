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
 * A value is taken from the instance if given there, else from the model card if given
 * there, else it is the declared default.
 */
#ifndef VAMS_OSDI_H
#define VAMS_OSDI_H
#include "osdi_0_4.h"
#include "vams_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Offsets, in bytes, inside the two blobs the simulator allocates (zero-filled,
 * aligned to 16). Every member is a uint32_t: the emitter copies the struct as an
 * array of them. */
typedef struct vams_osdi_layout {
  /* model blob */
  uint32_t model_slots; /* [n] 8-byte slots the simulator reads and writes through access() */
  uint32_t model_card;  /* double[n]: the values after defaults and given slots */
  uint32_t model_given; /* uint8_t[n] */
  uint32_t model_size;
  /* instance blob */
  uint32_t inst_slots;        /* [n + 1] 8-byte slots: the parameters, then $mfactor */
  uint32_t inst_row;          /* double[n]: this instance's parameter values, as the kernels read them (P) */
  uint32_t inst_mfactor;      /* double */
  uint32_t inst_temperature;  /* double, kelvin */
  uint32_t inst_cache;        /* double[num_cache]: filled by the generated setup */
  uint32_t inst_x;            /* double[num_nodes]: the point of the last eval */
  uint32_t inst_res;          /* double[num_nodes]: resistive residual (OsdiNode.resist_residual_off) */
  uint32_t inst_q;            /* double[num_nodes]: reactive residual, a charge */
  uint32_t inst_lim_res;      /* double[num_nodes]: limiting right-hand sides (always zero: no $limit yet) */
  uint32_t inst_lim_q;        /* double[num_nodes] */
  uint32_t inst_jac;          /* double[num_jac]: dI/dV per Jacobian entry */
  uint32_t inst_jac_q;        /* double[num_jac]: dQ/dV */
  uint32_t inst_jac_ptr;      /* double*[num_jac]: written by the simulator (jacobian_ptr_resist_offset) */
  uint32_t inst_react_ptr;    /* double*[num_jac]: written by the simulator (OsdiJacobianEntry.react_ptr_off) */
  uint32_t inst_node_mapping; /* uint32_t[num_nodes]: written by the simulator (node_mapping_offset) */
  uint32_t inst_state_idx;    /* uint32_t[max(num_states, 1)]: written by the simulator (state_idx_off): where each state is in its state vectors */
  uint32_t inst_state_prev;   /* double[num_states]: the states as the kernel reads them (prev_state gathered) */
  uint32_t inst_state_next;   /* double[num_states]: the states the kernel leaves (scattered to next_state) */
  uint32_t inst_connected;    /* uint32_t: the num_terminals setup_instance was given */
  uint32_t inst_status;       /* uint32_t: VAMS_OSDI_READY once setup_instance succeeded */
  uint32_t inst_given;        /* uint8_t[n + 1] */
  uint32_t inst_collapsed;    /* bool[1]: unused, num_collapsible is 0 (collapsed_offset) */
  uint32_t inst_size;
} vams_osdi_layout;
#define VAMS_OSDI_LAYOUT_WORDS (sizeof(vams_osdi_layout) / sizeof(uint32_t))
#define VAMS_OSDI_READY 1u

static inline vams_osdi_layout vams_osdi_layout_of(uint32_t num_nodes, uint32_t num_params, uint32_t num_cache, uint32_t num_jac, uint32_t num_states) {
  vams_osdi_layout l;
  uint32_t at = 0;
  l.model_slots = at, at += 8 * num_params;
  l.model_card = at, at += 8 * num_params;
  l.model_given = at, at += num_params;
  l.model_size = (at + 15u) & ~15u;
  if (l.model_size == 0) l.model_size = 16;
  at = 0;
  l.inst_slots = at, at += 8 * (num_params + 1);
  l.inst_row = at, at += 8 * num_params;
  l.inst_mfactor = at, at += 8;
  l.inst_temperature = at, at += 8;
  l.inst_cache = at, at += 8 * num_cache;
  l.inst_x = at, at += 8 * num_nodes;
  l.inst_res = at, at += 8 * num_nodes;
  l.inst_q = at, at += 8 * num_nodes;
  l.inst_lim_res = at, at += 8 * num_nodes;
  l.inst_lim_q = at, at += 8 * num_nodes;
  l.inst_jac = at, at += 8 * num_jac;
  l.inst_jac_q = at, at += 8 * num_jac;
  l.inst_jac_ptr = at, at += (uint32_t)sizeof(double*) * num_jac;
  l.inst_react_ptr = at, at += (uint32_t)sizeof(double*) * num_jac;
  l.inst_node_mapping = at, at += 4 * num_nodes;
  l.inst_state_prev = at, at += 8 * num_states;
  l.inst_state_next = at, at += 8 * num_states;
  l.inst_state_idx = at, at += 4 * (num_states ? num_states : 1);
  l.inst_connected = at, at += 4;
  l.inst_status = at, at += 4;
  l.inst_given = at, at += num_params + 1;
  l.inst_collapsed = at, at += 1;
  l.inst_size = (at + 15u) & ~15u;
  return l;
}

/* One per module, generated. */
typedef struct vams_osdi_module {
  const vams_model* model; /* names, defaults, param_info, jac_entries, the kernels */
  vams_osdi_layout layout;
  uint32_t options; /* VAMS_OSDI_* */
} vams_osdi_module;
#define VAMS_OSDI_CALC_ALL 1u /* --osdi-calc=all: eval ignores the CALC_* flags and always computes everything */

/* The callbacks of OsdiDescriptor with the module in front (vams_osdi.c). */
void* vams_osdi_access(const vams_osdi_module* mod, void* inst, void* model, uint32_t id, uint32_t flags);
void vams_osdi_setup_model(const vams_osdi_module* mod, void* handle, void* model, OsdiSimParas* sim_params, OsdiInitInfo* res);
void vams_osdi_setup_instance(const vams_osdi_module* mod, void* handle, void* inst, void* model, double temperature, uint32_t num_terminals,
                              OsdiSimParas* sim_params, OsdiInitInfo* res);
uint32_t vams_osdi_eval(const vams_osdi_module* mod, void* handle, void* inst, void* model, OsdiSimInfo* info);
void vams_osdi_load_noise(const vams_osdi_module* mod, void* inst, void* model, double freq, double* noise_dens);
void vams_osdi_load_residual_resist(const vams_osdi_module* mod, void* inst, void* model, double* dst);
void vams_osdi_load_residual_react(const vams_osdi_module* mod, void* inst, void* model, double* dst);
void vams_osdi_load_limit_rhs_resist(const vams_osdi_module* mod, void* inst, void* model, double* dst);
void vams_osdi_load_limit_rhs_react(const vams_osdi_module* mod, void* inst, void* model, double* dst);
void vams_osdi_load_spice_rhs_dc(const vams_osdi_module* mod, void* inst, void* model, double* dst, double* prev_solve);
void vams_osdi_load_spice_rhs_tran(const vams_osdi_module* mod, void* inst, void* model, double* dst, double* prev_solve, double alpha);
void vams_osdi_load_jacobian_resist(const vams_osdi_module* mod, void* inst, void* model);
void vams_osdi_load_jacobian_react(const vams_osdi_module* mod, void* inst, void* model, double alpha);
void vams_osdi_load_jacobian_tran(const vams_osdi_module* mod, void* inst, void* model, double alpha);
uint32_t vams_osdi_given_flag_model(const vams_osdi_module* mod, void* model, uint32_t id);
uint32_t vams_osdi_given_flag_instance(const vams_osdi_module* mod, void* inst, uint32_t id);
void vams_osdi_write_jacobian_array_resist(const vams_osdi_module* mod, void* inst, void* model, double* dst);
void vams_osdi_write_jacobian_array_react(const vams_osdi_module* mod, void* inst, void* model, double* dst);

#ifdef __cplusplus
}
#endif
#endif
