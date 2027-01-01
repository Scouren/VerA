// The partial derivatives of a graph, by the elimination of vertices (walk.h).
//
// Every node that depends on an input is a vertex, with an edge from each operand that carries the local partial. A vertex v
// that is neither an input nor an output goes by adding, for each edge u -> v and v -> w, the product to the edge u -> w.
// What is left are the edges from the inputs to the outputs: the partials. The order decides how many products there are; the
// vertex with the fewest ways through it goes first, of equals the one nearest to the outputs (Markowitz; Griewank and Walther,
// Evaluating Derivatives, chapter 10).
//
// A straight line computes both arms of a choice, and what the arm not taken makes can be anything: the root of a negative
// number, an exponential too large, partials that multiply past the largest number. A mask of zeros does not get rid of that, for
// 0 times NaN is NaN. So an edge has a condition beside its value: the choices that all ways it stands for have passed. Its value
// counts where that holds and may be anything elsewhere. A product has the conditions of both; a sum keeps those that both terms
// have, and each term is taken under what else it asks for: it is then 0 where neither counts, and what it is multiplied by next
// must be a number there. It is where the source computes the vertex (Graph::places); where that does not follow, the sum keeps
// "one or the other" too. Only at the end does a condition meet the value.
#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <set>

#include "vams/sema/builtins.h"
#include "walk.h"

namespace vams::be {
namespace {

class Elimination {
 public:
  Elimination(Graph& graph, std::span<const NodeRef> outputs, std::span<const NodeRef> inputs)
      : g(graph), y(outputs), x(inputs), count(graph.size()) {}

  std::vector<std::vector<NodeRef>> run() {
    active.assign(count, 0);
    for (NodeRef u : x) active[u] = 2;
    into.resize(count + y.size()), from.resize(count + y.size());
    std::vector<uint8_t> needed(count, 0);
    for (NodeRef v : y) needed[v] = 1;
    // Operands come first: once up for what depends on an input, once down for what an output reads.
    for (NodeRef n = 0; n < count; ++n) {
      if (active[n]) continue;
      for (NodeRef o : {g[n].a, g[n].b, g[n].c})
        if (g[n].leaf == Leaf::None && o != kNone32 && active[o]) active[n] = 1;
    }
    for (NodeRef n = count; n-- > 0;)
      if (needed[n] && active[n] == 1)
        for (NodeRef o : {g[n].a, g[n].b, g[n].c})
          if (o != kNone32) needed[o] = 1;
    for (NodeRef n = 0; n < count; ++n)
      if (needed[n] && active[n] == 1) local(n);
    for (uint32_t k = 0; k < y.size(); ++k)
      if (active[y[k]]) edge(y[k], count + k, g.constant(1.0));
    eliminate(needed);
    std::vector<std::vector<NodeRef>> out(y.size(), std::vector<NodeRef>(x.size(), 0));
    for (uint32_t k = 0; k < y.size(); ++k)
      for (uint32_t u = 0; u < x.size(); ++u)
        if (const auto e = into[count + k].find(x[u]); e != into[count + k].end())
          out[k][u] = under(e->second.when, e->second.value);
    return out;
  }

 private:
  struct Edge {
    NodeRef value;
    Terms when;
  };

  NodeRef node(const Terms& of) {
    NodeRef all = kNone32;
    for (const auto& [truth, is] : of) {
      const NodeRef one = is ? truth : g.make(AOp::LogNot, truth);
      all = all == kNone32 ? one : g.make(AOp::LogAnd, all, one);
    }
    return all;
  }
  NodeRef under(const Terms& when, NodeRef value) {
    return when.empty() ? value : g.select(node(when), value, Graph::zero());
  }

