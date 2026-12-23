#include "tangent_pack.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <unordered_map>

#include "vams/ir/amir.h"

namespace vams::be {


namespace {

constexpr uint32_t kHole = TangentPlan::kHole, kOne = TangentPlan::kOne, kMinusOne = TangentPlan::kMinusOne, kMinusZero = TangentPlan::kMinusZero;
bool pseudo(uint32_t v) { return v >= kMinusZero; }

struct Planner {
  const KernelPlan& k;
  const ir::Body& body;
  const bool reactive;
  TangentPlan p;
  std::map<TangentPlan::Lanes, uint32_t> known;
  std::unordered_map<uint64_t, std::vector<uint32_t>> having;   // (lane, value) -> nodes

  // Vectors of one operation that agree in the lanes they have in common are one: `widest` has them put
  // together, from the vectors an earlier round made.
  std::vector<TangentPlan::Lanes> families;
  std::unordered_map<uint64_t, uint32_t> familyOf;   // (lane, value)

  Planner(const KernelPlan& plan, bool r) : k(plan), body(plan.m.body), reactive(r) {}

  void collectFamilies() {
    std::vector<TangentPlan::Lanes> old = std::move(families);
    families.clear(), familyOf.clear();
    auto take = [&](const TangentPlan::Lanes& t) {
      uint32_t home = kHole;
      for (unsigned l = 0; l < p.lanes && home == kHole; ++l)
        if (t[l] != kHole)
          if (auto it = familyOf.find(uint64_t(l) << 32 | t[l]); it != familyOf.end()) {
            const TangentPlan::Lanes& f = families[it->second];
            bool fits = true;
            for (unsigned j = 0; j < p.lanes; ++j) fits = fits && (t[j] == kHole || f[j] == kHole || t[j] == f[j]);
            if (fits) home = it->second;
          }
      if (home == kHole) home = static_cast<uint32_t>(families.size()), families.push_back(t);
      for (unsigned l = 0; l < p.lanes; ++l)
        if (t[l] != kHole) families[home][l] = t[l], familyOf.try_emplace(uint64_t(l) << 32 | t[l], home);
    };
    for (const TangentPlan::Lanes& t : old) take(t);
    for (const TangentPlan::Node& node : p.nodes)
      if (node.kind == TangentPlan::Kind::Op && std::ranges::all_of(node.lane, [&](uint32_t v) { return pseudo(v) || op(v) == node.op; })) take(node.lane);
  }

  const ir::Inst& inst(uint32_t v) const { return body.insts[v]; }
  AOp op(uint32_t v) const { return static_cast<AOp>(inst(v).op); }
  bool constant(uint32_t v) const { return pseudo(v) ? v != kHole : op(v) == AOp::Const; }
  bool computed(uint32_t v) const { return !pseudo(v) && k.bt[v] == BindingTime::Bias; }   // by this kernel (else a constant, a parameter, the cache)
  static bool vectorOp(AOp o) { return o == AOp::Add || o == AOp::Sub || o == AOp::Mul || o == AOp::Div || o == AOp::Neg || o == AOp::Select; }
  template <class F>
  void operands(uint32_t v, F&& each) const {
    const ir::Inst& in = inst(v);
    const ir::OpInfo& oi = kAmirOps[in.op];
    auto one = [&](ir::Operand kind, uint32_t u) {
      if ((kind == ir::Operand::V || kind == ir::Operand::O) && u != kNone32) each(u);
    };
    one(oi.a, in.a), one(oi.b, in.b), one(oi.c, in.c);
  }

  // How alike two operands are: which of a commutative operation's operands stand in one vector.
  int alike(uint32_t x, uint32_t y) const {
    if (x == y) return 6;
    if (constant(x) || constant(y)) return constant(x) && constant(y) ? 3 : 0;
    const bool cx = computed(x), cy = computed(y);
    if (!cx || !cy) return cx == cy ? 2 : 0;
    int s = ((inst(x).flags ^ inst(y).flags) & ir::kTangent) == 0 ? 1 : 0;
    if (op(x) == op(y)) {
      s += 3;
      const ir::Inst &a = inst(x), &b = inst(y);
      if (vectorOp(op(x)) && (a.a == b.a || a.b == b.b || a.a == b.b || a.b == b.a)) ++s;
    }
    return s;
  }

