// Analog operators and event functions (LRM 4.5, 5.10.3): the rules on their control arguments and vectors, and on the
// conditions they stand under (4.5.15).
#include "analyzer.h"

#include <algorithm>
#include <bit>
#include <cmath>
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
    if (m.kind == TokenStream::Mark::DefaultTransition)
      d = std::bit_cast<double>(static_cast<uint64_t>(static_cast<uint32_t>(m.a)) |
                                static_cast<uint64_t>(static_cast<uint32_t>(m.b)) << 32);
  }
  if (!(d > 0.0)) return;
  auto real = [&](double v) {
    return add(HOp::Const, Type::Real, c_.pool.getReal(v).v, 0, n);
  };
  auto orDefault = [&](uint32_t id) {  // e == 0 ? d : e
    HExprId e(id);
    if (!e.valid()) return real(d).v;
    HExprId zero = add(HOp::CmpEq, Type::Integer, e.v, real(0.0).v, n);
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(real(d).v);
    m_.extra.push_back(e.v);
    return add(HOp::Select, Type::Real, zero.v, x, n).v;
  };
  if (ids.size() < 2) ids.push_back(real(0.0).v);  // td
  if (ids.size() < 3)
    ids.push_back(real(d).v);
  else
    ids[2] = orDefault(ids[2]);
  if (ids.size() >= 4) ids[3] = orDefault(ids[3]);
}