  // The condition of a product; nothing where it can never hold.
  static std::optional<Terms> both(const Terms& a, const Terms& b) {
    Terms all;
    std::ranges::set_union(a, b, std::back_inserter(all));
    for (size_t i = 1; i < all.size(); ++i)
      if (all[i].first == all[i - 1].first) return std::nullopt;
    return all;
  }
  // The value where `when` holds: a choice that it settles is the arm.
  NodeRef given(NodeRef value, const Terms& when) const {
    while (g[value].op == AOp::Select && g[value].leaf == Leaf::None) {
      Terms yes, no;
      g.assume(yes, g[value].a, true), g.assume(no, g[value].a, false);
      const bool is = std::ranges::includes(when, yes);
      if (!is && !std::ranges::includes(when, no)) break;
      value = is ? g[value].b : g[value].c;
    }
    return value;
  }
  // `base`, and where `when` holds the term too: c ? x y + z : z has a fused product, (c ? x y : 0) + z has none.
  NodeRef plus(NodeRef base, const Terms& when, NodeRef term) {
    const NodeRef all = g.add(given(base, when), term);
    return when.empty() ? all : g.select(node(when), all, base);
  }
  // Whether the source computes u wherever it computes v and `when` holds. Then what u is made of can be multiplied by a partial
  // that is 0 there.
  bool computed(uint32_t u, uint32_t v, const Terms& when) const {
    static const std::vector<Terms> everywhere{{}};
    const std::vector<Terms>& at = v < count ? g.places(v) : everywhere;
    return !at.empty() && std::ranges::all_of(at, [&](const Terms& place) {
      Terms holds;
      std::ranges::set_union(place, when, std::back_inserter(holds));
      return std::ranges::any_of(g.places(u), [&](const Terms& own) { return std::ranges::includes(holds, own); });
    });
  }
  // Two partials of v by u.
  Edge sum(uint32_t u, uint32_t v, const Edge& p, const Edge& q) {
    Terms shared, own, other;
    std::ranges::set_intersection(p.when, q.when, std::back_inserter(shared));
    std::ranges::set_difference(p.when, shared, std::back_inserter(own));
    std::ranges::set_difference(q.when, shared, std::back_inserter(other));
    if (own.empty()) return {plus(p.value, other, q.value), std::move(shared)};
    if (other.empty()) return {plus(q.value, own, p.value), std::move(shared)};
    // Two arms of one choice need no sum.
    const auto turn = std::ranges::find_if(
        own, [&](const auto& t_) { return std::ranges::contains(other, std::pair(t_.first, !t_.second)); });
    NodeRef value;
    if (turn != own.end()) {
      Terms rest = own, last = other;
      std::erase(rest, *turn), std::erase(last, std::pair(turn->first, !turn->second));
      const NodeRef one = under(rest, p.value), two = under(last, q.value);
      value = turn->second ? g.select(turn->first, one, two) : g.select(turn->first, two, one);
    } else {
      value = plus(under(other, q.value), own, p.value);
    }
    if (!computed(u, v, shared)) {  // A or (not A and B) is A or B
      if (own.size() == 1) std::erase(other, std::pair(own[0].first, !own[0].second));
      if (other.size() == 1) std::erase(own, std::pair(other[0].first, !other[0].second));
      if (!own.empty() && !other.empty()) g.assume(shared, g.make(AOp::LogOr, node(own), node(other)), true);
    }
    return {value, std::move(shared)};
  }

  void edge(uint32_t u, uint32_t v, Edge partial) {
    if (g.isZero(partial.value)) return;
    const auto at = into[v].find(u);
    if (at == into[v].end())
      into[v].emplace(u, std::move(partial));
    else
      at->second = sum(u, v, at->second, partial);
    from[u].insert(v);
  }
  void edge(uint32_t u, uint32_t v, NodeRef partial) { edge(u, v, Edge{partial, {}}); }

