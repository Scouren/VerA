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
  const bool ofStrings = callee == Builtin::StrRepeat || callee == Builtin::SFormat;  // (LRM Table 3-3)
  if (!isPureMath(callee) && callee != Builtin::Analysis && !ofStrings) return args | kVarying | kReadsMore;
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
  std::string_view text = literalText(e);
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
  const uint32_t tok = ast_.mainToken(n);
  switch (ast_.kind(n)) {
    // Literal values were interned by resolveTokens; here they are a table read.
    case NodeKind::IntLit: {
      const uint32_t id = c_.values.value[tok];
      const int64_t v = c_.pool.value(InternId(id)).i;
      if (v <= INT32_MAX) return add(HOp::Const, Type::Integer, id, 0, n);
      return longConst(v, kLongShape, n);  // 1364 3.5.1: an unsized number has at least 32 bits
    }
    case NodeKind::RealLit: return add(HOp::Const, Type::Real, c_.values.value[tok], 0, n);
    case NodeKind::InfLit: return add(HOp::Const, Type::Real, c_.values.inf.v, 0, n);
    case NodeKind::StringLit: return add(HOp::Const, Type::String, c_.values.value[tok], 0, n);
    case NodeKind::BasedLit:
    case NodeKind::SizedLit: return basedNumber(n, c);
    case NodeKind::Ident: return identExpr(n, c);
    case NodeKind::Unary: return unaryExpr(n, c);
    case NodeKind::Binary: return binaryExpr(n, c);
    case NodeKind::Ternary: return ternaryExpr(n, c);
    case NodeKind::Call: return callExpr(n, c);
    case NodeKind::Index: return elementExpr(n, c);
    case NodeKind::RangeSelect:
      if (const Entity* e = entityOf(unwrap(ast_.lhsNode(n))); e && integralObject(*e)) return partExpr(n, c);
      break;
    case NodeKind::MinTypMax:  // min : typ : max: the typical value (IEEE 1364 5.3; LRM 4.1)
      if (c.mode == Ctx::Constant) return expr(ast_.pairFirst(ast_.rhs(n)), c);
      c_.diags.report(DiagId::SemaWrongContext, span(n))
          .arg("a min:typ:max expression")
          .arg("an analog expression")
          .label("constant expressions only (LRM A.8.4)");
      return errorExpr(n);
    case NodeKind::Concat:
    case NodeKind::Replicate:
      if (c.mode != Ctx::Digital) return concatExpr(n, c);
      break;  // EXTEND: digital vectors are the digital lowering's
    case NodeKind::Member: {
      if (HExprId e; natureAttribute(n, e)) return e;
      const NodeId owner = ast_.lhsNode(n);  // block.name: a variable or parameter of a named block (LRM 6.7)
      if (ast_.kind(owner) != NodeKind::Ident) break;
      const auto member = blockMembers_.find({sym(ast_.mainToken(owner)).v, sym(tok).v});
      if (member == blockMembers_.end()) break;
      const Entity e = member->second;
      return identExpr(n, c, &e);
    }
    case NodeKind::AssignPattern:
    case NodeKind::PatternRepeat:
      arrayError(n, "an assignment pattern is only allowed where an array is expected", "not an array context");
      return errorExpr(n);
    case NodeKind::EmptyArg:  // `'{1.0, , 3.0}`: only a nodeset of a bus may leave an element blank
      arrayError(n, "an element of an assignment pattern is blank", "a value is missing here");
      return errorExpr(n);
    default: break;
  }
  unimplemented(n);
  return errorExpr(n);
}

