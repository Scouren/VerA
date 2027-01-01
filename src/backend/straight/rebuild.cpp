// A graph made again in another one, with other unknowns (walk.h).
#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>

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

// The pair of factors that most products have becomes a node of its own, and so on until no two products share a pair (Breuer,
// Generation of optimal code for expressions via factorization, 1969). What is left of a product is multiplied in the order in which
// its factors are there.
class Sharing {
 public:
  Sharing(Graph& graph, std::span<const NodeRef> outputs) : g(graph), roots(outputs), count(graph.size()) {}

  std::vector<NodeRef> run() {
    read();
    for (NodeRef n : body)
      if (isProduct(n) && !within[n]) take(n);
    for (uint32_t p = 0; p < products.size(); ++p) enter(p, 1);
    for (;;) {
      const auto most = std::ranges::max_element(pairs, {}, [](const auto& p) { return p.second; });
      if (most == pairs.end() || most->second < 2) break;
      const Pair pair = most->first;
      const auto name = static_cast<NodeRef>(count + pairOf.size());
      pairOf.push_back(pair);
      for (uint32_t p = 0; p < products.size(); ++p) {
        std::vector<NodeRef>& f = products[p].factors;
        if (!has(f, pair) || !counts(products[p])) continue;
        enter(p, -1);
        f.erase(std::ranges::find(f, pair.first)), f.erase(std::ranges::find(f, pair.second));
        f.push_back(name);  // (the largest: in order)
        enter(p, 1);
      }
    }
    return again();
  }

 private:
  using Pair = std::pair<NodeRef, NodeRef>;
  struct Product {
    std::vector<NodeRef> factors;  // in order; from `count` on: a pair
    bool fused;                    // a sum takes the last multiplication in
  };

  bool isProduct(NodeRef n) const { return g[n].op == AOp::Mul && g[n].leaf == Leaf::None && !g[n].uniform; }
  // What a point computes, operands first; which products are factors of one other, and which a sum takes in (StraightKernel::fused).
  void read() {
    std::vector<uint8_t> seen(count, 0);
    std::vector<uint32_t> uses(count, 0);
    std::vector<NodeRef> work(roots.begin(), roots.end());
    for (NodeRef n : work) ++uses[n];
    while (!work.empty()) {
      const NodeRef n = work.back();
      work.pop_back();
      if (seen[n] || g[n].uniform || g[n].leaf != Leaf::None) continue;
      seen[n] = 1, body.push_back(n);
      for (NodeRef o : {g[n].a, g[n].b, g[n].c})
        if (o != kNone32) ++uses[o], work.push_back(o);
    }
    std::ranges::sort(body);
    within.assign(count, 0), fused.assign(count, 0);
    for (NodeRef n : body) {
      if (isProduct(n))
        for (NodeRef o : {g[n].a, g[n].b}) within[o] = isProduct(o) && uses[o] == 1;
      if (g[n].op == AOp::Add || g[n].op == AOp::Sub)
        for (NodeRef o : {g[n].b, g[n].a})
          if (isProduct(o) && uses[o] == 1) {
            fused[o] = 1;
            break;
          }
    }
  }
  void take(NodeRef root) {
    Product p{{}, fused[root] != 0};
    std::vector<NodeRef> work{g[root].a, g[root].b};
    NodeRef card = kNone32;  // numbers of the card are one number
    while (!work.empty()) {
      const NodeRef n = work.back();
      work.pop_back();
      if (within[n])
        work.push_back(g[n].a), work.push_back(g[n].b);
      else if (g[n].uniform && card != kNone32)
        return;
      else
        p.factors.push_back(n), card = g[n].uniform ? n : card;
    }
    std::ranges::sort(p.factors);
    number.emplace(root, static_cast<uint32_t>(products.size()));
    products.push_back(std::move(p));
  }
  // Whether a pair taken out of it is a multiplication less.
  static bool counts(const Product& p) { return p.factors.size() > (p.fused ? 2 : 1); }
  static bool has(const std::vector<NodeRef>& f, const Pair& pair) {
    return pair.first == pair.second
               ? std::ranges::count(f, pair.first) > 1
               : std::ranges::binary_search(f, pair.first) && std::ranges::binary_search(f, pair.second);
  }
  void enter(uint32_t p, int by) {
    if (!counts(products[p])) return;
    const std::vector<NodeRef>& f = products[p].factors;
    std::set<Pair> own;
    for (size_t i = 0; i < f.size(); ++i)
      for (size_t j = i + 1; j < f.size(); ++j) own.emplace(f[i], f[j]);
    for (const Pair& pair : own)
      if ((pairs[pair] += by) == 0) pairs.erase(pair);
  }