  void local(NodeRef n) {
    const GraphNode d = g[n];
    auto is = [&](NodeRef o) {
      return o != kNone32 && active[o] != 0;
    };
    const NodeRef one = g.constant(1.0), minus = g.constant(-1.0);
    switch (d.op) {
      case AOp::Add:
        if (is(d.a)) edge(d.a, n, one);
        if (is(d.b)) edge(d.b, n, one);
        return;
      case AOp::Sub:
        if (is(d.a)) edge(d.a, n, one);
        if (is(d.b)) edge(d.b, n, minus);
        return;
      case AOp::Neg: return edge(d.a, n, minus);
      case AOp::Mul:
        if (is(d.a)) edge(d.a, n, d.b);
        if (is(d.b)) edge(d.b, n, d.a);
        return;
      case AOp::Div:  // 1 / x
        if (is(d.b)) edge(d.b, n, g.neg(g.mul(n, n)));
        return;
      case AOp::Select:
        for (const bool taken : {true, false})
          if (const NodeRef o = taken ? d.b : d.c; is(o)) {
            Edge arm{one, {}};
            g.assume(arm.when, d.a, taken);
            edge(o, n, std::move(arm));
          }
        return;
      case AOp::Call: return edge(d.a, n, slope(d.function, d.a, n));
      default: return;  // comparisons, logic, rounding: steps
    }
  }
  NodeRef slope(Builtin f, NodeRef a, NodeRef v) {
    const NodeRef one = g.constant(1.0), square = g.mul(v, v);
    switch (f) {
      case Builtin::Exp: return v;
      case Builtin::Ln:
        // Where a power begins, x^p = exp(p ln x) at 0, it is multiplied by the power's 0: a finite number there.
        return g.reciprocal(g.positive(a) ? a : g.select(g.make(AOp::CmpEq, a, 0), one, a));
      case Builtin::Sqrt: {  // at 0 the slope is 0, as in the model (KernelEmitter::endOfDomain): over infinity there
        const NodeRef over = g.positive(a) ? v : g.select(g.make(AOp::CmpEq, v, 0), g.constant(INFINITY), v);
        return g.mul(g.constant(0.5), g.reciprocal(over));
      }
      case Builtin::Abs: return g.select(g.make(AOp::CmpLt, a, 0), g.constant(-1.0), one);
      case Builtin::Tanh: return g.sub(one, square);
      case Builtin::Tan: return g.add(one, square);
      case Builtin::Sin: return g.call(Builtin::Cos, a);
      case Builtin::Cos: return g.neg(g.call(Builtin::Sin, a));
      case Builtin::Atan: return g.reciprocal(g.add(one, g.mul(a, a)));
      case Builtin::Sinh: return g.call(Builtin::Cosh, a);
      case Builtin::Cosh: return g.call(Builtin::Sinh, a);
      case Builtin::Asinh: return g.reciprocal(g.call(Builtin::Sqrt, g.add(one, g.mul(a, a))));
      default: return 0;  // floor, ceil
    }
  }

  // What the elimination of v costs: above all the ways through it, for each of them is a product here or, where an edge is 1 or -1,
  // in what is eliminated next; then the products, and the edges there were none of. (Counted on the 50 shapes of a simulator: 7 %
  // fewer operations in all than with the products first.)
  uint64_t cost(uint32_t v) const {
    auto free = [&](NodeRef p) {
      return g[p].op == AOp::Const && g[p].leaf == Leaf::None && (g[p].value == 1.0 || g[p].value == -1.0);
    };
    uint64_t in = 0, out = 0;
    for (const auto& [u, p] : into[v]) in += !free(p.value);
    for (uint32_t w : from[v]) out += !free(into[w].at(v).value);
    uint64_t fresh = 0;
    for (uint32_t w : from[v])
      for (const auto& [u, p] : into[v]) fresh += !into[w].contains(u);
    return (4 * into[v].size() * from[v].size() + 2 * in * out + fresh) << 32 | (count - v);
  }
  void eliminate(const std::vector<uint8_t>& needed) {
    std::set<std::pair<uint64_t, uint32_t>> order;
    std::vector<uint64_t> costs(count, 0);
    for (NodeRef v = 0; v < count; ++v)
      if (needed[v] && active[v] == 1) order.emplace(costs[v] = cost(v), v);
    while (!order.empty()) {
      const uint32_t v = order.begin()->second;
      order.erase(order.begin());
      const std::map<uint32_t, Edge> in = std::move(into[v]);
      const std::set<uint32_t> out = std::move(from[v]);
      into[v].clear(), from[v].clear();
      for (uint32_t w : out) {
        const Edge q = std::move(into[w].at(v));
        into[w].erase(v);
        for (const auto& [u, p] : in)
          if (auto when = both(p.when, q.when))
            edge(u, w, Edge{g.mul(given(p.value, *when), given(q.value, *when)), std::move(*when)});
      }
      for (const auto& [u, p] : in) from[u].erase(v);
      auto again = [&](uint32_t n) {
        if (n >= count || active[n] != 1 || !order.erase({costs[n], n})) return;
        order.emplace(costs[n] = cost(n), n);
      };
      for (uint32_t w : out) again(w);
      for (const auto& [u, p] : in) again(u);
    }
  }

  Graph& g;
  std::span<const NodeRef> y, x;
  const uint32_t count;
  std::vector<uint8_t> active;                 // 1: depends on an input, 2: is one
  std::vector<std::map<uint32_t, Edge>> into;  // per vertex: where an edge comes from, and its partial
  std::vector<std::set<uint32_t>> from;
};

}  // namespace

std::vector<std::vector<NodeRef>> partials(Graph& g, std::span<const NodeRef> outputs,
                                           std::span<const NodeRef> inputs) {
  return Elimination(g, outputs, inputs).run();
}

}  // namespace vams::be
