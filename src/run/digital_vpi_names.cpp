// The digital VPI host (digital_vpi.h). What a handle is and what it is called: its type, its name, where it is
// written, the object of a hierarchical name (IEEE 1364-2005 27.15 to 27.19), elements by index, and the activation
// frames of automatic tasks and functions (26.6.20).
#include "digital_vpi.h"

namespace vams::dig {

int32_t Sim::VpiHost::objType(uint32_t id) const {
  const Object& o = s.objects[id];
  bool arr = !o.dims.empty();
  switch (o.kind) {
    case ObjKind::Net: return arr ? vpiNetArray : vpiNet;
    case ObjKind::Event: return arr ? vpiNamedEventArray : vpiNamedEvent;
    case ObjKind::Real: return vpiRealVar;
    case ObjKind::Var:
      switch (o.var) {
        case VarType::Reg: return arr ? vpiRegArray : vpiReg;
        case VarType::Integer: return vpiIntegerVar;
        case VarType::Time: return vpiTimeVar;
        case VarType::String: return vpiStringVar;
        default: return vpiRealVar;
      }
  }
  return vpiReg;
}

int32_t Sim::VpiHost::elemType(uint32_t id) const {
  const Object& o = s.objects[id];
  if (o.kind == ObjKind::Net) return vpiNet;
  if (o.kind == ObjKind::Event) return vpiNamedEvent;
  if (o.kind == ObjKind::Var && o.var == VarType::Reg) return vpiReg;
  return vpiVarSelect;
}

std::string Sim::VpiHost::textOf(const Obj* o) {
  uint64_t id = 0;
  return lv::toUint64(s.objVal(s.rep(static_cast<uint32_t>(o->a)), o->c ? o->c - 1 : 0), id)
             ? s.stringOf(static_cast<uint32_t>(id))
             : std::string();
}

int32_t Sim::VpiHost::scopeType(uint32_t sc) const {
  switch (s.scopes[sc].kind) {
    case ScopeKind::Module: return vpiModule;
    case ScopeKind::Block: return vpiNamedBegin;
    case ScopeKind::Fork: return vpiNamedFork;
    case ScopeKind::Task: return vpiTask;
    case ScopeKind::Function: return vpiFunction;
    case ScopeKind::GenBlock: return vpiGenScope;
    default: return vpiModule;
  }
}

std::string Sim::VpiHost::elemSuffix(uint32_t id, uint32_t elem) const {
  const Object& o = s.objects[id];
  std::string r;
  uint32_t rest = elem;
  std::vector<int64_t> idx(o.dims.size());
  for (size_t d = o.dims.size(); d-- > 0;) {
    uint32_t n = o.dims[d].size();
    uint32_t pos = rest % n;  // counted from the left bound
    rest /= n;
    idx[d] = o.dims[d].left <= o.dims[d].right ? o.dims[d].left + pos : o.dims[d].left - pos;
  }
  for (int64_t i : idx) r += "[" + std::to_string(i) + "]";
  return r;
}

// The flat element of `index` along the first dimension (and only one dimension).
bool Sim::VpiHost::elemOf(uint32_t id, std::span<const int64_t> index, uint32_t& elem) const {
  const Object& o = s.objects[id];
  if (index.size() != o.dims.size() || o.dims.empty()) return false;
  uint32_t e = 0;
  for (size_t d = 0; d < o.dims.size(); ++d) {
    const Dim& dim = o.dims[d];
    int64_t lo = std::min(dim.left, dim.right), hi = std::max(dim.left, dim.right);
    if (index[d] < lo || index[d] > hi) return false;
    uint32_t pos = static_cast<uint32_t>(dim.left <= dim.right ? index[d] - dim.left : dim.left - index[d]);
    e = e * dim.size() + pos;
  }
  elem = e;
  return true;
}

// Source position of a token.
void Sim::VpiHost::where(uint32_t tok, std::string& file, int32_t& line) const {
  SourceLoc loc = s.sm.spelling(s.ts.loc(tok));
  // Protected text has no position of its own (IEEE 1364-2005 clause 28): its envelope's.
  if (SourceLoc env = s.sm.protectedEnvelope(s.ts.loc(tok)); env.valid()) loc = s.sm.spelling(env);
  // 26.3.3: as `line directives say.
  auto [name, number] = s.sm.presumed(s.sm.fileOf(loc), s.sm.lineCol(loc).line);
  file = std::string(name);
  line = static_cast<int32_t>(number);
}

uint8_t Sim::VpiHost::protection(Obj* o) {
  if (!s.sm.hasProtectedText()) return 0;
  uint32_t tok = tokenOf(o);
  if (!tok || !s.sm.protectedEnvelope(s.ts.loc(tok)).valid()) return 0;
  uint8_t r = kProtected;
  std::string_view access = s.sm.viewportAccess(s.sm.spelling(s.ts.loc(tok)), s.tokText(tok));
  if (access == "read" || access == "readwrite") r |= kViewRead;
  if (access == "write" || access == "readwrite") r |= kViewWrite;
  return r;
}

uint32_t Sim::VpiHost::tokenOf(Obj* o) const {
  if (o->type == vpiOperation && o->c == kDelays) {  // a delay list: where its first delay is
    const uint32_t* d = std::get<0>(delaysOf(static_cast<uint32_t>(o->b), static_cast<uint32_t>(o->a)));
    return d[0] == kNone32 ? 0 : s.ast.firstToken(NodeId(s.exprs[d[0]].node));
  }
  if (isSyntax(o)) return s.ast.firstToken(NodeId(o->a));
  if (isObject(o)) return s.objects[o->a].declTok;
  if (isScopeType(o->type) || o->type == vpiModuleArray) {
    const Scope& sc = s.scopes[o->a];
    if (sc.instNode) return s.ast.mainToken(NodeId(sc.instNode));
    return sc.defNode ? s.ast.mainToken(NodeId(sc.defNode)) : 0;
  }
  switch (o->type) {
    case vpiParameter:
    case vpiSpecParam: return s.ast.mainToken(NodeId(s.params[o->a].node));
    case vpiPort: return s.ast.mainToken(NodeId(s.modulePorts[static_cast<uint32_t>(o->a)][o->b].node));
    case vpiGateArray:
    case vpiSwitchArray:
    case vpiUdpArray: return s.ast.mainToken(NodeId(o->b ? s.switches[o->a].node : s.gates[o->a].node));
    case vpiPrimTerm:
    case vpiGate:
    case vpiSwitch:
    case vpiUdp: return s.ast.mainToken(NodeId(primNode(o)));
    case vpiContAssign: return s.ast.mainToken(NodeId(s.assigns[o->a].node));
    case vpiInitial:
    case vpiAlways: return s.ast.mainToken(NodeId(s.design.items[o->a].node));
    case vpiSysTaskCall: return s.ast.mainToken(NodeId(sites[o->a].node));
    case vpiSysFuncCall: return s.ast.mainToken(NodeId(isExprHandle(o) ? s.exprs[o->a].node : sites[o->a].node));
    default: return isExprHandle(o) && s.exprs[o->a].node ? s.ast.mainToken(NodeId(s.exprs[o->a].node)) : 0;
  }
}

// Lookup by name (27.15)
Obj* Sim::VpiHost::member(uint32_t sc, const std::string& name) {
  // An array element or a bit: name[i]...
  std::string base = name;
  std::vector<int64_t> index;
  while (!base.empty() && base.back() == ']') {
    size_t open = base.rfind('[');
    if (open == std::string::npos) break;
    std::string num = base.substr(open + 1, base.size() - open - 2);
    char* end = nullptr;
    long long v = std::strtoll(num.c_str(), &end, 10);
    if (num.empty() || !end || *end) break;
    index.insert(index.begin(), v);
    base = base.substr(0, open);
  }
  // A scope named with its index (`arr[1]`, a generate block `g[2]`) comes first.
  const Scope& scope = s.scopes[sc];
  if (auto it = scope.names.find(s.strings.intern(name).v); it != scope.names.end() && it->second.kind == Entity::Scope)
    if (const uint32_t c = it->second.id; !(s.hideUnnamedGen && s.scopes[c].unnamedGen)) return scopeHandle(c);
  if (index.empty() &&
      scope.names.find(s.strings.intern(base).v) == scope.names.end()) {  // an array of instances by its name
    for (uint32_t c : scope.children) {
      const Scope& child = s.scopes[c];
      if (child.kind != ScopeKind::Module || !child.arrayCount || child.arrayPos != 0) continue;
      const std::string_view element = s.symText(child.name);
      if (element.substr(0, element.find('[')) == name) return make(vpiModuleArray, c);
    }
  }
  Symbol sym = s.strings.intern(base);
  // A port of a module comes before the net of the same name (VerA 0.23: `top.u.a` is the port).
  if (index.empty() && s.scopes[sc].kind == ScopeKind::Module)
    if (auto pit = s.modulePorts.find(sc); pit != s.modulePorts.end())
      for (size_t i = 0; i < pit->second.size(); ++i)
        if (pit->second[i].name.v && pit->second[i].name.v == sym.v) return make(vpiPort, sc, i);
  auto it = s.scopes[sc].names.find(sym.v);
  if (it == s.scopes[sc].names.end() ||
      it->second.kind == Entity::Primitive) {  // a primitive instance, an array of them, one of its elements
    std::vector<Obj*> prims;
    iterateScope(vpiPrimitive, sc, prims);
    for (Obj* p : prims) {
      if (primName(p) == name) return p;
      if (Obj* a = index.empty() ? arrayOfPrim(p) : nullptr; a && primName(a) == name) return a;
    }
    return nullptr;
  }
  const Entity& e = it->second;
  switch (e.kind) {
    case Entity::Object: {
      uint32_t id = e.id;
      const Object& o = s.objects[id];
      if (index.empty()) return objHandle(id);
      size_t nd = o.dims.size();
      if (index.size() < nd) return nullptr;
      uint32_t elem = 0;
      if (nd && !elemOf(id, std::span<const int64_t>(index.data(), nd), elem)) return nullptr;
      if (index.size() == nd) return elemHandle(id, elem);
      if (index.size() != nd + 1 || o.kind == ObjKind::Real || o.kind == ObjKind::Event) return nullptr;
      int64_t off = o.range.offset(index[nd]);
      if (off < 0) return nullptr;
      return make(o.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, id, static_cast<uint64_t>(off) + 1,
                  nd ? elem + 1 : 0);
    }
    case Entity::Param:
      if (!index.empty()) return nullptr;
      return make(s.params[e.id].specparam ? vpiSpecParam : vpiParameter, e.id);
    case Entity::Scope: return index.empty() ? scopeHandle(e.id) : nullptr;
    case Entity::Function:
    case Entity::Task: return index.empty() ? scopeHandle(s.routines[e.id].scope) : nullptr;
    default: return nullptr;
  }
}

// A full path from the top: the longest prefix that is a scope, then a member.
Obj* Sim::VpiHost::byPath(const std::string& path) {
  if (uint32_t sc = s.design.findScope(path); sc != kNone32) {
    if (!(s.hideUnnamedGen && s.scopes[sc].unnamedGen)) return scopeHandle(sc);
  }
  // Split at the last dot outside brackets and escaped names.
  size_t dot = std::string::npos;
  int depth = 0;
  for (size_t i = 0; i < path.size(); ++i) {
    if (path[i] == '\\') {
      while (i < path.size() && path[i] != ' ') ++i;
      continue;
    }
    if (path[i] == '[')
      ++depth;
    else if (path[i] == ']')
      --depth;
    else if (path[i] == '.' && depth == 0)
      dot = i;
  }
  if (dot == std::string::npos) {
    for (uint32_t t : s.topScopes)
      if (s.symText(s.scopes[t].name) == path) return scopeHandle(t);
    return nullptr;
  }
  uint32_t sc = s.design.findScope(path.substr(0, dot));
  if (sc == kNone32) return nullptr;
  return member(sc, path.substr(dot + 1));
}

Obj* Sim::VpiHost::frameHandle(const std::shared_ptr<dig::Frame>& frame) {
  for (size_t i = 0; i < frames_.size(); ++i)
    if (frames_[i] == frame) return make(vpiFrame, i);
  frames_.push_back(frame);
  return make(vpiFrame, frames_.size() - 1);
}

// The activation that is executing: the newest of its thread, unless that has gone on into a static routine.
std::shared_ptr<dig::Frame> Sim::VpiHost::activeFrame() const {
  const auto* list = runningFrames();
  if (!list || list->empty()) return nullptr;
  return inScope(callStack.empty() ? s.curScope : sites[callStack.back()].scope,
                 s.routines[list->back()->routine].scope)
             ? list->back()
             : nullptr;
}

bool Sim::VpiHost::inScope(uint32_t sc, uint32_t outer) const {
  while (sc != outer && sc != kNone32 && s.scopes[sc].kind != ScopeKind::Module) sc = s.scopes[sc].parent;
  return sc == outer;
}

bool Sim::VpiHost::frameValid(const Obj* o) {
  bool found = false;
  eachFrame([&](const std::shared_ptr<dig::Frame>& f) { found = found || f == frames_[o->a]; });
  return found;
}

Obj* Sim::VpiHost::ofFrame(Obj* frame, Obj* o) {
  if (!o || o->frame || !isObject(o)) return o;
  const Object& ob = s.objects[o->a];
  return ob.isAuto && inScope(ob.scope, frameScope(frame)) ? V().makeIn(frame, o) : o;
}

bool Sim::VpiHost::frameFreed(const Obj* o) {
  return o->frame && o->frame->freed &&
         !fail("VPI-HANDLE", "the frame this variable belongs to was freed (IEEE 1364-2005 26.6.20)");
}

Obj* Sim::VpiHost::frameRelation(int32_t type, Obj* o) {
  switch (type) {
    case vpiScope:
    case vpiTaskFunc: return scopeHandle(frameScope(o));
    case vpiModule: return scopeHandle(moduleOf(frameScope(o)));
    case vpiParent:  // the activation it was called from; none: not from an automatic one
      return frames_[o->a]->caller ? frameHandle(frames_[o->a]->caller) : nullptr;
    case vpiStmt:  // the statement being executed is the one that calls the application
      if (frames_[o->a] == activeFrame()) return handle(vpiSysTfCall, nullptr);
      return failObj("VPI-REL", "vpi_handle: only the active frame has a statement (IEEE 1364-2005 26.6.20)");
    default:
      return failObj("VPI-REL",
                     "vpi_handle: a frame has no relationship " + std::to_string(type) + " (IEEE 1364-2005 26.6.20)");
  }
}

Obj* Sim::VpiHost::handleByName(const std::string& name, Obj* scope) {
  if (scope && scope->type == vpiFrame) return ofFrame(scope, handleByName(name, scopeHandle(frameScope(scope))));
  if (!scope) {
    if (Obj* o = byPath(name)) return o;
    return failObj("VPI-NAME", "vpi_handle_by_name: no object is named `" + name + "`");
  }
  if (!isScopeType(scope->type)) return failObj("VPI-ARG", "vpi_handle_by_name: the scope handle is not a scope");
  // 27.19: a name relative to the scope, searched there alone (a name of an enclosing
  // scope is not found); else a full hierarchical name.
  if (Obj* o = byPath(s.scopes[scope->a].path + "." + name)) return o;
  if (name.find('.') != std::string::npos)
    if (Obj* o = byPath(name)) return o;
  return failObj("VPI-NAME",
                 "vpi_handle_by_name: no object is named `" + name + "` from `" + s.scopes[scope->a].path + "`");
}

std::vector<uint32_t> Sim::VpiHost::arrayElements(uint32_t first) const {
  std::vector<uint32_t> r;
  const Scope& f = s.scopes[first];
  for (uint32_t c : s.scopes[f.parent].children)
    if (s.scopes[c].kind == ScopeKind::Module && s.scopes[c].instanceOf == f.instanceOf && s.scopes[c].arrayCount)
      r.push_back(c);
  return r;
}

std::string Sim::VpiHost::genBase(uint32_t sc) const {
  std::string n = scopeName(sc);
  return n.substr(0, n.find('['));
}

std::vector<uint32_t> Sim::VpiHost::genElements(uint32_t member) const {
  std::vector<uint32_t> r;
  std::string base = genBase(member);
  for (uint32_t c : s.scopes[s.scopes[member].parent].children)
    if (genMember(c) && genBase(c) == base) r.push_back(c);
  return r;
}

Obj* Sim::VpiHost::handleByIndex(Obj* o, int32_t index) {
  if (o->frame) return ofFrame(o->frame, handleByIndex(o->ref, index));
  if (isEvSel(o)) return failObj("VPI-INDEX", "vpi_handle_by_index: an event select has no elements");
  int64_t i = index;
  if (isPrimArray(o->type)) {
    for (uint32_t m : primSiblings(firstPrim(o)))
      if (int64_t at = 0; primIndex(memberOf(o, m), at) && at == i) return memberOf(o, m);
    return failObj("VPI-INDEX", "vpi_handle_by_index: the array of primitives has no element " + std::to_string(index));
  }
  if (o->type == vpiModuleArray) {
    for (uint32_t c : arrayElements(static_cast<uint32_t>(o->a)))
      if (s.scopes[c].arrayIndex == i) return scopeHandle(c);
    return failObj("VPI-INDEX", "vpi_handle_by_index: the module array has no element " + std::to_string(index));
  }
  if (isWholeObj(o)) {
    uint32_t id = static_cast<uint32_t>(o->a);
    const Object& ob = s.objects[id];
    if (!ob.dims.empty()) {
      uint32_t elem = 0;
      int64_t idx[1] = {i};
      if (ob.dims.size() != 1 || !elemOf(id, idx, elem))
        return failObj("VPI-INDEX",
                       "vpi_handle_by_index: `" + objName(id) + "` has no element " + std::to_string(index));
      return elemHandle(id, elem);
    }
    if (ob.kind == ObjKind::Real || ob.kind == ObjKind::Event)
      return failObj("VPI-INDEX", "vpi_handle_by_index: a real or an event has no bits");
    int64_t off = ob.range.offset(i);
    if (off < 0) return failObj("VPI-INDEX", "vpi_handle_by_index: no bit " + std::to_string(index));
    return make(ob.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, id, static_cast<uint64_t>(off) + 1, 0);
  }
  if (isObject(o) && o->c && !o->b) {  // a bit of an array element
    uint32_t id = static_cast<uint32_t>(o->a);
    const Object& ob = s.objects[id];
    int64_t off = ob.range.offset(i);
    if (off < 0 || ob.kind == ObjKind::Real)
      return failObj("VPI-INDEX", "vpi_handle_by_index: no bit " + std::to_string(index));
    return make(ob.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, id, static_cast<uint64_t>(off) + 1, o->c);
  }
  if (o->type == vpiPort) {
    const PortInfo& p = s.modulePorts[static_cast<uint32_t>(o->a)][o->b];
    if (p.obj == kNone32) return failObj("VPI-INDEX", "vpi_handle_by_index: this port has no bits by index");
    const Object& ob = s.objects[p.obj];
    int64_t off = ob.range.offset(i);
    if (off < 0) return failObj("VPI-INDEX", "vpi_handle_by_index: no bit " + std::to_string(index));
    return make(vpiPortBit, o->a, o->b, static_cast<uint64_t>(off) + 1);
  }
  if (isScopeType(o->type)) {
    // A generate block array element `name[index]` is reached from its parent by name.
    return failObj("VPI-INDEX", "vpi_handle_by_index: a scope is not indexed");
  }
  return failObj("VPI-INDEX", "vpi_handle_by_index: this object has no elements by index");
}

Obj* Sim::VpiHost::handleByMultiIndex(Obj* o, int32_t n, const int32_t* index) {
  if (o->frame) return ofFrame(o->frame, handleByMultiIndex(o->ref, n, index));
  if (isEvSel(o)) return failObj("VPI-INDEX", "vpi_handle_by_multi_index: an event select has no elements");
  if (!isWholeObj(o)) {
    if (n == 1) return handleByIndex(o, index[0]);
    return failObj("VPI-INDEX", "vpi_handle_by_multi_index: not an array");
  }
  uint32_t id = static_cast<uint32_t>(o->a);
  const Object& ob = s.objects[id];
  std::vector<int64_t> idx(index, index + n);
  size_t nd = ob.dims.size();
  uint32_t elem = 0;
  if (idx.size() < nd || (nd && !elemOf(id, std::span<const int64_t>(idx.data(), nd), elem)))
    return failObj("VPI-INDEX", std::string("vpi_handle_by_multi_index: `") + objName(id) + "` has no " +
                                    (ob.kind == ObjKind::Event ? "event" : "element") + " at these indices");
  if (idx.size() == nd) return elemHandle(id, elem);
  if (idx.size() != nd + 1) return failObj("VPI-INDEX", "vpi_handle_by_multi_index: too many indices");
  int64_t off = ob.range.offset(idx[nd]);
  if (off < 0) return failObj("VPI-INDEX", "vpi_handle_by_multi_index: no such bit");
  return make(ob.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, id, static_cast<uint64_t>(off) + 1, nd ? elem + 1 : 0);
}

}  // namespace vams::dig
