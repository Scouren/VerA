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
#include <cmath>

#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"
#include "vams/sim/dist.h"
#include "vams/sim/format.h"
#include "vams/sim/logic_format.h"

namespace vams::elab {

using TK = TokenKind;

namespace {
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

// ---- literals (3.5) -----------------------------------------------------------------------------
uint32_t Elaborator::literal(uint32_t node) {
  if (literalOf_.empty()) literalOf_.assign(ast.size(), kNone32);
  if (const uint32_t at = literalOf_[node]; at != kNone32) return addExpr(Expr(literals_[at]));
  const uint32_t errors = sink().errorCount(), e = readLiteral(node);
  if (!quiet && sink().errorCount() == errors) literalOf_[node] = static_cast<uint32_t>(literals_.size()), literals_.push_back(exprs[e]);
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
    case NodeKind::RealLit:
      return addRealConst(parseNumber(text), node);
    case NodeKind::StringLit:
      return addConst(LogicVec::fromString(unescape(text.substr(1, text.size() >= 2 && text.back() == '"' ? text.size() - 2 : text.size() - 1))), false, node, EF_String);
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
        if (text[i] != ' ' && text[i] != '\t' && text[i] != '\n' && text[i] != '\r' && text[i] != '\f') digits += text[i];
      LogicVec v;
      char bad = 0;
      if (digits.empty() || !lv::parseDigits(digits, base, v, bad)) {
        if (!digits.empty()) errTok(DiagId::DigBadLiteral, tok).arg(text).arg(std::string("`") + bad + "` is not a digit of the base");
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
      if (!lv::parseDigits(tokText(sizeTok), 10, sizeV, bad) || !lv::toUint64(sizeV, size) || size == 0 || size > (1u << 26)) {
        errTok(DiagId::DigBadLiteral, sizeTok).arg(std::string(tokText(sizeTok)) + std::string(text)).arg(size == 0 ? "the size of a constant is a non-zero unsigned number (IEEE 1364-2005 3.5.1)" : "the size is too large");
        return errorExpr(node);
      }
      uint32_t width = static_cast<uint32_t>(size);
      if (v.width() > width) {
        // More digits than the size: truncated on the left; worth a warning when bits are lost.
        LogicVec lost = lv::shr(v, width);
        bool decimalUnknown = base == 10 && v.width() == 1;
        if (!decimalUnknown && !lost.isZero() && !(base != 10 && lv::redOr(lv::select(v, width, v.width() - width)) == Bit::Zero))
          errTok(DiagId::DigWarning, tok).arg("the constant `" + std::string(tokText(sizeTok)) + std::string(text) + "` has more digits than its size: the value is truncated to " + std::to_string(width) + " bit(s)");
      }
      return addConst(extend(v, width), isSigned, node);
    }
    default:
      return errorExpr(node);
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
        return addConst(lv::resize(v, width, withTop), isSigned, e.node, static_cast<uint8_t>(e.flags & (EF_Unsized | EF_String)));
      const auto [at, fresh] = extended_.try_emplace(uint64_t(e.a) << 32 | uint64_t(width) << 1 | withTop, static_cast<uint32_t>(consts.size()));
      if (fresh) consts.push_back(lv::resize(v, width, withTop));
      e.a = at->second;
      e.width = width;
      e.flags = static_cast<uint8_t>((e.flags & (EF_Unsized | EF_String)) | (isSigned ? EF_Signed : 0));
      return addExpr(e);
    }
    case EOp::Neg:
    case EOp::BitNot:
      exprs[id].a = fixWidth(e.a, width, isSigned);
      break;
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
      exprs[id].a = fixWidth(e.a, width, isSigned);   // the right operand is self-determined and already final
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
      return addExpr(r);   // the node's sign bit says how it extends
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
    case EOp::Neg: case EOp::BitNot: return neededBits(e.a);
    case EOp::Shl: case EOp::Shr: case EOp::AShl: case EOp::AShr: return neededBits(e.a);
    case EOp::Add: case EOp::Sub: case EOp::Mul: case EOp::Div: case EOp::Mod: case EOp::BitAnd: case EOp::BitOr: case EOp::BitXor: case EOp::BitXnor:
      return std::max(neededBits(e.a), neededBits(e.b));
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
      err(DiagId::DigTruncation, node).arg(static_cast<long long>(bits)).arg(static_cast<long long>(lhsWidth)).label("its upper bits are lost (IEEE 1364-2005 5.6)");
  return fixWidth(e, std::max(lhsWidth, exprs[e].width), exprs[e].isSigned());
}

bool Elaborator::isStringLike(uint32_t expr) const {
  const Expr& e = exprs[expr];
  if (e.flags & EF_StrId) return true;
  if (e.op == EOp::Const) return (e.flags & EF_String) != 0;   // (an errorExpr is none)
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
    err(DiagId::SemaTypeMismatch, node).arg("a string or a string literal").arg(exprs[expr].isReal() ? "a real" : "an integral value").label("(LRM 3.3)");
    return errorExpr(node);
  }
  return stringCall(Sys::StrOf, {finish(expr)}, node);
}
uint32_t Elaborator::noString(uint32_t expr, const char* where) {
  if (!isString(expr)) return expr;
  uint32_t node = exprs[expr].node;
  err(DiagId::SemaTypeMismatch, node).arg("a number").arg("a string").label(std::string("a string cannot be used ") + where + " (LRM 3.3)");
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
    std::span<const uint32_t> parts = ast.list(NodeId(item));   // the expressions, then the statement
    for (size_t k = 0; k + 1 < parts.size(); ++k) all.push_back(bindSelf(scope, parts[k], constant));
  }
  if (std::ranges::any_of(all, [&](uint32_t e) { return isString(e); }))   // equal strings have equal numbers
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