  uint32_t build(const TangentPlan::Lanes& t) {
    if (auto it = known.find(t); it != known.end()) return it->second;
    const unsigned W = p.lanes;
    unsigned filled = 0, first = W;
    bool same = true, consts = true;
    for (unsigned l = 0; l < W; ++l) {
      if (t[l] == kHole) continue;
      if (first == W) first = l;
      ++filled;
      same = same && t[l] == t[first];
      consts = consts && constant(t[l]);
    }
    if (filled != 0 && filled < W)   // a vector that has these lanes, and others where this one has holes
      if (auto it = having.find(uint64_t(first) << 32 | t[first]); it != having.end())
        for (uint32_t n : it->second) {
          const TangentPlan::Lanes& other = p.nodes[n].lane;
          bool fits = true;
          for (unsigned l = 0; l < W; ++l) fits = fits && (t[l] == kHole || t[l] == other[l]);
          if (fits) return known[t] = n;
        }
    TangentPlan::Node node;
    node.lane = t;
    auto add = [&](TangentPlan::Kind kind) {
      node.kind = kind;
      const uint32_t n = static_cast<uint32_t>(p.nodes.size());
      p.nodes.push_back(node);
      for (unsigned l = 0; l < W; ++l)
        if (t[l] != kHole) having[uint64_t(l) << 32 | t[l]].push_back(n);
      return known[t] = n;
    };
    if (consts) return add(TangentPlan::Kind::Const);
    if (same && (filled > 1 || !computed(t[first]))) {   // the same in every lane, whichever are asked for
      node.lane.fill(kHole);
      std::fill_n(node.lane.begin(), W, t[first]);
      if (auto it = known.find(node.lane); it != known.end()) return known[t] = it->second;
      const uint32_t n = add(TangentPlan::Kind::Splat);
      for (unsigned l = 0; l < W; ++l) having[uint64_t(l) << 32 | t[first]].push_back(n);
      return known[node.lane] = n;
    }
    if (same) return add(TangentPlan::Kind::Gather);

    // A value beside its negation.
    for (unsigned l = 0; l < W; ++l) {
      if (!computed(t[l]) || op(t[l]) != AOp::Neg || inst(t[l]).type != Type::Real) continue;
      const uint32_t v = inst(t[l]).a;
      TangentPlan::Lanes a, b;
      a.fill(kHole), b.fill(kHole);
      bool both = false, fits = true;
      for (unsigned j = 0; j < W; ++j) {
        if (t[j] == kHole) continue;
        const bool plain = t[j] == v;
        fits = fits && (plain || (computed(t[j]) && op(t[j]) == AOp::Neg && inst(t[j]).a == v));
        both = both || plain;
        a[j] = v, b[j] = plain ? kOne : kMinusOne;
      }
      if (!fits || !both) break;
      node.op = AOp::Mul;
      node.a = build(a), node.b = build(b);
      return add(TangentPlan::Kind::Op);
    }

    // The operation most lanes have; of equals the latest value's. A select's condition is part of it.
    struct Choice {
      AOp op;
      uint32_t cond, count, latest;
    };
    std::vector<Choice> choices;
    for (unsigned l = 0; l < W; ++l) {
      const uint32_t v = t[l];
      if (!computed(v) || !vectorOp(op(v)) || inst(v).type != Type::Real) continue;
      const uint32_t cond = op(v) == AOp::Select ? inst(v).a : kHole;
      auto it = std::ranges::find_if(choices, [&](const Choice& c) { return c.op == op(v) && c.cond == cond; });
      if (it == choices.end()) choices.push_back({op(v), cond, 1, v});
      else ++it->count, it->latest = std::max(it->latest, v);
    }
    if (choices.empty()) return add(TangentPlan::Kind::Gather);
    Choice best = *std::ranges::max_element(choices, [](const Choice& x, const Choice& y) { return std::pair(x.count, x.latest) < std::pair(y.count, y.latest); });
    if (best.count < 2) return add(TangentPlan::Kind::Gather);
    const AOp o = best.op;
    auto has = [&](uint32_t v) { return computed(v) && op(v) == o && inst(v).type == Type::Real && (o != AOp::Select || inst(v).a == best.cond); };
    TangentPlan::Lanes a, b;
    a.fill(kHole), b.fill(kHole);
    // A factor that lanes share stands second in all of them.
    uint32_t shared = kHole;
    if (o == AOp::Mul) {
      unsigned most = 1;
      for (unsigned l = 0; l < W; ++l)
        if (has(t[l]))
          for (uint32_t f : {inst(t[l]).a, inst(t[l]).b}) {
            unsigned count = 0;
            for (unsigned j = 0; j < W; ++j) count += has(t[j]) && (inst(t[j]).a == f || inst(t[j]).b == f);
            if (count > most) most = count, shared = f;
          }
    }
    unsigned model = W;   // the lane the others are laid out after
    for (unsigned l = 0; l < W; ++l) {
      const uint32_t v = t[l];
      if (!has(v)) continue;
      const ir::Inst& in = inst(v);
      if (o == AOp::Neg) {
        a[l] = in.a;
        continue;
      }
      if (o == AOp::Select) {
        a[l] = in.b, b[l] = in.c;
        continue;
      }
      a[l] = in.a, b[l] = in.b;
      if (o == AOp::Mul && shared != kHole && (a[l] == shared || b[l] == shared)) {
        if (b[l] != shared) std::swap(a[l], b[l]);
      } else if (o == AOp::Add || o == AOp::Mul) {
        if (model != W && alike(a[l], b[model]) + alike(b[l], a[model]) > alike(a[l], a[model]) + alike(b[l], b[model])) std::swap(a[l], b[l]);
      }
      if (model == W) model = l;
    }
    uint8_t others = 0;   // lanes of something else
    for (unsigned l = 0; l < W; ++l) {
      const uint32_t v = t[l];
      if (v == kHole || has(v)) continue;
      if (o == AOp::Mul && v == shared) a[l] = kOne, b[l] = v;
      else if (o == AOp::Sub && computed(v) && op(v) == AOp::Neg) a[l] = kMinusZero, b[l] = inst(v).a;
      else others |= static_cast<uint8_t>(1u << l);
    }
    if (others) {
      TangentPlan::Lanes these = t, rest = t;
      for (unsigned l = 0; l < W; ++l) (others >> l & 1 ? these : rest)[l] = kHole;
      const uint32_t x = build(these), y = build(rest);
      node.a = x, node.b = y, node.mask = others;
      return add(TangentPlan::Kind::Blend);
    }
    if (filled < W)   // the widest vector of the same that is wanted anywhere
      if (auto it = familyOf.find(uint64_t(first) << 32 | t[first]); it != familyOf.end()) {
        const TangentPlan::Lanes& f = families[it->second];
        bool fits = f != t;
        for (unsigned l = 0; l < W; ++l) fits = fits && (t[l] == kHole || t[l] == f[l]) && (f[l] == kHole || has(f[l]));
        if (fits) {
          const TangentPlan::Lanes wide = f;
          return known[t] = build(wide);
        }
      }
    node.op = o;
    node.cond = best.cond;
    const TangentPlan::Lanes ta = a, tb = b;
    node.a = build(ta);
    if (o != AOp::Neg) node.b = build(tb);
    return add(TangentPlan::Kind::Op);
  }