HExprId Analyzer::unaryExpr(NodeId n, Ctx& c) {
  const uint32_t tok = ast_.mainToken(n);
  const HOp op = kUnaryHops[idx(c_.ts.kind(tok))];
  if (op == HOp::Error) {  // a reduction operator: operators.def has no HIR operation for it
    if (c.mode == Ctx::Constant) return reductionExpr(n, c);  // a parameter's value
    if (c.mode == Ctx::Digital) {
      unimplemented(n);
      return errorExpr(n);
    }
    expr(ast_.lhsNode(n), c);
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
        .arg("a reduction operator (`" + std::string(text(tok)) + "`)")
        .arg("an analog block")
        .label("LRM 4.2.10: reduction operators are not part of analog expressions");
    return errorExpr(n);
  }
  const HExprId x = expr(ast_.lhsNode(n), c);
  if (isError(x) || !numeric(x)) return errorExpr(n);
  if (op == HOp::LogNot) return add(HOp::LogNot, Type::Integer, truthOf(x).v, 0, n);
  if (op == HOp::BitNot && !integral(x)) return requireInt(x);
  if (!integral(x) || !isSized(x)) return add(op, m_.type(x), x.v, 0, n);
  if (op == HOp::Neg && m_.op(x) == HOp::Const &&
      c_.pool.value(InternId(m_.a(x))).i == -static_cast<int64_t>(INT32_MIN))
    return intImm(INT32_MIN, n);  // `-2147483648` is an `integer`
  return integerExpr({op == HOp::Neg ? TK::Minus : TK::Tilde, x, HExprId()}, n);
}

// cond ? a : b. An arm is only evaluated when the condition selects it (LRM 4.5.15).
HExprId Analyzer::ternaryExpr(NodeId n, Ctx& c) {
  HExprId cond = expr(ast_.lhsNode(n), c);
  Ctx arms = c;
  conditionedBy(cond, ast_.mainToken(n), arms);
  Ctx thenC = arms, elseC = arms;
  neverTaken(cond, thenC, elseC);
  const OwnMark first = ownMark();
  HExprId a = expr(ast_.pairFirst(ast_.rhs(n)), thenC);
  const OwnMark second = ownMark();
  HExprId b = expr(ast_.pairSecond(ast_.rhs(n)), elseC);
  if (isError(cond) || isError(a) || isError(b) || !numeric(cond)) return errorExpr(n);
  cond = netsOfArms(truthOf(cond), first, second, n);
  if (integral(a) && integral(b) && (isSized(a) || isSized(b))) return integerExpr({TK::Question, a, b, cond}, n);
  if (m_.type(a) != m_.type(b)) {  // a real and an integer: real (two strings stay strings)
    a = toReal(a);
    b = toReal(b);
    if (isError(a) || isError(b)) return errorExpr(n);
  }
  return select(cond, a, b, m_.type(a), n);
}

// ---- based numbers (IEEE 1364-2005 3.5.1) ---------------------------------------------------
namespace {

__extension__ typedef unsigned __int128 U128;

struct BasedNumber {
  U128 value = 0;
  bool isSigned = false;
  bool ok = false;    // false: x, z or `?` digits, which are the digital track's
  bool wide = false;  // digits beyond 128 bits: only the low ones are kept
};

// 'hFF, 8'b1010_1010, 'sd5
BasedNumber basedDigits(std::string_view literal) {
  BasedNumber out;
  size_t at = literal.find('\'') + 1;
  out.isSigned = at < literal.size() && (literal[at] == 's' || literal[at] == 'S');
  if (out.isSigned) ++at;
  const char letter = at < literal.size() ? static_cast<char>(literal[at] | 0x20) : ' ';
  const int base = letter == 'h' ? 16 : letter == 'd' ? 10 : letter == 'o' ? 8 : letter == 'b' ? 2 : 0;
  out.ok = base != 0 && ++at < literal.size();
  for (; out.ok && at < literal.size(); ++at) {
    const char ch = literal[at], lower = static_cast<char>(ch | 0x20);
    if (ch == '_' || ch == ' ' || ch == '\t') continue;
    const int digit = ch >= '0' && ch <= '9' ? ch - '0' : lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : 99;
    out.ok = digit < base;
    if (!out.ok) break;
    const U128 b = static_cast<unsigned>(base), d = static_cast<unsigned>(digit);
    out.wide = out.wide || out.value > (~U128(0) - d) / b;
    out.value = out.value * b + d;
  }
  return out;
}

U128 lowBits(U128 v, uint32_t bits) {
  return bits < 128 ? v & ((U128(1) << bits) - 1) : v;
}

}  // namespace

