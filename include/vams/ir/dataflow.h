// A small generic dataflow framework: lattice + transfer function + worklist.
// This is the machinery a borrow checker is built from; here it answers the
// control-flow questions of the IR (dominance today; liveness, definite assignment and
// "is this operator evaluated on every path" are further clients).
//
// What an analysis must provide is spelled out by the `DataflowAnalysis` concept.
#pragma once
#include <concepts>
#include <deque>

#include "vams/ir/ir_core.h"

namespace vams {
namespace ir {

template <class A>
concept DataflowAnalysis = std::equality_comparable<typename A::Fact> && std::copyable<typename A::Fact> &&
    requires(A a, typename A::Fact& into, const typename A::Fact& from, uint32_t block) {
      { a.boundary() } -> std::same_as<typename A::Fact>;   // fact at the entry (forward) or exit (backward)
      { a.top() } -> std::same_as<typename A::Fact>;        // initial fact everywhere else
      a.meet(into, from);                                   // combine facts arriving over several edges
      a.transfer(block, into);                              // effect of one block
    };

// Returns the fact at the *end* of every block.
template <DataflowAnalysis Analysis>
std::vector<typename Analysis::Fact> solveForward(const Body& body, Analysis& a) {
  using Fact = typename Analysis::Fact;
  size_t n = body.blocks.size();
  std::vector<Fact> out(n, a.top());
  std::deque<uint32_t> work;
  std::vector<uint8_t> queued(n, 1);
  for (uint32_t b = 0; b < n; ++b) work.push_back(b);
  while (!work.empty()) {
    uint32_t b = work.front();
    work.pop_front();
    queued[b] = 0;
    Fact f = b == 0 ? a.boundary() : a.top();
    if (b != 0)
      for (uint32_t p : body.blocks[b].pred)
        if (p != kNone32) a.meet(f, out[p]);
    a.transfer(b, f);
    if (f == out[b]) continue;
    out[b] = std::move(f);
    uint32_t succ[2];
    for (int i = 0, k = successors(body, b, succ); i < k; ++i)
      if (!queued[succ[i]]) {
        queued[succ[i]] = 1;
        work.push_back(succ[i]);
      }
  }
  return out;
}

// Returns the fact at the *start* of every block.
template <DataflowAnalysis Analysis>
std::vector<typename Analysis::Fact> solveBackward(const Body& body, Analysis& a) {
  using Fact = typename Analysis::Fact;
  size_t n = body.blocks.size();
  std::vector<Fact> in(n, a.top());
  std::deque<uint32_t> work;
  std::vector<uint8_t> queued(n, 1);
  for (uint32_t b = static_cast<uint32_t>(n); b-- > 0;) work.push_back(b);
  while (!work.empty()) {
    uint32_t b = work.front();
    work.pop_front();
    queued[b] = 0;
    uint32_t succ[2];
    int k = successors(body, b, succ);
    Fact f = k == 0 ? a.boundary() : a.top();
    for (int i = 0; i < k; ++i) a.meet(f, in[succ[i]]);
    a.transfer(b, f);
    if (f == in[b]) continue;
    in[b] = std::move(f);
    for (uint32_t p : body.blocks[b].pred)
      if (p != kNone32 && !queued[p]) {
        queued[p] = 1;
        work.push_back(p);
      }
  }
  return in;
}

}  // namespace ir
}  // namespace vams
