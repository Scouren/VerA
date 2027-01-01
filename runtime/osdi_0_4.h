/* OSDI: the simulator-independent device interface through which ngspice, VACASK and other
 * SPICE simulators load compiled Verilog-A models. `vera --emit=osdi` produces a shared
 * library with this interface (src/backend/osdi.cpp, runtime/vams_osdi.c).
 *
 * Versions. 0.3 is the original interface (OpenVAF). 0.4 and 0.5 (OpenVAF-reloaded) append
 * members to the descriptor and export its size, so that a host steps through the table
 * by OSDI_DESCRIPTOR_SIZE and reads the prefix it knows. ngspice 44 to 47 load 0.3 and
 * every version from 0.4 on, and use the 0.3 members only; VACASK 0.2 needs 0.4.
 * VerA writes 0.4 (`--osdi-version=0.3|0.4|0.5`).
 *
 * WHERE THIS FILE COMES FROM. Written for VerA and compared, constant by constant and
 * member by member, with the official headers: osdi_0_4.h of OpenVAF-reloaded's tag
 * osdi_0.4_final, osdi_0_5.h of its commit c73ac1e, and ngspice 47's src/osdi/osdi.h (0.3).
 *
 * Sizes and offsets (LP64) are pinned by static assertions in
 * unittests/test_backend.cpp and checked again at run time by tests/host/osdi_host.c.
 */
#ifndef VAMS_OSDI_0_4_H
#define VAMS_OSDI_0_4_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OSDI_VERSION_MAJOR_CURR 0
#define OSDI_VERSION_MINOR_CURR 4

/* "no offset" in the *_off members, "ground" as the second node of a pair */
#define OSDI_NO_OFFSET UINT32_MAX

/* OsdiParamOpvar.flags: type in the low bits, kind in the top bits */
#define PARA_TY_MASK 3u
#define PARA_TY_REAL 0u
#define PARA_TY_INT 1u
#define PARA_TY_STR 2u
#define PARA_KIND_MASK (3u << 30)
#define PARA_KIND_MODEL (0u << 30)
#define PARA_KIND_INST (1u << 30)
#define PARA_KIND_OPVAR (2u << 30)

/* flags of access() */
#define ACCESS_FLAG_READ 0u
#define ACCESS_FLAG_SET 1u
#define ACCESS_FLAG_INSTANCE 4u

/* OsdiJacobianEntry.flags */
#define JACOBIAN_ENTRY_RESIST_CONST 1u /* the value does not change after setup_instance */
#define JACOBIAN_ENTRY_REACT_CONST 2u
#define JACOBIAN_ENTRY_RESIST 4u
#define JACOBIAN_ENTRY_REACT 8u
#define JACOBIAN_ENTRY_RESIST_WEAK_CONST 16u /* 0.5: constant between setups only (it depends on $simparam) */
#define JACOBIAN_ENTRY_REACT_WEAK_CONST 32u

/* OsdiSimInfo.flags: what eval() must compute ... */
#define CALC_RESIST_RESIDUAL 1u
#define CALC_REACT_RESIDUAL 2u
#define CALC_RESIST_JACOBIAN 4u
#define CALC_REACT_JACOBIAN 8u
#define CALC_NOISE 16u
#define CALC_OP 32u
#define CALC_RESIST_LIM_RHS 64u
#define CALC_REACT_LIM_RHS 128u
/* ... limiting ... */
#define ENABLE_LIM 256u
#define INIT_LIM 512u
/* ... and the analysis it is called from */
#define ANALYSIS_NOISE 1024u
#define ANALYSIS_DC 2048u
#define ANALYSIS_AC 4096u
#define ANALYSIS_TRAN 8192u
#define ANALYSIS_IC 16384u
#define ANALYSIS_STATIC 32768u
#define ANALYSIS_NODESET 65536u
#define INITIAL_STEP 131072u /* 0.5 */
#define FINAL_STEP 262144u   /* 0.5 */

/* return value of eval(), and OsdiInitInfo.flags */
#define EVAL_RET_FLAG_LIM 1u
#define EVAL_RET_FLAG_FATAL 2u
#define EVAL_RET_FLAG_FINISH 4u
#define EVAL_RET_FLAG_STOP 8u

/* level argument of osdi_log */
#define LOG_LVL_MASK 7u /* 8 in the 0.3 header (and so in ngspice, which prints every level as "debug") */
#define LOG_LVL_DEBUG 0u
#define LOG_LVL_DISPLAY 1u
#define LOG_LVL_INFO 2u
#define LOG_LVL_WARN 3u
#define LOG_LVL_ERR 4u
#define LOG_LVL_FATAL 5u
#define LOG_FMT_ERR 16u

