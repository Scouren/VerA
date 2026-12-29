// Expressions (LRM 4.1, 4.2): `expr` types a syntax node into HIR. Literals, names, operators and conversions are
// here; how wide an integer operation is: integers.cpp.
#include "analyzer.h"

#include <algorithm>
#include <cmath>
#include "vams/base/int_semantics.h"
#include "vams/sim/format.h"

namespace vams::sema {

namespace {
constexpr auto kLeafFacts = [] {  // per HIR op: its own share, and which operands are expressions
  std::array<uint8_t, idx(HOp::Count_)> t{};
  for (HOp op : {HOp::Error, HOp::VarIndex, HOp::UserCall, HOp::SignalRef, HOp::NetRef, HOp::Potential, HOp::Flow,
                 HOp::PortFlow})
    t[idx(op)] = kVarying | kReadsMore;
  t[idx(HOp::VarRef)] = kVarying;
  t[idx(HOp::ParamRef)] = kReadsParam;
  for (size_t i = 0; i < t.size(); ++i) {
    const HOp op = static_cast<HOp>(i);
    const bool truth = op == HOp::CmpLt || op == HOp::CmpLe || op == HOp::CmpGt || op == HOp::CmpGe ||
                       op == HOp::CmpEq || op == HOp::CmpNe || op == HOp::LogAnd || op == HOp::LogOr ||
                       op == HOp::LogNot;
    const bool ofOperands =
        op == HOp::BitAnd || op == HOp::BitOr || op == HOp::BitXor || op == HOp::Select || op == HOp::Cvt;
    if (!truth && !ofOperands) t[i] |= kNumber;
  }
  return t;
}();
constexpr auto kOperandMask =
    [] {  // what an operation takes over from each of its operand columns; 0: no expression there
      std::array<std::array<uint8_t, 2>, idx(HOp::Count_)> t{};
      for (size_t i = 0; i < t.size(); ++i) {
        HShape shape = info(static_cast<HOp>(i)).shape;
        t[i] = {static_cast<uint8_t>(shape == HShape::Unary || shape == HShape::Binary || i == idx(HOp::Select) ||
                                             i == idx(HOp::LongNorm)
                                         ? 0xFF
                                         : 0),
                static_cast<uint8_t>(shape == HShape::Binary || i == idx(HOp::VarIndex) ? 0xFF : 0)};
      }
      t[idx(HOp::VarIndex)][1] &= static_cast<uint8_t>(~kAsksAnalysis);
      t[idx(HOp::LongNorm)][0] &= static_cast<uint8_t>(~kAsksAnalysis);
      for (size_t i = 0; i < t.size(); ++i) {  // the shape of the operands is that of the result of these alone
        const HOp op = static_cast<HOp>(i);
        const bool arithmetic = op == HOp::Neg || op == HOp::BitNot || (op >= HOp::Add && op <= HOp::Mod) ||
                                op == HOp::BitAnd || op == HOp::BitOr || op == HOp::BitXor;
        const uint8_t drop = arithmetic ? 0 : op == HOp::Cvt ? kSized : kSized | kNumber;
        for (uint8_t& mask : t[i]) mask &= static_cast<uint8_t>(~drop);
      }
      return t;
    }();

}  // namespace

HExprId Analyzer::add(HOp op, Type t, uint32_t a, uint32_t b, NodeId n) {
  // Operand columns that hold no expression read entry 0 and are masked out.
  const std::array<uint8_t, 2> mask = kOperandMask[idx(op)];
  const uint8_t of = static_cast<uint8_t>((factOf(mask[0] ? a : 0) & mask[0]) | (factOf(mask[1] ? b : 0) & mask[1]));
  uint8_t f = static_cast<uint8_t>(kLeafFacts[idx(op)] | of);
  if (op == HOp::Select || op == HOp::Call || op == HOp::UserCall)
    f |= listFacts(op, a, b);  // their operands are in `extra` by now
  facts_.push_back(f);
  return HExprId(m_.exprs.push(op, t, a, b, n.v));
}

uint8_t Analyzer::listFacts(HOp op, uint32_t a, uint32_t b) const {
  if (op == HOp::Select) return factOf(m_.extra[b]) | factOf(m_.extra[b + 1]);
  uint8_t args = 0;
  for (uint32_t i = 0; i < m_.extra[b]; ++i)
    args |= factOf(m_.extra[b + 1 + i]);              // an omitted argument is no expression
  args &= static_cast<uint8_t>(~(kSized | kNumber));  // (the call itself is a number: kLeafFacts)
  if (op == HOp::UserCall) return args & static_cast<uint8_t>(~kAsksAnalysis);
  const Builtin callee = static_cast<Builtin>(a);
  if (callee == Builtin::Analysis) args |= kAsksAnalysis;
  // analysis() and $param_given() are fixed for a whole analysis (LRM 5.8.1: a condition
  // built from them may guard an analog operator); $mfactor by the card (LRM 6.3.6).
  if (callee == Builtin::ParamGiven || callee == Builtin::PortConnected || callee == Builtin::Mfactor)
    return args & static_cast<uint8_t>(~(kVarying | kReadsMore));
  if (!isPureMath(callee) && callee != Builtin::Analysis) return args | kVarying | kReadsMore;
  return args & kVarying ? args | kReadsMore : args;  // a call is a constant or unknown: never "a variable's value"
}

std::string Analyzer::closestInScope(std::string_view name) const {
  std::vector<std::string_view> names;
  for (uint32_t s : scope_.symbols()) names.push_back(c_.strings.str(Symbol(s)));
  return closest(name, names);
}

void Analyzer::unknownName(const char* what, uint32_t tok) {
  auto b = c_.diags.report(DiagId::SemaUnknownName, DiagSpan::token(tok));
  b.arg(what).arg(text(tok)).label("not declared");
  std::string guess = closestInScope(text(tok));
  if (!guess.empty()) b.help("a similar name exists: `" + guess + "`");
}

// ---- type conversion ------------------------------------------------------------------
bool Analyzer::numeric(HExprId e) {
  Type t = m_.type(e);
  if (t == Type::Real || t == Type::Integer || t == Type::Long) return true;
  if (t != Type::Error)
    c_.diags.report(DiagId::SemaTypeMismatch, span(m_.nodeOf(e)))
        .arg("a number")
        .arg(aType(t))
        .label("this is not numeric");
  return false;
}

// A string literal used as a number is the integer of its bytes, the first character
// the most significant (LRM 3.7, 1364 3.6): "A" is 65; wider than 32 bits it keeps the
// low 32 bits.
HExprId Analyzer::literalAsInt(HExprId e) {
  if (!isStringLiteral(e)) return e;
  std::string_view text = c_.strings.str(c_.pool.value(InternId(m_.a(e))).s);
  uint32_t v = 0;
  for (unsigned char ch : text) v = (v << 8) | ch;
  return add(HOp::Const, Type::Integer, c_.pool.getInt(static_cast<int32_t>(v)).v, 0, m_.nodeOf(e));
}

HExprId Analyzer::toReal(HExprId e) {
  if (m_.type(e) == Type::Real) return e;
  e = literalAsInt(e);
  if (isError(e)) return e;
  return numeric(e) ? integerToReal(e) : errorExpr(m_.nodeOf(e));
}

// An integer of 32 bits: a value on its own (an index, a count). See assignedInteger for one that is assigned.
HExprId Analyzer::toInt(HExprId e) {
  e = literalAsInt(e);
  if (paramInit_ && m_.type(e) == Type::Real && !usesParam(e) &&
      isConstant(e))  // a parameter's value: rounded, its low 32 bits (the suite's model)
    if (auto v = quietConst(e); v && v->type == Type::Real)
      return intImm(static_cast<int32_t>(wrapInt32(realToInt64(v->r))), m_.nodeOf(e));
  if (paramInit_ && m_.type(e) == Type::Real && usesParam(e))  // the same at set-up time: through 64 bits
    return add(HOp::Cvt, Type::Integer, add(HOp::Cvt, Type::Long, e.v, 0, m_.nodeOf(e)).v, 0, m_.nodeOf(e));
  if (m_.type(e) == Type::Long) return fold(add(HOp::Cvt, Type::Integer, e.v, 0, m_.nodeOf(e)));  // the low 32 bits
  if (m_.type(e) == Type::Integer || isError(e)) return e;
  if (!numeric(e)) return errorExpr(m_.nodeOf(e));
  return add(HOp::RealToInt, Type::Integer, e.v, 0, m_.nodeOf(e));
}

HExprId Analyzer::toType(HExprId e, Type t) {
  if (t == Type::Real) return toReal(e);
  if (t == Type::Integer) return integral(e) ? assignedInteger(e) : toInt(e);
  if (m_.type(e) == t || isError(e)) return e;
  c_.diags.report(DiagId::SemaTypeMismatch, span(m_.nodeOf(e))).arg(aType(t)).arg(aType(m_.type(e)));
  return errorExpr(m_.nodeOf(e));
}

// ---- expressions ------------------------------------------------------------------------
// EXTEND(syntax): typing rules for a new expression node go here.
HExprId Analyzer::expr(NodeId n, Ctx& c) {
  n = unwrap(n);
  switch (ast_.kind(n)) {
    // Literal values were interned by resolveTokens; here they are a table read.
    case NodeKind::
        IntLit: {  // beyond an `integer`: a 64-bit signed one (1364 3.5.1: an unsized number has at least 32)
      const uint32_t id = c_.values.value[ast_.mainToken(n)];
      const int64_t v = c_.pool.value(InternId(id)).i;
      return v > INT32_MAX ? longConst(v, kLongShape, n) : add(HOp::Const, Type::Integer, id, 0, n);
    }
    case NodeKind::RealLit: return add(HOp::Const, Type::Real, c_.values.value[ast_.mainToken(n)], 0, n);
    case NodeKind::InfLit: return add(HOp::Const, Type::Real, c_.values.inf.v, 0, n);
    case NodeKind::StringLit: return add(HOp::Const, Type::String, c_.values.value[ast_.mainToken(n)], 0, n);
    case NodeKind::Ident: return identExpr(n, c);
    case NodeKind::Unary: {
      HOp op = kUnaryHops[static_cast<size_t>(c_.ts.kind(ast_.mainToken(n)))];
      if (op == HOp::Error) {  // a reduction operator: operators.def has no HIR operation for it
        if (c.mode == Ctx::Constant)
          return reductionExpr(n, c);  // a parameter's value (LRM 4.2.10: not inside an analog block)
        if (c.mode == Ctx::Analog) {
          expr(ast_.lhsNode(n), c);
          c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
              .arg("a reduction operator (`" + std::string(text(ast_.mainToken(n))) + "`)")
              .arg("an analog block")
              .label("LRM 4.2.10: reduction operators are not part of analog expressions");
          return errorExpr(n);
        }
        unimplemented(n);
        return errorExpr(n);
      }
      HExprId x = expr(ast_.lhsNode(n), c);
      if (isError(x) || !numeric(x)) return errorExpr(n);
      if (op == HOp::LogNot) return add(HOp::LogNot, Type::Integer, truthOf(x).v, 0, n);
      if (op == HOp::BitNot && !integral(x)) return requireInt(x);
      if (!integral(x) || !isSized(x)) return add(op, m_.type(x), x.v, 0, n);
      if (op == HOp::Neg && m_.op(x) == HOp::Const &&
          c_.pool.value(InternId(m_.a(x))).i == -static_cast<int64_t>(INT32_MIN))
        return intImm(INT32_MIN, n);  // `-2147483648` is an `integer`
      return integerExpr({op == HOp::Neg ? TK::Minus : TK::Tilde, x, HExprId()}, n);
    }
    case NodeKind::Binary: return binaryExpr(n, c);
    case NodeKind::Ternary: {
      HExprId cond = expr(ast_.lhsNode(n), c);
      // An arm is only evaluated when the condition selects it (LRM 4.5.15).
      Ctx arms = c;
      conditionedBy(cond, ast_.mainToken(n), arms);
      Ctx thenC = arms, elseC = arms;
      if (auto v = quietConst(cond); v && v->isNumeric()) (v->asReal() != 0.0 ? elseC : thenC).dead = true;
      HExprId a = expr(ast_.pairFirst(ast_.rhs(n)), thenC), b = expr(ast_.pairSecond(ast_.rhs(n)), elseC);
      if (isError(cond) || isError(a) || isError(b) || !numeric(cond)) return errorExpr(n);
      cond = truthOf(cond);
      Type t = m_.type(a);
      if (integral(a) && integral(b) && (isSized(a) || isSized(b))) return integerExpr({TK::Question, a, b, cond}, n);
      if (m_.type(a) != m_.type(b)) {  // a real and an integer: real (two strings stay strings)
        a = toReal(a);
        b = toReal(b);
        t = Type::Real;
        if (isError(a) || isError(b)) return errorExpr(n);
      }
      return select(cond, a, b, t, n);
    }
    case NodeKind::Call: return callExpr(n, c);
    case NodeKind::MinTypMax:         // min : typ : max: the typical value (IEEE 1364 5.3; LRM 4.1)
      if (c.mode != Ctx::Constant) {  // A.8.4: a constant primary only; an analog primary is ( analog_expression )
        c_.diags.report(DiagId::SemaWrongContext, span(n))
            .arg("a min:typ:max expression")
            .arg("an analog expression")
            .label("constant expressions only (LRM A.8.4)");
        return errorExpr(n);
      }
      return expr(ast_.pairFirst(ast_.rhs(n)), c);
    case NodeKind::BasedLit:
    case NodeKind::SizedLit: {
      // 'hFF, 8'b1010_1010, 'sd5: an integer of up to 32 bits without x or z digits.
      // The value is kept with its width and signedness (they size a display field).
      std::string_view lit = text(ast_.mainToken(n));
      size_t at = lit.find('\'') + 1;
      bool isSigned = at < lit.size() && (lit[at] == 's' || lit[at] == 'S');
      if (isSigned) ++at;
      int base = 0;
      if (at < lit.size()) {
        char bc = static_cast<char>(lit[at] | 0x20);
        base = bc == 'h' ? 16 : bc == 'd' ? 10 : bc == 'o' ? 8 : bc == 'b' ? 2 : 0;
        ++at;
      }
      // The digits as a 128-bit number; beyond that only the low bits are kept (1364 3.5.1).
      __extension__ typedef unsigned __int128 U128;
      U128 value = 0;
      bool wide = false;  // digits beyond 128 bits
      bool ok = base != 0 && at < lit.size();
      for (; ok && at < lit.size(); ++at) {
        char ch = lit[at];
        if (ch == '_' || ch == ' ' || ch == '\t') continue;
        int d = ch >= '0' && ch <= '9'                     ? ch - '0'
                : (ch | 0x20) >= 'a' && (ch | 0x20) <= 'f' ? (ch | 0x20) - 'a' + 10
                                                           : 99;
        if (d >= base)
          ok = false;  // x, z, ?: four-state values are the digital track's
        else {
          if (value > (~static_cast<U128>(0) - static_cast<unsigned>(d)) / static_cast<unsigned>(base)) wide = true;
          value = value * static_cast<unsigned>(base) + static_cast<unsigned>(d);
        }
      }
      uint32_t bits = 32;
      if (ok && ast_.kind(n) == NodeKind::SizedLit) {
        std::string_view size = text(ast_.lhs(n));
        bits = 0;
        for (char ch : size)
          if (ch >= '0' && ch <= '9' && bits < 100000) bits = bits * 10 + static_cast<uint32_t>(ch - '0');
      }
      if (bits < 128) value &= (static_cast<U128>(1) << bits) - 1;
      if (ok && bits > 32 && bits <= 0xffff && c.mode != Ctx::Digital) {
        // Wider than 32 bits: a Long of this width. A value wider than 64 bits is held as 64
        // bits, sign- or zero-extended, if it is that; else in pieces, where the operator
        // takes them (wide_). EXTEND: integers of more than 64 bits.
        int64_t low = static_cast<int64_t>(static_cast<uint64_t>(value));
        if (bits < 64 && isSigned && (static_cast<uint64_t>(low) >> (bits - 1)) & 1)
          low |= static_cast<int64_t>(~((uint64_t(1) << bits) - 1));
        bool fits = bits <= 64;
        if (!fits && !wide && bits <= 128) {
          U128 extended = static_cast<U128>(low);
          if (bits < 128) extended &= (static_cast<U128>(1) << bits) - 1;
          fits = isSigned ? extended == value : value >> 64 == 0;
        }
        if (fits) return longConst(low, bits | (isSigned ? kSignedShape : 0), n);
        if (c.wide && !wide && !isSigned) {
          ScratchVec<HExprId> pieces;
          for (uint32_t at = 0; at < std::min<uint32_t>(bits, 128); at += 32)
            pieces.push_back(longConst(static_cast<int64_t>(static_cast<uint32_t>(value >> at)), kLongShape, n));
          return wideValue(std::move(pieces), n);
        }
        ok = false;
      }
      if (!ok || bits == 0 || bits > 32 || c.mode == Ctx::Digital) {
        unimplemented(n);
        return errorExpr(n);
      }
      if (isSigned && (value >> (bits - 1)) & 1) value |= ~static_cast<U128>(lowMask(bits));  // sign-extended
      return sizedLiteral(static_cast<uint32_t>(value), bits | (isSigned ? kSignedShape : 0), n);
    }
    case NodeKind::Index: {  // an element of an array variable or an array parameter
      ScratchVec<NodeId> idx;
      NodeId base = indexChain(n, idx);
      const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
      if (e && e->kind == Entity::Param && m_.params[e->index].isArray()) return paramElement(n, e->index, idx, c);
      if (e && e->kind == Entity::Var && !m_.vars[e->index].isArray && m_.vars[e->index].type != Type::Integer) {
        arrayError(n, "`" + str(m_.vars[e->index].name) + "` is not an array",
                   m_.vars[e->index].type == Type::String ? "a string variable has no elements"
                                                          : "a real variable has no elements or bits");
        return errorExpr(n);
      }
      if (e && e->kind == Entity::Param && m_.params[e->index].type == Type::Real) {
        arrayError(n, "`" + str(m_.params[e->index].name) + "` is not an array",
                   "a real parameter has no elements or bits");
        return errorExpr(n);
      }
      if (e && e->kind == Entity::Param && m_.params[e->index].type == Type::Error)
        return errorExpr(n);  // reported at its declaration
      if (e && idx.size() == 1 && integralObject(*e)) return selectBits(n, expr(base, c), toInt(expr(idx[0], c)), 1);
      if (!e || e->kind != Entity::Var || !m_.vars[e->index].isArray) {  // elements of a bus
        if (ast_.kind(base) == NodeKind::Ident && !e)
          unknownName("name", ast_.mainToken(base));
        else
          unimplemented(n);
        return errorExpr(n);
      }
      if (c.mode == Ctx::Constant) {
        c_.diags.report(DiagId::ConstNotConstant, span(n))
            .arg("an element of variable `" + str(m_.vars[e->index].name) + "`")
            .label("its value is only known during simulation");
        return errorExpr(n);
      }
      if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
        c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(ast_.mainToken(base)))
            .arg("variable")
            .arg(text(ast_.mainToken(base)))
            .label("declared in the module, outside the function");
        return errorExpr(n);
      }
      HExprId index = varElement(n, e->index, idx, c);
      if (isError(index)) return errorExpr(n);
      m_.vars[e->index].read = true;
      return add(HOp::VarIndex, m_.vars[e->index].type, e->index, index.v, n);
    }
    case NodeKind::RangeSelect: {  // the bits `i[7:4]`, `i[k +: 4]` of an integer (IEEE 1364-2005 5.2.1)
      NodeId base = unwrap(ast_.lhsNode(n));
      const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
      if (!e || !integralObject(*e)) break;
      const uint32_t bounds = ast_.rhs(n);
      const TK how = c_.ts.kind(ast_.mainToken(n));
      Ctx cc;
      cc.mode = Ctx::Constant;
      HExprId a = toInt(expr(ast_.pairFirst(bounds), how == TK::Colon ? cc : c)),
              b = toInt(expr(ast_.pairSecond(bounds), cc));
      ConstValue av, bv;
      if (isError(a) || isError(b) || !constValue(b, bv) || (how == TK::Colon && !constValue(a, av)))
        return errorExpr(n);
      const int64_t width = how == TK::Colon ? av.i - bv.i + 1 : bv.i;
      if (width <= 0 || width > 32) {
        arrayError(n, "a part-select of an integer names 1 to 32 bits, the most significant first",
                   ("this names " + std::to_string(width)).c_str());
        return errorExpr(n);
      }
      HExprId low = how == TK::Colon ? b : a;
      if (how == TK::MinusColon)
        low = add(HOp::Sub, Type::Integer, a.v, intImm(static_cast<int32_t>(width - 1), n).v, n);
      return selectBits(n, expr(base, c), low, static_cast<uint32_t>(width));
    }
    case NodeKind::AssignPattern:
    case NodeKind::PatternRepeat:
      arrayError(n, "an assignment pattern is only allowed where an array is expected", "not an array context");
      return errorExpr(n);
    case NodeKind::Concat:
    case NodeKind::Replicate:
      if (c.mode == Ctx::Digital) break;  // EXTEND: digital vectors are the digital lowering's
      return concatExpr(n, c);
    case NodeKind::Member: {
      if (HExprId e; natureAttribute(n, e)) return e;
      NodeId owner = ast_.lhsNode(n);  // block.name: a variable or parameter of a named block (LRM 6.7)
      if (ast_.kind(owner) == NodeKind::Ident)
        if (auto it = blockMembers_.find({sym(ast_.mainToken(owner)).v, sym(ast_.mainToken(n)).v});
            it != blockMembers_.end()) {
          Entity ent = it->second;
          return identExpr(n, c, &ent);
        }
      break;
    }
    case NodeKind::EmptyArg:  // `'{1.0, , 3.0}`: only a nodeset of a bus may leave an element blank
      arrayError(n, "an element of an assignment pattern is blank", "a value is missing here");
      return errorExpr(n);
    default: break;
  }
  unimplemented(n);
  return errorExpr(n);
}

