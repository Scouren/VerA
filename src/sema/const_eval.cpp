#include "vams/sema/const_eval.h"

#include "vams/base/int_semantics.h"
#include "vams_gm.h"

#include <cmath>

namespace vams {
namespace {

using Result = std::expected<ConstValue, ConstEvalError>;

// LongNorm: the low bits of v that `shape` has, extended by its signedness.
int64_t normLong(int64_t v, uint32_t shape) {
  const uint32_t w = HModule::widthOf(shape);
  if (w >= 64 || w == 0) return v;
  uint64_t mask = (uint64_t(1) << w) - 1, u = static_cast<uint64_t>(v) & mask;
  if ((shape & HModule::kSignedShape) && (u >> (w - 1)) & 1) u |= ~mask;
  return static_cast<int64_t>(u);
}

struct Evaluator {
  const HModule& m;
  std::span<const ConstValue> params;
  const InternPool& pool;
  StringInterner& strings;
  uint32_t steps = 0;

  static std::unexpected<ConstEvalError> fail(ConstEvalError::Kind k, HExprId e) {
    return std::unexpected(ConstEvalError{k, e});
  }
  // "Already diagnosed": the operand is poisoned, nothing more to report.
  static std::unexpected<ConstEvalError> poisoned() { return std::unexpected(ConstEvalError{}); }

