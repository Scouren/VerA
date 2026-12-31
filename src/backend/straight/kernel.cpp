// From a module and the cards of a shape to the graph of a kernel (kernel.h).
#include "kernel.h"

#include <algorithm>
#include <format>
#include <numeric>

namespace vams::be {
namespace {

class Maker {
 public:
  explicit Maker(const StraightInput& input) : in(input), nets(static_cast<uint32_t>(in.m.nets.size())) {}

  std::unique_ptr<StraightKernel> make() {
    const auto cards = static_cast<uint32_t>(in.cards.size());
    k = std::make_unique<StraightKernel>(cards, in.own, in.units);
    Graph first(cards, in.own, false);
    Walked w = walk(first, {in.m, in.cards, in.simparams, in.carried});
    merge(w);
    place();
    findReference(w);
    // The same with one leaf a group of nets, against the reference.
    std::vector<NodeRef> roots;
    each(w, [&](NodeRef& n) { roots.push_back(n); });
    std::vector<NodeRef> unknowns(nets, 0);
    Graph merged(cards, in.own, in.units);
    for (uint32_t n = 0; n < nets; ++n)
      if (k->group[n] != kNone32 && k->place[n] != k->reference) unknowns[n] = merged.leaf(Leaf::Unknown, k->place[n]);
    roots = rebuilt(first, merged, roots, unknowns, false);
    uint32_t at = 0;
    each(w, [&](NodeRef& n) { n = roots[at++]; });
    graph = &merged;
    rows(w);
    keepStates(w);
    // The derivatives are made: a value that was held constant for them is the value.
    roots.clear(), at = 0;
    each(w, [&](NodeRef& n) { roots.push_back(n); });
    eachOfKernel([&](NodeRef& n) { roots.push_back(n); });
    for (uint32_t u = 0; u < nets; ++u) unknowns[u] = u < k->unknowns.size() ? k->g.leaf(Leaf::Unknown, u) : 0;
    roots = rebuilt(merged, k->g, roots, unknowns, true);
    each(w, [&](NodeRef& n) { n = roots[at++]; });
    eachOfKernel([&](NodeRef& n) { n = roots[at++]; });
    k->limits = w.limits;
    roots.clear(), at = 0;
    eachOfKernel([&](NodeRef& n) { roots.push_back(n); });
    roots = shared(k->g, roots);
    eachOfKernel([&](NodeRef& n) { n = roots[at++]; });
    return std::move(k);
  }

 private:
  template <class F>
  static void each(Walked& w, F&& f) {
    for (Walked::Branch& b : w.branches) f(b.current), f(b.charge);
    for (NodeRef& n : w.cells) f(n);
    for (auto& site : w.limits)
      for (NodeRef& n : site) f(n);
  }
  template <class F>
  void eachOfKernel(F&& f) {
    for (auto* list : {&k->currents, &k->conductances, &k->charges, &k->capacitances})
      for (StraightKernel::Entry& e : *list) f(e.node);
    for (NodeRef& n : k->accepted) f(n);
  }

  // The nets that the cards short.
  void merge(const Walked& w) {
    std::vector<uint32_t> up(nets + 1);  // the last: ground
    std::iota(up.begin(), up.end(), 0u);
    auto root = [&](uint32_t n) {
      for (n = std::min(n, nets); up[n] != n;) n = up[n];
      return n;
    };
    for (const auto& [a, b] : w.shorts) {
      const uint32_t x = root(a), y = root(b);
      if (x == y) continue;
      if (x == nets || (y != nets && x < y))
        up[y] = x;
      else
        up[x] = y;
    }
    k->group.resize(nets);
    for (uint32_t n = 0; n < nets; ++n) k->group[n] = root(n) == nets ? kNone32 : root(n);
  }
  void place() {
    for (uint32_t n = 0; n < nets; ++n)
      if (k->group[n] == n) k->unknowns.push_back(n);
    if (k->unknowns.size() > 63) throw Refused("more than 63 unknowns", 0);
    for (uint32_t n = 0; n < nets; ++n)
      k->place.push_back(k->group[n] == kNone32
                             ? uint8_t(255)
                             : static_cast<uint8_t>(std::ranges::find(k->unknowns, k->group[n]) - k->unknowns.begin()));
    for (uint32_t n = 0; n < in.terminals; ++n) {
      if (k->group[n] == kNone32) break;
      if (k->group[n] != n) throw Refused("cards that merge two terminals", 0);
      k->terminals = n + 1;
    }
    for (uint32_t n = k->terminals; n < in.terminals; ++n)
      if (k->group[n] != kNone32) throw Refused("cards that hold a terminal at ground before one they do not", 0);
  }