// ---- names, selects (5.2) ------------------------------------------------------------------------------
bool Elaborator::integralIndex(uint32_t index, std::string_view name) {
  if (exprs[index].isReal()) err(DiagId::DigBadSelect, exprs[index].node).arg(name).arg("an index cannot be a real");
  return !exprs[index].isReal();
}
// Applies the selects comps[from..] and `rangeNode` to `base`, a vector with `range`.
uint32_t Elaborator::selectOf(uint32_t scope, uint32_t base, Dim range, bool hasRange, const std::vector<PathComp>& comps, size_t from, uint32_t rangeNode,
                       uint32_t node, std::string_view name, bool constant) {
  size_t n = comps.size() - from;
  if (n == 0 && rangeNode == 0) return base;
  if (exprs[base].isReal()) {
    err(DiagId::DigBadSelect, node).arg(name).arg("a real has no bits to select (IEEE 1364-2005 4.8.1)");
    return errorExpr(node);
  }
  if (!hasRange) {
    err(DiagId::DigBadSelect, node).arg(name).arg("it is a scalar, which has no bit-select or part-select (IEEE 1364-2005 5.2.1)");
    return errorExpr(node);
  }
  if (n > 1 || (n == 1 && rangeNode != 0)) {
    err(DiagId::DigBadSelect, node).arg(name).arg("too many indices");
    return errorExpr(node);
  }
  if (n == 1) {
    Expr e;
    e.op = EOp::BitSel;
    e.width = 1;
    e.a = base;
    e.b = bindExpr(scope, comps[from].node, 0, constant);
    if (!integralIndex(e.b, name)) return errorExpr(node);
    e.c = static_cast<uint32_t>(extra.size());
    pushDim(extra, range);
    e.node = node;
    return addExpr(e);
  }
  TK op = tokKind(ast.mainToken(NodeId(rangeNode)));
  uint32_t pair = ast.rhs(NodeId(rangeNode));
  uint32_t first = ast.extra[pair], second = ast.extra[pair + 1];
  bool descending = range.left >= range.right;
  if (op == TK::Colon) {
    int64_t msb = 0, lsb = 0;
    {   // bounds beyond 64 bits (known, no x or z): outside every declared range, so the
        // select reads x in each of its bits (IEEE 1364-2005 5.2.1)
      Value a, b;
      bool sa = false, sb = false;
      ++quiet;
      bool known = constValue(scope, first, a, false, &sa) && constValue(scope, second, b, false, &sb) && !a.isReal && !b.isReal && !a.v.hasUnknown() && !b.v.hasUnknown();
      --quiet;
      int64_t ia = 0, ib = 0;
      if (known && (!lv::toInt64(a.v, sa, ia) || !lv::toInt64(b.v, sb, ib))) {
        uint32_t wide = std::max(a.v.width(), b.v.width()) + 1;
        LogicVec ea = lv::resize(a.v, wide, sa), eb = lv::resize(b.v, wide, sb);
        bool aGreater = lv::compare(ea, eb, true) > 0;
        int64_t span = 0;
        if (lv::toInt64(aGreater ? lv::sub(ea, eb) : lv::sub(eb, ea), true, span) && span >= 0 && span < (int64_t(1) << 26) &&
            (span == 0 || aGreater == descending))
          return addConst(LogicVec::filled(static_cast<uint32_t>(span) + 1, Bit::X), false, node);
      }
    }
    if (!constInt(scope, first, msb, "a part-select bound") || !constInt(scope, second, lsb, "a part-select bound")) return errorExpr(node);
    if (msb != lsb && (msb > lsb) != descending) {
      err(DiagId::DigBadSelect, rangeNode).arg(name).arg("the part-select [" + std::to_string(msb) + ":" + std::to_string(lsb) + "] runs against the declared range [" +
                                                        std::to_string(range.left) + ":" + std::to_string(range.right) + "] (IEEE 1364-2005 5.2.1)");
      return errorExpr(node);
    }
    int64_t lo = range.partLow(lsb);
    uint64_t w = static_cast<uint64_t>(msb > lsb ? msb - lsb : lsb - msb) + 1;
    if (w > (1u << 26)) {
      err(DiagId::DigBadSelect, rangeNode).arg(name).arg("the part-select is too wide");
      return errorExpr(node);
    }
    Expr e;
    e.op = EOp::PartSel;
    e.width = static_cast<uint32_t>(w);
    e.a = base;
    e.b = static_cast<uint32_t>(static_cast<int32_t>(std::clamp<int64_t>(lo, INT32_MIN / 2, INT32_MAX / 2)));
    e.node = node;
    return addExpr(e);
  }
  // base +: width, base -: width
  int64_t w = 0;
  if (!constInt(scope, second, w, "the width of an indexed part-select")) return errorExpr(node);
  if (w <= 0 || w > (1 << 26)) {
    err(DiagId::DigBadSelect, rangeNode).arg(name).arg("the width of an indexed part-select is a positive constant (IEEE 1364-2005 5.2.1)");
    return errorExpr(node);
  }
  Expr e;
  e.op = EOp::IdxPartSel;
  e.width = static_cast<uint32_t>(w);
  e.a = base;
  e.b = bindExpr(scope, first, 0, constant);
  if (!integralIndex(e.b, name)) return errorExpr(node);
  e.c = static_cast<uint32_t>(extra.size());
  pushDim(extra, range);
  extra.push_back(op == TK::MinusColon ? 1 : 0);
  e.node = node;
  return addExpr(e);
}