  // The unknowns of the Jacobian in lanes: ascending, and in groups of those that rows have together.
  void place(unsigned w) {
    const uint32_t nets = static_cast<uint32_t>(k.m.nets.size());
    std::vector<std::vector<uint32_t>> rows;
    std::map<std::pair<uint32_t, bool>, uint32_t> at;
    std::vector<uint8_t> used(nets, 0);
    for (const ir::Inst& in : body.insts) {
      const AOp o = static_cast<AOp>(in.op);
      if (o != AOp::JacResist && !(o == AOp::JacReact && reactive)) continue;
      if (in.b >= nets) return;
      used[in.b] = 1;
      auto [it, fresh] = at.try_emplace({in.a, o == AOp::JacReact}, static_cast<uint32_t>(rows.size()));
      if (fresh) rows.emplace_back();
      rows[it->second].push_back(in.b);
    }
    std::vector<uint32_t> columns;
    for (uint32_t u = 0; u < nets; ++u)
      if (used[u]) columns.push_back(u);
    if (columns.size() < 2 || columns.size() > 128) return;
    if (w > 2 && w / 2 >= columns.size()) return;   // half the width has them all
    p.place.assign(nets, kHole);
    p.lanes = w;
    std::vector<uint8_t> taken(nets, 0);
    for (size_t left = columns.size(); left != 0; ++p.groups) {
      std::vector<uint32_t> own;
      auto together = [&](uint32_t u) {
        size_t n = 0;
        for (const std::vector<uint32_t>& r : rows)
          if (std::ranges::contains(r, u)) {
            if (own.empty()) n += r.size();
            for (uint32_t o : own) n += std::ranges::contains(r, o);
          }
        return n;
      };
      while (own.size() < w && left != 0) {
        uint32_t best = kHole;
        size_t most = 0;
        for (uint32_t u : columns)
          if (const size_t n = taken[u] ? 0 : together(u); !taken[u] && (best == kHole || n > most)) best = u, most = n;
        own.push_back(best), taken[best] = 1, --left;
      }
      std::ranges::sort(own);
      for (size_t l = 0; l < own.size(); ++l) p.place[own[l]] = static_cast<uint32_t>(p.groups * w + l);
    }
  }

