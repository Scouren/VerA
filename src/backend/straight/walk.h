// The evaluation of a module as a graph, on the cards of a shape. A decision of the card between two ways to meet the bias is
// taken now and written down; one between numbers of the card (`if (x < 34) y = exp(x); else y = z;`) is none of the shape: the
// table gets what each card chooses. Decisions of the bias become selects, loops whose count the card fixes are unrolled. A
// construct without a straight line throws Refused.
//
// Every net has a potential of its own here (Leaf::Unknown, by the net), also those that the cards short: `ddx` asks for the
// slope by one of them. `rebuilt` merges them afterwards.
#pragma once
#include <array>
#include <span>

#include "graph.h"

namespace vams::be {

// A finished card, as the model's own set-up leaves it.
struct ShapeCard {
  std::vector<double> params;
  std::vector<uint8_t> given;
  double temperature = 300.15;
  std::vector<double> simparams;  // in the order of cfgSimparams; NaN: the simulator does not say
};

struct WalkInput {
  const AmirModule& m;
  std::span<const ShapeCard> cards;
  std::vector<std::string> simparams;  // cfgSimparams
  std::vector<uint32_t> carried;       // the cells of the memory that keep a value from point to point
};
struct Walked {
  struct Branch {
    uint32_t first, second;  // nets, or kNone32
    NodeRef current, charge;
  };
  std::vector<Branch> branches;
  std::vector<std::pair<uint32_t, uint32_t>> shorts;  // the nets of the branches held at 0 V
  std::vector<std::pair<uint32_t, uint32_t>> probed;  // branches whose potential is read
  std::vector<NodeRef> cells;                         // per carried cell: what it holds at the end
  std::vector<std::array<NodeRef, 5>> limits;         // per call of $limit: whether it ran, its first four arguments
};
Walked walk(Graph& g, const WalkInput& in);

// Nodes of `from` made again in `to`, with other leaves for the unknowns: per number of an unknown its new node. All checks of
// `from` come along. `thaw`: without the marks of `frozen`. (rebuild.cpp)
std::vector<NodeRef> rebuilt(const Graph& from, Graph& to, std::span<const NodeRef> roots,
                             std::span<const NodeRef> unknowns, bool thaw);

// `roots` with their products taken apart and put together anew, so that products with common factors share them: a b c and a b d
// have one a b. (rebuild.cpp)
std::vector<NodeRef> shared(Graph& g, std::span<const NodeRef> roots);

// Per output its partial by each of the inputs (leaves), as more nodes of the graph: vertices of the graph of local partials
// eliminated one by one, the one with the fewest products first.
std::vector<std::vector<NodeRef>> partials(Graph& g, std::span<const NodeRef> outputs, std::span<const NodeRef> inputs);

}  // namespace vams::be