// A reduction operator in a constant expression (LRM 4.2.10, 1364 5.1.11): &, ~&, |, ~|,
// ^, ~^, ^~ of the bits of an integer of its own width; the result is one bit.
HExprId Analyzer::reductionExpr(NodeId n, Ctx& c) {
  TK tok = c_.ts.kind(ast_.mainToken(n));
  HExprId x = literalAsInt(expr(ast_.lhsNode(n), c));
  if (isError(x) || !numeric(x)) return errorExpr(n);
  if (m_.type(x) == Type::Real) {
    c_.diags.report(DiagId::SemaTypeMismatch, span(ast_.lhsNode(n)))
        .arg("an integer")
        .arg("a real")
        .label("a reduction operator takes the bits of an integer");
    return errorExpr(n);
  }
  const uint32_t w = widthOf(shapeOf(x));
  const HExprId bits = unsignedBits(x);
  HExprId zero = longConst(0, 64, n);
  auto cmp = [&](HOp op, HExprId a, HExprId b) {
    return add(HOp::Cvt, Type::Integer, add(op, Type::Long, a.v, b.v, n).v, 0, n);
  };
  HExprId r;
  if (tok == TK::Pipe || tok == TK::TildePipe) {
    r = cmp(HOp::CmpNe, bits, zero);
  } else if (tok == TK::Amp || tok == TK::TildeAmp) {
    int64_t all = w >= 64 ? -1 : static_cast<int64_t>((uint64_t(1) << w) - 1);
    r = cmp(HOp::CmpEq, bits, longConst(all, 64, n));
  } else {  // parity: fold the halves together
    HExprId v = bits;
    for (int k : {32, 16, 8, 4, 2, 1})
      v = add(HOp::BitXor, Type::Long, v.v, add(HOp::Shr, Type::Long, v.v, longConst(k, 64, n).v, n).v, n);
    r = cmp(HOp::CmpNe, add(HOp::BitAnd, Type::Long, v.v, longConst(1, 64, n).v, n), zero);
  }
  if (tok == TK::TildeAmp || tok == TK::TildePipe || tok == TK::TildeCaret || tok == TK::CaretTilde)
    r = add(HOp::LogNot, Type::Integer, r.v, 0, n);
  return fold(r);
}

