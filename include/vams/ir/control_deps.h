// Which branches decide whether a block of a body runs, and what an event decides.
#pragma once
#include <vector>

#include "vams/ir/amir.h"

namespace vams {

// The conditional branches a block is (transitively) control dependent on: B depends on
// branch A when B postdominates a successor of A but does not strictly postdominate A.
// Computed for one block at a time, by walking the postdominator tree.
struct ControlDeps {
  const ir::Body& body;
  ir::Dominators pdom;
  std::vector<std::vector<uint32_t>> direct;  // per block: the branches it depends on directly
  std::vector<std::vector<uint32_t>> memo;
  std::vector<uint8_t> done;
  explicit ControlDeps(const ir::Body& b);
  // transitively
  const std::vector<uint32_t>& of(uint32_t blk);
};

// What an event decides: the instructions with an effect that run by it, those that print a text and nothing else, and the phis behind it
// that choose by it.
struct Decided {
  std::vector<uint32_t> effects, texts, phis;
};
Decided decidedBy(const AmirModule& m, ControlDeps& on, uint32_t event);

// $display and its kind, $info and $warning.
bool onlyPrints(const ir::Inst& in);

// Per instruction whether something else than a branch reads it.
std::vector<uint8_t> readElsewhere(const AmirModule& m);

}  // namespace vams
