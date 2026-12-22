// Repeated instances share one kernel (docs/notes/hir-flatten.md, "Emitted code").
//
// A flattened hierarchy is one straight-line body in which the same few computations stand
// thousands of times, each on other nets and parameters. This finds them: the body is cut
// into components (what a set of contributions computes, sharing nothing that depends on the
// unknowns with the rest), components of one structure form a class, and a class becomes a
// small module of its own, compiled at the target's width: by the planned kernels where
// they can, else by those of the control-flow graph (a voltage source, say). The big
// module's kernels are then loops over tables: gather the unknowns, call each class for its
// components (one per SIMD lane), add the results up row by row, in the order of the body,
// so that every sum has the bits of the straight-line code.
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "llvm_unit.h"
#include "vams/ir/amir.h"

namespace vams::be {

struct RollClass {
  // The class as a module: nets are the unknowns it reads (`inputs`), then one net per
  // contribution, `I(net) <+ value`; parameters are those of the card it reads (`cards`),
  // then the constants that differ between its components (`tables`).
  // With `cfg` it is one for the control-flow kernels (cfg_kernel.cpp): it reads or makes a
  // branch flow that is an unknown, or a ddt() that is one. Its flows are sub.flows, whose
  // contributions stand on the nets of the branch; it has no derivatives.
  AmirModule sub;
  bool cfg = false;
  uint32_t inputs = 0, cards = 0, tables = 0, contribs = 0, count = 0;
  // Per component, one after the other: what stands in the place of each. An unknown is a
  // net, or behind the nets a branch flow.
  std::vector<uint32_t> net, card, flow, state;
  std::vector<double> constant;
};
struct RollPlan {
  std::vector<RollClass> classes;
  std::vector<uint32_t> classOf, indexOf;   // per component, in the order of the body
  // Per effect (contribution, derivative) of the body: its component; and which contribution
  // of the class it is, or for a derivative which input it is taken by.
  std::vector<uint32_t> component, slot;
  std::vector<uint32_t> flowComponent, flowSlot;   // the same for every branch flow
};
// The body to be cut up, as the back end prepared it (KernelPlan).
struct RollInput {
  const AmirModule& m;                             // nets: those of the module, then one for each of `flows`, by which the body reads it
  std::span<const NodeForm::Ddt> ddt;              // NodeForm::ddt
  std::span<const AmirModule::FlowBranch> flows;   // the branch flows that are unknowns
  uint32_t nets = 0;                               // without those of the flows
};
// A smaller body is as fast as straight-line code, whose tables and loops cost nothing (an
// RC-diode ladder breaks even, in time to compile and to run, at 32 cells of 23 instructions).
constexpr uint32_t kLeastToRoll = 640;
// Null when the body is no repetition: then the straight-line code is the smaller one.
// `always`: a plan whatever its worth (tests).
std::optional<RollPlan> planRoll(const RollInput& in, bool always = false);

// What the planned emitter makes of a class (llvm_codegen.cpp): internal functions.
struct ClassKernels {
  LLVMValueRef setup = nullptr;   // (P, temperature, cache, instance, stride)
  LLVMValueRef nodes = nullptr;   // as eval_nodes_batch
  LLVMValueRef resist = nullptr;  // as eval_nodes_batch without CHG and JQ
  uint32_t numCache = 0;
  uint32_t rows = 0;                          // cfg: nodes of the class (nets, flows, ddt()s that are unknowns), all of them written
  uint32_t implicit = 0;                      // ... and how many ddt()s
  std::vector<NodeForm::Entry> entries;       // rows: `inputs` + contribution (cfg: every node)
  std::vector<uint8_t> hasResist, hasReact;   // per contribution: is there a current, a charge
};
// What the kernels of the whole module fill.
struct RollTarget {
  std::span<const NodeForm::Entry> entries;   // sorted by row, then column
  uint32_t nets = 0, flows = 0, implicit = 0;
  bool cfg = false;   // as the control-flow kernels do: a sum starts from 0, not from its first term
  uint32_t size() const { return nets + flows + implicit; }
};
struct RolledKernels {
  LLVMValueRef setup = nullptr, nodes = nullptr, resist = nullptr;
  uint32_t numCache = 0;
};
using ClassEmitter = std::function<std::optional<ClassKernels>(const RollClass& cls, const std::string& name)>;
// The kernels of `m` over the tables of `plan`, with the interface of the straight-line ones.
// Null when the sums cannot be made in the order of the body within a bounded buffer.
std::optional<RolledKernels> emitRolled(Unit& x, const RollInput& in, const RollTarget& target, const RollPlan& plan, const std::string& name, const ClassEmitter& emitClass);
LLVMValueRef emitRolledBatch(Unit& x, const RollTarget& target, const RolledKernels& kernels, const std::string& name);

// Parameter set-up code (AmirModule::setup) the same way: a class computes, from parameters
// alone, the value of each contribution of `sub` into values[slot[contribution]].
struct ClassValues {
  LLVMValueRef setup = nullptr;   // (P, temperature, values, 0, 1)
  uint32_t count = 0;             // values
  std::vector<uint32_t> slot;     // per contribution; kNone32: the constant 1
};
using ValuesEmitter = std::function<std::optional<ClassValues>(const AmirModule& sub, const std::string& name)>;
// <name>_param_setup, or null: the module's set-up code is not of that kind.
LLVMValueRef emitRolledParamSetup(Unit& x, const AmirModule& setup, const std::string& name, bool always, const ValuesEmitter& emitClass);

}  // namespace vams::be
