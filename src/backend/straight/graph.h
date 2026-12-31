// A device's evaluation as one graph of expressions, for the cards of a shape (docs/core.md, "Kernels by shape").
//
// A node is an operation of the IR (AOp) on earlier nodes; equal ones are one. What follows from the card alone (`uniform`)
// carries its value on every card of the shape: a kernel reads it from its table, and `admit` computes it anew. Building a
// node folds it: products with 0 and 1, one reciprocal a divisor, a chain of card values as one value. That is not IEEE
// (0 times infinity is 0 here): a kernel is held to the model by a tolerance.
//
// The values stand for the shape's own cards and behind them for neighbours, cards with the same numbers a little aside: a value that
// is 0 or 1 on the shape's cards alone is so by chance (0.5 * (1 + (c / l)^e) with l = c), and stays a number.
//
// What the graph takes from the cards is written down as a check: a decision they agree on, and with `units` a value that is
// 0, 1 or -1 on all of them.
#pragma once
#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/ir/amir.h"

namespace vams::be {

// What has no straight line: `what` and its place in the source.
struct Refused : std::runtime_error {
  uint32_t origin;
  Refused(const std::string& what, uint32_t at) : std::runtime_error(what), origin(at) {}
};

using NodeRef = uint32_t;

// The leaves. Of the card: its parameters, their given flags, the temperature, what $simparam reads. Of the point: the unknowns
// against the reference, the held state, the fields.
// `limit` has two points: Iterate and Before are their unknowns as they are, and its other leaves are those of the point before.
// Taint is 0, or no number where an unknown is none: the exponential makes a number of that, and no solve may take such a current.
enum class Leaf : uint8_t { None, Param, Given, Temperature, Simparam, Unknown, State, Field, Iterate, Before, Taint };

struct GraphNode {
  AOp op = AOp::Const;
  Leaf leaf = Leaf::None;  // then `a` is its number
  Builtin function{};      // of a Call
  Type type = Type::Real;  // of the operands
  bool uniform = false;
  bool boolean = false;  // a comparison or a logic operation: true or false
  NodeRef a = kNone32, b = kNone32, c = kNone32;
  double value = 0.0;        // of a constant
  uint32_t cards = kNone32;  // uniform: where its values stand
};

// Choices of the bias that hold together, in order: a truth and which way it goes.
using Terms = std::vector<std::pair<NodeRef, bool>>;

class Graph {
 public:
  // `own`: how many of the cards are the shape's.
  Graph(uint32_t numCards, uint32_t own, bool foldUnits) : cards_(numCards), own_(own), units_(foldUnits) {
    constant(0.0);
  }

  const GraphNode& operator[](NodeRef n) const { return nodes_[n]; }
  uint32_t size() const { return static_cast<uint32_t>(nodes_.size()); }
  static constexpr NodeRef zero() { return 0; }
  bool isZero(NodeRef n) const { return n == 0; }
  bool known(NodeRef n) const { return nodes_[n].op == AOp::Const && nodes_[n].leaf == Leaf::None; }  // a constant
  bool positive(NodeRef n, int deep = 6) const;  // over 0 for all points and cards, as far as its form tells

  NodeRef constant(double v);
  NodeRef cardLeaf(Leaf kind, uint32_t index, const std::vector<double>& values);
  NodeRef leaf(Leaf kind, uint32_t index);
  // The operation `op` of the IR on operands of type `type`; `origin` for a refusal.
  NodeRef make(AOp op, NodeRef a, NodeRef b = kNone32, NodeRef c = kNone32, Type type = Type::Real);
  NodeRef call(Builtin f, NodeRef a, NodeRef b = kNone32);
  NodeRef callN(Builtin f, NodeRef a, NodeRef b);  // a function of class MathN
  NodeRef frozen(NodeRef a);                       // the value of a, a constant for derivatives (`ddx`)

