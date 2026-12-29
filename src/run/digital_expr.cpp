// The digital simulator: binding lvalues (6.1, 9.2). Expressions are bound by the
// elaborator (src/elab/bind.cpp).
#include "digital_sim.h"

namespace vams::dig {

uint32_t Sim::wholeLval(uint32_t obj, uint32_t node) {
  const Object& o = objects[obj];
  LVal l;
  l.op = LOp::Whole;
  l.obj = obj;
  l.width = o.width;
  l.isReal = o.kind == ObjKind::Real;
  l.isString = o.kind == ObjKind::Var && o.var == VarType::String;
  l.node = node;
  lvals.push_back(l);
  return static_cast<uint32_t>(lvals.size() - 1);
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
      if (lvals[x].isReal)
        err(DiagId::DigRealOperand, p).arg("{ }").label("a real cannot be part of a concatenated target");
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
    if (kind(node) != NodeKind::Error)
      err(DiagId::DigAssignTarget, node)
          .arg("assignment")
          .arg("this expression")
          .arg("not a variable, a net, or a select or concatenation of them (IEEE 1364-2005 6.1, 9.2)");
    return bad();
  }
  size_t used = 0;
  Entity ent = resolvePath(scope, comps, used, nullptr);
  std::string nameText(identName(tokText(comps[0].tok)));
  if (ent.kind == Entity::None) {
    bool simple = true;
    for (size_t i = 1; i < comps.size(); ++i) simple = simple && comps[i].isIndex;
    if (simple && used <= 1 && net && implicitNetsAllowed) {
      uint32_t id = implicitNet(scope, comps[0].tok);
      if (id == kNone32) return bad();
      ent = Entity{Entity::Object, id};
      used = 1;
    } else if (simple && used <= 1) {
      errTok(DiagId::SemaUnknownName, comps[0].tok).arg("name").arg(nameText).label("not declared");
      return bad();
    } else {
      size_t at = std::min(used, comps.size() - 1);
      while (at > 0 && comps[at].isIndex) --at;
      err(DiagId::DigHierName, node)
          .arg(pathText(scope, base))
          .arg("`" + std::string(identName(tokText(comps[at].tok))) + "` is not declared there (IEEE 1364-2005 12.5)");
      return bad();
    }
  }
  nameText =
      std::string(identName(tokText(comps[used - 1].isIndex && used >= 2 ? comps[used - 2].tok : comps[used - 1].tok)));
  for (size_t i = used; i < comps.size(); ++i)
    if (!comps[i].isIndex) {
      errTok(DiagId::DigHierName, comps[i].tok)
          .arg(pathText(scope, base))
          .arg("`" + nameText + "` is not a scope: it has no members");
      return bad();
    }
  if (ent.kind != Entity::Object) {
    const char* what = ent.kind == Entity::Param                                       ? "a parameter"
                       : ent.kind == Entity::Genvar || ent.kind == Entity::GenvarValue ? "a genvar"
                       : ent.kind == Entity::Scope                                     ? "a scope"
                                                                                       : "a task or function";
    err(DiagId::DigAssignTarget, node).arg(net ? "continuous assignment" : "assignment").arg(nameText).arg(what);
    return bad();
  }
  const Object o = objects[ent.id];
  if (o.kind == ObjKind::Event && !eventContext) {
    err(DiagId::DigAssignTarget, node)
        .arg("assignment")
        .arg(nameText)
        .arg("a named event: it holds no data; it cannot be assigned (IEEE 1364-2005 9.7.3)");
    return bad();
  }
  if (procedural && o.kind == ObjKind::Net) {
    err(DiagId::DigAssignTarget, node)
        .arg("procedural assignment")
        .arg(nameText)
        .arg("a net: only a variable (reg, integer, time, real) can be assigned in a process (IEEE 1364-2005 9.2)");
    return bad();
  }
  if (net && o.kind != ObjKind::Net) {
    err(DiagId::DigAssignTarget, node)
        .arg("continuous assignment")
        .arg(nameText)
        .arg("a variable: a continuous assignment, a port or a primitive output drives nets only (IEEE 1364-2005 6.1)");
    return bad();
  }
  l.obj = ent.id;
  l.isReal = o.kind == ObjKind::Real;
  l.isString = o.kind == ObjKind::Var && o.var == VarType::String;
  l.width = o.kind == ObjKind::Event ? 32 : o.width;
  size_t dims = o.dims.size(), nIdx = comps.size() - used;
  if (dims != 0) {
    if (nIdx < dims) {
      err(DiagId::DigBadSelect, node)
          .arg(nameText)
          .arg("an array is assigned element by element: every dimension needs an index (IEEE 1364-2005 4.9.3)");
      return bad();
    }
    std::vector<uint32_t> idx;
    for (size_t i = 0; i < dims; ++i) {
      uint32_t ix = bindExpr(scope, comps[used + i].node, 0, net);
      if (exprs[ix].isReal()) {
        if (o.kind == ObjKind::Event) {
          err(DiagId::DigBadSelect, comps[used + i].node)
              .arg(nameText)
              .arg("an event array index must be integral, not a real (IEEE 1364-2005 9.7.3)");
          return bad();
        }
        ix = toVecExpr(ix, 32, true);
      }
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
  if (l.isReal || l.isString || !hasRange || rest > 1 || (rest == 1 && rangeNode)) {
    err(DiagId::DigBadSelect, node)
        .arg(nameText)
        .arg(l.isString  ? "a string has no bits to select (Verilog-AMS 3.3)"
             : l.isReal  ? "a real has no bits to select (IEEE 1364-2005 4.8.1)"
             : !hasRange ? "it is a scalar, which has no bit-select or part-select (IEEE 1364-2005 5.2.1)"
                         : "too many indices");
    return bad();
  }
  if (rest == 1) {
    l.op = LOp::Bit;
    l.width = 1;
    l.a = bindExpr(scope, comps[used + dims].node, 0, net);
    if (!integralIndex(l.a, nameText)) return bad();
    lvals.push_back(l);
    return static_cast<uint32_t>(lvals.size() - 1);
  }
  TK op = tokKind(ast.mainToken(NodeId(rangeNode)));
  uint32_t pair = ast.rhs(NodeId(rangeNode));
  uint32_t first = ast.extra[pair], second = ast.extra[pair + 1];
  bool descending = o.range.left >= o.range.right;
  if (op == TK::Colon) {
    int64_t msb = 0, lsb = 0;
    if (!constInt(scope, first, msb, "a part-select bound") || !constInt(scope, second, lsb, "a part-select bound"))
      return bad();
    if (msb != lsb && (msb > lsb) != descending) {
      err(DiagId::DigBadSelect, rangeNode)
          .arg(nameText)
          .arg("the part-select [" + std::to_string(msb) + ":" + std::to_string(lsb) +
               "] runs against the declared range [" + std::to_string(o.range.left) + ":" +
               std::to_string(o.range.right) + "] (IEEE 1364-2005 5.2.1)");
      return bad();
    }
    l.op = LOp::Part;
    l.a = static_cast<uint32_t>(
        static_cast<int32_t>(std::clamp<int64_t>(o.range.partLow(lsb), INT32_MIN / 2, INT32_MAX / 2)));
    l.width = static_cast<uint32_t>(
        std::min<elab::I128>((msb > lsb ? (elab::I128)msb - lsb : (elab::I128)lsb - msb) + 1, 1 << 26));
    lvals.push_back(l);
    return static_cast<uint32_t>(lvals.size() - 1);
  }
  int64_t w = 0;
  if (!constInt(scope, second, w, "the width of an indexed part-select")) return bad();
  if (w <= 0 || w > (1 << 26)) {
    err(DiagId::DigBadSelect, rangeNode)
        .arg(nameText)
        .arg("the width of an indexed part-select is a positive constant (IEEE 1364-2005 5.2.1)");
    return bad();
  }
  l.op = LOp::IdxPart;
  l.width = static_cast<uint32_t>(w);
  l.a = bindExpr(scope, first, 0, net);
  if (!integralIndex(l.a, nameText)) return bad();
  l.b = op == TK::MinusColon ? 1 : 0;
  lvals.push_back(l);
  return static_cast<uint32_t>(lvals.size() - 1);
}

}  // namespace vams::dig
