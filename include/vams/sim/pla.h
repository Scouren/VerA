// Programmable logic arrays (IEEE 1364-2005 17.5): one evaluation of an and, or, nand or
// nor plane, in the array or the plane format.
#pragma once
#include <span>

#include "vams/base/logic.h"

namespace vams::sim {

enum class PlaGate : uint8_t { And, Or, Nand, Nor };

// `rows`: the personality memory, its words in order from the left bound; `inputs`: the
// input terms (bit i from the left meets row bit i from the left). Result: one bit per
// row, the first row's in the leftmost bit. Array format: a 1 takes the input, anything
// else does not. Plane format: 1 the input, 0 its complement, x the worst case (x), z
// and ? nothing.
LogicVec evaluatePla(std::span<const LogicVec> rows, const LogicVec& inputs, PlaGate gate, bool plane);

}  // namespace vams::sim
