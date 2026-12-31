// The digital VPI host (digital_vpi.h). Gates, switches, UDP instances, their arrays (IEEE 1364-2005 26.6.13) and UDP
// definitions (26.6.14).
#include "digital_vpi.h"

namespace vams::dig {

bool Sim::VpiHost::isUdpObj(Obj* o) const {
  return o->type == vpiUdpDefn || o->type == vpiTableEntry ||
         ((o->type == vpiIODecl || o->type == vpiInitial) && o->c == kUdp);
}

bool Sim::VpiHost::udpHandle(int32_t type, Obj* ref, Obj*& out) {
  if (ref->type == vpiUdp && type == vpiUdpDefn) {
    const Gate& g = s.gates[ref->a];
    return out = g.kind == GateKind::Udp ? make(vpiUdpDefn, g.udp) : nullptr, true;
  }
  if (!isUdpObj(ref)) return false;
  const elab::Udp& u = s.udps[ref->a];
  if (ref->type == vpiUdpDefn && type == vpiInitial)
    return out = u.hasInitial ? make(vpiInitial, ref->a, 0, kUdp) : nullptr, true;
  if ((ref->type == vpiIODecl || ref->type == vpiTableEntry || ref->type == vpiInitial) &&
      (type == vpiUdpDefn || type == vpiParent))
    return out = make(vpiUdpDefn, ref->a), true;
  return out = failObj("VPI-REL", std::string("vpi_handle: a ") + vpi::typeName(ref->type) + " has no relationship " +
                                      std::to_string(type)),
         true;
}

bool Sim::VpiHost::udpIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  if (!ref) {
    if (type != vpiUdpDefn) return false;
    for (uint32_t i = 0; i < s.udps.size(); ++i)
      if (s.udps[i].valid) out.push_back(make(vpiUdpDefn, i));
    return true;
  }
  if (!isUdpObj(ref)) return false;
  const elab::Udp& u = s.udps[ref->a];
  if (ref->type == vpiUdpDefn && type == vpiIODecl) {
    for (size_t i = 0; i < u.portNames.size(); ++i) out.push_back(make(vpiIODecl, ref->a, i, kUdp));
    return true;
  }
  if (ref->type == vpiUdpDefn && type == vpiTableEntry) {
    for (size_t i = 0; i < u.rows.size(); ++i) out.push_back(make(vpiTableEntry, ref->a, i));
    return true;
  }
  return fail("VPI-REL", std::string("vpi_iterate: a ") + vpi::typeName(ref->type) + " has no relationship " +
                             std::to_string(type));
}

size_t Sim::VpiHost::udpSymbols(const std::string& row) {
  size_t n = 0;
  for (size_t i = 0; i < row.size(); ++i) {
    char c = row[i];
    if (c == ':' || c == ' ') continue;
    if (c == '(') {  // an edge (vw) is one entry
      i = row.find(')', i);
      if (i == std::string::npos) break;
    }
    ++n;
  }
  return n;
}

bool Sim::VpiHost::udpGet(int32_t prop, Obj* o, int32_t& out) {
  if (!isUdpObj(o)) return false;
  const elab::Udp& u = s.udps[o->a];
  switch (o->type) {
    case vpiUdpDefn:
      if (prop == vpiSize) return out = static_cast<int32_t>(u.inputs), true;
      if (prop == vpiPrimType) return out = u.sequential ? vpiSeqPrim : vpiCombPrim, true;
      if (prop == vpiProtected) return out = 0, true;
      break;
    case vpiTableEntry:
      if (prop == vpiSize) return out = static_cast<int32_t>(udpSymbols(u.rows[o->b])), true;
      break;
    case vpiIODecl:
      if (prop == vpiDirection) return out = o->b == 0 ? vpiOutput : vpiInput, true;
      if (prop == vpiSize) return out = 1, true;
      if (prop == vpiScalar) return out = 1, true;
      if (prop == vpiVector) return out = 0, true;
      break;
    default: break;
  }
  if (prop == vpiLineNo) {
    std::string file;
    int32_t line = 0;
    where(s.ast.mainToken(NodeId(u.node)), file, line);
    return out = line, true;
  }
  undefinedProp(prop, o);
  return out = vpiUndefined, true;
}