/* OsdiInitError.code */
#define INIT_ERR_OUT_OF_BOUNDS 1u

/* OsdiAttribute.value_type */
#define ATTR_TYPE_STR 0u
#define ATTR_TYPE_INT 1u
#define ATTR_TYPE_REAL 2u
/* OsdiNatureRef.ref_type (0.4) */
#define NATREF_NONE 0u
#define NATREF_NATURE 1u
#define NATREF_DISCIPLINE_FLOW 2u
#define NATREF_DISCIPLINE_POTENTIAL 3u
/* OsdiDiscipline.domain */
#define DOMAIN_NOT_GIVEN 0u
#define DOMAIN_DISCRETE 1u
#define DOMAIN_CONTINUOUS 2u
/* noise_source_type[] */
#define NOISE_TYPE_WHITE 0u
#define NOISE_TYPE_FLICKER 1u
#define NOISE_TYPE_TABLE 2u
/* module_flags */
#define MODULEFLAG_ABSTIME 1u       /* the model reads $abstime */
#define MODULEFLAG_HIDDEN_STATE 2u  /* 0.5, as the following: variables that keep their value */
#define MODULEFLAG_INITIAL_STEP 4u
#define MODULEFLAG_FINAL_STEP 8u
#define MODULEFLAG_COMPACT 16u

typedef struct OsdiSimParas {
  char** names; /* NULL-terminated */
  double* vals;
  char** names_str; /* NULL-terminated */
  char** vals_str;
} OsdiSimParas; /* 32 bytes */

typedef struct OsdiSimInfo {
  OsdiSimParas paras;
  double abstime;
  double* prev_solve;
  double* prev_state;
  double* next_state;
  uint32_t flags;
} OsdiSimInfo; /* 72 bytes */

/* In the official header the second member is a one-member union holding parameter_id: the same layout. */
typedef struct OsdiInitError {
  uint32_t code;
  uint32_t parameter_id;
} OsdiInitError; /* 8 bytes */

typedef struct OsdiInitInfo {
  uint32_t flags;
  uint32_t num_errors;
  OsdiInitError* errors;
} OsdiInitInfo; /* 16 bytes */

typedef struct OsdiNodePair {
  uint32_t node_1;
  uint32_t node_2;
} OsdiNodePair; /* 8 bytes */

typedef struct OsdiJacobianEntry {
  OsdiNodePair nodes;     /* node_1: the row (equation), node_2: the column (unknown) */
  uint32_t react_ptr_off; /* offset in the instance of the reactive matrix pointer, or OSDI_NO_OFFSET */
  uint32_t flags;         /* JACOBIAN_ENTRY_* */
} OsdiJacobianEntry; /* 16 bytes */

typedef struct OsdiNode {
  char* name;
  char* units;
  char* residual_units;
  uint32_t resist_residual_off;
  uint32_t react_residual_off;
  uint32_t resist_limit_rhs_off;
  uint32_t react_limit_rhs_off;
  bool is_flow;
} OsdiNode; /* 48 bytes */

typedef struct OsdiParamOpvar {
  char** name; /* 1 + num_alias strings */
  uint32_t num_alias;
  char* description;
  char* units;
  uint32_t flags; /* PARA_TY_* | PARA_KIND_* */
  uint32_t len;   /* 0: a scalar */
} OsdiParamOpvar; /* 40 bytes */

typedef struct OsdiNoiseSource {
  char* name;
  OsdiNodePair nodes;
} OsdiNoiseSource; /* 16 bytes */

/* 0.4: which nature an unknown or a residual has: OSDI_NATURES[index], or one binding of OSDI_DISCIPLINES[index]. */
typedef struct OsdiNatureRef {
  uint32_t ref_type;
  uint32_t index;
} OsdiNatureRef; /* 8 bytes */

