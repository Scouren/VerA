// Analog operators and event functions (LRM 4.5, 5.10.3): the rules on their control arguments and vectors, and on the
// conditions they stand under (4.5.15).
#include "analyzer.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include "vams/sim/filters.h"
#include "vams/sim/format.h"

namespace vams::sema {

// Whether an expression reads the solution: a probe, an analog operator, or a variable assigned from one (so far). One
// rare check asks, so the assignments are looked at when it does, in their order.
bool Analyzer::readsSolution(HExprId e) {
  for (; solutionStmts_ < m_.stmts.size(); ++solutionStmts_) {
    HStmtKind k = m_.stmts.at<HModule::SKind>(solutionStmts_);
    HExprId value(m_.stmts.at<HModule::SB>(solutionStmts_));
    if ((k == HStmtKind::Assign || k == HStmtKind::AssignIndex) && value.valid() && readsSolution(value, 0))
      solutionVars_.insert(m_.stmts.at<HModule::SA>(solutionStmts_));
  }
  return readsSolution(e, 0);
}

bool Analyzer::readsSolution(HExprId e, int depth) const {
  if (!e.valid() || depth > 256) return false;
  switch (m_.op(e)) {
    case HOp::Potential:
    case HOp::Flow:
    case HOp::PortFlow: return true;
    case HOp::VarRef:
    case HOp::VarIndex:
      return solutionVars_.count(m_.a(e)) != 0 ||
             (m_.op(e) == HOp::VarIndex && readsSolution(HExprId(m_.b(e)), depth + 1));
    case HOp::Call:
    case HOp::UserCall: {
      uint32_t x = m_.b(e);
      if (x >= m_.extra.size()) return false;
      for (uint32_t k = 0; k < m_.extra[x]; ++k)
        if (readsSolution(HExprId(m_.extra[x + 1 + k]), depth + 1)) return true;
      return false;
    }
    case HOp::Select: {  // a = condition, b = extra -> (then, else)
      uint32_t x = m_.b(e);
      return readsSolution(HExprId(m_.a(e)), depth + 1) ||
             (x + 1 < m_.extra.size() &&
              (readsSolution(HExprId(m_.extra[x]), depth + 1) || readsSolution(HExprId(m_.extra[x + 1]), depth + 1)));
    }
    default: break;
  }
  HShape s = info(m_.op(e)).shape;
  if (s == HShape::Unary) return readsSolution(HExprId(m_.a(e)), depth + 1);
  if (s == HShape::Binary)
    return readsSolution(HExprId(m_.a(e)), depth + 1) || readsSolution(HExprId(m_.b(e)), depth + 1);
  return false;
}

bool Analyzer::paramValued(HExprId e, ScratchVec<uint32_t>& vars) const {
  if (!has(e, kVarying)) return true;
  if (has(e, kReadsMore)) return false;
  switch (m_.op(e)) {  // constants, parameters and at least one variable
    case HOp::VarRef:
      if (m_.a(e) < varState_.size() && varState_[m_.a(e)] == 1) {
        vars.push_back(m_.a(e));
        return true;
      }
      return false;
    case HOp::Select:
      return paramValued(HExprId(m_.a(e)), vars) && paramValued(HExprId(m_.extra[m_.b(e)]), vars) &&
             paramValued(HExprId(m_.extra[m_.b(e) + 1]), vars);
    default:
      return paramValued(HExprId(m_.a(e)), vars) &&
             (info(m_.op(e)).shape != HShape::Binary || paramValued(HExprId(m_.b(e)), vars));
  }
}

void Analyzer::noteAssign(uint32_t var, HExprId value) {
  if (varState_.size() <= var) varState_.resize(m_.vars.size() > var ? m_.vars.size() : var + 1, 0);
  ScratchVec<uint32_t> vars;
  bool constant = !isError(value) && paramValued(value, vars);
  varState_[var] = constant && varState_[var] != 2 ? 1 : 2;
}

// `arms`: the context of what runs only if `cond` says so (`if`, `case`, `?:`). An analog operator
// may be there if the condition cannot change during a simulation (LRM 4.5.15).
void Analyzer::conditionedBy(HExprId cond, uint32_t condTok, Ctx& arms) {
  if (!isError(cond) && isConstant(cond)) return;
  ScratchVec<uint32_t> vars;
  if (arms.mode == Ctx::Analog && !isError(cond) && paramValued(cond, vars)) {
    provisional_.push_back(Provisional{std::move(vars), condTok, arms.provisional});
    arms.provisional = static_cast<uint32_t>(provisional_.size() - 1);
    return;
  }
  ++arms.condDepth;
  arms.condTok = condTok;
}

// At the end of the module: the variables of those conditions that are assigned anything else.
void Analyzer::checkProvisional() {
  if (provisionalOps_.empty()) return;
  for (uint32_t st = 0; st < m_.stmts.size();
       ++st) {  // every assignment, however it was made (function outputs, tasks)
    const HStmtKind k = m_.stmts.at<HModule::SKind>(st);
    const uint32_t var = m_.stmts.at<HModule::SA>(st);
    if (var >= varState_.size() || varState_[var] != 1) continue;
    ScratchVec<uint32_t> vars;
    if (k == HStmtKind::AssignIndex ||
        (k == HStmtKind::Assign && !paramValued(HExprId(m_.stmts.at<HModule::SB>(st)), vars)))
      varState_[var] = 2;
  }
  auto changes = [&](uint32_t v) {
    return v < varState_.size() && varState_[v] == 2;
  };
  for (const ProvisionalOp& o : provisionalOps_)
    for (uint32_t p = o.under; p != kNone32; p = provisional_[p].enclosing) {
      if (std::ranges::none_of(provisional_[p].vars, changes)) continue;
      c_.diags.report(DiagId::SemaAnalogOpInConditional, DiagSpan::token(o.tok))
          .arg(info(o.op).spelling)
          .label("this operator keeps state between time steps")
          .secondary(DiagSpan::token(provisional_[p].condTok), "so it must not depend on this condition")
          .note("a variable of the condition is assigned a value that can change during the simulation");
      break;
    }
}

// `default_transition t (LRM 10.3): the rise and fall time of a transition() that gives
// none, or gives 0. The directive in force is the last one before the call (`resetall
// ends it).
void Analyzer::applyDefaultTransition(ScratchVec<uint32_t>& ids, uint32_t tok, NodeId n) {
  double d = 0.0;
  for (const TokenStream::Mark& m : c_.ts.marks) {
    if (m.token > tok) break;
    if (m.kind == TokenStream::Mark::Resetall) d = 0.0;
    if (m.kind == TokenStream::Mark::DefaultTransition || m.kind == TokenStream::Mark::FlatTransition)
      d = std::bit_cast<double>(static_cast<uint64_t>(static_cast<uint32_t>(m.a)) |
                                static_cast<uint64_t>(static_cast<uint32_t>(m.b)) << 32);
  }
  if (!(d > 0.0)) return;
  auto real = [&](double v) {
    return realImm(v, n);
  };
  auto orDefault = [&](uint32_t id) {  // e == 0 ? d : e
    HExprId e(id);
    if (!e.valid()) return real(d).v;
    HExprId zero = add(HOp::CmpEq, Type::Integer, e.v, real(0.0).v, n);
    return select(zero, real(d), e, Type::Real, n).v;
  };
  if (ids.size() < 2) ids.push_back(real(0.0).v);  // td
  if (ids.size() < 3)
    ids.push_back(real(d).v);
  else
    ids[2] = orDefault(ids[2]);
  if (ids.size() >= 4) ids[3] = orDefault(ids[3]);
}

// ---- control arguments (LRM 4.5, 5.10.3) ----

namespace {

enum class Range : uint8_t { NonNegative, Positive, AboveZero, BelowZero, Integer, Direction, Sign };

struct ControlRule {
  Builtin op;
  uint8_t arg;
  const char* name;
  Range range;
};

// EXTEND(builtin): what the control arguments of an analog operator or event function may be; checked where the value
// is constant.
constexpr ControlRule kControlRules[] = {
    {Builtin::Idtmod, 2, "modulus", Range::Positive},
    {Builtin::Absdelay, 1, "td", Range::Positive},  // maxdelay: sampled at the start of the analysis (LRM 4.5.14)
    {Builtin::Transition, 1, "td", Range::NonNegative},
    {Builtin::Transition, 2, "rise_time", Range::NonNegative},
    {Builtin::Transition, 3, "fall_time", Range::NonNegative},
    {Builtin::Transition, 4, "time_tol", Range::NonNegative},
    {Builtin::Slew, 1, "max_pos_slew_rate", Range::AboveZero},
    {Builtin::Slew, 2, "max_neg_slew_rate", Range::BelowZero},
    {Builtin::LastCrossing, 1, "direction", Range::Sign},  // LRM 4.5.10
    {Builtin::Cross, 1, "direction", Range::Direction},
    {Builtin::Cross, 2, "time_tol", Range::NonNegative},
    {Builtin::Cross, 3, "expr_tol", Range::NonNegative},
    {Builtin::Cross, 4, "enable", Range::Integer},
    {Builtin::Above, 1, "time_tol", Range::NonNegative},
    {Builtin::Above, 2, "expr_tol", Range::NonNegative},
    {Builtin::Above, 3, "enable", Range::Integer},
    {Builtin::Timer, 2, "time_tol", Range::NonNegative},
    {Builtin::Timer, 3, "enable", Range::Integer},
    {Builtin::Absdelta, 1, "delta", Range::NonNegative},
    {Builtin::Absdelta, 2, "time_tol", Range::NonNegative},
    {Builtin::Absdelta, 3, "expr_tol", Range::NonNegative},
    {Builtin::Absdelta, 4, "enable", Range::Integer},
};

constexpr auto kHasControls = [] {  // by operator: kControlRules has a rule for it
  std::array<bool, kNumBuiltins> has{};
  for (const ControlRule& r : kControlRules) has[idx(r.op)] = true;
  return has;
}();

// What a value outside the range is told; null: it is inside.
const char* outside(Range range, double v) {
  switch (range) {
    case Range::NonNegative: return v < 0.0 ? "must be non-negative" : nullptr;
    case Range::Positive: return !(v > 0.0) ? "must be positive" : nullptr;
    case Range::AboveZero: return !(v > 0.0) ? "must be greater than 0" : nullptr;
    case Range::BelowZero: return !(v < 0.0) ? "must be less than 0" : nullptr;
    case Range::Integer: return v != std::trunc(v) ? "must be an integer" : nullptr;
    case Range::Direction:  // LRM 5.10.3.1: other integers make the function generate no event
      return v != std::trunc(v) ? "must be an integer (-1, 0 or +1 select crossings; any other value none)" : nullptr;
    case Range::Sign: return v != -1.0 && v != 0.0 && v != 1.0 ? "must be -1, 0 or +1" : nullptr;
  }
  return nullptr;
}

bool zerosAsRoots(Builtin b) {
  return b == Builtin::LaplaceZp || b == Builtin::LaplaceZd || b == Builtin::ZiZp || b == Builtin::ZiZd;
}
bool polesAsRoots(Builtin b) {
  return b == Builtin::LaplaceZp || b == Builtin::LaplaceNp || b == Builtin::ZiZp || b == Builtin::ZiNp;
}

}  // namespace

bool Analyzer::argMissing(const BuiltinCall& call, size_t arg, const std::string& name, const char* why) {
  c_.diags.report(DiagId::SemaOperatorArgMissing, spanOf(call, arg)).arg(info(call.b).spelling).arg(name).arg(why);
  return false;
}

bool Analyzer::operatorArgsOk(const BuiltinCall& call) {
  bool ok = !call.omitted(0) || argMissing(call, 0, "expr", "");
  for (const ControlRule& r : kHasControls[idx(call.b)] ? std::span(kControlRules) : std::span<const ControlRule>())
    if (const auto v = r.op == call.b ? constArg(call, r.arg) : std::nullopt)
      if (const char* fault = outside(r.range, *v)) ok = argError(call, r.arg, r.name, fault);
  auto needs = [&](size_t arg, const char* name, const char* why) {
    if (call.omitted(arg)) ok = argMissing(call, arg, name, why);
  };
  switch (call.b) {
    case Builtin::Ddx:  // LRM 4.5.6: the potential of one node or the flow of a branch
      if (call.has(1) && m_.op(HExprId(call.ids[1])) == HOp::Potential && m_.b(HExprId(call.ids[1])) != kNone32)
        ok = argError(call, 1, "the unknown", "must be the potential of a single node, `V(p)`, or a branch flow");
      break;
    case Builtin::InitialStep:
    case Builtin::FinalStep:  // `final_step()`: the parentheses come with analysis names
      if (call.args.empty())
        ok = argError(call, 0, "the analysis list", "must name an analysis when written with parentheses");
      break;
    case Builtin::Absdelay:
      if (const auto td = constArg(call, 1), most = constArg(call, 2); td && most && *td > *most)
        ok = argError(call, 1, "td", "must not exceed maxdelay");
      break;
    case Builtin::Cross:
      if (call.has(2) || call.has(3)) needs(1, "direction", ": a tolerance is given after it");
      if (call.has(3)) needs(2, "time_tol", ": `expr_tol` is given after it");
      break;
    case Builtin::Above:
      if (call.has(2)) needs(1, "time_tol", ": `expr_tol` is given after it");
      break;
    default: break;
  }
  // Null arguments: only the optional controls of cross, above and timer may be blank, and not the last one; what a
  // filter may leave out, filterArgsOk says.
  const size_t last = call.ids.size() - 1;
  if (call.ids.size() > 1 && call.omitted(last) && !(isFilter(call.b) && last <= 2))  // `timer(0, 1n, 1p, )`
    return argMissing(call, last, "#" + std::to_string(last + 1), ": a trailing comma leaves it blank");
  if (call.b == Builtin::Cross || call.b == Builtin::Above || call.b == Builtin::Timer) return ok;
  for (size_t k = isFilter(call.b) ? 3 : 1; k < call.ids.size(); ++k)
    if (call.omitted(k)) ok = argMissing(call, k, "#" + std::to_string(k + 1), "");
  return ok;
}

// ---- Laplace and Z filters (LRM 4.5.11, 4.5.12) ----

// A coefficient or root vector, argument 1 or 2: an array of numbers (A.8.2).
bool Analyzer::filterVector(BuiltinCall& call, size_t arg, Ctx& c) {
  const NodeId at = unwrap(NodeId(call.args[arg]));
  if (ast_.kind(at) == NodeKind::Concat || ast_.kind(at) == NodeKind::Replicate) {
    arrayError(at, "a concatenation is not a coefficient vector", "write the vector as an assignment pattern `'{...}`");
    return false;
  }
  if (!call.vectors) call.vectors.emplace();
  ArrayVal& v = (*call.vectors)[arg - 1];
  v = arrayValue(at, c);
  if (v.ok && v.shape.size() != 1) {
    arrayError(at, "a coefficient vector has one dimension", "not a vector");
    return false;
  }
  v.arrayType = Type::Error;  // coefficients of any numeric type
  return fitArray(v, Type::Real, {static_cast<uint32_t>(v.elems.size())}, at,
                  "argument " + std::to_string(arg + 1) + " of `" + std::string(info(call.b).spelling) + "`");
}

// The rules on the vectors and controls: only a vector of zeros may be null; a denominator is not zero; T > 0,
// tau >= 0. A rule on a value applies when the value is constant.
bool Analyzer::filterArgsOk(const BuiltinCall& call) {
  const Builtin b = call.b;
  const char* const zeros = zerosAsRoots(b) ? "zeros" : "numerator";
  const char* const poles = polesAsRoots(b) ? "poles" : "denominator";
  bool ok = true;
  if (call.omitted(1)) {
    if (!zerosAsRoots(b)) ok = argMissing(call, 1, zeros, ": only a vector of zeros may be null");
  } else if (zerosAsRoots(b)) {
    ok = rootsOk(call, 1, zeros);
  }
  if (call.omitted(2))
    ok = argMissing(call, 2, poles, "");
  else
    ok = (polesAsRoots(b) ? rootsOk(call, 2, poles) : denominatorOk(call)) && ok;
  if (!isZiFilter(b)) return ok;
  if (const auto period = constArg(call, 3); period && !(*period > 0.0))
    ok = argError(call, 3, "T", "the sampling period of a Z filter shall be positive");
  if (const auto tau = constArg(call, 4); tau && *tau < 0.0)
    ok = argError(call, 4, "tau", "the transition time shall not be negative");
  return ok;
}

ScratchVec<std::optional<double>> Analyzer::constValues(const ScratchVec<HExprId>& elems) {
  ScratchVec<std::optional<double>> out;
  for (HExprId e : elems) {
    const auto v = quietConst(e);
    out.push_back(v && v->isNumeric() ? std::optional(v->asReal()) : std::nullopt);
  }
  return out;
}

bool Analyzer::denominatorOk(const BuiltinCall& call) {
  const auto v = constValues((*call.vectors)[1].elems);
  if (std::ranges::all_of(v, [](const auto& x) { return x && *x == 0.0; }))  // also without elements
    return argError(call, 2, "denominator", "must not be zero");
  return !isZiFilter(call.b) || v[0] != 0.0 ||
         argError(call, 2, "denominator", "must have a nonzero first coefficient (the output would depend on itself)");
}

// A vector of roots holds (re, im) pairs, and a complex root comes with its conjugate.
bool Analyzer::rootsOk(const BuiltinCall& call, size_t arg, const char* name) {
  const auto v = constValues((*call.vectors)[arg - 1].elems);
  if (v.size() % 2 != 0)
    return argError(call, arg, name, "must hold (real, imaginary) pairs: it has an odd number of elements");
  bool ok = true;
  const size_t roots = v.size() / 2;
  ScratchVec<bool> paired(roots, false);
  for (size_t i = 0; i < roots; ++i) {
    if (paired[i] || !v[2 * i] || !v[2 * i + 1] || *v[2 * i + 1] == 0.0) continue;
    paired[i] = true;
    const double re = *v[2 * i], im = *v[2 * i + 1], tolerance = 1e-9 * std::max(1.0, std::fabs(re) + std::fabs(im));
    size_t j = 0;
    while (j < roots && (paired[j] || !v[2 * j] || !v[2 * j + 1] || std::fabs(*v[2 * j] - re) > tolerance ||
                         std::fabs(*v[2 * j + 1] + im) > tolerance))
      ++j;
    if (j < roots)
      paired[j] = true;
    else
      ok = argError(call, arg, name,
                    "has the complex root " + formatReal(re) + (im < 0 ? "" : "+") + formatReal(im) +
                        "j with no conjugate partner");
  }
  return ok;
}

// Whether the filter can have a pole at s = 0 or z = 1: no finite gain in DC. What depends on more than constants can
// be anything: a card may move a pole there.
bool Analyzer::poleAtDc(const BuiltinCall& call) {
  const ScratchVec<HExprId>& e = (*call.vectors)[1].elems;
  ScratchVec<std::optional<double>> v = constValues(e);
  for (size_t k = 0; k < v.size(); ++k)
    if (usesParam(e[k])) v[k].reset();
  const bool z = isZiFilter(call.b);
  const auto canBe = [](const std::optional<double>& x, double value) {
    return !x || *x == value;
  };
  if (polesAsRoots(call.b)) {
    for (size_t k = 0; k + 1 < v.size(); k += 2)
      if (canBe(v[k], z ? 1.0 : 0.0) && canBe(v[k + 1], 0.0)) return true;
    return false;
  }
  if (!z) return canBe(v[0], 0.0);
  double sum = 0.0, size = 0.0;
  for (const auto& x : v) {
    if (!x) return true;
    sum += *x, size += std::fabs(*x);
  }
  return sim::isRoundingOf(sum, size);
}

// The call with its vectors flattened: x, length, elements..., length, elements..., the rest; then, for a filter whose
// value is the unknown `own`, the optional arguments it does without and `own`.
HExprId Analyzer::filterCall(const BuiltinCall& call, HExprId own) {
  ScratchVec<uint32_t> ids{call.ids[0]};
  for (const ArrayVal& v : *call.vectors) {
    ids.push_back(toReal(intImm(static_cast<int32_t>(v.elems.size()), call.node)).v);
    for (HExprId e : v.elems) ids.push_back(e.v);
  }
  ids.insert(ids.end(), call.ids.begin() + 3, call.ids.end());
  if (own.valid()) {
    ids.resize(ids.size() + info(call.b).maxArgs - call.ids.size(), kNone32);
    ids.push_back(own.v);
  }
  const HExprId e = callOf(call.b, Type::Real, ids, call.node);
  if (isZiFilter(call.b) && constArg(call, 4) == 0.0) ziZeroTau_.insert(e.v);
  return e;
}

}  // namespace vams::sema