bool Sim::VpiHost::udpStr(int32_t prop, Obj* o, std::string& out) {
  if (!isUdpObj(o)) return false;
  const elab::Udp& u = s.udps[o->a];
  if (prop == vpiFile) {
    int32_t line = 0;
    where(s.ast.mainToken(NodeId(u.node)), out, line);
    return true;
  }
  if (o->type == vpiUdpDefn && (prop == vpiDefName || prop == vpiName))
    return out = std::string(s.symText(u.name)), true;
  if (o->type == vpiIODecl && prop == vpiName) return out = std::string(s.symText(u.portNames[o->b])), true;
  return fail("VPI-PROP", std::string("vpi_get_str: a ") + vpi::typeName(o->type) + " has no string property " +
                              std::to_string(prop)),
         true;
}

// 26.6.14 a: a table entry reads as its decompilation (vpiStringVal) or its symbols' ASCII
// values (vpiVectorVal); an initial statement reads as the initial value.
bool Sim::VpiHost::udpValue(Obj* o, p_vpi_value out) {
  if (!isUdpObj(o)) return false;
  const elab::Udp& u = s.udps[o->a];
  if (o->type == vpiTableEntry) {
    const std::string& row = u.rows[o->b];
    if (out->format == vpiStringVal || out->format == vpiObjTypeVal) {
      out->format = vpiStringVal;
      out->value.str = V().valueBuf(row);
      return true;
    }
    if (out->format == vpiVectorVal) {
      // One 16-bit entry per symbol: its character in the high byte, or an edge's two
      // levels (`(01)` = '0' << 8 | '1'); entries 4k, 4k+1 in vector[k].aval (high half
      // first), 4k+2, 4k+3 in its bval (the layout VerA 0.23 gives).
      std::vector<uint32_t> sym;
      for (size_t i = 0; i < row.size(); ++i) {
        char c = row[i];
        if (c == ':' || c == ' ') continue;
        if (c == '(' && i + 3 < row.size()) {
          sym.push_back(uint32_t(uint8_t(row[i + 1])) << 8 | uint8_t(row[i + 2]));
          i += 3;
          continue;
        }
        sym.push_back(uint32_t(uint8_t(c)) << 8);
      }
      size_t words = std::max<size_t>(1, (sym.size() + 3) / 4);
      auto* vec = static_cast<s_vpi_vecval*>(V().valueMem(sizeof(s_vpi_vecval) * words));
      for (size_t i = 0; i < sym.size(); ++i) {
        uint32_t part = sym[i] << (i % 2 == 0 ? 16 : 0);
        PLI_INT32& w = i % 4 < 2 ? vec[i / 4].aval : vec[i / 4].bval;
        w = static_cast<PLI_INT32>(static_cast<uint32_t>(w) | part);
      }
      out->value.vector = vec;
      return true;
    }
    fail("VPI-VALUE",
         "vpi_get_value: a table entry reads only as vpiStringVal or vpiVectorVal (IEEE 1364-2005 26.6.14)");
    return true;
  }
  if (o->type == vpiInitial) {
    Value v;
    v.v = LogicVec::fromBit(u.initial);
    format(v, false, 4, out, false, nullptr);
    return true;
  }
  fail("VPI-VALUE", std::string("vpi_get_value: a ") + vpi::typeName(o->type) + " has no value");
  return true;
}

// the Range of an array of instances, or 0
uint32_t Sim::VpiHost::primRange(uint32_t body) const {
  for (uint32_t c : s.ast.list(NodeId(body)))
    if (s.kind(c) == NodeKind::Range) return c;
  return 0;
}

bool Sim::VpiHost::primDim(const Obj* o, Dim& d) {
  uint32_t r = primRange(primNode(o));
  s.quiet++;
  bool ok = r && s.evalRange(primScope(o), r, d);
  s.quiet--;
  return ok;
}

// every instance written with `o`
std::vector<uint32_t> Sim::VpiHost::primSiblings(const Obj* o) const {
  std::vector<uint32_t> r;
  const uint32_t node = primNode(o), sc = primScope(o);
  const size_t n = isPass(o) ? s.switches.size() : s.gates.size();
  for (uint32_t i = 0; i < n; ++i)
    if (isPass(o) ? s.switches[i].node == node && s.switches[i].scope == sc
                  : s.gates[i].node == node && s.gates[i].scope == sc)
      r.push_back(i);
  return r;
}

bool Sim::VpiHost::primIndex(const Obj* o, int64_t& index) {
  Dim d;
  if (!primDim(o, d)) return false;
  std::vector<uint32_t> all = primSiblings(o);
  const int64_t k = std::find(all.begin(), all.end(), static_cast<uint32_t>(o->a)) - all.begin();
  index = d.left >= d.right ? d.left - k : d.left + k;
  return true;
}