  Result eval(HExprId e) {
    if (++steps > kConstEvalStepLimit) return fail(ConstEvalError::StepLimit, e);
    HOp op = m.op(e);
    Type type = m.type(e);
    // EXTEND(hir-op): compile-time meaning of a new HIR operation.
    switch (op) {
      case HOp::Error: return poisoned();
      case HOp::Const: return pool.value(InternId(m.a(e)));
      case HOp::ParamRef:
        if (m.a(e) >= params.size() || params[m.a(e)].type == Type::Error) return poisoned();
        return params[m.a(e)];
      case HOp::IntImm: return ConstValue::integer(static_cast<int32_t>(m.a(e)));
      case HOp::VarIndex:
      case HOp::UserCall:
      case HOp::VarRef:
      case HOp::SignalRef:
      case HOp::NetRef:
      case HOp::Potential:
      case HOp::Flow:
      case HOp::PortFlow: return fail(ConstEvalError::NotConstant, e);
      case HOp::LongNorm: {
        Result x = eval(HExprId(m.a(e)));
        if (!x) return x;
        return ConstValue::wide(normLong(x->i, m.b(e)));
      }
      case HOp::Cvt:
      case HOp::Bitcast: {
        Result x = eval(HExprId(m.a(e)));
        if (!x) return x;
        if (op == HOp::Bitcast)
          return type == Type::Long ? ConstValue::wide(std::bit_cast<int64_t>(x->r))
                                    : ConstValue::real(std::bit_cast<double>(x->i));
        switch (type) {
          case Type::Long:
            return ConstValue::wide(x->type == Type::Real      ? realToInt64(x->r)
                                    : x->type == Type::Integer ? wrapInt32(x->i)
                                                               : x->i);
          case Type::Integer: return ConstValue::integer(x->type == Type::Real ? realToInt32(x->r) : wrapInt32(x->i));
          case Type::Real: return ConstValue::real(x->asReal());
          default: return poisoned();
        }
      }
      case HOp::Neg:
      case HOp::LogNot:
      case HOp::BitNot:
      case HOp::IntToReal:
      case HOp::RealToInt: {
        Result x = eval(HExprId(m.a(e)));
        if (!x) return x;
        if (type == Type::Long)
          return ConstValue::wide(op == HOp::Neg ? subInt64(0, x->i) : op == HOp::BitNot ? ~x->i : x->i == 0);
        switch (op) {
          case HOp::Neg:
            return x->type == Type::Integer ? ConstValue::integer(wrapInt32(-x->i)) : ConstValue::real(-x->r);
          case HOp::LogNot: return ConstValue::integer(x->asReal() == 0.0);
          case HOp::BitNot: return ConstValue::integer(~x->i);
          case HOp::IntToReal: return ConstValue::real(x->asReal());
          default: return ConstValue::integer(x->type == Type::Integer ? x->i : realToInt32(x->r));
        }
      }
      case HOp::LogAnd:
      case HOp::LogOr: {  // the second operand is not evaluated if the first decides (LRM 4.2.3)
        for (uint32_t operand : {m.a(e), m.b(e)}) {
          Result x = eval(HExprId(operand));
          if (!x) return x;
          if ((x->asReal() != 0.0) == (op == HOp::LogOr)) return ConstValue::integer(op == HOp::LogOr);
        }
        return ConstValue::integer(op == HOp::LogAnd);
      }
      case HOp::Add:
      case HOp::Sub:
      case HOp::Mul:
      case HOp::Div:
      case HOp::Mod:
      case HOp::Pow:
      case HOp::CmpLt:
      case HOp::CmpLe:
      case HOp::CmpGt:
      case HOp::CmpGe:
      case HOp::CmpEq:
      case HOp::CmpNe:
      case HOp::BitAnd:
      case HOp::BitOr:
      case HOp::BitXor:
      case HOp::Shl:
      case HOp::Shr:
      case HOp::AShr:
      case HOp::UDiv:
      case HOp::UMod: {
        Result x = eval(HExprId(m.a(e)));
        if (!x) return x;
        Result y = eval(HExprId(m.b(e)));
        if (!y) return y;
        if (type == Type::Long) {  // 64-bit operands (sema converted both)
          int64_t a = x->i, b = y->i;
          switch (op) {
            case HOp::Add: return ConstValue::wide(addInt64(a, b));
            case HOp::Sub: return ConstValue::wide(subInt64(a, b));
            case HOp::Mul: return ConstValue::wide(mulInt64(a, b));
            case HOp::Div:
              if (b == 0) return fail(ConstEvalError::DivByZero, e);
              return ConstValue::wide(divInt64(a, b));
            case HOp::Mod:
              if (b == 0) return fail(ConstEvalError::DivByZero, e);
              return ConstValue::wide(modInt64(a, b));
            case HOp::UDiv:
            case HOp::UMod:
              if (b == 0) return fail(ConstEvalError::DivByZero, e);
              return ConstValue::wide(op == HOp::UDiv ? udivInt64(a, b) : umodInt64(a, b));
            case HOp::Pow: return ConstValue::wide(powInt64(a, b));
            case HOp::CmpLt: return ConstValue::wide(a < b);
            case HOp::CmpLe: return ConstValue::wide(a <= b);
            case HOp::CmpGt: return ConstValue::wide(a > b);
            case HOp::CmpGe: return ConstValue::wide(a >= b);
            case HOp::CmpEq: return ConstValue::wide(a == b);
            case HOp::CmpNe: return ConstValue::wide(a != b);
            case HOp::BitAnd: return ConstValue::wide(a & b);
            case HOp::BitOr: return ConstValue::wide(a | b);
            case HOp::BitXor: return ConstValue::wide(a ^ b);
            case HOp::Shl: return ConstValue::wide(shlInt64(a, b));
            case HOp::Shr: return ConstValue::wide(lshrInt64(a, b));
            default: return ConstValue::wide(ashrInt64(a, b));
          }
        }
        if (x->type == Type::String || y->type == Type::String) return stringComparison(e, *x, *y);
        double a = x->asReal(), b = y->asReal();
        bool ints = x->type == Type::Integer && y->type == Type::Integer;
        ConstValue out;
        switch (op) {
          case HOp::Add: out = ints ? ConstValue::integer(wrapInt32(x->i + y->i)) : ConstValue::real(a + b); break;
          case HOp::Sub: out = ints ? ConstValue::integer(wrapInt32(x->i - y->i)) : ConstValue::real(a - b); break;
          case HOp::Mul:
            out = ints ? ConstValue::integer(
                             wrapInt32(static_cast<int64_t>(static_cast<uint64_t>(x->i) * static_cast<uint64_t>(y->i))))
                       : ConstValue::real(a * b);
            break;
          case HOp::Div:
            if (b == 0.0) return fail(ConstEvalError::DivByZero, e);
            out = ints ? ConstValue::integer(wrapInt32(x->i / y->i)) : ConstValue::real(a / b);
            break;
          case HOp::Mod:
            if (b == 0.0) return fail(ConstEvalError::DivByZero, e);
            out = ints ? ConstValue::integer(x->i % y->i) : ConstValue::real(vams_gm_fmod(a, b));
            break;
          case HOp::Pow:
            out = ints ? ConstValue::integer(powInt32(x->i, y->i)) : ConstValue::real(vams_gm_pow(a, b));
            break;
          case HOp::CmpLt: out = ConstValue::integer(a < b); break;
          case HOp::CmpLe: out = ConstValue::integer(a <= b); break;
          case HOp::CmpGt: out = ConstValue::integer(a > b); break;
          case HOp::CmpGe: out = ConstValue::integer(a >= b); break;
          case HOp::CmpEq: out = ConstValue::integer(a == b); break;
          case HOp::CmpNe: out = ConstValue::integer(a != b); break;
          case HOp::BitAnd: out = ConstValue::integer(x->i & y->i); break;
          case HOp::BitOr: out = ConstValue::integer(x->i | y->i); break;
          case HOp::BitXor: out = ConstValue::integer(x->i ^ y->i); break;
          default: std::unreachable();  // the shifts and the unsigned division are of type Long
        }
        return convertConst(out, type);
      }
      case HOp::Select: {
        Result c = eval(HExprId(m.a(e)));
        if (!c) return c;
        uint32_t x = m.b(e);
        return eval(HExprId(m.extra[c->asReal() != 0.0 ? x : x + 1]));
      }
      case HOp::Call: {
        Builtin b = static_cast<Builtin>(m.a(e));
        if (type == Type::String) return stringCall(e, b);
        if (!isPureMath(b)) return fail(ConstEvalError::NotConstant, e);
        uint32_t x = m.b(e), n = m.extra[x];
        std::vector<double> args;
        for (uint32_t i = 0; i < n; ++i) {
          Result a = eval(HExprId(m.extra[x + 1 + i]));
          if (!a) return a;
          args.push_back(a->asReal());
        }
        double v = evalBuiltinN(b, args);
        return type == Type::Integer ? ConstValue::integer(wrapInt32(static_cast<int64_t>(v))) : ConstValue::real(v);
      }
      case HOp::Count_: break;
    }
    std::unreachable();
  }