HExprId Analyzer::operand(NodeId n, Ctx& c) {  // of a binary operator: one of more than 64 bits is held in pieces
  n = unwrap(n);
  if (const NodeKind k = ast_.kind(n);
      (k != NodeKind::Concat && k != NodeKind::Replicate && k != NodeKind::SizedLit) || c.mode == Ctx::Digital)
    return expr(n, c);
  Ctx wide = c;
  wide.wide = true;
  return expr(n, wide);
}

HExprId Analyzer::requireInt(HExprId e) {
  if (integral(e) || isError(e)) return e;
  c_.diags.report(DiagId::SemaTypeMismatch, span(m_.nodeOf(e)))
      .arg("an integer")
      .arg(aType(m_.type(e)))
      .label("bitwise operators need integer operands");
  return errorExpr(m_.nodeOf(e));
}

HExprId Analyzer::select(HExprId cond, HExprId a, HExprId b, Type t, NodeId n) {
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(a.v);
  m_.extra.push_back(b.v);
  return add(HOp::Select, t, cond.v, x, n);
}

HExprId Analyzer::call1(Builtin b, HExprId arg, Type t, NodeId n) {
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(1);
  m_.extra.push_back(arg.v);
  return add(HOp::Call, t, static_cast<uint32_t>(b), x, n);
}

