// The code of a straight-line kernel: its bodies as LLVM functions, one a width, and `admit`.
#pragma once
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
  // i1(ptr card, ptr table): fills the table; whether every check holds. After all bodies: they say what the table has.
  LLVMValueRef admit(const std::string& name);
  uint32_t tableSize() const { return static_cast<uint32_t>(table_.size()); }

 private:
  struct Columns {  // the parameters of a function being written
    LLVMValueRef fn, table, in, out, at;
  };
  Columns begin(const std::string& name);
  LLVMValueRef element(LLVMValueRef columns, uint32_t column, LLVMValueRef at);
  LLVMValueRef load(LLVMTypeRef type, LLVMValueRef from);
  LLVMValueRef any(LLVMValueRef mask, unsigned width);
  std::vector<NodeRef> schedule(std::span<const NodeRef> outputs) const;
  void planFusion();
  uint32_t entryOf(NodeRef n);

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