typedef struct OsdiDescriptor {            /* byte offset on LP64 */
  char* name;                              /*   0 */
  uint32_t num_nodes;                      /*   8 */
  uint32_t num_terminals;                  /*  12 */
  OsdiNode* nodes;                         /*  16 */
  uint32_t num_jacobian_entries;           /*  24 */
  OsdiJacobianEntry* jacobian_entries;     /*  32 */
  uint32_t num_collapsible;                /*  40 */
  OsdiNodePair* collapsible;               /*  48 */
  uint32_t collapsed_offset;               /*  56 */
  OsdiNoiseSource* noise_sources;          /*  64 */
  uint32_t num_noise_src;                  /*  72 */
  uint32_t num_params;                     /*  76 */
  uint32_t num_instance_params;            /*  80 */
  uint32_t num_opvars;                     /*  84 */
  OsdiParamOpvar* param_opvar;             /*  88 */
  uint32_t node_mapping_offset;            /*  96 */
  uint32_t jacobian_ptr_resist_offset;     /* 100 */
  uint32_t num_states;                     /* 104 */
  uint32_t state_idx_off;                  /* 108 */
  uint32_t bound_step_offset;              /* 112 */
  uint32_t instance_size;                  /* 116 */
  uint32_t model_size;                     /* 120 */
  void* (*access)(void* inst, void* model, uint32_t id, uint32_t flags);                                 /* 128 */
  void (*setup_model)(void* handle, void* model, OsdiSimParas* sim_params, OsdiInitInfo* res);           /* 136 */
  void (*setup_instance)(void* handle, void* inst, void* model, double temperature, uint32_t num_terminals,
                         OsdiSimParas* sim_params, OsdiInitInfo* res);                                   /* 144 */
  uint32_t (*eval)(void* handle, void* inst, void* model, OsdiSimInfo* info);                            /* 152 */
  void (*load_noise)(void* inst, void* model, double freq, double* noise_dens);                          /* 160 */
  void (*load_residual_resist)(void* inst, void* model, double* dst);                                    /* 168 */
  void (*load_residual_react)(void* inst, void* model, double* dst);                                     /* 176 */
  void (*load_limit_rhs_resist)(void* inst, void* model, double* dst);                                   /* 184 */
  void (*load_limit_rhs_react)(void* inst, void* model, double* dst);                                    /* 192 */
  void (*load_spice_rhs_dc)(void* inst, void* model, double* dst, double* prev_solve);                   /* 200 */
  void (*load_spice_rhs_tran)(void* inst, void* model, double* dst, double* prev_solve, double alpha);   /* 208 */
  void (*load_jacobian_resist)(void* inst, void* model);                                                 /* 216 */
  void (*load_jacobian_react)(void* inst, void* model, double alpha);                                    /* 224 */
  void (*load_jacobian_tran)(void* inst, void* model, double alpha);                                     /* 232 */
  /* ---- OSDI 0.4 additions: a reader that knows only 0.3 (ngspice-45, per VerA 0.23) stops here ---- */
  uint32_t (*given_flag_model)(void* model, uint32_t id);                                                /* 240 */
  uint32_t (*given_flag_instance)(void* inst, uint32_t id);                                              /* 248 */
  uint32_t num_resistive_jacobian_entries;                                                               /* 256 */
  uint32_t num_reactive_jacobian_entries;                                                                /* 260 */
  void (*write_jacobian_array_resist)(void* inst, void* model, double* dst);                             /* 264 */
  void (*write_jacobian_array_react)(void* inst, void* model, double* dst);                              /* 272 */
  uint32_t num_inputs;                                                                                   /* 280 */
  OsdiNodePair* inputs;                                                                                  /* 288: the potentials the model reads: a host may keep an evaluation while they stand still */
  void (*load_jacobian_with_offset_resist)(void* inst, void* model, size_t offset);                      /* 296: *(ptr + offset) += value, offset in doubles */
  void (*load_jacobian_with_offset_react)(void* inst, void* model, size_t offset);                       /* 304: with alpha = 1 */
  OsdiNatureRef* unknown_nature;                                                                         /* 312: [num_nodes] */
  OsdiNatureRef* residual_nature;                                                                        /* 320: [num_nodes] */
  uint32_t* noise_source_type;                                                                           /* 328: [num_noise_src] NOISE_TYPE_* */
  void (*load_noise_params)(void* inst, void* model, double* power, double* exponent);                   /* 336: density power / f^exponent */
  uint32_t module_flags;                                                                                 /* 344: MODULEFLAG_* */
} OsdiDescriptor;                                                                                        /* 352 */

/* ---- OSDI 0.5: the descriptor of 0.4, but unknown_nature and residual_nature are arrays of indices
 * into OSDI_NATURES (UINT32_MAX: none), and after module_flags come: ---- */
typedef struct OsdiJacobianValue {
  uint32_t resist_flags, react_flags;
  uint32_t resist_off, react_off;
} OsdiJacobianValue; /* 16 bytes */
typedef struct OsdiAbsDelay {
  uint32_t y_node, z_node, td_offset, maxdelay_offset;
} OsdiAbsDelay; /* 16 bytes */
typedef struct OsdiTransition {
  uint32_t tbegin_offset, tr_offset, tf_offset, time_tol_offset, input_pending_offset, input_accepted_offset, output_offset;
} OsdiTransition; /* 28 bytes */