HExprId Analyzer::basedNumber(NodeId n, Ctx& c) {
  const BasedNumber number = basedDigits(text(ast_.mainToken(n)));
  uint32_t bits = 32;
  if (ast_.kind(n) == NodeKind::SizedLit) {
    bits = 0;
    for (char ch : text(ast_.lhs(n)))
      if (ch >= '0' && ch <= '9' && bits < 100000) bits = bits * 10 + static_cast<uint32_t>(ch - '0');
  }
  const U128 value = lowBits(number.value, bits);
  const uint32_t shape = bits | (number.isSigned ? kSignedShape : 0);
  if (!number.ok || bits == 0 || bits > 0xffff || c.mode == Ctx::Digital) {
    unimplemented(n);
    return errorExpr(n);
  }
  const bool negative = number.isSigned && bits <= 128 && (value >> (bits - 1) & 1) != 0;
  const U128 extended = negative ? value | ~lowBits(~U128(0), bits) : value;
  if (bits <= 32) return sizedLiteral(static_cast<uint32_t>(extended), shape, n);
  // Wider: a Long of this width. A value of more than 64 bits is held as 64 bits, sign- or
  // zero-extended, if it is that; else in pieces, where the operator takes them (wide_).
  // EXTEND: integers of more than 64 bits.
  const int64_t low = static_cast<int64_t>(static_cast<uint64_t>(extended));
  const U128 held = number.isSigned ? static_cast<U128>(low) : static_cast<U128>(static_cast<uint64_t>(low));
  if (bits <= 64 || (!number.wide && bits <= 128 && held == extended)) return longConst(low, shape, n);
  if (!c.wide || number.wide || number.isSigned) {
    unimplemented(n);
    return errorExpr(n);
  }
  ScratchVec<HExprId> pieces;
  for (uint32_t at = 0; at < std::min<uint32_t>(bits, 128); at += 32)
    pieces.push_back(longConst(static_cast<int64_t>(static_cast<uint32_t>(value >> at)), kLongShape, n));
  return wideValue(std::move(pieces), n);
}

// ---- elements and bits ----------------------------------------------------------------------

// `a[i]`, `a[i][j]`: an element of an array variable or an array parameter, or a bit of an integer
HExprId Analyzer::elementExpr(NodeId n, Ctx& c) {
  ScratchVec<NodeId> indices;
  const NodeId base = indexChain(n, indices);
  const Entity* e = entityOf(base);
  if (!e || (e->kind != Entity::Param && e->kind != Entity::Var)) {  // elements of a bus
    if (ast_.kind(base) == NodeKind::Ident && !e)
      unknownName("name", ast_.mainToken(base));
    else
      unimplemented(n);
    return errorExpr(n);
  }
  const uint32_t at = e->index;
  const bool isParam = e->kind == Entity::Param;
  if (isParam && m_.params[at].isArray()) return paramElement(n, at, indices, c);
  if (!isParam && m_.vars[at].isArray) {
    if (c.mode == Ctx::Constant) {
      c_.diags.report(DiagId::ConstNotConstant, span(n))
          .arg("an element of variable `" + str(m_.vars[at].name) + "`")
          .label("its value is only known during simulation");
      return errorExpr(n);
    }
    if (outsideFunction(at, ast_.mainToken(base), c)) return errorExpr(n);
    const HExprId index = varElement(n, at, indices, c);
    if (isError(index)) return errorExpr(n);
    m_.vars[at].read = true;
    return add(HOp::VarIndex, m_.vars[at].type, at, index.v, n);
  }
  if (integralObject(*e) && indices.size() == 1) return selectBits(n, expr(base, c), toInt(expr(indices[0], c)), 1);
  const Type type = isParam ? m_.params[at].type : m_.vars[at].type;
  if (type == Type::Real || (type == Type::String && !isParam))
    arrayError(n, "`" + str(isParam ? m_.params[at].name : m_.vars[at].name) + "` is not an array",
               type == Type::String ? "a string variable has no elements"
               : isParam            ? "a real parameter has no elements or bits"
                                    : "a real variable has no elements or bits");
  else if (type != Type::Error)  // (that was reported at its declaration)
    unimplemented(n);
  return errorExpr(n);
}

