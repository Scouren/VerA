// The nodes of a straight-line kernel and their folding (graph.h).
#include "graph.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <optional>

#include "vams/sema/builtins.h"

namespace vams::be {

namespace {
bool isComparison(AOp op) {
  return op == AOp::CmpLt || op == AOp::CmpLe || op == AOp::CmpGt || op == AOp::CmpGe || op == AOp::CmpEq ||
         op == AOp::CmpNe;
}
bool isLogic(AOp op) {
  return op == AOp::LogAnd || op == AOp::LogOr || op == AOp::LogNot;
}
}  // namespace

NodeRef Graph::constant(double v) {
  if (v == 0.0) v = 0.0;  // (no -0)
  GraphNode n;
  n.uniform = true, n.value = v;
  return add_(n);
}

NodeRef Graph::cardLeaf(Leaf kind, uint32_t number, const std::vector<double>& values) {
  GraphNode n;
  n.leaf = kind, n.a = number, n.uniform = true;
  return withValues(add_(n), values);
}

NodeRef Graph::withValues(NodeRef n, const std::vector<double>& values) {
  if (nodes_[n].cards == kNone32) {
    nodes_[n].cards = static_cast<uint32_t>(values_.size());
    values_.insert(values_.end(), values.begin(), values.end());
  }
  return n;
}

NodeRef Graph::leaf(Leaf kind, uint32_t number) {
  GraphNode n;
  n.leaf = kind, n.a = number;
  return add_(n);
}

NodeRef Graph::add_(GraphNode n) {
  const Key key{uint64_t(n.op) | uint64_t(n.leaf) << 8 | uint64_t(n.type) << 12 | uint64_t(n.function) << 16,
                uint64_t(n.a) << 32 | n.b, uint64_t(n.c) << 32 ^ std::bit_cast<uint64_t>(n.value)};
  const auto [at, fresh] = index_.try_emplace(key, static_cast<NodeRef>(nodes_.size()));
  if (fresh) nodes_.push_back(n), places_.emplace_back();
  std::vector<Terms>& places = places_[at->second];
  if (n.uniform || n.leaf != Leaf::None) {
    if (fresh) places.emplace_back();
  } else if (fresh || !places.empty()) {
    addPlace(places, within);
    if (places.size() > 8) places.clear();
  }
  return at->second;
}

// Keeps the places apart from each other: none within another, and both ways of a choice are no choice.
void Graph::addPlace(std::vector<Terms>& to, Terms place) {
  for (bool more = true; more;) {
    more = false;
    for (size_t i = 0; i < to.size(); ++i) {
      if (std::ranges::includes(place, to[i])) return;
      Terms own, other;
      std::ranges::set_difference(place, to[i], std::back_inserter(own));
      std::ranges::set_difference(to[i], place, std::back_inserter(other));
      const bool halves = own.size() == 1 && other.size() == 1 && own[0].first == other[0].first;
      if (halves) std::erase(place, own[0]);
      if (!halves && !other.empty() && !own.empty()) continue;
      to.erase(to.begin() + static_cast<std::ptrdiff_t>(i));
      more = true;
      break;
    }
  }
  to.push_back(std::move(place));
}

void Graph::assume(Terms& to, NodeRef truth, bool is) const {
  const GraphNode& d = nodes_[truth];
  if (known(truth)) return;
  if (d.op == AOp::LogNot) return assume(to, d.a, !is);
  if (!d.uniform && d.op == (is ? AOp::LogAnd : AOp::LogOr)) return assume(to, d.a, is), assume(to, d.b, is);
  const auto at = std::ranges::lower_bound(to, std::pair(truth, is));
  if (at == to.end() || *at != std::pair(truth, is)) to.insert(at, {truth, is});
}

NodeRef Graph::frozen(NodeRef a) {
  if (nodes_[a].uniform) return a;
  GraphNode n;
  n.op = AOp::Cvt, n.a = a;
  return add_(n);
}

void Graph::check(NodeRef node, bool truth, double value, uint32_t origin) {
  if (known(node)) return;
  if (checked_.try_emplace({node, truth}, static_cast<uint32_t>(checks_.size())).second)
    checks_.push_back({node, truth, value, origin});
}

bool Graph::finite(NodeRef n) const {
  for (uint32_t k = 0; k < own_; ++k)
    if (!std::isfinite(on(n, k))) return false;
  return true;
}

bool Graph::isOnAll(NodeRef n, double v, uint32_t cards) {
  if (known(n)) return nodes_[n].value == v;
  if (!nodes_[n].uniform) return false;
  for (uint32_t k = 0; k < cards; ++k)
    if (!(on(n, k) == v)) return false;
  check(n, nodes_[n].boolean, v, 0);
  return true;
}

std::optional<bool> Graph::decided(NodeRef condition, uint32_t origin) {
  const GraphNode& n = nodes_[condition];
  if (!n.uniform) return std::nullopt;
  const bool is = on(condition, 0) != 0.0;
  for (uint32_t k = 1; k < own_; ++k)
    if ((on(condition, k) != 0.0) != is) return std::nullopt;
  check(condition, true, is ? 1.0 : 0.0, origin);
  return is;
}

int64_t Graph::wholeNumber(NodeRef n, uint32_t origin, const char* what) {
  if (!nodes_[n].uniform) throw Refused(std::string(what) + " that depends on the bias", origin);
  const double v = on(n, 0);
  for (uint32_t k = 1; k < own_; ++k)
    if (on(n, k) != v) throw Refused(std::string(what) + " that differs between the cards of the shape", origin);
  check(n, false, v, origin);
  return static_cast<int64_t>(v);
}

bool Graph::positive(NodeRef n, int deep) const {
  const GraphNode& d = nodes_[n];
  if (known(n)) return d.value > 0.0;
  if (d.leaf != Leaf::None || deep == 0) return false;
  auto is = [&](NodeRef o) {
    return positive(o, deep - 1);
  };
  auto notNegative = [&](NodeRef o) {
    const GraphNode& x = nodes_[o];
    return is(o) || o == 0 || (x.op == AOp::Mul && x.a == x.b) ||
           (x.op == AOp::Call && (x.function == Builtin::Sqrt || x.function == Builtin::Abs));
  };
  switch (d.op) {
    case AOp::Add: return (is(d.a) && notNegative(d.b)) || (is(d.b) && notNegative(d.a));
    case AOp::Mul:
    case AOp::Div: return is(d.a) && is(d.b);
    case AOp::Select: return is(d.b) && is(d.c);
    case AOp::Call: return d.function == Builtin::Exp || (d.function == Builtin::Sqrt && is(d.a));
    default: return false;
  }
}

// ---- operations -------------------------------------------------------------------------------
NodeRef Graph::make(AOp op, NodeRef a, NodeRef b, NodeRef c, Type type) {
  if (op == AOp::Select && b == c) return b;
  const bool uniform = nodes_[a].uniform && (b == kNone32 || nodes_[b].uniform) && (c == kNone32 || nodes_[c].uniform);
  if (uniform) {
    std::vector<double> v(cards_);
    for (uint32_t k = 0; k < cards_; ++k)
      v[k] = op == AOp::Select ? (on(a, k) != 0.0 ? on(b, k) : on(c, k))
                               : evalArith(op, type, on(a, k), b == kNone32 ? 0.0 : on(b, k));
    if (known(a) && (b == kNone32 || known(b)) && (c == kNone32 || known(c))) return constant(v[0]);
    if (NodeRef m; op == AOp::Mul && (m = underMask(a, b)) != kNone32) return m;
    // (what the card computes stays as the model writes it, but for what costs nothing to see)
    if (op == AOp::Mul && (isConst(a, 0.0) || isConst(b, 0.0))) return zero();
    if ((op == AOp::Mul || op == AOp::Div) && isConst(b, 1.0)) return a;
    if (op == AOp::Mul && isConst(a, 1.0)) return b;
    if ((op == AOp::Add || op == AOp::Sub) && isConst(b, 0.0)) return a;
    if (op == AOp::Add && isConst(a, 0.0)) return b;
    GraphNode n;
    n.op = op, n.a = a, n.b = b, n.c = c, n.type = type, n.uniform = true, n.boolean = isComparison(op) || isLogic(op);
    return withValues(add_(n), v);
  }
  if (op == AOp::Mod || op == AOp::BitAnd || op == AOp::BitOr || op == AOp::BitXor || op == AOp::BitNot ||
      type == Type::Long || (type == Type::Integer && (op == AOp::Div || op == AOp::Pow)))  // (they drop a fraction)
    throw Refused("integer arithmetic on what depends on the bias", 0);
  return simplified(op, a, b, c);
}

NodeRef Graph::simplified(AOp op, NodeRef a, NodeRef b, NodeRef c) {
  auto plain = [&](NodeRef x, NodeRef y = kNone32, NodeRef z = kNone32) {
    GraphNode n;
    n.op = op, n.a = x, n.b = y, n.c = z, n.boolean = isComparison(op) || isLogic(op);
    return add_(n);
  };
  // A truth used as a number is 1 or 0.
  auto number = [&](NodeRef x) {
    return x != kNone32 && nodes_[x].boolean ? choice(x, constant(1.0), zero()) : x;
  };
  if (!isLogic(op) && op != AOp::Select && !(op == AOp::CmpNe && isConst(b, 0.0))) a = number(a), b = number(b);
  switch (op) {
    case AOp::IntToReal: return a;
    case AOp::Add: return sum(a, b);
    case AOp::Sub: return sum(a, neg(b));
    case AOp::Mul: return product(a, b);
    case AOp::Div:
      if (isUnit(a, 0.0)) return zero();
      if (isUnit(b, 1.0)) return a;
      if (nodes_[b].uniform) return product(a, make(AOp::Div, constant(1.0), b));
      if (nodes_[b].op == AOp::Neg) return neg(make(AOp::Div, a, nodes_[b].a));
      if (!isConst(a, 1.0)) return product(a, reciprocal(b));
      if (nodes_[b].op == AOp::Div) return nodes_[b].b;  // 1 / (1 / x)
      return plain(a, b);
    case AOp::Neg: {
      if (nodes_[a].op == AOp::Neg) return nodes_[a].a;
      NodeRef m, v;
      bool whenTrue;
      if (masked(a, m, v, whenTrue)) return whenTrue ? choice(m, neg(v), zero()) : choice(m, zero(), neg(v));
      return plain(a);
    }
    case AOp::Pow: return power(a, b);
    case AOp::Select: return choice(truth(a), b, c);
    case AOp::LogNot: {
      a = truth(a);
      return nodes_[a].op == AOp::LogNot ? nodes_[a].a : plain(a);
    }
    case AOp::LogAnd:
    case AOp::LogOr: {
      a = truth(a), b = truth(b);
      const double settles = op == AOp::LogOr ? 1.0 : 0.0;  // the value of one side that decides
      if (const auto is = decided(a, 0)) return *is == (settles != 0.0) ? constant(settles) : b;
      if (const auto is = decided(b, 0)) return *is == (settles != 0.0) ? constant(settles) : a;
      return a == b ? a : plain(std::min(a, b), std::max(a, b));
    }
    case AOp::CmpNe:
      if (isConst(b, 0.0) && nodes_[a].boolean) return a;
      return plain(a, b);
    case AOp::CmpEq:
      if (isConst(b, 0.0) && nodes_[a].boolean) return make(AOp::LogNot, a);
      return plain(a, b);
    case AOp::CmpLt:
    case AOp::CmpLe:
    case AOp::CmpGt:
    case AOp::CmpGe: return plain(a, b);
    case AOp::RealToInt: return plain(a);
    default: throw Refused("`" + std::string(kAmirOps[idx(op)].mnemonic) + "` on what depends on the bias", 0);
  }
}

bool Graph::masked(NodeRef n, NodeRef& c, NodeRef& value, bool& whenTrue, bool ofCard) const {
  const GraphNode& s = nodes_[n];
  if (s.op != AOp::Select || s.uniform != ofCard || (s.b != 0 && s.c != 0)) return false;
  whenTrue = s.c == 0;
  c = s.a, value = whenTrue ? s.b : s.c;
  return true;
}

NodeRef Graph::sum(NodeRef a, NodeRef b) {
  if (isUnit(a, 0.0)) return b;
  if (isUnit(b, 0.0)) return a;
  if (nodes_[a].op == AOp::Neg && nodes_[a].a == b) return zero();
  if (nodes_[b].op == AOp::Neg && nodes_[b].a == a) return zero();
  NodeRef c, d, v, w;
  bool t, u;
  // Two sides of one choice, or two terms of one side.
  if (masked(a, c, v, t) && masked(b, d, w, u) && c == d)
    return t == u ? (t ? choice(c, make(AOp::Add, v, w), zero()) : choice(c, zero(), make(AOp::Add, v, w)))
                  : (t ? choice(c, v, w) : choice(c, w, v));
  GraphNode n;
  if (nodes_[a].op == AOp::Neg && nodes_[b].op == AOp::Neg) return neg(make(AOp::Add, nodes_[a].a, nodes_[b].a));
  if (nodes_[b].op == AOp::Neg)
    n.op = AOp::Sub, n.a = a, n.b = nodes_[b].a;
  else if (nodes_[a].op == AOp::Neg)
    n.op = AOp::Sub, n.a = b, n.b = nodes_[a].a;
  else
    n.op = AOp::Add, n.a = std::min(a, b), n.b = std::max(a, b);
  return add_(n);
}

// A product whose one side is a value under a mask: the mask stays outside, so that what the arm not taken computes meets no zero
// (infinity times 0 is NaN). kNone32: neither is one.
NodeRef Graph::underMask(NodeRef a, NodeRef b) {
  NodeRef c, v;
  bool whenTrue;
  for (const auto& [x, y] : {std::pair(a, b), std::pair(b, a)})
    if (masked(x, c, v, whenTrue, nodes_[a].uniform && nodes_[b].uniform)) {
      const NodeRef p = make(AOp::Mul, v, y);
      return whenTrue ? make(AOp::Select, c, p, zero()) : make(AOp::Select, c, zero(), p);
    }
  return kNone32;
}

NodeRef Graph::product(NodeRef a, NodeRef b) {
  if (isUnit(a, 0.0) || isUnit(b, 0.0)) return zero();
  if (isUnit(a, 1.0)) return b;
  if (isUnit(b, 1.0)) return a;
  if (isUnit(a, -1.0)) return neg(b);
  if (isUnit(b, -1.0)) return neg(a);
  if (nodes_[a].op == AOp::Neg && !nodes_[a].uniform) return neg(make(AOp::Mul, nodes_[a].a, b));
  if (nodes_[b].op == AOp::Neg && !nodes_[b].uniform) return neg(make(AOp::Mul, a, nodes_[b].a));
  if (const NodeRef m = underMask(a, b); m != kNone32) return m;
  // A chain of card values is one.
  if (nodes_[b].uniform) std::swap(a, b);
  if (nodes_[a].uniform && nodes_[b].op == AOp::Mul && nodes_[nodes_[b].a].uniform)
    return make(AOp::Mul, make(AOp::Mul, a, nodes_[b].a), nodes_[b].b);
  if (!nodes_[a].uniform && nodes_[b].op == AOp::Mul && nodes_[nodes_[b].a].uniform)
    return make(AOp::Mul, nodes_[b].a, make(AOp::Mul, a, nodes_[b].b));
  if (!nodes_[a].uniform && nodes_[a].op == AOp::Mul && nodes_[nodes_[a].a].uniform)
    return make(AOp::Mul, nodes_[a].a, make(AOp::Mul, nodes_[a].b, b));
  // x * (1 / x)
  if ((nodes_[b].op == AOp::Div && nodes_[b].b == a) || (nodes_[a].op == AOp::Div && nodes_[a].b == b))
    return constant(1.0);
  GraphNode n;
  n.op = AOp::Mul;
  n.a = nodes_[a].uniform ? a : std::min(a, b), n.b = nodes_[a].uniform ? b : std::max(a, b);
  return add_(n);
}

NodeRef Graph::choice(NodeRef c, NodeRef a, NodeRef b) {
  if (const auto is = decided(c, 0)) return *is ? a : b;
  if (a == b) return a;
  if (nodes_[c].op == AOp::LogNot) return choice(nodes_[c].a, b, a);
  if (nodes_[a].op == AOp::Select && nodes_[a].a == c) a = nodes_[a].b;
  if (nodes_[b].op == AOp::Select && nodes_[b].a == c) b = nodes_[b].c;
  if (a == b) return a;
  // A choice between truths is one.
  if (nodes_[a].boolean || nodes_[b].boolean) {
    auto truthful = [&](NodeRef x) {
      return nodes_[x].boolean || isConst(x, 0.0) || isConst(x, 1.0);
    };
    if (truthful(a) && truthful(b))
      return make(AOp::LogOr, make(AOp::LogAnd, c, a), make(AOp::LogAnd, make(AOp::LogNot, c), b));
    if (nodes_[a].boolean) a = choice(a, constant(1.0), zero());
    if (nodes_[b].boolean) b = choice(b, constant(1.0), zero());
  }
  GraphNode n;
  n.op = AOp::Select, n.a = c, n.b = a, n.c = b;
  return add_(n);
}

// Small whole and half powers as products and roots, any other as exp(b log a). Which it is counts as a decision of the card, for
// it decides what is computed: a grading of 0.5 is a root for an exponential and a logarithm.
NodeRef Graph::power(NodeRef a, NodeRef b) {
  for (const double p : {0.0, 1.0, 2.0, 3.0, 4.0, 0.5, 1.5, -0.5, -1.0, -2.0}) {
    if (!isOnAll(b, p, own_)) continue;
    const double size = std::fabs(p);
    NodeRef v = constant(1.0);
    for (int k = 0; k < static_cast<int>(size); ++k) v = make(AOp::Mul, v, a);
    if (size != std::floor(size)) v = make(AOp::Mul, v, call(Builtin::Sqrt, a));
    return p < 0.0 ? reciprocal(v) : v;
  }
  auto plain = [&](NodeRef of) {
    return call(Builtin::Exp, make(AOp::Mul, b, call(Builtin::Ln, of)));
  };
  if (!nodes_[b].uniform || positive(a)) return plain(a);
  // Below 0 a power is a number where the card's exponent is whole: then with its sign. Where it is on none of the cards, that is
  // written down.
  const auto whole = decided(make(AOp::CmpEq, call(Builtin::Floor, b), b), 0);
  if (whole && !*whole) return plain(a);
  return make(AOp::Mul, choice(make(AOp::CmpLt, a, zero()), make(AOp::Pow, constant(-1.0), b), constant(1.0)),
              plain(call(Builtin::Abs, a)));
}

NodeRef Graph::callN(Builtin f, NodeRef a, NodeRef b) {
  if (!nodes_[a].uniform || (b != kNone32 && !nodes_[b].uniform)) return call(f, a, b);
  std::vector<double> v(cards_);
  for (uint32_t k = 0; k < cards_; ++k) {
    const double args[2] = {on(a, k), b == kNone32 ? 0.0 : on(b, k)};
    v[k] = evalBuiltinN(f, std::span(args, b == kNone32 ? 1 : 2));
  }
  if (known(a) && (b == kNone32 || known(b))) return constant(v[0]);
  GraphNode n;
  n.op = AOp::CallN, n.function = f, n.a = a, n.b = b, n.uniform = true;
  return withValues(add_(n), v);
}

NodeRef Graph::call(Builtin f, NodeRef a, NodeRef b) {
  if (nodes_[a].uniform && (b == kNone32 || nodes_[b].uniform)) {
    std::vector<double> v(cards_);
    for (uint32_t k = 0; k < cards_; ++k) v[k] = evalBuiltin(f, on(a, k), b == kNone32 ? 0.0 : on(b, k));
    if (known(a) && (b == kNone32 || known(b))) return constant(v[0]);
    GraphNode n;
    n.op = AOp::Call, n.function = f, n.a = a, n.b = b, n.uniform = true;
    return withValues(add_(n), v);
  }
  if (nodes_[a].boolean) a = choice(a, constant(1.0), zero());
  if (b != kNone32 && nodes_[b].boolean) b = choice(b, constant(1.0), zero());
  switch (f) {
    case Builtin::Pow: return power(a, b);
    case Builtin::Min: return choice(make(AOp::CmpLt, a, b), a, b);
    case Builtin::Max: return choice(make(AOp::CmpGt, a, b), a, b);
    case Builtin::Limexp: f = Builtin::Exp; break;
    case Builtin::Ln:  // of an exponential
      if (nodes_[a].op == AOp::Call && nodes_[a].function == Builtin::Exp) return nodes_[a].a;
      break;
    case Builtin::Exp:
    case Builtin::Sqrt:
    case Builtin::Abs:
    case Builtin::Sin:
    case Builtin::Cos:
    case Builtin::Tan:
    case Builtin::Tanh:
    case Builtin::Atan:
    case Builtin::Sinh:
    case Builtin::Cosh:
    case Builtin::Asinh: break;
    case Builtin::Log: return make(AOp::Mul, constant(1.0 / std::log(10.0)), call(Builtin::Ln, a));
    default: throw Refused("`" + std::string(info(f).spelling) + "` of what depends on the bias", 0);
  }
  GraphNode n;
  n.op = AOp::Call, n.function = f, n.a = a, n.b = b;
  return add_(n);
}

}  // namespace vams::be
