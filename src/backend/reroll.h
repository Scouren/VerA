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
  std::vector<uint8_t> loads, stores;  // per variable of sub.memory
  uint32_t inputs = 0, cards = 0, tables = 0, contribs = 0, count = 0;
  // Per component, one after the other: what stands in the place of each. An unknown is a
  // net, or behind the nets a branch flow.
  std::vector<uint32_t> net, card, flow, state, memory;  // memory: sub.memory.size() variables each
  std::vector<double> constant;
};
struct RollPlan {
  std::vector<RollClass> classes;
  std::vector<uint32_t> classOf, indexOf;  // per component, in the order of the body
  // Per contribution of the body: its component; and which contribution of the class it is.
  std::vector<uint32_t> component, slot;
  std::vector<uint32_t> flowComponent, flowSlot;  // the same for every branch flow
};
// The body to be cut up: one block (runIfConvert).
struct RollInput {
  const AmirModule& m;  // nets: those of the module, then one for each of `flows`, by which the body reads it
  std::span<const AmirModule::FlowBranch> flows;  // the branch flows that are unknowns
  uint32_t nets = 0;                              // without those of the flows
  std::span<const uint8_t> beside =
      {};  // per flow (or empty): another branch lies beside it (LRM 3.12), and what is contributed to it goes to its net
  // The variables. The body has none: behind the flows' nets stands one per variable, a contribution to which is the
  // store; behind the parameters one per variable, which is its value at the last accepted point.
  std::span<const AmirModule::MemoryVar> memory = {};
  uint32_t params = kNone32;  // without those of the variables
  uint32_t storeNet() const { return nets + static_cast<uint32_t>(flows.size()); }
};
// A body smaller than 2,000 / lanes instructions stays straight-line code, whose compilation takes a second at most. A branch flow
// that is an unknown counts 8: LLVM's time for straight-line code grows with the square of their number.
size_t rollSize(const AmirModule& m);  // bodySize and the flows
// Whether the kernels over tables of `lanes` components at a time are as fast as the straight-line ones: the size times the
// lanes filled is 2,000, and filled are two thirds of the lanes, or from 4,096 instructions on, where straight-line code is
// slow, one half (docs/notes/hierarchy.md has the measurements).
bool worthRolling(const RollPlan& plan, size_t size, uint32_t lanes);
// Null when the body is no repetition: then the straight-line code is the smaller one.
// `always`: a plan whatever its worth (tests).
std::optional<RollPlan> planRoll(const RollInput& in, bool always = false);

// What cfg_kernel.cpp makes of a class: internal functions.
struct ClassKernels {
  LLVMValueRef setup =
      nullptr;  // <m>_setup_env for one instance of a struct of arrays: (P, temperature, cache, env, instance, stride)
  LLVMValueRef nodes = nullptr;   // as eval_nodes_batch
  LLVMValueRef resist = nullptr;  // as eval_nodes_batch without CHG and JQ
  uint32_t numCache = 0;
  uint32_t rows = 0;               // nodes of the class: nets, flows, ddt()s that are unknowns
  std::vector<uint32_t> implicit;  // ... the ddt()s: their states
  std::vector<NodeEntry> entries;
  std::vector<uint8_t> hasResist, hasReact;  // per node: is there a current, a charge (the others are not written)
};
// `matrix`: false: `nodes` and `resist` leave JR and JQ alone.
std::optional<ClassKernels> emitClassKernels(Unit& x, const AmirModule& sub, const StringInterner& strings,
                                             const std::string& name, bool matrix = true);
// What the kernels of the whole module fill.
struct RollTarget {
  std::span<const NodeEntry> entries;                     // sorted by row, then column
  uint32_t nets = 0, flows = 0, implicit = 0, state = 0;  // state: cells of memory
  uint32_t size() const { return nets + flows + implicit; }
};
struct RolledKernels {
  LLVMValueRef setup = nullptr, nodes = nullptr, resist = nullptr, batch = nullptr;
  uint32_t numCache = 0;
};
// The kernels of `m` over the tables of `plan`, with the interface of the straight-line ones. `noiseSources`: RolledNoise, or null.
// Null when the sums cannot be made in the order of the body within a bounded buffer.
std::optional<RolledKernels> emitRolled(Unit& x, const RollInput& in, const RollTarget& target, const RollPlan& plan,
                                        const StringInterner& strings, const std::string& name,
                                        LLVMValueRef noiseSources, bool batch);

// The noise of the module the same way, one component after the other, as it is asked for a few times per operating point.
// In the body to be cut up a noise call is read like the potential of a net behind the unknowns, one per source of the
// NoisePlan. Its effects are flows into the nets behind these: what each argument cell receives (a string, whose text is in the
// module: 1 where the call runs, else 0), the value of every contribution that has a key, and its slopes.
struct NoiseBody {
  std::vector<uint32_t> contributions;                // instructions of the module
  std::vector<std::pair<uint32_t, uint32_t>> slopes;  // (which of `contributions`, by which source)
};
struct RolledNoise {
  LLVMValueRef eval = nullptr;     // <m>_eval_noise
  LLVMValueRef sources = nullptr;  // (V, P, temperature, abstime, prev, noise): vams_env.noise at V
  LLVMValueRef observe = nullptr;  // OSDI: the same as CfgNodeKernels::observe
};
// Null: a text that is not known here, or too many values for the stack.
std::optional<RolledNoise> emitRolledNoise(Unit& x, const RollInput& in, const RollPlan& plan, const NoiseBody& own,
                                           const AmirModule& m, const NoisePlan& noise, const NodeTable& table,
                                           const StringInterner& strings, const std::string& name);

// Parameter set-up code (AmirModule::setup) the same way: a class computes, from parameters
// alone, the value of each contribution of `sub` into values[slot[contribution]].
struct ClassValues {
  LLVMValueRef setup = nullptr;  // ClassKernels::setup
  uint32_t count = 0;            // values
  std::vector<uint32_t> slot;    // per contribution; kNone32: the constant 1
};
std::optional<ClassValues> emitClassValues(Unit& x, const AmirModule& sub, const std::string& name);
// <name>_param_setup, or null: the module's set-up code is not of that kind.
LLVMValueRef emitRolledParamSetup(Unit& x, const AmirModule& setup, const std::string& name, bool always);

}  // namespace vams::be
