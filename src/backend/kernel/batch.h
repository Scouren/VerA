// Batches of instances (batch.cpp).
#pragma once
#include <string>
#include <vector>

#include "../../../runtime/vams_batch.h"
#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "emitter.h"

namespace vams::be {

// <m>_eval_nodes_batch for a CFG module: the scalar kernel, once per instance. Gathers
// instance i's column of every struct-of-arrays input, calls eval_nodes, scatters its
// outputs (only the Jacobian parts that exist), ORs the statuses.

// The instances go through it in groups of a vector: a column's line is touched once per group, not once per
// instance, and the card and the set-up values, most of what an instance has, are gathered only when the group's
// are not those the buffers hold: in a batch many instances have the same, and to ask costs one comparison of
// vectors per column. `card`: the parameters the kernel reads.
LLVMValueRef emitLaneLoop(Unit& x, const NodeTable& t, uint32_t numParams, const std::vector<uint32_t>& card,
                          LLVMValueRef scalar, const std::string& name, uint32_t numCache);

// The parameters of eval_nodes_batch (the last: the environments), or of a vams_group_fn.
std::vector<LLVMTypeRef> batchParams(Unit& x, bool group);

// What a lane kernel takes of them, up to the lane and the stride: no environment.
std::vector<LLVMValueRef> laneArguments(Unit& x, LLVMValueRef fn, size_t params, bool group);

// A module whose node form runs one instance per SIMD lane (eval_nodes_batch through the
// lane kernel and the masked vectoriser): no run-time library (env), and no outputs besides the
// contract's arrays (limits, noise, AC stimuli, absdelay terms, branch flows go through env).
bool cfgLanes(const AmirModule& m, const CfgDeps& D, const NodeTable& t, bool skipSysTasks);

// The same for a module that reads or writes vams_env: its lane kernel has arrays in its place (a
// vams_group_fn), and vams_dev_batch moves them from and to the environments, unless it does
// something no array says (operators with a history, strings, files, random numbers: cfgDeviceGap).
// `core`: a device of --emit=core, whose card has the given flags and whose ports are all connected.
bool cfgGroups(const AmirModule& m, const CfgDeps& D, bool skipSysTasks, bool core = false);

// <m>_eval_nodes_batch through vams_dev_batch: the group function and what it needs to know of the module.
LLVMValueRef emitGroupBatch(Unit& x, const AmirModule& m, const CfgDeps& D, const NodeTable& t, LLVMValueRef group,
                            const KernelEmitter& nodes, const std::string& name);

// The vector kernel of `lane` as the body of `fn`, whose parameters are those of a
// batch: (n, stride, what the lane kernel takes but its environment ...).
bool intoBatch(Unit& x, LLVMValueRef lane, LLVMValueRef fn, std::vector<LLVMValueRef> arguments, LLVMValueRef total,
               std::string& why);

// The set-up of one instance of a struct of arrays: (P, temperature, cache, env, instance, stride).
LLVMValueRef emitLaneSetup(Unit& x, const AmirModule& m, const CfgDeps& deps, const NodeTable& table,
                           const SetupPlan& plan, const std::string& name);

}  // namespace vams::be
