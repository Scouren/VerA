// User-defined primitives (IEEE 1364-2005 clause 8): the state table and its evaluation.
//
// A table is built from its rows as text, one string per row with its symbols in order
// (white space removed): "01:1" (combinational: inputs, output) or "(01)0:?:-"
// (sequential: inputs, current state, next state). build() checks every rule of 8.1.6
// and 8.2 to 8.4 and reports the first violation. The table is then evaluated on bits:
// a combinational UDP on its inputs, a sequential one on one input change at a time.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vams/base/logic.h"

namespace vams::sim {

class UdpTable {
 public:
  // `inputs`: the number of input ports. Returns "" or what is wrong (with the clause),
  // and in `badRow` the index of the offending row.
  std::string build(uint32_t inputs, bool sequential, std::span<const std::string> rows, size_t& badRow);

  uint32_t inputs() const { return inputs_; }
  bool sequential() const { return sequential_; }

  // Combinational: the output for these input values (z reads as x); x if no row matches.
  Bit evalComb(std::span<const Bit> in) const;
  // Sequential: the next state after input `changed` went from `from` to in[changed]
  // (changed = -1: no edge, the levels alone). z reads as x. Level entries take
  // precedence over edge entries; an input event no entry covers gives x (8.6).
  Bit evalSeq(std::span<const Bit> in, Bit state, int changed, Bit from) const;

 private:
  struct Row {
    std::vector<uint8_t> level;   // per input: mask of 0 (1), 1 (2), x (4)
    int edgeAt = -1;              // the input with the edge, or -1
    uint16_t edge = 0;            // the transitions it covers: bit from*3+to (0, 1, x = 0, 1, 2)
    uint8_t state = 7;            // sequential: mask of the current state
    char out = 'x';               // '0' '1' 'x', or '-' (no change)
  };
  bool matches(const Row& r, std::span<const Bit> in, Bit state) const;
  uint32_t inputs_ = 0;
  bool sequential_ = false;
  std::vector<Row> rows_;
};

}  // namespace vams::sim