Obj* Sim::VpiHost::arrayOfPrim(Obj* prim) {
  if (!primRange(primNode(prim))) return nullptr;
  return make(prim->type == vpiGate  ? vpiGateArray
              : prim->type == vpiUdp ? vpiUdpArray
                                     : vpiSwitchArray,
              primSiblings(prim).front(), prim->b);
}

int32_t Sim::VpiHost::passType(const Obj* o) const {
  const SwitchRt& w = s.switches[o->a];
  if (w.ctl == kNone32) return w.resistive ? vpiRtranPrim : vpiTranPrim;
  return w.activeHigh ? (w.resistive ? vpiRtranif1Prim : vpiTranif1Prim)
                      : (w.resistive ? vpiRtranif0Prim : vpiTranif0Prim);
}

std::vector<uint32_t> Sim::VpiHost::termNodes(uint32_t body) const {
  std::vector<uint32_t> r;
  for (uint32_t c : s.ast.list(NodeId(body)))
    if (s.kind(c) != NodeKind::Range) r.push_back(c);
  return r;
}

Obj* Sim::VpiHost::termHandle(const Terminal& t) {
  const Object& o = s.objects[t.obj];
  if (o.width == 1 && !o.hasRange) return o.dims.empty() ? objHandle(t.obj) : elemHandle(t.obj, t.elem);
  return make(o.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, t.obj, static_cast<uint64_t>(t.lo) + 1,
              o.dims.empty() ? 0 : t.elem + 1);
}

std::string Sim::VpiHost::primName(Obj* o) {
  uint32_t tok = s.ast.mainToken(NodeId(primNode(o)));
  if (s.tokKind(tok) != TK::Identifier) return {};
  std::string n(identName(s.tokText(tok)));
  if (int64_t i = 0; !isPrimArray(o->type) && primIndex(o, i)) n += "[" + std::to_string(i) + "]";
  return n;
}

// What a pass switch answers instead of the code for s.gates.
bool Sim::VpiHost::passHandleOf(int32_t type, Obj* ref, Obj*& out) {
  if (isPrimArray(ref->type)) {
    Obj* first = firstPrim(ref);
    Dim d;
    switch (type) {
      case vpiModule: return out = scopeHandle(moduleOf(primScope(first))), true;
      case vpiScope: return out = scopeHandle(primScope(first)), true;
      case vpiLeftRange:
      case vpiRightRange: {
        std::span<const uint32_t> r = s.ast.list(NodeId(primRange(primNode(first))));
        if (r.size() == 2) return out = nodeExpr(primScope(first), r[type == vpiLeftRange ? 0 : 1]), true;
        return out = primDim(first, d)
                         ? constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? d.left : d.right), true)
                         : nullptr,
               true;
      }
      case vpiExpr:
        return out = make(vpiOperation, primNode(first), primScope(first), kPrimPorts),
               true;  // 26.6.2: the connections, a vpiListOp
      case vpiDelay: return out = handle(vpiDelay, first), true;
      default:
        return out =
                   failObj("VPI-REL", "vpi_handle: an array of primitives has no relationship " + std::to_string(type)),
               true;
    }
  }
  if (isPrim(ref)) {
    if (type == vpiIndex) {
      int64_t i = 0;
      return out = primIndex(ref, i) ? constHandle(LogicVec::fromInt(32, i), true) : nullptr, true;
    }
    if (type == vpiPrimitiveArray || type == vpiGateArray || type == vpiSwitchArray || type == vpiUdpArray)
      return out = arrayOfPrim(ref), true;
    if (type == vpiModule) return out = scopeHandle(moduleOf(primScope(ref))), true;
    if (type == vpiScope) return out = scopeHandle(primScope(ref)), true;
  }
  if (!isPass(ref)) return false;
  const SwitchRt& w = s.switches[ref->a];
  if (ref->type == vpiPrimTerm) {
    if (type == vpiPrimitive || type == vpiParent) return out = passHandle(static_cast<uint32_t>(ref->a)), true;
    if (type == vpiModule) return out = scopeHandle(moduleOf(w.scope)), true;
    if (type == vpiExpr)
      return out = ref->b == 1 ? termHandle(w.a) : ref->b == 2 ? termHandle(w.b) : exprHandle(w.ctl, w.scope), true;
    return out = failObj("VPI-REL", "vpi_handle: a terminal has no relationship " + std::to_string(type)), true;
  }
  if (type == vpiDelay) return out = delayHandle(3, static_cast<uint32_t>(ref->a)), true;
  return out = failObj("VPI-REL", "vpi_handle: a primitive has no relationship " + std::to_string(type)), true;
}