uint32_t Elaborator::bindName(uint32_t scope, uint32_t node, bool constant) {
  uint32_t rangeNode = 0, base = node;
  if (kind(base) == NodeKind::RangeSelect) {
    rangeNode = base;
    base = unwrap(ast.lhs(NodeId(base)));
  }
  std::vector<PathComp> comps;
  flattenPath(base, comps);
  if (comps.empty() || comps[0].isIndex) {
    err(DiagId::DigBadSelect, node).arg("this expression").arg("only a name can be followed by a select (IEEE 1364-2005 5.2.1)");
    return errorExpr(node);
  }
  size_t used = 0;
  uint32_t found = kNone32;
  Entity ent = resolvePath(scope, comps, used, &found);
  std::string nameText(identName(tokText(comps[0].tok)));
  if (ent.kind == Entity::None) {
    bool simple = true;
    for (size_t i = 1; i < comps.size(); ++i) simple = simple && comps[i].isIndex;
    if (simple && used <= 1) {
      if (implicitNetsAllowed && !constant) {
        uint32_t id = implicitNet(scope, comps[0].tok);
        if (id == kNone32) return errorExpr(node);
        ent = Entity{Entity::Object, id};
        used = 1;
      } else {
        errTok(DiagId::SemaUnknownName, comps[0].tok).arg("name").arg(nameText).label("not declared");
        return errorExpr(node);
      }
    } else {
      size_t at = std::min(used, comps.size() - 1);
      while (at > 0 && comps[at].isIndex) --at;
      err(DiagId::DigHierName, node).arg(pathText(scope, base)).arg("`" + std::string(identName(tokText(comps[at].tok))) + "` is not declared there (IEEE 1364-2005 12.5)");
      return errorExpr(node);
    }
  }
  for (size_t i = used; i < comps.size(); ++i)
    if (!comps[i].isIndex) {
      errTok(DiagId::DigHierName, comps[i].tok).arg(pathText(scope, base)).arg("`" + std::string(identName(tokText(comps[i - 1].isIndex ? comps[0].tok : comps[i - 1].tok))) + "` is not a scope: it has no members");
      return errorExpr(node);
    }
  nameText = std::string(identName(tokText(comps[used - 1].isIndex && used >= 2 ? comps[used - 2].tok : comps[used - 1].tok)));
  switch (ent.kind) {
    case Entity::Object: {
      const Decl o = objects[ent.id];
      if (constant) {
        err(DiagId::ConstNotConstant, node).arg("`" + nameText + "`").label("a net or a variable has no value at compile time");
        return errorExpr(node);
      }
      if (o.kind == ObjKind::Event) {
        if (!eventContext && !sysTaskArgs) {
          err(DiagId::DigNotAllowed, node).arg("the named event `" + nameText + "` as a value").arg("(IEEE 1364-2005 9.7.3: a named event holds no data; it can only be triggered and waited on)");
          return errorExpr(node);
        }
        if (o.declTok > ast.firstToken(NodeId(node)) && found != kNone32 && scopes[found].module == scopes[scope].module && comps.size() - (comps.size() - used) == 1)
          err(DiagId::DigDeclRule, node).arg(nameText).arg("a named event is declared before it is used (IEEE 1364-2005 9.7.3)");
        for (size_t i = used; i < comps.size() && i < used + o.dims.size(); ++i) {
          uint32_t ix = bindSelf(scope, comps[i].node, false);
          if (exprs[ix].isReal()) {
            err(DiagId::DigBadSelect, comps[i].node).arg(nameText).arg("an event array index is integral, not a real (IEEE 1364-2005 9.7.3)");
            return errorExpr(node);
          }
        }
      }
      size_t nIdx = comps.size() - used;
      Expr e;
      e.node = node;
      e.width = o.kind == ObjKind::Event ? 32 : o.width;
      e.flags = static_cast<uint8_t>((o.isSigned ? EF_Signed : 0) | (o.kind == ObjKind::Real ? (EF_Real | EF_Signed) : 0) | EF_Lvalue |
                                     (o.kind == ObjKind::Var && o.var == VarType::String ? EF_StrId : 0));
      size_t dims = o.dims.size();
      if (dims == 0) {
        e.op = EOp::Read;
        e.a = ent.id;
      } else if (nIdx == 0 && rangeNode == 0) {
        if (!sysTaskArgs) {
          err(DiagId::DigBadSelect, node).arg(nameText).arg("an array can only be used element by element (IEEE 1364-2005 4.9.3)");
          return errorExpr(node);
        }
        e.op = EOp::Read;   // the whole array: $readmemh("file", mem)
        e.a = ent.id;
        return addExpr(e);
      } else if (nIdx < dims) {
        err(DiagId::DigBadSelect, node).arg(nameText).arg("the array has " + std::to_string(dims) + " dimension(s); every one needs an index (IEEE 1364-2005 4.9.3)");
        return errorExpr(node);
      } else {
        std::vector<uint32_t> idx;
        for (size_t i = 0; i < dims; ++i) {
          uint32_t ix = bindExpr(scope, comps[used + i].node, 0, false);
          if (exprs[ix].isReal()) ix = toVecExpr(ix, 32, true);
          idx.push_back(ix);
        }
        e.op = EOp::ReadElem;
        e.a = ent.id;
        e.b = addExtra(idx);
      }
      uint32_t baseExpr = addExpr(e);
      if ((e.flags & EF_StrId) && (nIdx > dims || rangeNode)) {
        err(DiagId::DigBadSelect, node).arg(nameText).arg("a string has no bits to select (Verilog-AMS 3.3)");
        return errorExpr(node);
      }
      bool hasRange = o.hasRange || (o.kind == ObjKind::Var && o.var != VarType::Reg);
      return selectOf(scope, baseExpr, o.range, hasRange, comps, used + dims, rangeNode, node, nameText, false);
    }
    case Entity::Param: {
      const Param p = params[ent.id];
      if (p.specparam && rangeContext) {
        err(DiagId::DigParamRule, node).arg(nameText).arg("a specify parameter is not used in the range of a declaration (IEEE 1364-2005 4.10.3)");
        return errorExpr(node);
      }
      if (p.specparam && paramContext) {
        err(DiagId::DigParamRule, node).arg(nameText).arg("a parameter's value cannot use a specify parameter (IEEE 1364-2005 4.10.3)");
        return errorExpr(node);
      }
      if (p.specparam && ast.mainToken(NodeId(p.node)) > ast.firstToken(NodeId(node)) && scopes[found].kind == ScopeKind::Module)
        err(DiagId::DigParamRule, node).arg(nameText).arg("a specify parameter is declared before it is referenced (IEEE 1364-2005 4.10.3)");
      if (p.fromSimulator) {
        err(DiagId::ConstNotConstant, node).arg("the parameter `" + std::string(nameText) + "`, whose value comes from `$simparam`,");
        return errorExpr(node);
      }
      if (comps.size() > used && !paramDimensions(ent.id).empty()) return bindParamElement(scope, ent.id, std::span(comps).subspan(used), node);
      uint32_t c;
      if (p.isReal) c = addRealConst(p.real, node);
      else c = addConst(p.value, p.isSigned, node, static_cast<uint8_t>(p.isString ? EF_String : 0));
      if (paramConstsOut) paramConstsOut->emplace_back(c, ent.id);
      if (p.stringType && !constant && comps.size() == used && !rangeNode) return toStringExpr(c);
      Dim range = p.hasRange ? p.range : Dim{static_cast<int64_t>(p.value.width()) - 1, 0};
      return selectOf(scope, c, range, true, comps, used, rangeNode, node, nameText, constant);
    }
    case Entity::GenvarValue:
      return selectOf(scope, addConst(LogicVec::fromInt(32, scopes[ent.id].genvarValue), true, node), Dim{31, 0}, true, comps, used, rangeNode, node, nameText, constant);
    case Entity::Genvar:
      if (!genvarLive[ent.id]) {
        err(DiagId::DigGenerateRule, node).arg("the genvar `" + nameText + "` has a value only inside its generate loop (IEEE 1364-2005 12.4.1)");
        return errorExpr(node);
      }
      return selectOf(scope, addConst(LogicVec::fromInt(32, genvarVals[ent.id]), true, node), Dim{31, 0}, true, comps, used, rangeNode, node, nameText, constant);
    case Entity::Scope: {
      if (!sysTaskArgs || comps.size() != used || rangeNode) {
        err(DiagId::SemaNotAValue, node).arg("scope").arg(nameText).label("a module instance or block has no value");
        return errorExpr(node);
      }
      Expr e;
      e.op = EOp::Scope;
      e.a = ent.id;
      e.width = 1;
      e.node = node;
      return addExpr(e);
    }
    case Entity::Function:
    case Entity::Task:
      if (routineArgs && comps.size() == used && !rangeNode) {   // $list, $scope: the scope of a task or function
        Expr e;
        e.op = EOp::Scope;
        e.a = routines[ent.id].scope;
        e.width = 1;
        e.node = node;
        return addExpr(e);
      }
      if (ent.kind == Entity::Task) {
        err(DiagId::DigBadCall, node).arg(nameText).arg("a task is enabled by a statement; it has no value (IEEE 1364-2005 10.2.2)");
        return errorExpr(node);
      }
      err(DiagId::DigBadCall, node).arg(nameText).arg("a function call needs its argument list (IEEE 1364-2005 10.4.3)");
      return errorExpr(node);
    default:
      return errorExpr(node);
  }
}