  static double scalarCost(AOp o) { return o == AOp::Div ? 5.0 : 1.0; }
  double vectorCost(AOp o) const { return o == AOp::Div ? (p.lanes == 8 ? 16.0 : 8.0) : p.lanes == 8 ? 1.2 : 1.0; }
  // Moves that put a vector together: one for a value beside constants, else one for each value.
  double moves(const TangentPlan::Lanes& t) const {
    uint32_t values = 0, one = kHole;
    bool single = true;
    for (unsigned l = 0; l < p.lanes; ++l) {
      if (t[l] == kHole || constant(t[l])) continue;
      ++values;
      single = single && (one == kHole || one == t[l]);
      one = t[l];
    }
    return single ? 1.0 : 1.2 * values;
  }

  // The values a kernel computes for what is no Jacobian entry (residuals, charges).
  std::vector<uint8_t> primal() const {
    std::vector<uint8_t> need(body.insts.size(), 0);
    for (uint32_t i = static_cast<uint32_t>(body.insts.size()); i-- > 0;) {
      const AOp o = op(i);
      if (o == AOp::JacResist || o == AOp::JacReact) continue;
      const bool effect = !(kAmirOps[inst(i).op].flags & ir::Pure);
      if (!effect && !need[i]) continue;
      if (o == AOp::Ddt && !reactive) continue;
      operands(i, [&](uint32_t v) { need[v] = 1; });
    }
    return need;
  }

