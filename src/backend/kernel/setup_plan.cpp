// The plan of the set-up (SetupPlan, setup_plan.h): what is computed once per card, and in which cells of the cache it stands.
// Start at planSetup().
#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <ranges>
#include <utility>
#include <vector>

#include "../../ir/domain.h"
#include "setup_plan.h"

namespace vams::be {

void SetupPlan::number(const std::vector<uint8_t>* first, const std::vector<uint8_t>* own) {
  std::array<std::vector<uint32_t>, 2> cells, flags;
  for (uint32_t i = 0; i < slot.size(); ++i)
    if (slot[i] != kNone32 || reciprocalOf(i) != kNone32)
      (slot[i] != kNone32 && bit[i] ? flags : cells)[own && (*own)[i]].push_back(i);
  if (wantsNarrow) flags[own != nullptr].insert(flags[own != nullptr].begin(), kNone32);
  auto later = [&](uint32_t i) {
    return i == kNone32 ? 0 : (first && !(*first)[i] ? 2 : 0) + (!usual.empty() && !usual[i]);
  };
  bits = count = 0;
  wordCells.clear();
  for (int part = 0; part < 2; ++part) {
    std::ranges::stable_sort(flags[part], {}, later);
    std::ranges::stable_sort(cells[part], {}, [&](uint32_t i) { return std::pair(later(i), depth[i]); });
    for (uint32_t k = 0; k < flags[part].size(); ++k) {
      if (k % 64 == 0) wordCells.push_back(count++);
      (flags[part][k] == kNone32 ? narrow : slot[flags[part][k]]) = 64 * wordCells.back() + k % 64;
    }
    if (part == (own ? 1 : 0))
      for (uint32_t k = 0; k < entries.size(); ++k)
        entries[k].cell = entries[k].same == k ? count++ : entries[entries[k].same].cell;
    for (uint32_t i : cells[part]) {
      if (slot[i] != kNone32) slot[i] = count++;
      if (reciprocalOf(i) != kNone32) reciprocal[i] = count++;
      if (i < slope.size() && slope[i] != kNone32) slope[i] = count++;
    }
    bits += static_cast<uint32_t>(flags[part].size());
    if (pivot != kNone32 && part == (own ? 1 : 0)) zeros = count++;
    if (part == 0) card = own ? count : 0;
  }
  words = static_cast<uint32_t>(wordCells.size());
  if (card == count) card = 0;
}

void EntryTimes::tell(NodeTable& t) const {
  t.constResist = t.constReact = true;
  for (NodeEntry& e : t.entries) {
    if (const auto k = of.find({false, e.row, e.col}); e.resist && k != of.end()) e.resistTime = k->second;
    if (const auto k = of.find({true, e.row, e.col}); e.react && k != of.end()) e.reactTime = k->second;
    t.constResist = t.constResist && !(e.resist && e.resistTime == BindingTime::Bias);
    t.constReact = t.constReact && !(e.react && e.reactTime == BindingTime::Bias);
  }
}

void defaultCard(const AmirModule& m, SetupPlan& p) {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  p.likely.assign(n, 0);
  std::vector<double> v(n, 0.0);
  std::vector<uint8_t> known(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = m.body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    auto has = [&](uint32_t k) {
      return k < i && known[k];
    };
    auto set = [&](double x) {
      v[i] = x, known[i] = 1;
    };
    switch (op) {
      case AOp::Const:
        if (in.type != Type::String) set(m.consts[in.a]);
        break;
      case AOp::Param:
        if (in.type != Type::String && in.a < m.paramDefaults.size()) set(m.paramDefaults[in.a]);
        break;
      case AOp::SysQuery:
        if (static_cast<Builtin>(in.a) == Builtin::Temperature)
          set(300.15);
        else if (static_cast<Builtin>(in.a) == Builtin::Vt)
          set(kBoltzmann * 300.15 / kCharge);
        break;
      case AOp::Potential:
        if (p.isWarm(i)) set(0.0);
        break;
      case AOp::Phi:
        if ((p.is[i] || p.isWarm(i)) && p.decides[i] == kNone32 && has(in.a != kNone32 ? in.a : in.b))
          set(v[in.a != kNone32 ? in.a : in.b]);
        else if ((p.is[i] || p.isWarm(i)) && p.decides[i] != kNone32 && has(p.decides[i]))
          if (const uint32_t from = (v[p.decides[i]] != 0.0) == (p.whenTrue[i] != 0) ? in.b : in.a; has(from))
            set(v[from]);
        break;
      case AOp::Select:
        if (has(in.a) && has(v[in.a] != 0.0 ? in.b : in.c)) set(v[v[in.a] != 0.0 ? in.b : in.c]);
        break;
      case AOp::LogAnd:  // one side may be enough
        if ((has(in.a) && v[in.a] == 0.0) || (has(in.b) && v[in.b] == 0.0))
          set(0.0);
        else if (has(in.a) && has(in.b))
          set(1.0);
        break;
      case AOp::LogOr:
        if ((has(in.a) && v[in.a] != 0.0) || (has(in.b) && v[in.b] != 0.0))
          set(1.0);
        else if (has(in.a) && has(in.b))
          set(0.0);
        break;
      case AOp::Neg:
      case AOp::LogNot:
      case AOp::BitNot:
      case AOp::IntToReal:
      case AOp::RealToInt:
        if (has(in.a)) set(evalArith(op, in.type, v[in.a], 0.0));
        break;
      case AOp::Add:
      case AOp::Sub:
      case AOp::Mul:
      case AOp::Div:
      case AOp::Mod:
      case AOp::Pow:
      case AOp::CmpLt:
      case AOp::CmpLe:
      case AOp::CmpGt:
      case AOp::CmpGe:
      case AOp::CmpEq:
      case AOp::CmpNe:
        if (has(in.a) && has(in.b) && m.body.insts[in.a].type != Type::Long && m.body.insts[in.b].type != Type::Long &&
            m.body.insts[in.a].type != Type::String)
          set(evalArith(op, in.type, v[in.a], v[in.b]));
        break;
      case AOp::Call:
        if (has(in.b) && (in.c == kNone32 || has(in.c)))
          set(evalBuiltin(static_cast<Builtin>(in.a), v[in.b], in.c == kNone32 ? 0.0 : v[in.c]));
        break;
      case AOp::CallN:
        if (const Builtin f = static_cast<Builtin>(in.a); f == Builtin::ParamGiven)
          set(0.0);
        else if (f == Builtin::PortConnected || f == Builtin::Mfactor)
          set(1.0);
        break;
      case AOp::CondBr:
        if (has(in.a)) p.likely[i] = v[in.a] != 0.0 ? 1 : 2;
        break;
      default: break;  // not known
    }
  }
  p.usualValue = std::move(v), p.usualKnown = std::move(known);
}

void usualCells(const AmirModule& m, SetupPlan& p) {
  const ir::Body& body = m.body;
  std::vector<uint8_t> reached(body.blocks.size(), 0);
  std::vector<uint32_t> work{0};
  std::vector<std::vector<uint32_t>> next(body.blocks.size());
  for (uint32_t k = 0; k < body.blocks.size(); ++k)
    for (uint32_t from : body.blocks[k].pred)
      if (from != kNone32) next[from].push_back(k);
  reached[0] = 1;
  while (!work.empty()) {
    const uint32_t k = work.back();
    work.pop_back();
    const uint32_t last = body.blocks[k].first + body.blocks[k].count - 1;
    const ir::Inst& in = body.insts[last];
    const uint8_t way = static_cast<AOp>(in.op) == AOp::CondBr ? p.likely[last] : 0;
    for (uint32_t to : next[k])
      if (!reached[to] && (way == 0 || to == (way == 1 ? in.b : in.c))) reached[to] = 1, work.push_back(to);
  }
  p.usual.assign(body.insts.size(), 0);
  for (uint32_t k = 0; k < body.blocks.size(); ++k) {
    if (!reached[k]) continue;
    for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) {
      if (p.is[i] || p.isWarm(i)) continue;
      const ir::Inst& in = body.insts[i];
      const ir::OpInfo& oi = kAmirOps[in.op];
      auto read = [&](ir::Operand kind, uint32_t v) {
        if ((kind == ir::Operand::V || kind == ir::Operand::O) && v < p.usual.size()) p.usual[v] = 1;
      };
      read(oi.a, in.a), read(oi.b, in.b), read(oi.c, in.c);
      if (static_cast<AOp>(in.op) == AOp::CallN || static_cast<AOp>(in.op) == AOp::CallOp)
        for (uint32_t c = in.b; c != kNone32 && c < body.insts.size(); c = body.insts[c].b)
          read(ir::Operand::V, body.insts[c].a);
    }
  }
}

