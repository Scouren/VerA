// Repeated instances share one kernel (docs/notes/hir-flatten.md, "Emitted code").
//
// A flattened hierarchy is one straight-line body in which the same few computations stand
// thousands of times, each on other nets and parameters. This finds them: the body is cut
// into components (what a set of contributions computes, sharing nothing that depends on the
// unknowns with the rest), components of one structure form a class, and a class becomes a
// small module of its own, compiled by the planned kernels at the target's width. The big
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
  AmirModule sub;
  uint32_t inputs = 0, cards = 0, tables = 0, contribs = 0, count = 0;
  // Per component, one after the other: what stands in the place of each.
  std::vector<uint32_t> net, card;
  std::vector<double> constant;
};
struct RollPlan {
  std::vector<RollClass> classes;
  std::vector<uint32_t> classOf, indexOf;   // per component, in the order of the body
  // Per effect (contribution, derivative) of the body: its component; and which contribution
  // of the class it is, or for a derivative which input it is taken by.
  std::vector<uint32_t> component, slot;
};
// Null when the body is no repetition: then the straight-line code is the smaller one.
// `always`: a plan whatever its worth (tests).
std::optional<RollPlan> planRoll(const AmirModule& m, bool always = false);

// What the planned emitter makes of a class (llvm_codegen.cpp): internal functions.
struct ClassKernels {
  LLVMValueRef setup = nullptr;   // (P, temperature, cache, instance, stride)
  LLVMValueRef nodes = nullptr;   // as eval_nodes_batch
  LLVMValueRef resist = nullptr;  // as eval_nodes_batch without CHG and JQ
  uint32_t numCache = 0;
  std::vector<NodeForm::Entry> entries;       // rows: `inputs` + contribution
  std::vector<uint8_t> hasResist, hasReact;   // per contribution: is there a current, a charge
};
struct RolledKernels {
  LLVMValueRef setup = nullptr, nodes = nullptr, resist = nullptr;
  uint32_t numCache = 0;
};
using ClassEmitter = std::function<std::optional<ClassKernels>(const AmirModule& sub, const std::string& name)>;
// The kernels of `m` over the tables of `plan`, with the interface of the straight-line ones.
// Null when the sums cannot be made in the order of the body within a bounded buffer.
std::optional<RolledKernels> emitRolled(Unit& x, const AmirModule& m, const NodeForm& nodes, const RollPlan& plan, const std::string& name, const ClassEmitter& emitClass);
LLVMValueRef emitRolledBatch(Unit& x, const NodeForm& nodes, uint32_t numNets, const RolledKernels& kernels, const std::string& name);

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
