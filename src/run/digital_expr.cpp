// Digital elaboration, part 2: expressions. Names are resolved, and every node gets its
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

#include "digital_sim.h"

namespace vams::dig {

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
uint32_t Sim::literal(uint32_t node) {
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
uint32_t Sim::toRealExpr(uint32_t expr) {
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

uint32_t Sim::toVecExpr(uint32_t expr, uint32_t width, bool isSigned) {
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
uint32_t Sim::fixWidth(uint32_t id, uint32_t width, bool isSigned) {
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
      LogicVec r = lv::resize(v, width, unknownTop || (isSigned && e.isSigned()));
      return addConst(std::move(r), isSigned, e.node, static_cast<uint8_t>(e.flags & (EF_Unsized | EF_String)));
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

uint32_t Sim::bindExpr(uint32_t scope, uint32_t node, uint32_t ctxWidth, bool constant) {
  uint32_t e = bindSelf(scope, node, constant);
  if (exprs[e].isReal()) return e;
  return fixWidth(e, std::max(ctxWidth, exprs[e].width), exprs[e].isSigned());
}

// The right-hand side of an assignment: its context is the wider of the two sides (5.4.1),
// its sign comes from the right-hand side alone (5.5.1).
uint32_t Sim::bindAssignRhs(uint32_t scope, uint32_t node, uint32_t lhsWidth, bool lhsReal) {
  uint32_t e = bindSelf(scope, node, constantContext);
  if (lhsReal) return toRealExpr(e);
  if (exprs[e].isReal()) return toVecExpr(e, lhsWidth, true);
  return fixWidth(e, std::max(lhsWidth, exprs[e].width), exprs[e].isSigned());
}

uint32_t Sim::bindCondition(uint32_t scope, uint32_t node) {
  uint32_t e = bindSelf(scope, node, constantContext);
  return exprs[e].isReal() ? e : finish(e);
}

// ---- names, selects (5.2) ------------------------------------------------------------------------------
// Applies the selects comps[from..] and `rangeNode` to `base`, a vector with `range`.
uint32_t Sim::selectOf(uint32_t scope, uint32_t base, Dim range, bool hasRange, const std::vector<PathComp>& comps, size_t from, uint32_t rangeNode,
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
    if (exprs[e.b].isReal()) {
      err(DiagId::DigBadSelect, comps[from].node).arg(name).arg("an index cannot be a real");
      return errorExpr(node);
    }
    e.c = static_cast<uint32_t>(extra.size());
    extra.push_back(static_cast<uint32_t>(range.left));
    extra.push_back(static_cast<uint32_t>(range.right));
    e.node = node;
    return addExpr(e);
  }
  TK op = tokKind(ast.mainToken(NodeId(rangeNode)));
  uint32_t pair = ast.rhs(NodeId(rangeNode));
  uint32_t first = ast.extra[pair], second = ast.extra[pair + 1];
  bool descending = range.left >= range.right;
  if (op == TK::Colon) {
    int64_t msb = 0, lsb = 0;
    if (!constInt(scope, first, msb, "a part-select bound") || !constInt(scope, second, lsb, "a part-select bound")) return errorExpr(node);
    if (msb != lsb && (msb > lsb) != descending) {
      err(DiagId::DigBadSelect, rangeNode).arg(name).arg("the part-select [" + std::to_string(msb) + ":" + std::to_string(lsb) + "] runs against the declared range [" +
                                                        std::to_string(range.left) + ":" + std::to_string(range.right) + "] (IEEE 1364-2005 5.2.1)");
      return errorExpr(node);
    }
    int64_t lo = descending ? lsb - range.right : int64_t(range.right) - lsb;
    uint64_t w = static_cast<uint64_t>(msb > lsb ? msb - lsb : lsb - msb) + 1;
    if (w > (1u << 26)) {
      err(DiagId::DigBadSelect, rangeNode).arg(name).arg("the part-select is too wide");
      return errorExpr(node);
    }
    Expr e;
    e.op = EOp::PartSel;
    e.width = static_cast<uint32_t>(w);
    e.a = base;
    e.b = static_cast<uint32_t>(static_cast<int32_t>(lo));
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
  e.c = static_cast<uint32_t>(extra.size());
  extra.push_back(static_cast<uint32_t>(range.left));
  extra.push_back(static_cast<uint32_t>(range.right));
  extra.push_back(op == TK::MinusColon ? 1 : 0);
  e.node = node;
  return addExpr(e);
}

uint32_t Sim::bindName(uint32_t scope, uint32_t node, bool constant) {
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
        ent = Entity{Entity::Object, implicitNet(scope, comps[0].tok)};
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
      const Object o = objects[ent.id];
      if (constant) {
        err(DiagId::ConstNotConstant, node).arg("`" + nameText + "`").label("a net or a variable has no value at compile time");
        return errorExpr(node);
      }
      size_t nIdx = comps.size() - used;
      Expr e;
      e.node = node;
      e.width = o.kind == ObjKind::Event ? 32 : o.width;
      e.flags = static_cast<uint8_t>((o.isSigned ? EF_Signed : 0) | (o.kind == ObjKind::Real ? (EF_Real | EF_Signed) : 0) | EF_Lvalue);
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
      bool hasRange = o.hasRange || (o.kind == ObjKind::Var && o.var != VarType::Reg);
      return selectOf(scope, baseExpr, o.range, hasRange, comps, used + dims, rangeNode, node, nameText, false);
    }
    case Entity::Param: {
      ensureParam(ent.id);
      const Param p = params[ent.id];
      uint32_t c;
      if (p.isReal) c = addRealConst(p.real, node);
      else c = addConst(p.value, p.isSigned, node, static_cast<uint8_t>(p.isString ? EF_String : 0));
      Dim range = p.hasRange ? p.range : Dim{static_cast<int32_t>(p.value.width()) - 1, 0};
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
      err(DiagId::DigBadCall, node).arg(nameText).arg("a function call needs its argument list (IEEE 1364-2005 10.4.3)");
      return errorExpr(node);
    case Entity::Task:
      err(DiagId::DigBadCall, node).arg(nameText).arg("a task is enabled by a statement; it has no value (IEEE 1364-2005 10.2.2)");
      return errorExpr(node);
    default:
      return errorExpr(node);
  }
}

void Sim::ensureParam(uint32_t) {}
void Sim::resolveParam(uint32_t) {}

// ---- calls ------------------------------------------------------------------------------------------------
uint32_t Sim::bindCall(uint32_t scope, uint32_t node, bool constant) {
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
    const Object& port = objects[r.ports[i]];
    bound.push_back(bindAssignRhs(scope, args[i], port.width, port.kind == ObjKind::Real));
  }
  constantContext = saved;
  Expr e;
  e.op = EOp::Call;
  e.a = ent.id;
  e.b = addExtra(bound);
  e.node = node;
  if (r.result != kNone32) {
    const Object& res = objects[r.result];
    e.width = res.width;
    e.flags = static_cast<uint8_t>((res.isSigned ? EF_Signed : 0) | (res.kind == ObjKind::Real ? (EF_Real | EF_Signed) : 0));
  }
  return addExpr(e);
}

uint32_t Sim::bindSysCall(uint32_t scope, uint32_t node, bool constant) {
  uint32_t nameTok = ast.mainToken(NodeId(node));
  std::string_view name = tokText(nameTok);
  uint32_t id = sysFuncId(name);
  if (id == kNone32) {
    if (sysTaskId(name) != kNone32) err(DiagId::DigBadCall, node).arg(name).arg("a system task has no value; it cannot be used in an expression");
    else errTok(DiagId::SemaUnknownFunction, nameTok).arg(name).label("not a system function this simulator knows");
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
uint32_t Sim::bindSelf(uint32_t scope, uint32_t node, bool constant) {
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
      uint32_t a = bindSelf(scope, ast.lhs(NodeId(node)), constant);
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
      bool ra = exprs[a].isReal(), rb = exprs[b].isReal(), real = ra || rb;
      Expr e;
      e.op = op;
      e.node = node;
      switch (op) {
        case EOp::Add:
        case EOp::Sub:
        case EOp::Mul:
        case EOp::Div:
        case EOp::Pow:
          if (real) {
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
        case EOp::Mod:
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
      uint32_t c = bindSelf(scope, ast.lhs(NodeId(node)), constant);
      uint32_t pair = ast.rhs(NodeId(node));
      uint32_t t = bindSelf(scope, ast.extra[pair], constant), f = bindSelf(scope, ast.extra[pair + 1], constant);
      Expr e;
      e.op = EOp::Cond;
      e.node = node;
      e.a = exprs[c].isReal() ? c : finish(c);
      if (exprs[t].isReal() || exprs[f].isReal()) {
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
      std::vector<uint32_t> parts;
      uint64_t width = 0;
      for (uint32_t p : ast.list(NodeId(node))) {
        uint32_t x = bindSelf(scope, p, constant);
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
      Value count;
      bool countSigned = false;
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

// ---- constant expressions ----------------------------------------------------------------------------------
bool Sim::constValue(uint32_t scope, uint32_t node, Value& out, bool quietly, bool* isSigned, bool* isString) {
  if (quietly && quiet++ == 0) quietSink = DiagSink();
  uint32_t errorsBefore = sink().errorCount();
  bool saved = constantContext;
  constantContext = true;
  uint32_t e = bindExpr(scope, node, 0, true);
  constantContext = saved;
  bool ok = sink().errorCount() == errorsBefore;
  if (quietly) --quiet;
  if (!ok) return false;
  if (isSigned) *isSigned = exprs[e].isSigned();
  if (isString) *isString = (exprs[e].flags & EF_String) != 0;
  out = eval(e);
  return true;
}

bool Sim::constInt(uint32_t scope, uint32_t node, int64_t& out, const char* what) {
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

bool Sim::isConstExpr(uint32_t expr) const {
  const Expr& e = exprs[expr];
  switch (e.op) {
    case EOp::Const:
    case EOp::RealConst: return true;
    case EOp::Read:
    case EOp::ReadElem:
    case EOp::Scope:
    case EOp::Empty:
    case EOp::SysCall:
    case EOp::Call: return false;
    case EOp::Concat: {
      for (uint32_t i = 0; i < extra[e.a]; ++i)
        if (!isConstExpr(extra[e.a + 1 + i])) return false;
      return true;
    }
    case EOp::Repl: return isConstExpr(e.b);
    case EOp::BitSel:
    case EOp::IdxPartSel: return isConstExpr(e.a) && isConstExpr(e.b);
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
    case EOp::ToVec: return isConstExpr(e.a);
    case EOp::Cond: return isConstExpr(e.a) && isConstExpr(e.b) && isConstExpr(e.c);
    default: return isConstExpr(e.a) && isConstExpr(e.b);
  }
}

// ---- what an expression reads (for @* and for continuous assignments) ---------------------------------------
void Sim::collectReads(uint32_t expr, std::vector<uint32_t>& objs) const {
  const Expr& e = exprs[expr];
  auto list = [&](uint32_t at) {
    for (uint32_t i = 0; i < extra[at]; ++i) collectReads(extra[at + 1 + i], objs);
  };
  switch (e.op) {
    case EOp::Const:
    case EOp::RealConst:
    case EOp::Scope:
    case EOp::Empty: return;
    case EOp::Read:
      objs.push_back(e.a);
      return;
    case EOp::ReadElem:
      objs.push_back(e.a);
      list(e.b);
      return;
    case EOp::Concat:
      list(e.a);
      return;
    case EOp::Repl:
      collectReads(e.b, objs);
      return;
    case EOp::Call:
    case EOp::SysCall:
      list(e.b);
      return;
    case EOp::BitSel:
    case EOp::IdxPartSel:
      collectReads(e.a, objs);
      collectReads(e.b, objs);
      return;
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
    case EOp::ToVec:
      collectReads(e.a, objs);
      return;
    case EOp::Cond:
      collectReads(e.a, objs);
      collectReads(e.b, objs);
      collectReads(e.c, objs);
      return;
    default:
      collectReads(e.a, objs);
      collectReads(e.b, objs);
      return;
  }
}

void Sim::collectLvalReads(uint32_t lval, std::vector<uint32_t>& objs) const {
  const LVal& l = lvals[lval];
  if (l.op == LOp::Concat) {
    for (uint32_t i = 0; i < extra[l.a]; ++i) collectLvalReads(extra[l.a + 1 + i], objs);
    return;
  }
  if (l.index != kNone32)
    for (uint32_t i = 0; i < extra[l.index]; ++i) collectReads(extra[l.index + 1 + i], objs);
  if (l.op == LOp::Bit || l.op == LOp::IdxPart) collectReads(l.a, objs);
}

// ---- lvalues (6.1, 9.2) ---------------------------------------------------------------------------------------
uint32_t Sim::bindLval(uint32_t scope, uint32_t node, bool net, bool procedural) {
  node = unwrap(node);
  LVal l;
  l.node = node;
  auto bad = [&]() {
    l.op = LOp::Whole;
    l.obj = kNone32;
    l.width = 1;
    lvals.push_back(l);
    return static_cast<uint32_t>(lvals.size() - 1);
  };
  if (kind(node) == NodeKind::Concat) {
    std::vector<uint32_t> parts;
    uint64_t width = 0;
    for (uint32_t p : ast.list(NodeId(node))) {
      uint32_t x = bindLval(scope, p, net, procedural);
      if (lvals[x].isReal) err(DiagId::DigRealOperand, p).arg("{ }").label("a real cannot be part of a concatenated target");
      width += lvals[x].width;
      parts.push_back(x);
    }
    l.op = LOp::Concat;
    l.width = static_cast<uint32_t>(std::min<uint64_t>(width, 1u << 26));
    l.a = addExtra(parts);
    lvals.push_back(l);
    return static_cast<uint32_t>(lvals.size() - 1);
  }
  uint32_t rangeNode = 0, base = node;
  if (kind(base) == NodeKind::RangeSelect) {
    rangeNode = base;
    base = unwrap(ast.lhs(NodeId(base)));
  }
  std::vector<PathComp> comps;
  flattenPath(base, comps);
  if (comps.empty() || comps[0].isIndex) {
    if (kind(node) != NodeKind::Error) err(DiagId::DigAssignTarget, node).arg("assignment").arg("this expression").arg("not a variable, a net, or a select or concatenation of them (IEEE 1364-2005 6.1, 9.2)");
    return bad();
  }
  size_t used = 0;
  Entity ent = resolvePath(scope, comps, used, nullptr);
  std::string nameText(identName(tokText(comps[0].tok)));
  if (ent.kind == Entity::None) {
    bool simple = true;
    for (size_t i = 1; i < comps.size(); ++i) simple = simple && comps[i].isIndex;
    if (simple && used <= 1 && net && implicitNetsAllowed) {
      ent = Entity{Entity::Object, implicitNet(scope, comps[0].tok)};
      used = 1;
    } else if (simple && used <= 1) {
      errTok(DiagId::SemaUnknownName, comps[0].tok).arg("name").arg(nameText).label("not declared");
      return bad();
    } else {
      size_t at = std::min(used, comps.size() - 1);
      while (at > 0 && comps[at].isIndex) --at;
      err(DiagId::DigHierName, node).arg(pathText(scope, base)).arg("`" + std::string(identName(tokText(comps[at].tok))) + "` is not declared there (IEEE 1364-2005 12.5)");
      return bad();
    }
  }
  nameText = std::string(identName(tokText(comps[used - 1].isIndex && used >= 2 ? comps[used - 2].tok : comps[used - 1].tok)));
  for (size_t i = used; i < comps.size(); ++i)
    if (!comps[i].isIndex) {
      errTok(DiagId::DigHierName, comps[i].tok).arg(pathText(scope, base)).arg("`" + nameText + "` is not a scope: it has no members");
      return bad();
    }
  if (ent.kind != Entity::Object) {
    const char* what = ent.kind == Entity::Param ? "a parameter" : ent.kind == Entity::Genvar || ent.kind == Entity::GenvarValue ? "a genvar" : ent.kind == Entity::Scope ? "a scope" : "a task or function";
    err(DiagId::DigAssignTarget, node).arg(net ? "continuous assignment" : "assignment").arg(nameText).arg(what);
    return bad();
  }
  const Object o = objects[ent.id];
  if (procedural && o.kind == ObjKind::Net) {
    err(DiagId::DigAssignTarget, node).arg("procedural assignment").arg(nameText).arg("a net: only a variable (reg, integer, time, real) can be assigned in a process (IEEE 1364-2005 9.2)");
    return bad();
  }
  if (net && o.kind != ObjKind::Net) {
    err(DiagId::DigAssignTarget, node).arg("continuous assignment").arg(nameText).arg("a variable: a continuous assignment, a port or a primitive output drives nets only (IEEE 1364-2005 6.1)");
    return bad();
  }
  l.obj = ent.id;
  l.isReal = o.kind == ObjKind::Real;
  l.width = o.kind == ObjKind::Event ? 32 : o.width;
  size_t dims = o.dims.size(), nIdx = comps.size() - used;
  if (dims != 0) {
    if (nIdx < dims) {
      err(DiagId::DigBadSelect, node).arg(nameText).arg("an array is assigned element by element: every dimension needs an index (IEEE 1364-2005 4.9.3)");
      return bad();
    }
    std::vector<uint32_t> idx;
    for (size_t i = 0; i < dims; ++i) {
      uint32_t ix = bindExpr(scope, comps[used + i].node, 0, net);
      if (exprs[ix].isReal()) ix = toVecExpr(ix, 32, true);
      idx.push_back(ix);
    }
    l.index = addExtra(idx);
    l.op = LOp::Elem;
  }
  size_t rest = nIdx - std::min(nIdx, dims);
  bool hasRange = o.hasRange || (o.kind == ObjKind::Var && o.var != VarType::Reg);
  if (rest == 0 && rangeNode == 0) {
    lvals.push_back(l);
    return static_cast<uint32_t>(lvals.size() - 1);
  }
  if (l.isReal || !hasRange || rest > 1 || (rest == 1 && rangeNode)) {
    err(DiagId::DigBadSelect, node).arg(nameText).arg(l.isReal ? "a real has no bits to select (IEEE 1364-2005 4.8.1)" : !hasRange ? "it is a scalar, which has no bit-select or part-select (IEEE 1364-2005 5.2.1)" : "too many indices");
    return bad();
  }
  if (rest == 1) {
    l.op = LOp::Bit;
    l.width = 1;
    l.a = bindExpr(scope, comps[used + dims].node, 0, net);
    lvals.push_back(l);
    return static_cast<uint32_t>(lvals.size() - 1);
  }
  TK op = tokKind(ast.mainToken(NodeId(rangeNode)));
  uint32_t pair = ast.rhs(NodeId(rangeNode));
  uint32_t first = ast.extra[pair], second = ast.extra[pair + 1];
  bool descending = o.range.left >= o.range.right;
  if (op == TK::Colon) {
    int64_t msb = 0, lsb = 0;
    if (!constInt(scope, first, msb, "a part-select bound") || !constInt(scope, second, lsb, "a part-select bound")) return bad();
    if (msb != lsb && (msb > lsb) != descending) {
      err(DiagId::DigBadSelect, rangeNode).arg(nameText).arg("the part-select [" + std::to_string(msb) + ":" + std::to_string(lsb) + "] runs against the declared range [" +
                                                            std::to_string(o.range.left) + ":" + std::to_string(o.range.right) + "] (IEEE 1364-2005 5.2.1)");
      return bad();
    }
    l.op = LOp::Part;
    l.a = static_cast<uint32_t>(static_cast<int32_t>(descending ? lsb - o.range.right : int64_t(o.range.right) - lsb));
    l.width = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(msb > lsb ? msb - lsb : lsb - msb) + 1, 1u << 26));
    lvals.push_back(l);
    return static_cast<uint32_t>(lvals.size() - 1);
  }
  int64_t w = 0;
  if (!constInt(scope, second, w, "the width of an indexed part-select")) return bad();
  if (w <= 0 || w > (1 << 26)) {
    err(DiagId::DigBadSelect, rangeNode).arg(nameText).arg("the width of an indexed part-select is a positive constant (IEEE 1364-2005 5.2.1)");
    return bad();
  }
  l.op = LOp::IdxPart;
  l.width = static_cast<uint32_t>(w);
  l.a = bindExpr(scope, first, 0, net);
  l.b = op == TK::MinusColon ? 1 : 0;
  lvals.push_back(l);
  return static_cast<uint32_t>(lvals.size() - 1);
}

}  // namespace vams::dig