std::vector<uint8_t> dependsOn(const AmirModule& m, const SetupPlan& p, const std::vector<uint8_t>& params) {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  std::vector<uint8_t> is(n, 0);
  for (uint32_t i = 0; i < n; ++i) {  // operands come first
    if (!p.is[i] && !p.atStart[i] && !p.isWarm(i)) continue;
    if (static_cast<AOp>(m.body.insts[i].op) == AOp::Load) continue;
    const ir::Inst& in = m.body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    const ir::OpInfo& oi = kAmirOps[in.op];
    auto from = [&](ir::Operand k, uint32_t v) {
      if ((k == ir::Operand::V || k == ir::Operand::O) && v < n) is[i] |= is[v];
    };
    from(oi.a, in.a), from(oi.b, in.b), from(oi.c, in.c);
    if (p.decides[i] != kNone32) is[i] |= is[p.decides[i]];
    if (op == AOp::Param) is[i] = params[in.a];
    if (op != AOp::CallN) continue;
    for (uint32_t c = in.b; c != kNone32; c = m.body.insts[c].b) is[i] |= is[c];
    const Builtin f = static_cast<Builtin>(in.a);
    if (f == Builtin::PortConnected || f == Builtin::Mfactor) is[i] = 1;
    if (f == Builtin::ParamGiven)
      if (const uint32_t k = constantIndex(m, in); k >= params.size() || params[k]) is[i] = 1;
  }
  return is;
}