// The operators operators.def has no HIR operation for: shifts, xnor, and case equality (no x
// or z in analog code: plain equality).
HExprId Analyzer::derivedBinary(TK tok, HExprId l, HExprId r, NodeId n) {
  if (isError(l) || isError(r)) return errorExpr(n);
  l = literalAsInt(l);
  r = literalAsInt(r);
  const bool equality = tok == TK::CaseEq || tok == TK::CaseNe;
  for (HExprId e : {l, r})  // LRM 4.2.1, Table 4-2: not for real operands
    if (!integral(e)) {
      c_.diags.report(DiagId::SemaTypeMismatch, span(m_.nodeOf(e)))
          .arg("an integer")
          .arg(aType(m_.type(e)))
          .label(equality ? "case equality does not take real operands" : "the operands of this operator are integers");
      return errorExpr(n);
    }
  if (equality) return compared(tok == TK::CaseEq ? HOp::CmpEq : HOp::CmpNe, l, r, n);
  return integerExpr({tok, l, r}, n);
}

HExprId Analyzer::binaryExpr(NodeId n, Ctx& c) {
  const TK tok = c_.ts.kind(ast_.mainToken(n));
  const HOp op = kBinaryHops[idx(tok)];
  if (op == HOp::Error) {
    if (c.mode != Ctx::Digital &&  // EXTEND: digital code needs its own shift and case equality (x and z)
        (tok == TK::Shl || tok == TK::Shr || tok == TK::AShl || tok == TK::AShr || tok == TK::TildeCaret ||
         tok == TK::CaretTilde || tok == TK::CaseEq || tok == TK::CaseNe)) {
      if ((tok == TK::CaseEq || tok == TK::CaseNe) && c_.language == Language::VerilogAMS) {
        if (readsFourState(ast_.lhsNode(n)) || readsFourState(ast_.rhsNode(n)))
          return planesEqual(tok == TK::CaseEq, n, c);
        HExprId folded = fourStateCaseEquality(tok, n, c);
        if (folded.valid()) return folded;
      }
      HExprId l = expr(ast_.lhsNode(n), c), r = expr(ast_.rhsNode(n), c);
      if ((tok == TK::CaseEq || tok == TK::CaseNe) && c_.language == Language::VerilogA) {  // LRM C.5
        c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
            .arg(std::string("operator `") + (tok == TK::CaseEq ? "===" : "!==") + "`")
            .arg("Verilog-A")
            .label("case equality is Verilog-AMS (LRM C.5)")
            .help(tok == TK::CaseEq ? "write `==`" : "write `!=`");
        return errorExpr(n);
      }
      if ((tok == TK::AShl || tok == TK::AShr) &&
          c.mode != Ctx::Constant) {  // LRM 4.2.11: not in an analog block (a parameter's value may)
        c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
            .arg(std::string("operator `") + (tok == TK::AShl ? "<<<" : ">>>") + "`")
            .arg("an analog block")
            .label("an arithmetic shift is for digital processes (LRM 4.2.11)")
            .help(tok == TK::AShl ? "write `<<`" : "write `>>` for a logical shift");
        return errorExpr(n);
      }
      return derivedBinary(tok, l, r, n);
    }
    unimplemented(n);
    return errorExpr(n);
  }
  HExprId l = operand(ast_.lhsNode(n), c);
  Ctx rc = c;  // `0 && x`, `1 || x`: x is never evaluated
  if (op == HOp::LogAnd || op == HOp::LogOr)
    if (auto v = quietConst(l); v && v->isNumeric() && ((op == HOp::LogAnd) == (v->asReal() == 0.0))) rc.dead = true;
  HExprId r = operand(ast_.rhsNode(n), rc);
  if (!wide_.empty() && !isError(l) && !isError(r))
    if (const HExprId e = wideBinary(op, l, r, n); e.valid()) return e;
  if (op <= HOp::Div && m_.type(l) == Type::Real && m_.type(r) == Type::Real)
    return add(op, Type::Real, l.v, r.v, n);  // + - * / of two reals: most operations
  if (isError(l) || isError(r)) return errorExpr(n);
  // A string literal next to a number, or two literals, are integers; a literal next to
  // a string expression is a string.
  bool ls = m_.type(l) == Type::String, rs = m_.type(r) == Type::String;
  if ((op == HOp::CmpEq || op == HOp::CmpNe) && isStringLiteral(l) && isStringLiteral(r)) {
    // Two literals are numbers of 8 bits per character, of their full width (IEEE 1364
    // 3.6): equal when the texts are, up to leading NUL characters.
    auto digits = [&](HExprId e) {
      std::string_view t = c_.strings.str(c_.pool.value(InternId(m_.a(e))).s);
      while (!t.empty() && t.front() == '\0') t.remove_prefix(1);
      return t;
    };
    bool same = digits(l) == digits(r);
    return intImm((op == HOp::CmpEq) == same ? 1 : 0, n);
  }
  if ((isStringLiteral(l) && (!rs || isStringLiteral(r))) || (isStringLiteral(r) && !ls)) {
    l = literalAsInt(l);
    r = literalAsInt(r);
  }
  // Strings compare for equality and in lexicographic order (LRM 3.3, 4.2.14): the result is an integer.
  if (m_.type(l) == Type::String && m_.type(r) == Type::String && isComparison(op))
    return add(op, Type::Integer, l.v, r.v, n);
  if (op == HOp::BitAnd || op == HOp::BitOr || op == HOp::BitXor) {
    l = requireInt(l);
    r = requireInt(r);
    return isError(l) || isError(r) ? errorExpr(n) : integerExpr({tok, l, r}, n);
  }
  if (!numeric(l) || !numeric(r)) return errorExpr(n);
  if (op == HOp::LogAnd || op == HOp::LogOr) {
    l = truthOf(l);
    r = truthOf(r);
  }
  const bool real =
      m_.type(l) == Type::Real || m_.type(r) == Type::Real;  // integer ** integer is an integer (LRM 4.2.4)
  if (real) {
    l = toReal(l);
    r = toReal(r);
  }
  // A constant zero divisor of an integer division or of a modulus (LRM 4.2.4).
  if ((op == HOp::Mod || (op == HOp::Div && !real)) && c.mode == Ctx::Analog && !c.dead && !usesParam(r))
    if (auto d = quietConst(r); d && d->isNumeric() && d->asReal() == 0.0) {
      c_.diags.report(DiagId::ConstDivByZero, span(ast_.rhsNode(n)))
          .label(op == HOp::Mod ? "the modulus is 0" : "the divisor is 0");
      return errorExpr(n);
    }
  if (op == HOp::Pow && !c.dead && !powDomainOk(l, r, n, "**")) return errorExpr(n);
  const bool truth = isComparison(op) || op == HOp::LogAnd || op == HOp::LogOr;
  if (real) return add(op, truth ? Type::Integer : Type::Real, l.v, r.v, n);
  if (isComparison(op)) return compared(op, l, r, n);
  return truth ? add(op, Type::Integer, l.v, r.v, n) : integerExpr({tok, l, r}, n);
}