  NodeRef add(NodeRef a, NodeRef b) { return make(AOp::Add, a, b); }
  NodeRef sub(NodeRef a, NodeRef b) { return make(AOp::Sub, a, b); }
  NodeRef mul(NodeRef a, NodeRef b) { return make(AOp::Mul, a, b); }
  // A product as it stands: `mul` brings a chain of them into its own order.
  NodeRef times(NodeRef a, NodeRef b) {
    GraphNode n;
    n.op = AOp::Mul, n.a = std::min(a, b), n.b = std::max(a, b);
    return add_(n);
  }
  NodeRef neg(NodeRef a) { return make(AOp::Neg, a); }
  NodeRef reciprocal(NodeRef a) { return make(AOp::Div, constant(1.0), a); }
  NodeRef select(NodeRef c, NodeRef a, NodeRef b) { return make(AOp::Select, c, a, b); }
  NodeRef truth(NodeRef a) { return nodes_[a].boolean ? a : make(AOp::CmpNe, a, zero()); }

  // Where the source computes a node: nodes made while `within` is set are computed under those choices. Elsewhere a value may be
  // anything. More than one entry: the source computes it in each of these places. None: nobody says where.
  Terms within;
  const std::vector<Terms>& places(NodeRef n) const { return places_[n]; }
  void forget(NodeRef n) { places_[n].clear(); }
  // Adds to `to` what it means that `truth` is so.
  void assume(Terms& to, NodeRef truth, bool is) const;

  // The cards' common answer to `condition`, written down as a check; nothing: it depends on the point, or the cards differ.
  std::optional<bool> decided(NodeRef condition, uint32_t origin);
  // A whole number that all cards have there (an index, a count).
  int64_t wholeNumber(NodeRef n, uint32_t origin, const char* what);

  std::vector<double> values(NodeRef n) const {
    std::vector<double> v;
    for (uint32_t k = 0; k < cards_; ++k) v.push_back(on(n, k));
    return v;
  }
  bool finite(NodeRef n) const;  // on the shape's cards
  double on(NodeRef n, uint32_t card) const {
    return nodes_[n].op == AOp::Const && nodes_[n].leaf == Leaf::None ? nodes_[n].value
                                                                      : values_[nodes_[n].cards + card];
  }
  struct Check {
    NodeRef node;
    bool truth;    // compare whether it is true (not 0), else its value
    double value;  // 1 or 0 for a truth
    uint32_t origin = 0;
  };
  const std::vector<Check>& checks() const { return checks_; }
  void check(NodeRef node, bool truth, double value, uint32_t origin);

 private:
  struct Key {
    uint64_t a, b, c;
    bool operator==(const Key&) const = default;
  };
  struct Hash {
    size_t operator()(const Key& k) const {
      return ((k.a * 0x9e3779b97f4a7c15ull ^ k.b) * 0xd6e8feb86659fd93ull ^ k.c) * 0x9e3779b97f4a7c15ull >> 7;
    }
  };
  NodeRef add_(GraphNode n);  // an equal node, or a new one
  static void addPlace(std::vector<Terms>& to, Terms place);
  NodeRef withValues(NodeRef n, const std::vector<double>& values);
  bool isConst(NodeRef n, double v) const { return known(n) && nodes_[n].value == v; }
  bool isOnAll(NodeRef n, double v, uint32_t cards);  // it is v, by its form or on the first `cards`: then with a check
  bool isUnit(NodeRef n, double v) { return known(n) || units_ ? isOnAll(n, v, cards_) : false; }
  NodeRef simplified(AOp op, NodeRef a, NodeRef b, NodeRef c);
  NodeRef sum(NodeRef a, NodeRef b);
  NodeRef product(NodeRef a, NodeRef b);
  NodeRef underMask(NodeRef a, NodeRef b);
  NodeRef choice(NodeRef c, NodeRef a, NodeRef b);
  NodeRef power(NodeRef a, NodeRef b);
  // Whether n is select(c, value, 0) or select(c, 0, value). `ofCard`: one that the card chooses: beside the bias that is a number like
  // another, and what chose it no decision.
  bool masked(NodeRef n, NodeRef& c, NodeRef& value, bool& whenTrue, bool ofCard = false) const;

  uint32_t cards_, own_;
  bool units_;
  std::vector<GraphNode> nodes_;
  std::vector<std::vector<Terms>> places_;  // per node
  std::vector<double> values_;
  std::unordered_map<Key, NodeRef, Hash> index_;
  std::vector<Check> checks_;
  std::map<std::pair<NodeRef, bool>, uint32_t> checked_;  // by the node and whether its truth or its value is asked
};

}  // namespace vams::be
