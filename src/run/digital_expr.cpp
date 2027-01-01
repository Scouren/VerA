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
  return addLval(l);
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
uint32_t Sim::addLval(const LVal& l) {
  lvals.push_back(l);
  return static_cast<uint32_t>(lvals.size() - 1);
}

// `{a, b}` as a target.
uint32_t Sim::bindLvalConcat(uint32_t scope, uint32_t node, bool net, bool procedural) {
  std::vector<uint32_t> parts;
  uint64_t width = 0;
  for (uint32_t p : ast.list(NodeId(node))) {
    uint32_t x = bindLval(scope, p, net, procedural);
    if (lvals[x].isReal)
      err(DiagId::DigRealOperand, p).arg("{ }").label("a real cannot be part of a concatenated target");
    width += lvals[x].width;
    parts.push_back(x);
  }
  LVal l;
  l.node = node;
  l.op = LOp::Concat;
  l.width = static_cast<uint32_t>(std::min<uint64_t>(width, 1u << 26));
  l.a = addExtra(parts);
  return addLval(l);
}

// Why an assignment (`net`: a continuous one) cannot have this target; empty: it can.
std::string Sim::notAssignable(Entity target, bool net, bool procedural) const {
  switch (target.kind) {
    case Entity::Object: break;
    case Entity::Param: return "a parameter";
    case Entity::Genvar:
    case Entity::GenvarValue: return "a genvar";
    case Entity::Scope: return "a scope";
    case Entity::Primitive: return "an instance of a primitive";
    default: return "a task or function";
  }
  const ObjKind k = objects[target.id].kind;
  if (k == ObjKind::Event && !eventContext)
    return "a named event: it holds no data; it cannot be assigned (IEEE 1364-2005 9.7.3)";
  if (procedural && k == ObjKind::Net)
    return "a net: only a variable (reg, integer, time, real) can be assigned in a process (IEEE 1364-2005 9.2)";
  if (net && k != ObjKind::Net)
    return "a variable: a continuous assignment, a port or a primitive output drives nets only (IEEE 1364-2005 6.1)";
  return {};
}

// The indices of an array element, u.comps[u.used..], into l.index. False: reported.
bool Sim::bindLvalIndex(uint32_t scope, const NameUse& u, const Object& o, bool net, LVal& l) {
  const size_t dims = o.dims.size();
  if (u.comps.size() - u.used < dims) {
    err(DiagId::DigBadSelect, u.node)
        .arg(u.name)
        .arg("an array is assigned element by element: every dimension needs an index (IEEE 1364-2005 4.9.3)");
    return false;
  }
  std::vector<uint32_t> idx;
  for (size_t i = u.used; i < u.used + dims; ++i) {
    uint32_t ix = bindExpr(scope, u.comps[i].node, 0, net);
    if (exprs[ix].isReal() && o.kind == ObjKind::Event) {
      err(DiagId::DigBadSelect, u.comps[i].node)
          .arg(u.name)
          .arg("an event array index must be integral, not a real (IEEE 1364-2005 9.7.3)");
      return false;
    }
    idx.push_back(exprs[ix].isReal() ? toVecExpr(ix, 32, true) : ix);
  }
  l.index = addExtra(idx);
  l.op = LOp::Elem;
  return true;
}

// The bit or part of the object or element `l` that is assigned. False: reported.
bool Sim::bindLvalSelect(uint32_t scope, const NameUse& u, const Object& o, bool net, LVal& l) {
  const size_t from = u.used + o.dims.size(), rest = u.comps.size() - from;
  if (rest == 0 && u.rangeNode == 0) return true;
  const bool hasRange = o.hasRange || (o.kind == ObjKind::Var && o.var != VarType::Reg);
  if (l.isReal || l.isString || !hasRange || rest > 1 || (rest == 1 && u.rangeNode)) {
    err(DiagId::DigBadSelect, u.node)
        .arg(u.name)
        .arg(l.isString  ? "a string has no bits to select (Verilog-AMS 3.3)"
             : l.isReal  ? "a real has no bits to select (IEEE 1364-2005 4.8.1)"
             : !hasRange ? "it is a scalar, which has no bit-select or part-select (IEEE 1364-2005 5.2.1)"
                         : "too many indices");
    return false;
  }
  if (rest == 1) {
    l.op = LOp::Bit;
    l.width = 1;
    l.a = bindExpr(scope, u.comps[from].node, 0, net);
    return integralIndex(l.a, u.name);
  }
  if (tokKind(ast.mainToken(NodeId(u.rangeNode))) == TK::Colon) {
    l.op = LOp::Part;
    int32_t low = 0;
    if (!partSelect(scope, u.rangeNode, o.range, u.name, low, l.width)) return false;
    l.a = static_cast<uint32_t>(low);
    return true;
  }
  l.op = LOp::IdxPart;
  bool down = false;
  if (!indexedSelect(scope, u.rangeNode, u.name, net, l.a, l.width, down)) return false;
  l.b = down;
  return true;
}

uint32_t Sim::bindLval(uint32_t scope, uint32_t node, bool net, bool procedural) {
  node = unwrap(node);
  if (kind(node) == NodeKind::Concat) return bindLvalConcat(scope, node, net, procedural);
  LVal none;  // of a target that was reported
  none.node = node;
  none.op = LOp::Whole;
  none.obj = kNone32;
  none.width = 1;
  NameUse u;
  u.impliesNet = net && implicitNetsAllowed;
  if (!readUse(node, u)) {
    if (kind(node) != NodeKind::Error)
      err(DiagId::DigAssignTarget, node)
          .arg("assignment")
          .arg("this expression")
          .arg("not a variable, a net, or a select or concatenation of them (IEEE 1364-2005 6.1, 9.2)");
    return addLval(none);
  }
  const Entity ent = resolveUse(scope, u);
  if (ent.kind == Entity::None) return addLval(none);
  if (std::string why = notAssignable(ent, net, procedural); !why.empty()) {
    const bool netInProcess = procedural && ent.kind == Entity::Object && objects[ent.id].kind == ObjKind::Net;
    err(DiagId::DigAssignTarget, node)
        .arg(net            ? "continuous assignment"
             : netInProcess ? "procedural assignment"
                            : "assignment")
        .arg(u.name)
        .arg(why);
    return addLval(none);
  }
  const Object o = objects[ent.id];
  LVal l;
  l.node = node;
  l.op = LOp::Whole;
  l.obj = ent.id;
  l.isReal = o.kind == ObjKind::Real;
  l.isString = o.kind == ObjKind::Var && o.var == VarType::String;
  l.width = o.kind == ObjKind::Event ? 32 : o.width;
  if (!o.dims.empty() && !bindLvalIndex(scope, u, o, net, l)) return addLval(none);
  return addLval(bindLvalSelect(scope, u, o, net, l) ? l : none);
}

}  // namespace vams::dig