// The bits `i[7:4]`, `i[k +: 4]`, `i[k -: 4]` of an integer (IEEE 1364-2005 5.2.1)
HExprId Analyzer::partExpr(NodeId n, Ctx& c) {
  const uint32_t bounds = ast_.rhs(n);
  const TK how = c_.ts.kind(ast_.mainToken(n));
  Ctx cc = constantCtx();
  const HExprId a = toInt(expr(ast_.pairFirst(bounds), how == TK::Colon ? cc : c));
  const HExprId b = toInt(expr(ast_.pairSecond(bounds), cc));
  ConstValue first, second;
  if (isError(a) || isError(b) || !constValue(b, second) || (how == TK::Colon && !constValue(a, first)))
    return errorExpr(n);
  const int64_t width = how == TK::Colon ? first.i - second.i + 1 : second.i;
  if (width <= 0 || width > 32) {
    arrayError(n, "a part-select of an integer names 1 to 32 bits, the most significant first",
               ("this names " + std::to_string(width)).c_str());
    return errorExpr(n);
  }
  HExprId low = how == TK::Colon ? b : a;
  if (how == TK::MinusColon) low = add(HOp::Sub, Type::Integer, a.v, intImm(static_cast<int32_t>(width - 1), n).v, n);
  return selectBits(n, expr(unwrap(ast_.lhsNode(n)), c), low, static_cast<uint32_t>(width));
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

// An operand of a binary operator: one of more than 64 bits is held in pieces.
HExprId Analyzer::wideOperand(NodeId n, Ctx& c) {
  Ctx wide = c;
  wide.wide = c.mode != Ctx::Digital;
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

uint32_t Analyzer::listOf(std::span<const uint32_t> ids) {
  const uint32_t at = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(static_cast<uint32_t>(ids.size()));
  m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
  return at;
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
  if (op == HOp::Error) return shiftOrCaseEquality(n, tok, c);
  const bool logical = op == HOp::LogAnd || op == HOp::LogOr;
  HExprId l = operand(ast_.lhsNode(n), c);
  Ctx rc = c;  // `0 && x`, `1 || x`: x is never evaluated
  if (logical)
    if (const auto v = quietConst(l); v && v->isNumeric() && ((op == HOp::LogAnd) == (v->asReal() == 0.0)))
      rc.dead = true;
  HExprId r = operand(ast_.rhsNode(n), rc);
  if (!wide_.empty() && !isError(l) && !isError(r))
    if (const HExprId e = wideBinary(op, l, r, n); e.valid()) return e;
  if (op <= HOp::Div && m_.type(l) == Type::Real && m_.type(r) == Type::Real)
    return add(op, Type::Real, l.v, r.v, n);  // + - * / of two reals: most operations
  if (isError(l) || isError(r)) return errorExpr(n);
  if (m_.type(l) == Type::String || m_.type(r) == Type::String) {
    if (const HExprId e = stringComparison(op, l, r, n); e.valid()) return e;
    l = literalAsInt(l);
    r = literalAsInt(r);
  }
  if (op == HOp::BitAnd || op == HOp::BitOr || op == HOp::BitXor) {
    l = requireInt(l);
    r = requireInt(r);
    return isError(l) || isError(r) ? errorExpr(n) : integerExpr({tok, l, r}, n);
  }
  if (!numeric(l) || !numeric(r)) return errorExpr(n);
  if (logical) {
    l = truthOf(l);
    r = truthOf(r);
  }
  // integer ** integer is an integer (LRM 4.2.4)
  const bool real = m_.type(l) == Type::Real || m_.type(r) == Type::Real;
  if (real) {
    l = toReal(l);
    r = toReal(r);
  }
  // A constant zero divisor of an integer division or of a modulus (LRM 4.2.4).
  if ((op == HOp::Mod || (op == HOp::Div && !real)) && c.mode == Ctx::Analog && !c.dead && !usesParam(r))
    if (const auto d = quietConst(r); d && d->isNumeric() && d->asReal() == 0.0) {
      c_.diags.report(DiagId::ConstDivByZero, span(ast_.rhsNode(n)))
          .label(op == HOp::Mod ? "the modulus is 0" : "the divisor is 0");
      return errorExpr(n);
    }
  if (op == HOp::Pow && !c.dead && !powDomainOk(l, r, n, "**")) return errorExpr(n);
  if (real) return add(op, isComparison(op) || logical ? Type::Integer : Type::Real, l.v, r.v, n);
  if (isComparison(op)) return compared(op, l, r, n);
  return logical ? add(op, Type::Integer, l.v, r.v, n) : integerExpr({tok, l, r}, n);
}

// Strings compare for equality and in lexicographic order (LRM Table 3-3). Invalid: the operands are numbers, as a
// string literal is next to a number or another literal.
HExprId Analyzer::stringComparison(HOp op, HExprId l, HExprId r, NodeId n) {
  if (isStringLiteral(l) && isStringLiteral(r)) {
    if (op != HOp::CmpEq && op != HOp::CmpNe) return {};
    // Two literals are numbers of 8 bits per character, of their full width (IEEE 1364
    // 3.6): equal when the texts are, up to leading NUL characters.
    auto digits = [&](HExprId e) {
      const std::string_view t = literalText(e);
      return t.substr(std::min(t.find_first_not_of('\0'), t.size()));
    };
    return intImm((digits(l) == digits(r)) == (op == HOp::CmpEq) ? 1 : 0, n);
  }
  if (m_.type(l) != Type::String || m_.type(r) != Type::String || !isComparison(op)) return {};
  return add(op, Type::Integer, l.v, r.v, n);
}

// The operators that operators.def has no HIR operation for: shifts, xnor and case equality.
HExprId Analyzer::shiftOrCaseEquality(NodeId n, TK tok, Ctx& c) {
  const bool caseEquality = tok == TK::CaseEq || tok == TK::CaseNe, arithmetic = tok == TK::AShl || tok == TK::AShr;
  const bool known =
      caseEquality || arithmetic || tok == TK::Shl || tok == TK::Shr || tok == TK::TildeCaret || tok == TK::CaretTilde;
  if (!known || c.mode == Ctx::Digital) {  // EXTEND: digital code needs its own shift and case equality (x and z)
    unimplemented(n);
    return errorExpr(n);
  }
  if (caseEquality && c_.language == Language::VerilogAMS) {
    if (readsFourState(ast_.lhsNode(n)) || readsFourState(ast_.rhsNode(n))) return planesEqual(tok == TK::CaseEq, n, c);
    if (const HExprId folded = fourStateCaseEquality(tok, n, c); folded.valid()) return folded;
  }
  const HExprId l = expr(ast_.lhsNode(n), c), r = expr(ast_.rhsNode(n), c);
  const DiagSpan at = DiagSpan::token(ast_.mainToken(n));
  if (caseEquality && c_.language == Language::VerilogA) {  // LRM C.5
    c_.diags.report(DiagId::SemaWrongContext, at)
        .arg(std::string("operator `") + (tok == TK::CaseEq ? "===" : "!==") + "`")
        .arg("Verilog-A")
        .label("case equality is Verilog-AMS (LRM C.5)")
        .help(tok == TK::CaseEq ? "write `==`" : "write `!=`");
    return errorExpr(n);
  }
  if (arithmetic && c.mode != Ctx::Constant) {  // (a parameter's value may have one)
    c_.diags.report(DiagId::SemaWrongContext, at)
        .arg(std::string("operator `") + (tok == TK::AShl ? "<<<" : ">>>") + "`")
        .arg("an analog block")
        .label("an arithmetic shift is for digital processes (LRM 4.2.11)")
        .help(tok == TK::AShl ? "write `<<`" : "write `>>` for a logical shift");
    return errorExpr(n);
  }
  return derivedBinary(tok, l, r, n);
}

// x ** y, pow(x, y) with constant operands: x < 0 needs an integral y, x = 0 a non-negative y (LRM 4.3.1).
// Not of a parameter's value: a card can give another one, and an `if` may keep this one away.
bool Analyzer::powDomainOk(HExprId l, HExprId r, NodeId n, const char* name) {
  if (usesParam(l) || usesParam(r)) return true;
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
  if (ids.size() != 1 || usesParam(HExprId(ids[0]))) return true;  // (a parameter: as in powDomainOk)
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

// A name on its own that has no value: reported.
HExprId Analyzer::notAValue(NodeId n, const char* kind, const char* label, const std::string& help) {
  const uint32_t tok = ast_.mainToken(n);
  auto d = c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok));
  d.arg(kind).arg(text(tok)).label(label);
  if (!help.empty()) d.help(help);
  return errorExpr(n);
}

// The value of a name; `named`: what it stands for, if not what the scope says (`block.name`).
HExprId Analyzer::identExpr(NodeId n, Ctx& c, const Entity* named) {
  const uint32_t tok = ast_.mainToken(n);
  const Entity* e = named ? named : scope_.find(sym(tok));
  if (!e) return undeclaredName(n, c);
  if (c.mode == Ctx::Constant && (e->kind == Entity::Var || e->kind == Entity::Net)) {
    c_.diags.report(DiagId::ConstNotConstant, DiagSpan::token(tok))
        .arg(std::string(kindName(e->kind)) + " `" + std::string(text(tok)) + "`")
        .label("its value is only known during simulation")
        .secondary(DiagSpan::token(e->tok), "declared here");
    return errorExpr(n);
  }
  switch (e->kind) {
    case Entity::Const: return localConsts_[e->index];  // a parameter of a named block or an analog function
    case Entity::Param:
      if (!m_.params[e->index].isArray()) return paramRef(e->index, n);
      return notAValue(n, "array", "an array is read one element at a time",
                       "write `" + std::string(text(tok)) + "[i]`");
    case Entity::Var: {
      HVar& v = m_.vars[e->index];
      if (v.isArray)
        return notAValue(n, "array", "an array is read one element at a time",
                         "write `" + std::string(text(tok)) + "[i]`");
      if (outsideFunction(e->index, tok, c)) return errorExpr(n);
      v.read = true;
      return add(HOp::VarRef, v.type, e->index, 0, n);
    }
    case Entity::Net:
      if (digitalNet(m_.nets[e->index])) return add(HOp::SignalRef, Type::Integer, e->index, 0, n);
      return notAValue(n, "net", "a net has no value by itself", accessHelp(m_.nets[e->index]));
    case Entity::Function: return notAValue(n, "function", "a function is called with its arguments in parentheses");
    case Entity::Branch:
    case Entity::Instance:
    case Entity::Event: return notAValue(n, kindName(e->kind), "not a value");
    case Entity::Genvar:  // LRM 3.5: the value of the analog for loop it controls
      if (genvars_[e->index].bound) return intImm(static_cast<int32_t>(genvars_[e->index].value), n);
      c_.diags.report(DiagId::SemaGenvar, DiagSpan::token(tok))
          .arg(text(tok))
          .arg("it is only read inside the `for` loop that it controls")
          .label("not inside its loop");
      return errorExpr(n);
    case Entity::Alias: {  // LRM 3.4.7: an alias is only a name the card or an instance sets
      const HAlias& al = m_.aliases[e->index];
      c_.diags.report(DiagId::SemaParamAlias, DiagSpan::token(tok))
          .arg(text(tok))
          .arg("an alias cannot be read")
          .label("read through the alias")
          .help("read the parameter itself: `" + str(al.param != kNone32 ? m_.params[al.param].name : al.system) + "`");
      return errorExpr(n);
    }
  }
  return errorExpr(n);
}

// `initial_step` and `final_step` are event functions that may be written without parentheses; no other name is known.
HExprId Analyzer::undeclaredName(NodeId n, const Ctx& c) {
  const uint32_t tok = ast_.mainToken(n), b = findBuiltin(text(tok));
  if (b == kNone32 || kBuiltins[b].cls != BuiltinClass::Event || kBuiltins[b].minArgs != 0 ||
      !(kBuiltins[b].langs & langBit(c_.language))) {
    unknownName("name", tok);
    return errorExpr(n);
  }
  if (c.inEvent) return callOf(static_cast<Builtin>(b), Type::Integer, {}, n);
  c_.diags.report(DiagId::SemaEventContext, DiagSpan::token(tok))
      .arg(text(tok))
      .label("not inside the event expression of an `@(...)`");
  return errorExpr(n);
}

// The value of a constant expression, without diagnostics (nullopt: not constant).
std::optional<ConstValue> Analyzer::quietConst(HExprId e) {
  if (!e.valid() || isError(e) || !isConstant(e)) return std::nullopt;
  auto r = evalConst(m_, e, paramValues_, c_.pool, c_.strings);
  if (!r) return std::nullopt;
  return *r;
}

}  // namespace vams::sema
