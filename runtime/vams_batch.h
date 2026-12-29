/* eval_nodes_batch of a module that reads or writes vams_env: one instance per SIMD lane all the same
 * (runtime/vams_batch.c; the group function is made by src/backend/kernel/batch.cpp). Not part of the ABI:
 * both sides are of one build. */
#ifndef VAMS_BATCH_H
#define VAMS_BATCH_H
#include "vams_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Instances 0 .. n - 1 of a struct of arrays. After the arguments of eval_nodes_batch, what vams_lane_env has, as
 * numbers: element k of instance i at [k * lane_stride + i], every array there and all of doubles. total: the
 * instances of the whole batch, which goes on behind n. status: the VAMS_STATUS_* bits as a number. */
typedef uint32_t vams_group_fn(uint64_t n, uint64_t stride, const double* V, const double* P, const double* cache,
                               double temperature, double abstime, double* RES, double* CHG, double* JR, double* JQ,
                               const double* prev, double* next, uint64_t lane_stride, uint64_t total,
                               uint32_t analysis, uint32_t initial_step, uint32_t final_step, uint32_t analog_initial,
                               uint32_t iteration, uint32_t lim_flags, const double* simparam, const double* mfactor,
                               const double* param_given, const double* port_connected, const double* lim_prev,
                               double* lim_next, double* lim_rhs, double* lim_rhs_q, double* noise, double* ac,
                               double* bound_step, double* flow_mode, double* status);
typedef uint32_t vams_nodes_fn(const double* V, const double* P, const double* cache, double temperature,
                               double abstime, double* RES, double* CHG, double* JR, double* JQ, const double* prev,
                               double* next, vams_env* env);

#define VAMS_GROUP_ENV 1u /* eval_nodes sets vams_env.retry_at and breakpoint */
#define VAMS_GROUP_CTX 2u /* ... and records what its tasks did in vams_env.ctx */
typedef struct vams_batch_kernel {
  vams_group_fn* group;
  vams_nodes_fn* one; /* eval_nodes */
  uint32_t flags, num_nodes, num_params, num_state, num_entries, num_ports /* 0: not read */, num_limits, num_noise,
      num_ac, num_flows, num_given, num_simparams, num_cache, reserved;
  const uint32_t* given; /* the parameters $param_given asks about; param_given[k] is of given[k] */
  const uint8_t* parts;  /* [num_entries] VAMS_JAC_RESIST | VAMS_JAC_REACT */
  const char* const* simparams;
} vams_batch_kernel;

uint32_t vams_dev_batch(const vams_batch_kernel* k, uint64_t n, uint64_t stride, const double* V, const double* P,
                        const double* cache, double temperature, double abstime, double* RES, double* CHG, double* JR,
                        double* JQ, const double* prev, double* next, vams_env* envs);
/* vams_contract.batch_parallel: eval_nodes_batch in chunks on the pool (vams_pool.h) where the work is worth it. */
uint32_t vams_dev_batch_parallel(const vams_model* m, uint32_t threads, uint64_t n, uint64_t stride, const double* V,
                                 const double* P, const double* cache, double temperature, double abstime, double* RES,
                                 double* CHG, double* JR, double* JQ, const double* prev, double* next, vams_env* envs);
#ifdef __cplusplus
}
#endif
#endif