  TangentPlan plan(unsigned widest, double eager) {
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    place(widest);
    if (!p.lanes) return {};
    // ---- the rows ----
    std::map<std::tuple<uint32_t, bool, uint32_t, uint32_t>, TangentPlan::Lanes> rows;   // contribution, react, group, repetition
    std::map<std::pair<uint64_t, bool>, uint32_t> lastOf;   // entry -> its last contribution: they must come in order
    for (uint32_t i = 0; i < n; ++i) {
      const AOp o = op(i);
      if (o != AOp::JacResist && !(o == AOp::JacReact && reactive)) continue;
      const ir::Inst& in = inst(i);
      const ir::Inst& c = inst(in.a);
      for (uint32_t row : {c.a, c.b}) {
        if (row == kNone32) continue;
        uint32_t& last = lastOf[{uint64_t(row) << 32 | in.b, o == AOp::JacReact}];
        if (last > in.a + 1) { if (std::getenv("VAMSC_TANGENT_STATS")) std::fprintf(stderr, "vamsc tangents: contributions out of order\n"); return {}; }
        last = in.a + 1;
      }
      const uint32_t at = p.place[in.b], lane = at % p.lanes;
      for (uint32_t repetition = 0;; ++repetition) {
        auto [it, fresh] = rows.try_emplace({in.a, o == AOp::JacReact, at / p.lanes, repetition});
        if (fresh) it->second.fill(kHole);
        if (it->second[lane] != kHole) continue;
        it->second[lane] = in.c;
        break;
      }
    }
    std::vector<std::pair<TangentPlan::Row, TangentPlan::Lanes>> list;
    for (const auto& [key, lanes] : rows) {
      TangentPlan::Row r;
      r.contribution = std::get<0>(key), r.react = std::get<1>(key), r.group = std::get<2>(key);
      for (unsigned l = 0; l < p.lanes; ++l) r.present |= static_cast<uint8_t>((lanes[l] != kHole) << l);
      list.push_back({r, lanes});
    }
    std::vector<size_t> order(list.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::ranges::stable_sort(order, std::greater<>(), [&](size_t i) { return std::popcount(list[i].first.present); });   // the fullest first: others find their lanes in it
    for (int round = 0; round < 4; ++round) {
      const size_t before = p.nodes.size();
      if (round) collectFamilies();
      p.nodes.clear(), known.clear(), having.clear();
      for (size_t i : order) list[i].first.node = build(list[i].second);
      if (round && p.nodes.size() >= before) break;
    }
    for (auto& [row, lanes] : list) p.rows.push_back(row);

    if (const char* t = std::getenv("VAMSC_TANGENT_STATS"); t && t[0] == '2')
      for (size_t i = 0; i < p.nodes.size(); ++i) {
        const TangentPlan::Node& node = p.nodes[i];
        std::fprintf(stderr, "  n%zu %s", i, node.kind == TangentPlan::Kind::Op ? std::string(kAmirOps[static_cast<size_t>(node.op)].mnemonic).c_str() : node.kind == TangentPlan::Kind::Splat ? "splat" : node.kind == TangentPlan::Kind::Const ? "const" : node.kind == TangentPlan::Kind::Blend ? "blend" : "GATHER");
        if (node.kind == TangentPlan::Kind::Op || node.kind == TangentPlan::Kind::Blend) std::fprintf(stderr, " n%d n%d", int(node.a), int(node.b));
        std::fprintf(stderr, " [");
        for (unsigned l = 0; l < p.lanes; ++l) std::fprintf(stderr, " %d%s", int(node.lane[l]), !pseudo(node.lane[l]) && node.kind != TangentPlan::Kind::Op ? std::string(kAmirOps[inst(node.lane[l]).op].mnemonic).c_str() : "");
        std::fprintf(stderr, " ]\n");
      }

    // ---- what it costs ----
    const std::vector<uint8_t> need = primal();
    std::vector<uint32_t> uses(n, 0), parents(p.nodes.size(), 0);
    for (uint32_t i = 0; i < n; ++i)
      if (computed(i) || !(kAmirOps[inst(i).op].flags & ir::Pure)) operands(i, [&](uint32_t v) { ++uses[v]; });
    for (const TangentPlan::Node& node : p.nodes) {
      if (node.a != kHole) ++parents[node.a];
      if (node.b != kHole) ++parents[node.b];
    }
    for (const TangentPlan::Row& r : p.rows) ++parents[r.node];
    std::vector<double> scalar(n, 0.0);   // to compute the value alone, with its share of what others need too
    for (uint32_t i = 0; i < n; ++i) {
      if (!computed(i) || need[i]) continue;
      scalar[i] = scalarCost(op(i));
      operands(i, [&](uint32_t v) { scalar[i] += scalar[v] / std::max(uses[v], 1u); });
    }
    std::vector<double> cost(p.nodes.size(), 0.0);
    for (size_t i = 0; i < p.nodes.size(); ++i) {
      TangentPlan::Node& node = p.nodes[i];
      double gather = moves(node.lane);
      for (unsigned l = 0; l < p.lanes; ++l)
        if (!pseudo(node.lane[l])) gather += scalar[node.lane[l]] / std::max(uses[node.lane[l]], 1u);
      switch (node.kind) {
        case TangentPlan::Kind::Const: cost[i] = 0.0; break;
        case TangentPlan::Kind::Splat: cost[i] = 0.5; break;
        case TangentPlan::Kind::Gather: cost[i] = gather; break;
        case TangentPlan::Kind::Blend:
        case TangentPlan::Kind::Op:
          cost[i] = (node.kind == TangentPlan::Kind::Op ? vectorCost(node.op) : 1.0) + cost[node.a] / parents[node.a];
          if (node.b != kHole) cost[i] += cost[node.b] / parents[node.b];
          if (gather < cost[i] * eager) node.kind = TangentPlan::Kind::Gather, node.a = node.b = node.cond = kHole, cost[i] = gather;
          break;
      }
    }

    // ---- what is left to compute one by one ----
    std::vector<uint8_t> reached(p.nodes.size(), 0);
    for (const TangentPlan::Row& r : p.rows) reached[r.node] = 1;
    p.scalar = need;
    double vectors = 0.0, before = 0.0, after = 0.0;
    for (size_t i = p.nodes.size(); i-- > 0;) {
      const TangentPlan::Node& node = p.nodes[i];
      if (!reached[i]) continue;
      if (node.kind == TangentPlan::Kind::Op || node.kind == TangentPlan::Kind::Blend) {
        vectors += node.kind == TangentPlan::Kind::Op ? vectorCost(node.op) : 1.0;
        reached[node.a] = 1;
        if (node.b != kHole) reached[node.b] = 1;
        if (node.cond != kHole) p.scalar[node.cond] = 1;
      } else if (node.kind != TangentPlan::Kind::Const) {
        vectors += node.kind == TangentPlan::Kind::Splat ? 0.5 : moves(node.lane);
        for (unsigned l = 0; l < p.lanes; ++l)
          if (!pseudo(node.lane[l])) p.scalar[node.lane[l]] = 1;
      }
    }
    for (uint32_t i = n; i-- > 0;)
      if (p.scalar[i] && !(op(i) == AOp::Ddt && !reactive)) operands(i, [&](uint32_t v) { p.scalar[v] = 1; });
    std::vector<uint8_t> all = need;
    for (uint32_t i = n; i-- > 0;) {
      const AOp o = op(i);
      if (o == AOp::JacResist || (o == AOp::JacReact && reactive)) all[inst(i).c] = 1;
      else if (all[i] && (kAmirOps[inst(i).op].flags & ir::Pure) && !(o == AOp::Ddt && !reactive)) operands(i, [&](uint32_t v) { all[v] = 1; });
    }
    for (uint32_t i = 0; i < n; ++i) {
      if (!computed(i) || need[i]) continue;
      if (all[i]) before += scalarCost(op(i));
      if (p.scalar[i]) after += scalarCost(op(i));
    }
    if (std::getenv("VAMSC_TANGENT_STATS")) {   // measurement
      uint32_t ops = 0, gathers = 0;
      for (size_t i = 0; i < p.nodes.size(); ++i) ops += reached[i] && p.nodes[i].kind == TangentPlan::Kind::Op, gathers += reached[i] && p.nodes[i].kind == TangentPlan::Kind::Gather;
      std::fprintf(stderr, "vamsc tangents%s: %u lanes, %u groups, %zu rows, derivative operations %.0f -> %.0f scalar, %u vector, %u gathers, %.0f in all\n", reactive ? "" : " (resistive)", p.lanes, p.groups, p.rows.size(), before, after,
                   ops, gathers, after + vectors);
    }
    p.cost = after + vectors;
    if (p.cost > 0.95 * before) return {};
    for (size_t i = 0; i < p.nodes.size(); ++i)
      if (!reached[i]) p.nodes[i].kind = TangentPlan::Kind::Const, p.nodes[i].lane.fill(kHole);   // not emitted
    return std::move(p);
  }
};

}  // namespace

TangentPlan planTangents(const KernelPlan& k, unsigned widest, bool reactive) {
  if (k.m.body.blocks.size() != 1 || k.m.body.insts.size() > 65536) return {};
  TangentPlan best;
  for (unsigned w = 2; w <= std::min(widest, 8u); w *= 2)
    for (double eager : {0.0, 0.5, 1.0})   // how soon a vector is given up for its lanes one by one: what that costs in all shows in the end
      if (TangentPlan p = Planner(k, reactive).plan(w, eager); p.lanes && (!best.lanes || p.cost < best.cost)) best = std::move(p);
  return best;
}

}  // namespace vams::be