std::vector<uint32_t> blocksOf(const ir::Body& body) {
  std::vector<uint32_t> of(body.insts.size(), 0);
  for (uint32_t k = 0; k < body.blocks.size(); ++k)
    for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) of[i] = k;
  return of;
}

std::vector<uint8_t> looseValues(const AmirModule& m, const std::vector<uint32_t>& blockOf, const ir::Dominators& dom) {
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  std::vector<uint8_t> loose(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    if (in.op == ir::kOpPhi) {
      const ir::Block& blk = body.blocks[blockOf[i]];
      if (blk.pred[0] != kNone32 && in.a < n && !dom.dominates(blockOf[in.a], blk.pred[0])) loose[in.a] = 1;
      if (blk.pred[1] != kNone32 && in.b < n && !dom.dominates(blockOf[in.b], blk.pred[1])) loose[in.b] = 1;
      continue;
    }
    auto read = [&](uint32_t v) {
      if (v < n && (!dom.dominates(blockOf[v], blockOf[i]) || (blockOf[v] == blockOf[i] && v >= i))) loose[v] = 1;
    };
    const ir::OpInfo& oi = kAmirOps[in.op];
    auto isValue = [](ir::Operand k) {
      return k == ir::Operand::V || k == ir::Operand::O;
    };
    if (isValue(oi.a)) read(in.a);
    if (isValue(oi.b)) read(in.b);
    if (isValue(oi.c)) read(in.c);
  }
  return loose;
}

