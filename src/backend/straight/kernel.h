// A straight-line kernel of a device for a shape of cards: what it computes, over which unknowns, before any code is made.
#pragma once
#include "../core_limit.h"
#include "walk.h"

namespace vams::be {

struct StraightInput {
  const AmirModule& m;
  std::span<const ShapeCard> cards;
  uint32_t own = 0;  // how many of them are the shape's; the others: Graph
  bool units = false;
  uint32_t reference = kNone32;  // a terminal, by its net
  uint32_t terminals = 0;
  std::vector<std::string> simparams;
  std::vector<uint32_t> carried;  // the cells of the memory that are state
};

struct StraightKernel {
  StraightKernel(uint32_t cards, uint32_t own, bool units) : g(cards, own, units) {}
  Graph g;
  std::vector<uint32_t> group;     // per net: the net it is merged into, kNone32: at ground
  std::vector<uint32_t> unknowns;  // the nets that are left, in order
  std::vector<uint8_t> place;      // per net: its unknown, 255: at ground
  uint32_t terminals = 0;
  uint32_t reference = 255;  // an unknown without a row or a column, or 255
  uint64_t floating = 0;     // the unknowns whose potentials enter as differences from its

  struct Entry {
    uint8_t row, column;
    NodeRef node;
  };
  std::vector<Entry> currents, conductances, charges, capacitances;  // times the multiplier
  std::vector<uint32_t> states;                                      // which of `carried` it reads, by their number
  std::vector<NodeRef> accepted;                                     // per state: its value after the point
  std::vector<std::array<NodeRef, 5>> limits;                        // Walked::limits
  std::vector<NodeRef> limited;  // per unknown the point to evaluate at (limitPoint); empty: the model has no $limit

  // What a point costs: the operations of all currents, charges and partials, with sums of products fused.
  struct Count {
    uint32_t sums = 0, products = 0, fused = 0, divisions = 0, roots = 0, exponentials = 0, logarithms = 0, others = 0,
             selects = 0, conditions = 0;
    uint32_t all() const {
      return sums + products + fused + divisions + roots + exponentials + logarithms + others + selects + conditions;
    }
    std::string text() const;
  };
  Count count(bool reactive) const;
  // Per node whether it is a product that the one sum that reads it takes in. One plan for all bodies, so that they agree to the bit.
  std::vector<uint8_t> fused() const;
  std::vector<NodeRef> outputs(bool reactive) const;  // in the order of a layout

 private:
  struct Read {
    std::vector<NodeRef> body;   // what is computed at a point for some outputs
    std::vector<uint32_t> uses;  // per node how often it is read there
  };
  Read read(std::vector<NodeRef> outputs) const;
};

// Throws Refused.
std::unique_ptr<StraightKernel> makeStraight(const StraightInput& in);
// limit.cpp: fills `limited`. `placeOf`: per unknown of the model the kernel's, or 255.
void limitPoint(StraightKernel& k, const std::vector<LimitStep>& steps, std::span<const uint8_t> placeOf);

}  // namespace vams::be
