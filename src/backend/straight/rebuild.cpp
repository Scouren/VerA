// A graph made again in another one, with other unknowns (walk.h).
#include <algorithm>

#include "vams/sema/builtins.h"
#include "walk.h"

namespace vams::be {
namespace {

class Rebuild {
 public:
  Rebuild(const Graph& source, Graph& target, std::span<const NodeRef> unknowns_, bool thaw_)
      : from(source),
        to(target),
        unknowns(unknowns_),
        thaw(thaw_),
        made(source.size(), kNone32),
        open(source.size(), 0),
        loose(source.size(), 0) {}

  std::vector<NodeRef> run(std::span<const NodeRef> roots) {
    for (const Graph::Check& c : from.checks()) to.check(make(c.node), c.truth, c.value, c.origin);
    std::vector<NodeRef> out;
    for (NodeRef n : roots) out.push_back(make(n));
    return out;
  }

 private:
  NodeRef make(NodeRef root) {
    std::vector<NodeRef> work{root};
    while (!work.empty()) {
      const NodeRef n = work.back();
      const GraphNode& d = from[n];
      bool ready = true;
      auto wants = [&](NodeRef o) {
        if (o != kNone32 && made[o] == kNone32) work.push_back(o), ready = false;
      };
      if (made[n] == kNone32 && d.leaf == Leaf::None) {
        for (NodeRef o : {d.a, d.b, d.c}) wants(o);
        // (Nets that are one now can make a value an operand of the choice it is computed under.)
        open[n] = 1;
        for (const Terms& place : from.places(n))
          for (const auto& [truth, is] : place)
            if (open[truth] && made[truth] == kNone32)
              loose[n] = 1;
            else
              wants(truth);
      }
      if (!ready) continue;
      work.pop_back();
      if (made[n] != kNone32) continue;
      if (from.places(n).empty() || loose[n]) {
        made[n] = one(n, d), to.forget(made[n]);
        continue;
      }
      for (const Terms& place : from.places(n)) {
        to.within.clear();
        for (const auto& [truth, is] : place) to.assume(to.within, made[truth], is);
        made[n] = one(n, d);
      }
      to.within.clear();
    }
    return made[root];
  }

  NodeRef one(NodeRef n, const GraphNode& d) {
    auto of = [&](NodeRef o) {
      return o == kNone32 ? kNone32 : made[o];
    };
    switch (d.leaf) {
      case Leaf::None: break;
      case Leaf::Unknown: return unknowns[d.a];
      case Leaf::State:
      case Leaf::Field:
      case Leaf::Iterate:
      case Leaf::Before:
      case Leaf::Taint: return to.leaf(d.leaf, d.a);
      default: return to.cardLeaf(d.leaf, d.a, from.values(n));
    }
    const NodeRef a = of(d.a), b = of(d.b);
    switch (d.op) {
      case AOp::Const: return to.constant(d.value);
      case AOp::Cvt: return thaw ? a : to.frozen(a);
      case AOp::Call: return to.call(d.function, a, b);
      case AOp::CallN: return to.callN(d.function, a, b);
      default: return to.make(d.op, a, b, of(d.c), d.type);
    }
  }

  const Graph& from;
  Graph& to;
  std::span<const NodeRef> unknowns;
  const bool thaw;
  std::vector<NodeRef> made;
  std::vector<uint8_t> open, loose;  // on the way to being made; where it is computed is not known
};

}  // namespace

std::vector<NodeRef> rebuilt(const Graph& from, Graph& to, std::span<const NodeRef> roots,
                             std::span<const NodeRef> unknowns, bool thaw) {
  return Rebuild(from, to, unknowns, thaw).run(roots);
}

}  // namespace vams::be
