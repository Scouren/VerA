#include "vams/sema/const_eval.h"

#include "vams/base/int_semantics.h"

#include <cmath>

namespace vams {
namespace {

using Result = std::expected<ConstValue, ConstEvalError>;

struct Evaluator {
  const HModule& m;
  std::span<const ConstValue> params;
  const InternPool& pool;
  uint32_t steps = 0;

  static std::unexpected<ConstEvalError> fail(ConstEvalError::Kind k, HExprId e) { return std::unexpected(ConstEvalError{k, e}); }
  // "Already diagnosed": the operand is poisoned, nothing more to report.
  static std::unexpected<ConstEvalError> poisoned() { return std::unexpected(ConstEvalError{}); }

  Result eval(HExprId e) {
    if (++steps > kConstEvalStepLimit) return fail(ConstEvalError::StepLimit, e);
    HOp op = m.op(e);
    Type type = m.type(e);
    // EXTEND(hir-op): compile-time meaning of a new HIR operation.
    switch (op) {
      case HOp::Error:
        return poisoned();
      case HOp::Const:
        return pool.value(InternId(m.a(e)));
      case HOp::ParamRef:
        if (m.a(e) >= params.size() || params[m.a(e)].type == Type::Error) return poisoned();
        return params[m.a(e)];
      case HOp::IntImm:   // b = 0: a plain integer; else its width in bits and 0x100 if signed
        if (m.b(e) != 0 && !(m.b(e) & 0x100)) return ConstValue::integer(static_cast<int64_t>(m.a(e)));
        return ConstValue::integer(static_cast<int32_t>(m.a(e)));
      case HOp::VarIndex:
      case HOp::UserCall:
      case HOp::VarRef:
      case HOp::SignalRef:
      case HOp::NetRef:
      case HOp::Potential:
      case HOp::Flow:
      case HOp::PortFlow:
        return fail(ConstEvalError::NotConstant, e);
      case HOp::Neg:
      case HOp::LogNot:
      case HOp::BitNot:
      case HOp::IntToReal:
      case HOp::RealToInt: {
        Result x = eval(HExprId(m.a(e)));
        if (!x) return x;
        switch (op) {
          case HOp::Neg: return x->type == Type::Integer ? ConstValue::integer(wrapInt32(-x->i)) : ConstValue::real(-x->r);
          case HOp::LogNot: return ConstValue::integer(x->asReal() == 0.0);
          case HOp::BitNot: return ConstValue::integer(~x->i);
          case HOp::IntToReal: return ConstValue::real(x->asReal());
          default: return ConstValue::integer(x->type == Type::Integer ? x->i : realToInt32(x->r));
        }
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
      case HOp::LogAnd:
      case HOp::LogOr:
      case HOp::BitAnd:
      case HOp::BitOr:
      case HOp::BitXor: {
        Result x = eval(HExprId(m.a(e)));
        if (!x) return x;
        Result y = eval(HExprId(m.b(e)));
        if (!y) return y;
        if (x->type == Type::String || y->type == Type::String) {   // strings: equal texts are one Symbol (LRM 4.2.14)
          if (x->type == Type::String && y->type == Type::String && (op == HOp::CmpEq || op == HOp::CmpNe))
            return ConstValue::integer((x->s == y->s) == (op == HOp::CmpEq));
          return fail(ConstEvalError::NotConstant, e);
        }
        double a = x->asReal(), b = y->asReal();
        bool ints = x->type == Type::Integer && y->type == Type::Integer;
        ConstValue out;
        switch (op) {
          case HOp::Add: out = ints ? ConstValue::integer(wrapInt32(x->i + y->i)) : ConstValue::real(a + b); break;
          case HOp::Sub: out = ints ? ConstValue::integer(wrapInt32(x->i - y->i)) : ConstValue::real(a - b); break;
          case HOp::Mul: out = ints ? ConstValue::integer(wrapInt32(static_cast<int64_t>(static_cast<uint64_t>(x->i) * static_cast<uint64_t>(y->i)))) : ConstValue::real(a * b); break;
          case HOp::Div:
            if (b == 0.0) return fail(ConstEvalError::DivByZero, e);
            out = ints ? ConstValue::integer(wrapInt32(x->i / y->i)) : ConstValue::real(a / b);
            break;
          case HOp::Mod:
            if (b == 0.0) return fail(ConstEvalError::DivByZero, e);
            out = ints ? ConstValue::integer(x->i % y->i) : ConstValue::real(std::fmod(a, b));
            break;
          case HOp::Pow: out = ints ? ConstValue::integer(powInt32(x->i, y->i)) : ConstValue::real(std::pow(a, b)); break;
          case HOp::CmpLt: out = ConstValue::integer(a < b); break;
          case HOp::CmpLe: out = ConstValue::integer(a <= b); break;
          case HOp::CmpGt: out = ConstValue::integer(a > b); break;
          case HOp::CmpGe: out = ConstValue::integer(a >= b); break;
          case HOp::CmpEq: out = ConstValue::integer(a == b); break;
          case HOp::CmpNe: out = ConstValue::integer(a != b); break;
          case HOp::LogAnd: out = ConstValue::integer(a != 0.0 && b != 0.0); break;
          case HOp::LogOr: out = ConstValue::integer(a != 0.0 || b != 0.0); break;
          case HOp::BitAnd: out = ConstValue::integer(x->i & y->i); break;
          case HOp::BitOr: out = ConstValue::integer(x->i | y->i); break;
          default: out = ConstValue::integer(x->i ^ y->i); break;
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
      case HOp::Count_:
        break;
    }
    std::unreachable();
  }
};

}  // namespace

ConstValue convertConst(const ConstValue& v, Type to) {
  if (v.type == to || !v.isNumeric()) return v;
  if (to == Type::Real) return ConstValue::real(v.asReal());
  if (to == Type::Integer) return ConstValue::integer(v.type == Type::Integer ? v.i : realToInt32(v.r));
  return v;
}

std::expected<ConstValue, ConstEvalError> evalConst(const HModule& m, HExprId e, std::span<const ConstValue> params,
                                                    const InternPool& pool) {
  return Evaluator{m, params, pool}.eval(e);
}

void evalModuleParams(const HModule& m, const InternPool& pool, std::span<const ParamOverride> overrides,
                      std::vector<ConstValue>& out, std::vector<ParamIssue>& issues) {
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
      if (auto r = evalConst(m, p.init, out, pool)) v = convertConst(*r, p.type);
      else if (r.error().kind != ConstEvalError::None) issues.push_back(ParamIssue{ParamIssue::EvalFailed, ParamId(i), r.error()});
    }
    if (!p.allows(v)) issues.push_back(ParamIssue{ParamIssue::OutOfRange, ParamId(i), ConstEvalError{}});
    out.push_back(v);
  }
}

}  // namespace vams