typedef struct OsdiSimInfo_0_5 {
  OsdiSimInfo v04;
  double dt;
} OsdiSimInfo_0_5; /* 80 bytes */

typedef struct OsdiTail_0_5 {
  uint32_t module_flags;                                        /* 344 */
  uint32_t absdelay_count;                                      /* 348 */
  OsdiAbsDelay* absdelays;                                      /* 352 */
  OsdiJacobianValue* jacobian_values;                           /* 360: [num_jacobian_entries] where the instance or the model keeps each value */
  void (*accept)(void* inst, void* model, OsdiSimInfo* info);   /* 368: the point of the last eval is accepted */
  uint32_t transition_count;                                    /* 376 */
  OsdiTransition* transitions;                                  /* 384 */
  uint32_t discontinuity_offset;                                /* 392 */
} OsdiTail_0_5;
typedef struct OsdiDescriptor_0_5 {
  unsigned char v04[offsetof(OsdiDescriptor, module_flags)];
  OsdiTail_0_5 tail;
} OsdiDescriptor_0_5; /* 400 */

/* The natures and disciplines of the source, exported by 0.4 and 0.5 libraries as
 * OSDI_NATURES, OSDI_DISCIPLINES, OSDI_ATTRIBUTES, each with a uint32_t <name>_LEN.
 * Indices are UINT32_MAX where nothing is given. */
typedef struct OsdiNature_0_4 {
  char* name;
  uint32_t parent_type; /* NATREF_* */
  uint32_t parent, ddt, idt;
  uint32_t attr_start, num_attr;
} OsdiNature_0_4; /* 32 bytes */
typedef struct OsdiNature_0_5 {
  char* name;
  uint32_t parent, ddt, idt;
  uint32_t attr_start, num_attr;
} OsdiNature_0_5; /* 32 bytes */
typedef struct OsdiDiscipline {
  char* name;
  uint32_t flow, potential; /* natures */
  uint32_t domain;          /* DOMAIN_* */
  uint32_t attr_start, num_flow_attr, num_potential_attr, num_user_attr;
} OsdiDiscipline; /* 40 bytes */
typedef union OsdiAttributeValue {
  char* string;
  int32_t integer;
  double real;
} OsdiAttributeValue;
typedef struct OsdiAttribute {
  char* name;
  uint32_t value_type; /* ATTR_TYPE_* */
  OsdiAttributeValue value;
} OsdiAttribute; /* 24 bytes */

/* A limiting function the library asks the simulator for: the simulator fills func_ptr when
 * it loads the library. double f(bool init, bool* check, double vnew, double vold, <num_args doubles>);
 * ngspice has pnjlim (2: vt, vcrit), limvds (0), fetlim (1: vto), limitlog (1: tolerance). */
typedef struct OsdiLimFunction {
  char* name;
  uint32_t num_args;
  void* func_ptr;
} OsdiLimFunction; /* 24 bytes */

/* Offset of the 0.4 additions: the size of the OSDI 0.3 descriptor. */
#define OSDI_0_3_DESCRIPTOR_SIZE 240

/* What a library exports. Declared here for documentation; a simulator finds them with
 * dlsym, a library defines them.
 *
 *   const uint32_t OSDI_VERSION_MAJOR, OSDI_VERSION_MINOR;      0, 4
 *   const uint32_t OSDI_NUM_DESCRIPTORS;
 *   const uint32_t OSDI_DESCRIPTOR_SIZE;                         sizeof(OsdiDescriptor): the array stride
 *   const OsdiDescriptor OSDI_DESCRIPTORS[OSDI_NUM_DESCRIPTORS];
 *   void (*osdi_log)(void* handle, const char* msg, uint32_t lvl);   written by the simulator, initially NULL
 *
 *   OsdiLimFunction OSDI_LIM_TABLE[OSDI_LIM_TABLE_LEN];  const uint32_t OSDI_LIM_TABLE_LEN;      when a model limits
 *   the nature, discipline and attribute tables above (0.4 on)
 * A 0.3 library has no OSDI_DESCRIPTOR_SIZE: that is how ngspice tells the two families apart.
 */
typedef void (*osdi_log_ptr)(void* handle, const char* msg, uint32_t lvl);

#ifdef __cplusplus
}
#endif
#endif
