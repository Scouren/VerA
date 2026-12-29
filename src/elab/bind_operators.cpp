// Binding operators, concatenations and replications (elab/elaborator.h) with their self-determined sizes and signs
// (IEEE 1364-2005 5.1, Table 5-22, 5.5.1).
#include <algorithm>
#include <utility>

#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"

namespace vams::elab {

using TK = TokenKind;

namespace {
constexpr uint64_t kMaxConcat = 1u << 26;  // bits of a concatenation or a replication

EOp binaryOp(TK k) {
  switch (k) {
    case TK::Plus: return EOp::Add;
    case TK::Minus: return EOp::Sub;
    case TK::Star: return EOp::Mul;
    case TK::Slash: return EOp::Div;
    case TK::Percent: return EOp::Mod;
    case TK::StarStar: return EOp::Pow;
    case TK::Amp: return EOp::BitAnd;
    case TK::Pipe: return EOp::BitOr;
    case TK::Caret: return EOp::BitXor;
    case TK::TildeCaret:
    case TK::CaretTilde: return EOp::BitXnor;
    case TK::AndAnd:
    case TK::AndAndAnd: return EOp::LogAnd;
    case TK::OrOr: return EOp::LogOr;
    case TK::Lt: return EOp::Lt;
    case TK::Le: return EOp::Le;
    case TK::Gt: return EOp::Gt;
    case TK::Ge: return EOp::Ge;
    case TK::EqEq: return EOp::Eq;
    case TK::NotEq: return EOp::Ne;
    case TK::CaseEq: return EOp::CaseEq;
    case TK::CaseNe: return EOp::CaseNe;
    case TK::Shl: return EOp::Shl;
    case TK::Shr: return EOp::Shr;
    case TK::AShl: return EOp::AShl;
    case TK::AShr: return EOp::AShr;
    default: return EOp::Empty;
  }
}
}  // namespace

// Reals have no bits (5.1.3, Table 5-2).
uint32_t Elaborator::realOperand(uint32_t node) {
  uint32_t tok = ast.mainToken(NodeId(node));
  errTok(DiagId::DigRealOperand, tok).arg(tokText(tok)).label("IEEE 1364-2005 5.1.3, Table 5-2");
  return errorExpr(node);
}

uint32_t Elaborator::bindUnary(uint32_t scope, uint32_t node, bool constant) {
  TK op = tokKind(ast.mainToken(NodeId(node)));
  uint32_t a = noString(bindSelf(scope, ast.lhs(NodeId(node)), constant), "as an operand of this operator");
  Expr e;
  e.node = node;
  bool real = exprs[a].isReal();
  switch (op) {
    case TK::Minus:
      e.op = EOp::Neg;
      e.a = a;
      e.width = exprs[a].width;
      e.flags = static_cast<uint8_t>(exprs[a].flags & (EF_Signed | EF_Real));
      return addExpr(e);
    case TK::Tilde:
      if (real) return realOperand(node);
      e.op = EOp::BitNot;
      e.a = a;
      e.width = exprs[a].width;
      e.flags = static_cast<uint8_t>(exprs[a].flags & EF_Signed);
      return addExpr(e);
    case TK::Bang:
      e.op = EOp::LogNot;
      e.a = real ? a : finish(a);
      e.width = 1;
      return addExpr(e);
    default:
      if (real) return realOperand(node);
      e.op = op == TK::Amp || op == TK::AndAndAnd ? EOp::RedAnd
             : op == TK::TildeAmp                 ? EOp::RedNand
             : op == TK::Pipe                     ? EOp::RedOr
             : op == TK::TildePipe                ? EOp::RedNor
             : op == TK::Caret                    ? EOp::RedXor
                                                  : EOp::RedXnor;
      e.a = finish(a);
      e.width = 1;
      return addExpr(e);
  }
}

uint32_t Elaborator::bindBinary(uint32_t scope, uint32_t node, bool constant) {
  uint32_t opTok = ast.mainToken(NodeId(node));
  EOp op = binaryOp(tokKind(opTok));
  uint32_t a = bindSelf(scope, ast.lhs(NodeId(node)), constant), b = bindSelf(scope, ast.rhs(NodeId(node)), constant);
  Expr e;
  e.op = op;
  e.node = node;
  if (isString(a) || isString(b)) {
    if (op == EOp::Eq || op == EOp::Ne || op == EOp::Lt || op == EOp::Le || op == EOp::Gt ||
        op == EOp::Ge) {  // Table 3-3
      e.a = stringCall(Sys::StrCmp, {toStringExpr(a), toStringExpr(b)}, node);
      e.b = addConst(LogicVec(32, 0), true, node);
      e.c = 1;
      e.width = 1;
      return addExpr(e);
    }
    noString(isString(a) ? a : b, "as an operand of this operator");
    return errorExpr(node);
  }
  bool ra = exprs[a].isReal(), rb = exprs[b].isReal(), real = ra || rb;
  switch (op) {
    case EOp::Add:
    case EOp::Sub:
    case EOp::Mul:
    case EOp::Div:
    case EOp::Pow:
    case EOp::Mod:  // of reals: Verilog-AMS only (LRM 4.2.4: 10 % 3.75 is 2.5)
      if (real && (op != EOp::Mod || elabOptions.analogMath)) {
        e.a = toRealExpr(a);
        e.b = toRealExpr(b);
        e.flags = EF_Real | EF_Signed;
        e.width = 64;
        return addExpr(e);
      }
      if (op == EOp::Pow) {
        e.a = a;
        e.b = finish(b);
        e.width = exprs[a].width;
        e.flags = static_cast<uint8_t>(exprs[a].flags & EF_Signed);
        e.c = exprs[e.b].isSigned() ? 1 : 0;  // the sign of the exponent decides Table 5-6
        return addExpr(e);
      }
      [[fallthrough]];
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor:
    case EOp::BitXnor:
      if (real) return realOperand(node);
      e.a = a;
      e.b = b;
      e.width = std::max(exprs[a].width, exprs[b].width);
      e.flags = static_cast<uint8_t>(exprs[a].flags & exprs[b].flags & EF_Signed);
      return addExpr(e);
    case EOp::Shl:
    case EOp::Shr:
    case EOp::AShl:
    case EOp::AShr:
      if (real) return realOperand(node);
      e.a = a;
      e.b = finish(b);
      e.width = exprs[a].width;
      e.flags = static_cast<uint8_t>(exprs[a].flags & EF_Signed);
      return addExpr(e);
    case EOp::CaseEq:
    case EOp::CaseNe:
      if (real) return realOperand(node);
      [[fallthrough]];
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge:
    case EOp::Eq:
    case EOp::Ne: {
      // The two operands size each other (Table 5-22); the result is one unsigned bit.
      e.width = 1;
      if (real) {
        e.a = toRealExpr(a);
        e.b = toRealExpr(b);
        e.c = 2;
        return addExpr(e);
      }
      uint32_t w = std::max(exprs[a].width, exprs[b].width);
      bool sgn = exprs[a].isSigned() && exprs[b].isSigned();
      e.a = fixWidth(a, w, sgn);
      e.b = fixWidth(b, w, sgn);
      e.c = sgn ? 1 : 0;
      return addExpr(e);
    }
    case EOp::LogAnd:
    case EOp::LogOr:
      e.a = ra ? a : finish(a);
      e.b = rb ? b : finish(b);
      e.width = 1;
      return addExpr(e);
    default:
      err(DiagId::DigUnsupported, node).arg("the operator `" + std::string(tokText(opTok)) + "`");
      return errorExpr(node);
  }
}

uint32_t Elaborator::bindTernary(uint32_t scope, uint32_t node, bool constant) {
  uint32_t c = noString(bindSelf(scope, ast.lhs(NodeId(node)), constant), "as a condition");
  uint32_t pair = ast.rhs(NodeId(node));
  uint32_t t = bindSelf(scope, ast.extra[pair], constant), f = bindSelf(scope, ast.extra[pair + 1], constant);
  Expr e;
  e.op = EOp::Cond;
  e.node = node;
  e.a = exprs[c].isReal() ? c : finish(c);
  if (isString(t) || isString(f)) {
    e.b = toStringExpr(t);
    e.c = toStringExpr(f);
    e.flags = EF_StrId;
    e.width = 32;
  } else if (exprs[t].isReal() || exprs[f].isReal()) {
    e.b = toRealExpr(t);
    e.c = toRealExpr(f);
    e.flags = EF_Real | EF_Signed;
    e.width = 64;
  } else {
    e.b = t;
    e.c = f;
    e.width = std::max(exprs[t].width, exprs[f].width);
    e.flags = static_cast<uint8_t>(exprs[t].flags & exprs[f].flags & EF_Signed);
  }
  return addExpr(e);
}

uint32_t Elaborator::bindConcat(uint32_t scope, uint32_t node, bool constant) {
  std::vector<uint32_t> parts, bound;
  uint64_t width = 0;
  for (uint32_t p : ast.list(NodeId(node))) {
    replicationInConcat = kind(p) == NodeKind::Replicate;
    bound.push_back(bindSelf(scope, p, constant));
  }
  if (std::ranges::any_of(bound, [&](uint32_t x) { return isString(x); })) {  // Table 3-3
    for (uint32_t& x : bound) x = toStringExpr(x);
    return stringCall(Sys::StrCat, bound, node);
  }
  size_t at = 0;
  for (uint32_t p : ast.list(NodeId(node))) {
    uint32_t x = bound[at++];
    if (exprs[x].isReal()) {
      err(DiagId::DigRealOperand, p)
          .arg("{ }")
          .label("a concatenation cannot have a real operand (IEEE 1364-2005 5.1.3)");
      return errorExpr(node);
    }
    if (exprs[x].op == EOp::Const && (exprs[x].flags & EF_Unsized)) {
      err(DiagId::DigBadConcat, p).arg("an unsized constant has no size to concatenate (IEEE 1364-2005 5.1.14)");
      return errorExpr(node);
    }
    x = finish(x);
    width += exprs[x].width;
    parts.push_back(x);
  }
  if (width == 0 || width > kMaxConcat) {
    err(DiagId::DigBadConcat, node)
        .arg(width == 0 ? "at least one operand needs a positive size (IEEE 1364-2005 5.1.14)"
                        : "the result is too wide");
    return errorExpr(node);
  }
  Expr e;
  e.op = EOp::Concat;
  e.node = node;
  e.width = static_cast<uint32_t>(width);
  e.a = addExtra(parts);
  return addExpr(e);
}

// A replication count (5.1.14): a constant, neither negative nor unknown. False: reported.
bool Elaborator::replicationCount(uint32_t scope, uint32_t node, uint64_t& n) {
  Value count;
  bool isSigned = false;
  if (!constValue(scope, node, count, false, &isSigned)) return false;
  const char* wrong = nullptr;
  if (count.isReal || count.v.hasUnknown())
    wrong = "a replication count is a constant without x or z (IEEE 1364-2005 5.1.14)";
  else if (isSigned && count.v.msb() == Bit::One)
    wrong = "a replication count cannot be negative (IEEE 1364-2005 5.1.14)";
  else if (!lv::toUint64(count.v, n) || n > kMaxConcat)
    wrong = "the replication count is too large";
  if (wrong) err(DiagId::DigBadConcat, node).arg(wrong);
  return !wrong;
}

uint32_t Elaborator::bindReplicate(uint32_t scope, uint32_t node, bool constant) {
  bool inConcat = std::exchange(replicationInConcat, false);
  uint32_t times = ast.lhs(NodeId(node)), inner = kNone32;
  if (elabOptions.analogMath && !constant) {
    // Verilog-AMS Table 3-3: a string repeated, or a literal a number of times that is no constant.
    inner = bindSelf(scope, ast.rhs(NodeId(node)), false);
    Value ignored;
    if (isString(inner) || (isStringLike(inner) && !constValue(scope, times, ignored, true))) {
      uint32_t count = bindExpr(scope, times, 0, false);
      if (exprs[count].isReal()) {
        err(DiagId::DigBadConcat, times).arg("a replication count is an integer (Verilog-AMS 3.3)");
        return errorExpr(node);
      }
      return stringCall(Sys::StrRep, {count, toStringExpr(inner)}, node);
    }
  }
  uint64_t n = 0;
  if (!replicationCount(scope, times, n)) return errorExpr(node);
  if (n == 0 && !inConcat) {
    err(DiagId::DigBadConcat, node)
        .arg("a zero replication belongs in a concatenation with an operand of positive size (IEEE 1364-2005 5.1.14)");
    return errorExpr(node);
  }
  if (inner == kNone32) inner = bindSelf(scope, ast.rhs(NodeId(node)), constant);
  if (exprs[inner].op != EOp::Concat) return inner;  // already an error
  uint64_t width = n * exprs[inner].width;
  if (width > kMaxConcat) {
    err(DiagId::DigBadConcat, node).arg("the result is too wide");
    return errorExpr(node);
  }
  Expr e;
  e.op = EOp::Repl;
  e.node = node;
  e.width = static_cast<uint32_t>(width);
  e.a = static_cast<uint32_t>(n);
  e.b = inner;
  return addExpr(e);
}

}  // namespace vams::elab
