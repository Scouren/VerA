// Binding names and their selects (elab/elaborator.h; IEEE 1364-2005 5.2, 12.5): a declared object, an array element,
// a parameter, a genvar, a scope where a system task takes one.
#include <algorithm>

#include "vams/elab/elaborator.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

bool Elaborator::integralIndex(uint32_t index, std::string_view name) {
  if (exprs[index].isReal()) err(DiagId::DigBadSelect, exprs[index].node).arg(name).arg("an index cannot be a real");
  return !exprs[index].isReal();
}

// Applies the selects comps[from..] and `rangeNode` to `base`, a vector with `range`.
uint32_t Elaborator::selectOf(uint32_t scope, uint32_t base, Dim range, bool hasRange,
                              const std::vector<PathComp>& comps, size_t from, uint32_t rangeNode, uint32_t node,
                              std::string_view name, bool constant) {
  size_t n = comps.size() - from;
  if (n == 0 && rangeNode == 0) return base;
  if (exprs[base].isReal()) {
    err(DiagId::DigBadSelect, node).arg(name).arg("a real has no bits to select (IEEE 1364-2005 4.8.1)");
    return errorExpr(node);
  }
  if (!hasRange) {
    err(DiagId::DigBadSelect, node)
        .arg(name)
        .arg("it is a scalar, which has no bit-select or part-select (IEEE 1364-2005 5.2.1)");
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
  Expr e;
  e.a = base;
  e.node = node;
  if (tokKind(ast.mainToken(NodeId(rangeNode))) == TK::Colon) {
    e.op = EOp::PartSel;
    int32_t low = 0;
    if (!partSelect(scope, rangeNode, range, name, low, e.width)) return errorExpr(node);
    e.b = static_cast<uint32_t>(low);
    return addExpr(e);
  }
  e.op = EOp::IdxPartSel;
  bool down = false;
  if (!indexedSelect(scope, rangeNode, name, constant, e.b, e.width, down)) return errorExpr(node);
  e.c = static_cast<uint32_t>(extra.size());
  pushDim(extra, range);
  extra.push_back(down);
  return addExpr(e);
}

// `[msb:lsb]` of a vector with `range` (5.2.1): the offset of its lowest bit and its width. False: reported.
bool Elaborator::partSelect(uint32_t scope, uint32_t rangeNode, Dim range, std::string_view name, int32_t& low,
                            uint32_t& width) {
  constexpr int32_t kOutside = INT32_MIN / 2;
  constexpr int64_t kMaxWidth = int64_t(1) << 26;
  const uint32_t pair = ast.rhs(NodeId(rangeNode)), left = ast.extra[pair], right = ast.extra[pair + 1];
  const bool descending = range.left >= range.right;
  Value a, b;
  bool sa = false, sb = false;
  ++quiet;
  const bool known = constValue(scope, left, a, false, &sa) && constValue(scope, right, b, false, &sb) && !a.isReal &&
                     !b.isReal && !a.v.hasUnknown() && !b.v.hasUnknown();
  --quiet;
  int64_t msb = 0, lsb = 0;
  const bool fit = known && lv::toInt64(a.v, sa, msb) && lv::toInt64(b.v, sb, lsb);
  if (known && !fit) {
    // Bounds beyond 64 bits are outside every declared range.
    const uint32_t wide = std::max(a.v.width(), b.v.width()) + 1;
    const LogicVec wa = lv::resize(a.v, wide, sa), wb = lv::resize(b.v, wide, sb);
    const bool aGreater = lv::compare(wa, wb, true) > 0;
    int64_t span = 0;
    if (lv::toInt64(aGreater ? lv::sub(wa, wb) : lv::sub(wb, wa), true, span) && span >= 0 && span < kMaxWidth &&
        (span == 0 || aGreater == descending)) {
      low = kOutside;
      width = static_cast<uint32_t>(span) + 1;
      return true;
    }
  }
  if (!fit &&
      (!constInt(scope, left, msb, "a part-select bound") || !constInt(scope, right, lsb, "a part-select bound")))
    return false;
  auto refuse = [&](const std::string& why) {
    err(DiagId::DigBadSelect, rangeNode).arg(name).arg(why);
    return false;
  };
  if (msb != lsb && (msb > lsb) != descending)
    return refuse("the part-select [" + std::to_string(msb) + ":" + std::to_string(lsb) +
                  "] runs against the declared range [" + std::to_string(range.left) + ":" +
                  std::to_string(range.right) + "] (IEEE 1364-2005 5.2.1)");
  const I128 size = (msb > lsb ? static_cast<I128>(msb) - lsb : static_cast<I128>(lsb) - msb) + 1;
  if (size > kMaxWidth) return refuse("the part-select is too wide");
  low = static_cast<int32_t>(std::clamp<int64_t>(range.partLow(lsb), kOutside, INT32_MAX / 2));
  width = static_cast<uint32_t>(size);
  return true;
}

// `[index +: width]` or `[index -: width]` (`down`). False: reported.
bool Elaborator::indexedSelect(uint32_t scope, uint32_t rangeNode, std::string_view name, bool constant,
                               uint32_t& index, uint32_t& width, bool& down) {
  const uint32_t pair = ast.rhs(NodeId(rangeNode));
  int64_t w = 0;
  if (!constInt(scope, ast.extra[pair + 1], w, "the width of an indexed part-select")) return false;
  if (w <= 0 || w > (1 << 26)) {
    err(DiagId::DigBadSelect, rangeNode)
        .arg(name)
        .arg("the width of an indexed part-select is a positive constant (IEEE 1364-2005 5.2.1)");
    return false;
  }
  width = static_cast<uint32_t>(w);
  index = bindExpr(scope, ast.extra[pair], 0, constant);
  down = tokKind(ast.mainToken(NodeId(rangeNode))) == TK::MinusColon;
  return integralIndex(index, name);
}

// A name that is declared nowhere: a net of its own where one is implied (4.5), else reported and Entity::None.
Entity Elaborator::undeclaredName(uint32_t scope, NameUse& u) {
  const std::vector<PathComp>& comps = u.comps;
  bool simple = std::all_of(comps.begin() + 1, comps.end(), [](const PathComp& c) { return c.isIndex; });
  if (!simple || u.used > 1) {
    size_t at = std::min(u.used, comps.size() - 1);
    while (at > 0 && comps[at].isIndex) --at;
    err(DiagId::DigHierName, u.node)
        .arg(pathText(scope, u.path))
        .arg("`" + std::string(identName(tokText(comps[at].tok))) + "` is not declared there (IEEE 1364-2005 12.5)");
    return {};
  }
  if (!u.impliesNet) {
    errTok(DiagId::SemaUnknownName, comps[0].tok)
        .arg("name")
        .arg(identName(tokText(comps[0].tok)))
        .label("not declared");
    return {};
  }
  uint32_t id = implicitNet(scope, comps[0].tok);
  u.used = 1;
  return id == kNone32 ? Entity{} : Entity{Entity::Object, id};
}

// "An event name shall be declared explicitly before it is used" (9.7.3): one of the module's own, by its simple name.
void Elaborator::eventDeclared(uint32_t scope, uint32_t node, const Decl& event) {
  std::vector<PathComp> comps;
  flattenPath(node, comps);
  if (event.declTok <= ast.firstToken(NodeId(node)) || scopes[event.scope].module != scopes[scope].module ||
      std::ranges::count(comps, false, &PathComp::isIndex) != 1)
    return;
  err(DiagId::DigDeclRule, node)
      .arg(symText(event.name))
      .arg("a named event is declared before it is used (IEEE 1364-2005 9.7.3)");
}

// A named event where a value is expected (9.7.3): only an event control and a system task take one.
bool Elaborator::eventUsable(uint32_t scope, const NameUse& u, const Decl& o) {
  if (!eventContext && !sysTaskArgs) {
    err(DiagId::DigNotAllowed, u.node)
        .arg("the named event `" + u.name + "` as a value")
        .arg("(IEEE 1364-2005 9.7.3: a named event holds no data; it can only be triggered and waited on)");
    return false;
  }
  eventDeclared(scope, u.node, o);
  for (size_t i = u.used; i < u.comps.size() && i < u.used + o.dims.size(); ++i)
    if (exprs[bindSelf(scope, u.comps[i].node, false)].isReal()) {
      err(DiagId::DigBadSelect, u.comps[i].node)
          .arg(u.name)
          .arg("an event array index is integral, not a real (IEEE 1364-2005 9.7.3)");
      return false;
    }
  return true;
}

// A net, a variable or a named event, with the indices of its array and the selects of its bits.
uint32_t Elaborator::bindObject(uint32_t scope, const NameUse& u, uint32_t id) {
  const Decl o = objects[id];
  const uint32_t node = u.node;
  if (u.constant) {
    err(DiagId::ConstNotConstant, node)
        .arg("`" + u.name + "`")
        .label("a net or a variable has no value at compile time");
    return errorExpr(node);
  }
  if (o.kind == ObjKind::Event && !eventUsable(scope, u, o)) return errorExpr(node);
  size_t nIdx = u.comps.size() - u.used;
  Expr e;
  e.node = node;
  e.width = o.kind == ObjKind::Event ? 32 : o.width;
  e.flags = static_cast<uint8_t>((o.isSigned ? EF_Signed : 0) | (o.kind == ObjKind::Real ? (EF_Real | EF_Signed) : 0) |
                                 EF_Lvalue | (o.kind == ObjKind::Var && o.var == VarType::String ? EF_StrId : 0));
  size_t dims = o.dims.size();
  if (dims == 0) {
    e.op = EOp::Read;
    e.a = id;
  } else if (nIdx == 0 && u.rangeNode == 0) {
    if (!sysTaskArgs) {
      err(DiagId::DigBadSelect, node)
          .arg(u.name)
          .arg("an array can only be used element by element (IEEE 1364-2005 4.9.3)");
      return errorExpr(node);
    }
    e.op = EOp::Read;  // the whole array: $readmemh("file", mem)
    e.a = id;
    return addExpr(e);
  } else if (nIdx < dims) {
    err(DiagId::DigBadSelect, node)
        .arg(u.name)
        .arg("the array has " + std::to_string(dims) +
             " dimension(s); every one needs an index (IEEE 1364-2005 4.9.3)");
    return errorExpr(node);
  } else {
    std::vector<uint32_t> idx;
    for (size_t i = 0; i < dims; ++i) {
      uint32_t ix = bindExpr(scope, u.comps[u.used + i].node, 0, false);
      if (exprs[ix].isReal()) ix = toVecExpr(ix, 32, true);
      idx.push_back(ix);
    }
    e.op = EOp::ReadElem;
    e.a = id;
    e.b = addExtra(idx);
  }
  uint32_t baseExpr = addExpr(e);
  if ((e.flags & EF_StrId) && (nIdx > dims || u.rangeNode)) {
    err(DiagId::DigBadSelect, node).arg(u.name).arg("a string has no bits to select (Verilog-AMS 3.3)");
    return errorExpr(node);
  }
  bool hasRange = o.hasRange || (o.kind == ObjKind::Var && o.var != VarType::Reg);
  return selectOf(scope, baseExpr, o.range, hasRange, u.comps, u.used + dims, u.rangeNode, node, u.name, false);
}

// A parameter, a local or a specify parameter (4.10): its value, folded.
uint32_t Elaborator::bindParam(uint32_t scope, const NameUse& u, uint32_t id) {
  const uint32_t node = u.node;
  const Param p = params[id];
  if (p.specparam && rangeContext) {
    err(DiagId::DigParamRule, node)
        .arg(u.name)
        .arg("a specify parameter is not used in the range of a declaration (IEEE 1364-2005 4.10.3)");
    return errorExpr(node);
  }
  if (p.specparam && paramContext) {
    err(DiagId::DigParamRule, node)
        .arg(u.name)
        .arg("a parameter's value cannot use a specify parameter (IEEE 1364-2005 4.10.3)");
    return errorExpr(node);
  }
  if (p.specparam && ast.mainToken(NodeId(p.node)) > ast.firstToken(NodeId(node)) &&
      scopes[u.found].kind == ScopeKind::Module && !p.inSpecify)
    err(DiagId::DigParamRule, node)
        .arg(u.name)
        .arg("a specify parameter is declared before it is referenced (IEEE 1364-2005 4.10.3)");
  if (p.fromSimulator) {
    err(DiagId::ConstNotConstant, node).arg("the parameter `" + u.name + "`, whose value comes from `$simparam`,");
    return errorExpr(node);
  }
  if (u.comps.size() > u.used && !paramDimensions(id).empty())
    return bindParamElement(scope, id, std::span(u.comps).subspan(u.used), node);
  uint32_t c;
  if (p.isReal)
    c = addRealConst(p.real, node);
  else
    c = addConst(p.value, p.isSigned, node, static_cast<uint8_t>(p.isString ? EF_String : 0));
  if (paramConstsOut) paramConstsOut->emplace_back(c, id);
  if (p.stringType && !u.constant && u.comps.size() == u.used && !u.rangeNode) return toStringExpr(c);
  Dim range = p.hasRange ? p.range : Dim{static_cast<int64_t>(p.value.width()) - 1, 0};
  return selectOf(scope, c, range, true, u.comps, u.used, u.rangeNode, node, u.name, u.constant);
}

// The path of a name and its part-select; false: `node` is no name.
bool Elaborator::readUse(uint32_t node, NameUse& u) const {
  u.node = u.path = node;
  if (kind(node) == NodeKind::RangeSelect) {
    u.rangeNode = node;
    u.path = unwrap(ast.lhs(NodeId(node)));
  }
  flattenPath(u.path, u.comps);
  return !u.comps.empty() && !u.comps[0].isIndex;
}

// What a name stands for; the components after it are indices. Entity::None: reported.
Entity Elaborator::resolveUse(uint32_t scope, NameUse& u) {
  const std::vector<PathComp>& comps = u.comps;
  Entity ent = resolvePath(scope, comps, u.used, &u.found);
  if (ent.kind == Entity::Primitive && u.used == 1 && ast.mainToken(NodeId(ent.id)) > comps[0].tok)
    ent = design.lookupLexical(scopes[u.found].parent, tokSym(comps[0].tok),
                               &u.found);  // it stands further down: not yet its name
  if (ent.kind == Entity::None) ent = undeclaredName(scope, u);
  if (ent.kind == Entity::None) return ent;
  for (size_t i = u.used; i < comps.size(); ++i)
    if (!comps[i].isIndex) {
      errTok(DiagId::DigHierName, comps[i].tok)
          .arg(pathText(scope, u.path))
          .arg("`" + std::string(identName(tokText(comps[i - 1].isIndex ? comps[0].tok : comps[i - 1].tok))) +
               "` is not a scope: it has no members");
      return {};
    }
  size_t last = comps[u.used - 1].isIndex && u.used >= 2 ? u.used - 2 : u.used - 1;
  u.name = identName(tokText(comps[last].tok));
  return ent;
}

uint32_t Elaborator::bindName(uint32_t scope, uint32_t node, bool constant) {
  NameUse u;
  u.constant = constant;
  u.impliesNet = implicitNetsAllowed && !constant;
  if (!readUse(node, u)) {
    err(DiagId::DigBadSelect, node)
        .arg("this expression")
        .arg("only a name can be followed by a select (IEEE 1364-2005 5.2.1)");
    return errorExpr(node);
  }
  const Entity ent = resolveUse(scope, u);
  if (ent.kind == Entity::None) return errorExpr(node);
  const std::vector<PathComp>& comps = u.comps;
  auto genvar = [&](int64_t value) {
    return selectOf(scope, addConst(LogicVec::fromInt(32, value), true, node), Dim{31, 0}, true, comps, u.used,
                    u.rangeNode, node, u.name, constant);
  };
  auto scopeExpr = [&](uint32_t id) {
    Expr e;
    e.op = EOp::Scope;
    e.a = id;
    e.width = 1;
    e.node = node;
    return addExpr(e);
  };
  bool selected = comps.size() != u.used || u.rangeNode;
  switch (ent.kind) {
    case Entity::Object: return bindObject(scope, u, ent.id);
    case Entity::Param: return bindParam(scope, u, ent.id);
    case Entity::GenvarValue: return genvar(scopes[ent.id].genvarValue);
    case Entity::Genvar:
      if (genvarLive[ent.id]) return genvar(genvarVals[ent.id]);
      err(DiagId::DigGenerateRule, node)
          .arg("the genvar `" + u.name + "` has a value only inside its generate loop (IEEE 1364-2005 12.4.1)");
      return errorExpr(node);
    case Entity::Scope:
      if (sysTaskArgs && !selected) return scopeExpr(ent.id);
      err(DiagId::SemaNotAValue, node).arg("scope").arg(u.name).label("a module instance or block has no value");
      return errorExpr(node);
    case Entity::Primitive:
      err(DiagId::SemaNotAValue, node).arg("instance").arg(u.name).label("an instance of a primitive has no value");
      return errorExpr(node);
    case Entity::Function:
    case Entity::Task:
      if (routineArgs && !selected) return scopeExpr(routines[ent.id].scope);  // $list, $scope
      err(DiagId::DigBadCall, node)
          .arg(u.name)
          .arg(ent.kind == Entity::Task ? "a task is enabled by a statement; it has no value (IEEE 1364-2005 10.2.2)"
                                        : "a function call needs its argument list (IEEE 1364-2005 10.4.3)");
      return errorExpr(node);
    default: return errorExpr(node);
  }
}

}  // namespace vams::elab
