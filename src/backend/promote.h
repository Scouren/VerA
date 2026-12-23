#pragma once
#include <optional>

#include "vams/ir/amir.h"

namespace vams {
namespace be {

// `m` with its scalar memory variables as SSA values. Lowering keeps in memory every local variable of
// an inlined analog function and every output variable; compiled as they stand, each store and load moves
// the value and all its tangents, and each variable is a cell of the instance's state. What the
// evaluation leaves in a cell stays the same: a cell read before it is written (its value of the last
// accepted point) or named by an output variable is loaded once at the start and stored once at the end;
// a cell nothing observes is gone from the table (AmirModule::memory is renumbered).
//
// Kept in memory: arrays, strings, what a loop carries from turn to turn, what an instruction other than
// load / store names. The module's Jacobian instructions are dropped: only the CFG kernels, which make
// their own tangents, may be given the result. Null when there is nothing to promote.
std::optional<AmirModule> promoteMemory(const AmirModule& m);

}  // namespace be
}  // namespace vams