  // The nodes made again over the shared pairs.
  std::vector<NodeRef> again() {
    made.resize(count + pairOf.size(), kNone32);
    for (NodeRef n = 0; n < count; ++n) made[n] = n;
    for (NodeRef n : body) {
      const GraphNode d = g[n];
      auto of = [&](NodeRef o) {
        return o == kNone32 ? kNone32 : made[o];
      };
      if (const auto p = number.find(n); p != number.end())
        made[n] = product(products[p->second].factors);
      else if (of(d.a) != d.a || of(d.b) != d.b || of(d.c) != d.c)
        made[n] = d.op == AOp::Mul    ? g.times(of(d.a), of(d.b))
                  : d.op == AOp::Call ? g.call(d.function, of(d.a), of(d.b))
                                      : g.make(d.op, of(d.a), of(d.b), of(d.c), d.type);
    }
    std::vector<NodeRef> out;
    for (NodeRef n : roots) out.push_back(made[n]);
    return out;
  }
  NodeRef factor(NodeRef f) {
    if (made[f] == kNone32) {
      const Pair pair = pairOf[f - count];
      const NodeRef a = factor(pair.first), b = factor(pair.second);
      made[f] = g.times(a, b);
    }
    return made[f];
  }
  NodeRef product(const std::vector<NodeRef>& factors) {
    std::vector<std::pair<uint32_t, NodeRef>> left;
    for (NodeRef f : factors) left.emplace_back(depth(factor(f)), made[f]);
    while (left.size() > 1) {
      std::ranges::sort(left, std::greater<>());
      const NodeRef p = g.times(left[left.size() - 1].second, left[left.size() - 2].second);
      left.resize(left.size() - 2), left.emplace_back(depth(p), p);
    }
    return left[0].second;
  }
  // After how many cycles a value is there, about.
  uint32_t depth(NodeRef n) {
    for (NodeRef k = static_cast<NodeRef>(depths.size()); k <= n; ++k) {
      const GraphNode& d = g[k];
      uint32_t from = 0;
      if (!d.uniform && d.leaf == Leaf::None)
        for (NodeRef o : {d.a, d.b, d.c})
          if (o != kNone32) from = std::max(from, depths[o]);
      const bool none = d.uniform || d.leaf != Leaf::None;
      depths.push_back(from + (none                                                       ? 0
                               : d.op == AOp::Call && d.function != Builtin::Sqrt         ? 50
                               : d.op == AOp::Call                                        ? 20
                               : d.op == AOp::Div                                         ? 13
                               : d.op == AOp::Mul || d.op == AOp::Add || d.op == AOp::Sub ? 3
                                                                                          : 1));
    }
    return depths[n];
  }

  Graph& g;
  std::span<const NodeRef> roots;
  const NodeRef count;
  std::vector<NodeRef> body;
  std::vector<uint8_t> within, fused;
  std::vector<Product> products;
  std::unordered_map<NodeRef, uint32_t> number;  // of a product
  std::map<Pair, int> pairs;                     // how many products have it
  std::vector<Pair> pairOf;
  std::vector<NodeRef> made;
  std::vector<uint32_t> depths;
};

}  // namespace

std::vector<NodeRef> shared(Graph& g, std::span<const NodeRef> roots) {
  return Sharing(g, roots).run();
}

std::vector<NodeRef> rebuilt(const Graph& from, Graph& to, std::span<const NodeRef> roots,
                             std::span<const NodeRef> unknowns, bool thaw) {
  return Rebuild(from, to, unknowns, thaw).run(roots);
}

}  // namespace vams::be
