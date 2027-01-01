// Evaluating bound expressions: the operators of IEEE 1364-2005 clause 5 on four-state
// values (base/logic.h), and the system functions whose value depends on their
// arguments only. See elab/eval.h.
#include "vams/elab/eval.h"

#include <cmath>
#include <cstring>

#include "vams/elab/systf.h"
#include "vams_gm.h"

namespace vams::elab {

bool ExprEval::elemIndex(const Decl& o, uint32_t indexList, uint32_t& elem) {
  elem = 0;
  uint32_t n = d_.extra[indexList];
  for (uint32_t i = 0; i < n && i < o.dims.size(); ++i) {
    int64_t v = 0;
    if (!evalInt(d_.extra[indexList + 1 + i], v)) return false;
    int64_t off = o.dims[i].offset(v);
    if (off < 0) return false;
    // Elements are stored in declaration order: the left bound first.
    uint32_t pos = o.dims[i].size() - 1 - static_cast<uint32_t>(off);
    elem = elem * o.dims[i].size() + pos;
  }
  return true;
}

bool ExprEval::evalInt(uint32_t expr, int64_t& out) {
  const Expr& e = d_.exprs[expr];
  if (e.isReal()) {
    out = static_cast<int64_t>(std::llround(evalReal(expr)));
    return true;
  }
  bool sgn = e.isSigned();
  LogicVec v = evalVec(expr);
  if (lv::toInt64(v, sgn, out)) return true;
  if (v.hasUnknown()) return false;
  // Wider than 64 bits and not representable: saturate so that range checks fail cleanly.
  out = sgn && v.msb() == Bit::One ? INT64_MIN : INT64_MAX;
  return true;
}

bool ExprEval::evalIndex(uint32_t expr, I128& out) {
  const Expr e = d_.exprs[expr];  // a copy: a constant function binds more expressions while it runs
  if (e.isReal()) {
    int64_t v = 0;
    evalInt(expr, v);
    out = v;
    return true;
  }
  LogicVec v = evalVec(expr);
  if (v.hasUnknown()) return false;
  const bool neg = e.isSigned() && v.msb() == Bit::One;
  if (v.isInline()) {
    const uint64_t above = neg && v.width() < 64 ? ~uint64_t(0) << v.width() : 0;
    out = neg ? static_cast<I128>(static_cast<int64_t>(v.inlineA() | above)) : static_cast<I128>(v.inlineA());
    return true;
  }
  if (neg) v = lv::neg(v);  // the magnitude
  constexpr I128 kClamp = (I128)1 << 100;
  I128 mag = 0;
  for (uint32_t i = v.width(); i-- > 0;) {
    if (v.bit(i) != Bit::One) continue;
    if (i >= 100) {
      mag = kClamp;
      break;
    }
    mag |= (I128)1 << i;
  }
  out = neg ? -mag : mag;
  return true;
}

Bit ExprEval::evalCond(uint32_t expr) {
  if (d_.exprs[expr].isReal()) return evalReal(expr) != 0.0 ? Bit::One : Bit::Zero;
  return lv::truth(evalVec(expr));
}

Value ExprEval::eval(uint32_t expr) {
  Value v;
  if (d_.exprs[expr].isReal()) {
    v.isReal = true;
    v.r = evalReal(expr);
  } else {
    v.v = evalVec(expr);
  }
  return v;
}

double ExprEval::evalReal(uint32_t id) {
  const Expr e = d_.exprs[id];
  switch (e.op) {
    case EOp::RealConst: return d_.realConsts[e.a];
    case EOp::Read: return readReal(e.a, 0);
    case EOp::ReadElem: {
      uint32_t elem = 0;
      if (!elemIndex(d_.objects[e.a], e.b, elem)) return 0.0;  // an invalid index of a real array reads 0.0
      return readReal(e.a, elem);
    }
    case EOp::ToReal: return lv::toReal(evalVec(e.a), d_.exprs[e.a].isSigned());
    case EOp::Neg: return -evalReal(e.a);
    case EOp::Add: return evalReal(e.a) + evalReal(e.b);
    case EOp::Sub: return evalReal(e.a) - evalReal(e.b);
    case EOp::Mul: return evalReal(e.a) * evalReal(e.b);
    case EOp::Div: return evalReal(e.a) / evalReal(e.b);
    case EOp::Mod: {  // Verilog-AMS LRM 4.2.4: a - trunc(a / b) * b, the sign of a; exact, as in an analog block
      const double a = evalReal(e.a), b = evalReal(e.b);
      if (b == 0.0) modulusByZero(e);
      return vams_gm_fmod(a, b);
    }
    case EOp::Pow: return vams_gm_pow(evalReal(e.a), evalReal(e.b));
    case EOp::Cond: {
      Bit c = evalCond(e.a);
      if (c == Bit::One) return evalReal(e.b);
      if (c == Bit::Zero) return evalReal(e.c);
      evalReal(e.b);  // an ambiguous condition with real operands: both are evaluated, the result is 0 (5.1.13)
      evalReal(e.c);
      return 0.0;
    }
    case EOp::Call: {
      Value v = callFunction(e);
      return v.isReal ? v.r : lv::toReal(v.v, true);
    }
    case EOp::SysCall: {
      Value v = callSystem(id);
      return v.isReal ? v.r : lv::toReal(v.v, true);
    }
    default: return 0.0;
  }
}

LogicVec ExprEval::evalVec(uint32_t id) {
  const Expr e = d_.exprs[id];
  auto bit = [&](Bit b) {
    return LogicVec::fromBit(b);
  };
  switch (e.op) {
    case EOp::Const: return d_.consts[e.a];
    case EOp::RealConst: return lv::fromReal(d_.realConsts[e.a], e.width);
    case EOp::Read: {
      if (d_.objects[e.a].kind == ObjKind::Real) return lv::fromReal(readReal(e.a, 0), e.width);
      return readObject(e.a, 0);
    }
    case EOp::ReadElem: {
      const Decl& o = d_.objects[e.a];
      uint32_t elem = 0;
      if (!elemIndex(o, e.b, elem)) return LogicVec::filled(e.width, Bit::X);
      if (o.kind == ObjKind::Real) return lv::fromReal(readReal(e.a, elem), e.width);
      return readObject(e.a, elem);
    }
    case EOp::BitSel: {
      I128 i = 0;
      if (!evalIndex(e.b, i)) return bit(Bit::X);
      Dim r = dimAt(d_.extra, e.c);
      int64_t off = r.offset(i);
      if (off < 0) return bit(Bit::X);
      return bit(evalVec(e.a).bit(static_cast<uint32_t>(off)));
    }
    case EOp::PartSel: return lv::select(evalVec(e.a), static_cast<int32_t>(e.b), e.width);
    case EOp::IdxPartSel: {
      I128 i = 0;
      if (!evalIndex(e.b, i)) return LogicVec::filled(e.width, Bit::X);
      Dim r = dimAt(d_.extra, e.c);
      return lv::select(evalVec(e.a), r.indexedLow(i, e.width, d_.extra[e.c + 4] != 0), e.width);
    }
    case EOp::Concat: {
      std::vector<LogicVec> parts;
      uint32_t n = d_.extra[e.a];
      parts.reserve(n);
      for (uint32_t i = 0; i < n; ++i) parts.push_back(evalVec(d_.extra[e.a + 1 + i]));
      return lv::concat(parts);
    }
    case EOp::Repl: return lv::replicate(evalVec(e.b), e.a);
    case EOp::Resolve: {
      // Per bit: somebody drives a strong 0 or 1; and (a bufif with an unknown enable, a driver with x) somebody may
      // drive one or not.
      LogicVec r(e.width);
      const uint32_t words = r.words(), n = d_.extra[e.a];
      std::vector<uint64_t> s0(words, 0), s1(words, 0), p0(words, 0), p1(words, 0);
      for (uint32_t i = 0; i < n; i += 2) {
        const LogicVec v = evalVec(d_.extra[e.a + 1 + i]);
        const uint32_t en = d_.extra[e.a + 2 + i];
        const LogicVec g = d_.exprs[en].op == EOp::Empty ? LogicVec() : evalVec(en);
        for (uint32_t w = 0; w < words; ++w) {
          const uint64_t a = v.a()[w], b = v.b()[w];
          if (d_.exprs[en].op == EOp::Empty) {
            s1[w] |= a & ~b, s0[w] |= ~a & ~b, p0[w] |= a & b, p1[w] |= a & b;
            continue;
          }
          const uint64_t on = -(g.a()[0] & ~g.b()[0] & 1), dim = -(g.b()[0] & 1), one = a & ~b,  // (one enable for all)
              zero = ~a & ~b;  // (an input z counts as x)
          s1[w] |= on & one, s0[w] |= on & zero;
          p1[w] |= (on & b) | (dim & ~zero), p0[w] |= (on & b) | (dim & ~one);
        }
      }
      for (uint32_t w = 0; w < words; ++w) {
        const uint64_t top = w + 1 == words && e.width % 64 ? (uint64_t(1) << e.width % 64) - 1 : ~uint64_t(0);
        uint64_t one = s1[w] & ~s0[w] & ~p0[w], zero = s0[w] & ~s1[w] & ~p1[w], none = ~(s0[w] | s1[w] | p0[w] | p1[w]);
        if (e.c == 1 || e.c == 2)
          (e.c == 1 ? one : zero) = ~(e.c == 1 ? s0[w] | p0[w] : s1[w] | p1[w]),
                            none = 0;  // strong or nothing, over a pull
        if (e.c == 3) zero = s0[w];
        if (e.c == 4) one = s1[w];
        const uint64_t x = ~(one | zero | none);
        r.a()[w] = (one | x) & top, r.b()[w] = (none | x) & top;
      }
      return r;
    }
    case EOp::Neg: return lv::neg(evalVec(e.a));
    case EOp::BitNot: return lv::bitNot(evalVec(e.a));
    case EOp::LogNot: return bit(lv::invert(evalCond(e.a)));
    case EOp::RedAnd: return bit(lv::redAnd(evalVec(e.a)));
    case EOp::RedNand: return bit(lv::invert(lv::redAnd(evalVec(e.a))));
    case EOp::RedOr: return bit(lv::redOr(evalVec(e.a)));
    case EOp::RedNor: return bit(lv::invert(lv::redOr(evalVec(e.a))));
    case EOp::RedXor: return bit(lv::redXor(evalVec(e.a)));
    case EOp::RedXnor: return bit(lv::invert(lv::redXor(evalVec(e.a))));
    case EOp::Add: return lv::add(evalVec(e.a), evalVec(e.b));
    case EOp::Sub: return lv::sub(evalVec(e.a), evalVec(e.b));
    case EOp::Mul: return lv::mul(evalVec(e.a), evalVec(e.b));
    case EOp::Div: return lv::div(evalVec(e.a), evalVec(e.b), e.isSigned());
    case EOp::Mod: return lv::mod(evalVec(e.a), evalVec(e.b), e.isSigned());
    case EOp::Pow: return lv::pow(evalVec(e.a), e.isSigned(), evalVec(e.b), e.c != 0);
    case EOp::BitAnd: return lv::bitAnd(evalVec(e.a), evalVec(e.b));
    case EOp::BitOr: return lv::bitOr(evalVec(e.a), evalVec(e.b));
    case EOp::BitXor: return lv::bitXor(evalVec(e.a), evalVec(e.b));
    case EOp::BitXnor: return lv::bitXnor(evalVec(e.a), evalVec(e.b));
    case EOp::LogAnd: {
      Bit a = evalCond(e.a);
      if (a == Bit::Zero) return bit(Bit::Zero);
      return bit(lv::logAnd(a, evalCond(e.b)));
    }
    case EOp::LogOr: {
      Bit a = evalCond(e.a);
      if (a == Bit::One) return bit(Bit::One);
      return bit(lv::logOr(a, evalCond(e.b)));
    }
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge:
    case EOp::Eq:
    case EOp::Ne:
    case EOp::CaseEq:
    case EOp::CaseNe: {
      if (e.c == 2) {  // real comparison
        double a = evalReal(e.a), b = evalReal(e.b);
        bool r = e.op == EOp::Lt   ? a < b
                 : e.op == EOp::Le ? a <= b
                 : e.op == EOp::Gt ? a > b
                 : e.op == EOp::Ge ? a >= b
                 : e.op == EOp::Eq ? a == b
                                   : a != b;
        return bit(r ? Bit::One : Bit::Zero);
      }
      LogicVec a = evalVec(e.a), b = evalVec(e.b);
      bool sgn = e.c == 1;
      switch (e.op) {
        case EOp::Lt: return bit(lv::lt(a, b, sgn));
        case EOp::Le: return bit(lv::le(a, b, sgn));
        case EOp::Gt: return bit(lv::lt(b, a, sgn));
        case EOp::Ge: return bit(lv::le(b, a, sgn));
        case EOp::Eq: return bit(lv::eq(a, b));
        case EOp::Ne: return bit(lv::invert(lv::eq(a, b)));
        case EOp::CaseEq: return bit(lv::caseEq(a, b) ? Bit::One : Bit::Zero);
        default: return bit(lv::caseEq(a, b) ? Bit::Zero : Bit::One);
      }
    }
    case EOp::Shl:
    case EOp::Shr:
    case EOp::AShl:
    case EOp::AShr: {
      LogicVec a = evalVec(e.a), b = evalVec(e.b);
      if (b.hasUnknown()) return LogicVec::filled(e.width, Bit::X);  // an x or z in the amount: x (5.1.12)
      uint64_t n = 0;
      if (!lv::toUint64(b, n)) n = UINT64_MAX;
      if (e.op == EOp::Shl || e.op == EOp::AShl) return lv::shl(a, n);
      return e.op == EOp::AShr && e.isSigned() ? lv::ashr(a, n) : lv::shr(a, n);
    }
    case EOp::Cond: {
      Bit c = evalCond(e.a);
      if (c == Bit::One) return evalVec(e.b);
      if (c == Bit::Zero) return evalVec(e.c);
      return lv::merge(evalVec(e.b), evalVec(e.c));  // Table 5-21
    }
    case EOp::Resize: return lv::resize(evalVec(e.a), e.width, e.isSigned());
    case EOp::ToVec: return lv::fromReal(evalReal(e.a), e.width);
    case EOp::ToReal: return lv::fromReal(evalReal(id), e.width);
    case EOp::Call: {
      Value v = callFunction(e);
      return v.isReal ? lv::fromReal(v.r, e.width) : lv::resize(v.v, e.width, e.isSigned());
    }
    case EOp::SysCall: {
      Value v = callSystem(id);
      return v.isReal ? lv::fromReal(v.r, e.width) : lv::resize(v.v, e.width, e.isSigned());
    }
    case EOp::Scope:
    case EOp::Empty: return LogicVec::filled(e.width ? e.width : 1, Bit::X);
  }
  return LogicVec::filled(e.width, Bit::X);
}

bool ExprEval::pureSysCall(const Expr& e, Value& r) {
  Sys id = static_cast<Sys>(e.a);
  uint32_t n = d_.extra[e.b];
  auto arg = [&](uint32_t i) {
    return d_.extra[e.b + 1 + i];
  };
  auto present = [&](uint32_t i) {
    return i < n && d_.exprs[arg(i)].op != EOp::Empty;
  };
  auto integer = [&](int64_t v) {
    r = Value{};
    r.v = LogicVec::fromInt(32, v);
    return true;
  };
  auto real = [&](double v) {
    r = Value{};
    r.isReal = true;
    r.r = v;
    return true;
  };
  auto realArg = [&](uint32_t i) -> double {
    if (!present(i)) return 0.0;
    uint32_t x = arg(i);
    return d_.exprs[x].isReal() ? evalReal(x) : lv::toReal(evalVec(x), d_.exprs[x].isSigned());
  };
  switch (id) {
    case Sys::Rtoi: {
      double d = std::trunc(realArg(0));
      r = Value{};
      r.v = std::isfinite(d) && std::fabs(d) < 9.2e18 ? LogicVec::fromInt(32, static_cast<int64_t>(d))
                                                      : LogicVec::filled(32, Bit::X);
      return true;
    }
    case Sys::Itor: {  // of an integer: a real is converted to one first (17.8, 4.8.2)
      const double d = realArg(0);
      return real(!d_.exprs[arg(0)].isReal() ? d : std::isfinite(d) ? std::round(d) : 0.0);
    }
    case Sys::Realtobits: {
      double d = realArg(0);
      uint64_t bits;
      std::memcpy(&bits, &d, sizeof bits);
      r = Value{};
      r.v = LogicVec(64, bits);
      return true;
    }
    case Sys::Bitstoreal: {
      uint64_t bits = 0;
      if (present(0) && !d_.exprs[arg(0)].isReal()) {
        LogicVec v = lv::resize(evalVec(arg(0)), 64, false);
        bits = v.a()[0] & ~v.b()[0];
      }
      double d;
      std::memcpy(&d, &bits, sizeof d);
      return real(d);
    }
    case Sys::Signed:
    case Sys::Unsigned:
      r = Value{};
      r.v = present(0) ? evalVec(arg(0)) : LogicVec::filled(1, Bit::X);
      return true;
    case Sys::Clog2: {
      if (!present(0)) return integer(0);
      LogicVec v = d_.exprs[arg(0)].isReal() ? lv::fromReal(evalReal(arg(0)), 64) : evalVec(arg(0));
      if (v.hasUnknown()) {
        r = Value{};
        r.v = LogicVec::filled(32, Bit::X);
        return true;
      }
      // ceil(log2(v)) of the value read as unsigned: the position above the top bit of v - 1.
      if (v.isZero()) return integer(0);
      LogicVec m = lv::sub(v, LogicVec(v.width(), 1));
      int64_t bits = 0;
      for (uint32_t i = m.width(); i-- > 0;)
        if (m.bit(i) == Bit::One) {
          bits = i + 1;
          break;
        }
      return integer(bits);
    }
    case Sys::Ln: return real(vams_gm_log(realArg(0)));
    case Sys::Log10: return real(vams_gm_log10(realArg(0)));
    case Sys::Exp: return real(vams_gm_exp(realArg(0)));
    case Sys::Sqrt: return real(std::sqrt(realArg(0)));
    case Sys::Pow: return real(vams_gm_pow(realArg(0), realArg(1)));
    case Sys::Floor: return real(std::floor(realArg(0)));
    case Sys::Ceil: return real(std::ceil(realArg(0)));
    case Sys::Sin: return real(vams_gm_sin(realArg(0)));
    case Sys::Cos: return real(vams_gm_cos(realArg(0)));
    case Sys::Tan: return real(vams_gm_tan(realArg(0)));
    case Sys::Asin: return real(vams_gm_asin(realArg(0)));
    case Sys::Acos: return real(vams_gm_acos(realArg(0)));
    case Sys::Atan: return real(vams_gm_atan(realArg(0)));
    case Sys::Atan2: return real(vams_gm_atan2(realArg(0), realArg(1)));
    case Sys::Hypot: return real(vams_gm_hypot(realArg(0), realArg(1)));
    case Sys::Sinh: return real(vams_gm_sinh(realArg(0)));
    case Sys::Cosh: return real(vams_gm_cosh(realArg(0)));
    case Sys::Tanh: return real(vams_gm_tanh(realArg(0)));
    case Sys::Asinh: return real(vams_gm_asinh(realArg(0)));
    case Sys::Acosh: return real(vams_gm_acosh(realArg(0)));
    case Sys::Atanh: return real(vams_gm_atanh(realArg(0)));
    case Sys::Ln1p: return real(vams_gm_log1p(realArg(0)));  // Verilog-AMS 9.14
    case Sys::Expm1: return real(vams_gm_expm1(realArg(0)));
    case Sys::Abs:
    case Sys::Min:
    case Sys::Max: {  // x < 0 ? -x : x, x < y ? x : y, x > y ? x : y, each argument read once
      if (e.isReal()) {
        const double x = realArg(0), y = id == Sys::Abs ? 0.0 : realArg(1);
        const bool first = id == Sys::Max ? x > y : x < y;
        return real(id == Sys::Abs ? (first ? -x : x) : first ? x : y);
      }
      const LogicVec x = evalVec(arg(0)), y = id == Sys::Abs ? LogicVec(e.width, 0) : evalVec(arg(1));
      const LogicVec other = id == Sys::Abs ? lv::neg(x) : y;
      r = Value{};
      if (x.hasUnknown() || y.hasUnknown()) return r.v = lv::merge(x, other), true;  // Table 5-21
      const int order = lv::compare(x, y, e.isSigned());
      const bool takeFirst = id == Sys::Abs ? order >= 0 : id == Sys::Max ? order > 0 : order < 0;
      r.v = takeFirst ? x : other;
      return true;
    }
    default: return false;
  }
}

}  // namespace vams::elab
