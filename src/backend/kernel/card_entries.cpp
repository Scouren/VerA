// The entries of the matrix that the card decides (SetupPlan::entries): which of them are one number, and which values
// of the set-up their sums are made of.
#include <array>
#include <functional>
#include <map>
#include <utility>
#include <vector>

#include "setup_plan.h"

namespace vams::be {
namespace {

// The derivatives an entry is the sum of (the four entries of a resistor are two numbers): each term as a sign and an
// expression, the signs moved out of products and sums, which is exact.
class EntrySums {
 public:
  struct Term {
    uint32_t id = 0;  // 0: zero, 1: one, else an expression
    bool minus = false;
    auto operator<=>(const Term&) const = default;
  };
  EntrySums(const AmirModule& m, const CfgDeps& deps)
      : body(m.body), D(deps), n(static_cast<uint32_t>(m.body.insts.size())) {}

  static Term less(Term t) { return Term{t.id, !t.minus}; }
  Term slope(uint32_t i, uint32_t u);        // of the value i by the unknown u
  Term capacitance(uint32_t i, uint32_t u);  // of the charge whose derivative the value i is

 private:
  enum : uint32_t { kProduct, kReciprocal, kQuotient, kSum, kDifference };
  uint32_t expression(uint32_t what, uint32_t a, uint32_t c) {
    return expressions.emplace(std::array{what, a, c}, static_cast<uint32_t>(expressions.size()) + 2).first->second;
  }
  Term scaledBy(uint32_t how, uint32_t value, Term t) {
    return t.id == 0 ? t : Term{expression(how, value, t.id), t.minus};
  }
  Term plus(Term a, Term c) {
    if (c.id == 0) return a;
    return a.id == 0 ? c : Term{expression(a.minus == c.minus ? kSum : kDifference, a.id, c.id), a.minus};
  }

  const ir::Body& body;
  const CfgDeps& D;
  const uint32_t n;
  std::map<std::array<uint32_t, 3>, uint32_t> expressions;
  std::map<std::pair<uint32_t, uint32_t>, Term> known;
};

EntrySums::Term EntrySums::slope(uint32_t i, uint32_t u) {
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
}

EntrySums::Term EntrySums::capacitance(uint32_t i, uint32_t u) {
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
}

// Per row: the contributions to it that are no part of a branch equation.
std::vector<std::vector<uint32_t>> contributionsOf(const AmirModule& m, const CfgDeps& D) {
  std::vector<std::vector<uint32_t>> into(D.nets);
  bool reversed = false;
  for (uint32_t i = 0; i < m.body.insts.size(); ++i)
    if (const ir::Inst& in = m.body.insts[i];
        static_cast<AOp>(in.op) == AOp::ContribFlow && D.flowOf(in.a, in.b, &reversed) == kNone32)
      for (uint32_t row : {in.a, in.b})
        if (row < D.nets && (into[row].empty() || into[row].back() != i)) into[row].push_back(i);
  return into;
}

// Entry::same and Entry::turned.
void findEqualSums(const AmirModule& m, const CfgDeps& D, const std::vector<std::vector<uint32_t>>& into,
                   std::vector<SetupPlan::Entry>& entries) {
  using Term = EntrySums::Term;
  EntrySums of(m, D);
  std::map<std::vector<Term>, uint32_t> sums;
  for (uint32_t k = 0; k < entries.size(); ++k) {
    SetupPlan::Entry& e = entries[k];
    std::vector<Term> terms;
    for (uint32_t i : into[e.row]) {
      const ir::Inst& in = m.body.insts[i];
      const Term t = e.react ? of.capacitance(in.c, e.col) : of.slope(in.c, e.col);
      if (t.id != 0 && in.a == e.row) terms.push_back(t);
      if (t.id != 0 && in.b == e.row) terms.push_back(EntrySums::less(t));
    }
    std::vector<Term> turned = terms;
    for (Term& t : turned) t = EntrySums::less(t);
    if (const auto other = sums.find(turned); other != sums.end() && !terms.empty()) e.turned = other->second;
    e.same = sums.emplace(std::move(terms), k).first->second;
    if (e.turned != kNone32 && entries[e.same].turned == kNone32 && e.same != k)
      e.turned = kNone32;  // (the turned one is the later of the two)
  }
}

}  // namespace

std::vector<uint32_t> cardEntries(const AmirModule& m, const CfgDeps& D, SetupPlan& p, const EntryTimes& times) {
  std::vector<uint32_t> from;
  for (const auto& [key, time] : times.of)
    if (time == BindingTime::Param || time == BindingTime::Temp)
      p.entries.push_back({std::get<0>(key), std::get<1>(key), std::get<2>(key), 0, 0, kNone32});
  if (p.entries.empty()) return from;
  const std::vector<std::vector<uint32_t>> into = contributionsOf(m, D);
  findEqualSums(m, D, into, p.entries);

  // The values whose derivatives the set-up computes for them, down to those it has.
  const ir::Body& body = m.body;
  p.linear.assign(body.insts.size(), 0);
  std::vector<uint32_t> work;
  std::vector<uint8_t> seen(body.insts.size(), 0);
  auto hasSlope = [&](uint32_t v) {
    return !D.dep[v].empty() && times.slope[v] != BindingTime::Bias;
  };
  auto hasCapacitance = [&](uint32_t v) {
    return D.lin[v] && times.capacitance[v] != BindingTime::Bias;
  };
  for (const SetupPlan::Entry& e : p.entries)
    for (uint32_t i : into[e.row])
      if (const uint32_t v = body.insts[i].c; hasSlope(v) || hasCapacitance(v)) work.push_back(v);
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    if (seen[i]) continue;
    seen[i] = 1;
    const ir::Inst& in = body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    if (hasSlope(i)) p.linear[i] = 1;
    if (op == AOp::Potential || !(p.linear[i] || hasCapacitance(i))) continue;
    for (uint32_t v : {in.a, op == AOp::Neg || op == AOp::Ddt ? kNone32 : in.b})
      if (v != kNone32) (p.is[v] ? from : work).push_back(v);
  }
  return from;
}

}  // namespace vams::be