// A constant expression (a parameter, a range) may call a function that is written after it, in one of the
// generate blocks around it or in its module (10.4.5): declares it, unless `found`, a scope further in,
// has the name.
bool Elaborator::declareCalledFunction(uint32_t scope, uint32_t nameTok, uint32_t found) {
  for (uint32_t s = scope; s != kNone32 && s != found; s = scopes[s].parent) {
    const ScopeKind k = scopes[s].kind;
    if (k == ScopeKind::Root) break;
    if (k == ScopeKind::Module || (k == ScopeKind::GenBlock && kind(scopes[s].defNode) == NodeKind::GenBlock)) {
      for (uint32_t child : ast.list(NodeId(scopes[s].defNode))) {
        const uint32_t f = unwrap(child);
        if (kind(f) != NodeKind::FunctionDecl || tokSym(ast.mainToken(NodeId(f))) != tokSym(nameTok)) continue;
        declareRoutine(s, f, RoutineKind::Function);
        return true;
      }
    }
    if (k == ScopeKind::Module) break;
  }
  return false;
}

// ---- calls ------------------------------------------------------------------------------------------------
uint32_t Elaborator::bindCall(uint32_t scope, uint32_t node, bool constant) {
  std::span<const uint32_t> args = ast.list(NodeId(node));
  Entity ent;
  uint32_t nameTok = ast.mainToken(NodeId(node));
  std::string nameText;
  if (kind(node) == NodeKind::HierCall) {
    if (args.empty()) return errorExpr(node);
    ent = lookupHier(scope, args[0], nullptr, false);
    nameText = pathText(scope, args[0]);
    args = args.subspan(1);
    if (ent.kind == Entity::None) return errorExpr(node);
  } else {
    nameText = std::string(identName(tokText(nameTok)));
    uint32_t found = kNone32;
    ent = lookupLexical(scope, tokSym(nameTok), &found);
    // Inside a function its own name is the result variable; a call of that name recurses.
    if (ent.kind == Entity::Object && found != kNone32 && scopes[found].kind == ScopeKind::Function && scopes[found].routine != kNone32 &&
        routines[scopes[found].routine].result == ent.id)
      ent = Entity{Entity::Function, scopes[found].routine};
    if (!built && declareCalledFunction(scope, nameTok, ent.kind == Entity::None ? kNone32 : found)) ent = lookupLexical(scope, tokSym(nameTok), &found);
    if (ent.kind == Entity::None && elabOptions.analogMath) {   // Verilog-AMS 4.3: `pow(x, y)` is `$pow(x, y)`
      static constexpr std::pair<std::string_view, std::string_view> kMath[] = {
          {"pow", "$pow"},   {"sqrt", "$sqrt"},   {"exp", "$exp"},     {"ln", "$ln"},       {"log", "$log10"},  {"floor", "$floor"}, {"ceil", "$ceil"},
          {"sin", "$sin"},   {"cos", "$cos"},     {"tan", "$tan"},     {"asin", "$asin"},   {"acos", "$acos"},  {"atan", "$atan"},   {"atan2", "$atan2"},
          {"hypot", "$hypot"}, {"sinh", "$sinh"}, {"cosh", "$cosh"},   {"tanh", "$tanh"},   {"asinh", "$asinh"}, {"acosh", "$acosh"}, {"atanh", "$atanh"}};
      for (const auto& [analog, sys] : kMath)
        if (nameText == analog) return bindSysCall(scope, node, constant, sys);
      if (nameText == "ln1p" || nameText == "expm1") return bindSysCall(scope, node, constant, nameText == "ln1p" ? "$ln1p" : "$expm1");
      if (nameText == "abs" || nameText == "min" || nameText == "max") {   // Table 4-14: as conditional expressions
        std::span<const uint32_t> args = ast.list(NodeId(node));
        bool isAbs = nameText == "abs";
        if (args.size() != (isAbs ? 1u : 2u)) {
          err(DiagId::DigBadCall, node).arg(nameText).arg(isAbs ? "it takes one argument (LRM 4.3)" : "it takes two arguments (LRM 4.3)");
          return errorExpr(node);
        }
        uint32_t a = bindSelf(scope, args[0], constant);
        uint32_t b = isAbs ? kNone32 : bindSelf(scope, args[1], constant);
        bool real = exprs[a].isReal() || (b != kNone32 && exprs[b].isReal());
        if (isAbs) {
          Expr neg;
          neg.op = EOp::Neg;
          neg.node = node;
          neg.a = a;
          neg.width = exprs[a].width;
          neg.flags = exprs[a].flags;
          b = addExpr(neg);
        }
        uint32_t zero = real ? addRealConst(0.0, node) : addConst(LogicVec::fromInt(32, 0), true, node);
        Expr cmp;
        cmp.op = nameText == "max" ? EOp::Gt : EOp::Lt;   // abs: a < 0 ? -a : a; min: a < b ? a : b; max: a > b ? a : b
        cmp.node = node;
        cmp.width = 1;
        uint32_t lhsE = a, rhsE = isAbs ? zero : b;
        if (real) {
          cmp.a = toRealExpr(lhsE);
          cmp.b = toRealExpr(rhsE);
          cmp.c = 2;
        } else {
          uint32_t w = std::max(exprs[lhsE].width, exprs[rhsE].width);
          bool sgn = exprs[lhsE].isSigned() && exprs[rhsE].isSigned();
          cmp.a = fixWidth(lhsE, w, sgn);
          cmp.b = fixWidth(rhsE, w, sgn);
          cmp.c = sgn ? 1 : 0;
        }
        Expr e;
        e.op = EOp::Cond;
        e.node = node;
        e.a = addExpr(cmp);
        uint32_t t = isAbs ? b : a, f = isAbs ? a : b;
        if (real) {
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
    }
    if (ent.kind == Entity::None) {
      errTok(DiagId::SemaUnknownFunction, nameTok).arg(nameText).label("no function with this name is visible here");
      return errorExpr(node);
    }
  }
  if (ent.kind != Entity::Function) {
    err(DiagId::DigBadCall, node).arg(nameText).arg(ent.kind == Entity::Task ? "a task cannot be called in an expression (IEEE 1364-2005 10.2)" : "it is not a function");
    return errorExpr(node);
  }
  const Routine r = routines[ent.id];
  if (args.size() != r.ports.size()) {
    err(DiagId::DigBadCall, node).arg(nameText).arg("it has " + std::to_string(r.ports.size()) + " input(s), but " + std::to_string(args.size()) + " argument(s) are given (IEEE 1364-2005 10.4.3)");
    return errorExpr(node);
  }
  std::vector<uint32_t> bound;
  bool saved = constantContext;
  constantContext = constant;
  for (size_t i = 0; i < args.size(); ++i) {
    if (kind(unwrap(args[i])) == NodeKind::EmptyArg) {
      err(DiagId::DigBadCall, args[i]).arg(nameText).arg("an argument is missing");
      constantContext = saved;
      return errorExpr(node);
    }
    const Decl& port = objects[r.ports[i]];
    bound.push_back(bindAssignRhs(scope, args[i], port.width, port.kind == ObjKind::Real));
  }
  constantContext = saved;
  Expr e;
  e.op = EOp::Call;
  e.a = ent.id;
  e.b = addExtra(bound);
  e.node = node;
  if (r.result != kNone32) {
    const Decl& res = objects[r.result];
    e.width = res.width;
    e.flags = static_cast<uint8_t>((res.isSigned ? EF_Signed : 0) | (res.kind == ObjKind::Real ? (EF_Real | EF_Signed) : 0));
  }
  return addExpr(e);
}

uint32_t Elaborator::bindSysCall(uint32_t scope, uint32_t node, bool constant, std::string_view as) {
  uint32_t nameTok = ast.mainToken(NodeId(node));
  std::string_view name = as.empty() ? tokText(nameTok) : as;
  if (const UserSys* u = userSystf(name)) {
    if (!u->isFunction) {
      err(DiagId::DigBadCall, node).arg(name).arg("a system task has no value; it cannot be used in an expression (it was registered with vpi_register_systf as vpiSysTask)");
      return errorExpr(node);
    }
    if (constant) {
      errTok(DiagId::DigBadCall, nameTok).arg(name).arg("a system function of a VPI application is not a constant function");
      return errorExpr(node);
    }
    std::vector<uint32_t> bound;
    bool savedArgs = sysTaskArgs;
    sysTaskArgs = true;
    for (uint32_t a : ast.list(NodeId(node))) {
      Expr ex;
      ex.op = EOp::Empty;
      ex.node = a;
      if (kind(unwrap(a)) == NodeKind::EmptyArg) {
        bound.push_back(addExpr(ex));
        continue;
      }
      uint32_t x = noString(bindSelf(scope, a, false), "as an argument of a VPI application's function");
      bound.push_back(exprs[x].isReal() || exprs[x].op == EOp::Empty || exprs[x].op == EOp::Scope ? x : finish(x));
    }
    sysTaskArgs = savedArgs;
    Expr e;
    e.op = EOp::SysCall;
    e.a = kUserSys | u->index;
    e.b = addExtra(bound);
    e.c = node;
    e.node = node;
    e.width = u->width;
    e.flags = u->flags;
    uint32_t id = addExpr(e);
    userCallSite(scope, node, u->index, id);
    return id;
  }
  // Verilog-AMS 6.3.6, 9.18: a system parameter of the instance read in a constant (a
  // paramset statement `.seen = $angle;`): Table 9-29's composition down to this scope, as
  // the elaborator knows it (the flattener writes the final expression).
  if (int which = elabOptions.analogMath && ast.list(NodeId(node)).empty() ? systemParamIndex(name) : -1; which >= 0) {
    std::vector<uint32_t> path;
    for (uint32_t s = scope; s != kNone32 && s < scopes.size(); s = scopes[s].parent)
      if (sysAssigns.count(s)) path.push_back(s);
    double v = which == 0 || which >= 4 ? 1.0 : 0.0;
    for (size_t k = path.size(); k-- > 0;)
      for (const SysAssign& as : sysAssigns[path[k]]) {
        Value x;
        if (as.which != which || !constValue(as.scope, as.value, x, true)) continue;
        double d = x.isReal ? x.r : lv::toReal(x.v, true);
        if (which == 0 || which >= 4) v *= d;
        else if (which == 3) v = std::fmod(v + d, 360.0);
        else v += d;
      }
    return addRealConst(v, node);
  }
  if (elabOptions.analogMath && (name == "$param_given" || name == "$port_connected")) return bindHierarchyDetection(scope, node, name);
  // Verilog-AMS 9.13: $arandom and $rdist_* with a constant seed (a paramset statement, a
  // parameter value): the first draw of the call's own seed; the type string ("global",
  // "instance") selects no other stream for one trial (LRM 9.13.1, 9.13.2).
  if (elabOptions.analogMath && (name == "$arandom" || name.starts_with("$rdist_"))) {
    std::span<const uint32_t> args = ast.list(NodeId(node));
    std::vector<double> a;
    bool ok = !args.empty();
    for (size_t k = 0; ok && k < args.size(); ++k) {
      uint32_t an = unwrap(args[k]);
      if (kind(an) == NodeKind::StringLit) {
        std::string_view t = tokText(ast.mainToken(NodeId(an)));
        if (k + 1 == args.size() && t != "\"global\"" && t != "\"instance\"") {   // LRM 9.13.1, 9.13.2: type_string
          err(DiagId::SemaOperatorArgValue, an).arg(name).arg("type_string").arg("shall be \"global\" or \"instance\" (LRM 9.13.2)");
          return errorExpr(node);
        }
        if (k + 1 != args.size()) ok = false;
        continue;
      }
      Value v;
      ok = constValue(scope, an, v, true);
      if (ok) a.push_back(v.isReal ? v.r : lv::toReal(v.v, true));
    }
    if (ok) {
      int32_t seed = static_cast<int32_t>(static_cast<int64_t>(a[0]));
      auto at = [&](size_t k) { return k < a.size() ? a[k] : 0.0; };
      auto count = [&](size_t k) { return static_cast<int32_t>(at(k)); };
      if (name == "$arandom" && a.size() == 1) return addConst(LogicVec::fromInt(32, dist::random(seed)), true, node);
      double r = 0.0;
      bool known = true;
      bool counted = name == "$rdist_chi_square" || name == "$rdist_t" || name == "$rdist_erlang";
      if (counted && a.size() >= 2 && (at(1) != std::floor(at(1)) || at(1) < 1 || at(1) > 2147483647.0)) {   // LRM 9.13.2
        err(DiagId::SemaOperatorArgValue, unwrap(args[1])).arg(name).arg(name == "$rdist_erlang" ? "k" : "degree_of_freedom").arg("shall be an integer: a fractional or out-of-range count (LRM 9.13.2)");
        return errorExpr(node);
      }
      if ((name == "$rdist_exponential" || name == "$rdist_poisson" || name == "$rdist_erlang") && at(a.size() - 1) <= 0) {
        err(DiagId::SemaOperatorArgValue, unwrap(args[a.size() - 1])).arg(name).arg("mean").arg("shall be greater than 0 (LRM 9.13.2)");
        return errorExpr(node);
      }
      if (name == "$rdist_uniform" && a.size() == 3) r = dist::uniformR(seed, at(1), at(2));
      else if (name == "$rdist_normal" && a.size() == 3) r = dist::normalR(seed, at(1), at(2));
      else if (name == "$rdist_exponential" && a.size() == 2 && at(1) > 0) r = dist::exponentialR(seed, at(1));
      else if (name == "$rdist_poisson" && a.size() == 2 && at(1) > 0) r = dist::poissonR(seed, at(1));
      else if (name == "$rdist_chi_square" && a.size() == 2 && count(1) > 0) r = dist::chiSquareR(seed, count(1));
      else if (name == "$rdist_t" && a.size() == 2 && count(1) > 0) r = dist::tR(seed, count(1));
      else if (name == "$rdist_erlang" && a.size() == 3 && count(1) > 0 && at(2) > 0) r = dist::erlangR(seed, count(1), at(2));
      else known = false;
      if (known) return addRealConst(r, node);
    }
  }
  uint32_t id = sysFuncId(name);
  // Verilog-AMS 9.22: the driver access functions belong to Verilog-AMS (IEEE 1364 does not
  // know them), and only a connect module calls them, on a signal: a net of its own.
  bool driverAccess = id != kNone32 && id >= static_cast<uint32_t>(Sys::DriverCount) && id <= static_cast<uint32_t>(Sys::ReceiverCount);
  if (driverAccess && !elabOptions.analogMath) id = kNone32;
  if (!elabOptions.analogMath && (id == static_cast<uint32_t>(Sys::Abstime) || id == static_cast<uint32_t>(Sys::Ln1p) || id == static_cast<uint32_t>(Sys::Expm1))) id = kNone32;   // Verilog-AMS only
  if (driverAccess && id != kNone32) {
    if (!inConnectModule(scope)) {
      errTok(DiagId::DigBadCall, nameTok).arg(name).arg("a driver access function can be called only from a connect module (LRM 9.22)");
      return errorExpr(node);
    }
    std::span<const uint32_t> args = ast.list(NodeId(node));
    uint32_t sig = args.empty() ? 0 : unwrap(args[0]);
    uint32_t obj = kNone32;
    if (sig && kind(sig) == NodeKind::Ident) {
      Entity ent = lookup(scope, tokSym(ast.mainToken(NodeId(sig))));
      if (ent.kind == Entity::Object) obj = ent.id;
    }
    if (sig && (obj == kNone32 || objects[obj].kind != ObjKind::Net || objects[obj].count > 1)) {
      err(DiagId::DigBadCall, sig).arg(name).arg("its first argument is a signal: a net of the connect module, by its name (LRM 9.22)");
      return errorExpr(node);
    }
  }
  if (id == kNone32) {
    if (sysTaskId(name) != kNone32) err(DiagId::DigBadCall, node).arg(name).arg("a system task has no value; it cannot be used in an expression");
    else if (elabOptions.analogMath && findBuiltin(name) != kNone32) err(DiagId::ConstNotConstant, node).arg("system function `" + std::string(name) + "`");   // of the analog context
    else errTok(DiagId::SemaUnknownFunction, nameTok).arg(name).label("not a system function this simulator knows").help("the function of a VPI application is known with --vpi=<lib.so>");
    return errorExpr(node);
  }
  const SysInfo& si = kSysTable[id];
  std::vector<uint32_t> bound;
  bool savedArgs = sysTaskArgs;
  sysTaskArgs = true;
  for (uint32_t a : ast.list(NodeId(node))) {
    if (kind(unwrap(a)) == NodeKind::EmptyArg) {
      Expr e;
      e.op = EOp::Empty;
      e.node = a;
      bound.push_back(addExpr(e));
      continue;
    }
    uint32_t x = bindSelf(scope, a, constant);
    bound.push_back(exprs[x].isReal() ? x : finish(x));
  }
  sysTaskArgs = savedArgs;
  {
    uint32_t before = sink().errorCount();
    checkSystemCall(node, id, bound);
    if (sink().errorCount() != before) return errorExpr(node);
  }
  if (id == static_cast<uint32_t>(Sys::Getpattern)) return bound[0];
  if (id == static_cast<uint32_t>(Sys::Scale)) {   // the time unit of the module the value is declared in over this one's (Annex C.9)
    uint32_t arg = unwrap(ast.list(NodeId(node))[0]), found = kNone32;
    if (kind(arg) == NodeKind::Member || kind(arg) == NodeKind::Index) lookupHier(scope, arg, &found, true);
    auto unitOf = [&](uint32_t s) { return scopes[s].module == kNone32 ? scopes[s].timeUnit : scopes[scopes[s].module].timeUnit; };
    bound.push_back(addRealConst(found == kNone32 ? 1.0 : std::pow(10.0, unitOf(found) - unitOf(scope)), node));
  }
  Expr e;
  e.op = EOp::SysCall;
  e.a = id;
  e.b = addExtra(bound);
  e.c = node;
  e.node = node;
  e.width = si.width;
  e.flags = si.flags;
  if (name == "$signed" || name == "$unsigned") {
    if (bound.size() != 1 || exprs[bound[0]].isReal()) {
      err(DiagId::DigBadCall, node).arg(name).arg("it takes one argument that is not a real (IEEE 1364-2005 5.5.1)");
      return errorExpr(node);
    }
    e.width = exprs[bound[0]].width;
  }
  return addExpr(e);
}

// ---- expressions, self-determined ------------------------------------------------------------------------
uint32_t Elaborator::bindSelf(uint32_t scope, uint32_t node, bool constant) {
  node = unwrap(node);
  auto realOperand = [&](uint32_t tok) {
    errTok(DiagId::DigRealOperand, tok).arg(tokText(tok)).label("IEEE 1364-2005 5.1.3, Table 5-2");
    return errorExpr(node);
  };
  switch (kind(node)) {
    case NodeKind::IntLit:
    case NodeKind::RealLit:
    case NodeKind::StringLit:
    case NodeKind::BasedLit:
    case NodeKind::SizedLit:
      return literal(node);
    case NodeKind::Ident:
    case NodeKind::Member:
    case NodeKind::Index:
    case NodeKind::RangeSelect:
      return bindName(scope, node, constant);
    case NodeKind::Call:
      return tokKind(ast.mainToken(NodeId(node))) == TK::SystemIdentifier ? bindSysCall(scope, node, constant) : bindCall(scope, node, constant);
    case NodeKind::HierCall:
      return bindCall(scope, node, constant);
    case NodeKind::MinTypMax:   // the typical value (5.3)
      return bindSelf(scope, ast.extra[ast.rhs(NodeId(node))], constant);
    case NodeKind::EmptyArg: {
      Expr e;
      e.op = EOp::Empty;
      e.node = node;
      return addExpr(e);
    }
    case NodeKind::Unary: {
      uint32_t opTok = ast.mainToken(NodeId(node));
      TK op = tokKind(opTok);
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
          if (real) return realOperand(opTok);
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
          if (real) return realOperand(opTok);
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
    case NodeKind::Binary: {
      uint32_t opTok = ast.mainToken(NodeId(node));
      EOp op = binaryOp(tokKind(opTok));
      uint32_t a = bindSelf(scope, ast.lhs(NodeId(node)), constant), b = bindSelf(scope, ast.rhs(NodeId(node)), constant);
      Expr e;
      e.op = op;
      e.node = node;
      if (isString(a) || isString(b)) {
        if (op == EOp::Eq || op == EOp::Ne || op == EOp::Lt || op == EOp::Le || op == EOp::Gt || op == EOp::Ge) {   // Table 3-3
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
        case EOp::Mod:   // of reals: Verilog-AMS only (LRM 4.2.4: 10 % 3.75 is 2.5)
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
            e.c = exprs[e.b].isSigned() ? 1 : 0;   // the sign of the exponent decides Table 5-6
            return addExpr(e);
          }
          [[fallthrough]];
        case EOp::BitAnd:
        case EOp::BitOr:
        case EOp::BitXor:
        case EOp::BitXnor:
          if (real) return realOperand(opTok);
          e.a = a;
          e.b = b;
          e.width = std::max(exprs[a].width, exprs[b].width);
          e.flags = static_cast<uint8_t>(exprs[a].flags & exprs[b].flags & EF_Signed);
          return addExpr(e);
        case EOp::Shl:
        case EOp::Shr:
        case EOp::AShl:
        case EOp::AShr:
          if (real) return realOperand(opTok);
          e.a = a;
          e.b = finish(b);
          e.width = exprs[a].width;
          e.flags = static_cast<uint8_t>(exprs[a].flags & EF_Signed);
          return addExpr(e);
        case EOp::CaseEq:
        case EOp::CaseNe:
          if (real) return realOperand(opTok);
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
    case NodeKind::Ternary: {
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
    case NodeKind::Concat: {
      std::vector<uint32_t> parts, bound;
      uint64_t width = 0;
      for (uint32_t p : ast.list(NodeId(node))) {
        replicationInConcat = kind(p) == NodeKind::Replicate;
        bound.push_back(bindSelf(scope, p, constant));
      }
      if (std::ranges::any_of(bound, [&](uint32_t x) { return isString(x); })) {   // Table 3-3
        for (uint32_t& x : bound) x = toStringExpr(x);
        return stringCall(Sys::StrCat, bound, node);
      }
      size_t at = 0;
      for (uint32_t p : ast.list(NodeId(node))) {
        uint32_t x = bound[at++];
        if (exprs[x].isReal()) {
          err(DiagId::DigRealOperand, p).arg("{ }").label("a concatenation cannot have a real operand (IEEE 1364-2005 5.1.3)");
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
      if (width == 0 || width > (1u << 26)) {
        err(DiagId::DigBadConcat, node).arg(width == 0 ? "at least one operand needs a positive size (IEEE 1364-2005 5.1.14)" : "the result is too wide");
        return errorExpr(node);
      }
      Expr e;
      e.op = EOp::Concat;
      e.node = node;
      e.width = static_cast<uint32_t>(width);
      e.a = addExtra(parts);
      return addExpr(e);
    }
    case NodeKind::Replicate: {
      bool inConcat = replicationInConcat;
      replicationInConcat = false;
      Value count;
      bool countSigned = false;
      if (elabOptions.analogMath && !constant) {   // Verilog-AMS Table 3-3: a string repeated, or a literal a number of times that is no constant
        uint32_t one = bindSelf(scope, ast.rhs(NodeId(node)), false);
        Value ignored;
        if (isString(one) || (isStringLike(one) && !constValue(scope, ast.lhs(NodeId(node)), ignored, true))) {
          uint32_t times = bindExpr(scope, ast.lhs(NodeId(node)), 0, false);
          if (exprs[times].isReal()) {
            err(DiagId::DigBadConcat, ast.lhs(NodeId(node))).arg("a replication count is an integer (Verilog-AMS 3.3)");
            return errorExpr(node);
          }
          return stringCall(Sys::StrRep, {times, toStringExpr(one)}, node);
        }
      }
      if (!constValue(scope, ast.lhs(NodeId(node)), count, false, &countSigned)) return errorExpr(node);
      uint64_t n = 0;
      if (count.isReal || count.v.hasUnknown()) {
        err(DiagId::DigBadConcat, ast.lhs(NodeId(node))).arg("a replication count is a constant without x or z (IEEE 1364-2005 5.1.14)");
        return errorExpr(node);
      }
      if (countSigned && count.v.msb() == Bit::One) {
        err(DiagId::DigBadConcat, ast.lhs(NodeId(node))).arg("a replication count cannot be negative (IEEE 1364-2005 5.1.14)");
        return errorExpr(node);
      }
      if (!lv::toUint64(count.v, n) || n > (1u << 26)) {
        err(DiagId::DigBadConcat, ast.lhs(NodeId(node))).arg("the replication count is too large");
        return errorExpr(node);
      }
      if (n == 0 && !inConcat) {
        err(DiagId::DigBadConcat, node).arg("a zero replication belongs in a concatenation with an operand of positive size (IEEE 1364-2005 5.1.14)");
        return errorExpr(node);
      }
      uint32_t inner = bindSelf(scope, ast.rhs(NodeId(node)), constant);
      if (exprs[inner].op != EOp::Concat) return inner;   // already an error
      uint64_t width = n * exprs[inner].width;
      if (width > (1u << 26)) {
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
    case NodeKind::Error:
      return errorExpr(node);
    default:
      err(DiagId::DigUnsupported, node).arg("this expression (`" + std::string(info(kind(node)).dumpName) + "`)");
      return errorExpr(node);
  }
}

std::string Elaborator::unescape(std::string_view literal) const { return unescapeString(literal); }

// ---- constant expressions ----------------------------------------------------------------------------------
bool Elaborator::constValue(uint32_t scope, uint32_t node, Value& out, bool quietly, bool* isSigned, bool* isString, uint32_t ctxWidth) {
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
    err(DiagId::DigBadRange, node).arg(std::string(what) + (v.v.hasUnknown() ? " contains x or z" : " does not fit in 64 bits"));
    return false;
  }
  return true;
}

bool Elaborator::isConstExpr(uint32_t expr, bool (*pure)(uint32_t function)) const {
  const Expr& e = exprs[expr];
  auto is = [&](uint32_t operand) { return isConstExpr(operand, pure); };
  auto all = [&](uint32_t list) { return std::ranges::all_of(std::span(extra).subspan(list + 1, extra[list]), is); };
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
void Elaborator::collectReads(uint32_t expr, std::vector<uint32_t>& objs) const { design.collectReads(expr, objs); }

}  // namespace vams::elab
