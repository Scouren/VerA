// What a short run of the design in the compiler has shown (src/run/digital_trial.cpp): how often the values change and
// where the statements go. The code generator weighs the forms of its kernels with it (src/backend/digital_flow.cpp);
// what the code computes never hangs on it.
#pragma once
#include <array>
#include <bit>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace vams::dig {

struct TrialRun {
  uint32_t slots = 0;  // time steps looked at: a bit each, in `words` words per object
  uint32_t words = 0;
  std::vector<uint64_t> moved;  // the object changed in that step
  std::vector<uint64_t> high;   // (one bit wide) it was 1 after its last change of that step
  struct Statement {
    uint64_t times = 0, missed = 0;  // runs; branches that a predictor with a table took the wrong way
  };
  std::map<std::array<uint32_t, 3>, Statement> statements;  // by scope, node, operation

  // The plan of the program may have made variables that of the run did not: nothing is known about those.
  bool knows(uint32_t object) const { return (size_t(object) + 1) * words <= moved.size(); }
  // The steps in which `object` had an edge: 0 any change, 1 posedge, 2 negedge.
  std::vector<uint64_t> edges(uint32_t object, uint8_t edge) const {
    std::vector<uint64_t> r(words);
    if (!knows(object)) return r;
    for (uint32_t i = 0; i < words; ++i) {
      const uint64_t m = moved[size_t(object) * words + i], h = high[size_t(object) * words + i];
      r[i] = edge == 0 ? m : edge == 1 ? m & h : m & ~h;
    }
    return r;
  }
  void add(std::vector<uint64_t>& to, uint32_t object) const {
    if (!knows(object)) return;
    for (uint32_t i = 0; i < words; ++i) to[i] |= moved[size_t(object) * words + i];
  }
  // Of the intervals between the steps in `edges`: how many, and in how many of them something of `moves` happened.
  // (What changes in the step of an edge changes after it: it counts for the next.)
  std::pair<uint32_t, uint32_t> share(const std::vector<uint64_t>& edges, const std::vector<uint64_t>& moves) const {
    uint32_t all = 0, with = 0;
    bool begun = false, any = false;
    for (uint32_t s = slots / 4; s < slots; ++s) {  // (what is before that is the reset, for the most part)
      if (edges[s / 64] >> (s % 64) & 1) {
        if (begun) ++all, with += any;
        begun = true, any = false;
      }
      any = any || (moves[s / 64] >> (s % 64) & 1);
    }
    return {all, with};
  }
};

}  // namespace vams::dig