// EXTEND(builtin): the rules on the control arguments of an analog operator or event
// function (LRM 4.5, 5.10.3). A rule on a value applies when the value is constant.
bool Analyzer::operatorArgsOk(Builtin b, const ScratchVec<uint32_t>& ids, std::span<const uint32_t> nodes,
                              NodeId call) {
  const BuiltinInfo& bi = info(b);
  bool ok = true;
  auto has = [&](size_t k) {
    return k < ids.size() && HExprId(ids[k]).valid();
  };
  auto omitted = [&](size_t k) {
    return k < ids.size() && !HExprId(ids[k]).valid();
  };
  auto where = [&](size_t k) {
    return k < nodes.size() ? span(NodeId(nodes[k])) : span(call);
  };
  auto value = [&](size_t k) -> std::optional<double> {
    if (!has(k)) return std::nullopt;
    HExprId e(ids[k]);
    if (m_.op(e) == HOp::RealToInt) e = HExprId(m_.a(e));  // the value as written, before the conversion
    auto v = quietConst(e);
    if (!v || !v->isNumeric()) return std::nullopt;
    return v->asReal();
  };
  auto bad = [&](size_t k, const char* name, std::string what) {
    c_.diags.report(DiagId::SemaOperatorArgValue, where(k)).arg(bi.spelling).arg(name).arg(what);
    ok = false;
  };
  auto required = [&](size_t k, const char* name, std::string why = "") {
    if (!omitted(k)) return;
    c_.diags.report(DiagId::SemaOperatorArgMissing, where(k)).arg(bi.spelling).arg(name).arg(why);
    ok = false;
  };
  auto atLeast0 = [&](size_t k, const char* name) {
    if (auto v = value(k); v && *v < 0.0) bad(k, name, "must be non-negative");
  };
  auto positive = [&](size_t k, const char* name) {
    if (auto v = value(k); v && !(*v > 0.0)) bad(k, name, "must be positive");
  };
  auto direction = [&](size_t k) {
    // LRM 5.10.3.1: an integer; values other than -1, 0 and +1 make the function generate no event.
    if (auto v = value(k); v && *v != std::trunc(*v))
      bad(k, "direction", "must be an integer (-1, 0 or +1 select crossings; any other value none)");
  };
  auto integral = [&](size_t k, const char* name) {
    if (auto v = value(k); v && *v != std::trunc(*v)) bad(k, name, "must be an integer");
  };
  [[maybe_unused]] auto constant = [&](size_t k, const char* name) {
    if (has(k) && !isConstant(HExprId(ids[k]))) {
      c_.diags.report(DiagId::SemaOperatorArgConstant, where(k)).arg(bi.spelling).arg(name);
      ok = false;
    }
  };
  // A string-typed expression where a number is watched (LRM 5.10.3).
  required(0, "expr");
  switch (b) {
    case Builtin::Idtmod: positive(2, "modulus"); break;
    case Builtin::Ddx:  // LRM 4.5.6: the potential of one node or the flow of a branch
      if (has(1) && m_.op(HExprId(ids[1])) == HOp::Potential && m_.b(HExprId(ids[1])) != kNone32)
        bad(1, "the unknown", "must be the potential of a single node, `V(p)`, or a branch flow");
      break;
    case Builtin::InitialStep:
    case Builtin::FinalStep:  // `final_step()`: the parentheses come with analysis names
      if (call.valid() && ast_.kind(call) == NodeKind::Call && nodes.empty())
        bad(0, "the analysis list", "must name an analysis when written with parentheses");
      break;
    case Builtin::Absdelay:
      positive(1, "td");  // maxdelay: a dynamic expression is sampled at the start of the analysis (LRM 4.5.14)
      if (auto td = value(1), mx = value(2); td && mx && *td > *mx) bad(1, "td", "must not exceed maxdelay");
      break;
    case Builtin::Transition:
      atLeast0(1, "td");
      atLeast0(2, "rise_time");
      atLeast0(3, "fall_time");
      atLeast0(4, "time_tol");
      break;
    case Builtin::Slew:
      if (auto v = value(1); v && !(*v > 0.0)) bad(1, "max_pos_slew_rate", "must be greater than 0");
      if (auto v = value(2); v && !(*v < 0.0)) bad(2, "max_neg_slew_rate", "must be less than 0");
      break;
    case Builtin::LastCrossing:  // LRM 4.5.10: +1, -1 or 0
      if (auto v = value(1); v && !(*v == -1.0 || *v == 0.0 || *v == 1.0)) bad(1, "direction", "must be -1, 0 or +1");
      break;
    case Builtin::Cross:
      direction(1);
      atLeast0(2, "time_tol");
      atLeast0(3, "expr_tol");
      integral(4, "enable");
      if (has(2) || has(3)) required(1, "direction", ": a tolerance is given after it");
      if (has(3)) required(2, "time_tol", ": `expr_tol` is given after it");
      break;
    case Builtin::Above:
      atLeast0(1, "time_tol");
      atLeast0(2, "expr_tol");
      integral(3, "enable");
      if (has(2)) required(1, "time_tol", ": `expr_tol` is given after it");
      break;
    case Builtin::Timer:
      atLeast0(2, "time_tol");
      integral(3, "enable");
      break;
    case Builtin::Absdelta:
      atLeast0(1, "delta");
      atLeast0(2, "time_tol");
      atLeast0(3, "expr_tol");
      integral(4, "enable");
      break;
    default: break;
  }
  if (ids.size() > 1 && omitted(ids.size() - 1) &&
      !(isFilter(b) && ids.size() - 1 <= 2)) {  // `timer(0, 1n, 1p, )`: a blank last argument
    c_.diags.report(DiagId::SemaOperatorArgMissing, where(ids.size() - 1))
        .arg(bi.spelling)
        .arg("#" + std::to_string(ids.size()))
        .arg(": a trailing comma leaves it blank");
    return false;
  }
  // Null arguments elsewhere: only the optional controls of cross, above and timer may be blank.
  for (size_t k = 1; k < ids.size(); ++k)
    if (omitted(k) && b != Builtin::Cross && b != Builtin::Above && b != Builtin::Timer &&
        !(isFilter(b) && (k == 1 || k == 2))) {
      c_.diags.report(DiagId::SemaOperatorArgMissing, where(k))
          .arg(bi.spelling)
          .arg("#" + std::to_string(k + 1))
          .arg("");
      ok = false;
    }
  return ok;
}

bool Analyzer::isFilter(Builtin b) {
  switch (b) {
    case Builtin::LaplaceZp:
    case Builtin::LaplaceZd:
    case Builtin::LaplaceNp:
    case Builtin::LaplaceNd:
    case Builtin::ZiZp:
    case Builtin::ZiZd:
    case Builtin::ZiNp:
    case Builtin::ZiNd: return true;
    default: return false;
  }
}

bool Analyzer::isZiFilter(Builtin b) {
  return b == Builtin::ZiZp || b == Builtin::ZiZd || b == Builtin::ZiNp || b == Builtin::ZiNd;
}

