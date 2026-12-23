// Vectors along the tangents for the planned kernels' one-instance form (llvm_codegen.cpp KernelFn).
//
// The derivative code of a planned module is scalar instructions, one per value and unknown. The entries
// of one contribution's Jacobian row are the lanes of a vector; what computes them is, but for what the
// simplifier folded, the same operation in every lane. The plan is a graph of such vector operations, from
// the rows down to what is the same in every lane (a splat) or has to be put together (a gather). A lane
// that computes something else is blended in where it differs, so that what the others share is one node
// for all its users; where it costs nothing, a folded operation is put back with an operand that changes no
// bit (k as 1 * k, -v as -0 - v; v beside -v is v times 1 and -1). So the numbers are the scalar code's, which a batch has in its lanes.
#pragma once
#include <array>
#include <cstdint>
#include <vector>

#include "vams/backend/codegen.h"

namespace vams::be {

struct TangentPlan {
  // Lanes that are no instruction: nothing reads this one; the constants the padding needs.
  static constexpr uint32_t kHole = 0xFFFFFFFFu, kOne = 0xFFFFFFFEu, kMinusOne = 0xFFFFFFFDu, kMinusZero = 0xFFFFFFFCu;
  using Lanes = std::array<uint32_t, 8>;
  enum class Kind : uint8_t { Op, Splat, Const, Gather, Blend };
  struct Node {
    Kind kind = Kind::Gather;
    AOp op = AOp::Add;    // Op: Add, Sub, Mul, Div, Neg, Select
    Lanes lane{};                 // the value of each lane
    uint32_t a = kHole, b = kHole;   // Op: operand nodes; Blend: the lanes of `a`, but those in `mask` of `b`
    uint8_t mask = 0;
    uint32_t cond = kHole;        // Select: the condition, one for all lanes
  };
  struct Row {                    // a contribution's derivatives along the unknowns of one group
    uint32_t contribution = 0, group = 0, node = 0;
    uint8_t present = 0;          // lanes that have an entry
    bool react = false;
  };
  unsigned lanes = 0;             // 0: no plan, everything scalar
  uint32_t groups = 0;
  std::vector<uint32_t> place;    // per unknown: group * lanes + lane, or kHole
  std::vector<Node> nodes;        // operands first
  std::vector<Row> rows;          // in the order of their contributions
  double cost = 0.0;              // of the derivatives, in additions
  std::vector<uint8_t> scalar;    // per instruction: computed as a scalar (all of a kernel's values that no vector replaces)
};

// The plan for `k`'s node form, with or without its reactive part.
TangentPlan planTangents(const KernelPlan& k, unsigned widest, bool reactive);

}  // namespace vams::be