  // The reference's row and column follow from the others' where every branch and every potential that is read is between nodes
  // that float with it.
  void findReference(const Walked& w) {
    if (in.reference == kNone32) return;
    auto group = [&](uint32_t n) {
      return n == kNone32 ? kNone32 : k->group[n];
    };
    std::vector<std::pair<uint32_t, uint32_t>> joined;
    for (const auto& [a, b] : w.probed) joined.emplace_back(group(a), group(b));
    for (const Walked::Branch& b : w.branches)
      if (b.current != 0 || b.charge != 0) joined.emplace_back(group(b.first), group(b.second));
    const uint32_t reference = k->group[in.reference];
    std::vector<uint8_t> with(nets, 0);
    if (reference == kNone32) return;
    with[reference] = 1;
    for (bool more = true; more;) {
      more = false;
      for (const auto& [a, b] : joined) {
        if (a == b) continue;
        if (a == kNone32 || b == kNone32) {
          if (with[a == kNone32 ? b : a]) return;  // it reaches ground: nothing floats
          continue;
        }
        if (with[a] != with[b]) with[a] = with[b] = 1, more = true;
      }
    }
    k->reference = k->place[reference];
    for (uint32_t n = 0; n < nets; ++n)
      if (with[n] && k->group[n] == n) k->floating |= uint64_t(1) << k->place[n];
  }

  void rows(const Walked& w) {
    Graph& g = *graph;
    const uint32_t n = static_cast<uint32_t>(k->unknowns.size());
    const NodeRef m = g.leaf(Leaf::Field, 0);
    std::vector<NodeRef> sums[2] = {std::vector<NodeRef>(n, 0), std::vector<NodeRef>(n, 0)};
    for (const Walked::Branch& b : w.branches)
      for (const auto& [net, minus] : {std::pair(b.first, false), std::pair(b.second, true)}) {
        if (net == kNone32 || k->group[net] == kNone32 ||
            (b.second != kNone32 && k->group[b.first] == k->group[b.second]))
          continue;
        NodeRef& f = sums[0][k->place[net]];
        NodeRef& q = sums[1][k->place[net]];
        f = minus ? g.sub(f, b.current) : g.add(f, b.current);
        q = minus ? g.sub(q, b.charge) : g.add(q, b.charge);
      }
    std::vector<uint8_t> columns;
    std::vector<NodeRef> leaves, outputs;
    for (uint8_t u = 0; u < n; ++u)
      if (u != k->reference) columns.push_back(u), leaves.push_back(g.leaf(Leaf::Unknown, u));
    std::vector<std::pair<bool, uint8_t>> of;  // (reactive, row)
    for (const bool react : {false, true})
      for (uint8_t row = 0; row < n; ++row)
        if (row != k->reference && sums[react][row] != 0)
          of.emplace_back(react, row), outputs.push_back(sums[react][row]);
    const auto slopes = partials(g, outputs, leaves);
    for (uint32_t i = 0; i < of.size(); ++i) {
      const auto [react, row] = of[i];
      (react ? k->charges : k->currents)
          .push_back({row, 0, react ? g.mul(m, outputs[i]) : g.add(g.mul(m, outputs[i]), g.leaf(Leaf::Taint, 0))});
      for (uint32_t c = 0; c < columns.size(); ++c) {
        if (slopes[i][c] == 0) continue;
        (react ? k->capacitances : k->conductances).push_back({row, columns[c], g.mul(m, slopes[i][c])});
      }
    }
  }
  template <class F>
  void below(std::vector<NodeRef> work, F&& f) const {
    const Graph& g = *graph;
    std::vector<uint8_t> seen(g.size(), 0);
    while (!work.empty()) {
      const NodeRef n = work.back();
      work.pop_back();
      if (seen[n]) continue;
      seen[n] = 1;
      f(n);
      if (g[n].leaf == Leaf::None)
        for (NodeRef o : {g[n].a, g[n].b, g[n].c})
          if (o != kNone32) work.push_back(o);
    }
  }

