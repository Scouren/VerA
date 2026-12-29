// The digital VPI host (digital_vpi.h). What is connected to what: ports and their bits, drivers and loads (IEEE 1364-2005 26.6.5 to 26.6.8, 26.6.22 to 26.6.24).
#include "digital_vpi.h"

namespace vams::dig {

// What a bound expression consists of, most significant part first, when it is a name, a select of
// one, or a concatenation of those; false: something else. `holes`: inside a concatenation such
// a something else is a part without an object.
bool Sim::VpiHost::exprParts(uint32_t e, std::vector<Part>& out, bool holes) {
  const Expr& x = s.exprs[e];
  switch (x.op) {
    case EOp::Read: out.push_back({x.a, 0, 0, x.width}); return true;
    case EOp::Concat:
      for (uint32_t i = 0; i < s.extra[x.a]; ++i) {
        const uint32_t part = s.extra[x.a + 1 + i];
        if (exprParts(part, out, holes)) continue;
        if (!holes) return false;
        out.push_back({kNone32, 0, 0, s.exprs[part].width});
      }
      return true;
    case EOp::PartSel:
    case EOp::BitSel:
    case EOp::IdxPartSel: {
      std::vector<Part> base;
      if (!exprParts(x.a, base, holes)) return false;
      int64_t lo = static_cast<int32_t>(x.b);
      if (x.op != EOp::PartSel) {  // 26.6.6 n: the bits a variable select means now
        int64_t i = 0;
        if (!s.evalInt(x.b, i)) return false;
        const Dim& d = elab::dimAt(s.extra, x.c);
        lo = x.op == EOp::BitSel ? d.offset(i) : d.indexedLow(i, x.width, s.extra[x.c + 4] != 0);
      }
      int64_t at = 0;
      std::vector<Part> cut;
      for (size_t i = base.size(); i-- > 0; at += base[i].width) {
        const int64_t from = std::max(lo, at), to = std::min(lo + int64_t(x.width), at + int64_t(base[i].width));
        if (from < to)
          cut.insert(cut.begin(),
                     {base[i].obj, base[i].elem, base[i].lo + (from - at), static_cast<uint32_t>(to - from)});
      }
      out.insert(out.end(), cut.begin(), cut.end());
      return true;
    }
    case EOp::Resize: return s.exprs[x.a].width == x.width && exprParts(x.a, out, holes);
    default: return false;
  }
}

// Whether expression `e` reads object `id` (bit `bit`; -1: any).
bool Sim::VpiHost::reads(uint32_t e, uint32_t id, int64_t bit, bool local) {
  if (e == kNone32) return false;
  std::vector<Part> parts;
  if (exprParts(e, parts))
    return std::ranges::any_of(parts, [&](const Part& p) { return sameNet(p.obj, id, local) && meets(p, bit); });
  const Expr& x = s.exprs[e];
  switch (x.op) {
    case EOp::Cond: return reads(x.a, id, bit, local) || reads(x.b, id, bit, local) || reads(x.c, id, bit, local);
    case EOp::Resize:
    case EOp::ToReal:
    case EOp::ToVec:
    case EOp::Neg:
    case EOp::BitNot:
    case EOp::LogNot:
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor: return reads(x.a, id, bit, local);
    case EOp::Add:
    case EOp::Sub:
    case EOp::Mul:
    case EOp::Div:
    case EOp::Mod:
    case EOp::Pow:
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor:
    case EOp::BitXnor:
    case EOp::LogAnd:
    case EOp::LogOr:
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge:
    case EOp::Eq:
    case EOp::Ne:
    case EOp::CaseEq:
    case EOp::CaseNe:
    case EOp::Shl:
    case EOp::Shr:
    case EOp::AShl:
    case EOp::AShr: return reads(x.a, id, bit, local) || reads(x.b, id, bit, local);
    case EOp::Concat:
      for (uint32_t i = 0; i < s.extra[x.a]; ++i)
        if (reads(s.extra[x.a + 1 + i], id, bit, local)) return true;
      return false;
    default: {
      std::vector<uint32_t> objs;
      s.collectReads(e, objs);
      return std::ranges::any_of(objs, [&](uint32_t o) { return sameNet(o, id, local); });
    }
  }
}

void Sim::VpiHost::lvalParts(uint32_t l, std::vector<Part>& out) {
  const LVal& lv = s.lvals[l];
  if (lv.op == LOp::Concat) {
    for (uint32_t i = 0; i < s.extra[lv.a]; ++i) lvalParts(s.extra[lv.a + 1 + i], out);
  } else if (lv.obj != kNone32) {
    out.push_back({lv.obj, 0, lv.op == LOp::Part ? static_cast<int32_t>(lv.a) : 0, lv.width});
  }
}

bool Sim::VpiHost::drives(uint32_t l, uint32_t id, int64_t bit, bool local) {
  std::vector<Part> parts;
  lvalParts(l, parts);
  return std::ranges::any_of(parts, [&](const Part& p) { return sameNet(p.obj, id, local) && meets(p, bit); });
}

// the connection of a port, bound; kNone32: none
uint32_t Sim::VpiHost::highExpr(uint32_t sc, uint32_t port) {
  if (s.scopes[sc].parent == kNone32 || s.scopes[sc].parent == 0) return kNone32;
  for (const elab::PortBinding& pb : s.scopes[sc].bindings)
    if (pb.port == port && pb.actual) {
      const uint64_t key = (uint64_t(s.scopes[sc].parent) << 32) | s.unwrap(pb.actual);
      if (!boundExpr.count(key)) nodeExpr(s.scopes[sc].parent, pb.actual);
      return boundExpr[key];
    }
  return kNone32;
}

// a port expression, bound
uint32_t Sim::VpiHost::lowExpr(uint32_t sc, uint32_t port) {
  const PortInfo& p = s.modulePorts[sc][port];
  if (p.obj != kNone32 || !p.exprNode) return kNone32;
  const uint64_t key = (uint64_t(sc) << 32) | s.unwrap(p.exprNode);
  if (!boundExpr.count(key)) nodeExpr(sc, p.exprNode);
  return boundExpr[key];
}

uint32_t Sim::VpiHost::portWidth(uint32_t sc, uint32_t port) {
  const PortInfo& p = s.modulePorts[sc][port];
  if (p.obj != kNone32) return s.objects[p.obj].width;
  uint32_t e = lowExpr(sc, port);
  return e == kNone32 ? 0 : s.exprs[e].width;
}

int32_t Sim::VpiHost::portDirection(uint32_t sc, uint32_t port) {
  const PortInfo& p = s.modulePorts[sc][port];
  if (p.obj != kNone32) return dirOf(s.objects[p.obj].dir);
  if (p.parts.empty()) return vpiNoDirection;
  for (const elab::PortPart& q : p.parts)
    if (s.objects[q.obj].dir != s.objects[p.parts[0].obj].dir) return vpiMixedIO;
  return dirOf(s.objects[p.parts[0].obj].dir);
}

// bit `bit` of the part
Obj* Sim::VpiHost::bitHandle(const Part& p, int64_t bit) {
  const Object& o = s.objects[p.obj];
  if (o.width == 1 && !o.hasRange) return objHandle(p.obj);
  return make(o.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, p.obj, static_cast<uint64_t>(p.lo + bit) + 1, 0);
}

// Bit `bit` (from the least significant) of what an expression names; nullptr: it is complex.
Obj* Sim::VpiHost::exprBit(uint32_t e, uint32_t bit) {
  std::vector<Part> parts;
  if (e == kNone32 || !exprParts(e, parts, true)) return nullptr;
  for (size_t i = parts.size(); i-- > 0; bit -= parts[i].width)
    if (bit < parts[i].width) return parts[i].obj == kNone32 ? nullptr : bitHandle(parts[i], bit);
  return nullptr;
}

// The ports of instances whose connection has bits of net or variable `id` (vpiPortInst): for one bit
// the port bits, where they can be told (26.6.6 e, f).
void Sim::VpiHost::portInstances(uint32_t id, int64_t bit, std::vector<Obj*>& out) {
  for (uint32_t c = 0; c < s.scopes.size(); ++c) {
    if (s.scopes[c].kind != ScopeKind::Module || s.scopes[c].parent == kNone32) continue;
    for (const elab::PortBinding& pb : s.scopes[c].bindings) {
      const uint32_t e = pb.actual ? highExpr(c, pb.port) : kNone32;
      if (e == kNone32 || !reads(e, id, bit, true)) continue;
      std::vector<Part> parts;
      const uint32_t width = portWidth(c, pb.port);
      if (!exprParts(e, parts)) {
        out.push_back(make(vpiPort, c, pb.port));
        continue;
      }
      uint32_t at = 0;  // the port's bit the part starts at
      bool any = false;
      for (size_t i = parts.size(); i-- > 0; at += parts[i].width) {
        if (parts[i].obj != id || !meets(parts[i], bit) || at >= width) continue;
        if (bit < 0 || width == 1) {
          any = true;
          continue;
        }
        const uint32_t k = at + static_cast<uint32_t>(bit - parts[i].lo);
        if (k < width) out.push_back(make(vpiPortBit, c, pb.port, k + 1));
      }
      if (any) out.push_back(make(vpiPort, c, pb.port));
    }
  }
}

// 26.6.6, 26.6.7: vpiDriver, vpiLoad (across the hierarchy, through nets that are one) and
// vpiLocalDriver, vpiLocalLoad (in the net's module, its ports and its instances' ports included).
void Sim::VpiHost::driversLoads(uint32_t id, int64_t bit, bool driver, bool local, std::vector<Obj*>& out) {
  const Object& o = s.objects[id];
  const bool net = o.kind == ObjKind::Net;
  const uint32_t mod = moduleOf(o.scope);
  auto inside = [&](uint32_t scope) {
    return !local || moduleOf(scope) == mod;
  };
  auto add = [&](Obj* x) {
    if (std::ranges::find(out, x) == out.end()) out.push_back(x);
  };
  const uint32_t key = s.rep(id);
  if (driver) {
    if (auto f = activeForce.find(key); f != activeForce.end() && inside(static_cast<uint32_t>(f->second->b)))
      add(f->second);
    if (auto f = activeAssign.find(key); f != activeAssign.end()) add(f->second);
  } else {
    for (auto* m : {&activeForce, &activeAssign})
      for (auto& [k, st] : *m)
        if (inside(static_cast<uint32_t>(st->b)) && stmtReads(st, id)) add(st);
  }
  for (uint32_t i = 0; i < s.assigns.size(); ++i) {
    const ContAssign& a = s.assigns[i];
    if (a.isPort || a.srcObj != kNone32 || !inside(a.scope) ||
        !(driver ? drives(a.lval, id, bit, local) : reads(a.expr, id, bit, local)))
      continue;
    Obj* whole = make(vpiContAssign, i);
    if (bit < 0 || s.lvals[a.lval].width == 1) {
      add(whole);
      continue;
    }
    // One bit: the bit of the assignment that drives or reads it, when it can be told.
    std::vector<Part> parts;
    if (driver)
      lvalParts(a.lval, parts);
    else if (!exprParts(a.expr, parts, true)) {
      add(whole);
      continue;
    }
    const size_t before = out.size();
    uint32_t at = 0;
    for (size_t k = parts.size(); k-- > 0; at += parts[k].width)
      if (sameNet(parts[k].obj, id, local) && meets(parts[k], bit))
        if (uint32_t b = at + static_cast<uint32_t>(bit - parts[k].lo); b < s.lvals[a.lval].width)
          add(make(vpiContAssignBit, i, b + 1));
    if (!driver && out.size() == before) add(whole);  // read inside an operation
  }
  for (uint32_t g = 0; g < s.gates.size(); ++g) {
    const Gate& gt = s.gates[g];
    if (!inside(gt.scope)) continue;
    if (driver) {
      for (size_t t = 0; t < gt.outputs.size(); ++t)
        if (drives(gt.outputs[t], id, bit, local)) add(make(vpiPrimTerm, g, t + 1));
    } else {
      for (size_t k = 0; k < gt.inputs.size(); ++k)
        if (reads(gt.inputs[k], id, bit, local)) add(make(vpiPrimTerm, g, gt.outputs.size() + k + 1));
    }
  }
  for (uint32_t w = 0; w < s.switches.size(); ++w) {
    const SwitchRt& sw = s.switches[w];
    if (sw.isPort || !inside(sw.scope)) continue;
    for (int t = 0; t < 2; ++t) {
      const Terminal& term = t ? sw.b : sw.a;
      if (sameNet(term.obj, id, local) && (bit < 0 || term.lo == bit)) add(make(vpiPrimTerm, w, t + 1, 1));
    }
    if (!driver && reads(sw.ctl, id, bit, local)) add(make(vpiPrimTerm, w, 3, 1));
  }
  if (!net) return;
  if (local) {  // 26.6.6 l
    if (auto it = s.modulePorts.find(mod); it != s.modulePorts.end())
      for (uint32_t i = 0; i < it->second.size(); ++i) {
        const PortInfo& p = it->second[i];
        const bool mine = p.obj == id || std::ranges::any_of(p.parts, [&](const elab::PortPart& q) {
                            return q.obj == id && meets({q.obj, 0, q.lo, q.width}, bit);
                          });
        const PortDir d = o.dir;
        if (mine && (d == PortDir::Inout || d == (driver ? PortDir::Input : PortDir::Output)))
          add(bit < 0 || p.obj == kNone32 || o.width == 1 ? make(vpiPort, mod, i)
                                                          : make(vpiPortBit, mod, i, static_cast<uint64_t>(bit) + 1));
      }
    std::vector<Obj*> inst;
    portInstances(id, bit, inst);
    for (Obj* p : inst) {
      const int32_t d = portDirection(static_cast<uint32_t>(p->a), static_cast<uint32_t>(p->b));
      if (d == vpiInout || d == vpiMixedIO || d == (driver ? vpiOutput : vpiInput)) add(p);
    }
    return;
  }
  // 26.6.6 k: ports that something else than a net drives; 26.6.22: ports whose connection is an
  // expression over the net. (A port whose two sides are nets of their own counts as well.)
  for (const auto& [sc, ports] : s.modulePorts)
    for (uint32_t i = 0; i < ports.size(); ++i) {
      const uint32_t e = highExpr(sc, i);
      if (e == kNone32) continue;
      const int32_t d = portDirection(sc, i);
      const uint32_t low = ports[i].obj;
      std::vector<Part> parts;
      const bool simple = exprParts(e, parts);
      const bool one = low != kNone32 && s.objects[low].kind == ObjKind::Net && simple &&
                       std::ranges::all_of(parts, [&](const Part& q) { return s.objects[q.obj].kind == ObjKind::Net; });
      const bool joined = one && std::ranges::any_of(parts, [&](const Part& q) { return s.rep(q.obj) == s.rep(low); });
      if (joined) continue;
      const bool below = low != kNone32 && s.objects[low].kind == ObjKind::Net && sameNet(low, id, false),
                 above = reads(e, id, bit, false);
      if (driver ? (below && d != vpiOutput) || (above && d != vpiInput && simple)
                 : (above && d != vpiOutput && !(simple && parts.size() > 1)) || (below && d != vpiInput))
        add(make(vpiPort, sc, i));
    }
}

}  // namespace vams::dig
