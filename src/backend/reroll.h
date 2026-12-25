// Repeated instances share one kernel (docs/notes/hir-flatten.md, "Emitted code").
//
// A flattened hierarchy is one straight-line body in which the same few computations stand
// thousands of times, each on other nets and parameters. This finds them: the body is cut
// into components (what a set of contributions computes, sharing nothing that depends on the
// unknowns with the rest), components of one structure form a class, and a class becomes a
// small module of its own, compiled at the target's width (cfg_kernel.cpp). The big
// module's kernels are then loops over tables: gather the unknowns, call each class for its
// components (one per SIMD lane), add the results up row by row, in the order of the body,
// so that every sum has the bits of the straight-line code.
//
// A variable in memory (AmirModule::memory) that the body stores belongs to one component, which makes the store and
// all that reads it: the class has a variable of its own for it, gathered before the call and scattered after it. That
// is right in any order of the components: a load reads what the last accepted point left, a store writes what the next
// one finds (bodyToRoll refuses anything else).
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "llvm_unit.h"
#include "vams/ir/amir.h"

namespace vams::be {

struct RollClass {
  // The class as a module: nets are the unknowns it reads (`inputs`), then one net per
  // contribution, `I(net) <+ value`; parameters are those of the card it reads (`cards`),
  // then the constants that differ between its components (`tables`). Its branch flows that are
  // unknowns are sub.flows, whose contributions stand on the nets of the branch.
  AmirModule sub;
  std::vector<uint8_t> loads, stores;   // per variable of sub.memory
  uint32_t inputs = 0, cards = 0, tables = 0, contribs = 0, count = 0;
  // Per component, one after the other: what stands in the place of each. An unknown is a
  // net, or behind the nets a branch flow.
  std::vector<uint32_t> net, card, flow, state, memory;   // memory: sub.memory.size() variables each
  std::vector<double> constant;
};
struct RollPlan {
  std::vector<RollClass> classes;
  std::vector<uint32_t> classOf, indexOf;   // per component, in the order of the body
  // Per contribution of the body: its component; and which contribution of the class it is.
  std::vector<uint32_t> component, slot;
  std::vector<uint32_t> flowComponent, flowSlot;   // the same for every branch flow
};
// The body to be cut up: one block (runIfConvert).
struct RollInput {
  const AmirModule& m;                             // nets: those of the module, then one for each of `flows`, by which the body reads it
  std::span<const AmirModule::FlowBranch> flows;   // the branch flows that are unknowns
  uint32_t nets = 0;                               // without those of the flows
  // The variables. The body has none: behind the flows' nets stands one per variable, a contribution to which is the
  // store; behind the parameters one per variable, which is its value at the last accepted point.
  std::span<const AmirModule::MemoryVar> memory = {};
  uint32_t params = kNone32;                       // without those of the variables
  uint32_t storeNet() const { return nets + static_cast<uint32_t>(flows.size()); }
};
// A smaller body (bodySize) stays straight-line code: tables and loops cost more than so few lanes gain, and its compilation
// takes a second at most. 250 instructions at 8 lanes, 500 at 4, 1,000 at 2.
constexpr uint32_t leastToRoll(uint32_t lanes) { return 2000 / lanes; }
// Null when the body is no repetition: then the straight-line code is the smaller one.
// `always`: a plan whatever its worth (tests).
std::optional<RollPlan> planRoll(const RollInput& in, bool always = false);

// What cfg_kernel.cpp makes of a class: internal functions.
struct ClassKernels {
  LLVMValueRef setup = nullptr;   // <m>_setup_env for one instance of a struct of arrays: (P, temperature, cache, env, instance, stride)
  LLVMValueRef nodes = nullptr;   // as eval_nodes_batch
  LLVMValueRef resist = nullptr;  // as eval_nodes_batch without CHG and JQ
  uint32_t numCache = 0;
  uint32_t rows = 0;                          // nodes of the class: nets, flows, ddt()s that are unknowns
  std::vector<uint32_t> implicit;             // ... the ddt()s: their states
  std::vector<NodeEntry> entries;
  std::vector<uint8_t> hasResist, hasReact;   // per node: is there a current, a charge (the others are not written)
};
std::optional<ClassKernels> emitClassKernels(Unit& x, const AmirModule& sub, const StringInterner& strings, const std::string& name);
// What the kernels of the whole module fill.
struct RollTarget {
  std::span<const NodeEntry> entries;   // sorted by row, then column
  uint32_t nets = 0, flows = 0, implicit = 0, state = 0;   // state: cells of memory
  uint32_t size() const { return nets + flows + implicit; }
};
struct RolledKernels {
  LLVMValueRef setup = nullptr, nodes = nullptr, resist = nullptr;
  uint32_t numCache = 0;
};
// The kernels of `m` over the tables of `plan`, with the interface of the straight-line ones.
// Null when the sums cannot be made in the order of the body within a bounded buffer.
std::optional<RolledKernels> emitRolled(Unit& x, const RollInput& in, const RollTarget& target, const RollPlan& plan, const StringInterner& strings, const std::string& name);
LLVMValueRef emitRolledBatch(Unit& x, const RollTarget& target, const RolledKernels& kernels, const std::string& name);

// Parameter set-up code (AmirModule::setup) the same way: a class computes, from parameters
// alone, the value of each contribution of `sub` into values[slot[contribution]].
struct ClassValues {
  LLVMValueRef setup = nullptr;   // ClassKernels::setup
  uint32_t count = 0;             // values
  std::vector<uint32_t> slot;     // per contribution; kNone32: the constant 1
};
std::optional<ClassValues> emitClassValues(Unit& x, const AmirModule& sub, const std::string& name);
// <name>_param_setup, or null: the module's set-up code is not of that kind.
LLVMValueRef emitRolledParamSetup(Unit& x, const AmirModule& setup, const std::string& name, bool always);

}  // namespace vams::be