// The entries that become numbers of the set-up (SetupPlan::entries); returns the set-up values they are made of.
static std::vector<uint32_t> cardEntries(const AmirModule& m, const CfgDeps& D, SetupPlan& p, const EntryTimes& times) {
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  std::vector<uint32_t> from;
  for (const auto& [key, time] : times.of)
    if (time == BindingTime::Param || time == BindingTime::Temp)
      p.entries.push_back({std::get<0>(key), std::get<1>(key), std::get<2>(key), 0, 0, kNone32});
  if (p.entries.empty()) return from;
  // Which of them are one number (the four of a resistor are two): each term of a sum as a sign and an expression, the
  // signs moved out of products and sums, which is exact.
  struct Term {
    uint32_t id = 0;  // 0: zero, 1: one, else an expression
    bool minus = false;
    auto operator<=>(const Term&) const = default;
  };
  enum : uint32_t { kProduct, kReciprocal, kQuotient, kSum, kDifference };
  std::map<std::array<uint32_t, 3>, uint32_t> expressions;
  auto expression = [&](uint32_t what, uint32_t a, uint32_t c) {
    return expressions.emplace(std::array{what, a, c}, static_cast<uint32_t>(expressions.size()) + 2).first->second;
  };
  auto scaledBy = [&](uint32_t how, uint32_t value, Term t) {
    return t.id == 0 ? t : Term{expression(how, value, t.id), t.minus};
  };
  auto plus = [&](Term a, Term c) {
    if (c.id == 0) return a;
    return a.id == 0 ? c : Term{expression(a.minus == c.minus ? kSum : kDifference, a.id, c.id), a.minus};
  };
  auto less = [](Term t) {
    return Term{t.id, !t.minus};
  };
  std::map<std::pair<uint32_t, uint32_t>, Term> known;
  std::function<Term(uint32_t, uint32_t)> slope = [&](uint32_t i, uint32_t u) -> Term {
    if (!std::ranges::binary_search(D.dep[i], u)) return {};
    if (const auto k = known.find({i, u}); k != known.end()) return k->second;
    const ir::Inst& in = body.insts[i];
    const bool left = !D.dep[in.a < n ? in.a : i].empty();
    Term t;
    switch (static_cast<AOp>(in.op)) {
      case AOp::Potential: t = in.a == in.b ? Term{} : Term{1, u == in.b}; break;
      case AOp::Neg: t = less(slope(in.a, u)); break;
      case AOp::Add: t = plus(slope(in.a, u), slope(in.b, u)); break;
      case AOp::Sub: t = plus(slope(in.a, u), less(slope(in.b, u))); break;
      case AOp::Mul:
        t = left ? scaledBy(kProduct, in.b, slope(in.a, u)) : scaledBy(kProduct, in.a, slope(in.b, u));
        break;
      default: t = scaledBy(kReciprocal, in.b, slope(in.a, u)); break;  // Div
    }
    return known[{i, u}] = t;
  };
  std::function<Term(uint32_t, uint32_t)> capacitance = [&](uint32_t i, uint32_t u) -> Term {
    if (!D.lin[i] || !std::ranges::binary_search(D.qdep[i], u)) return {};
    const ir::Inst& in = body.insts[i];
    switch (static_cast<AOp>(in.op)) {
      case AOp::Ddt: return slope(in.a, u);
      case AOp::Neg: return less(capacitance(in.a, u));
      case AOp::Add: return plus(capacitance(in.a, u), capacitance(in.b, u));
      case AOp::Sub: return plus(capacitance(in.a, u), less(capacitance(in.b, u)));
      case AOp::Mul:
        return D.lin[in.a] ? scaledBy(kProduct, in.b, capacitance(in.a, u))
                           : scaledBy(kProduct, in.a, capacitance(in.b, u));
      default: return scaledBy(kQuotient, in.b, capacitance(in.a, u));  // Div
    }
  };
  std::map<std::vector<Term>, uint32_t> sums;
  std::vector<std::vector<uint32_t>> into(D.nets);  // per row: the contributions
  bool reversed = false;
  for (uint32_t i = 0; i < n; ++i)
    if (const ir::Inst& in = body.insts[i];
        static_cast<AOp>(in.op) == AOp::ContribFlow && D.flowOf(in.a, in.b, &reversed) == kNone32)
      for (uint32_t row : {in.a, in.b})
        if (row < D.nets && (into[row].empty() || into[row].back() != i)) into[row].push_back(i);
  for (uint32_t k = 0; k < p.entries.size(); ++k) {
    SetupPlan::Entry& e = p.entries[k];
    std::vector<Term> terms;
    for (uint32_t i : into[e.row]) {
      const ir::Inst& in = body.insts[i];
      const Term t = e.react ? capacitance(in.c, e.col) : slope(in.c, e.col);
      if (t.id != 0 && in.a == e.row) terms.push_back(t);
      if (t.id != 0 && in.b == e.row) terms.push_back(less(t));
    }
    std::vector<Term> turned = terms;
    for (Term& t : turned) t = less(t);
    if (const auto other = sums.find(turned); other != sums.end() && !terms.empty()) e.turned = other->second;
    e.same = sums.emplace(std::move(terms), k).first->second;
    if (e.turned != kNone32 && p.entries[e.same].turned == kNone32 && e.same != k)
      e.turned = kNone32;  // (the turned one is the later of the two)
  }
  p.linear.assign(n, 0);
  std::vector<uint32_t> work;
  std::vector<uint8_t> seen(n, 0);
  auto operand = [&](uint32_t v) {
    if (v == kNone32) return;
    if (p.is[v])
      from.push_back(v);
    else
      work.push_back(v);
  };
  auto early = [&](const std::vector<BindingTime>& t, uint32_t v) {
    return t[v] != BindingTime::Bias;
  };
  for (const SetupPlan::Entry& e : p.entries)
    for (uint32_t i : into[e.row])
      if (const uint32_t v = body.insts[i].c;
          (!D.dep[v].empty() && early(times.slope, v)) || (D.lin[v] && early(times.capacitance, v)))
        work.push_back(v);
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    if (seen[i]) continue;
    seen[i] = 1;
    const ir::Inst& in = body.insts[i];
    if (!D.dep[i].empty() && early(times.slope, i)) p.linear[i] = 1;
    if (static_cast<AOp>(in.op) == AOp::Potential) continue;
    if (p.linear[i] || (D.lin[i] && early(times.capacitance, i)))
      operand(in.a),
          operand(static_cast<AOp>(in.op) == AOp::Neg || static_cast<AOp>(in.op) == AOp::Ddt ? kNone32 : in.b);
  }
  return from;
}

