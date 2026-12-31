// The code of a straight-line kernel: its bodies as LLVM functions, one a width, and `admit`.
#pragma once
#include <functional>

#include "../llvm_unit.h"
#include "kernel.h"

namespace vams::be {

// Where a finished card has things, in words (core.cpp lays it out); the given flags are bytes from `given` on.
struct CardPlaces {
  uint32_t given = 0, temperature = 0, simparams = 0;
};

// A body is `i1(ptr table, ptr in, ptr out, i64 at)`: it reads elements at .. at + width of the columns `in` (the unknowns, the
// fields, the state), writes those of `out`, and says whether one it wrote is not finite. With `mixed` the table has a vector for
// each number, one value an element.
class StraightCode {
 public:
  StraightCode(Unit& unit, const StraightKernel& kernel, const CardPlaces& card, uint32_t fields);
  // Of what: currents first and all else of an evaluation; the state after a point; a limited point, whose columns are the
  // iterate, the point before, the fields, and which says whether an unknown has moved.
  enum class Of : uint8_t { Evaluation, State, Limit };
  LLVMValueRef body(const std::string& name, Of of, std::span<const NodeRef> outputs, unsigned width, bool mixed);
  // The same with the columns of an iterate for the table: the currents among the outputs carried there along the conductances.
  LLVMValueRef carry(const std::string& name, unsigned width);
  // i1(ptr card, ptr table): fills the table; whether every check holds.
  LLVMValueRef admit(const std::string& name);
  uint32_t tableSize() const { return static_cast<uint32_t>(table_.size()); }

  // One instance at one step of a window of time steps (vams_core_window), whole: limited against the point it was last evaluated
  // at, evaluated there, its currents and charges carried back to the iterate. For kernels without state whose unknowns are their
  // terminals. On the host `void(ptr args, i64 element)`; `threads`: a CUDA kernel with so many threads a block, one an element.
  LLVMValueRef window(const std::string& name, unsigned threads);
  bool hasWindow() const { return k.states.empty() && k.unknowns.size() == k.terminals && fields_ == 1; }

 private:
  // Where the values of a point and of a card come from.
  struct Source {
    std::function<LLVMValueRef(Leaf, uint32_t)> leaf;  // an unknown as it is, not against the reference
    std::function<LLVMValueRef(uint32_t)> entry;       // of the table
  };
  void values(std::span<const NodeRef> outputs, unsigned lanes, const Source& from,
              const std::function<void(uint32_t, LLVMValueRef)>& done);
  LLVMValueRef taintOf(std::span<const LLVMValueRef> values, unsigned lanes);
  struct Columns {  // the parameters of a function being written
    LLVMValueRef fn, table, in, out, at;
  };
  Columns begin(const std::string& name);
  LLVMValueRef element(LLVMValueRef columns, uint32_t column, LLVMValueRef at);
  LLVMValueRef load(LLVMTypeRef type, LLVMValueRef from);
  LLVMValueRef any(LLVMValueRef mask, unsigned width);
  std::vector<NodeRef> schedule(std::span<const NodeRef> outputs) const;
  void planFusion();

  Unit& x;
  LLVMBuilderRef b;
  const StraightKernel& k;
  const Graph& g;
  const CardPlaces card_;
  const uint32_t fields_;
  std::vector<uint8_t> fused_;  // products that their only reader takes in
  std::vector<NodeRef> table_;  // what each entry is
  std::unordered_map<NodeRef, uint32_t> entry_;
};

}  // namespace vams::be