  // The order of two strings is that of their characters (LRM Table 3-3).
  Result stringComparison(HExprId e, const ConstValue& x, const ConstValue& y) {
    if (x.type != y.type) return fail(ConstEvalError::NotConstant, e);
    const auto order = strings.str(x.s) <=> strings.str(y.s);
    switch (m.op(e)) {
      case HOp::CmpEq: return ConstValue::integer(order == 0);
      case HOp::CmpNe: return ConstValue::integer(order != 0);
      case HOp::CmpLt: return ConstValue::integer(order < 0);
      case HOp::CmpLe: return ConstValue::integer(order <= 0);
      case HOp::CmpGt: return ConstValue::integer(order > 0);
      case HOp::CmpGe: return ConstValue::integer(order >= 0);
      default: return fail(ConstEvalError::NotConstant, e);
    }
  }

  // What sema makes of the concatenation and the replication of strings (LRM Table 3-3): `$sformat` with a format of
  // `%s` only, and StrRepeat(string, count).
  Result stringCall(HExprId e, Builtin b) {
    constexpr size_t kLongest = size_t(1) << 20;  // characters of a constant string
    const uint32_t list = m.b(e), n = m.extra[list];
    std::vector<ConstValue> args;
    for (uint32_t i = 0; i < n; ++i) {
      const HExprId arg(m.extra[list + 1 + i]);
      if (!arg.valid()) return fail(ConstEvalError::NotConstant, e);
      Result a = eval(arg);
      if (!a) return a;
      args.push_back(*a);
    }
    std::string text;
    if (b == Builtin::StrRepeat && n == 2 && args[0].type == Type::String && args[1].type == Type::Integer) {
      const std::string once(strings.str(args[0].s));
      const uint64_t count = args[1].i > 0 && !once.empty() ? static_cast<uint64_t>(args[1].i) : 0;
      if (count * once.size() > kLongest) return fail(ConstEvalError::StepLimit, e);
      for (uint64_t k = 0; k < count; ++k) text += once;
      return ConstValue::string(strings.intern(text));
    }
    if (b != Builtin::SFormat || n == 0 || args[0].type != Type::String) return fail(ConstEvalError::NotConstant, e);
    const std::string_view format = strings.str(args[0].s);
    if (format.size() != 2 * size_t(n - 1)) return fail(ConstEvalError::NotConstant, e);
    for (uint32_t i = 1; i < n; ++i)
      if (format.substr(2 * size_t(i - 1), 2) != "%s" || args[i].type != Type::String)
        return fail(ConstEvalError::NotConstant, e);
    for (uint32_t i = 1; i < n; ++i) text += strings.str(args[i].s);
    return text.size() > kLongest ? Result(fail(ConstEvalError::StepLimit, e))
                                  : Result(ConstValue::string(strings.intern(text)));
  }
};

}  // namespace

ConstValue convertConst(const ConstValue& v, Type to) {
  if (v.type == to && to != Type::Integer) return v;  // most values of parameters
  if (!v.isNumeric()) return v;
  if (v.type == to) return ConstValue::integer(wrapInt32(v.i));  // 32'hFFFFFFFF is -1
  if (to == Type::Real) return ConstValue::real(v.asReal());
  if (to == Type::Integer)
    return ConstValue::integer(wrapInt32(v.type == Type::Real ? realToInt64(v.r) : v.i));
  if (to == Type::Long) return ConstValue::wide(v.type == Type::Real ? realToInt64(v.r) : v.i);
  return v;
}

std::expected<ConstValue, ConstEvalError> evalConst(const HModule& m, HExprId e, std::span<const ConstValue> params,
                                                    const InternPool& pool, StringInterner& strings) {
  return Evaluator{m, params, pool, strings}.eval(e);
}

void evalModuleParams(const HModule& m, const InternPool& pool, StringInterner& strings,
                      std::span<const ParamOverride> overrides, std::vector<ConstValue>& out,
                      std::vector<ParamIssue>& issues) {
  out.clear();
  for (uint32_t i = 0; i < m.params.size(); ++i) {
    const HParam& p = m.params[i];
    ConstValue v;
    bool overridden = false;
    for (const ParamOverride& o : overrides)
      if (o.name == p.name) {
        v = convertConst(o.value, p.type);
        overridden = true;
      }
    if (!overridden && p.init.valid()) {
      if (auto r = evalConst(m, p.init, out, pool, strings))
        v = convertConst(*r, p.type);
      else if (r.error().kind != ConstEvalError::None)
        issues.push_back(ParamIssue{ParamIssue::EvalFailed, ParamId(i), r.error()});
    }
    if (!p.allows(v)) issues.push_back(ParamIssue{ParamIssue::OutOfRange, ParamId(i), ConstEvalError{}});
    out.push_back(v);
  }
}

}  // namespace vams
