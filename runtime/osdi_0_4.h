/* OSDI 0.4: the simulator-independent device interface that ngspice (and other SPICE
 * simulators) load compiled Verilog-A models through. `vamsc --emit=osdi` produces a
 * shared library with this interface (src/backend/osdi.cpp, runtime/vams_osdi.c).
 *
 * WHERE THIS FILE COMES FROM. There is no official OSDI header on the machine this was
 * written on. The structs and constants below were transcribed from the research report
 * on the reference compiler VerA (its lib/std/osdi/abi.zig, which states that it follows
 * OpenVAF-Reloaded's openvaf/osdi/header/osdi_0_4.h and ngspice-45's src/osdi/).
 * Everything that report could confirm in VerA's sources is plain; everything it could
 * not is marked UNCONFIRMED with the report's item number (U1..U6). Before relying on
 * an UNCONFIRMED value, compare it with the real osdi_0_4.h. docs/notes/abi-osdi.md
 * lists which of them vamsc's generated libraries depend on.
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
#define PARA_TY_MASK 3u /* UNCONFIRMED (U1); VerA's bench host masks with 3 */
#define PARA_TY_REAL 0u
#define PARA_TY_INT 1u
#define PARA_TY_STR 2u
#define PARA_KIND_MASK (3u << 30)  /* UNCONFIRMED (U1) */
#define PARA_KIND_MODEL (0u << 30) /* UNCONFIRMED (U1) */
#define PARA_KIND_INST (1u << 30)
#define PARA_KIND_OPVAR (2u << 30) /* UNCONFIRMED (U1) */

/* flags of access() */
#define ACCESS_FLAG_READ 0u /* UNCONFIRMED (U1) */
#define ACCESS_FLAG_SET 1u
#define ACCESS_FLAG_INSTANCE 4u

/* OsdiJacobianEntry.flags */
#define JACOBIAN_ENTRY_RESIST_CONST 1u /* UNCONFIRMED (U1); vamsc does not set it */
#define JACOBIAN_ENTRY_REACT_CONST 2u  /* UNCONFIRMED (U1); vamsc does not set it */
#define JACOBIAN_ENTRY_RESIST 4u
#define JACOBIAN_ENTRY_REACT 8u

/* OsdiSimInfo.flags: what eval() must compute ... */
#define CALC_RESIST_RESIDUAL 1u /* value confirmed, name UNCONFIRMED (U2) */
#define CALC_REACT_RESIDUAL 2u
#define CALC_RESIST_JACOBIAN 4u /* value confirmed, name UNCONFIRMED (U2) */
#define CALC_REACT_JACOBIAN 8u  /* value confirmed, name UNCONFIRMED (U2) */
#define CALC_NOISE 16u          /* UNCONFIRMED (U1) */
#define CALC_OP 32u             /* UNCONFIRMED (U1) */
#define CALC_RESIST_LIM_RHS 64u /* value confirmed, name UNCONFIRMED (U2) */
#define CALC_REACT_LIM_RHS 128u /* value confirmed, name UNCONFIRMED (U2) */
/* ... limiting ... */
#define ENABLE_LIM 256u
#define INIT_LIM 512u
/* ... and the analysis it is called from */
#define ANALYSIS_NOISE 1024u
#define ANALYSIS_DC 2048u /* value confirmed, name UNCONFIRMED (U2) */
#define ANALYSIS_AC 4096u
#define ANALYSIS_TRAN 8192u
#define ANALYSIS_IC 16384u      /* UNCONFIRMED (U1) */
#define ANALYSIS_STATIC 32768u  /* value confirmed, name UNCONFIRMED (U2) */
#define ANALYSIS_NODESET 65536u /* UNCONFIRMED (U1) */

/* return value of eval(), and OsdiInitInfo.flags */
#define EVAL_RET_FLAG_LIM 1u
#define EVAL_RET_FLAG_FATAL 2u
#define EVAL_RET_FLAG_FINISH 4u /* UNCONFIRMED (U1) */
#define EVAL_RET_FLAG_STOP 8u   /* UNCONFIRMED (U1) */

/* level argument of osdi_log */
#define LOG_LVL_MASK 8u    /* UNCONFIRMED (U1), as the report gives it */
#define LOG_LVL_DEBUG 0u   /* UNCONFIRMED (U1) */
#define LOG_LVL_DISPLAY 1u /* UNCONFIRMED (U1) */
#define LOG_LVL_INFO 2u    /* UNCONFIRMED (U1) */
#define LOG_LVL_WARN 3u
#define LOG_LVL_ERR 4u
#define LOG_LVL_FATAL 5u
#define LOG_FMT_ERR 16u /* UNCONFIRMED (U1) */

/* OsdiInitError.code */
#define INIT_ERR_OUT_OF_BOUNDS 1u /* UNCONFIRMED (U1) */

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

/* In the C header the second member is a one-member union holding parameter_id
 * (UNCONFIRMED, U1); the layout is the same. */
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

/* The meaning of the two members is UNCONFIRMED (U6); vamsc leaves the tables null. */
typedef struct OsdiNatureRef {
  uint32_t ref_type;
  uint32_t index;
} OsdiNatureRef; /* 8 bytes */

/* UNCONFIRMED (U6); vamsc declares no absolute delays. */
typedef struct OsdiAbsDelayInfo {
  uint32_t input_node_1, input_node_2, output_node, delay_offset, max_delay_offset;
} OsdiAbsDelayInfo; /* 20 bytes */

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
  /* ---- OSDI 0.4 additions: a reader that knows only 0.3 (ngspice-45, per VerA) stops here ---- */
  uint32_t (*given_flag_model)(void* model, uint32_t id);                                                /* 240 */
  uint32_t (*given_flag_instance)(void* inst, uint32_t id);                                              /* 248 */
  uint32_t num_resistive_jacobian_entries;                                                               /* 256 */
  uint32_t num_reactive_jacobian_entries;                                                                /* 260 */
  void (*write_jacobian_array_resist)(void* inst, void* model, double* dst);                             /* 264 */
  void (*write_jacobian_array_react)(void* inst, void* model, double* dst);                              /* 272 */
  /* The members below are UNCONFIRMED in meaning (U6); VerA and vamsc fill them with 0 / NULL. */
  uint32_t num_inputs;                                                                                   /* 280 */
  OsdiNodePair* inputs;                                                                                  /* 288 */
  void (*load_jacobian_with_offset_resist)(void* inst, void* model, size_t offset);                      /* 296 */
  void (*load_jacobian_with_offset_react)(void* inst, void* model, size_t offset);                       /* 304 */
  OsdiNatureRef* unknown_nature;                                                                         /* 312 */
  OsdiNatureRef* residual_nature;                                                                        /* 320 */
  uint32_t* noise_source_type;                                                                           /* 328 */
  void (*load_noise_params)(void* inst, void* model, double* a, double* b);                              /* 336 */
  uint32_t absdelay_count;                                                                               /* 344 */
  OsdiAbsDelayInfo* absdelay_info;                                                                       /* 352 */
} OsdiDescriptor;                                                                                        /* 360 */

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
 * The OSDI header also has a table through which a library asks the simulator for limit
 * functions (OsdiLimFunction, OSDI_LIM_TABLE, OSDI_LIM_TABLE_LEN): UNCONFIRMED (U3), and
 * neither VerA nor vamsc exports it. Whether 0.4 defines further library-level symbols
 * is UNCONFIRMED (U4).
 */
typedef void (*osdi_log_ptr)(void* handle, const char* msg, uint32_t lvl);

#ifdef __cplusplus
}
#endif
#endif
