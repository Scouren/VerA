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
  struct Row {                   // one entry as it is written
    std::vector<uint8_t> level;  // per input: mask of 0 (1), 1 (2), x (4); 0 at the input with the edge
    int edgeAt = -1;             // the input with the edge, or -1
    uint16_t edge = 0;           // the transitions it covers: bit from*3+to (0, 1, x = 0, 1, 2)
    uint8_t state = 7;           // sequential: mask of the current state
    char out = 'x';              // '0' '1' 'x', or '-' (no change)
    uint32_t number = 0;
  };
  struct Conflict {
    uint32_t a = UINT32_MAX, b = 0;  // the numbers of the two entries; a = UINT32_MAX: none
    char outA = 0, outB = 0;
  };
  // The entries without an edge, or those with an edge on one input. For each value of each input, each
  // current state and each transition there is the set of the entries that take it, one bit an entry: those
  // that match a change are the intersection of a few sets, 64 entries at a time.
  struct Group {
    size_t words = 0;            // of a set
    std::vector<uint64_t> sets;  // [input * 3 + value], then the kStates states, then the kTransitions
    std::vector<char> out;       // of each entry
    const uint64_t* set(size_t i) const { return sets.data() + i * words; }
    void fill(std::span<const Row* const> rows, uint32_t inputs);
    Conflict conflict(std::span<const Row* const> rows) const;
  };
  static constexpr size_t kStates = 3, kTransitions = 9;
  static Conflict firstConflict(std::span<const Row* const> rows, uint32_t inputs);

  std::string parse(const std::string& text, Row& row) const;
  char find(const Group& group, std::span<const Bit> in, Bit state, int changed, int transition) const;
  uint32_t inputs_ = 0;
  bool sequential_ = false;
  std::vector<Group> groups_;  // 0: level entries; k + 1: an edge on input k
};

}  // namespace vams::sim