  // The state that the outputs read, and what those values are made of at the next point.
  void keepStates(const Walked& w) {
    std::vector<NodeRef> roots = k->outputs(true);
    for (;;) {
      std::vector<uint32_t> read;
      below(roots, [&](NodeRef n) {
        if ((*graph)[n].leaf == Leaf::State) read.push_back((*graph)[n].a);
      });
      std::ranges::sort(read);
      if (read == k->states) return;
      k->states = read, k->accepted.clear();
      roots = k->outputs(true);
      for (uint32_t s : read) k->accepted.push_back(w.cells[s]), roots.push_back(k->accepted.back());
    }
  }

  const StraightInput& in;
  const uint32_t nets;
  std::unique_ptr<StraightKernel> k;
  Graph* graph = nullptr;  // the one at hand
};

}  // namespace

std::unique_ptr<StraightKernel> makeStraight(const StraightInput& in) {
  return Maker(in).make();
}

std::vector<NodeRef> StraightKernel::outputs(bool reactive) const {
  std::vector<NodeRef> out;
  for (const auto* list : {&currents, &conductances, &charges, &capacitances})
    if (reactive || list == &currents || list == &conductances)
      for (const Entry& e : *list) out.push_back(e.node);
  return out;
}

StraightKernel::Read StraightKernel::read(std::vector<NodeRef> work) const {
  Read r{{}, std::vector<uint32_t>(g.size(), 0)};
  std::vector<uint8_t> seen(g.size(), 0);
  for (NodeRef n : work) ++r.uses[n];
  while (!work.empty()) {
    const NodeRef n = work.back();
    work.pop_back();
    if (seen[n] || g[n].uniform || g[n].leaf != Leaf::None) continue;
    seen[n] = 1, r.body.push_back(n);
    for (NodeRef o : {g[n].a, g[n].b, g[n].c})
      if (o != kNone32) ++r.uses[o], work.push_back(o);
  }
  return r;
}

std::vector<uint8_t> StraightKernel::fused() const {
  std::vector<NodeRef> all = outputs(true);
  all.insert(all.end(), accepted.begin(), accepted.end());
  all.insert(all.end(), limited.begin(), limited.end());
  const Read r = read(std::move(all));
  std::vector<uint8_t> is(g.size(), 0);
  for (NodeRef n : r.body) {
    if (g[n].op != AOp::Add && g[n].op != AOp::Sub) continue;
    for (NodeRef o : {g[n].b, g[n].a})
      if (!g[o].uniform && g[o].op == AOp::Mul && g[o].leaf == Leaf::None && r.uses[o] == 1) {
        is[o] = 1;
        break;
      }
  }
  return is;
}

StraightKernel::Count StraightKernel::count(bool reactive) const {
  Count c;
  const std::vector<uint8_t> within = fused();
  for (NodeRef n : read(outputs(reactive)).body) switch (g[n].op) {
      case AOp::Add:
      case AOp::Sub: ++(within[g[n].a] || within[g[n].b] ? c.fused : c.sums); break;
      case AOp::Mul: c.products += !within[n]; break;
      case AOp::Neg: ++c.sums; break;
      case AOp::Div: ++c.divisions; break;
      case AOp::Select: ++c.selects; break;
      case AOp::Call:
        ++(g[n].function == Builtin::Exp    ? c.exponentials
           : g[n].function == Builtin::Ln   ? c.logarithms
           : g[n].function == Builtin::Sqrt ? c.roots
                                            : c.others);
        break;
      default: ++c.conditions; break;
    }
  return c;
}

std::string StraightKernel::Count::text() const {
  return std::format(
      "{} operations: {} sums, {} products, {} fused, {} divisions, {} roots, {} exponentials, {} logarithms, {} other "
      "functions, "
      "{} selects, {} conditions",
      all(), sums, products, fused, divisions, roots, exponentials, logarithms, others, selects, conditions);
}

}  // namespace vams::be