bool Sim::VpiHost::passIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  if (isPrimArray(ref->type)) {
    if (type == vpiPrimitive || type == firstPrim(ref)->type) {
      for (uint32_t i : primSiblings(firstPrim(ref))) out.push_back(memberOf(ref, i));
      return true;
    }
    if (type == vpiParamAssign) return true;
    return fail("VPI-REL", "vpi_iterate: an array of primitives iterates vpiPrimitive"), true;
  }
  if (ref->type == vpiOperation && ref->c == kPrimPorts) {  // the connections of an array of primitives, as written
    for (uint32_t n : termNodes(static_cast<uint32_t>(ref->a)))
      out.push_back(nodeExpr(static_cast<uint32_t>(ref->b), n));
    return true;
  }
  if (ref->type == vpiSwitch && isPass(ref)) {
    if (type != vpiPrimTerm) return fail("VPI-REL", "vpi_iterate: a primitive iterates vpiPrimTerm"), true;
    for (uint32_t t = 1; t <= passTerms(ref); ++t) out.push_back(make(vpiPrimTerm, ref->a, t, 1));
    return true;
  }
  return false;
}

bool Sim::VpiHost::passGet(int32_t prop, Obj* o, int32_t& out) {
  if (isPrimArray(o->type)) {
    if (prop == vpiSize) return out = static_cast<int32_t>(primSiblings(firstPrim(o)).size()), true;
    if (prop == vpiPrimType) return out = get(prop, firstPrim(o)), true;
    return undefinedProp(prop, o), out = vpiUndefined, true;
  }
  if (isPrim(o) && prop == vpiArray) return out = primRange(primNode(o)) != 0, true;
  if (o->type == vpiOperation && o->c == kPrimPorts && prop == vpiOpType) return out = vpiListOp, true;
  if (!isPass(o)) return false;
  if (o->type == vpiPrimTerm) {
    if (prop == vpiTermIndex) return out = static_cast<int32_t>(o->b - 1), true;
    if (prop == vpiDirection) return out = o->b == 3 ? vpiInput : vpiInout, true;
    if (prop == vpiSize) return out = 1, true;
  } else {
    if (prop == vpiPrimType) return out = passType(o), true;
    if (prop == vpiSize) return out = static_cast<int32_t>(passTerms(o)), true;  // every terminal can be an input
  }
  return undefinedProp(prop, o), out = vpiUndefined, true;
}

Obj* Sim::VpiHost::primHandle(uint32_t g) {
  const Gate& gt = s.gates[g];
  int32_t t = gt.kind == GateKind::Udp                                       ? vpiUdp
              : (gt.kind >= GateKind::Nmos && gt.kind <= GateKind::Rtranif1) ? vpiSwitch
                                                                             : vpiGate;
  return make(t, g);
}

int32_t Sim::VpiHost::primType(const Gate& g) {
  switch (g.kind) {
    case GateKind::And: return vpiAndPrim;
    case GateKind::Nand: return vpiNandPrim;
    case GateKind::Or: return vpiOrPrim;
    case GateKind::Nor: return vpiNorPrim;
    case GateKind::Xor: return vpiXorPrim;
    case GateKind::Xnor: return vpiXnorPrim;
    case GateKind::Buf: return vpiBufPrim;
    case GateKind::Not: return vpiNotPrim;
    case GateKind::Bufif0: return vpiBufif0Prim;
    case GateKind::Bufif1: return vpiBufif1Prim;
    case GateKind::Notif0: return vpiNotif0Prim;
    case GateKind::Notif1: return vpiNotif1Prim;
    case GateKind::Nmos: return vpiNmosPrim;
    case GateKind::Pmos: return vpiPmosPrim;
    case GateKind::Rnmos: return vpiRnmosPrim;
    case GateKind::Rpmos: return vpiRpmosPrim;
    case GateKind::Cmos: return vpiCmosPrim;
    case GateKind::Rcmos: return vpiRcmosPrim;
    case GateKind::Tran: return vpiTranPrim;
    case GateKind::Rtran: return vpiRtranPrim;
    case GateKind::Tranif0: return vpiTranif0Prim;
    case GateKind::Tranif1: return vpiTranif1Prim;
    case GateKind::Rtranif0: return vpiRtranif0Prim;
    case GateKind::Rtranif1: return vpiRtranif1Prim;
    case GateKind::Pullup: return vpiPullupPrim;
    case GateKind::Pulldown: return vpiPulldownPrim;
    case GateKind::Udp: return vpiSeqPrim;  // (vpiCombPrim: in get())
  }
  return vpiAndPrim;
}

}  // namespace vams::dig
