// The digital VPI host (digital_vpi.h). Properties: vpi_get, vpi_get_str (IEEE 1364-2005 27.6, 27.12).
#include "digital_vpi.h"

namespace vams::dig {

// Properties (27.6, 27.7)
int32_t Sim::VpiHost::undefinedProp(int32_t prop, Obj* o) {
  const char* n = vpi::typeName(o->type);
  fail("VPI-PROP", std::string("vpi_get: a ") + (n ? n : "object") + " has no property " + std::to_string(prop));
  return vpiUndefined;
}

int32_t Sim::VpiHost::netTypeOf(NetType t) {
  switch (t) {
    case NetType::Wire: return vpiWire;
    case NetType::Tri: return vpiTri;
    case NetType::Tri0: return vpiTri0;
    case NetType::Tri1: return vpiTri1;
    case NetType::Wand: return vpiWand;
    case NetType::Triand: return vpiTriAnd;
    case NetType::Wor: return vpiWor;
    case NetType::Trior: return vpiTriOr;
    case NetType::Trireg: return vpiTriReg;
    case NetType::Supply0: return vpiSupply0;
    case NetType::Supply1: return vpiSupply1;
    case NetType::Uwire: return vpiUwire;
    default: return vpiWire;
  }
}

Sim::VpiHost::Defaults Sim::VpiHost::defaultsAt(const Scope& scope) const {
  Defaults r;
  const uint32_t tok = s.ast.firstToken(NodeId(scope.defNode));
  for (const TokenStream::Mark& m : s.ts.marks) {
    if (m.token > tok) break;
    if (m.kind == TokenStream::Mark::Celldefine) r.cell = true;
    if (m.kind == TokenStream::Mark::EndCelldefine || m.kind == TokenStream::Mark::Resetall) r.cell = false;
  }
  switch (s.ts.defaultNettype(tok)) {
    case TK::Identifier: r.netType = vpiNone; break;
    case TK::KwTri: r.netType = vpiTri; break;
    case TK::KwTri0: r.netType = vpiTri0; break;
    case TK::KwTri1: r.netType = vpiTri1; break;
    case TK::KwWand: r.netType = vpiWand; break;
    case TK::KwTriand: r.netType = vpiTriAnd; break;
    case TK::KwWor: r.netType = vpiWor; break;
    case TK::KwTrior: r.netType = vpiTriOr; break;
    case TK::KwTrireg: r.netType = vpiTriReg; break;
    case TK::KwUwire: r.netType = vpiUwire; break;
    default: break;
  }
  return r;
}

int32_t Sim::VpiHost::dirOf(PortDir d) {
  switch (d) {
    case PortDir::Input: return vpiInput;
    case PortDir::Output: return vpiOutput;
    case PortDir::Inout: return vpiInout;
    default: return vpiNoDirection;
  }
}

// Whether the declaration of an object has the word `scalared` or `vectored`.
bool Sim::VpiHost::declWord(const Object& ob, TK word) const {
  for (uint32_t t = ob.declTok; t-- > 0;) {
    const TK k = s.tokKind(t);
    if (k == word) return true;
    if (k == TK::Semi || k == TK::LParen || k == TK::RParen) return false;
  }
  return false;
}

// Of a net, a variable, a named event, an element or a bit (26.6.6 to 26.6.11).
int32_t Sim::VpiHost::objectProperty(int32_t prop, Obj* o) {
  uint32_t id = static_cast<uint32_t>(o->a);
  const Object& ob = s.objects[id];
  bool bit = o->b != 0;
  bool arr = isArray(o);
  switch (prop) {
    case vpiSize:
      if (arr) return static_cast<int32_t>(ob.count);
      if (bit) return 1;
      if (ob.kind == ObjKind::Real) return 64;
      if (isStringObject(o)) return 8 * static_cast<int32_t>(textOf(o).size());
      if (ob.kind == ObjKind::Event) break;  // 26.6.11: a named event has no size
      return static_cast<int32_t>(ob.width);
    case vpiVector:
      return !bit && !arr && ob.kind != ObjKind::Real && ob.kind != ObjKind::Event && (ob.hasRange || ob.width > 1);
    case vpiScalar:
      return bit || (!arr && ob.kind != ObjKind::Real && ob.kind != ObjKind::Event && !(ob.hasRange || ob.width > 1));
    case vpiSigned: return ob.isSigned || ob.kind == ObjKind::Real;
    case vpiArray: return arr || (o->c != 0 && !bit) ? 1 : 0;
    case vpiIsMemory: return arr && ob.kind == ObjKind::Var && ob.var == VarType::Reg && ob.dims.size() == 1;
    case vpiMultiArray: return ob.dims.size() > 1;
    case vpiNetType:
      if (ob.kind != ObjKind::Net) break;
      return netTypeOf(ob.net);
    case vpiResolvedNetType:  // of the nets that are one (12.3.10)
      if (ob.kind != ObjKind::Net) break;
      return netTypeOf(s.objects[s.rep(id)].net);
    case vpiStrength0:
    case vpiStrength1:  // `wire (strong0, weak1) w = e;`
      if (ob.kind != ObjKind::Net || !ob.initialised) break;
      for (uint32_t i : users().assigns.of(s.rep(id)))
        if (const ContAssign& a = s.assigns[i];
            s.lvals[a.lval].obj == id && s.kind(a.node) != NodeKind::ContinuousAssign)
          return strengthOf(prop == vpiStrength0 ? a.str0 : a.str1);
      break;
    case vpiImplicitDecl: return ob.implicit;
    case vpiExplicitScalared: return declWord(ob, TK::KwScalared);
    case vpiExplicitVectored: return declWord(ob, TK::KwVectored);
    case vpiExpanded:  // a vector's bits are objects of their own unless it is declared vectored (4.3.2)
      if (ob.kind != ObjKind::Net) break;
      return (ob.hasRange || ob.width > 1) && !declWord(ob, TK::KwVectored);
    case vpiAutomatic: return ob.isAuto;
    case vpiDomain: return vpiDiscrete;  // Verilog-AMS 11.6.8, 11.6.10
    case vpiConstantSelect: return 1;
    case vpiChargeStrength:
      if (ob.kind != ObjKind::Net || ob.net != NetType::Trireg) break;
      return ob.chargeStrength == 1 ? vpiSmallCharge : ob.chargeStrength == 4 ? vpiLargeCharge : vpiMediumCharge;
    case vpiNetDeclAssign: return ob.kind == ObjKind::Net && ob.initialised;
    case vpiDirection:
      if (!ob.isPort) break;
      return dirOf(ob.dir);
    case vpiProtected: return 0;
    default: break;
  }
  return undefinedProp(prop, o);
}

// Of a module, a task, a function, a named block or a generate scope.
int32_t Sim::VpiHost::scopeProperty(int32_t prop, Obj* o) {
  uint32_t sc = static_cast<uint32_t>(o->a);
  const Scope& scope = s.scopes[sc];
  switch (prop) {
    case vpiTopModule:
      if (o->type == vpiModule) return scope.parent == 0 || scope.parent == kNone32;
      break;
    case vpiCellInstance:  // `celldefine is in force at the module (19.1)
      if (o->type == vpiModule) return defaultsAt(scope).cell;
      break;
    case vpiProtected: return 0;
    case vpiTimeUnit:
      if (o->type == vpiModule) return scope.timeUnit;
      break;
    case vpiTimePrecision:
      if (o->type == vpiModule) return scope.timePrec;
      break;
    case vpiDefNetType:
      if (o->type == vpiModule) return defaultsAt(scope).netType;
      break;
    case vpiUnconnDrive:
      if (o->type == vpiModule)
        return scope.unconnectedDrive == 1 ? vpiPull0 : scope.unconnectedDrive == 2 ? vpiPull1 : vpiHighZ;
      break;
    case vpiDefDelayMode:
      if (o->type == vpiModule) return vpiDelayModeNone + scope.delayMode;
      break;
    case vpiDefDecayTime:
      if (o->type == vpiModule) return scope.decayTime < 0.0 ? 0 : static_cast<int32_t>(scope.decayTime);
      break;
    case vpiArray:
      if (o->type == vpiModule) return scope.arrayCount != 0;
      if (o->type == vpiGenScope) return genMember(sc);
      break;
    case vpiImplicitDecl:
      if (o->type == vpiGenScope) return scope.unnamedGen;
      break;
    case vpiAutomatic:
      if (o->type == vpiTask || o->type == vpiFunction) return scope.automatic;
      break;
    case vpiFuncType:
      if (o->type == vpiFunction && scope.routine != kNone32) {
        uint32_t res = s.routines[scope.routine].result;
        if (res == kNone32) return vpiSizedFunc;
        const Object& r = s.objects[res];
        if (r.kind == ObjKind::Real) return vpiRealFunc;
        if (r.var == VarType::Integer) return vpiIntFunc;
        if (r.var == VarType::Time) return vpiTimeFunc;
        return r.isSigned ? vpiSizedSignedFunc : vpiSizedFunc;
      }
      break;
    case vpiSize:
      if (o->type == vpiFunction && scope.routine != kNone32 && s.routines[scope.routine].result != kNone32)
        return static_cast<int32_t>(s.objects[s.routines[scope.routine].result].width);
      break;
    case vpiSigned:  // 26.6.18: a function's result is signed or not
      if (o->type == vpiFunction && scope.routine != kNone32 && s.routines[scope.routine].result != kNone32) {
        const Object& r = s.objects[s.routines[scope.routine].result];
        return r.kind == ObjKind::Real || r.isSigned || r.var == VarType::Integer;
      }
      break;
    default: break;
  }
  return undefinedProp(prop, o);
}

// Of an expression (26.6.25, 26.6.26).
int32_t Sim::VpiHost::exprProperty(int32_t prop, Obj* o) {
  const Expr& x = s.exprs[o->a];
  switch (prop) {
    case vpiConstantSelect:  // 26.6.25, 26.6.26
      if (x.op == EOp::BitSel || x.op == EOp::IdxPartSel) return s.isConstExpr(x.b);
      if (x.op == EOp::PartSel) return 1;
      if (x.op == EOp::ReadElem) {
        for (uint32_t i = 0; i < s.extra[x.b]; ++i)
          if (!s.isConstExpr(s.extra[x.b + 1 + i])) return 0;
        return 1;
      }
      break;
    case vpiSize: return x.isReal() ? 64 : static_cast<int32_t>(x.width);
    case vpiSigned: return x.isSigned() || x.isReal();
    case vpiConstType:
      if (o->type != vpiConstant) break;
      return constType(o->a);
    case vpiOpType:
      if (o->type != vpiOperation) break;
      return opType(x.op);
    case vpiIndexedPartSelectType:  // 26.6.25: +: or -:
      if (x.op == EOp::IdxPartSel && x.node) {
        for (uint32_t t = s.ast.firstToken(NodeId(x.node)); t <= s.ast.lastToken(NodeId(x.node)); ++t) {
          std::string_view tx = s.tokText(t);
          if (tx == "+:") return vpiPosIndexed;
          if (tx == "-:") return vpiNegIndexed;
        }
      }
      break;
    case vpiFuncType:
      if (o->type == vpiFuncCall) {  // as the function declares its result (26.6.18)
        uint32_t res = s.routines[x.a].result;
        if (res != kNone32) {
          const Object& r = s.objects[res];
          if (r.kind == ObjKind::Real) return vpiRealFunc;
          if (r.kind == ObjKind::Var && r.var == VarType::Integer) return vpiIntFunc;
          if (r.kind == ObjKind::Var && r.var == VarType::Time) return vpiTimeFunc;
        }
        return x.isReal() ? vpiRealFunc : x.isSigned() ? vpiSizedSignedFunc : vpiSizedFunc;
      }
      break;
    default: break;
  }
  return undefinedProp(prop, o);
}

int32_t Sim::VpiHost::get(int32_t prop, Obj* o) {
  if (o->type == vpiFrame) {
    if (prop == vpiValid) return frameValid(o) ? vpiValidTrue : vpiValidFalse;
    if (prop == vpiActive) return frames_[o->a] == activeFrame();
    return undefinedProp(prop, o);
  }
  if (o->type == vpiAttribute) {
    if (prop == vpiDefAttribute) return static_cast<int32_t>(o->b & 1);
    if (prop == vpiLineNo) {
      std::string file;
      int32_t line = 0;
      where(s.ast.mainToken(NodeId(static_cast<uint32_t>(o->a))), file, line);
      return line;
    }
    return undefinedProp(prop, o);
  }
  if (int32_t r = 0; passGet(prop, o, r)) return r;
  if (int32_t r = 0; udpGet(prop, o, r)) return r;
  if (int32_t r = 0; evSelGet(prop, o, r)) return r;
  if (int32_t r = 0; specifyGet(prop, o, r)) return r;
  if (o->type == vpiSysTaskCall && isStmt(o) && prop == vpiUserDefn) return 0;  // a built-in system task enable
  if (prop == vpiLineNo && isObject(o) && s.objects[o->a].implicit) return 0;   // 26.6.6 g
  if (prop == vpiLineNo || (prop == vpiDefLineNo && o->type == vpiModule)) {
    uint32_t tok = prop == vpiDefLineNo ? s.ast.mainToken(NodeId(s.scopes[o->a].defNode)) : tokenOf(o);
    if (!tok) {
      return undefinedProp(prop, o);
    }
    std::string f;
    int32_t line = 0;
    where(tok, f, line);
    return line;
  }
  if (isStmt(o)) {
    NodeKind k = o->c == kStmt ? s.kind(static_cast<uint32_t>(o->a)) : NodeKind::AlwaysBlock;
    if (prop == vpiBlocking && o->type == vpiAssignment) return k == NodeKind::Assign;
    if (prop == vpiCaseType && o->type == vpiCase) {
      std::string_view kw = s.tokText(s.ast.mainToken(NodeId(o->a)));
      return kw == "casex" ? vpiCaseX : kw == "casez" ? vpiCaseZ : vpiCaseExact;
    }
    return undefinedProp(prop, o);
  }
  if (isObject(o)) return objectProperty(prop, o);
  if (isScopeType(o->type)) return scopeProperty(prop, o);
  switch (o->type) {
    case vpiModuleArray:
      if (prop == vpiSize) return static_cast<int32_t>(arrayElements(static_cast<uint32_t>(o->a)).size());
      break;
    case vpiGenScopeArray:
      if (prop == vpiSize) return static_cast<int32_t>(genElements(static_cast<uint32_t>(o->a)).size());
      break;
    case vpiParameter:
    case vpiSpecParam: {
      const Param& p = s.params[o->a];
      switch (prop) {
        case vpiSize: return p.isReal ? 64 : static_cast<int32_t>(p.value.width());
        case vpiSigned: return p.isSigned || p.isReal;
        case vpiLocalParam: return p.isLocal;
        case vpiConstType: return p.isReal ? vpiRealConst : p.isString ? vpiStringConst : vpiBinaryConst;
        default: break;
      }
      break;
    }
    case vpiParamAssign:
      if (prop == vpiConnByName) return s.params[o->a].source == elab::Param::Named;
      break;
    case vpiPort: {
      uint32_t sc = static_cast<uint32_t>(o->a);
      const PortInfo& p = s.modulePorts[sc][o->b];
      switch (prop) {
        case vpiPortIndex: return static_cast<int32_t>(o->b);
        case vpiDirection: return portDirection(sc, static_cast<uint32_t>(o->b));
        case vpiSize: return static_cast<int32_t>(portWidth(sc, static_cast<uint32_t>(o->b)));  // 0: a null port
        case vpiScalar: return portWidth(sc, static_cast<uint32_t>(o->b)) == 1;  // 26.6.5 c: of the port alone
        case vpiVector: return portWidth(sc, static_cast<uint32_t>(o->b)) > 1;
        case vpiConnByName: {
          // TRUE when the instance connects its ports by name (`.a(bus)`).
          if (!s.scopes[sc].instNode) return 0;
          for (uint32_t c : s.ast.list(NodeId(s.scopes[sc].instNode)))
            if (s.kind(c) == NodeKind::PortConn) return 1;
          return 0;
        }
        case vpiExplicitName: return s.kind(p.node) == NodeKind::NamedPort;
        default: break;
      }
      break;
    }
    case vpiPortBit:  // 26.6.5: the properties of its port, but for what makes it a bit
      if (prop == vpiSize || prop == vpiScalar) return 1;
      if (prop == vpiVector) return 0;
      return get(prop, make(vpiPort, o->a, o->b));
    case vpiGate:
    case vpiSwitch:
    case vpiUdp: {
      const Gate& g = s.gates[o->a];
      switch (prop) {
        case vpiPrimType: return g.kind == GateKind::Udp && !s.udps[g.udp].sequential ? vpiCombPrim : primType(g);
        case vpiSize: return static_cast<int32_t>(g.inputs.size());  // 26.6.13 detail 1: the number of inputs
        case vpiStrength0: return strengthOf(g.str0);
        case vpiStrength1: return strengthOf(g.str1);
        case vpiArray: return 0;
        default: break;
      }
      break;
    }
    case vpiPrimTerm: {
      const Gate& g = s.gates[o->a];
      uint32_t t = static_cast<uint32_t>(o->b - 1);
      if (prop == vpiTermIndex) return static_cast<int32_t>(t);
      if (prop == vpiDirection) return t < g.outputs.size() ? vpiOutput : vpiInput;
      if (prop == vpiSize) return 1;
      break;
    }
    case vpiContAssign: {
      const ContAssign& a = s.assigns[o->a];
      if (prop == vpiNetDeclAssign) return s.kind(a.node) != NodeKind::ContinuousAssign;
      if (prop == vpiStrength0) return strengthOf(a.str0);
      if (prop == vpiStrength1) return strengthOf(a.str1);
      if (prop == vpiSize) return static_cast<int32_t>(s.lvals[a.lval].width);
      break;
    }
    case vpiContAssignBit:
      if (prop == vpiOffset) return static_cast<int32_t>(o->b - 1);
      if (prop == vpiSize) return 1;
      return get(prop, make(vpiContAssign, o->a));
    case vpiSysTaskCall:
    case vpiSysFuncCall: {
      if (o->c == kBuiltinCall) {
        if (prop == vpiSize) return static_cast<int32_t>(s.exprs[o->a].width);
        if (prop == vpiUserDefn) return 0;
        break;
      }
      const Site& st = sites[o->a];
      const vpi::Systf& f = V().systfs()[st.systf];
      switch (prop) {
        case vpiUserDefn: return 1;
        case vpiSysFuncType:
          if (o->type == vpiSysFuncCall) return f.funcType();
          break;
        case vpiSize:
          if (o->type == vpiSysFuncCall)
            return f.funcType() == vpiRealFunc ? 64 : static_cast<int32_t>(s.exprs[st.expr].width);
          break;
        default: break;
      }
      break;
    }
    case vpiSchedEvent:
      if (prop == vpiScheduled) return livePut(o->a, static_cast<uint32_t>(o->b)) != nullptr;
      break;
    case vpiModPath:
      if (prop == vpiPathType) return vpiPathFull;
      if (prop == vpiModPathHasIfNone) return s.paths[o->a].ifnone;
      break;
    case vpiTchk:
      if (prop == vpiTchkType) return tchkType(s.timingChecks[o->a]);
      break;
    case vpiRange:
      if (prop == vpiSize) return static_cast<int32_t>(s.objects[o->a].dims[o->b - 1].size());
      break;
    default: break;
  }
  if (isExprHandle(o)) return exprProperty(prop, o);
  if (o->type == vpiOperation && (o->c == kArrayPorts || o->c == kTargetConcat || o->c == kDelays ||
                                  o->c == kPathDelays || o->c == kCheckLimits)) {
    if (prop == vpiOpType) return o->c == kTargetConcat ? vpiConcatOp : vpiListOp;
  }
  if (o->type == vpiOperation && (o->c == kEdge || o->c == kEventOr)) {
    if (prop == vpiOpType) {
      if (o->c == kEventOr) return vpiEventOrOp;
      return s.tokText(s.ast.mainToken(NodeId(o->a))) == "posedge" ? vpiPosedgeOp : vpiNegedgeOp;
    }
    if (prop == vpiSize) return 1;
  }
  return undefinedProp(prop, o);
}

int32_t Sim::VpiHost::strengthOf(uint8_t st) {
  static const int32_t map[] = {vpiHiZ,         vpiSmallCharge, vpiMediumCharge, vpiWeakDrive,
                                vpiLargeCharge, vpiPullDrive,   vpiStrongDrive,  vpiSupplyDrive};
  return st < 8 ? map[st] : vpiStrongDrive;
}

int32_t Sim::VpiHost::constType(uint64_t e) const {
  const Expr& x = s.exprs[e];
  if (x.op == EOp::RealConst || x.isReal()) return vpiRealConst;
  if (x.flags & EF_String) return vpiStringConst;
  if (!x.node) return vpiDecConst;
  uint32_t n = s.unwrap(x.node);
  switch (s.kind(n)) {
    case NodeKind::StringLit: return vpiStringConst;
    case NodeKind::RealLit: return vpiRealConst;
    case NodeKind::IntLit: return vpiDecConst;
    case NodeKind::BasedLit:
    case NodeKind::SizedLit: {
      std::string_view t = s.tokText(s.ast.mainToken(NodeId(n)));
      size_t q = t.find('\'');
      char b = q == std::string_view::npos || q + 1 >= t.size() ? 'd' : t[q + 1];
      if (b == 's' || b == 'S') b = q + 2 < t.size() ? t[q + 2] : 'd';
      switch (b) {
        case 'b':
        case 'B': return vpiBinaryConst;
        case 'o':
        case 'O': return vpiOctConst;
        case 'h':
        case 'H': return vpiHexConst;
        default: return vpiDecConst;
      }
    }
    default: return vpiDecConst;
  }
}

int32_t Sim::VpiHost::opType(EOp op) {
  switch (op) {
    case EOp::Neg: return vpiMinusOp;
    case EOp::BitNot: return vpiBitNegOp;
    case EOp::LogNot: return vpiNotOp;
    case EOp::RedAnd: return vpiUnaryAndOp;
    case EOp::RedNand: return vpiUnaryNandOp;
    case EOp::RedOr: return vpiUnaryOrOp;
    case EOp::RedNor: return vpiUnaryNorOp;
    case EOp::RedXor: return vpiUnaryXorOp;
    case EOp::RedXnor: return vpiUnaryXNorOp;
    case EOp::Add: return vpiAddOp;
    case EOp::Sub: return vpiSubOp;
    case EOp::Mul: return vpiMultOp;
    case EOp::Div: return vpiDivOp;
    case EOp::Mod: return vpiModOp;
    case EOp::Pow: return vpiPowerOp;
    case EOp::BitAnd: return vpiBitAndOp;
    case EOp::BitOr: return vpiBitOrOp;
    case EOp::BitXor: return vpiBitXorOp;
    case EOp::BitXnor: return vpiBitXnorOp;
    case EOp::LogAnd: return vpiLogAndOp;
    case EOp::LogOr: return vpiLogOrOp;
    case EOp::Lt: return vpiLtOp;
    case EOp::Le: return vpiLeOp;
    case EOp::Gt: return vpiGtOp;
    case EOp::Ge: return vpiGeOp;
    case EOp::Eq: return vpiEqOp;
    case EOp::Ne: return vpiNeqOp;
    case EOp::CaseEq: return vpiCaseEqOp;
    case EOp::CaseNe: return vpiCaseNeqOp;
    case EOp::Shl: return vpiLShiftOp;
    case EOp::Shr: return vpiRShiftOp;
    case EOp::AShl: return vpiArithLShiftOp;
    case EOp::AShr: return vpiArithRShiftOp;
    case EOp::Cond: return vpiConditionOp;
    case EOp::Concat: return vpiConcatOp;
    case EOp::Repl: return vpiMultiConcatOp;
    case EOp::Empty: return vpiNullOp;
    default: return vpiNullOp;
  }
}

bool Sim::VpiHost::getStr(int32_t prop, Obj* o, std::string& out) {
  if (isUdpObj(o)) return udpStr(prop, o, out) && !V().hasError();
  if (isEvSel(o)) {
    std::string text = sourceText(static_cast<uint32_t>(o->a));
    if (prop == vpiName) return out = text, true;
    if (prop == vpiFullName) return out = scopeFull(static_cast<uint32_t>(o->b)) + "." + text, true;
    if (prop == vpiDecompile) return out = text, true;
    return fail("VPI-PROP", "vpi_get_str: an event select has no string property " + std::to_string(prop));
  }
  if (o->type == vpiAttribute) {
    if (prop == vpiName)
      return out = std::string(s.tokText(s.ast.mainToken(NodeId(static_cast<uint32_t>(o->a))))), true;
    if (prop == vpiFile) {
      int32_t line = 0;
      where(s.ast.mainToken(NodeId(static_cast<uint32_t>(o->a))), out, line);
      return true;
    }
    return fail("VPI-PROP", "vpi_get_str: an attribute has no string property " + std::to_string(prop));
  }
  if (o->type == vpiIODecl && (prop == vpiName || prop == vpiFullName)) {
    uint32_t id = o->c == kModIo ? static_cast<uint32_t>(o->b) : routineOf(static_cast<uint32_t>(o->a))->ports[o->b];
    out = prop == vpiName ? objName(id) : scopeFull(static_cast<uint32_t>(o->a)) + "." + objName(id);
    return true;
  }
  if (prop == vpiFile || prop == vpiDefFile) {
    uint32_t tok = 0;
    if (prop == vpiDefFile && o->type == vpiModule)
      tok = s.ast.mainToken(NodeId(s.scopes[o->a].defNode));
    else
      tok = tokenOf(o);
    if (!tok) return fail("VPI-PROP", "vpi_get_str: this object has no source position");
    int32_t line;
    where(tok, out, line);
    return true;
  }
  if (isSyntax(o)) {
    if (prop == vpiDecompile) {
      const uint32_t n = static_cast<uint32_t>(o->a);
      out = s.kind(n) == NodeKind::TaskEnable ? decompile(s.ast.lhs(NodeId(n))) : sourceText(n);  // 26.6.19 g
      return true;
    }
    if (prop == vpiName && (o->type == vpiTaskCall || o->type == vpiSysTaskCall)) {
      out = std::string(s.tokText(s.ast.mainToken(NodeId(s.ast.lhs(NodeId(o->a))))));
      return true;
    }
    return fail("VPI-PROP", "vpi_get_str: a statement has no string property " + std::to_string(prop));
  }
  if (isObjType(o->type) && isExprHandle(o)) return exprStr(prop, o, out);
  if (isObjType(o->type)) {
    uint32_t id = static_cast<uint32_t>(o->a);
    const Object& ob = s.objects[id];
    std::string name = objName(id);
    if (o->c) name += elemSuffix(id, static_cast<uint32_t>(o->c - 1));
    if (o->b) {
      int64_t off = static_cast<int64_t>(o->b) - 1;
      int64_t idx = ob.range.left >= ob.range.right ? ob.range.right + off : ob.range.right - off;
      name += "[" + std::to_string(idx) + "]";
    }
    switch (prop) {
      case vpiName: out = name; return true;
      case vpiFullName: out = scopeFull(ob.scope) + "." + name; return true;
      default: return fail("VPI-PROP", "vpi_get_str: no string property " + std::to_string(prop));
    }
  }
  if (isScopeType(o->type)) {
    uint32_t sc = static_cast<uint32_t>(o->a);
    switch (prop) {
      case vpiName: out = scopeName(sc); return true;
      case vpiFullName: out = scopeFull(sc); return true;
      case vpiDefName:
        if (o->type != vpiModule) break;
        out = std::string(s.symText(s.scopes[sc].moduleName));
        return true;
      case vpiLibrary:
        if (o->type != vpiModule) break;
        out = s.scopes[sc].library.v ? std::string(s.symText(s.scopes[sc].library)) : "work";
        return true;
      case vpiCell:
        if (o->type != vpiModule) break;
        out = std::string(s.symText(s.scopes[sc].moduleName));
        return true;
      case vpiConfig:
        if (o->type != vpiModule) break;
        if (s.scopes[sc].configName.v) return out = std::string(s.symText(s.scopes[sc].configName)), true;
        return fail("VPI-PROP", "vpi_get_str: no configuration binds this module");
      default: break;
    }
    return fail("VPI-PROP", "vpi_get_str: a scope has no string property " + std::to_string(prop));
  }
  switch (o->type) {
    case vpiGenScopeArray: {
      std::string n = genBase(static_cast<uint32_t>(o->a));
      uint32_t p = s.scopes[o->a].parent;
      if (prop == vpiName) return out = n, true;
      if (prop == vpiFullName) return out = s.scopes[p].path + "." + n, true;
      break;
    }
    case vpiModuleArray: {
      std::string n(s.symText(s.scopes[o->a].name));
      n = n.substr(0, n.find('['));
      uint32_t p = s.scopes[o->a].parent;
      if (prop == vpiName) return out = n, true;
      if (prop == vpiFullName) return out = (p == 0 || p == kNone32 ? n : s.scopes[p].path + "." + n), true;
      if (prop == vpiDefName) return out = std::string(s.symText(s.scopes[o->a].moduleName)), true;
      break;
    }
    case vpiParameter:
    case vpiSpecParam:
      if (prop == vpiName) return out = std::string(s.symText(s.params[o->a].name)), true;
      if (prop == vpiFullName) return out = paramFull(static_cast<uint32_t>(o->a)), true;
      break;
    case vpiPort:
    case vpiPortBit: {
      const PortInfo& p = s.modulePorts[static_cast<uint32_t>(o->a)][o->b];
      std::string n = p.name.v ? std::string(s.symText(p.name)) : p.obj != kNone32 ? objName(p.obj) : "";
      if (o->type == vpiPortBit)
        return fail("VPI-PROP", "vpi_get_str: a port bit has no name (IEEE 1364-2005 26.6.5 d)");
      if (prop == vpiName) {
        if (n.empty()) return fail("VPI-PROP", "vpi_get_str: the port has no name");
        return out = n, true;
      }
      if (prop == vpiFullName) return out = s.scopes[o->a].path + "." + n, true;
      break;
    }
    case vpiGateArray:
    case vpiSwitchArray:
    case vpiUdpArray:
    case vpiGate:
    case vpiSwitch:
    case vpiUdp: {
      if (prop == vpiName || prop == vpiFullName) {
        std::string n = primName(o);
        if (n.empty()) return fail("VPI-PROP", "vpi_get_str: the primitive instance has no name");
        out = prop == vpiName ? n : s.scopes[primScope(isPrimArray(o->type) ? firstPrim(o) : o)].path + "." + n;
        return true;
      }
      if (prop == vpiDefName && (o->type == vpiSwitchArray || o->type == vpiSwitch) && o->b) {
        const char* n = vpi::typeConstantName(vpiPrimType, passType(o));  // vpiTranif1Prim -> tranif1
        out = n ? std::string(n + 3, std::strlen(n) - 7) : "tran";
        out[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[0])));
        return true;
      }
      const Gate& g = s.gates[o->a];
      if (prop == vpiDefName) {
        if (g.kind == GateKind::Udp)
          out = std::string(s.symText(s.udps[g.udp].name));
        else {
          static const char* names[] = {"and",     "nand",     "or",       "nor",    "xor",      "xnor",  "buf",
                                        "not",     "bufif0",   "bufif1",   "notif0", "notif1",   "nmos",  "pmos",
                                        "rnmos",   "rpmos",    "cmos",     "rcmos",  "tran",     "rtran", "tranif0",
                                        "tranif1", "rtranif0", "rtranif1", "pullup", "pulldown", "udp"};
          out = names[static_cast<int>(g.kind)];
        }
        return true;
      }
      break;
    }
    case vpiSysTaskCall:
    case vpiSysFuncCall:
      if (prop == vpiDecompile) {  // 26.6.19 g
        out = decompile(o->c == kBuiltinCall ? s.exprs[o->a].node : sites[o->a].node);
        return true;
      }
      if (prop == vpiName) {
        if (o->c == kBuiltinCall)
          out = std::string(s.tokText(s.ast.mainToken(NodeId(s.exprs[o->a].node))));
        else
          out = V().systfs()[sites[o->a].systf].name;
        return true;
      }
      break;
    default: break;
  }
  if (isExprHandle(o) || o->type == vpiOperation) return exprStr(prop, o, out);
  return fail("VPI-PROP", "vpi_get_str: no string property " + std::to_string(prop) + " here");
}

double Sim::VpiHost::getReal(int32_t prop, Obj* o) {
  (void)o;
  V().error(vpiError, "VPI-PROP", "vpi_get_real: no real property " + std::to_string(prop) + " in a digital run");
  return vpiUndefined;
}

}  // namespace vams::dig
