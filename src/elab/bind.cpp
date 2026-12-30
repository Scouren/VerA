// Binding expressions (elab/elaborator.h). Names are resolved, and every node gets its
// size and sign by IEEE 1364-2005 5.4 and 5.5:
//
//   bindSelf   builds the tree bottom-up with self-determined sizes (Table 5-22) and the
//              sign that depends on the operands only (5.5.1);
//   fixWidth   carries the size and sign of a context down to the context-determined
//              operands (5.4.1): a simple operand is extended there, and it is
//              sign-extended only when the propagated type is signed (5.5.3).
//
// Operands that are self-determined (a concatenation's parts, a shift amount, an index,
// the two sides of a comparison taken together) start a context of their own.
#include <algorithm>

#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"
#include "vams/sim/format.h"
#include "vams/sim/logic_format.h"

namespace vams::elab {

using TK = TokenKind;

// ---- literals (3.5) -----------------------------------------------------------------------------
uint32_t Elaborator::literal(uint32_t node) {
  if (literalOf_.empty()) literalOf_.assign(ast.size(), kNone32);
  if (const uint32_t at = literalOf_[node]; at != kNone32) return addExpr(Expr(literals_[at]));
  const uint32_t errors = sink().errorCount(), e = readLiteral(node);
  // (a sized one may have a warning, which `quiet` hides: it is read again)
  if (sink().errorCount() == errors && !(quiet && kind(node) == NodeKind::SizedLit))
    literalOf_[node] = static_cast<uint32_t>(literals_.size()), literals_.push_back(exprs[e]);
  return e;
}
uint32_t Elaborator::readLiteral(uint32_t node) {
  uint32_t tok = ast.mainToken(NodeId(node));
  std::string_view text = tokText(tok);
  switch (kind(node)) {
    case NodeKind::IntLit: {
      // An unsized decimal number is signed and at least 32 bits wide.
      LogicVec v;
      char bad = 0;
      if (!lv::parseDigits(text, 10, v, bad)) {
        errTok(DiagId::DigBadLiteral, tok).arg(text).arg("not a decimal number");
        return errorExpr(node);
      }
      uint32_t width = std::max<uint32_t>(32, v.width() + 1);
      return addConst(lv::resize(v, width, false), true, node, EF_Unsized);
    }
    case NodeKind::RealLit: return addRealConst(parseNumber(text), node);
    case NodeKind::StringLit:
      return addConst(LogicVec::fromString(unescape(
                          text.substr(1, text.size() >= 2 && text.back() == '"' ? text.size() - 2 : text.size() - 1))),
                      false, node, EF_String);
    case NodeKind::BasedLit:
    case NodeKind::SizedLit: {
      // ' [s] base [white space] digits
      size_t i = 1;
      bool isSigned = i < text.size() && (text[i] == 's' || text[i] == 'S');
      if (isSigned) ++i;
      char baseChar = i < text.size() ? static_cast<char>(text[i] | 0x20) : 'd';
      ++i;
      unsigned base = baseChar == 'b' ? 2 : baseChar == 'o' ? 8 : baseChar == 'h' ? 16 : 10;
      std::string digits;
      for (; i < text.size(); ++i)
        if (text[i] != ' ' && text[i] != '\t' && text[i] != '\n' && text[i] != '\r' && text[i] != '\f')
          digits += text[i];
      LogicVec v;
      char bad = 0;
      if (digits.empty() || !lv::parseDigits(digits, base, v, bad)) {
        if (!digits.empty())
          errTok(DiagId::DigBadLiteral, tok).arg(text).arg(std::string("`") + bad + "` is not a digit of the base");
        return errorExpr(node);
      }
      // Fewer digits than the size: padded on the left with 0, or with x / z when that
      // is the leftmost digit (3.5.1).
      auto extend = [](const LogicVec& d, uint32_t width) {
        if (width <= d.width()) return lv::resize(d, width, false);
        Bit top = d.msb();
        return lv::resize(d, width, top == Bit::X || top == Bit::Z);
      };
      if (kind(node) == NodeKind::BasedLit) {
        // Unsized: at least 32 bits; as wide as its digits when they are more.
        uint32_t width = std::max<uint32_t>(32, v.width());
        return addConst(extend(v, width), isSigned, node, EF_Unsized);
      }
      uint32_t sizeTok = ast.lhs(NodeId(node));
      LogicVec sizeV;
      uint64_t size = 0;
      if (!lv::parseDigits(tokText(sizeTok), 10, sizeV, bad) || !lv::toUint64(sizeV, size) || size == 0 ||
          size > (1u << 26)) {
        errTok(DiagId::DigBadLiteral, sizeTok)
            .arg(std::string(tokText(sizeTok)) + std::string(text))
            .arg(size == 0 ? "the size of a constant is a non-zero unsigned number (IEEE 1364-2005 3.5.1)"
                           : "the size is too large");
        return errorExpr(node);
      }
      uint32_t width = static_cast<uint32_t>(size);
      if (v.width() > width) {
        // More digits than the size: truncated on the left; worth a warning when bits are lost.
        LogicVec lost = lv::shr(v, width);
        bool decimalUnknown = base == 10 && v.width() == 1;
        if (!decimalUnknown && !lost.isZero() &&
            !(base != 10 && lv::redOr(lv::select(v, width, v.width() - width)) == Bit::Zero))
          errTok(DiagId::DigWarning, tok)
              .arg("the constant `" + std::string(tokText(sizeTok)) + std::string(text) +
                   "` has more digits than its size: the value is truncated to " + std::to_string(width) + " bit(s)");
      }
      return addConst(extend(v, width), isSigned, node);
    }
    default: return errorExpr(node);
  }
}

// ---- conversions between the real and the vector world (4.8.2) -------------------------------------
uint32_t Elaborator::toRealExpr(uint32_t expr) {
  if (exprs[expr].isReal()) return expr;
  expr = finish(expr);
  Expr e;
  e.op = EOp::ToReal;
  e.flags = EF_Real | EF_Signed;
  e.width = 64;
  e.a = expr;
  e.node = exprs[expr].node;
  return addExpr(e);
}

uint32_t Elaborator::toVecExpr(uint32_t expr, uint32_t width, bool isSigned) {
  if (!exprs[expr].isReal()) return expr;
  Expr e;
  e.op = EOp::ToVec;
  e.flags = isSigned ? EF_Signed : 0;
  e.width = width;
  e.a = expr;
  e.node = exprs[expr].node;
  return addExpr(e);
}

// ---- 5.4.1: the context of an expression reaches its context-determined operands --------------------
uint32_t Elaborator::fixWidth(uint32_t id, uint32_t width, bool isSigned) {
  Expr e = exprs[id];
  if (e.isReal()) return id;
  switch (e.op) {
    case EOp::Const: {
      if (e.width == width) {
        if (e.isSigned() != isSigned) {
          exprs[id].flags = static_cast<uint8_t>((e.flags & ~EF_Signed) | (isSigned ? EF_Signed : 0));
        }
        return id;
      }
      // A simple operand: extended here. An unsized constant whose leftmost bit is x or z
      // extends with it to the size of the expression (3.5.1).
      const LogicVec& v = consts[e.a];
      Bit top = v.msb();
      bool unknownTop = (e.flags & EF_Unsized) && (top == Bit::X || top == Bit::Z);
      const bool withTop = unknownTop || (isSigned && e.isSigned());
      const NodeKind k = kind(e.node);
      if (k != NodeKind::IntLit && k != NodeKind::BasedLit && k != NodeKind::SizedLit && k != NodeKind::StringLit)
        return addConst(lv::resize(v, width, withTop), isSigned, e.node,
                        static_cast<uint8_t>(e.flags & (EF_Unsized | EF_String)));
      const auto [at, fresh] = extended_.try_emplace(uint64_t(e.a) << 32 | uint64_t(width) << 1 | withTop,
                                                     static_cast<uint32_t>(consts.size()));
      if (fresh) consts.push_back(lv::resize(v, width, withTop));
      e.a = at->second;
      e.width = width;
      e.flags = static_cast<uint8_t>((e.flags & (EF_Unsized | EF_String)) | (isSigned ? EF_Signed : 0));
      return addExpr(e);
    }
    case EOp::Neg:
    case EOp::BitNot: exprs[id].a = fixWidth(e.a, width, isSigned); break;
    case EOp::Add:
    case EOp::Sub:
    case EOp::Mul:
    case EOp::Div:
    case EOp::Mod:
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor:
    case EOp::BitXnor: {
      uint32_t a = fixWidth(e.a, width, isSigned), b = fixWidth(e.b, width, isSigned);
      exprs[id].a = a;
      exprs[id].b = b;
      break;
    }
    case EOp::Shl:
    case EOp::Shr:
    case EOp::AShl:
    case EOp::AShr:
    case EOp::Pow:
      exprs[id].a = fixWidth(e.a, width, isSigned);  // the right operand is self-determined and already final
      break;
    case EOp::Cond: {
      uint32_t b = fixWidth(e.b, width, isSigned), c = fixWidth(e.c, width, isSigned);
      exprs[id].b = b;
      exprs[id].c = c;
      break;
    }
    default: {
      // A self-determined result (a name, a select, a concatenation, a comparison, a
      // call): a simple operand of the context.
      if (e.width == width) return id;
      Expr r;
      r.op = EOp::Resize;
      r.width = width;
      r.flags = static_cast<uint8_t>((isSigned && e.isSigned()) ? EF_Signed : 0);
      r.a = id;
      r.node = e.node;
      return addExpr(r);  // the node's sign bit says how it extends
    }
  }
  exprs[id].width = width;
  exprs[id].flags = static_cast<uint8_t>((exprs[id].flags & ~EF_Signed) | (isSigned ? EF_Signed : 0));
  return id;
}

uint32_t Elaborator::bindExpr(uint32_t scope, uint32_t node, uint32_t ctxWidth, bool constant) {
  uint32_t e = noString(bindSelf(scope, node, constant), "as a number");
  if (exprs[e].isReal()) return e;
  return fixWidth(e, std::max(ctxWidth, exprs[e].width), exprs[e].isSigned());
}

// How many bits a self-determined expression can fill, for the lint `truncation`: its width by
// Table 5-22, but of an unsized constant (32 bits) only the bits its value takes, so that
// `count = count + 1` is no truncation.
uint32_t Elaborator::neededBits(uint32_t expr) const {
  const Expr& e = exprs[expr];
  switch (e.op) {
    case EOp::Const: {
      if (e.isReal() || (e.flags & EF_String)) return e.width;
      const LogicVec& v = consts[e.a];
      uint32_t n = v.width();
      const Bit sign = e.isSigned() && n ? v.bit(n - 1) : Bit::Zero;
      while (n > 1 && v.bit(n - 1) == sign) --n;
      return sign == Bit::Zero ? n : std::min(n + 1, v.width());
    }
    case EOp::Resize: return std::min(e.width, neededBits(e.a));
    case EOp::Neg:
    case EOp::BitNot: return neededBits(e.a);
    case EOp::Shl:
    case EOp::Shr:
    case EOp::AShl:
    case EOp::AShr: return neededBits(e.a);
    case EOp::Add:
    case EOp::Sub:
    case EOp::Mul:
    case EOp::Div:
    case EOp::Mod:
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor:
    case EOp::BitXnor: return std::max(neededBits(e.a), neededBits(e.b));
    case EOp::Cond: return std::max(neededBits(e.b), neededBits(e.c));
    default: return e.width;
  }
}

// The right-hand side of an assignment: its context is the wider of the two sides (5.4.1),
// its sign comes from the right-hand side alone (5.5.1).
uint32_t Elaborator::bindAssignRhs(uint32_t scope, uint32_t node, uint32_t lhsWidth, bool lhsReal, bool lhsString) {
  uint32_t e = bindSelf(scope, node, constantContext);
  if (lhsString) return toStringExpr(e);
  e = noString(e, "where a variable, net or argument of another type takes the value");
  if (lhsReal) return toRealExpr(e);
  if (exprs[e].isReal()) return toVecExpr(e, lhsWidth, true);
  if (exprs[e].width > lhsWidth && diags.asks(DiagId::DigTruncation) && !quiet)
    if (const uint32_t bits = neededBits(e); bits > lhsWidth && warned_.insert(node).second)
      err(DiagId::DigTruncation, node)
          .arg(static_cast<long long>(bits))
          .arg(static_cast<long long>(lhsWidth))
          .label("its upper bits are lost (IEEE 1364-2005 5.6)");
  return fixWidth(e, std::max(lhsWidth, exprs[e].width), exprs[e].isSigned());
}

bool Elaborator::isStringLike(uint32_t expr) const {
  const Expr& e = exprs[expr];
  if (e.flags & EF_StrId) return true;
  if (e.op == EOp::Const) return (e.flags & EF_String) != 0;  // (an errorExpr is none)
  if (e.op == EOp::Repl) return isStringLike(e.b);
  if (e.op != EOp::Concat) return false;
  for (uint32_t i = 0; i < extra[e.a]; ++i)
    if (!isStringLike(extra[e.a + 1 + i])) return false;
  return true;
}
uint32_t Elaborator::stringCall(Sys f, const std::vector<uint32_t>& args, uint32_t node) {
  Expr e;
  e.op = EOp::SysCall;
  e.a = static_cast<uint32_t>(f);
  e.b = addExtra(args);
  e.c = e.node = node;
  e.width = 32;
  e.flags = static_cast<uint8_t>(f == Sys::StrCmp ? EF_Signed : EF_StrId);
  return addExpr(e);
}
uint32_t Elaborator::toStringExpr(uint32_t expr) {
  if (isString(expr)) return expr;
  uint32_t node = exprs[expr].node;
  if (!isStringLike(expr)) {
    err(DiagId::SemaTypeMismatch, node)
        .arg("a string or a string literal")
        .arg(exprs[expr].isReal() ? "a real" : "an integral value")
        .label("(LRM 3.3)");
    return errorExpr(node);
  }
  return stringCall(Sys::StrOf, {finish(expr)}, node);
}
uint32_t Elaborator::noString(uint32_t expr, const char* where) {
  if (!isString(expr)) return expr;
  uint32_t node = exprs[expr].node;
  err(DiagId::SemaTypeMismatch, node)
      .arg("a number")
      .arg("a string")
      .label(std::string("a string cannot be used ") + where + " (LRM 3.3)");
  return errorExpr(node);
}

uint32_t Elaborator::bindCondition(uint32_t scope, uint32_t node) {
  uint32_t e = noString(bindSelf(scope, node, constantContext), "as a condition");
  return exprs[e].isReal() ? e : finish(e);
}

std::vector<uint32_t> Elaborator::bindCase(uint32_t scope, uint32_t node, bool constant) {
  std::vector<uint32_t> all;
  std::span<const uint32_t> items = ast.list(NodeId(node));
  if (items.empty()) return all;
  all.push_back(bindSelf(scope, items[0], constant));
  for (uint32_t item : items.subspan(1)) {
    if (kind(item) != NodeKind::CaseItem) continue;
    std::span<const uint32_t> parts = ast.list(NodeId(item));  // the expressions, then the statement
    for (size_t k = 0; k + 1 < parts.size(); ++k) all.push_back(bindSelf(scope, parts[k], constant));
  }
  if (std::ranges::any_of(all, [&](uint32_t e) { return isString(e); }))  // equal strings have equal numbers
    for (uint32_t& e : all) e = toStringExpr(e);
  // All are sized to the widest and signed only when all of them are; with a real one all are real.
  bool real = false, isSigned = true;
  uint32_t width = 1;
  for (uint32_t e : all) {
    real = real || exprs[e].isReal();
    isSigned = isSigned && exprs[e].isSigned();
    width = std::max(width, exprs[e].width);
  }
  for (uint32_t& e : all) e = real ? toRealExpr(e) : fixWidth(e, width, isSigned);
  return all;
}

// ---- expressions, self-determined ------------------------------------------------------------------------
uint32_t Elaborator::bindSelf(uint32_t scope, uint32_t node, bool constant) {
  node = unwrap(node);
  switch (kind(node)) {
    case NodeKind::IntLit:
    case NodeKind::RealLit:
    case NodeKind::StringLit:
    case NodeKind::BasedLit:
    case NodeKind::SizedLit: return literal(node);
    case NodeKind::Ident:
    case NodeKind::Member:
    case NodeKind::Index:
    case NodeKind::RangeSelect: return bindName(scope, node, constant);
    case NodeKind::Call:
      return tokKind(ast.mainToken(NodeId(node))) == TK::SystemIdentifier ? bindSysCall(scope, node, constant)
                                                                          : bindCall(scope, node, constant);
    case NodeKind::HierCall: return bindCall(scope, node, constant);
    case NodeKind::MinTypMax:  // the typical value (5.3)
      return bindSelf(scope, ast.extra[ast.rhs(NodeId(node))], constant);
    case NodeKind::EmptyArg: {
      Expr e;
      e.op = EOp::Empty;
      e.node = node;
      return addExpr(e);
    }
    case NodeKind::Unary: return bindUnary(scope, node, constant);
    case NodeKind::Binary: return bindBinary(scope, node, constant);
    case NodeKind::Ternary: return bindTernary(scope, node, constant);
    case NodeKind::Concat: return bindConcat(scope, node, constant);
    case NodeKind::Replicate: return bindReplicate(scope, node, constant);
    case NodeKind::Error: return errorExpr(node);
    default:
      err(DiagId::DigUnsupported, node).arg("this expression (`" + std::string(info(kind(node)).dumpName) + "`)");
      return errorExpr(node);
  }
}

std::string Elaborator::unescape(std::string_view literal) const {
  return unescapeString(literal);
}

// ---- constant expressions ----------------------------------------------------------------------------------
bool Elaborator::constValue(uint32_t scope, uint32_t node, Value& out, bool quietly, bool* isSigned, bool* isString,
                            uint32_t ctxWidth) {
  if (quietly && quiet++ == 0) quietSink = DiagSink();
  uint32_t errorsBefore = sink().errorCount();
  bool saved = constantContext;
  constantContext = true;
  uint32_t e = bindExpr(scope, node, ctxWidth, true);
  constantContext = saved;
  bool ok = sink().errorCount() == errorsBefore;
  if (ok) {
    if (isSigned) *isSigned = exprs[e].isSigned();
    if (isString) *isString = (exprs[e].flags & EF_String) != 0;
    ok = evalConst(e, out);
  }
  if (quietly) --quiet;
  return ok;
}

bool Elaborator::evalConst(uint32_t expr, Value& out) {
  const uint32_t errorsBefore = sink().errorCount();
  const bool savedFailed = constEval->failed;
  constEval->failed = false;
  out = constEval->eval(expr);
  const bool ok = !constEval->failed && sink().errorCount() == errorsBefore;
  constEval->failed = savedFailed;
  return ok;
}

bool Elaborator::constInt(uint32_t scope, uint32_t node, int64_t& out, const char* what) {
  Value v;
  bool isSigned = false;
  if (!constValue(scope, node, v, false, &isSigned)) return false;
  if (v.isReal) {
    err(DiagId::DigBadRange, node).arg(std::string(what) + " must be an integer, not a real");
    return false;
  }
  if (!lv::toInt64(v.v, isSigned, out)) {
    err(DiagId::DigBadRange, node)
        .arg(std::string(what) + (v.v.hasUnknown() ? " contains x or z" : " does not fit in 64 bits"));
    return false;
  }
  return true;
}

bool Elaborator::isConstExpr(uint32_t expr, bool (*pure)(uint32_t function)) const {
  const Expr& e = exprs[expr];
  auto is = [&](uint32_t operand) {
    return isConstExpr(operand, pure);
  };
  auto all = [&](uint32_t list) {
    return std::ranges::all_of(std::span(extra).subspan(list + 1, extra[list]), is);
  };
  switch (e.op) {
    case EOp::Const:
    case EOp::RealConst: return true;
    case EOp::Read:
    case EOp::ReadElem:
    case EOp::Scope:
    case EOp::Empty:
    case EOp::Call: return false;
    case EOp::SysCall: return pure && pure(e.a) && all(e.b);
    case EOp::Concat: return all(e.a);
    case EOp::Repl: return is(e.b);
    case EOp::PartSel:
    case EOp::Neg:
    case EOp::BitNot:
    case EOp::LogNot:
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor:
    case EOp::Resize:
    case EOp::ToReal:
    case EOp::ToVec: return is(e.a);
    case EOp::Cond: return is(e.a) && is(e.b) && is(e.c);
    default: return is(e.a) && is(e.b);
  }
}

// ---- what an expression reads (for @* and for continuous assignments) ---------------------------------------
void Elaborator::collectReads(uint32_t expr, std::vector<uint32_t>& objs) const {
  design.collectReads(expr, objs);
}

}  // namespace vams::elab