// x ** y, pow(x, y) with constant operands: x < 0 needs an integral y, x = 0 a non-negative y (LRM 4.3.1).
bool Analyzer::powDomainOk(HExprId l, HExprId r, NodeId n, const char* name) {
  auto x = quietConst(l), y = quietConst(r);
  if (!x || !y || !x->isNumeric() || !y->isNumeric()) return true;
  double a = x->asReal(), b = y->asReal();
  const char* why = a < 0.0 && b != std::trunc(b) ? "a negative base needs an integral exponent"
                    : a == 0.0 && b < 0.0         ? "a zero base needs a non-negative exponent"
                                                  : nullptr;
  if (!why) return true;
  c_.diags.report(DiagId::SemaMathDomain, span(n))
      .arg("(" + formatReal(a) + ", " + formatReal(b) + ")")
      .arg(name)
      .arg(why);
  return false;
}

// A pure mathematical function of constant arguments outside its domain (LRM 4.3).
bool Analyzer::mathDomainOk(Builtin b, const ScratchVec<uint32_t>& ids, NodeId n) {
  if (b == Builtin::Pow) return ids.size() < 2 || powDomainOk(HExprId(ids[0]), HExprId(ids[1]), n, "pow");
  if (ids.size() != 1) return true;
  auto v = quietConst(HExprId(ids[0]));
  if (!v || !v->isNumeric()) return true;
  double x = v->asReal();
  const char* why = nullptr;
  switch (b) {
    case Builtin::Ln:
    case Builtin::Log: why = x > 0.0 ? nullptr : "the argument must be positive"; break;
    case Builtin::Ln1p: why = x > -1.0 ? nullptr : "the argument must be greater than -1"; break;
    case Builtin::Sqrt: why = x >= 0.0 ? nullptr : "the argument must not be negative"; break;
    case Builtin::Asin:
    case Builtin::Acos: why = x >= -1.0 && x <= 1.0 ? nullptr : "the argument must be within [-1, 1]"; break;
    case Builtin::Atanh: why = x > -1.0 && x < 1.0 ? nullptr : "the argument must be within (-1, 1)"; break;
    case Builtin::Acosh: why = x >= 1.0 ? nullptr : "the argument must be at least 1"; break;
    default: break;
  }
  if (!why) return true;
  c_.diags.report(DiagId::SemaMathDomain, span(n)).arg(formatReal(x)).arg(info(b).spelling).arg(why);
  return false;
}