// The rules on the vectors and controls of a Laplace or Z filter (LRM 4.5.11, 4.5.12):
// only a zero vector may be null; a root vector holds (re, im) pairs, and a complex root
// comes with its conjugate; a denominator is not zero; T > 0, tau >= 0. A rule on a
// value applies when the value is constant.
bool Analyzer::filterArgsOk(Builtin b, const ScratchVec<uint32_t>& ids, std::span<const uint32_t> nodes,
                            const ArrayVal (&vecs)[2], const bool (&vecNull)[2], NodeId call) {
  const BuiltinInfo& bi = info(b);
  bool ok = true;
  bool z = isZiFilter(b);
  bool rootsFirst = b == Builtin::LaplaceZp || b == Builtin::LaplaceZd || b == Builtin::ZiZp || b == Builtin::ZiZd;
  bool rootsSecond = b == Builtin::LaplaceZp || b == Builtin::LaplaceNp || b == Builtin::ZiZp || b == Builtin::ZiNp;
  auto where = [&](size_t k) {
    return k < nodes.size() ? span(NodeId(nodes[k])) : span(call);
  };
  auto bad = [&](size_t k, const char* name, std::string what) {
    c_.diags.report(DiagId::SemaOperatorArgValue, where(k)).arg(bi.spelling).arg(name).arg(what);
    ok = false;
  };
  const char* names[2] = {rootsFirst ? "zeros" : "numerator", rootsSecond ? "poles" : "denominator"};
  for (int k = 0; k < 2; ++k) {
    if (vecNull[k]) {
      if (k == 1 || !rootsFirst) {
        c_.diags.report(DiagId::SemaOperatorArgMissing, where(k + 1))
            .arg(bi.spelling)
            .arg(names[k])
            .arg(k == 0 ? ": only a vector of zeros may be null" : "");
        ok = false;
      }
      continue;
    }
    const ScratchVec<HExprId>& el = vecs[k].elems;
    ScratchVec<std::optional<double>> v;
    for (HExprId e : el) {
      auto cv = quietConst(e);
      v.push_back(cv && cv->isNumeric() ? std::optional<double>(cv->asReal()) : std::nullopt);
    }
    bool roots = k == 0 ? rootsFirst : rootsSecond;
    if (roots) {
      if (el.size() % 2 != 0) {
        bad(k + 1, names[k], "must hold (real, imaginary) pairs: it has an odd number of elements");
        continue;
      }
      // Every complex root needs its conjugate among the others.
      ScratchVec<bool> used(el.size() / 2, false);
      for (size_t i = 0; i < el.size() / 2; ++i) {
        if (used[i] || !v[2 * i] || !v[2 * i + 1] || *v[2 * i + 1] == 0.0) continue;
        bool found = false;
        for (size_t j = 0; j < el.size() / 2 && !found; ++j) {
          if (j == i || used[j] || !v[2 * j] || !v[2 * j + 1]) continue;
          double tol = 1e-9 * std::max(1.0, std::fabs(*v[2 * i]) + std::fabs(*v[2 * i + 1]));
          if (std::fabs(*v[2 * j] - *v[2 * i]) <= tol && std::fabs(*v[2 * j + 1] + *v[2 * i + 1]) <= tol)
            found = used[j] = true;
        }
        used[i] = true;
        if (!found)
          bad(k + 1, names[k],
              "has the complex root " + formatReal(*v[2 * i]) + (*v[2 * i + 1] < 0 ? "" : "+") +
                  formatReal(*v[2 * i + 1]) + "j with no conjugate partner");
      }
    } else if (k == 1) {
      bool allZero = !el.empty();
      for (const auto& x : v) allZero = allZero && x && *x == 0.0;
      if (el.empty() || allZero)
        bad(k + 1, names[k], "must not be zero");
      else if (z && v[0] && *v[0] == 0.0)
        bad(k + 1, names[k], "must have a nonzero first coefficient (the output would depend on itself)");
    }
  }
  if (z) {
    auto value = [&](size_t k) -> std::optional<double> {
      if (k >= ids.size() || !HExprId(ids[k]).valid()) return std::nullopt;
      auto cv = quietConst(HExprId(ids[k]));
      return cv && cv->isNumeric() ? std::optional<double>(cv->asReal()) : std::nullopt;
    };
    if (auto T = value(3); T && !(*T > 0.0)) bad(3, "T", "the sampling period of a Z filter shall be positive");
    if (auto tau = value(4); tau && *tau < 0.0) bad(4, "tau", "the transition time shall not be negative");
  }
  return ok;
}

}  // namespace vams::sema