SetupPlan planSetup(const AmirModule& m, const CfgDeps& deps, bool domainChecks, bool skipSysTasks, bool packed,
                    bool cardCells, const std::vector<uint8_t>& settled, uint32_t warmth) {
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size()), nb = static_cast<uint32_t>(body.blocks.size());
  SetupPlan p;
  p.settled = settled;
  p.atStart.assign(n, 0);
  p.is.assign(n, 0), p.slot.assign(n, kNone32), p.bit.assign(n, packed), p.decides.assign(n, kNone32),
      p.whenTrue.assign(n, 0), p.needed.assign(n, 0), p.likely.assign(n, 0);
  std::vector<uint32_t> blockOf(n, 0);
  for (uint32_t k = 0; k < nb; ++k)
    for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) blockOf[i] = k;
  const ir::Dominators dom(body, false);
  auto isValue = [](ir::Operand k) {
    return k == ir::Operand::V || k == ir::Operand::O;
  };
  auto operands = [&](const ir::Inst& in, auto&& each) {
    const ir::OpInfo& oi = kAmirOps[in.op];
    if (isValue(oi.a) && in.a < n) each(in.a);
    if (isValue(oi.b) && in.b < n) each(in.b);
    if (isValue(oi.c) && in.c < n) each(in.c);
  };
  const std::vector<uint8_t> loose = looseValues(m, blockOf, dom);  // not one of these
  // The side of the branch at the end of block d that leads to B through its predecessor `from`: 1 true, 0 false, -1 unknown.
  auto side = [&](const ir::Inst& branch, uint32_t d, uint32_t B, uint32_t from) {
    if (from == d) return branch.b == B ? 1 : 0;
    for (uint32_t way : {branch.b, branch.c}) {
      const ir::Block& w = body.blocks[way];
      const bool only = (w.pred[0] == d && w.pred[1] == kNone32) || (w.pred[1] == d && w.pred[0] == kNone32);
      if (way != B && only && dom.dominates(way, from)) return way == branch.b ? 1 : 0;
    }
    return -1;
  };
  std::vector<uint8_t>* warming = nullptr;  // the values that follow from a potential besides
  auto computableAt = [&](uint32_t i, bool atStart) {
    const ir::Inst& in = body.insts[i];
    const uint32_t B = blockOf[i];
    if (loose[i] || in.type == Type::String || !dom.reached(B)) return false;
    // Set-up time, or (atStart) at the initial step, where the event is true and a variable has its initial value.
    auto computable = [&](bool start) {
      auto known = [&](uint32_t v) {
        return v < i && (p.is[v] || (start && p.atStart[v]) || (warming && (*warming)[v]));
      };
      bool ok = false;
      switch (static_cast<AOp>(in.op)) {
        case AOp::Phi: {
          const ir::Block& blk = body.blocks[B];
          const uint32_t p0 = blk.pred[0], p1 = blk.pred[1];
          if (!settled.empty() && settled[i] && in.a < i && (p.is[in.a] || p.atStart[in.a])) {
            ok = true;
            break;
          }
          if (p0 == kNone32 || p1 == kNone32 || p0 == p1) {
            ok = (p0 != kNone32 && known(in.a) && p0 < B && p0 != p1) ||
                 (p0 == kNone32 && p1 != kNone32 && known(in.b) && p1 < B);
            if (ok && p0 == kNone32) ok = in.a == kNone32;
            break;
          }
          const uint32_t d = dom.idom[B];
          if (p0 >= B || p1 >= B || !known(in.a) || !known(in.b) || d >= nb || d == B || body.blocks[d].count == 0)
            break;
          const ir::Inst& branch = body.insts[body.blocks[d].first + body.blocks[d].count - 1];
          if (static_cast<AOp>(branch.op) != AOp::CondBr || branch.b == branch.c || !known(branch.a)) break;
          const int s0 = side(branch, d, B, p0), s1 = side(branch, d, B, p1);
          if (s0 < 0 || s1 < 0 || s0 == s1) break;
          p.decides[i] = branch.a, p.whenTrue[i] = s0 == 0;  // whenTrue: true chooses input b
          ok = true;
          break;
        }
        case AOp::Const:
        case AOp::Param: ok = true; break;
        case AOp::SysQuery:
          ok = static_cast<Builtin>(in.a) == Builtin::Temperature || static_cast<Builtin>(in.a) == Builtin::Vt;
          break;
        case AOp::Neg:
        case AOp::IntToReal:
        case AOp::RealToInt:
        case AOp::LogNot:
        case AOp::BitNot:
        case AOp::Add:
        case AOp::Sub:
        case AOp::Mul:
        case AOp::Div:
        case AOp::Mod:
        case AOp::Pow:
        case AOp::CmpLt:
        case AOp::CmpLe:
        case AOp::CmpGt:
        case AOp::CmpGe:
        case AOp::CmpEq:
        case AOp::CmpNe:
        case AOp::LogAnd:
        case AOp::LogOr:
        case AOp::BitAnd:
        case AOp::BitOr:
        case AOp::BitXor:
        case AOp::Shl:
        case AOp::LShr:
        case AOp::AShr:
        case AOp::UDiv:
        case AOp::UMod:
        case AOp::Cvt:
        case AOp::Bitcast:
        case AOp::Select:
        case AOp::Call:
        case AOp::Arg:
          ok = true;
          operands(in, [&](uint32_t v) { ok = ok && known(v); });
          break;
        case AOp::CallN: {
          const Builtin f = static_cast<Builtin>(in.a);
          ok = isPureMath(f) || f == Builtin::ParamGiven || f == Builtin::PortConnected || f == Builtin::Mfactor ||
               f == Builtin::Vt || f == Builtin::Temperature;
          for (uint32_t c = in.b; c != kNone32 && ok; c = body.insts[c].b) ok = known(c);
          break;
        }
        case AOp::CallOp: ok = start && static_cast<Builtin>(in.a) == Builtin::InitialStep && in.b == kNone32; break;
        case AOp::Load: ok = start && plainLoad(m, in); break;
        default: break;
      }
      return ok;
    };
    return computable(atStart);
  };
  for (uint32_t i = 0; i < n; ++i) {  // operands come first, but for what goes round a loop: that is not set-up time
    p.is[i] = computableAt(i, false);
    p.atStart[i] = !p.is[i] && !settled.empty() && computableAt(i, true);
  }
  auto workOf = [&](uint32_t i) {
    return static_cast<AOp>(body.insts[i].op) == AOp::Call || static_cast<AOp>(body.insts[i].op) == AOp::Pow ? 20u : 1u;
  };  // in additions
  if (warmth) {  // the potential against ground from which most follows (SetupPlan::warm)
    std::vector<uint32_t> nets;
    for (const ir::Inst& in : body.insts)
      if (static_cast<AOp>(in.op) == AOp::Potential && (in.a == kNone32) != (in.b == kNone32))
        if (const uint32_t net = in.a == kNone32 ? in.b : in.a; !std::ranges::contains(nets, net)) nets.push_back(net);
    uint32_t most = warmth - 1;
    for (uint32_t net : nets) {
      std::vector<uint8_t> of(n, 0);
      warming = &of;
      uint32_t count = 0;
      for (uint32_t i = 0; i < n; ++i) {
        const ir::Inst& in = body.insts[i];
        if (p.is[i] || p.atStart[i]) continue;
        if (static_cast<AOp>(in.op) == AOp::Potential)
          of[i] = !loose[i] && ((in.a == net && in.b == kNone32) || (in.b == net && in.a == kNone32));
        else if (computableAt(i, false))
          of[i] = 1, count += workOf(i);
      }
      if (count > most) most = count, p.pivot = net, p.warm = std::move(of);
      warming = nullptr;
    }
    if (p.pivot != kNone32) p.warmed.assign(n, 0), p.slope.assign(n, kNone32);
  }
  // What the kernels read of it: everything an instruction that is not set-up time reads, from the effects back.
  auto leaf = [&](uint32_t v) {
    const ir::Inst& in = body.insts[v];
    const AOp op = static_cast<AOp>(in.op);
    return op == AOp::Const || op == AOp::Param ||
           (op == AOp::SysQuery && static_cast<Builtin>(in.a) == Builtin::Temperature);
  };
  // The kernel's reads of the card go to the cache as well: they are few of its row's lines.
  auto cardCell = [&](uint32_t v) {
    return cardCells && static_cast<AOp>(body.insts[v].op) == AOp::Param && body.insts[v].type != Type::String;
  };
  // How many decisions stand between an evaluation's start and a block.
  const ir::Dominators after(body, true);
  std::vector<uint32_t> depth(nb, 0), blockDepth(n, kNone32);
  for (uint32_t k = 1; k < nb; ++k)  // a block comes after its immediate dominator
    if (const uint32_t d = dom.reached(k) ? dom.idom[k] : k; d < k) depth[k] = depth[d] + !after.dominates(k, d);
  std::vector<uint8_t> seen(n, 0);
  std::vector<uint32_t> work, warmed;  // warmed: the warm values with a cell, then all that <m>_warm computes for them
  auto readAt = [&](uint32_t v, uint32_t block, bool tested) {
    if (v >= n) return;
    if (!tested || p.isWarm(v)) p.bit[v] = 0;
    blockDepth[v] = std::min(blockDepth[v], depth[block]);
    if (seen[v]) return;
    seen[v] = 1;
    if (p.isWarm(v) && static_cast<AOp>(body.insts[v].op) != AOp::Potential &&
        static_cast<AOp>(body.insts[v].op) != AOp::Arg) {
      p.slot[v] = 0, warmed.push_back(v);
      if (body.insts[v].type == Type::Real) p.slope[v] = 0;
    } else if (!p.is[v] || static_cast<AOp>(body.insts[v].op) == AOp::Arg)
      work.push_back(v);
    else if (!leaf(v) || cardCell(v))
      p.slot[v] = 0;
  };
  auto read = [&](uint32_t v) {
    readAt(v, v < n ? blockOf[v] : 0, false);
  };
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::JacResist || op == AOp::JacReact || (op == AOp::SysTask && skipSysTasks)) continue;
    const bool checked = domainChecks && domainChecked(in);
    if (p.is[i] || p.isWarm(i)) {
      if (checked) work.push_back(i);  // the check reads its operands
    } else if (!skippable(op) || (domainChecks && (in.flags & ir::kPinned)) || checked) {
      read(i);
    }
  }
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    const ir::Inst& in = body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    const bool both = op == AOp::LogAnd || op == AOp::LogOr, first = op == AOp::CondBr || op == AOp::Select;
    operands(in, [&](uint32_t v) { readAt(v, blockOf[i], both || (first && v == in.a && v != in.b && v != in.c)); });
  }
  while (!warmed.empty()) {  // what <m>_warm reads of the set-up has a cell as well
    const uint32_t i = warmed.back();
    warmed.pop_back();
    if (p.warmed[i]) continue;
    p.warmed[i] = 1;
    const ir::Inst& in = body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    auto from = [&](uint32_t v, bool tested) {
      if (p.isWarm(v)) return warmed.push_back(v);
      if (!tested) p.bit[v] = 0;
      if (seen[v]) return;
      seen[v] = 1, blockDepth[v] = std::min(blockDepth[v], nb);
      if (!leaf(v) || cardCell(v)) p.slot[v] = 0;
    };
    operands(in, [&](uint32_t v) {
      from(v, op == AOp::LogAnd || op == AOp::LogOr || (op == AOp::Select && v == in.a && v != in.b && v != in.c));
    });
    if (op == AOp::Phi && p.decides[i] != kNone32) from(p.decides[i], true);
  }
  if (warmth > 1 &&
      p.pivot !=
          kNone32) {  // a cell is a load, and two and a store where the node is not at 0: what it saves is to be more
    constexpr uint64_t kWarmPerCell = 5;
    uint64_t saved = 0, cells = 0;
    for (uint32_t i = 0; i < n; ++i) {
      if (p.warmed[i]) saved += workOf(i);
      if (p.isWarm(i) && p.slot[i] != kNone32) ++cells;
    }
    if (saved < kWarmPerCell * cells)
      return planSetup(m, deps, domainChecks, skipSysTasks, packed, cardCells, settled, 0);
  }
  p.read = seen;
  for (uint32_t i = 0; i < n; ++i) {  // (i is computed if anything reads it)
    const ir::Inst& in = body.insts[i];
    if (static_cast<AOp>(in.op) != AOp::Div || in.type != Type::Real || !seen[i] || p.is[i] || p.atStart[i] ||
        p.isWarm(i) || deps.dep[in.a].empty())
      continue;
    if (!p.is[in.b] || static_cast<AOp>(body.insts[in.b].op) == AOp::Const) continue;
    if (p.reciprocal.empty()) p.reciprocal.assign(n, kNone32);
    p.reciprocal[in.b] = 0;
  }
  constexpr long kFewBits = 16;  // they are two lines at most as numbers, and nothing to pack
  if (std::ranges::count_if(std::views::iota(0u, n), [&](uint32_t i) { return p.slot[i] != kNone32 && p.bit[i]; }) <=
      kFewBits)
    p.bit.assign(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    if (p.slot[i] == kNone32) p.bit[i] = 0;
    if ((p.slot[i] != kNone32 && !p.isWarm(i)) || p.reciprocalOf(i) != kNone32) work.push_back(i);
  }
  const std::vector<uint32_t> forEntries =
      cardEntries(m, deps, p, EntryTimes(m, deps, loose, [&](uint32_t v) { return p.is[v] && !loose[v]; }));
  if (!work.empty() && p.reciprocal.empty() && p.entries.empty() &&
      std::ranges::all_of(work, [&](uint32_t i) { return static_cast<AOp>(body.insts[i].op) == AOp::Param; })) {
    for (uint32_t i : work) p.slot[i] = kNone32, p.bit[i] = 0;  // nothing but the card: no set-up for that
    return p;
  }
  work.insert(work.end(), forEntries.begin(), forEntries.end());
  p.depth = std::move(blockDepth);
  p.number(nullptr);
  while (!work.empty()) {  // what the set-up computes for them
    const uint32_t i = work.back();
    work.pop_back();
    if (p.needed[i]) continue;
    p.needed[i] = 1;
    const ir::Inst& in = body.insts[i];
    if (!settled.empty() && settled[i] && in.op == ir::kOpPhi) {
      work.push_back(in.a);
      continue;
    }
    operands(in, [&](uint32_t v) { work.push_back(v); });
    if (p.decides[i] != kNone32) work.push_back(p.decides[i]);
    if (static_cast<AOp>(in.op) == AOp::CallN) {
      const Builtin f = static_cast<Builtin>(in.a);
      p.env = p.env || f == Builtin::ParamGiven || f == Builtin::PortConnected || f == Builtin::Mfactor;
    }
  }
  return p;
}

std::vector<uint32_t> cardReads(const AmirModule& m, const SetupPlan* plan) {
  std::vector<uint32_t> card;
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    if (static_cast<AOp>(in.op) == AOp::Param && !(plan && (plan->cached(i) || !plan->read[i]))) card.push_back(in.a);
  }
  std::ranges::sort(card);
  card.erase(std::ranges::unique(card).begin(), card.end());
  return card;
}

void tellTimes(const AmirModule& m, const CfgDeps& D, NodeTable& t) {
  CardOnly cardOnly(m);
  EntryTimes(m, D, looseValues(m, blocksOf(m.body), ir::Dominators(m.body, false)), [&](uint32_t v) {
    return cardOnly(v);
  }).tell(t);
}

}  // namespace vams::be