HExprId Analyzer::identExpr(NodeId n, Ctx& c, const Entity* named) {
  uint32_t tok = ast_.mainToken(n);
  const Entity* e = named ? named : scope_.find(sym(tok));
  if (!e) {
    // `initial_step` and `final_step` are event functions that may be written without parentheses.
    if (uint32_t b = findBuiltin(text(tok)); b != kNone32 && kBuiltins[b].cls == BuiltinClass::Event &&
                                             kBuiltins[b].minArgs == 0 && (kBuiltins[b].langs & langBit(c_.language))) {
      if (c.inEvent) {
        uint32_t x = static_cast<uint32_t>(m_.extra.size());
        m_.extra.push_back(0);
        return add(HOp::Call, Type::Integer, b, x, n);
      }
      c_.diags.report(DiagId::SemaEventContext, DiagSpan::token(tok))
          .arg(text(tok))
          .label("not inside the event expression of an `@(...)`");
      return errorExpr(n);
    }
    unknownName("name", tok);
    return errorExpr(n);
  }
  auto notConstant = [&](const char* what) {
    c_.diags.report(DiagId::ConstNotConstant, DiagSpan::token(tok))
        .arg(std::string(what) + " `" + std::string(text(tok)) + "`")
        .label("its value is only known during simulation")
        .secondary(DiagSpan::token(e->tok), "declared here");
    return errorExpr(n);
  };
  switch (e->kind) {
    case Entity::Const:  // a parameter of a named block or an analog function: its constant value
      return localConsts_[e->index];
    case Entity::Param:
      if (m_.params[e->index].isArray()) {
        c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok))
            .arg("array")
            .arg(text(tok))
            .label("an array is read one element at a time")
            .help("write `" + std::string(text(tok)) + "[i]`");
        return errorExpr(n);
      }
      return paramRef(e->index, n);
    case Entity::Function:
      c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok))
          .arg("function")
          .arg(text(tok))
          .label("a function is called with its arguments in parentheses");
      return errorExpr(n);
    case Entity::Var:
      if (c.mode == Ctx::Constant) return notConstant("variable");
      if (m_.vars[e->index].isArray) {  // EXTEND: whole-array values
        c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok))
            .arg("array")
            .arg(text(tok))
            .label("an array is read one element at a time")
            .help("write `" + std::string(text(tok)) + "[i]`");
        return errorExpr(n);
      }
      if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
        c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
            .arg("variable")
            .arg(text(tok))
            .label("declared in the module, outside the function")
            .help(
                "an analog function sees its own arguments and variables, and the module's parameters; pass the "
                "value in as an argument");
        return errorExpr(n);
      }
      m_.vars[e->index].read = true;
      return add(HOp::VarRef, m_.vars[e->index].type, e->index, 0, n);
    case Entity::Net: {
      if (c.mode == Ctx::Constant) return notConstant("net");
      const HNet& net = m_.nets[e->index];
      if (digitalNet(net)) return add(HOp::SignalRef, Type::Integer, e->index, 0, n);
      c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok))
          .arg("net")
          .arg(text(tok))
          .label("a net has no value by itself")
          .help(accessHelp(net));
      return errorExpr(n);
    }
    case Entity::Branch:
    case Entity::Instance:
    case Entity::Event:
      c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok))
          .arg(kindName(e->kind))
          .arg(text(tok))
          .label("not a value");
      return errorExpr(n);
    case Entity::Genvar: {  // LRM 3.5: the value of the analog for loop it controls
      Genvar& g = genvars_[e->index];
      if (!g.bound) {
        c_.diags.report(DiagId::SemaGenvar, DiagSpan::token(tok))
            .arg(text(tok))
            .arg("it is only read inside the `for` loop that it controls")
            .label("not inside its loop");
        return errorExpr(n);
      }
      return intImm(static_cast<int32_t>(g.value), n);
    }
    case Entity::Alias: {  // LRM 3.4.7: an alias is only a name the card or an instance sets
      const HAlias& al = m_.aliases[e->index];
      std::string target = al.param != kNone32 ? str(m_.params[al.param].name) : str(al.system);
      c_.diags.report(DiagId::SemaParamAlias, DiagSpan::token(tok))
          .arg(text(tok))
          .arg("an alias cannot be read")
          .label("read through the alias")
          .help("read the parameter itself: `" + target + "`");
      return errorExpr(n);
    }
  }
  return errorExpr(n);
}

// The value of a constant expression, without diagnostics (nullopt: not constant).
std::optional<ConstValue> Analyzer::quietConst(HExprId e) {
  if (!e.valid() || isError(e) || !isConstant(e)) return std::nullopt;
  auto r = evalConst(m_, e, paramValues_, c_.pool);
  if (!r) return std::nullopt;
  return *r;
}

}  // namespace vams::sema
