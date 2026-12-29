// The digital simulator as a VPI host (IEEE 1364-2005 clauses 26 and 27; src/vpi/vpi.h).
//
// Handles are vpi::Obj: a type and three numbers.
//   module, named begin/fork, task, function, generate scope   a = scope
//   module array                                               a = the scope of its first element
//   net, reg, integer, time, real, named event (and arrays)    a = declaration
//   ... an element of an array                                  a = declaration, c = element + 1
//   ... a bit (vpiNetBit, vpiRegBit)                            a = declaration, b = bit offset + 1, c = element + 1
//   parameter, specparam                                        a = parameter
//   port                                                        a = module scope, b = port index
//   primitive (gate, UDP instance)                              a = Sim::gates index; vpiPrimTerm: b = terminal + 1
//   continuous assignment                                       a = Sim::assigns index
//   initial, always                                             a = design item
//   expression (constant, operation, part-select, call ...)     a = bound expression, b = its scope
//   system task or function call                                a = call site
//   scheduled event (vpi_put_value with a delay)                a = put
//   module path, timing check                                   a = Sim::paths / timingChecks index
#include <algorithm>
#include <set>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <tuple>
#include <unordered_set>

#include "digital_sim.h"
#include "../vpi/vpi.h"

namespace vams::dig {

using vpi::Obj;
using vpi::Vpi;

namespace {
Vpi& V() { return Vpi::get(); }
bool fail(const std::string& code, const std::string& msg) {
  V().error(vpiError, code, msg);
  return false;
}
Obj* failObj(const std::string& code, const std::string& msg) {
  V().error(vpiError, code, msg);
  return nullptr;
}
}  // namespace

struct Sim::VpiHost final : vpi::Host {
  Sim& s;
  explicit VpiHost(Sim& sim) : s(sim) {}

  // ---- system task and function calls ----
  struct Site {
    uint32_t scope = 0, node = 0, systf = 0;
    uint32_t expr = kNone32;   // a function call: its bound expression
    uint32_t args = 0;         // extra -> [n, argument exprs...]
    Value ret;
    bool compiled = false;
  };
  std::vector<Site> sites;
  std::unordered_map<uint64_t, uint32_t> siteOf;   // (scope, node) -> site
  std::unordered_map<uint32_t, uint32_t> exprSite; // bound expression -> site
  std::vector<uint32_t> callStack;
  bool inCompiletf = false;   // the call on top of callStack is in its compiletf, not active
  // The application's tasks and functions the design calls, numbered as elaboration meets them: the bound tables
  // hold these numbers, so a compiled program's do not hang on the order in which an application registers.
  std::deque<Sim::UserSys> userInfo;
  std::vector<uint32_t> userSystf;                 // ... their indices in Vpi::systfs
  std::set<std::string> unresolved;                // names cbUnresolvedSystf was called for

  // ---- scheduled puts ----
  struct Put {
    uint32_t obj = 0, elem = 0;
    int64_t lo = 0;
    uint32_t width = 0;
    bool isReal = false, live = true, event = false;
    LogicVec value;
    double real = 0.0;
    uint64_t at = 0;
    uint32_t serial = 0;   // which put this is: a slot is used again (its event keeps it, and its handle: b = object << 32 | serial)
  };
  std::vector<Put> puts;
  std::vector<uint32_t> freePuts;
  uint32_t putSerial = 0;
  std::unordered_map<uint64_t, std::vector<uint32_t>> livePuts;   // (object, element) -> the puts on it still to come
  static uint64_t putKey(const Put& p) { return (uint64_t(p.obj) << 32) | p.elem; }
  Put* livePut(uint64_t id, uint32_t serial) { return id < puts.size() && puts[id].live && puts[id].serial == serial ? &puts[id] : nullptr; }
  void endPut(Put& p) {
    const uint32_t id = static_cast<uint32_t>(&p - puts.data());
    p.live = false;
    freePuts.push_back(id);
    auto it = livePuts.find(putKey(p));
    std::erase(it->second, id);
    if (it->second.empty()) livePuts.erase(it);
  }

  // ---- callbacks ----
  struct Watch {
    uint32_t cb;
    Obj* obj;
    Value last;
    bool hasLast = false, hasStrength = false;
    std::vector<uint8_t> strength;   // format vpiStrengthVal: a change of strength alone counts, too (27.33.1)
    std::vector<Value> elems;   // an array: every element as last seen
  };
  std::unordered_map<uint32_t, std::vector<Watch>> watches;   // declaration -> value-change callbacks
  std::unordered_map<uint32_t, std::vector<uint32_t>> eventStmtCbs;   // `->` statement node -> its cbValueChange callbacks
  std::multimap<uint64_t, uint32_t> atStart, readWrite, nbaSynch, atEnd, readOnly;   // due time -> callback
  std::vector<std::pair<uint32_t, uint64_t>> nextTime;   // cbNextSimTime: (callback, time it was registered at)
  bool started = false;   // time 0 has begun
  std::unordered_map<uint32_t, std::vector<uint32_t>> stmtCbs;         // statement node -> cbStmt callbacks
  std::unordered_map<uint32_t, std::vector<uint32_t>> moduleStmtCbs;   // module scope -> cbStmt callbacks of every statement in it
  std::vector<std::pair<uint32_t, uint32_t>> pendingEventStmts;   // about to run: their callbacks come after the event (vpiChanged)
  bool inReadOnly = false, inAtStart = false;

  // ======================================================================================
  // Identity and names
  // ======================================================================================
  Obj* make(int32_t type, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) { return V().make(type, a, b, c); }

  int32_t objType(uint32_t id) const {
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
  int32_t elemType(uint32_t id) const {
    const Object& o = s.objects[id];
    if (o.kind == ObjKind::Net) return vpiNet;
    if (o.kind == ObjKind::Event) return vpiNamedEvent;
    if (o.kind == ObjKind::Var && o.var == VarType::Reg) return vpiReg;
    return vpiVarSelect;
  }
  bool isStringObject(Obj* o) const {
    return (o->type == vpiStringVar || (o->type == vpiVarSelect && !isExprHandle(o))) && s.objects[o->a].kind == ObjKind::Var && s.objects[o->a].var == VarType::String;
  }
  std::string textOf(const Obj* o) {
    uint64_t id = 0;
    return lv::toUint64(s.objVal(s.rep(static_cast<uint32_t>(o->a)), o->c ? o->c - 1 : 0), id) ? s.stringOf(static_cast<uint32_t>(id)) : std::string();
  }
  Obj* objHandle(uint32_t id) { return make(objType(id), id); }
  Obj* elemHandle(uint32_t id, uint32_t elem) { return make(elemType(id), id, 0, elem + 1); }
  int32_t scopeType(uint32_t sc) const {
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
  Obj* scopeHandle(uint32_t sc) { return make(scopeType(sc), sc); }
  bool isObjType(int32_t t) const {
    return t == vpiNet || t == vpiReg || t == vpiIntegerVar || t == vpiTimeVar || t == vpiRealVar || t == vpiStringVar || t == vpiNamedEvent || t == vpiNetArray ||
           t == vpiRegArray || t == vpiNamedEventArray || t == vpiVarSelect || t == vpiMemoryWord || t == vpiNetBit || t == vpiRegBit;
  }
  bool isScopeType(int32_t t) const {
    return t == vpiModule || t == vpiNamedBegin || t == vpiNamedFork || t == vpiTask || t == vpiFunction || t == vpiGenScope;
  }
  // A declared object, an element or a bit of one (a = declaration), not an expression of such a type.
  bool isObject(const Obj* o) const { return isObjType(o->type) && !isExprHandle(o) && !isEvSel(o); }
  bool isWholeObj(const Obj* o) const { return isObject(o) && o->c == 0 && o->b == 0; }
  bool isArray(const Obj* o) const { return isWholeObj(o) && !s.objects[o->a].dims.empty(); }

  std::string objName(uint32_t id) const { return std::string(s.symText(s.objects[id].name)); }
  std::string scopeName(uint32_t sc) const { return std::string(s.symText(s.scopes[sc].name)); }
  std::string scopeFull(uint32_t sc) const { return s.scopes[sc].path; }
  std::string elemSuffix(uint32_t id, uint32_t elem) const {
    const Object& o = s.objects[id];
    std::string r;
    uint32_t rest = elem;
    std::vector<int64_t> idx(o.dims.size());
    for (size_t d = o.dims.size(); d-- > 0;) {
      uint32_t n = o.dims[d].size();
      uint32_t pos = rest % n;   // counted from the left bound
      rest /= n;
      idx[d] = o.dims[d].left <= o.dims[d].right ? o.dims[d].left + pos : o.dims[d].left - pos;
    }
    for (int64_t i : idx) r += "[" + std::to_string(i) + "]";
    return r;
  }
  // The flat element of `index` along the first dimension (and only one dimension).
  bool elemOf(uint32_t id, std::span<const int64_t> index, uint32_t& elem) const {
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
  std::string paramFull(uint32_t p) const { return scopeFull(s.params[p].scope) + "." + std::string(s.symText(s.params[p].name)); }

  // Source position of a token.
  void where(uint32_t tok, std::string& file, int32_t& line) const {
    SourceLoc loc = s.sm.spelling(s.ts.loc(tok));
    // Protected text has no position of its own (IEEE 1364-2005 clause 28): its envelope's.
    if (SourceLoc env = s.sm.protectedEnvelope(s.ts.loc(tok)); env.valid()) loc = s.sm.spelling(env);
    // 26.3.3: as `line directives say.
    auto [name, number] = s.sm.presumed(s.sm.fileOf(loc), s.sm.lineCol(loc).line);
    file = std::string(name);
    line = static_cast<int32_t>(number);
  }
  uint8_t protection(Obj* o) override {
    if (!s.sm.hasProtectedText()) return 0;
    uint32_t tok = tokenOf(o);
    if (!tok || !s.sm.protectedEnvelope(s.ts.loc(tok)).valid()) return 0;
    uint8_t r = kProtected;
    std::string_view access = s.sm.viewportAccess(s.sm.spelling(s.ts.loc(tok)), s.tokText(tok));
    if (access == "read" || access == "readwrite") r |= kViewRead;
    if (access == "write" || access == "readwrite") r |= kViewWrite;
    return r;
  }
  uint32_t tokenOf(Obj* o) const {
    if (o->type == vpiOperation && o->c == 11) {   // a delay list: where its first delay is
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

  // ======================================================================================
  // Lookup by name (27.15)
  // ======================================================================================
  Obj* member(uint32_t sc, const std::string& name) {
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
    for (uint32_t c : s.scopes[sc].children)
      if (s.symText(s.scopes[c].name) == name && !(s.hideUnnamedGen && s.scopes[c].unnamedGen)) return scopeHandle(c);
    if (index.empty()) {
      // An array of instances by its name.
      for (uint32_t c : s.scopes[sc].children)
        if (s.scopes[c].kind == ScopeKind::Module && s.scopes[c].arrayCount && s.scopes[c].arrayPos == 0) {
          std::string n(s.symText(s.scopes[c].name));
          if (n.substr(0, n.find('[')) == name) return make(vpiModuleArray, c);
        }
    }
    Symbol sym = s.strings.intern(base);
    // A port of a module comes before the net of the same name (VerA: `top.u.a` is the port).
    if (index.empty() && s.scopes[sc].kind == ScopeKind::Module)
      if (auto pit = s.modulePorts.find(sc); pit != s.modulePorts.end())
        for (size_t i = 0; i < pit->second.size(); ++i)
          if (pit->second[i].name.v && pit->second[i].name.v == sym.v) return make(vpiPort, sc, i);
    auto it = s.scopes[sc].names.find(sym.v);
    if (it == s.scopes[sc].names.end()) {   // a primitive instance, an array of them, one of its elements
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
        return make(o.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, id, static_cast<uint64_t>(off) + 1, nd ? elem + 1 : 0);
      }
      case Entity::Param:
        if (!index.empty()) return nullptr;
        return make(s.params[e.id].specparam ? vpiSpecParam : vpiParameter, e.id);
      case Entity::Scope:
        return index.empty() ? scopeHandle(e.id) : nullptr;
      case Entity::Function:
      case Entity::Task:
        return index.empty() ? scopeHandle(s.routines[e.id].scope) : nullptr;
      default:
        return nullptr;
    }
  }
  // A full path from the top: the longest prefix that is a scope, then a member.
  Obj* byPath(const std::string& path) {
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
      if (path[i] == '[') ++depth;
      else if (path[i] == ']') --depth;
      else if (path[i] == '.' && depth == 0) dot = i;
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
  // ======================================================================================
  // Frames (26.6.20): an activation of an automatic task or function. a = its number
  // here. An automatic variable reached through a frame (Obj::frame) is the frame's own.
  // ======================================================================================
  std::vector<std::shared_ptr<dig::Frame>> frames_;
  Obj* frameHandle(const std::shared_ptr<dig::Frame>& frame) {
    for (size_t i = 0; i < frames_.size(); ++i)
      if (frames_[i] == frame) return make(vpiFrame, i);
    frames_.push_back(frame);
    return make(vpiFrame, frames_.size() - 1);
  }
  // Calls f(frame) for every activation there is, those of the running thread first, a caller after what it called.
  template <class F>
  void eachFrame(F&& f) {
    std::unordered_set<const dig::Frame*> seen;
    auto walk = [&](const std::vector<std::shared_ptr<dig::Frame>>& list) {
      for (size_t k = list.size(); k-- > 0;)
        for (std::shared_ptr<dig::Frame> at = list[k]; at && seen.insert(at.get()).second; at = at->caller) f(at);
    };
    if (runningFrames()) walk(*runningFrames());
    for (const dig::Thread& th : s.threads) walk(th.frames);
  }
  // The activation that is executing: the newest of its thread, unless that has gone on into a static routine.
  std::shared_ptr<dig::Frame> activeFrame() const {
    const auto* list = runningFrames();
    if (!list || list->empty()) return nullptr;
    return inScope(callStack.empty() ? s.curScope : sites[callStack.back()].scope, s.routines[list->back()->routine].scope) ? list->back() : nullptr;
  }
  bool inScope(uint32_t sc, uint32_t outer) const {
    while (sc != outer && sc != kNone32 && s.scopes[sc].kind != ScopeKind::Module) sc = s.scopes[sc].parent;
    return sc == outer;
  }
  bool frameValid(const Obj* o) {
    bool found = false;
    eachFrame([&](const std::shared_ptr<dig::Frame>& f) { found = found || f == frames_[o->a]; });
    return found;
  }
  uint32_t frameScope(const Obj* o) const { return s.routines[frames_[o->a]->routine].scope; }
  Obj* ofFrame(Obj* frame, Obj* o) {
    if (!o || o->frame || !isObject(o)) return o;
    const Object& ob = s.objects[o->a];
    return ob.isAuto && inScope(ob.scope, frameScope(frame)) ? V().makeIn(frame, o) : o;
  }
  // While it lives the kernel reads and writes automatic variables in the frame of `o`.
  std::vector<std::shared_ptr<dig::Frame>>* outside_ = nullptr;   // the thread's own frames meanwhile
  bool guarded_ = false;
  const std::vector<std::shared_ptr<dig::Frame>>* runningFrames() const { return guarded_ ? outside_ : s.curFrames; }
  struct InFrame {
    VpiHost& v;
    std::vector<std::shared_ptr<dig::Frame>> only;
    bool on;
    InFrame(VpiHost& host, const Obj* o) : v(host), on(o && o->frame && !host.guarded_) {
      if (!on) return;
      only = {v.frames_[o->frame->a]};
      v.outside_ = std::exchange(v.s.curFrames, &only), v.guarded_ = true;
    }
    ~InFrame() {
      if (on) v.s.curFrames = v.outside_, v.guarded_ = false;
    }
    InFrame(const InFrame&) = delete;
    InFrame& operator=(const InFrame&) = delete;
  };
  bool frameFreed(const Obj* o) {
    return o->frame && o->frame->freed && !fail("VPI-HANDLE", "the frame this variable belongs to was freed (IEEE 1364-2005 26.6.20)");
  }
  void release(Obj* o) override { frames_[o->a] = std::make_shared<dig::Frame>(*frames_[o->a]); }   // no activation's any more
  Obj* frameRelation(int32_t type, Obj* o) {
    switch (type) {
      case vpiScope:
      case vpiTaskFunc: return scopeHandle(frameScope(o));
      case vpiModule: return scopeHandle(moduleOf(frameScope(o)));
      case vpiParent:   // the activation it was called from; none: not from an automatic one
        return frames_[o->a]->caller ? frameHandle(frames_[o->a]->caller) : nullptr;
      case vpiStmt:   // the statement being executed is the one that calls the application
        if (frames_[o->a] == activeFrame()) return handle(vpiSysTfCall, nullptr);
        return failObj("VPI-REL", "vpi_handle: only the active frame has a statement (IEEE 1364-2005 26.6.20)");
      default: return failObj("VPI-REL", "vpi_handle: a frame has no relationship " + std::to_string(type) + " (IEEE 1364-2005 26.6.20)");
    }
  }

  Obj* handleByName(const std::string& name, Obj* scope) override {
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
    return failObj("VPI-NAME", "vpi_handle_by_name: no object is named `" + name + "` from `" + s.scopes[scope->a].path + "`");
  }

  // ======================================================================================
  // One-to-one relationships (27.11)
  // ======================================================================================
  uint32_t moduleOf(uint32_t sc) const { return s.scopes[sc].module == kNone32 ? sc : s.scopes[sc].module; }
  Obj* exprHandle(uint32_t e, uint32_t scope) {
    const Expr& x = s.exprs[e];
    switch (x.op) {
      case EOp::Read: return objHandle(x.a);
      case EOp::ReadElem: {
        uint32_t elem = 0;
        const Object& o = s.objects[x.a];
        if (s.extra[x.b] == o.dims.size()) {
          std::vector<int64_t> idx;
          bool ok = true;
          for (uint32_t i = 0; i < s.extra[x.b]; ++i) {
            const Expr& ix = s.exprs[s.extra[x.b + 1 + i]];
            if (ix.op != EOp::Const) ok = false;
            else {
              int64_t v = 0;
              ok = ok && lv::toInt64(s.consts[ix.a], ix.isSigned(), v);
              idx.push_back(v);
            }
          }
          if (ok && elemOf(x.a, idx, elem)) return elemHandle(x.a, elem);
        }
        return make(vpiVarSelect == elemType(x.a) ? vpiVarSelect : vpiMemoryWord, e, scope, 1);
      }
      case EOp::Const:
      case EOp::RealConst: return make(vpiConstant, e, scope, 1);
      case EOp::PartSel: return make(vpiPartSelect, e, scope, 1);
      case EOp::IdxPartSel: return make(vpiIndexedPartSelect, e, scope, 1);
      case EOp::BitSel: return make(vpiBitSelect, e, scope, 1);
      case EOp::Call: return make(vpiFuncCall, e, scope, 1);
      case EOp::SysCall:
        if (auto it = exprSite.find(e); it != exprSite.end()) return make(vpiSysFuncCall, it->second);
        return make(vpiSysFuncCall, e, scope, 2);   // a built-in system function
      case EOp::Scope: return scopeHandle(x.a);
      case EOp::Resize:
        if (s.exprs[x.a].width && x.node == s.exprs[x.a].node) return exprHandle(x.a, scope);
        return make(vpiOperation, e, scope, 1);
      default: return make(vpiOperation, e, scope, 1);
    }
  }
  // An expression handle: a = expression, b = scope (never the root, 0), c = 1. Element 0 of
  // an integer, time or real array is (vpiVarSelect, declaration, 0, 1): told apart by b = 0.
  bool isExprHandle(const Obj* o) const {
    return (o->c == 1 && (o->type == vpiConstant || o->type == vpiOperation || o->type == vpiPartSelect || o->type == vpiIndexedPartSelect ||
                          o->type == vpiBitSelect || o->type == vpiFuncCall || ((o->type == vpiVarSelect || o->type == vpiMemoryWord) && o->b != 0))) ||
           (o->type == vpiSysFuncCall && o->c == 2);
  }

  // ======================================================================================
  // Statements (26.6.27-26.6.38), on the syntax tree: a = node, b = scope, c = kStmt
  // ======================================================================================
  static constexpr uint64_t kStmt = 5, kAlwaysCtl = 6;
  // c tags a handle's kind, except on nets and variables, where c is an element + 1.
  // A handle of a syntax node: a statement, a timing control (6, 7, 8) or an event expression (9, 10).
  // (c of a port's bit is the bit.)
  bool isSyntax(const Obj* o) const { return o->c >= kStmt && o->c <= 10 && !isObjType(o->type) && o->type != vpiPortBit; }
  bool isStmt(const Obj* o) const { return isSyntax(o) && o->c <= kAlwaysCtl; }
  uint32_t blockScope(uint32_t node, uint32_t inScope) const {
    uint32_t mod = moduleOf(inScope);
    for (uint32_t sc = 0; sc < s.scopes.size(); ++sc)
      if (s.scopes[sc].defNode == node && (s.scopes[sc].kind == ScopeKind::Block || s.scopes[sc].kind == ScopeKind::Fork) && moduleOf(sc) == mod) return sc;
    return kNone32;
  }
  Obj* stmtHandle(uint32_t node, uint32_t scope) {
    if (!node) return nullptr;
    node = s.unwrap(node);
    int32_t t = vpiNullStmt;
    switch (s.kind(node)) {
      case NodeKind::Block:
      case NodeKind::ParBlock: {
        bool par = s.kind(node) == NodeKind::ParBlock;
        std::span<const uint32_t> kids = s.ast.list(NodeId(node));
        if (!kids.empty() && s.kind(kids[0]) == NodeKind::Label) {
          if (uint32_t sc = blockScope(node, scope); sc != kNone32) return scopeHandle(sc);
        }
        if (!par && kids.empty() && s.tokText(s.ast.mainToken(NodeId(node))) == ";") t = vpiNullStmt;
        else t = par ? vpiFork : vpiBegin;
        break;
      }
      case NodeKind::Assign:
      case NodeKind::NonBlockingAssign: t = vpiAssignment; break;
      case NodeKind::If: t = vpiIf; break;
      case NodeKind::IfElse: t = vpiIfElse; break;
      case NodeKind::Case: t = vpiCase; break;
      case NodeKind::For: t = vpiFor; break;
      case NodeKind::While: t = vpiWhile; break;
      case NodeKind::Repeat: t = vpiRepeat; break;
      case NodeKind::Forever: t = vpiForever; break;
      case NodeKind::DelayStmt: t = vpiDelayControl; break;
      case NodeKind::EventStmt: t = vpiEventControl; break;
      case NodeKind::Wait: t = vpiWait; break;
      case NodeKind::EventTrigger: t = vpiEventStmt; break;
      case NodeKind::Disable: t = vpiDisable; break;
      case NodeKind::ProcAssign: t = vpiAssignStmt; break;
      case NodeKind::Deassign: t = vpiDeassign; break;
      case NodeKind::Force: t = vpiForce; break;
      case NodeKind::Release: t = vpiRelease; break;
      case NodeKind::TaskEnable: {
        uint32_t call = s.ast.lhs(NodeId(node));
        if (s.tokKind(s.ast.mainToken(NodeId(call))) == TK::SystemIdentifier) {
          if (auto it = siteOf.find((uint64_t(scope) << 32) | call); it != siteOf.end()) return make(vpiSysTaskCall, it->second);
          t = vpiSysTaskCall;
        } else {
          t = vpiTaskCall;
        }
        break;
      }
      default: t = vpiNullStmt; break;
    }
    return make(t, node, scope, kStmt);
  }
  // The statements of a block, a fork or a named one.
  std::vector<uint32_t> blockStmts(uint32_t node) const {
    std::vector<uint32_t> r;
    for (uint32_t c : s.ast.list(NodeId(node))) {
      uint32_t u = s.unwrap(c);
      NodeKind k = s.kind(u);
      if (k == NodeKind::Label || k == NodeKind::WireDecl || k == NodeKind::ParamGroup || k == NodeKind::EventDecl || k == NodeKind::PortDecl) continue;
      std::string_view dn = info(k).dumpName;
      if (dn.ends_with("-decl") || dn == "signal" || dn == "params" || dn == "var") continue;
      r.push_back(u);
    }
    return r;
  }
  // An expression of the syntax tree, bound once per (scope, node): one handle each.
  std::unordered_map<uint64_t, uint32_t> boundExpr;
  Obj* nodeExpr(uint32_t scope, uint32_t node) {
    if (!node) return nullptr;
    node = s.unwrap(node);
    uint64_t key = (uint64_t(scope) << 32) | node;
    auto it = boundExpr.find(key);
    if (it == boundExpr.end()) {
      s.quiet++;
      uint32_t e = s.bindSelf(scope, node, false);
      s.quiet--;
      it = boundExpr.emplace(key, e).first;
    }
    return exprHandle(it->second, scope);
  }
  // 26.6.25 vpiUse: the statements and expressions of the object's module that name it
  // directly (a name that is a statement's own operand is a use by the statement), and
  // the right-hand sides of continuous assignments that name it.
  static bool isStmtKind(NodeKind k) {
    switch (k) {
      case NodeKind::Assign: case NodeKind::NonBlockingAssign: case NodeKind::If: case NodeKind::IfElse: case NodeKind::Case:
      case NodeKind::For: case NodeKind::While: case NodeKind::Repeat: case NodeKind::Forever: case NodeKind::DelayStmt:
      case NodeKind::EventStmt: case NodeKind::Wait: case NodeKind::EventTrigger: case NodeKind::ProcAssign: case NodeKind::Force:
      case NodeKind::Release: case NodeKind::Deassign: case NodeKind::TaskEnable:
        return true;
      default: return false;
    }
  }
  void usesOf(uint32_t id, std::vector<Obj*>& out) {
    uint32_t mod = moduleOf(s.objects[id].scope);
    uint32_t key = s.rep(id);
    auto names = [&](uint32_t sc, uint32_t n) {
      if (s.kind(n) != NodeKind::Ident) return false;
      Obj* o = nameFrom(sc, std::string(s.tokText(s.ast.mainToken(NodeId(n)))));
      return o && isObject(o) && s.rep(static_cast<uint32_t>(o->a)) == key;
    };
    auto add = [&](Obj* o) {
      if (o && std::find(out.begin(), out.end(), o) == out.end()) out.push_back(o);
    };
    // Continuous assignments: their right-hand side, or an expression inside it.
    std::unordered_set<uint32_t> assignNodes;
    for (uint32_t i = 0; i < s.assigns.size(); ++i) {
      const auto& a = s.assigns[i];
      if (a.isPort || moduleOf(a.scope) != mod) continue;
      assignNodes.insert(a.node);
      uint32_t root = s.exprs[a.expr].node;
      if (!root) continue;
      auto walk = [&](auto&& self, uint32_t n) -> void {
        s.ast.forEachChild(NodeId(n), [&](NodeId c) {
          if (names(a.scope, s.unwrap(c.v))) add(n == root ? exprHandle(a.expr, a.scope) : nodeExpr(a.scope, n));
          else self(self, c.v);
        });
      };
      if (names(a.scope, s.unwrap(root))) continue;   // the whole right-hand side is the name: the object itself
      walk(walk, root);
    }
    // Procedural statements of the module's processes, tasks and functions.
    auto walk = [&](auto&& self, uint32_t n, uint32_t sc) -> void {
      uint32_t u = s.unwrap(n);
      NodeKind k = s.kind(u);
      if (k == NodeKind::Block || k == NodeKind::ParBlock) {
        uint32_t inner = blockScope(u, sc);
        if (inner != kNone32) sc = inner;
      }
      s.ast.forEachChild(NodeId(u), [&](NodeId c) {
        uint32_t cu = s.unwrap(c.v);
        if (names(sc, cu)) {
          if (isStmtKind(k)) add(stmtHandle(u, sc));
          else if (k != NodeKind::Block && k != NodeKind::ParBlock && !isStmtKind(k) && s.kind(u) != NodeKind::Label) add(nodeExpr(sc, u));
        } else {
          self(self, c.v, sc);
        }
      });
    };
    for (const auto& it : s.design.items) {
      if (it.scope >= s.scopes.size() || moduleOf(it.scope) != mod) continue;
      NodeKind k = s.kind(it.node);
      if (k != NodeKind::InitialBlock && k != NodeKind::AlwaysBlock) continue;
      walk(walk, it.node, it.scope);
    }
  }
  // The condition of an event control: the expression, an edge operation (c = 9, on the
  // EventExpr node), or an event-or operation (c = 10, on the EventControl node).
  Obj* eventCondition(uint32_t ctl, uint32_t scope) {
    std::span<const uint32_t> kids = s.ast.list(NodeId(ctl));
    if (kids.empty()) return nullptr;   // @*
    if (kids.size() > 1) return make(vpiOperation, ctl, scope, 10);
    return eventExpr(kids[0], scope);
  }
  Obj* eventExpr(uint32_t ev, uint32_t scope) {
    std::string_view kw = s.tokText(s.ast.mainToken(NodeId(ev)));
    if (kw == "posedge" || kw == "negedge") return make(vpiOperation, ev, scope, 9);
    return nodeExpr(scope, s.ast.lhs(NodeId(ev)));
  }
  // A name as a statement of `scope` resolves it (9.5, 12.6): outward through the
  // enclosing scopes of its module, then as a full hierarchical name.
  Obj* nameFrom(uint32_t scope, const std::string& name) {
    for (uint32_t sc = scope; sc != kNone32; sc = s.scopes[sc].parent) {
      if (Obj* o = byPath(s.scopes[sc].path + "." + name)) return o;
      if (s.scopes[sc].kind == ScopeKind::Module) break;
    }
    return byPath(name);
  }
  Obj* stmtRelation(int32_t type, Obj* ref) {
    uint32_t node = static_cast<uint32_t>(ref->a), scope = static_cast<uint32_t>(ref->b);
    if (type == vpiScope) return scopeHandle(scope);
    if (type == vpiModule) return scopeHandle(moduleOf(scope));
    if (ref->c == kAlwaysCtl) {   // always @(...) stmt
      if (type == vpiStmt) return stmtHandle(s.ast.rhs(NodeId(node)), scope);
      if (type == vpiCondition) return eventCondition(s.ast.lhs(NodeId(node)), scope);
      return failObj("VPI-REL", "vpi_handle: an event control has no relationship " + std::to_string(type));
    }
    NodeKind k = s.kind(node);
    auto rhsOf = [&](uint32_t n) {
      uint32_t r = s.ast.rhs(NodeId(n));
      if (r && s.kind(r) == NodeKind::IntraAssign) r = s.ast.rhs(NodeId(r));
      return r;
    };
    switch (type) {
      case vpiStmt:
        switch (k) {
          case NodeKind::If: case NodeKind::DelayStmt: case NodeKind::EventStmt: case NodeKind::Wait: case NodeKind::While: case NodeKind::Repeat:
            return stmtHandle(s.ast.rhs(NodeId(node)), scope);
          case NodeKind::IfElse: return stmtHandle(s.ast.pairFirst(s.ast.rhs(NodeId(node))).v, scope);
          case NodeKind::Forever: return stmtHandle(s.ast.lhs(NodeId(node)), scope);
          case NodeKind::For: return stmtHandle(s.ast.list(NodeId(node)).back(), scope);
          default: break;
        }
        break;
      case vpiElseStmt:
        if (k == NodeKind::IfElse) return stmtHandle(s.ast.pairSecond(s.ast.rhs(NodeId(node))).v, scope);
        break;
      case vpiCondition:
        switch (k) {
          case NodeKind::If: case NodeKind::IfElse: case NodeKind::While: case NodeKind::Wait: case NodeKind::Repeat:
            return nodeExpr(scope, s.ast.lhs(NodeId(node)));
          case NodeKind::Case: return nodeExpr(scope, s.ast.list(NodeId(node))[0]);
          case NodeKind::For: return nodeExpr(scope, s.ast.list(NodeId(node))[1]);
          case NodeKind::EventStmt: return eventCondition(s.ast.lhs(NodeId(node)), scope);
          default: break;
        }
        break;
      case vpiForInitStmt:
        if (k == NodeKind::For) return stmtHandle(s.ast.list(NodeId(node))[0], scope);
        break;
      case vpiForIncStmt:
        if (k == NodeKind::For) return stmtHandle(s.ast.list(NodeId(node))[2], scope);
        break;
      case vpiLhs:
        switch (k) {
          case NodeKind::Assign: case NodeKind::NonBlockingAssign: case NodeKind::ProcAssign: case NodeKind::Force: case NodeKind::Deassign: case NodeKind::Release:
            return nodeExpr(scope, s.ast.lhs(NodeId(node)));
          default: break;
        }
        break;
      case vpiRhs:
        switch (k) {
          case NodeKind::Assign: case NodeKind::NonBlockingAssign: case NodeKind::ProcAssign: case NodeKind::Force: return nodeExpr(scope, rhsOf(node));
          default: break;
        }
        break;
      case vpiDelay:
        if (k == NodeKind::DelayStmt) return nodeExpr(scope, s.ast.lhs(NodeId(node)));
        break;
      case vpiDelayControl:
      case vpiEventControl:
      case vpiRepeatControl:
        if (k == NodeKind::Assign || k == NodeKind::NonBlockingAssign) {
          uint32_t r = s.ast.rhs(NodeId(node));
          if (r && s.kind(r) == NodeKind::IntraAssign) {
            uint32_t ctl = s.ast.lhs(NodeId(r));
            NodeKind ck = s.kind(ctl);
            if (type == vpiDelayControl && ck == NodeKind::Delay) return make(vpiDelayControl, ctl, scope, 8);
            if (type == vpiEventControl && ck == NodeKind::EventControl) return make(vpiEventControl, ctl, scope, 8);
            if (type == vpiRepeatControl && ck == NodeKind::RepeatEvent) return make(vpiRepeatControl, ctl, scope, 8);
          }
          return nullptr;
        }
        break;
      case vpiExpr:
        if (k == NodeKind::Disable) return nameFrom(scope, sourceText(s.ast.lhs(NodeId(node))));   // 26.6.38: the scope it disables
        if (k == NodeKind::EventTrigger) return eventRef(scope, s.ast.lhs(NodeId(node)));
        break;
      case vpiNamedEvent:   // 26.6.27: an event statement's event, by its name from the statement's scope
        if (k == NodeKind::EventTrigger) return eventRef(scope, s.ast.lhs(NodeId(node)));
        break;
      case vpiTask:   // 26.6.37: the task a task enable calls
        if (k == NodeKind::TaskEnable) {
          uint32_t call = s.ast.lhs(NodeId(node));
          return nameFrom(scope, std::string(s.tokText(s.ast.mainToken(NodeId(call ? call : node)))));
        }
        break;
      default: break;
    }
    const char* n = vpi::typeName(ref->type);
    return failObj("VPI-REL", std::string("vpi_handle: a ") + (n ? n : "statement") + " has no relationship " + std::to_string(type));
  }
  bool stmtIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
    uint32_t node = static_cast<uint32_t>(ref->a), scope = static_cast<uint32_t>(ref->b);
    NodeKind k = ref->c == kStmt ? s.kind(node) : NodeKind::Block;
    if (type == vpiStmt && ref->c == kStmt && (k == NodeKind::Block || k == NodeKind::ParBlock)) {
      for (uint32_t c : blockStmts(node)) out.push_back(stmtHandle(c, scope));
      return true;
    }
    if (type == vpiCaseItem && ref->c == kStmt && k == NodeKind::Case) {
      std::span<const uint32_t> kids = s.ast.list(NodeId(node));
      for (size_t i = 1; i < kids.size(); ++i) out.push_back(make(vpiCaseItem, s.unwrap(kids[i]), scope, kStmt));
      return true;
    }
    if (type == vpiExpr && ref->type == vpiCaseItem) {   // 26.6.36: the item's expressions (none for default)
      if (s.kind(node) == NodeKind::CaseDefault) return true;
      std::span<const uint32_t> kids = s.ast.list(NodeId(node));
      for (size_t i = 0; i + 1 < kids.size(); ++i) out.push_back(nodeExpr(scope, kids[i]));
      return true;
    }
    if (type == vpiArgument && (ref->type == vpiTaskCall || ref->type == vpiSysTaskCall)) {
      uint32_t call = s.ast.lhs(NodeId(node));
      for (uint32_t a : s.ast.list(NodeId(call)))
        if (s.kind(a) != NodeKind::EmptyArg) out.push_back(nodeExpr(scope, a));
      return true;
    }
    const char* n = vpi::typeName(ref->type);
    return fail("VPI-REL", std::string("vpi_iterate: a ") + (n ? n : "statement") + " has no relationship " + std::to_string(type));
  }


  // ======================================================================================
  // Module paths and timing checks (26.6.15, 27.8, 27.29)
  //   vpiModPath  a = the first PathRt of its declaration (one per output of a full path)
  //   vpiPathTerm a = that path, b = the terminal's position, c = 1 input, 2 output, 3 data
  //   vpiTchkTerm a = the timing check, b = 1 reference, 2 data
  // ======================================================================================
  struct PathShape {
    bool full = false;
    std::vector<uint32_t> ins, outs;
    uint32_t data = 0;
    int32_t edge = vpiNoEdge, polarity = vpiUnknown, dataPolarity = vpiUnknown;
  };
  PathShape pathShape(uint32_t node) const {
    PathShape r;
    r.full = s.tokKind(s.ast.mainToken(NodeId(node))) == TK::StarGt;
    std::vector<uint32_t> terms;
    for (uint32_t c : s.ast.list(NodeId(node))) {
      switch (s.kind(c)) {
        case NodeKind::PathTerms: terms.push_back(c); break;
        case NodeKind::Modifier: {
          TK m = s.tokKind(s.ast.mainToken(NodeId(c)));
          if (m == TK::KwPosedge) r.edge = vpiPosedge;
          else if (m == TK::KwNegedge) r.edge = vpiNegedge;
          else (terms.size() < 2 ? r.polarity : r.dataPolarity) = m == TK::Minus ? vpiNegative : vpiPositive;
          break;
        }
        case NodeKind::Delay: break;
        default:
          if (terms.size() == 2) r.data = c;
          break;
      }
    }
    if (terms.size() == 2) {
      for (uint32_t t : s.ast.list(NodeId(terms[0]))) r.ins.push_back(t);
      for (uint32_t t : s.ast.list(NodeId(terms[1]))) r.outs.push_back(t);
    }
    return r;
  }
  bool firstOfPath(uint32_t p) const {
    for (uint32_t q = 0; q < p; ++q)
      if (s.paths[q].node == s.paths[p].node && s.paths[q].scope == s.paths[p].scope) return false;
    return true;
  }
  std::vector<uint32_t> pathGroup(uint32_t p) const {
    std::vector<uint32_t> r;
    for (uint32_t q = 0; q < s.paths.size(); ++q)
      if (s.paths[q].node == s.paths[p].node && s.paths[q].scope == s.paths[p].scope) r.push_back(q);
    return r;
  }
  // A timing check's arguments: the reference and data events, the limits, the notifier.
  struct TchkShape {
    uint32_t ref = 0, data = 0, notifier = 0;
    int limits = 1;
  };
  TchkShape tchkShape(const TimingCheckRt& t) const {
    TchkShape r;
    std::vector<uint32_t> args;
    for (uint32_t c : s.ast.list(NodeId(t.node))) args.push_back(s.unwrap(c));
    int32_t kind = tchkType(t);
    int events = kind == vpiPeriod || kind == vpiWidth ? 1 : 2;
    r.limits = kind == vpiSetupHold || kind == vpiRecrem || kind == vpiFullskew || kind == vpiNoChange ? 2 : 1;
    if (!args.empty()) r.ref = args[0];
    if (events == 2 && args.size() > 1) r.data = args[1];
    if (kind == vpiSetup) std::swap(r.ref, r.data);   // $setup(data, reference, ...)
    size_t at = static_cast<size_t>(events + r.limits + (kind == vpiWidth ? 1 : 0));
    if (at < args.size() && s.kind(args[at]) != NodeKind::EmptyArg) r.notifier = args[at];
    return r;
  }
  std::vector<uint32_t> tchkLimits(const TimingCheckRt& t) const {
    std::vector<uint32_t> args, r;
    for (uint32_t c : s.ast.list(NodeId(t.node))) args.push_back(s.unwrap(c));
    const int32_t kind = tchkType(t);
    const size_t events = kind == vpiPeriod || kind == vpiWidth ? 1 : 2, n = static_cast<size_t>(tchkShape(t).limits);
    for (size_t i = events; i < args.size() && i < events + n; ++i)
      if (s.kind(args[i]) != NodeKind::EmptyArg) r.push_back(args[i]);
    return r;
  }
  // The signal of a timing check terminal (`posedge clk &&& en` -> clk) and its edge.
  std::pair<uint32_t, int32_t> tchkSignal(uint32_t n) const {
    if (s.kind(n) != NodeKind::TimingEvent) return {n, vpiNoEdge};
    uint32_t sig = 0;
    int32_t edge = vpiNoEdge;
    for (uint32_t c : s.ast.list(NodeId(n))) {
      NodeKind k = s.kind(c);
      if (k == NodeKind::Modifier) {
        TK m = s.tokKind(s.ast.mainToken(NodeId(c)));
        edge = m == TK::KwPosedge ? vpiPosedge : m == TK::KwNegedge ? vpiNegedge : vpiAnyEdge;
      } else if (k != NodeKind::EdgeList && !sig) {
        sig = c;
      }
    }
    return {sig, edge};
  }
  uint64_t limitOf(const TimingCheckRt& t, int i) const {
    const sim::TimingCheckSpec& sp = t.check.spec();
    if (tchkType(t) == vpiWidth) return sp.limit;
    if (tchkType(t) == vpiNoChange) return i == 0 ? sp.startOffset : sp.limit2;
    return i == 0 ? sp.limit : sp.limit2;
  }
  // One element of a delay array: 27.9, the format is the delay structure's time_type, whatever the
  // elements say. With append_flag the value is added to `old`.
  uint64_t putTicks(const s_vpi_delay* d, size_t i, uint32_t scope, uint64_t old) const {
    s_vpi_time t = d->da[i];
    t.type = d->time_type;
    return ticksOf(t, scope) + (d->append_flag ? old : 0);
  }
  // ---- min and max of a delay (27.8, mtm_flag) ----
  // As written in `min:typ:max`, or as an application put them; where the delay in use is neither
  // (SDF, a specparam that changed), it is all three.
  struct Mtm {
    uint64_t min = 0, typ = 0, max = 0;
    static Mtm all(uint64_t t) { return {t, t, t}; }
    static Mtm of(const Mtm& known, uint64_t inUse) { return known.typ == inUse ? known : all(inUse); }
  };
  std::map<std::tuple<int32_t, uint64_t, int>, Mtm> putMtm_;   // object type and id, which delay -> what was put
  uint64_t constTicks(uint32_t scope, uint32_t node, uint64_t otherwise) {
    Value v;
    bool sg = false;
    s.quiet++;
    const bool ok = node && s.constValue(scope, node, v, true, &sg);
    s.quiet--;
    int64_t k = 0;
    if (!ok || (!v.isReal && !lv::toInt64(v.v, sg, k))) return otherwise;
    return s.delayTicks(v.isReal ? v.r : static_cast<double>(k), scope);
  }
  Mtm written(uint32_t scope, uint32_t node, uint64_t inUse) {
    node = s.unwrap(node);
    if (!node || s.kind(node) != NodeKind::MinTypMax) return Mtm::all(inUse);
    const uint32_t rest = s.ast.rhs(NodeId(node));
    return Mtm::of({constTicks(scope, s.ast.lhs(NodeId(node)), inUse), constTicks(scope, s.ast.extra[rest], inUse), constTicks(scope, s.ast.extra[rest + 1], inUse)}, inUse);
  }
  Mtm mtmOf(const Obj* o, int i, Mtm source) {
    const auto put = putMtm_.find({o->type, o->a, i});
    return put != putMtm_.end() && put->second.typ == source.typ ? put->second : source;
  }
  void notePut(const Obj* o, int i, const s_vpi_delay* d, uint32_t scope, uint64_t inUse, uint64_t old) {
    const int per = 3 * (d->pulsere_flag ? 3 : 1);
    if (d->mtm_flag) putMtm_[{o->type, o->a, i}] = {putTicks(d, static_cast<size_t>(i * per), scope, old), inUse, putTicks(d, static_cast<size_t>(i * per + 2), scope, old)};
    else putMtm_.erase({o->type, o->a, i});
  }
  uint64_t ticksOf(const s_vpi_time& t, uint32_t scope) const {
    if (t.type == vpiSimTime) return (uint64_t(t.high) << 32) | t.low;
    double x = t.real * std::pow(10.0, s.scopes[scope].timeUnit - s.precision);
    return x <= 0 ? 0 : static_cast<uint64_t>(std::llround(x));
  }

  // Inter-module paths (26.6.16, Verilog-AMS 12.22): an output port and an input port of
  // two instances that one net joins. They hold the delays an application puts (no
  // simulation effect: SDF INTERCONNECT is where they would apply).
  struct InterMod {
    uint32_t outScope = 0, outPort = 0, inScope = 0, inPort = 0;
    uint64_t delay[3] = {};
  };
  std::vector<InterMod> interMods;
  Obj* handleMulti(int32_t type, Obj* a, Obj* b) override {
    if (type != vpiInterModPath) return failObj("VPI-REL", "vpi_handle_multi: no relationship " + std::to_string(type) + " here (only vpiInterModPath)");
    if (a->type != vpiPort || b->type != vpiPort)
      return failObj("VPI-ARG", "vpi_handle_multi(vpiInterModPath): the handles are an output port and an input port (Verilog-AMS 12.22)");
    if (get(vpiDirection, a) != vpiOutput || get(vpiDirection, b) != vpiInput)
      return failObj("VPI-ARG", "vpi_handle_multi(vpiInterModPath): the first port is an output, the second an input (Verilog-AMS 12.22)");
    if (get(vpiSize, a) != get(vpiSize, b)) return failObj("VPI-ARG", "vpi_handle_multi(vpiInterModPath): the ports are of the same size (Verilog-AMS 12.22)");
    Obj* ha = handle(vpiHighConn, a);
    Obj* hb = handle(vpiHighConn, b);
    if (a->a == b->a || !ha || !hb || !isObject(ha) || !isObject(hb) || s.rep(static_cast<uint32_t>(ha->a)) != s.rep(static_cast<uint32_t>(hb->a)))
      return failObj("VPI-PATH", "vpi_handle_multi(vpiInterModPath): no net joins these ports of two instances, so there is no inter-module path between them");
    for (uint32_t i = 0; i < interMods.size(); ++i)
      if (interMods[i].outScope == a->a && interMods[i].outPort == a->b && interMods[i].inScope == b->a && interMods[i].inPort == b->b) return make(vpiInterModPath, i);
    interMods.push_back(InterMod{static_cast<uint32_t>(a->a), static_cast<uint32_t>(a->b), static_cast<uint32_t>(b->a), static_cast<uint32_t>(b->b)});
    return make(vpiInterModPath, interMods.size() - 1);
  }

  // 26.3.4: the delay of a primitive (kind 1) or continuous assignment (2): none, the
  // one expression, or a vpiListOp operation of them (vpiOperation c = 11, a = the object, b = kind).
  std::tuple<const uint32_t*, uint8_t, uint32_t> delaysOf(uint32_t kind, uint32_t i) const {
    if (kind == 1) return {s.gates[i].delay, s.gates[i].delays, s.gates[i].scope};
    if (kind == 3) return {s.switches[i].delay, s.switches[i].delays, s.switches[i].scope};
    if (kind == 4) {   // a net's own (7.14)
      const auto it = s.netDelays.find(i);
      return {it->second.delay, it->second.n, it->second.scope};
    }
    return {s.assigns[i].delay, s.assigns[i].delays, s.assigns[i].scope};
  }
  Obj* delayHandle(uint32_t kind, uint32_t i) {
    auto [d, n, sc] = delaysOf(kind, i);
    if (n == 0) return nullptr;
    if (n == 1) return exprHandle(d[0], sc);
    return make(vpiOperation, i, kind, 11);
  }



  // ======================================================================================
  // Event references of event statements (26.6.11, 26.6.27): `-> name`, `-> arr[k]` with
  // constant indices (the element itself), `-> arr[expr]` (an event select: vpiNamedEvent
  // a = the reference's node, b = scope, c = kEvSel; its element is found when it is put)
  // ======================================================================================
  static constexpr uint64_t kEvSel = uint64_t(1) << 40;
  bool isEvSel(const Obj* o) const { return o->type == vpiNamedEvent && o->c == kEvSel; }
  // The array and the index expressions of `arr[i]...[j]` (outermost first).
  uint32_t eventBase(uint32_t node, std::vector<uint32_t>& idx) const {
    node = s.unwrap(node);
    while (s.kind(node) == NodeKind::Index) {
      idx.insert(idx.begin(), s.ast.rhs(NodeId(node)));
      node = s.unwrap(s.ast.lhs(NodeId(node)));
    }
    return node;
  }
  Obj* eventRef(uint32_t scope, uint32_t node) {
    std::vector<uint32_t> idx;
    uint32_t base = eventBase(node, idx);
    Obj* arr = nameFrom(scope, sourceText(base));
    if (!arr || idx.empty() || !isWholeObj(arr) || s.objects[arr->a].kind != ObjKind::Event) return idx.empty() ? arr : nameFrom(scope, sourceText(node));
    const Object& ob = s.objects[arr->a];
    if (idx.size() != ob.dims.size()) return failObj("VPI-REL", "vpi_handle: `" + sourceText(node) + "` is no event of the array");
    std::vector<int64_t> at;
    bool constant = true;
    for (uint32_t n : idx) {
      Value v;
      bool sg = false;
      s.quiet++;
      bool ok = s.constValue(scope, n, v, true, &sg) && !v.isReal && !v.v.hasUnknown();
      s.quiet--;
      int64_t k = 0;
      if (!ok || !lv::toInt64(v.v, sg, k)) {
        constant = false;
        break;
      }
      at.push_back(k);
    }
    uint32_t elem = 0;
    if (constant) {
      if (!elemOf(static_cast<uint32_t>(arr->a), at, elem)) return failObj("VPI-REL", "vpi_handle: `" + sourceText(node) + "` has no event");
      return elemHandle(static_cast<uint32_t>(arr->a), elem);
    }
    return make(vpiNamedEvent, s.unwrap(node), scope, kEvSel);
  }
  uint32_t evSelArray(Obj* o) {
    std::vector<uint32_t> idx;
    Obj* arr = nameFrom(static_cast<uint32_t>(o->b), sourceText(eventBase(static_cast<uint32_t>(o->a), idx)));
    return arr ? static_cast<uint32_t>(arr->a) : kNone32;
  }
  bool evSelHandle(int32_t type, Obj* o, Obj*& out) {
    if (!isEvSel(o)) return false;
    std::vector<uint32_t> idx;
    eventBase(static_cast<uint32_t>(o->a), idx);
    uint32_t arr = evSelArray(o), scope = static_cast<uint32_t>(o->b);
    switch (type) {
      case vpiIndex: return out = nodeExpr(scope, idx.back()), true;   // the innermost index (26.6.11)
      case vpiParent: return out = arr == kNone32 ? nullptr : objHandle(arr), true;
      case vpiScope: return out = scopeHandle(scope), true;
      case vpiModule: return out = scopeHandle(moduleOf(scope)), true;
      default: return out = failObj("VPI-REL", "vpi_handle: an event select has no relationship " + std::to_string(type)), true;
    }
  }
  bool evSelGet(int32_t prop, Obj* o, int32_t& out) {
    if (!isEvSel(o)) return false;
    uint32_t arr = evSelArray(o);
    switch (prop) {
      case vpiArray: return out = 1, true;
      case vpiAutomatic: return out = arr != kNone32 && s.objects[arr].isAuto, true;
      default: undefinedProp(prop, o); return out = vpiUndefined, true;
    }
  }
  // Puts on an event select: its element now (the index expressions are evaluated).
  bool evSelElement(Obj* o, Obj*& elem) {
    uint32_t arr = evSelArray(o), scope = static_cast<uint32_t>(o->b);
    if (arr == kNone32) return fail("VPI-ARG", "vpi_put_value: the event array of the reference is gone");
    if (s.objects[arr].isAuto)
      return fail("VPI-ARG", "vpi_put_value: an event of an automatic task or function lives in an activation frame, which the VPI does not reach (IEEE 1364-2005 26.6.20)");
    std::vector<uint32_t> idx;
    eventBase(static_cast<uint32_t>(o->a), idx);
    std::vector<int64_t> at;
    for (uint32_t n : idx) {
      Obj* e = nodeExpr(scope, n);
      Value v;
      bool sg = false;
      int32_t kind = 0;
      int64_t k = 0;
      if (!e || !read(e, v, sg, kind)) return false;
      if (v.isReal || v.v.hasUnknown() || !lv::toInt64(v.v, sg, k)) return fail("VPI-ARG", "vpi_put_value: the event select's index is unknown");
      at.push_back(k);
    }
    uint32_t el = 0;
    if (!elemOf(arr, at, el)) return fail("VPI-ARG", "vpi_put_value: the event select names no event of the array now");
    elem = elemHandle(arr, el);
    return true;
  }
  // ======================================================================================
  // Attributes (IEEE 1364-2005 3.8, 26.6.42): vpiAttribute a = its AttrSpec node,
  // b = (scope its value is read in) << 1 | (on a module definition), c = the owner's handle
  // ======================================================================================
  std::unordered_map<uint32_t, std::vector<uint32_t>> attrsOwn, attrsShared;
  bool attrsBuilt = false;
  void buildAttrs() {
    attrsBuilt = true;
    auto specsOf = [&](uint32_t attrs, std::vector<uint32_t>& specs) {
      for (uint32_t sp : s.ast.list(NodeId(attrs)))
        if (s.kind(sp) == NodeKind::AttrSpec) specs.push_back(sp);
    };
    std::vector<std::pair<uint32_t, std::vector<uint32_t>>> found;
    for (uint32_t n = 1; n < s.ast.size(); ++n) {
      if (s.kind(n) != NodeKind::Attributed) continue;
      std::vector<uint32_t> specs;
      uint32_t t = n;
      while (s.kind(t) == NodeKind::Attributed) {   // (* a *) (* b *) item: a's, then b's
        specsOf(s.ast.lhs(NodeId(t)), specs);
        t = s.ast.rhs(NodeId(t));
      }
      found.emplace_back(t, std::move(specs));
    }
    for (auto [node, attrs] : s.ast.sideAttributes) {   // those the tree has no place for (parser)
      std::vector<uint32_t> specs;
      specsOf(attrs, specs);
      found.emplace_back(node, std::move(specs));
    }
    for (auto& [t, specs] : found) {
      std::vector<uint32_t>& own = attrsOwn[t];
      if (specs.size() > own.size()) own = specs;   // the outermost wrapper holds them all
      // A declaration or assignment list: the attributes are each member's (3.8).
      NodeKind k = s.kind(t);
      if (k == NodeKind::WireDecl || k == NodeKind::VarDecl || k == NodeKind::EventDecl || k == NodeKind::AssignGroup || k == NodeKind::PortDecl ||
          k == NodeKind::Instance || k == NodeKind::InstanceBodies || k == NodeKind::GateInst)
        s.ast.forEachChild(NodeId(t), [&](NodeId c) {
          std::vector<uint32_t>& sh = attrsShared[s.unwrap(c.v)];
          if (specs.size() > sh.size()) sh = specs;
          if (s.kind(c.v) == NodeKind::InstanceBodies)
            s.ast.forEachChild(c, [&](NodeId g) { attrsShared[s.unwrap(g.v)] = specs; });
        });
    }
  }
  const std::vector<uint32_t>* attrsAt(uint32_t node) {
    if (!attrsBuilt) buildAttrs();
    if (!node) return nullptr;
    if (auto it = attrsOwn.find(node); it != attrsOwn.end()) return &it->second;
    if (auto it = attrsShared.find(node); it != attrsShared.end()) return &it->second;
    return nullptr;
  }
  // Where an object's attributes are written: (node, scope of their values, on a definition).
  struct AttrSite {
    uint32_t node, scope;
    bool definition;
  };
  std::vector<AttrSite> attrSites(Obj* o) {
    std::vector<AttrSite> r;
    auto parentOf = [&](uint32_t sc) { uint32_t p = s.scopes[sc].parent; return p == kNone32 ? sc : p; };
    if (isStmt(o)) {
      r.push_back({s.unwrap(static_cast<uint32_t>(o->a)), static_cast<uint32_t>(o->b), false});
    } else if (isExprHandle(o) && o->type != vpiSysFuncCall) {
      r.push_back({s.exprs[o->a].node, static_cast<uint32_t>(o->b), false});
    } else if (isScopeType(o->type)) {
      uint32_t sc = static_cast<uint32_t>(o->a);
      const Scope& scope = s.scopes[sc];
      if (o->type == vpiModule) {
        r.push_back({scope.defNode, sc, true});
        if (scope.instanceOf) r.push_back({scope.instanceOf, parentOf(sc), false});
        if (scope.instNode) r.push_back({scope.instNode, parentOf(sc), false});
      } else {
        r.push_back({scope.defNode, parentOf(sc), false});
      }
    } else if (isWholeObj(o)) {
      const Object& ob = s.objects[o->a];
      r.push_back({ob.node, ob.scope, false});
    } else {
      switch (o->type) {
        case vpiPort: {
        uint32_t sc = static_cast<uint32_t>(o->a);
        const PortInfo& p = s.modulePorts[sc][o->b];
        r.push_back({p.node, sc, false});
        // The connection of the instance: `.name(...)` of the port, or the one in its position.
        if (uint32_t inst = s.scopes[sc].instNode) {
          uint32_t k = 0;
          for (uint32_t c : s.ast.list(NodeId(inst))) {
            uint32_t u = s.unwrap(c);
            if (s.kind(u) == NodeKind::Range) continue;
            bool named = s.kind(u) == NodeKind::PortConn;
            if ((named && p.name.v && s.tokText(s.ast.mainToken(NodeId(u))) == s.symText(p.name)) || (!named && k == o->b))
              r.push_back({u, s.scopes[sc].parent, false});
            ++k;
          }
        }
        break;
      }
        case vpiContAssign: r.push_back({s.assigns[o->a].node, s.assigns[o->a].scope, false}); break;
        case vpiInitial:
        case vpiAlways: r.push_back({s.design.items[o->a].node, s.design.items[o->a].scope, false}); break;
        case vpiGate:
        case vpiSwitch:
        case vpiUdp: r.push_back({s.gates[o->a].node, s.gates[o->a].scope, false}); break;
        default: break;
      }
    }
    return r;
  }
  bool attrIterate(Obj* owner, std::vector<Obj*>& out) {
    if (owner->type == vpiAttribute) return fail("VPI-REL", "vpi_iterate: an attribute has no relationship 105 (vpiAttribute)");
    std::vector<std::pair<std::string, Obj*>> found;   // by name: a later one replaces an earlier one (3.8)
    for (const AttrSite& site : attrSites(owner)) {
      const std::vector<uint32_t>* specs = attrsAt(site.node);
      if (!specs) continue;
      for (uint32_t sp : *specs) {
        std::string name(s.tokText(s.ast.mainToken(NodeId(sp))));
        Obj* a = make(vpiAttribute, sp, (uint64_t(site.scope) << 1) | (site.definition ? 1 : 0), reinterpret_cast<uint64_t>(owner));
        auto it = std::find_if(found.begin(), found.end(), [&](auto& f) { return f.first == name; });
        if (it != found.end()) it->second = a;
        else found.emplace_back(name, a);
      }
    }
    for (auto& [name, a] : found) out.push_back(a);
    return true;
  }
  bool attrValue(Obj* o, Value& v, bool& isSigned, bool& isString) {
    uint32_t value = s.ast.lhs(NodeId(static_cast<uint32_t>(o->a)));
    isSigned = false;
    isString = false;
    if (!value) {   // 3.8: no value is 1
      v.v = LogicVec::fromInt(32, 1);
      isSigned = true;
      return true;
    }
    if (!s.constValue(static_cast<uint32_t>(o->b >> 1), value, v, true, &isSigned, &isString)) return fail("VPI-VALUE", "vpi_get_value: the attribute's value is not a constant");
    return true;
  }
  // ======================================================================================
  // UDP definitions (26.6.14): vpiUdpDefn a = udp; vpiTableEntry a = udp, b = row;
  // vpiIODecl a = udp, b = port, c = kUdp; vpiInitial a = udp, c = kUdp
  // ======================================================================================
  static constexpr uint64_t kUdp = 30, kModIo = 31;
  bool isUdpObj(Obj* o) const {
    return o->type == vpiUdpDefn || o->type == vpiTableEntry || ((o->type == vpiIODecl || o->type == vpiInitial) && o->c == kUdp);
  }
  bool udpHandle(int32_t type, Obj* ref, Obj*& out) {
    if (ref->type == vpiUdp && type == vpiUdpDefn) {
      const Gate& g = s.gates[ref->a];
      return out = g.kind == GateKind::Udp ? make(vpiUdpDefn, g.udp) : nullptr, true;
    }
    if (!isUdpObj(ref)) return false;
    const elab::Udp& u = s.udps[ref->a];
    if (ref->type == vpiUdpDefn && type == vpiInitial) return out = u.hasInitial ? make(vpiInitial, ref->a, 0, kUdp) : nullptr, true;
    if ((ref->type == vpiIODecl || ref->type == vpiTableEntry || ref->type == vpiInitial) && (type == vpiUdpDefn || type == vpiParent))
      return out = make(vpiUdpDefn, ref->a), true;
    return out = failObj("VPI-REL", std::string("vpi_handle: a ") + vpi::typeName(ref->type) + " has no relationship " + std::to_string(type)), true;
  }
  bool udpIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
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
    return fail("VPI-REL", std::string("vpi_iterate: a ") + vpi::typeName(ref->type) + " has no relationship " + std::to_string(type));
  }
  static size_t udpSymbols(const std::string& row) {
    size_t n = 0;
    for (size_t i = 0; i < row.size(); ++i) {
      char c = row[i];
      if (c == ':' || c == ' ') continue;
      if (c == '(') {   // an edge (vw) is one entry
        i = row.find(')', i);
        if (i == std::string::npos) break;
      }
      ++n;
    }
    return n;
  }
  bool udpGet(int32_t prop, Obj* o, int32_t& out) {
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
  bool udpStr(int32_t prop, Obj* o, std::string& out) {
    if (!isUdpObj(o)) return false;
    const elab::Udp& u = s.udps[o->a];
    if (prop == vpiFile) {
      int32_t line = 0;
      where(s.ast.mainToken(NodeId(u.node)), out, line);
      return true;
    }
    if (o->type == vpiUdpDefn && (prop == vpiDefName || prop == vpiName)) return out = std::string(s.symText(u.name)), true;
    if (o->type == vpiIODecl && prop == vpiName) return out = std::string(s.symText(u.portNames[o->b])), true;
    return fail("VPI-PROP", std::string("vpi_get_str: a ") + vpi::typeName(o->type) + " has no string property " + std::to_string(prop)), true;
  }
  // 26.6.14 a: a table entry reads as its decompilation (vpiStringVal) or its symbols' ASCII
  // values (vpiVectorVal); an initial statement reads as the initial value.
  bool udpValue(Obj* o, p_vpi_value out) {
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
        // first), 4k+2, 4k+3 in its bval (the layout VerA gives).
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
      fail("VPI-VALUE", "vpi_get_value: a table entry reads only as vpiStringVal or vpiVectorVal (IEEE 1364-2005 26.6.14)");
      return true;
    }
    if (o->type == vpiInitial) {
      Value v;
      v.v = LogicVec::fromBit(u.initial);
      format(v, false, 4, out, false, UINT64_MAX);
      return true;
    }
    fail("VPI-VALUE", std::string("vpi_get_value: a ") + vpi::typeName(o->type) + " has no value");
    return true;
  }
  // The IO declarations of a task or function (26.6.3): vpiIODecl a = its scope, b = the port.
  const auto* routineOf(uint32_t sc) const { return s.scopes[sc].routine == kNone32 ? nullptr : &s.routines[s.scopes[sc].routine]; }
  Obj* delayExpr(uint32_t scope, uint32_t node) {   // of `min:typ:max` the typical value, the one in use
    uint32_t e = s.unwrap(node);
    if (s.kind(e) == NodeKind::MinTypMax) e = s.ast.extra[s.ast.rhs(NodeId(e))];
    return nodeExpr(scope, e);
  }
  bool specifyHandle(int32_t type, Obj* ref, Obj*& out) {
    if (ref->type == vpiIODecl && ref->c == kModIo) {   // 26.6.4: of a module: a = its scope, b = the declaration
      const Object& ob = s.objects[ref->b];
      if (type == vpiExpr) return out = objHandle(static_cast<uint32_t>(ref->b)), true;
      if (type == vpiModule || type == vpiScope) return out = scopeHandle(static_cast<uint32_t>(ref->a)), true;
      if (type == vpiLeftRange || type == vpiRightRange) return out = ob.hasRange ? constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? ob.range.left : ob.range.right), true) : nullptr, true;
      return out = failObj("VPI-REL", "vpi_handle: an IO declaration has no relationship " + std::to_string(type)), true;
    }
    switch (ref->type) {
      case vpiIODecl: {
        const auto* r = routineOf(static_cast<uint32_t>(ref->a));
        if (type == vpiExpr) return out = objHandle(r->ports[ref->b]), true;
        if (type == vpiScope) return out = scopeHandle(static_cast<uint32_t>(ref->a)), true;
        if (type == vpiModule) return out = scopeHandle(moduleOf(static_cast<uint32_t>(ref->a))), true;
        if (type == vpiLeftRange || type == vpiRightRange) {
          const Object& ob = s.objects[r->ports[ref->b]];
          return out = ob.hasRange ? constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? ob.range.left : ob.range.right), true) : nullptr, true;
        }
        return false;
      }
      case vpiModPath: {
        const PathRt& p = s.paths[ref->a];
        if (type == vpiModule || type == vpiScope) return out = scopeHandle(moduleOf(p.scope)), true;
        if (type == vpiCondition) return out = p.condNode ? nodeExpr(p.scope, p.condNode) : nullptr, true;
        if (type == vpiModDataPathIn) return out = pathShape(p.node).data ? make(vpiPathTerm, ref->a, 0, 3) : nullptr, true;
        if (type == vpiDelay) {   // the delay as written: its first value (Table 14-3 orders the rest)
          std::span<const uint32_t> list = s.ast.list(NodeId(p.delayNode));
          if (list.size() > 1) return out = make(vpiOperation, p.delayNode, p.scope, 13), true;   // 26.3.4: a vpiListOp
          return out = list.empty() ? nullptr : delayExpr(p.scope, list[0]), true;
        }
        return false;
      }
      case vpiPathTerm: {
        const PathRt& p = s.paths[ref->a];
        if (type == vpiModPath) return out = make(vpiModPath, ref->a), true;
        if (type == vpiModule) return out = scopeHandle(moduleOf(p.scope)), true;
        if (type == vpiExpr) {
          PathShape sh = pathShape(p.node);
          const std::vector<uint32_t>& list = ref->c == 1 ? sh.ins : sh.outs;
          uint32_t n = ref->c == 3 ? sh.data : ref->b < list.size() ? list[ref->b] : 0;
          return out = n ? nodeExpr(p.scope, n) : nullptr, true;
        }
        return false;
      }
      case vpiTchk: {
        const TimingCheckRt& t = s.timingChecks[ref->a];
        TchkShape sh = tchkShape(t);
        if (type == vpiModule || type == vpiScope) return out = scopeHandle(moduleOf(t.scope)), true;
        if (type == vpiTchkRefTerm) return out = make(vpiTchkTerm, ref->a, 1), true;
        if (type == vpiTchkDataTerm) return out = sh.data ? make(vpiTchkTerm, ref->a, 2) : nullptr, true;
        if (type == vpiDelay) {   // the limits as written (26.3.4)
          std::vector<uint32_t> l = tchkLimits(t);
          if (l.size() > 1) return out = make(vpiOperation, ref->a, t.scope, 14), true;
          return out = l.empty() ? nullptr : delayExpr(t.scope, l[0]), true;
        }
        if (type == vpiTchkNotifier) return out = sh.notifier ? nodeExpr(t.scope, sh.notifier) : nullptr, true;
        return false;
      }
      case vpiTchkTerm: {
        const TimingCheckRt& t = s.timingChecks[ref->a];
        if (type == vpiTchk) return out = make(vpiTchk, ref->a), true;
        if (type == vpiModule) return out = scopeHandle(moduleOf(t.scope)), true;
        if (type == vpiCondition) {   // what follows `&&&`
          TchkShape sh = tchkShape(t);
          const uint32_t ev = ref->b == 1 ? sh.ref : sh.data;
          uint32_t cond = 0;
          int seen = 0;
          if (s.kind(ev) == NodeKind::TimingEvent)
            for (uint32_t c : s.ast.list(NodeId(ev)))
              if (NodeKind k = s.kind(c); k != NodeKind::Modifier && k != NodeKind::EdgeList && ++seen == 2) cond = c;
          return out = cond ? nodeExpr(t.scope, cond) : nullptr, true;
        }
        if (type == vpiExpr) {
          TchkShape sh = tchkShape(t);
          uint32_t sig = tchkSignal(ref->b == 1 ? sh.ref : sh.data).first;
          return out = sig ? nodeExpr(t.scope, sig) : nullptr, true;
        }
        return false;
      }
      default: return false;
    }
  }
  bool specifyIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
    if (type == vpiIODecl && ref->type == vpiModule) {
      for (uint32_t i = 0; i < s.objects.size(); ++i)
        if (s.objects[i].scope == ref->a && s.objects[i].portDecl && s.objects[i].dir != PortDir::None) out.push_back(make(vpiIODecl, ref->a, i, kModIo));
      return true;
    }
    if (type == vpiIODecl && (ref->type == vpiTask || ref->type == vpiFunction)) {
      if (const auto* r = routineOf(static_cast<uint32_t>(ref->a)))
        for (uint32_t i = 0; i < r->ports.size(); ++i) out.push_back(make(vpiIODecl, ref->a, i));
      return true;
    }
    if (ref->type == vpiTchk && type == vpiExpr) {   // 26.6.17 b: the arguments, the events as timing check terms
      const TimingCheckRt& t = s.timingChecks[ref->a];
      TchkShape sh = tchkShape(t);
      for (uint32_t c : s.ast.list(NodeId(t.node))) {
        uint32_t a = s.unwrap(c);
        if (s.kind(a) == NodeKind::EmptyArg) continue;
        if (a == sh.ref) out.push_back(make(vpiTchkTerm, ref->a, 1));
        else if (a == sh.data) out.push_back(make(vpiTchkTerm, ref->a, 2));
        else if (Obj* e = nodeExpr(t.scope, a)) out.push_back(e);
      }
      return true;
    }
    if (ref->type != vpiModPath || (type != vpiModPathIn && type != vpiModPathOut && type != vpiModDataPathIn)) return false;
    PathShape sh = pathShape(s.paths[ref->a].node);
    if (type == vpiModDataPathIn) {
      if (sh.data) out.push_back(make(vpiPathTerm, ref->a, 0, 3));
      return true;
    }
    const std::vector<uint32_t>& list = type == vpiModPathIn ? sh.ins : sh.outs;
    for (uint32_t i = 0; i < list.size(); ++i) out.push_back(make(vpiPathTerm, ref->a, i, type == vpiModPathIn ? 1 : 2));
    return true;
  }
  bool specifyGet(int32_t prop, Obj* o, int32_t& out) {
    switch (o->type) {
      case vpiIODecl: {
        const auto* r = o->c == kModIo ? nullptr : routineOf(static_cast<uint32_t>(o->a));
        const Object& ob = s.objects[r ? r->ports[o->b] : o->b];
        PortDir d = r ? r->portDirs[o->b] : ob.dir;
        switch (prop) {
          case vpiDirection: return out = d == PortDir::Output ? vpiOutput : d == PortDir::Inout ? vpiInout : vpiInput, true;
          case vpiSize: return out = static_cast<int32_t>(ob.width), true;
          case vpiSigned: return out = ob.isSigned || ob.kind == ObjKind::Real || (ob.kind == ObjKind::Var && ob.var == VarType::Integer), true;
          case vpiScalar: return out = ob.width == 1, true;
          case vpiVector: return out = ob.width > 1, true;
          default: return false;
        }
      }
      case vpiModPath: {
        PathShape sh = pathShape(s.paths[o->a].node);
        if (prop == vpiPathType) return out = sh.full ? vpiPathFull : vpiPathParallel, true;
        if (prop == vpiPolarity) return out = sh.polarity, true;
        if (prop == vpiDataPolarity) return out = sh.dataPolarity, true;
        if (prop == vpiModPathHasIfNone) return out = s.paths[o->a].ifnone, true;
        return false;
      }
      case vpiPathTerm: {
        PathShape sh = pathShape(s.paths[o->a].node);
        if (prop == vpiDirection) return out = o->c == 2 ? vpiOutput : vpiInput, true;
        if (prop == vpiEdge) return out = o->c == 1 ? sh.edge : vpiNoEdge, true;
        return false;
      }
      case vpiTchkTerm: {
        const TimingCheckRt& t = s.timingChecks[o->a];
        TchkShape sh = tchkShape(t);
        if (prop == vpiEdge) return out = tchkSignal(o->b == 1 ? sh.ref : sh.data).second, true;
        return false;
      }
      default: return false;
    }
  }
  // 27.8 / 27.29 on a module path (1, 2, 3, 6 or 12 delays, Table 14-3 order) or a timing
  // check (as many limits as it has). True when `o` is one of them.
  bool specifyDelays(Obj* o, p_vpi_delay d, bool put) {
    const char* routine = put ? "vpi_put_delays" : "vpi_get_delays";
    int k = d->no_of_delays;
    int per = (d->mtm_flag ? 3 : 1) * (d->pulsere_flag ? 3 : 1);
    if (o->type == vpiModPath) {
      if (k != 1 && k != 2 && k != 3 && k != 6 && k != 12) {
        fail("VPI-DELAY", std::string(routine) + ": a module path has 1, 2, 3, 6 or 12 delays (Verilog-AMS 12.11, 12.29)");
        return true;
      }
      PathRt& p = s.paths[o->a];
      if (!put) {
        uint64_t low[12], typical[12], high[12];   // as written, in the order of Table 14-3
        {
          std::vector<uint64_t> a, b, c;
          for (uint32_t n : s.ast.list(NodeId(p.delayNode))) {
            const uint64_t t = constTicks(p.scope, s.unwrap(n), 0);
            const Mtm m = written(p.scope, n, t);
            a.push_back(m.min), b.push_back(t), c.push_back(m.max);
          }
          if (a.empty()) a = b = c = {0};
          s.spreadDelays(a, low), s.spreadDelays(b, typical), s.spreadDelays(c, high);
        }
        for (int i = 0; i < k; ++i)
          for (int j = 0; j < per; ++j) {
            int which = d->pulsere_flag ? j / (d->mtm_flag ? 3 : 1) : 0;   // 0 delay, 1 reject, 2 error
            uint64_t ticks = p.delay[i];
            const Mtm m = mtmOf(o, i, Mtm::of({low[i], typical[i], high[i]}, ticks));
            if (d->mtm_flag) ticks = j % 3 == 0 ? m.min : j % 3 == 1 ? m.typ : m.max;
            if (which && !p.limits.empty()) ticks = p.limits[static_cast<size_t>((which - 1) * 12 + i)];
            s_vpi_time& t = d->da[i * per + j];
            t.type = d->time_type;
            fillTime(t, ticks, p.scope);
          }
        return true;
      }
      std::vector<uint64_t> v(static_cast<size_t>(k)), rej(static_cast<size_t>(k)), errl(static_cast<size_t>(k));
      int typ = d->mtm_flag ? 1 : 0, stride = d->mtm_flag ? 3 : 1;
      for (int i = 0; i < k; ++i) {
        const size_t at = static_cast<size_t>(i);
        v[at] = putTicks(d, static_cast<size_t>(i * per + typ), p.scope, p.delay[i]);
        if (d->pulsere_flag) {
          rej[at] = putTicks(d, static_cast<size_t>(i * per + stride + typ), p.scope, p.limits.empty() ? p.delay[i] : p.limits[at]);
          errl[at] = putTicks(d, static_cast<size_t>(i * per + 2 * stride + typ), p.scope, p.limits.empty() ? p.delay[i] : p.limits[12 + at]);
        }
      }
      uint64_t d12[12], r12[12], e12[12];
      s.spreadDelays(v, d12);
      if (d->mtm_flag) {
        std::vector<uint64_t> lo(v.size()), hi(v.size());
        for (int i = 0; i < k; ++i) lo[static_cast<size_t>(i)] = putTicks(d, static_cast<size_t>(i * per), p.scope, p.delay[i]), hi[static_cast<size_t>(i)] = putTicks(d, static_cast<size_t>(i * per + 2), p.scope, p.delay[i]);
        uint64_t lo12[12], hi12[12];
        s.spreadDelays(lo, lo12), s.spreadDelays(hi, hi12);
        for (int i = 0; i < 12; ++i) putMtm_[{o->type, o->a, i}] = {lo12[i], d12[i], hi12[i]};
      } else {
        for (int i = 0; i < 12; ++i) putMtm_.erase({o->type, o->a, i});
      }
      if (d->pulsere_flag) {
        s.spreadDelays(rej, r12);
        s.spreadDelays(errl, e12);
      }
      for (uint32_t q : pathGroup(static_cast<uint32_t>(o->a))) {
        PathRt& pq = s.paths[q];
        if (!d->pulsere_flag && pq.limits.empty()) {   // 27.30: the pulse limits stay what they were: the old delays
          pq.limits.assign(pq.delay, pq.delay + 12);
          pq.limits.insert(pq.limits.end(), pq.delay, pq.delay + 12);
        }
        std::copy(d12, d12 + 12, pq.delay);
        if (d->pulsere_flag) {
          pq.limits.assign(r12, r12 + 12);
          pq.limits.insert(pq.limits.end(), e12, e12 + 12);
        }
      }
      return true;
    }
    if (o->type == vpiInterModPath) {   // 2 or 3 delays (12.11, 12.29)
      if (k != 2 && k != 3) {
        fail("VPI-DELAY", std::string(routine) + ": an inter-module path has 2 or 3 delays (Verilog-AMS 12.11, 12.29)");
        return true;
      }
      InterMod& im = interMods[o->a];
      uint32_t scope = im.inScope;
      if (!put) {
        for (int i = 0; i < k; ++i) setDelay(d, i, mtmOf(o, i, Mtm::all(im.delay[i])), scope);
        return true;
      }
      int typ = d->mtm_flag ? 1 : 0;
      for (int i = 0; i < k; ++i) {
        const uint64_t old = im.delay[i];
        im.delay[i] = putTicks(d, static_cast<size_t>(i * per + typ), scope, old);
        notePut(o, i, d, scope, im.delay[i], old);
      }
      if (k == 2) im.delay[2] = std::min(im.delay[0], im.delay[1]);
      // From now on what leaves the output port takes this time into the input port (as an SDF INTERCONNECT, IEEE 1364-2005 16.2.4).
      uint32_t from = s.modulePorts[im.outScope][im.outPort].obj, to = s.modulePorts[im.inScope][im.inPort].obj;
      if (from != kNone32 && to != kNone32)
        for (ContAssign& a : s.assigns)
          if (a.isPort && a.pathOut == kNone32 && s.lvals[a.lval].obj != kNone32 && s.rep(s.lvals[a.lval].obj) == s.rep(to))
            s.spreadDelays({im.delay[0], im.delay[1], im.delay[2]}, s.loadDelay(a, from, 0, 0).ticks);
      return true;
    }
    if (o->type == vpiPort || o->type == vpiPortBit) {   // 26.6.5: the delay of a module's input port (mipd)
      const uint32_t sc = static_cast<uint32_t>(o->a), port = static_cast<uint32_t>(o->b);
      const uint32_t obj = s.modulePorts[sc][port].obj;
      if (k < 1 || k > 3) {
        fail("VPI-DELAY", std::string(routine) + ": a port has 1, 2 or 3 delays");
        return true;
      }
      if (obj == kNone32 || portDirection(sc, port) == vpiOutput) {
        fail("VPI-DELAY", std::string(routine) + ": only an input or inout port has a delay (IEEE 1364-2005 26.6.5)");
        return true;
      }
      const uint32_t lo = o->type == vpiPortBit ? static_cast<uint32_t>(o->c - 1) : 0, width = o->type == vpiPortBit ? 1 : 0;
      ContAssign* into = nullptr;
      for (ContAssign& a : s.assigns)
        if (a.isPort && a.pathOut == kNone32 && s.lvals[a.lval].obj != kNone32 && s.rep(s.lvals[a.lval].obj) == s.rep(obj) && s.moduleOfScope(s.objects[s.lvals[a.lval].obj].scope) == sc) into = &a;
      if (!into) {
        fail("VPI-DELAY", std::string(routine) + ": nothing is connected to the port, so it has no delay");
        return true;
      }
      const LoadDelay* have = nullptr;
      for (const LoadDelay& l : into->loads)
        if (l.src == kNone32 && l.lo == lo && l.width == width) have = &l;
      if (!put) {
        for (int i = 0; i < k; ++i) setDelay(d, i, have ? have->ticks[i] : 0, sc);
        return true;
      }
      const int typ = d->mtm_flag ? 1 : 0;
      std::vector<uint64_t> v;
      for (int i = 0; i < k; ++i) v.push_back(putTicks(d, static_cast<size_t>(i * per + typ), sc, have ? have->ticks[i] : 0));
      s.spreadDelays(v, s.loadDelay(*into, kNone32, lo, width).ticks);
      return true;
    }
    if (o->type == vpiTchk) {
      TimingCheckRt& t = s.timingChecks[o->a];
      TchkShape sh = tchkShape(t);
      if (k != sh.limits) {
        fail("VPI-DELAY", std::string(routine) + ": this timing check has " + std::to_string(sh.limits) + " limit" + (sh.limits == 1 ? "" : "s") + " (Verilog-AMS 12.11, 12.29)");
        return true;
      }
      if (!put) {
        const std::vector<uint32_t> nodes = tchkLimits(t);
        for (int i = 0; i < k; ++i) setDelay(d, i, mtmOf(o, i, written(t.scope, static_cast<size_t>(i) < nodes.size() ? nodes[static_cast<size_t>(i)] : 0, limitOf(t, i))), t.scope);
        return true;
      }
      sim::TimingCheckSpec sp = t.check.spec();
      int typ = d->mtm_flag ? 1 : 0;
      for (int i = 0; i < k; ++i) {
        uint64_t ticks = putTicks(d, static_cast<size_t>(i * per + typ), t.scope, limitOf(t, i));
        notePut(o, i, d, t.scope, ticks, limitOf(t, i));
        if (tchkType(t) == vpiWidth) sp.limit = ticks;
        else if (tchkType(t) == vpiNoChange) (i == 0 ? sp.startOffset : sp.limit2) = ticks;
        else (i == 0 ? sp.limit : sp.limit2) = ticks;
      }
      t.check = sim::TimingCheck(sp);
      return true;
    }
    return false;
  }

  Obj* handle(int32_t type, Obj* ref) override {
    if (ref && ref->frame) {
      if (type == vpiFrame) return ref->frame;
      return ofFrame(ref->frame, handle(type, ref->ref));
    }
    if (ref && ref->type == vpiFrame) return frameRelation(type, ref);
    if (type == vpiFrame && !ref) {
      const std::shared_ptr<dig::Frame> active = activeFrame();
      return active ? frameHandle(active) : nullptr;
    }
    if (Obj* r = nullptr; ref && passHandleOf(type, ref, r)) return r;
    if (ref && ref->type == vpiAttribute) {
      if (type == vpiParent) return reinterpret_cast<Obj*>(ref->c);
      return failObj("VPI-REL", "vpi_handle: an attribute has no relationship " + std::to_string(type));
    }
    if (Obj* r = nullptr; ref && udpHandle(type, ref, r)) return r;
    if (Obj* r = nullptr; ref && evSelHandle(type, ref, r)) return r;
    if (Obj* r = nullptr; ref && specifyHandle(type, ref, r)) return r;
    if (ref && ((ref->type == vpiSysTaskCall && isStmt(ref)) || (ref->type == vpiSysFuncCall && ref->c == 2)) && type == vpiUserSystf)
      return nullptr;   // a built-in system task or function was not registered
    if (ref && ref->type == vpiFuncCall && isExprHandle(ref) && type == vpiFunction)   // 26.6.18: the function a call calls
      return scopeHandle(s.routines[s.exprs[ref->a].a].scope);
    if (!ref) {
      if (type == vpiSysTfCall) {
        if (callStack.empty()) return nullptr;
        uint32_t site = callStack.back();
        return make(sites[site].expr == kNone32 ? vpiSysTaskCall : vpiSysFuncCall, site);
      }
      if (type == vpiActiveTimeFormat) {
        if (s.activeTimeformat.first == kNone32) return nullptr;
        return stmtHandle(s.activeTimeformat.second, s.activeTimeformat.first);
      }
      return failObj("VPI-ARG", "vpi_handle: no relationship of type " + std::to_string(type) + " from NULL");
    }
    if (isStmt(ref)) {
      if (ref->type == vpiCaseItem) {
        if (type == vpiStmt) {
          uint32_t n = static_cast<uint32_t>(ref->a);
          uint32_t st = s.kind(n) == NodeKind::CaseDefault ? s.ast.lhs(NodeId(n)) : s.ast.list(NodeId(n)).back();
          return stmtHandle(st, static_cast<uint32_t>(ref->b));
        }
        return failObj("VPI-REL", "vpi_handle: a case item has no relationship " + std::to_string(type));
      }
      return stmtRelation(type, ref);
    }
    if (ref->c == 8 && isSyntax(ref)) {   // the timing of an assignment: a delay, event or repeat control
      uint32_t n = static_cast<uint32_t>(ref->a), sc = static_cast<uint32_t>(ref->b);
      if (type == vpiDelay && ref->type == vpiDelayControl) {
        std::span<const uint32_t> d = s.ast.list(NodeId(n));
        return d.empty() ? nullptr : nodeExpr(sc, d[0]);
      }
      if (type == vpiCondition && ref->type == vpiEventControl) return eventCondition(n, sc);
      if (type == vpiStmt && ref->type != vpiRepeatControl) return nullptr;   // an intra-assignment delay or event control controls no statement of its own
      if (ref->type == vpiRepeatControl) {
        if (type == vpiExpr) return nodeExpr(sc, s.ast.lhs(NodeId(n)));
        if (type == vpiEventControl) return make(vpiEventControl, s.ast.rhs(NodeId(n)), sc, 8);
      }
      return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " here");
    }
    if (ref->type == vpiOperation && (ref->c == 9 || ref->c == 10)) {
      if (type == vpiModule || type == vpiScope) return scopeHandle(type == vpiModule ? moduleOf(static_cast<uint32_t>(ref->b)) : static_cast<uint32_t>(ref->b));
      return failObj("VPI-REL", "vpi_handle: an event expression has no relationship " + std::to_string(type));
    }
    if (isObjType(ref->type)) {
      if (isExprHandle(ref)) {   // a vpiVarSelect or vpiMemoryWord of an expression
        if (type == vpiParent) return objHandle(s.exprs[ref->a].a);
        if (type == vpiIndex) return exprHandle(s.extra[s.exprs[ref->a].b + s.extra[s.exprs[ref->a].b]], static_cast<uint32_t>(ref->b));   // the rightmost index
        if (type == vpiModule) return scopeHandle(moduleOf(static_cast<uint32_t>(ref->b)));
        return failObj("VPI-REL", "vpi_handle: no such relationship from a select");
      }
      uint32_t id = static_cast<uint32_t>(ref->a);
      const Object& o = s.objects[id];
      switch (type) {
        case vpiModule: return scopeHandle(moduleOf(o.scope));
        case vpiScope: return scopeHandle(o.scope);
        case vpiParent:
          if (ref->c && ref->b == 0) return objHandle(id);
          if (ref->b) return ref->c ? elemHandle(id, static_cast<uint32_t>(ref->c - 1)) : objHandle(id);
          return failObj("VPI-REL", "vpi_handle: a whole net or variable has no parent (only a select has one)");
        case vpiSimNet:   // 26.6.6 o: the one net of those that are joined (12.3.10)
          if (o.kind != ObjKind::Net) break;
          return ref->b ? make(vpiNetBit, s.rep(id), ref->b, ref->c) : ref->c ? elemHandle(s.rep(id), static_cast<uint32_t>(ref->c - 1)) : objHandle(s.rep(id));
        case vpiDelay:
          if (o.kind != ObjKind::Net) break;
          return s.netDelays.count(id) ? delayHandle(4, id) : nullptr;
        case vpiExpr:   // 26.6.7 k: the value a declaration assigns
          if (o.kind == ObjKind::Net || o.kind == ObjKind::Event) break;
          for (uint32_t i : s.scopes[o.scope].items)
            if (const elab::Item& it = s.design.items[i]; it.kind == elab::Item::VarInit && it.aux == id) return nodeExpr(o.scope, s.ast.list(NodeId(it.node)).back());
          return nullptr;
        case vpiIndex: {
          if (ref->c == 0 && ref->b == 0) return nullptr;
          int64_t idx;
          if (ref->b) {
            int64_t off = static_cast<int64_t>(ref->b) - 1;
            idx = o.range.left >= o.range.right ? o.range.right + off : o.range.right - off;
          } else {
            std::string suf = elemSuffix(id, static_cast<uint32_t>(ref->c - 1));
            idx = std::strtoll(suf.c_str() + suf.rfind('[') + 1, nullptr, 10);
          }
          return constHandle(LogicVec::fromInt(32, idx), true);
        }
        case vpiLeftRange:
        case vpiRightRange: {
          if (ref->b) return nullptr;
          if (isArray(ref)) {
            const Dim& d = o.dims.back();   // 26.6.8 f: the rightmost range
            return constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? d.left : d.right), true);
          }
          if (o.kind == ObjKind::Real || o.kind == ObjKind::Event) return failObj("VPI-REL", "vpi_handle: a real or an event has no range");
          if (o.kind == ObjKind::Var && o.var != VarType::Reg) return nullptr;   // 26.6.8 f: only an array of variables
          return constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? o.range.left : o.range.right), true);
        }
        default: break;
      }
      return failObj("VPI-REL", std::string("vpi_handle: a ") + (vpi::typeName(ref->type) ? vpi::typeName(ref->type) : "object") + " has no relationship " + std::to_string(type));
    }
    if (isScopeType(ref->type)) {
      uint32_t sc = static_cast<uint32_t>(ref->a);
      const Scope& scope = s.scopes[sc];
      switch (type) {
        case vpiModule:
          if (ref->type == vpiModule) {
            uint32_t p = scope.parent;
            while (p != kNone32 && p != 0 && s.scopes[p].kind != ScopeKind::Module) p = s.scopes[p].parent;
            return p == kNone32 || p == 0 ? nullptr : scopeHandle(p);
          }
          return scopeHandle(moduleOf(sc));
        case vpiScope: {
          uint32_t p = scope.parent;
          return p == kNone32 || p == 0 ? nullptr : scopeHandle(p);
        }
        case vpiModuleArray:
          if (ref->type == vpiModule && scope.arrayCount) {
            for (uint32_t c : s.scopes[scope.parent].children)
              if (s.scopes[c].instanceOf == scope.instanceOf && s.scopes[c].arrayPos == 0) return make(vpiModuleArray, c);
          }
          return nullptr;
        case vpiIndex:
          if (ref->type == vpiModule && scope.arrayCount) return constHandle(LogicVec::fromInt(32, scope.arrayIndex), true);
          if (ref->type == vpiGenScope && genMember(sc)) return constHandle(LogicVec::fromInt(32, scope.genvarValue), true);
          return nullptr;
        case vpiGenScopeArray:
          if (ref->type == vpiGenScope && genMember(sc)) return make(vpiGenScopeArray, genElements(sc).front());
          return nullptr;
        case vpiStmt:
          if (ref->type == vpiTask || ref->type == vpiFunction) {
            std::span<const uint32_t> kids = s.ast.list(NodeId(scope.defNode));
            return kids.empty() ? nullptr : stmtHandle(kids.back(), sc);
          }
          break;
        case vpiLeftRange:   // 26.6.18: of a function's result
        case vpiRightRange:
          if (ref->type == vpiFunction && scope.routine != kNone32 && s.routines[scope.routine].result != kNone32) {
            const Object& r = s.objects[s.routines[scope.routine].result];
            return r.hasRange ? constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? r.range.left : r.range.right), true) : nullptr;
          }
          break;
        default: break;
      }
      return failObj("VPI-REL", "vpi_handle: a scope has no relationship " + std::to_string(type));
    }
    switch (ref->type) {
      case vpiModuleArray: {
        const Scope& first = s.scopes[ref->a];
        if (type == vpiModule || type == vpiScope) {
          uint32_t p = first.parent;
          return p == kNone32 || p == 0 ? nullptr : scopeHandle(p);
        }
        if (type == vpiLeftRange || type == vpiRightRange) {
          std::vector<uint32_t> el = arrayElements(static_cast<uint32_t>(ref->a));
          int64_t a = s.scopes[el.front()].arrayIndex, b = s.scopes[el.back()].arrayIndex;
          return constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? a : b), true);
        }
        if (type == vpiExpr) {
          // The connections of the array: a list operation.
          return make(vpiOperation, ref->a, 0, 3);
        }
        return failObj("VPI-REL", "vpi_handle: a module array has no relationship " + std::to_string(type));
      }
      case vpiGenScopeArray: {
        uint32_t first = static_cast<uint32_t>(ref->a), p = s.scopes[first].parent;
        if (type == vpiModule) return scopeHandle(moduleOf(p));
        if (type == vpiScope || type == vpiParent) return p == kNone32 || p == 0 ? nullptr : scopeHandle(p);
        return failObj("VPI-REL", "vpi_handle: a generate scope array has no relationship " + std::to_string(type));
      }
      case vpiRange: {   // one declared dimension of an array (b = dimension + 1)
        const Dim& d = s.objects[ref->a].dims[ref->b - 1];
        if (type == vpiLeftRange || type == vpiRightRange) return constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? d.left : d.right), true);
        if (type == vpiParent) return objHandle(static_cast<uint32_t>(ref->a));
        return failObj("VPI-REL", "vpi_handle: a range has no relationship " + std::to_string(type));
      }
      case vpiParamAssign:
      case vpiDefParam: {
        const Param& p = s.params[ref->a];
        if (type == vpiLhs) return make(vpiParameter, ref->a);
        if (type == vpiRhs) return p.valueNode ? nodeExpr(p.valueScope, p.valueNode) : nullptr;
        if (type == vpiModule) return scopeHandle(moduleOf(ref->type == vpiDefParam ? p.valueScope : p.scope));
        return failObj("VPI-REL", "vpi_handle: a parameter assignment has no relationship " + std::to_string(type));
      }
      case vpiParameter:
      case vpiSpecParam:
        if (type == vpiModule) return scopeHandle(moduleOf(s.params[ref->a].scope));
        if (type == vpiExpr) return s.params[ref->a].valueNode ? nodeExpr(s.params[ref->a].valueScope == kNone32 ? s.params[ref->a].scope : s.params[ref->a].valueScope, s.params[ref->a].valueNode) : nullptr;
        if (type == vpiScope) return scopeHandle(s.params[ref->a].scope);
        if (type == vpiLeftRange || type == vpiRightRange) {
          const Param& p = s.params[ref->a];
          if (!p.hasRange) return nullptr;
          return constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? p.range.left : p.range.right), true);
        }
        return failObj("VPI-REL", "vpi_handle: a parameter has no relationship " + std::to_string(type));
      case vpiPort: {
        uint32_t sc = static_cast<uint32_t>(ref->a);
        const PortInfo& p = s.modulePorts[sc][ref->b];
        if (type == vpiModule || type == vpiScope) return scopeHandle(sc);
        if (type == vpiLowConn) {
          if (p.obj != kNone32) return objHandle(p.obj);
          return p.exprNode ? nodeExpr(sc, p.exprNode) : nullptr;   // 26.6.5 g: none for a null port
        }
        if (type == vpiHighConn) {
          for (const elab::PortBinding& pb : s.scopes[sc].bindings)
            if (pb.port == ref->b && pb.actual) return actualHandle(s.scopes[sc].parent, pb.actual);
          return nullptr;
        }
        return failObj("VPI-REL", "vpi_handle: a port has no relationship " + std::to_string(type));
      }
      case vpiPortBit: {
        const uint32_t sc = static_cast<uint32_t>(ref->a), port = static_cast<uint32_t>(ref->b), bit = static_cast<uint32_t>(ref->c - 1);
        if (type == vpiParent) return make(vpiPort, sc, port);
        if (type == vpiModule || type == vpiScope) return scopeHandle(sc);
        const PortInfo& p = s.modulePorts[sc][port];
        if (type == vpiLowConn) return p.obj != kNone32 ? bitHandle({p.obj, 0, 0, s.objects[p.obj].width}, bit) : exprBit(lowExpr(sc, port), bit);
        if (type == vpiHighConn) {   // a complex connection has no bits: the whole
          Obj* b = exprBit(highExpr(sc, port), bit);
          return b ? b : handle(vpiHighConn, make(vpiPort, sc, port));
        }
        return failObj("VPI-REL", "vpi_handle: a port bit has no relationship " + std::to_string(type));
      }
      case vpiContAssignBit: {   // 26.6.24: a = the assignment, b = bit + 1
        Obj* whole = make(vpiContAssign, ref->a);
        return type == vpiParent ? whole : handle(type, whole);
      }
      case vpiGate:
      case vpiSwitch:
      case vpiUdp:
        if (type == vpiModule || type == vpiScope) return scopeHandle(s.gates[ref->a].scope);
        if (type == vpiDelay) return delayHandle(1, static_cast<uint32_t>(ref->a));
        return failObj("VPI-REL", "vpi_handle: a primitive has no relationship " + std::to_string(type));
      case vpiPrimTerm: {
        const Gate& g = s.gates[ref->a];
        if (type == vpiPrimitive || type == vpiParent) return primHandle(static_cast<uint32_t>(ref->a));
        if (type == vpiExpr) {
          uint32_t t = static_cast<uint32_t>(ref->b - 1);
          if (t < g.outputs.size()) return lvalHandle(g.outputs[t], g.scope);
          return exprHandle(g.inputs[t - g.outputs.size()], g.scope);
        }
        return failObj("VPI-REL", "vpi_handle: a terminal has no relationship " + std::to_string(type));
      }
      case vpiContAssign: {
        const ContAssign& a = s.assigns[ref->a];
        if (type == vpiDelay) return delayHandle(2, static_cast<uint32_t>(ref->a));
        if (type == vpiModule || type == vpiScope) return scopeHandle(moduleOf(a.scope));
        if (type == vpiRhs) return exprHandle(a.expr, a.scope);
        if (type == vpiLhs) return lvalHandle(a.lval, a.scope);
        return failObj("VPI-REL", "vpi_handle: a continuous assignment has no relationship " + std::to_string(type));
      }
      case vpiInitial:
      case vpiAlways: {
        const elab::Item& it = s.design.items[ref->a];
        if (type == vpiModule || type == vpiScope) return scopeHandle(moduleOf(it.scope));
        if (type == vpiStmt) {
          if (ref->type == vpiAlways && s.ast.lhs(NodeId(it.node))) return make(vpiEventControl, it.node, it.scope, kAlwaysCtl);
          return stmtHandle(ref->type == vpiAlways ? s.ast.rhs(NodeId(it.node)) : s.ast.lhs(NodeId(it.node)), it.scope);
        }
        return failObj("VPI-REL", "vpi_handle: a process has no relationship " + std::to_string(type));
      }
      case vpiSysTaskCall:
      case vpiSysFuncCall: {
        if (ref->c == 2) return failObj("VPI-REL", "vpi_handle: a built-in system function call has no relationship here");
        const Site& st = sites[ref->a];
        if (type == vpiScope) return scopeHandle(st.scope);
        if (type == vpiModule) return scopeHandle(moduleOf(st.scope));
        if (type == vpiUserSystf) return V().systfs()[st.systf].handle;
        return failObj("VPI-REL", "vpi_handle: a system task or function call has no relationship " + std::to_string(type));
      }
      case vpiSchedEvent:
        if (type == vpiExpr || type == vpiParent) return objHandle(static_cast<uint32_t>(ref->b >> 32));
        return failObj("VPI-REL", "vpi_handle: a scheduled event has no relationship " + std::to_string(type));
      default: break;
    }
    if (isExprHandle(ref)) {
      const Expr& x = s.exprs[ref->a];
      if (type == vpiParent && (x.op == EOp::PartSel || x.op == EOp::BitSel || x.op == EOp::IdxPartSel)) return exprHandle(x.a, static_cast<uint32_t>(ref->b));
      if (type == vpiIndex && x.op == EOp::BitSel) return exprHandle(x.b, static_cast<uint32_t>(ref->b));
      if (type == vpiBaseExpr && x.op == EOp::IdxPartSel) return exprHandle(x.b, static_cast<uint32_t>(ref->b));   // 26.6.25
      if (type == vpiWidthExpr && x.op == EOp::IdxPartSel) return constHandle(LogicVec::fromInt(32, static_cast<int32_t>(x.width)), true);
      if (type == vpiModule) return scopeHandle(moduleOf(static_cast<uint32_t>(ref->b)));   // (no vpiScope: Verilog-AMS 11.6.19)
      if ((type == vpiLeftRange || type == vpiRightRange) && x.op == EOp::PartSel && x.node && s.kind(s.unwrap(x.node)) == NodeKind::RangeSelect)   // 26.6.26: as written
        return nodeExpr(static_cast<uint32_t>(ref->b), s.ast.extra[s.ast.rhs(NodeId(s.unwrap(x.node))) + (type == vpiRightRange)]);
      if (type == vpiLeftRange && x.op == EOp::PartSel) return constHandle(LogicVec::fromInt(32, static_cast<int32_t>(x.b) + x.width - 1), true);
      if (type == vpiRightRange && x.op == EOp::PartSel) return constHandle(LogicVec::fromInt(32, static_cast<int32_t>(x.b)), true);
      return failObj("VPI-REL", "vpi_handle: an expression has no relationship " + std::to_string(type));
    }
    return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from this object");
  }
  Obj* constHandle(const LogicVec& v, bool isSigned) {
    uint32_t e = s.addConst(v, isSigned, 0);
    return make(vpiConstant, e, 0, 1);
  }
  // Primitive instances: s.gates (b = 0), and the bidirectional switches s.switches (vpiSwitch,
  // b = 1; the terminals of one: c = 1). Both hold one entry for each instance of an array,
  // in the order of its range: they share the InstanceBody node.
  bool isPrim(const Obj* o) const { return o->type == vpiGate || o->type == vpiSwitch || o->type == vpiUdp; }
  bool isPass(const Obj* o) const { return ((o->type == vpiSwitch || o->type == vpiSwitchArray) && o->b == 1) || (o->type == vpiPrimTerm && o->c == 1); }
  uint32_t primNode(const Obj* o) const { return isPass(o) ? s.switches[o->a].node : s.gates[o->a].node; }
  uint32_t primScope(const Obj* o) const { return isPass(o) ? s.switches[o->a].scope : s.gates[o->a].scope; }
  uint32_t primRange(uint32_t body) const {   // the Range of an array of instances, or 0
    for (uint32_t c : s.ast.list(NodeId(body)))
      if (s.kind(c) == NodeKind::Range) return c;
    return 0;
  }
  bool primDim(const Obj* o, Dim& d) {
    uint32_t r = primRange(primNode(o));
    s.quiet++;
    bool ok = r && s.evalRange(primScope(o), r, d);
    s.quiet--;
    return ok;
  }
  std::vector<uint32_t> primSiblings(const Obj* o) const {   // every instance written with `o`
    std::vector<uint32_t> r;
    const uint32_t node = primNode(o), sc = primScope(o);
    const size_t n = isPass(o) ? s.switches.size() : s.gates.size();
    for (uint32_t i = 0; i < n; ++i)
      if (isPass(o) ? s.switches[i].node == node && s.switches[i].scope == sc : s.gates[i].node == node && s.gates[i].scope == sc) r.push_back(i);
    return r;
  }
  bool primIndex(const Obj* o, int64_t& index) {
    Dim d;
    if (!primDim(o, d)) return false;
    std::vector<uint32_t> all = primSiblings(o);
    const int64_t k = std::find(all.begin(), all.end(), static_cast<uint32_t>(o->a)) - all.begin();
    index = d.left >= d.right ? d.left - k : d.left + k;
    return true;
  }
  static bool isPrimArray(int32_t t) { return t == vpiGateArray || t == vpiSwitchArray || t == vpiUdpArray; }
  Obj* passHandle(uint32_t i) { return make(vpiSwitch, i, 1); }
  Obj* memberOf(Obj* array, uint32_t i) { return array->b ? passHandle(i) : primHandle(i); }   // an array's handle: a = its first instance, b as there
  Obj* arrayOfPrim(Obj* prim) {
    if (!primRange(primNode(prim))) return nullptr;
    return make(prim->type == vpiGate ? vpiGateArray : prim->type == vpiUdp ? vpiUdpArray : vpiSwitchArray, primSiblings(prim).front(), prim->b);
  }
  Obj* firstPrim(Obj* array) { return memberOf(array, static_cast<uint32_t>(array->a)); }
  int32_t passType(const Obj* o) const {
    const SwitchRt& w = s.switches[o->a];
    if (w.ctl == kNone32) return w.resistive ? vpiRtranPrim : vpiTranPrim;
    return w.activeHigh ? (w.resistive ? vpiRtranif1Prim : vpiTranif1Prim) : (w.resistive ? vpiRtranif0Prim : vpiTranif0Prim);
  }
  uint32_t passTerms(const Obj* o) const { return s.switches[o->a].ctl == kNone32 ? 2 : 3; }
  std::vector<uint32_t> termNodes(uint32_t body) const {
    std::vector<uint32_t> r;
    for (uint32_t c : s.ast.list(NodeId(body)))
      if (s.kind(c) != NodeKind::Range) r.push_back(c);
    return r;
  }
  Obj* termHandle(const Terminal& t) {
    const Object& o = s.objects[t.obj];
    if (o.width == 1 && !o.hasRange) return o.dims.empty() ? objHandle(t.obj) : elemHandle(t.obj, t.elem);
    return make(o.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, t.obj, static_cast<uint64_t>(t.lo) + 1, o.dims.empty() ? 0 : t.elem + 1);
  }
  std::string primName(Obj* o) {
    uint32_t tok = s.ast.mainToken(NodeId(primNode(o)));
    if (s.tokKind(tok) != TK::Identifier) return {};
    std::string n(identName(s.tokText(tok)));
    if (int64_t i = 0; !isPrimArray(o->type) && primIndex(o, i)) n += "[" + std::to_string(i) + "]";
    return n;
  }
  // What a pass switch answers instead of the code for s.gates.
  bool passHandleOf(int32_t type, Obj* ref, Obj*& out) {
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
          return out = primDim(first, d) ? constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? d.left : d.right), true) : nullptr, true;
        }
        case vpiExpr: return out = make(vpiOperation, primNode(first), primScope(first), 12), true;   // 26.6.2: the connections, a vpiListOp
        case vpiDelay: return out = handle(vpiDelay, first), true;
        default: return out = failObj("VPI-REL", "vpi_handle: an array of primitives has no relationship " + std::to_string(type)), true;
      }
    }
    if (isPrim(ref)) {
      if (type == vpiIndex) {
        int64_t i = 0;
        return out = primIndex(ref, i) ? constHandle(LogicVec::fromInt(32, i), true) : nullptr, true;
      }
      if (type == vpiPrimitiveArray || type == vpiGateArray || type == vpiSwitchArray || type == vpiUdpArray) return out = arrayOfPrim(ref), true;
      if (type == vpiModule) return out = scopeHandle(moduleOf(primScope(ref))), true;
      if (type == vpiScope) return out = scopeHandle(primScope(ref)), true;
    }
    if (!isPass(ref)) return false;
    const SwitchRt& w = s.switches[ref->a];
    if (ref->type == vpiPrimTerm) {
      if (type == vpiPrimitive || type == vpiParent) return out = passHandle(static_cast<uint32_t>(ref->a)), true;
      if (type == vpiModule) return out = scopeHandle(moduleOf(w.scope)), true;
      if (type == vpiExpr) return out = ref->b == 1 ? termHandle(w.a) : ref->b == 2 ? termHandle(w.b) : exprHandle(w.ctl, w.scope), true;
      return out = failObj("VPI-REL", "vpi_handle: a terminal has no relationship " + std::to_string(type)), true;
    }
    if (type == vpiDelay) return out = delayHandle(3, static_cast<uint32_t>(ref->a)), true;
    return out = failObj("VPI-REL", "vpi_handle: a primitive has no relationship " + std::to_string(type)), true;
  }
  bool passIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
    if (isPrimArray(ref->type)) {
      if (type == vpiPrimitive || type == firstPrim(ref)->type) {
        for (uint32_t i : primSiblings(firstPrim(ref))) out.push_back(memberOf(ref, i));
        return true;
      }
      if (type == vpiParamAssign) return true;
      return fail("VPI-REL", "vpi_iterate: an array of primitives iterates vpiPrimitive"), true;
    }
    if (ref->type == vpiOperation && ref->c == 12) {   // the connections of an array of primitives, as written
      for (uint32_t n : termNodes(static_cast<uint32_t>(ref->a))) out.push_back(nodeExpr(static_cast<uint32_t>(ref->b), n));
      return true;
    }
    if (ref->type == vpiSwitch && isPass(ref)) {
      if (type != vpiPrimTerm) return fail("VPI-REL", "vpi_iterate: a primitive iterates vpiPrimTerm"), true;
      for (uint32_t t = 1; t <= passTerms(ref); ++t) out.push_back(make(vpiPrimTerm, ref->a, t, 1));
      return true;
    }
    return false;
  }
  bool passGet(int32_t prop, Obj* o, int32_t& out) {
    if (isPrimArray(o->type)) {
      if (prop == vpiSize) return out = static_cast<int32_t>(primSiblings(firstPrim(o)).size()), true;
      if (prop == vpiPrimType) return out = get(prop, firstPrim(o)), true;
      return undefinedProp(prop, o), out = vpiUndefined, true;
    }
    if (isPrim(o) && prop == vpiArray) return out = primRange(primNode(o)) != 0, true;
    if (o->type == vpiOperation && o->c == 12 && prop == vpiOpType) return out = vpiListOp, true;
    if (!isPass(o)) return false;
    if (o->type == vpiPrimTerm) {
      if (prop == vpiTermIndex) return out = static_cast<int32_t>(o->b - 1), true;
      if (prop == vpiDirection) return out = o->b == 3 ? vpiInput : vpiInout, true;
      if (prop == vpiSize) return out = 1, true;
    } else {
      if (prop == vpiPrimType) return out = passType(o), true;
      if (prop == vpiSize) return out = static_cast<int32_t>(passTerms(o)), true;   // every terminal can be an input
    }
    return undefinedProp(prop, o), out = vpiUndefined, true;
  }
  Obj* primHandle(uint32_t g) {
    const Gate& gt = s.gates[g];
    int32_t t = gt.kind == GateKind::Udp ? vpiUdp : (gt.kind >= GateKind::Nmos && gt.kind <= GateKind::Rtranif1) ? vpiSwitch : vpiGate;
    return make(t, g);
  }
  Obj* lvalHandle(uint32_t l, uint32_t scope) {
    const LVal& lv = s.lvals[l];
    if (lv.op == LOp::Whole && lv.obj != kNone32) return objHandle(lv.obj);
    if (lv.op == LOp::Concat) return make(vpiOperation, l, scope, 4);
    if (lv.obj != kNone32 && lv.op == LOp::Part && lv.width == 1) {
      const Object& o = s.objects[lv.obj];
      return make(o.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, lv.obj, uint64_t(lv.a) + 1, 0);
    }
    return lv.obj != kNone32 ? objHandle(lv.obj) : nullptr;
  }
  Obj* actualHandle(uint32_t scope, uint32_t node) {
    // A port connection as the parent sees it: bind it once more (quietly) to describe it.
    s.quiet++;
    uint32_t e = s.bindSelf(scope, node, false);
    s.quiet--;
    return exprHandle(e, scope);
  }
  std::vector<uint32_t> arrayElements(uint32_t first) const {
    std::vector<uint32_t> r;
    const Scope& f = s.scopes[first];
    for (uint32_t c : s.scopes[f.parent].children)
      if (s.scopes[c].kind == ScopeKind::Module && s.scopes[c].instanceOf == f.instanceOf && s.scopes[c].arrayCount) r.push_back(c);
    return r;
  }

  // Loop generate blocks (26.6.44): a member is a generate block with a genvar; its array
  // is every sibling of the same name, the handle (vpiGenScopeArray, first member).
  bool genMember(uint32_t sc) const { return s.scopes[sc].kind == ScopeKind::GenBlock && s.scopes[sc].genvarName.valid(); }
  std::string genBase(uint32_t sc) const {
    std::string n = scopeName(sc);
    return n.substr(0, n.find('['));
  }
  std::vector<uint32_t> genElements(uint32_t member) const {
    std::vector<uint32_t> r;
    std::string base = genBase(member);
    for (uint32_t c : s.scopes[s.scopes[member].parent].children)
      if (genMember(c) && genBase(c) == base) r.push_back(c);
    return r;
  }

  Obj* handleByIndex(Obj* o, int32_t index) override {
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
        if (ob.dims.size() != 1 || !elemOf(id, idx, elem)) return failObj("VPI-INDEX", "vpi_handle_by_index: `" + objName(id) + "` has no element " + std::to_string(index));
        return elemHandle(id, elem);
      }
      if (ob.kind == ObjKind::Real || ob.kind == ObjKind::Event) return failObj("VPI-INDEX", "vpi_handle_by_index: a real or an event has no bits");
      int64_t off = ob.range.offset(i);
      if (off < 0) return failObj("VPI-INDEX", "vpi_handle_by_index: no bit " + std::to_string(index));
      return make(ob.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, id, static_cast<uint64_t>(off) + 1, 0);
    }
    if (isObject(o) && o->c && !o->b) {   // a bit of an array element
      uint32_t id = static_cast<uint32_t>(o->a);
      const Object& ob = s.objects[id];
      int64_t off = ob.range.offset(i);
      if (off < 0 || ob.kind == ObjKind::Real) return failObj("VPI-INDEX", "vpi_handle_by_index: no bit " + std::to_string(index));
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
  Obj* handleByMultiIndex(Obj* o, int32_t n, const int32_t* index) override {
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

  // ======================================================================================
  // Bits of ports, drivers and loads (26.6.5 to 26.6.8, 26.6.22 to 26.6.24)
  // ======================================================================================
  struct Part {   // bits [lo, lo + width) of a declaration (element `elem` of an array)
    uint32_t obj = 0, elem = 0;
    int64_t lo = 0;
    uint32_t width = 0;
  };
  // What a bound expression consists of, most significant part first, when it is a name, a select of
  // one, or a concatenation of those; false: something else. `holes`: inside a concatenation such
  // a something else is a part without an object.
  bool exprParts(uint32_t e, std::vector<Part>& out, bool holes = false) {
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
        if (x.op != EOp::PartSel) {   // 26.6.6 n: the bits a variable select means now
          int64_t i = 0;
          if (!s.evalInt(x.b, i)) return false;
          const Dim& d = elab::dimAt(s.extra, x.c);
          lo = x.op == EOp::BitSel ? d.offset(i) : d.indexedLow(i, x.width, s.extra[x.c + 4] != 0);
        }
        int64_t at = 0;
        std::vector<Part> cut;
        for (size_t i = base.size(); i-- > 0; at += base[i].width) {
          const int64_t from = std::max(lo, at), to = std::min(lo + int64_t(x.width), at + int64_t(base[i].width));
          if (from < to) cut.insert(cut.begin(), {base[i].obj, base[i].elem, base[i].lo + (from - at), static_cast<uint32_t>(to - from)});
        }
        out.insert(out.end(), cut.begin(), cut.end());
        return true;
      }
      case EOp::Resize: return s.exprs[x.a].width == x.width && exprParts(x.a, out, holes);
      default: return false;
    }
  }
  static bool meets(const Part& p, int64_t bit) { return bit < 0 || (bit >= p.lo && bit < p.lo + int64_t(p.width)); }
  bool sameNet(uint32_t a, uint32_t b, bool local) const { return a == kNone32 ? false : local ? a == b : s.rep(a) == s.rep(b); }
  // Whether expression `e` reads object `id` (bit `bit`; -1: any).
  bool reads(uint32_t e, uint32_t id, int64_t bit, bool local) {
    if (e == kNone32) return false;
    std::vector<Part> parts;
    if (exprParts(e, parts)) return std::ranges::any_of(parts, [&](const Part& p) { return sameNet(p.obj, id, local) && meets(p, bit); });
    const Expr& x = s.exprs[e];
    switch (x.op) {
      case EOp::Cond: return reads(x.a, id, bit, local) || reads(x.b, id, bit, local) || reads(x.c, id, bit, local);
      case EOp::Resize: case EOp::ToReal: case EOp::ToVec: case EOp::Neg: case EOp::BitNot: case EOp::LogNot: case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr:
      case EOp::RedNor: case EOp::RedXor: case EOp::RedXnor: return reads(x.a, id, bit, local);
      case EOp::Add: case EOp::Sub: case EOp::Mul: case EOp::Div: case EOp::Mod: case EOp::Pow: case EOp::BitAnd: case EOp::BitOr: case EOp::BitXor: case EOp::BitXnor:
      case EOp::LogAnd: case EOp::LogOr: case EOp::Lt: case EOp::Le: case EOp::Gt: case EOp::Ge: case EOp::Eq: case EOp::Ne: case EOp::CaseEq: case EOp::CaseNe:
      case EOp::Shl: case EOp::Shr: case EOp::AShl: case EOp::AShr: return reads(x.a, id, bit, local) || reads(x.b, id, bit, local);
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
  void lvalParts(uint32_t l, std::vector<Part>& out) {
    const LVal& lv = s.lvals[l];
    if (lv.op == LOp::Concat) {
      for (uint32_t i = 0; i < s.extra[lv.a]; ++i) lvalParts(s.extra[lv.a + 1 + i], out);
    } else if (lv.obj != kNone32) {
      out.push_back({lv.obj, 0, lv.op == LOp::Part ? static_cast<int32_t>(lv.a) : 0, lv.width});
    }
  }
  bool drives(uint32_t l, uint32_t id, int64_t bit, bool local) {
    std::vector<Part> parts;
    lvalParts(l, parts);
    return std::ranges::any_of(parts, [&](const Part& p) { return sameNet(p.obj, id, local) && meets(p, bit); });
  }
  uint32_t highExpr(uint32_t sc, uint32_t port) {   // the connection of a port, bound; kNone32: none
    if (s.scopes[sc].parent == kNone32 || s.scopes[sc].parent == 0) return kNone32;
    for (const elab::PortBinding& pb : s.scopes[sc].bindings)
      if (pb.port == port && pb.actual) {
        const uint64_t key = (uint64_t(s.scopes[sc].parent) << 32) | s.unwrap(pb.actual);
        if (!boundExpr.count(key)) nodeExpr(s.scopes[sc].parent, pb.actual);
        return boundExpr[key];
      }
    return kNone32;
  }
  uint32_t lowExpr(uint32_t sc, uint32_t port) {   // a port expression, bound
    const PortInfo& p = s.modulePorts[sc][port];
    if (p.obj != kNone32 || !p.exprNode) return kNone32;
    const uint64_t key = (uint64_t(sc) << 32) | s.unwrap(p.exprNode);
    if (!boundExpr.count(key)) nodeExpr(sc, p.exprNode);
    return boundExpr[key];
  }
  uint32_t portWidth(uint32_t sc, uint32_t port) {
    const PortInfo& p = s.modulePorts[sc][port];
    if (p.obj != kNone32) return s.objects[p.obj].width;
    uint32_t e = lowExpr(sc, port);
    return e == kNone32 ? 0 : s.exprs[e].width;
  }
  int32_t portDirection(uint32_t sc, uint32_t port) {
    const PortInfo& p = s.modulePorts[sc][port];
    if (p.obj != kNone32) return dirOf(s.objects[p.obj].dir);
    if (p.parts.empty()) return vpiNoDirection;
    for (const elab::PortPart& q : p.parts)
      if (s.objects[q.obj].dir != s.objects[p.parts[0].obj].dir) return vpiMixedIO;
    return dirOf(s.objects[p.parts[0].obj].dir);
  }
  Obj* bitHandle(const Part& p, int64_t bit) {   // bit `bit` of the part
    const Object& o = s.objects[p.obj];
    if (o.width == 1 && !o.hasRange) return objHandle(p.obj);
    return make(o.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, p.obj, static_cast<uint64_t>(p.lo + bit) + 1, 0);
  }
  // Bit `bit` (from the least significant) of what an expression names; nullptr: it is complex.
  Obj* exprBit(uint32_t e, uint32_t bit) {
    std::vector<Part> parts;
    if (e == kNone32 || !exprParts(e, parts, true)) return nullptr;
    for (size_t i = parts.size(); i-- > 0; bit -= parts[i].width)
      if (bit < parts[i].width) return parts[i].obj == kNone32 ? nullptr : bitHandle(parts[i], bit);
    return nullptr;
  }
  // The ports of instances whose connection has bits of net or variable `id` (vpiPortInst): for one bit
  // the port bits, where they can be told (26.6.6 e, f).
  void portInstances(uint32_t id, int64_t bit, std::vector<Obj*>& out) {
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
        uint32_t at = 0;   // the port's bit the part starts at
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
  void driversLoads(uint32_t id, int64_t bit, bool driver, bool local, std::vector<Obj*>& out) {
    const Object& o = s.objects[id];
    const bool net = o.kind == ObjKind::Net;
    const uint32_t mod = moduleOf(o.scope);
    auto inside = [&](uint32_t scope) { return !local || moduleOf(scope) == mod; };
    auto add = [&](Obj* x) {
      if (std::ranges::find(out, x) == out.end()) out.push_back(x);
    };
    const uint32_t key = s.rep(id);
    if (driver) {
      if (auto f = activeForce.find(key); f != activeForce.end() && inside(static_cast<uint32_t>(f->second->b))) add(f->second);
      if (auto f = activeAssign.find(key); f != activeAssign.end()) add(f->second);
    } else {
      for (auto* m : {&activeForce, &activeAssign})
        for (auto& [k, st] : *m)
          if (inside(static_cast<uint32_t>(st->b)) && stmtReads(st, id)) add(st);
    }
    for (uint32_t i = 0; i < s.assigns.size(); ++i) {
      const ContAssign& a = s.assigns[i];
      if (a.isPort || a.srcObj != kNone32 || !inside(a.scope) || !(driver ? drives(a.lval, id, bit, local) : reads(a.expr, id, bit, local))) continue;
      Obj* whole = make(vpiContAssign, i);
      if (bit < 0 || s.lvals[a.lval].width == 1) {
        add(whole);
        continue;
      }
      // One bit: the bit of the assignment that drives or reads it, when it can be told.
      std::vector<Part> parts;
      if (driver) lvalParts(a.lval, parts);
      else if (!exprParts(a.expr, parts, true)) {
        add(whole);
        continue;
      }
      const size_t before = out.size();
      uint32_t at = 0;
      for (size_t k = parts.size(); k-- > 0; at += parts[k].width)
        if (sameNet(parts[k].obj, id, local) && meets(parts[k], bit))
          if (uint32_t b = at + static_cast<uint32_t>(bit - parts[k].lo); b < s.lvals[a.lval].width) add(make(vpiContAssignBit, i, b + 1));
      if (!driver && out.size() == before) add(whole);   // read inside an operation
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
    if (local) {   // 26.6.6 l
      if (auto it = s.modulePorts.find(mod); it != s.modulePorts.end())
        for (uint32_t i = 0; i < it->second.size(); ++i) {
          const PortInfo& p = it->second[i];
          const bool mine = p.obj == id || std::ranges::any_of(p.parts, [&](const elab::PortPart& q) { return q.obj == id && meets({q.obj, 0, q.lo, q.width}, bit); });
          const PortDir d = o.dir;
          if (mine && (d == PortDir::Inout || d == (driver ? PortDir::Input : PortDir::Output))) add(bit < 0 || p.obj == kNone32 || o.width == 1 ? make(vpiPort, mod, i) : make(vpiPortBit, mod, i, static_cast<uint64_t>(bit) + 1));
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
        const bool one = low != kNone32 && s.objects[low].kind == ObjKind::Net && simple && std::ranges::all_of(parts, [&](const Part& q) { return s.objects[q.obj].kind == ObjKind::Net; });
        const bool joined = one && std::ranges::any_of(parts, [&](const Part& q) { return s.rep(q.obj) == s.rep(low); });
        if (joined) continue;
        const bool below = low != kNone32 && s.objects[low].kind == ObjKind::Net && sameNet(low, id, false), above = reads(e, id, bit, false);
        if (driver ? (below && d != vpiOutput) || (above && d != vpiInput && simple) : (above && d != vpiOutput && !(simple && parts.size() > 1)) || (below && d != vpiInput)) add(make(vpiPort, sc, i));
      }
  }
  // Path and timing-check terminals of a net or variable (26.6.6, 26.6.7).
  void specifyTerms(int32_t type, uint32_t id, std::vector<Obj*>& out) {
    auto mine = [&](uint32_t scope, uint32_t n) {
      Obj* e = n ? nodeExpr(scope, n) : nullptr;
      if (e && isExprHandle(e)) return reads(static_cast<uint32_t>(e->a), id, -1, true);
      return e && isObject(e) && e->a == id;
    };
    if (type == vpiPathTerm) {
      for (uint32_t p = 0; p < s.paths.size(); ++p) {
        if (!firstOfPath(p)) continue;
        PathShape sh = pathShape(s.paths[p].node);
        for (uint32_t i = 0; i < sh.ins.size(); ++i)
          if (mine(s.paths[p].scope, sh.ins[i])) out.push_back(make(vpiPathTerm, p, i, 1));
        for (uint32_t i = 0; i < sh.outs.size(); ++i)
          if (mine(s.paths[p].scope, sh.outs[i])) out.push_back(make(vpiPathTerm, p, i, 2));
        if (mine(s.paths[p].scope, sh.data)) out.push_back(make(vpiPathTerm, p, 0, 3));
      }
      return;
    }
    for (uint32_t t = 0; t < s.timingChecks.size(); ++t) {
      TchkShape sh = tchkShape(s.timingChecks[t]);
      if (mine(s.timingChecks[t].scope, tchkSignal(sh.ref).first)) out.push_back(make(vpiTchkTerm, t, 1));
      if (sh.data && mine(s.timingChecks[t].scope, tchkSignal(sh.data).first)) out.push_back(make(vpiTchkTerm, t, 2));
    }
  }
  // Calls of tasks and functions (26.6.19) written in scope `sc` itself (not in the scopes inside it).
  void callsIn(int32_t type, uint32_t sc, std::vector<Obj*>& out) {
    const bool task = type == vpiTaskCall || type == vpiSysTaskCall, sys = type == vpiSysTaskCall || type == vpiSysFuncCall;
    const Scope& scope = s.scopes[sc];
    uint32_t self = 0;
    auto walk = [&](auto&& me, uint32_t n) -> void {
      if (!n) return;
      n = s.unwrap(n);
      const NodeKind k = s.kind(n);
      if ((k == NodeKind::Block || k == NodeKind::ParBlock) && n != self && blockScope(n, sc) != kNone32) return;   // a named block
      if (k == NodeKind::TaskEnable) {
        const uint32_t call = s.ast.lhs(NodeId(n));
        if (task && (s.tokKind(s.ast.mainToken(NodeId(call))) == TK::SystemIdentifier) == sys) out.push_back(stmtHandle(n, sc));
        s.ast.forEachChild(NodeId(call), [&](NodeId c) { me(me, c.v); });
        return;
      }
      if (k == NodeKind::Call && !task && (s.tokKind(s.ast.mainToken(NodeId(n))) == TK::SystemIdentifier) == sys)
        if (Obj* e = nodeExpr(sc, n); e && e->type == type) out.push_back(e);
      s.ast.forEachChild(NodeId(n), [&](NodeId c) { me(me, c.v); });
    };
    if (scope.kind == ScopeKind::Block || scope.kind == ScopeKind::Fork) {
      self = scope.defNode;
      walk(walk, self);
    } else if (scope.kind == ScopeKind::Task || scope.kind == ScopeKind::Function) {
      std::span<const uint32_t> kids = s.ast.list(NodeId(scope.defNode));
      if (!kids.empty()) walk(walk, kids.back());
    } else {
      for (uint32_t i : scope.items) {
        const elab::Item& it = s.design.items[i];
        if (it.kind == elab::Item::Process || (!task && (it.kind == elab::Item::Assign || it.kind == elab::Item::NetInit || it.kind == elab::Item::VarInit))) walk(walk, it.node);
      }
    }
  }

  // ======================================================================================
  // One-to-many relationships (27.17)
  // ======================================================================================
  bool iterate(int32_t type, Obj* ref, std::vector<Obj*>& out) override {
    if (ref && ref->frame) {
      if (!iterate(type, ref->ref, out)) return false;
      for (Obj*& o : out) o = ofFrame(ref->frame, o);
      return true;
    }
    if (ref && ref->type == vpiFrame) {   // its automatic variables
      std::vector<Obj*> all;
      if (!iterate(type, scopeHandle(frameScope(ref)), all)) return false;
      for (Obj* o : all)
        if (Obj* own = ofFrame(ref, o); own != o) out.push_back(own);
      return true;
    }
    if (type == vpiFrame) {   // of a task or function: its activations
      if (!ref || (ref->type != vpiTask && ref->type != vpiFunction)) return fail("VPI-REL", "vpi_iterate: vpiFrame is a relationship of a task or a function (IEEE 1364-2005 26.6.20)");
      eachFrame([&](const std::shared_ptr<dig::Frame>& f) {
        if (s.routines[f->routine].scope == ref->a) out.push_back(frameHandle(f));
      });
      return true;
    }
    if (ref && type == vpiAttribute) return attrIterate(ref, out);
    if (ref && isEvSel(ref)) {
      if (type != vpiIndex) return fail("VPI-REL", "vpi_iterate: an event select has no relationship " + std::to_string(type));
      std::vector<uint32_t> idx;
      eventBase(static_cast<uint32_t>(ref->a), idx);
      for (size_t i = idx.size(); i-- > 0;) out.push_back(nodeExpr(static_cast<uint32_t>(ref->b), idx[i]));
      return true;
    }
    if (ref && passIterate(type, ref, out)) return !V().hasError();
    if (udpIterate(type, ref, out)) return true;
    if (ref && specifyIterate(type, ref, out)) return true;
    if (!ref) {
      switch (type) {
        case vpiModule:
          for (uint32_t t : s.topScopes) out.push_back(scopeHandle(t));
          return true;
        case vpiUserSystf:
          for (vpi::Systf& f : V().systfs()) out.push_back(f.handle);
          return true;
        case vpiCallback:   // 26.6.39: the callbacks related to no object and no time queue
          for (size_t i = 0; i < V().callbackCount(); ++i) {
            vpi::Callback* cb = V().callback(static_cast<uint32_t>(i));
            if (cb->removed || isTimeReason(cb->data.reason)) continue;
            if (cb->data.obj && !isActionReason(cb->data.reason)) continue;
            out.push_back(cb->handle);
          }
          return true;
        case vpiTimeQueue: {   // the future times that hold events or time callbacks
          std::set<uint64_t> times;
          for (uint64_t t : s.sched.times())
            if (t > s.now) times.insert(t);
          // 26.6.40 c: the current time while events precede read-only synchronisation.
          if (started && !inReadOnly && (s.sched.holds(s.now) || readWrite.count(s.now))) times.insert(s.now);
          for (auto* m : {&atStart, &readWrite, &nbaSynch, &atEnd, &readOnly})
            for (auto& [t, id] : *m)
              if (t > s.now && !V().callback(id)->removed) times.insert(t);
          for (uint64_t t : times) out.push_back(make(vpiTimeQueue, t));
          return true;
        }
        default:
          return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from NULL");
      }
    }
    if (type == vpiCallback) {   // 26.6.39: an object's callbacks, or a time queue's
      if (ref->type == vpiTimeQueue) {
        uint64_t next = UINT64_MAX;
        for (uint64_t t : s.sched.times())
          if (t > s.now) next = std::min(next, t);
        for (auto* m : {&atStart, &readWrite, &nbaSynch, &atEnd, &readOnly})
          for (auto& [t, id] : *m)
            if (t > s.now && !V().callback(id)->removed) next = std::min(next, t);
        for (size_t i = 0; i < V().callbackCount(); ++i) {
          vpi::Callback* cb = V().callback(static_cast<uint32_t>(i));
          if (cb->removed || !isTimeReason(cb->data.reason)) continue;
          if (cb->data.reason == cbNextSimTime ? ref->a == next : cb->when == ref->a) out.push_back(cb->handle);
        }
        return true;
      }
      for (size_t i = 0; i < V().callbackCount(); ++i) {
        vpi::Callback* cb = V().callback(static_cast<uint32_t>(i));
        if (cb->removed || isTimeReason(cb->data.reason) || isActionReason(cb->data.reason) || !cb->data.obj) continue;
        Obj* target = V().obj(cb->data.obj);
        if (compare(target, ref)) out.push_back(cb->handle);
        // A cbStmt on a module is a callback on every statement in it (27.33.1.1).
        else if (cb->data.reason == cbStmt && isStmt(ref) && target->type == vpiModule && target->a == moduleOf(static_cast<uint32_t>(ref->b)))
          out.push_back(cb->handle);
      }
      return true;
    }
    if (isStmt(ref)) return stmtIterate(type, ref, out);
    if (isScopeType(ref->type) && type == vpiStmt && (ref->type == vpiNamedBegin || ref->type == vpiNamedFork)) {
      uint32_t sc = static_cast<uint32_t>(ref->a);
      for (uint32_t c : blockStmts(s.scopes[sc].defNode)) out.push_back(stmtHandle(c, sc));
      return true;
    }
    if (isScopeType(ref->type)) return iterateScope(type, static_cast<uint32_t>(ref->a), out);
    if (ref->type == vpiGenScopeArray) {
      if (type != vpiGenScope) return fail("VPI-REL", "vpi_iterate: a generate scope array iterates vpiGenScope");
      for (uint32_t c : genElements(static_cast<uint32_t>(ref->a))) out.push_back(scopeHandle(c));
      return true;
    }
    if (ref->type == vpiModuleArray) {
      if (type != vpiModule) return fail("VPI-REL", "vpi_iterate: a module array iterates vpiModule");
      for (uint32_t c : arrayElements(static_cast<uint32_t>(ref->a))) out.push_back(scopeHandle(c));
      return true;
    }
    if (isExprHandle(ref) && ref->type != vpiSysFuncCall && ref->type != vpiOperation) {
      if (type == vpiArgument && ref->type == vpiFuncCall) {   // 26.6.18: a function call's arguments
        const Expr& x = s.exprs[ref->a];
        for (uint32_t i = 0; i < s.extra[x.b]; ++i) out.push_back(exprHandle(s.extra[x.b + 1 + i], static_cast<uint32_t>(ref->b)));
        return true;
      }
      return fail("VPI-REL", "vpi_iterate: an expression has no relationship " + std::to_string(type));
    }
    if (isObject(ref)) {
      uint32_t id = static_cast<uint32_t>(ref->a);
      const Object& o = s.objects[id];
      if (isArray(ref)) {
        int32_t et = elemType(id);
        if (type == et || type == vpiMemoryWord || (type == vpiReg && et == vpiReg) || type == vpiVarSelect) {
          if (type == vpiVarSelect && et != vpiVarSelect) return fail("VPI-REL", "vpi_iterate: not a variable array");
          for (uint32_t e = 0; e < o.count; ++e) out.push_back(elemHandle(id, e));
          return true;
        }
        if (type == vpiRange) {
          for (size_t d = 0; d < o.dims.size(); ++d) out.push_back(make(vpiRange, id, d + 1, 0));
          return true;
        }
        return fail("VPI-REL", "vpi_iterate: an array has no relationship " + std::to_string(type));
      }
      if (type == vpiUse && isWholeObj(ref)) {
        usesOf(id, out);
        return true;
      }
      if (type == vpiIndex) {   // 26.6.7-26.6.11: from the select's own index outward; none outside an array
        if (ref->b) {
          int64_t off = static_cast<int64_t>(ref->b) - 1;
          out.push_back(constHandle(LogicVec::fromInt(32, o.range.left >= o.range.right ? o.range.right + off : o.range.right - off), true));
        }
        if (ref->c) {
          std::string suf = elemSuffix(id, static_cast<uint32_t>(ref->c - 1));
          std::vector<int64_t> idx;
          for (size_t p = suf.find('['); p != std::string::npos; p = suf.find('[', p + 1)) idx.push_back(std::strtoll(suf.c_str() + p + 1, nullptr, 10));
          for (size_t i = idx.size(); i-- > 0;) out.push_back(constHandle(LogicVec::fromInt(32, idx[i]), true));
        }
        return true;
      }
      if (type == vpiBit) {
        if (o.kind == ObjKind::Real || o.kind == ObjKind::Event) return fail("VPI-REL", "vpi_iterate: a real or an event has no bits");
        if (ref->b || (o.width == 1 && !o.hasRange)) return true;   // a bit or a scalar has no bits
        for (uint32_t b = o.width; b-- > 0;) out.push_back(make(o.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, id, b + 1, ref->c));
        return true;
      }
      const int64_t bit = ref->b ? static_cast<int64_t>(ref->b) - 1 : o.width == 1 && !o.hasRange ? 0 : -1;
      if (type == vpiPorts) {   // 26.6.6 to 26.6.8: the ports of its module it is inside; a bit's port bits
        if (auto it = s.modulePorts.find(o.scope); it != s.modulePorts.end())
          for (uint32_t i = 0; i < it->second.size(); ++i) {
            const PortInfo& p = it->second[i];
            if (p.obj == id) out.push_back(ref->b == 0 ? make(vpiPort, o.scope, i) : make(vpiPortBit, o.scope, i, ref->b));
            uint32_t at = 0;
            for (size_t k = p.parts.size(); k-- > 0; at += p.parts[k].width) {
              const elab::PortPart& q = p.parts[k];
              if (q.obj != id || !meets({q.obj, 0, q.lo, q.width}, bit)) continue;
              out.push_back(bit < 0 || portWidth(o.scope, i) == 1 ? make(vpiPort, o.scope, i) : make(vpiPortBit, o.scope, i, at + static_cast<uint64_t>(bit - q.lo) + 1));
              if (bit < 0) break;
            }
          }
        return true;
      }
      if (type == vpiPortInst) {   // ... and the ports of instances it is connected to
        portInstances(id, bit, out);
        return true;
      }
      if (type == vpiDriver || type == vpiLocalDriver || type == vpiLoad || type == vpiLocalLoad) {
        if (o.kind == ObjKind::Event) return fail("VPI-REL", "vpi_iterate: a named event has no drivers or loads");
        driversLoads(id, bit, type == vpiDriver || type == vpiLocalDriver, type == vpiLocalDriver || type == vpiLocalLoad, out);
        return true;
      }
      if ((type == vpiContAssign || type == vpiContAssignBit || type == vpiPrimTerm) && o.kind != ObjKind::Event) {
        if (bit < 0 && (o.width > 1 || o.hasRange)) return fail("VPI-REL", "vpi_iterate: continuous assignments and primitive terminals are reached from scalars and bits (IEEE 1364-2005 26.6.6 c, 26.6.7 b)");
        std::vector<Obj*> all;
        driversLoads(id, bit, true, false, all);
        driversLoads(id, bit, false, false, all);
        for (Obj* x : all)
          if (x->type == type || (type == vpiContAssign && x->type == vpiContAssignBit)) out.push_back(x->type == type ? x : make(vpiContAssign, x->a));
        return true;
      }
      if (type == vpiPathTerm || type == vpiTchkTerm) {
        specifyTerms(type, id, out);
        return true;
      }
      return fail("VPI-REL", "vpi_iterate: this object has no relationship " + std::to_string(type));
    }
    switch (ref->type) {
      case vpiPort: {
        const PortInfo& p = s.modulePorts[static_cast<uint32_t>(ref->a)][ref->b];
        if (type != vpiBit) return fail("VPI-REL", "vpi_iterate: a port iterates vpiBit");
        (void)p;
        for (uint32_t b = portWidth(static_cast<uint32_t>(ref->a), static_cast<uint32_t>(ref->b)); b-- > 0;) out.push_back(make(vpiPortBit, ref->a, ref->b, b + 1));
        return true;
      }
      case vpiSysTaskCall:
      case vpiSysFuncCall: {
        if (type != vpiArgument) return fail("VPI-REL", "vpi_iterate: a system task or function call iterates vpiArgument");
        if (ref->c == 2) {
          const Expr& x = s.exprs[ref->a];
          for (uint32_t i = 0; i < s.extra[x.b]; ++i) out.push_back(exprHandle(s.extra[x.b + 1 + i], static_cast<uint32_t>(ref->b)));
          return true;
        }
        const Site& st = sites[ref->a];
        for (uint32_t i = 0; i < s.extra[st.args]; ++i) {
          uint32_t e = s.extra[st.args + 1 + i];
          if (s.exprs[e].op == EOp::Empty) out.push_back(make(vpiOperation, e, st.scope, 1));
          else out.push_back(exprHandle(e, st.scope));
        }
        return true;
      }
      case vpiGate:
      case vpiSwitch:
      case vpiUdp: {
        if (type != vpiPrimTerm) return fail("VPI-REL", "vpi_iterate: a primitive iterates vpiPrimTerm");
        const Gate& g = s.gates[ref->a];
        for (size_t t = 0; t < g.outputs.size() + g.inputs.size(); ++t) out.push_back(make(vpiPrimTerm, ref->a, t + 1));
        return true;
      }
      case vpiContAssign:   // 26.6.24
        if (type != vpiBit && type != vpiContAssignBit) return fail("VPI-REL", "vpi_iterate: a continuous assignment iterates vpiBit");
        if (s.lvals[s.assigns[ref->a].lval].width > 1)
          for (uint32_t b = s.lvals[s.assigns[ref->a].lval].width; b-- > 0;) out.push_back(make(vpiContAssignBit, ref->a, b + 1));
        return true;
      case vpiOperation:
        if (type != vpiOperand) return fail("VPI-REL", "vpi_iterate: an operation iterates vpiOperand");
        return operands(ref, out);
      default: break;
    }
    return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from this object");
  }
  bool operands(Obj* ref, std::vector<Obj*>& out) {
    uint32_t scope = static_cast<uint32_t>(ref->b);
    if (ref->c == 9) {
      out.push_back(nodeExpr(scope, s.ast.lhs(NodeId(ref->a))));
      return true;
    }
    if (ref->c == 10) {
      for (uint32_t ev : s.ast.list(NodeId(ref->a))) out.push_back(eventExpr(ev, scope));
      return true;
    }
    if (ref->type == vpiOperation && ref->c == 11) {   // the delays of a primitive or continuous assignment
      auto [d, n, sc] = delaysOf(static_cast<uint32_t>(ref->b), static_cast<uint32_t>(ref->a));
      for (uint8_t i = 0; i < n; ++i) out.push_back(exprHandle(d[i], sc));
      return true;
    }
    if (ref->type == vpiOperation && ref->c == 13) {   // the delays of a module path
      for (uint32_t d : s.ast.list(NodeId(ref->a))) out.push_back(delayExpr(scope, d));
      return true;
    }
    if (ref->type == vpiOperation && ref->c == 14) {   // the limits of a timing check
      for (uint32_t d : tchkLimits(s.timingChecks[ref->a])) out.push_back(delayExpr(scope, d));
      return true;
    }
    if (ref->type == vpiOperation && ref->c == 3) {   // the connections of a module array
      uint32_t first = static_cast<uint32_t>(ref->a);
      for (const elab::PortBinding& pb : s.scopes[first].bindings)
        if (pb.actual) out.push_back(actualHandle(s.scopes[first].parent, pb.actual));
      return true;
    }
    if (ref->type == vpiOperation && ref->c == 4) {   // a concatenation as a target
      const LVal& l = s.lvals[ref->a];
      for (uint32_t i = 0; i < s.extra[l.a]; ++i) out.push_back(lvalHandle(s.extra[l.a + 1 + i], scope));
      return true;
    }
    const Expr& x = s.exprs[ref->a];
    auto add = [&](uint32_t e) { out.push_back(exprHandle(e, scope)); };
    switch (x.op) {
      case EOp::Concat:
        for (uint32_t i = 0; i < s.extra[x.a]; ++i) add(s.extra[x.a + 1 + i]);
        return true;
      case EOp::Repl:   // 26.6.26: the count, then what is replicated
        if (x.node && s.kind(x.node) == NodeKind::Replicate)
          if (Obj* c = nodeExpr(scope, s.ast.lhs(NodeId(x.node)))) out.push_back(c);
        if (s.exprs[x.b].op == EOp::Concat) {   // {n{a, b}}: the operands are n, a, b
          const Expr& in = s.exprs[x.b];
          for (uint32_t i = 0; i < s.extra[in.a]; ++i) add(s.extra[in.a + 1 + i]);
        } else {
          add(x.b);
        }
        return true;
      case EOp::Cond: add(x.a), add(x.b), add(x.c); return true;
      case EOp::Resize: case EOp::ToReal: case EOp::ToVec:
      case EOp::Neg: case EOp::BitNot: case EOp::LogNot: case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor: case EOp::RedXor: case EOp::RedXnor:
        add(x.a);
        return true;
      case EOp::Add: case EOp::Sub: case EOp::Mul: case EOp::Div: case EOp::Mod: case EOp::Pow: case EOp::BitAnd: case EOp::BitOr: case EOp::BitXor: case EOp::BitXnor:
      case EOp::LogAnd: case EOp::LogOr: case EOp::Lt: case EOp::Le: case EOp::Gt: case EOp::Ge: case EOp::Eq: case EOp::Ne: case EOp::CaseEq: case EOp::CaseNe:
      case EOp::Shl: case EOp::Shr: case EOp::AShl: case EOp::AShr:
        add(x.a), add(x.b);
        return true;
      default:
        return true;
    }
  }
  void collectSysTasks(uint32_t n, uint32_t self, std::vector<uint32_t>& out) const {
    if (!n) return;
    n = s.unwrap(n);
    NodeKind k = s.kind(n);
    if ((k == NodeKind::Block || k == NodeKind::ParBlock) && n != self) {
      std::span<const uint32_t> kids = s.ast.list(NodeId(n));
      if (!kids.empty() && s.kind(kids[0]) == NodeKind::Label) return;   // a named block: a scope of its own
    }
    if (k == NodeKind::TaskEnable) {
      if (s.tokKind(s.ast.mainToken(NodeId(s.ast.lhs(NodeId(n))))) == TK::SystemIdentifier) out.push_back(n);
      return;
    }
    switch (k) {
      case NodeKind::Block: case NodeKind::ParBlock: case NodeKind::If: case NodeKind::IfElse: case NodeKind::Case: case NodeKind::CaseItem:
      case NodeKind::CaseDefault: case NodeKind::For: case NodeKind::While: case NodeKind::Repeat: case NodeKind::Forever: case NodeKind::DelayStmt:
      case NodeKind::EventStmt: case NodeKind::Wait:
        s.ast.forEachChild(NodeId(n), [&](NodeId c) { collectSysTasks(c.v, self, out); });
        return;
      default:
        return;
    }
  }
  bool iterateScope(int32_t type, uint32_t sc, std::vector<Obj*>& out) {
    const Scope& scope = s.scopes[sc];
    auto objectsWhere = [&](auto&& pred) {
      for (uint32_t i = 0; i < s.objects.size(); ++i)
        if (s.objects[i].scope == sc && pred(s.objects[i])) out.push_back(objHandle(i));
    };
    switch (type) {
      case vpiModule: {
        // The module instances of this scope, those of the generate blocks inside it included
        // (a generate scope is no instance: VerA, Verilog-AMS 11.2.2).
        auto walk = [&](auto&& self, uint32_t from) -> void {
          for (uint32_t c : s.scopes[from].children) {
            if (s.scopes[c].kind == ScopeKind::Module) out.push_back(scopeHandle(c));
            else if (s.scopes[c].kind == ScopeKind::GenBlock && scope.kind == ScopeKind::Module) self(self, c);
          }
        };
        walk(walk, sc);
        return true;
      }
      case vpiModuleArray:
        for (uint32_t c : scope.children)
          if (s.scopes[c].kind == ScopeKind::Module && s.scopes[c].arrayCount && s.scopes[c].arrayPos == 0) out.push_back(make(vpiModuleArray, c));
        return true;
      case vpiGenScopeArray: {
        std::set<std::string> seen;
        for (uint32_t c : scope.children)
          if (genMember(c) && seen.insert(genBase(c)).second) out.push_back(make(vpiGenScopeArray, genElements(c).front()));
        return true;
      }
      case vpiInternalScope:
        for (uint32_t c : scope.children)
          if (!(s.hideUnnamedGen && s.scopes[c].unnamedGen)) out.push_back(scopeHandle(c));
        return true;
      case vpiNamedBegin:
      case vpiNamedFork:
      case vpiTask:
      case vpiFunction:
      case vpiGenScope:
        for (uint32_t c : scope.children)
          if (scopeType(c) == type && !(s.hideUnnamedGen && s.scopes[c].unnamedGen)) out.push_back(scopeHandle(c));
        return true;
      case vpiTaskFunc:
        for (uint32_t c : scope.children)
          if (s.scopes[c].kind == ScopeKind::Task || s.scopes[c].kind == ScopeKind::Function) out.push_back(scopeHandle(c));
        return true;
      case vpiNet: objectsWhere([](const Object& o) { return o.kind == ObjKind::Net && o.dims.empty(); }); return true;
      case vpiNetArray: objectsWhere([](const Object& o) { return o.kind == ObjKind::Net && !o.dims.empty(); }); return true;
      case vpiReg: objectsWhere([](const Object& o) { return o.kind == ObjKind::Var && o.var == VarType::Reg && o.dims.empty(); }); return true;
      case vpiRegArray:
      case vpiMemory: objectsWhere([](const Object& o) { return o.kind == ObjKind::Var && o.var == VarType::Reg && !o.dims.empty(); }); return true;
      case vpiIntegerVar: objectsWhere([](const Object& o) { return o.kind == ObjKind::Var && o.var == VarType::Integer; }); return true;
      case vpiStringVar: objectsWhere([](const Object& o) { return o.kind == ObjKind::Var && o.var == VarType::String; }); return true;
      case vpiTimeVar: objectsWhere([](const Object& o) { return o.kind == ObjKind::Var && o.var == VarType::Time; }); return true;
      case vpiRealVar: objectsWhere([](const Object& o) { return o.kind == ObjKind::Real; }); return true;
      case vpiVariables:
        objectsWhere([](const Object& o) { return o.kind == ObjKind::Real || (o.kind == ObjKind::Var && o.var != VarType::Reg); });
        return true;
      case vpiNamedEvent: objectsWhere([](const Object& o) { return o.kind == ObjKind::Event && o.dims.empty(); }); return true;
      case vpiNamedEventArray: objectsWhere([](const Object& o) { return o.kind == ObjKind::Event && !o.dims.empty(); }); return true;
      case vpiParameter:
        for (uint32_t p = 0; p < s.params.size(); ++p)
          if (s.params[p].scope == sc && !s.params[p].specparam) out.push_back(make(vpiParameter, p));
        return true;
      case vpiSpecParam:
        for (uint32_t p = 0; p < s.params.size(); ++p)
          if (s.params[p].scope == sc && s.params[p].specparam) out.push_back(make(vpiSpecParam, p));
        return true;
      case vpiPort:
        if (scope.kind != ScopeKind::Module) return fail("VPI-REL", "vpi_iterate: only a module has ports");
        if (auto it = s.modulePorts.find(sc); it != s.modulePorts.end())
          for (size_t i = 0; i < it->second.size(); ++i) out.push_back(make(vpiPort, sc, i));
        return true;
      case vpiPrimitive:
      case vpiGate:
      case vpiSwitch:
      case vpiUdp:
        for (uint32_t g = 0; g < s.gates.size(); ++g) {
          if (s.gates[g].scope != sc) continue;
          Obj* h = primHandle(g);
          if (type == vpiPrimitive || h->type == type) out.push_back(h);
        }
        if (type == vpiPrimitive || type == vpiSwitch)
          for (uint32_t w = 0; w < s.switches.size(); ++w)
            if (s.switches[w].scope == sc && !s.switches[w].isPort) out.push_back(passHandle(w));
        return true;
      case vpiPrimitiveArray:
      case vpiGateArray:
      case vpiSwitchArray:
      case vpiUdpArray: {
        std::vector<Obj*> prims;
        iterateScope(vpiPrimitive, sc, prims);
        for (Obj* p : prims)
          if (Obj* a = arrayOfPrim(p); a && a->a == p->a && a->b == p->b && (type == vpiPrimitiveArray || a->type == type)) out.push_back(a);
        return true;
      }
      case vpiContAssign:
        // The assign statements, then the net declaration assignments (26.6.24; VerA's order).
        for (NodeKind k : {NodeKind::ContinuousAssign, NodeKind::Declarator})
          for (uint32_t i = 0; i < s.assigns.size(); ++i)
            if (s.assigns[i].scope == sc && !s.assigns[i].isPort && s.assigns[i].srcObj == kNone32 && s.assigns[i].node && s.kind(s.assigns[i].node) == k)
              out.push_back(make(vpiContAssign, i));
        return true;
      case vpiProcess:
      case vpiInitial:
      case vpiAlways:
        for (uint32_t i : scope.items) {
          const elab::Item& it = s.design.items[i];
          if (it.kind != elab::Item::Process) continue;
          int32_t t = s.kind(it.node) == NodeKind::AlwaysBlock ? vpiAlways : vpiInitial;
          if (type == vpiProcess || type == t) out.push_back(make(t, i));
        }
        return true;
      case vpiModPath:
        for (uint32_t p = 0; p < s.paths.size(); ++p)
          if (s.paths[p].scope == sc && firstOfPath(p)) out.push_back(make(vpiModPath, p));
        return true;
      case vpiTchk:
        for (uint32_t t = 0; t < s.timingChecks.size(); ++t)
          if (s.timingChecks[t].scope == sc) out.push_back(make(vpiTchk, t));
        return true;
      case vpiSysTaskCall: {
        // The system task enables written in this scope (not in its named blocks, which are scopes of their own).
        std::vector<uint32_t> roots;
        if (scope.kind == ScopeKind::Module) {
          for (uint32_t i : scope.items)
            if (s.design.items[i].kind == elab::Item::Process) {
              uint32_t n = s.design.items[i].node;
              roots.push_back(s.kind(n) == NodeKind::AlwaysBlock ? s.ast.rhs(NodeId(n)) : s.ast.lhs(NodeId(n)));
            }
        } else if (scope.defNode) {
          std::span<const uint32_t> kids = s.ast.list(NodeId(scope.defNode));
          if (scope.kind == ScopeKind::Block || scope.kind == ScopeKind::Fork) roots.push_back(scope.defNode);
          else if (!kids.empty()) roots.push_back(kids.back());
        }
        std::vector<uint32_t> found;
        for (uint32_t r : roots) collectSysTasks(r, scope.kind == ScopeKind::Block || scope.kind == ScopeKind::Fork ? r : 0, found);
        for (uint32_t n : found) out.push_back(stmtHandle(n, sc));
        return true;
      }
      case vpiParamAssign:   // 26.6.12: the overrides of this instance's parameters (a = the parameter)
        for (uint32_t p = 0; p < s.params.size(); ++p)
          if (s.params[p].scope == sc && (s.params[p].source == elab::Param::Ordered || s.params[p].source == elab::Param::Named))
            out.push_back(make(vpiParamAssign, p));
        return true;
      case vpiDefParam:   // the defparams written in this scope
        for (uint32_t p = 0; p < s.params.size(); ++p)
          if (s.params[p].source == elab::Param::Defparam && s.params[p].valueScope == sc) out.push_back(make(vpiDefParam, p));
        return true;
      case vpiTaskCall:
      case vpiFuncCall:
      case vpiSysFuncCall:
        if (type == vpiTaskCall && scope.kind == ScopeKind::Task) {   // 26.6.18: the calls of this task, wherever they are
          std::vector<Obj*> all;
          for (uint32_t i = 0; i < s.scopes.size(); ++i) callsIn(type, i, all);
          for (Obj* c : all)
            if (stmtRelation(vpiTask, c) == scopeHandle(sc)) out.push_back(c);
          V().clearError();
          return true;
        }
        if (type == vpiFuncCall && scope.kind == ScopeKind::Function) {
          std::vector<Obj*> all;
          for (uint32_t i = 0; i < s.scopes.size(); ++i) callsIn(type, i, all);
          for (Obj* c : all)
            if (s.routines[s.exprs[c->a].a].scope == sc) out.push_back(c);
          return true;
        }
        callsIn(type, sc, out);
        return true;
      case vpiAttribute:
      case vpiIODecl:
        return true;
      default:
        return fail("VPI-REL", "vpi_iterate: a scope has no relationship " + std::to_string(type));
    }
  }

  // ======================================================================================
  // Properties (27.6, 27.7)
  // ======================================================================================
  bool undefinedProp(int32_t prop, Obj* o) {
    const char* n = vpi::typeName(o->type);
    return fail("VPI-PROP", std::string("vpi_get: a ") + (n ? n : "object") + " has no property " + std::to_string(prop));
  }
  static int32_t netTypeOf(NetType t) {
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
  // The directives in force where the module of a scope is defined (19.1, 19.2).
  struct Defaults {
    int32_t netType = vpiWire;
    bool cell = false;
  };
  Defaults defaultsAt(const Scope& scope) const {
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
  static int32_t dirOf(PortDir d) {
    switch (d) {
      case PortDir::Input: return vpiInput;
      case PortDir::Output: return vpiOutput;
      case PortDir::Inout: return vpiInout;
      default: return vpiNoDirection;
    }
  }
  // Whether the declaration of an object has the word `scalared` or `vectored`.
  bool declWord(const Object& ob, TK word) const {
    for (uint32_t t = ob.declTok; t-- > 0;) {
      const TK k = s.tokKind(t);
      if (k == word) return true;
      if (k == TK::Semi || k == TK::LParen || k == TK::RParen) return false;
    }
    return false;
  }
  int32_t get(int32_t prop, Obj* o) override {
    if (o->type == vpiFrame) {
      if (prop == vpiValid) return frameValid(o) ? vpiValidTrue : vpiValidFalse;
      if (prop == vpiActive) return frames_[o->a] == activeFrame();
      undefinedProp(prop, o);
      return vpiUndefined;
    }
    if (o->type == vpiAttribute) {
      if (prop == vpiDefAttribute) return static_cast<int32_t>(o->b & 1);
      if (prop == vpiLineNo) {
        std::string file;
        int32_t line = 0;
        where(s.ast.mainToken(NodeId(static_cast<uint32_t>(o->a))), file, line);
        return line;
      }
      undefinedProp(prop, o);
      return vpiUndefined;
    }
    if (int32_t r = 0; passGet(prop, o, r)) return r;
    if (int32_t r = 0; udpGet(prop, o, r)) return r;
    if (int32_t r = 0; evSelGet(prop, o, r)) return r;
    if (int32_t r = 0; specifyGet(prop, o, r)) return r;
    if (o->type == vpiSysTaskCall && isStmt(o) && prop == vpiUserDefn) return 0;   // a built-in system task enable
    if (prop == vpiLineNo && isObject(o) && s.objects[o->a].implicit) return 0;   // 26.6.6 g
    if (prop == vpiLineNo || (prop == vpiDefLineNo && o->type == vpiModule)) {
      uint32_t tok = prop == vpiDefLineNo ? s.ast.mainToken(NodeId(s.scopes[o->a].defNode)) : tokenOf(o);
      if (!tok) {
        undefinedProp(prop, o);
        return vpiUndefined;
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
      undefinedProp(prop, o);
      return vpiUndefined;
    }
    if isObject(o) {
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
          if (ob.kind == ObjKind::Event) break;   // 26.6.11: a named event has no size
          return static_cast<int32_t>(ob.width);
        case vpiVector: return !bit && !arr && ob.kind != ObjKind::Real && ob.kind != ObjKind::Event && (ob.hasRange || ob.width > 1);
        case vpiScalar: return bit || (!arr && ob.kind != ObjKind::Real && ob.kind != ObjKind::Event && !(ob.hasRange || ob.width > 1));
        case vpiSigned: return ob.isSigned || ob.kind == ObjKind::Real;
        case vpiArray: return arr || (o->c != 0 && !bit) ? 1 : 0;
        case vpiIsMemory: return arr && ob.kind == ObjKind::Var && ob.var == VarType::Reg && ob.dims.size() == 1;
        case vpiMultiArray: return ob.dims.size() > 1;
        case vpiNetType:
          if (ob.kind != ObjKind::Net) break;
          return netTypeOf(ob.net);
        case vpiResolvedNetType:   // of the nets that are one (12.3.10)
          if (ob.kind != ObjKind::Net) break;
          return netTypeOf(s.objects[s.rep(id)].net);
        case vpiStrength0:
        case vpiStrength1:   // `wire (strong0, weak1) w = e;`
          if (ob.kind != ObjKind::Net || !ob.initialised) break;
          for (const ContAssign& a : s.assigns)
            if (!a.isPort && a.srcObj == kNone32 && s.lvals[a.lval].obj == id && s.kind(a.node) != NodeKind::ContinuousAssign) return strengthOf(prop == vpiStrength0 ? a.str0 : a.str1);
          break;
        case vpiImplicitDecl: return ob.implicit;
        case vpiExplicitScalared: return declWord(ob, TK::KwScalared);
        case vpiExplicitVectored: return declWord(ob, TK::KwVectored);
        case vpiExpanded:   // a vector's bits are objects of their own unless it is declared vectored (4.3.2)
          if (ob.kind != ObjKind::Net) break;
          return (ob.hasRange || ob.width > 1) && !declWord(ob, TK::KwVectored);
        case vpiAutomatic: return ob.isAuto;
        case vpiDomain: return vpiDiscrete;   // Verilog-AMS 11.6.8, 11.6.10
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
      undefinedProp(prop, o);
      return vpiUndefined;
    }
    if (isScopeType(o->type)) {
      uint32_t sc = static_cast<uint32_t>(o->a);
      const Scope& scope = s.scopes[sc];
      switch (prop) {
        case vpiTopModule: if (o->type == vpiModule) return scope.parent == 0 || scope.parent == kNone32; break;
        case vpiCellInstance:   // `celldefine is in force at the module (19.1)
          if (o->type == vpiModule) return defaultsAt(scope).cell;
          break;
        case vpiProtected: return 0;
        case vpiTimeUnit: if (o->type == vpiModule) return scope.timeUnit; break;
        case vpiTimePrecision: if (o->type == vpiModule) return scope.timePrec; break;
        case vpiDefNetType:
          if (o->type == vpiModule) return defaultsAt(scope).netType;
          break;
        case vpiUnconnDrive: if (o->type == vpiModule) return scope.unconnectedDrive == 1 ? vpiPull0 : scope.unconnectedDrive == 2 ? vpiPull1 : vpiHighZ; break;
        case vpiDefDelayMode: if (o->type == vpiModule) return vpiDelayModeNone + scope.delayMode; break;
        case vpiDefDecayTime: if (o->type == vpiModule) return scope.decayTime < 0.0 ? 0 : static_cast<int32_t>(scope.decayTime); break;
        case vpiArray:
          if (o->type == vpiModule) return scope.arrayCount != 0;
          if (o->type == vpiGenScope) return genMember(sc);
          break;
        case vpiImplicitDecl: if (o->type == vpiGenScope) return scope.unnamedGen; break;
        case vpiAutomatic: if (o->type == vpiTask || o->type == vpiFunction) return scope.automatic; break;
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
        case vpiSigned:   // 26.6.18: a function's result is signed or not
          if (o->type == vpiFunction && scope.routine != kNone32 && s.routines[scope.routine].result != kNone32) {
            const Object& r = s.objects[s.routines[scope.routine].result];
            return r.kind == ObjKind::Real || r.isSigned || r.var == VarType::Integer;
          }
          break;
        default: break;
      }
      undefinedProp(prop, o);
      return vpiUndefined;
    }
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
          case vpiSize: return static_cast<int32_t>(portWidth(sc, static_cast<uint32_t>(o->b)));   // 0: a null port
          case vpiScalar: return portWidth(sc, static_cast<uint32_t>(o->b)) == 1;   // 26.6.5 c: of the port alone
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
      case vpiPortBit:   // 26.6.5: the properties of its port, but for what makes it a bit
        if (prop == vpiSize || prop == vpiScalar) return 1;
        if (prop == vpiVector) return 0;
        return get(prop, make(vpiPort, o->a, o->b));
      case vpiGate:
      case vpiSwitch:
      case vpiUdp: {
        const Gate& g = s.gates[o->a];
        switch (prop) {
          case vpiPrimType: return g.kind == GateKind::Udp && !s.udps[g.udp].sequential ? vpiCombPrim : primType(g);
          case vpiSize: return static_cast<int32_t>(g.inputs.size());   // 26.6.13 detail 1: the number of inputs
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
        if (o->c == 2) {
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
            if (o->type == vpiSysFuncCall) return f.funcType() == vpiRealFunc ? 64 : static_cast<int32_t>(s.exprs[st.expr].width);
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
    if (isExprHandle(o)) {
      const Expr& x = s.exprs[o->a];
      switch (prop) {
        case vpiConstantSelect:   // 26.6.25, 26.6.26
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
        case vpiIndexedPartSelectType:   // 26.6.25: +: or -:
          if (x.op == EOp::IdxPartSel && x.node) {
            for (uint32_t t = s.ast.firstToken(NodeId(x.node)); t <= s.ast.lastToken(NodeId(x.node)); ++t) {
              std::string_view tx = s.tokText(t);
              if (tx == "+:") return vpiPosIndexed;
              if (tx == "-:") return vpiNegIndexed;
            }
          }
          break;
        case vpiFuncType:
          if (o->type == vpiFuncCall) {   // as the function declares its result (26.6.18)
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
    }
    if (o->type == vpiOperation && (o->c == 3 || o->c == 4 || o->c == 11 || o->c == 13 || o->c == 14)) {
      if (prop == vpiOpType) return o->c == 4 ? vpiConcatOp : vpiListOp;
    }
    if (o->type == vpiOperation && (o->c == 9 || o->c == 10)) {
      if (prop == vpiOpType) {
        if (o->c == 10) return vpiEventOrOp;
        return s.tokText(s.ast.mainToken(NodeId(o->a))) == "posedge" ? vpiPosedgeOp : vpiNegedgeOp;
      }
      if (prop == vpiSize) return 1;
    }
    undefinedProp(prop, o);
    return vpiUndefined;
  }
  static int32_t strengthOf(uint8_t st) {
    static const int32_t map[] = {vpiHiZ, vpiSmallCharge, vpiMediumCharge, vpiWeakDrive, vpiLargeCharge, vpiPullDrive, vpiStrongDrive, vpiSupplyDrive};
    return st < 8 ? map[st] : vpiStrongDrive;
  }
  static int32_t primType(const Gate& g) {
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
      case GateKind::Udp: return vpiSeqPrim;   // (vpiCombPrim: in get())
    }
    return vpiAndPrim;
  }
  int32_t tchkType(const TimingCheckRt& t) const {
    std::string_view name = s.tokText(s.ast.mainToken(NodeId(t.node)));
    static const std::pair<std::string_view, int32_t> kinds[] = {{"$setup", vpiSetup}, {"$hold", vpiHold}, {"$period", vpiPeriod}, {"$width", vpiWidth},
                                                                {"$skew", vpiSkew}, {"$recovery", vpiRecovery}, {"$nochange", vpiNoChange},
                                                                {"$setuphold", vpiSetupHold}, {"$fullskew", vpiFullskew}, {"$recrem", vpiRecrem},
                                                                {"$removal", vpiRemoval}, {"$timeskew", vpiTimeskew}};
    for (const auto& [n, k] : kinds)
      if (n == name) return k;
    return vpiSetup;
  }
  int32_t constType(uint64_t e) const {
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
          case 'b': case 'B': return vpiBinaryConst;
          case 'o': case 'O': return vpiOctConst;
          case 'h': case 'H': return vpiHexConst;
          default: return vpiDecConst;
        }
      }
      default: return vpiDecConst;
    }
  }
  static int32_t opType(EOp op) {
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

  bool getStr(int32_t prop, Obj* o, std::string& out) override {
    if (isUdpObj(o)) return udpStr(prop, o, out) && !V().hasError();
    if (isEvSel(o)) {
      std::string text = sourceText(static_cast<uint32_t>(o->a));
      if (prop == vpiName) return out = text, true;
      if (prop == vpiFullName) return out = scopeFull(static_cast<uint32_t>(o->b)) + "." + text, true;
      if (prop == vpiDecompile) return out = text, true;
      return fail("VPI-PROP", "vpi_get_str: an event select has no string property " + std::to_string(prop));
    }
    if (o->type == vpiAttribute) {
      if (prop == vpiName) return out = std::string(s.tokText(s.ast.mainToken(NodeId(static_cast<uint32_t>(o->a))))), true;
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
      if (prop == vpiDefFile && o->type == vpiModule) tok = s.ast.mainToken(NodeId(s.scopes[o->a].defNode));
      else tok = tokenOf(o);
      if (!tok) return fail("VPI-PROP", "vpi_get_str: this object has no source position");
      int32_t line;
      where(tok, out, line);
      return true;
    }
    if (isSyntax(o)) {
      if (prop == vpiDecompile) {
        const uint32_t n = static_cast<uint32_t>(o->a);
        out = s.kind(n) == NodeKind::TaskEnable ? decompile(s.ast.lhs(NodeId(n))) : sourceText(n);   // 26.6.19 g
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
        if (o->type == vpiPortBit) return fail("VPI-PROP", "vpi_get_str: a port bit has no name (IEEE 1364-2005 26.6.5 d)");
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
          const char* n = vpi::typeConstantName(vpiPrimType, passType(o));   // vpiTranif1Prim -> tranif1
          out = n ? std::string(n + 3, std::strlen(n) - 7) : "tran";
          out[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[0])));
          return true;
        }
        const Gate& g = s.gates[o->a];
        if (prop == vpiDefName) {
          if (g.kind == GateKind::Udp) out = std::string(s.symText(s.udps[g.udp].name));
          else {
            static const char* names[] = {"and", "nand", "or", "nor", "xor", "xnor", "buf", "not", "bufif0", "bufif1", "notif0", "notif1", "nmos", "pmos",
                                          "rnmos", "rpmos", "cmos", "rcmos", "tran", "rtran", "tranif0", "tranif1", "rtranif0", "rtranif1", "pullup", "pulldown", "udp"};
            out = names[static_cast<int>(g.kind)];
          }
          return true;
        }
        break;
      }
      case vpiSysTaskCall:
      case vpiSysFuncCall:
        if (prop == vpiDecompile) {   // 26.6.19 g
          out = decompile(o->c == 2 ? s.exprs[o->a].node : sites[o->a].node);
          return true;
        }
        if (prop == vpiName) {
          if (o->c == 2) out = std::string(s.tokText(s.ast.mainToken(NodeId(s.exprs[o->a].node))));
          else out = V().systfs()[sites[o->a].systf].name;
          return true;
        }
        break;
      default: break;
    }
    if (isExprHandle(o) || o->type == vpiOperation) return exprStr(prop, o, out);
    return fail("VPI-PROP", "vpi_get_str: no string property " + std::to_string(prop) + " here");
  }
  // 26.6.26 b: a functionally equivalent expression with a blank on each side of an operator, and
  // parentheses only where the precedence needs them (Table 5-4).
  static int precedence(TK op) {
    switch (op) {
      case TK::StarStar: return 12;
      case TK::Star: case TK::Slash: case TK::Percent: return 11;
      case TK::Plus: case TK::Minus: return 10;
      case TK::Shl: case TK::Shr: case TK::AShl: case TK::AShr: return 9;
      case TK::Lt: case TK::Le: case TK::Gt: case TK::Ge: return 8;
      case TK::EqEq: case TK::NotEq: case TK::CaseEq: case TK::CaseNe: return 7;
      case TK::Amp: return 6;
      case TK::Caret: case TK::TildeCaret: case TK::CaretTilde: return 5;
      case TK::Pipe: return 4;
      case TK::AndAnd: return 3;
      case TK::OrOr: return 2;
      default: return 0;
    }
  }
  std::string decompile(uint32_t node, int least = 0) const {   // least: the weakest operator that needs no parentheses here
    node = s.unwrap(node);
    const NodeId n(node);
    auto child = [&](uint32_t c, int l = 0) { return decompile(c, l); };
    auto wrap = [&](std::string t, int prec) { return prec < least ? "(" + t + ")" : t; };
    switch (s.kind(node)) {
      case NodeKind::Binary: {
        const int p = precedence(s.tokKind(s.ast.mainToken(n)));
        if (!p) return sourceText(node);
        return wrap(child(s.ast.lhs(n), p) + " " + std::string(s.tokText(s.ast.mainToken(n))) + " " + child(s.ast.rhs(n), p + 1), p);
      }
      case NodeKind::Unary: {
        std::string t = child(s.ast.lhs(n), 14);
        const std::string op(s.tokText(s.ast.mainToken(n)));
        return wrap(op + (!t.empty() && std::string_view("&|~^+-!").find(t[0]) != std::string_view::npos ? " " : "") + t, 13);
      }
      case NodeKind::Ternary:
        return wrap(child(s.ast.lhs(n), 2) + " ? " + child(s.ast.pairFirst(s.ast.rhs(n)).v, 1) + " : " + child(s.ast.pairSecond(s.ast.rhs(n)).v, 1), 1);
      case NodeKind::Concat: {
        std::string t;
        for (uint32_t c : s.ast.list(n)) t += (t.empty() ? "" : ", ") + child(c);
        return "{" + t + "}";
      }
      case NodeKind::Replicate: return "{" + child(s.ast.lhs(n)) + child(s.ast.rhs(n)) + "}";
      case NodeKind::Index: return child(s.ast.lhs(n)) + "[" + child(s.ast.rhs(n)) + "]";
      case NodeKind::RangeSelect: {
        const std::string op(s.tokText(s.ast.mainToken(n)));
        return child(s.ast.lhs(n)) + "[" + child(s.ast.pairFirst(s.ast.rhs(n)).v) + (op == ":" ? op : " " + op + " ") + child(s.ast.pairSecond(s.ast.rhs(n)).v) + "]";
      }
      case NodeKind::Call: {
        std::string t;
        bool first = true;
        for (uint32_t c : s.ast.list(n)) {
          t += (first ? "" : ", ") + (s.kind(c) == NodeKind::EmptyArg ? std::string() : child(c));
          first = false;
        }
        const std::string name(s.tokText(s.ast.mainToken(n)));
        return first && name[0] == '$' ? name : name + "(" + t + ")";
      }
      default: return sourceText(node);
    }
  }
  bool exprStr(int32_t prop, Obj* o, std::string& out) {
    const bool listOp = o->type == vpiOperation && o->c != 1;
    if (listOp && prop == vpiDecompile && o->c != 9 && o->c != 10) {
      std::vector<Obj*> parts;
      if (o->c == 12) passIterate(vpiOperand, o, parts);
      else operands(o, parts);
      out.clear();
      for (Obj* x : parts) {
        std::string t;
        if (x && isObject(x)) getStr(vpiName, x, t);
        else if (x) getStr(vpiDecompile, x, t);
        out += (out.empty() ? "" : ", ") + t;
      }
      out = o->c == 4 ? "{" + out + "}" : "(" + out + ")";
      V().clearError();
      return true;
    }
    uint32_t node = o->c == 9 || o->c == 10 ? static_cast<uint32_t>(o->a) : listOp ? 0 : s.exprs[o->a].node;
    if (prop == vpiDecompile) {
      if (!node && o->type == vpiConstant) {   // an index or a bound the simulator worked out
        const Expr& x = s.exprs[o->a];
        out = x.op == EOp::RealConst ? std::to_string(s.realConsts[x.a]) : lv::toDecimal(s.consts[x.a], x.isSigned());
        return true;
      }
      if (!node) return fail("VPI-PROP", "vpi_get_str: no source text");
      out = o->c == 9 || o->c == 10 ? sourceText(node) : decompile(node);
      return true;
    }
    if ((prop == vpiName || prop == vpiFullName) && (o->type == vpiBitSelect || o->type == vpiVarSelect || o->type == vpiMemoryWord)) {   // 26.6.25
      out = (prop == vpiFullName ? s.scopes[moduleOf(static_cast<uint32_t>(o->b))].path + "." : std::string()) + decompile(node);
      return true;
    }
    if (prop == vpiName && (o->type == vpiFuncCall)) {
      out = std::string(s.symText(s.routines[s.exprs[o->a].a].name));
      return true;
    }
    return fail("VPI-PROP", "vpi_get_str: an expression has no string property " + std::to_string(prop));
  }
  std::string sourceText(uint32_t node) const {
    std::string text;
    uint32_t last = s.ast.lastToken(NodeId(node));
    // The tokens as written: a blank between two only where the source has one.
    const char* prevEnd = nullptr;
    uint32_t first = s.ast.firstToken(NodeId(node));
    // A sized literal's node can start at its base (`'d9`): the size before it is part of it.
    if (first > 0 && s.tokText(first).starts_with("'") && !s.tokText(first - 1).empty() && std::isdigit(static_cast<unsigned char>(s.tokText(first - 1)[0]))) --first;
    for (uint32_t t = first; t <= last && t < s.ts.size(); ++t) {
      std::string_view tx = s.tokText(t);
      SourceLoc loc = s.ts.loc(t);
      const char* at = s.sm.expansion(loc) ? nullptr : s.sm.ptr(loc);
      if (!text.empty() && (!at || !prevEnd || at != prevEnd)) text += ' ';
      text += std::string(tx);
      prevEnd = at ? at + tx.size() : nullptr;
    }
    // A node's last token can stop before its closing brackets (`{2{a}}`): take them.
    int open = 0;
    for (char ch : text) open += (ch == '{' || ch == '(' || ch == '[') - (ch == '}' || ch == ')' || ch == ']');
    for (uint32_t t = last + 1; open > 0 && t < s.ts.size(); ++t) {
      std::string_view tx = s.tokText(t);
      if (tx != "}" && tx != ")" && tx != "]") break;
      text += std::string(tx);
      --open;
    }
    return text;
  }

  double getReal(int32_t prop, Obj* o) override {
    (void)o;
    V().error(vpiError, "VPI-PROP", "vpi_get_real: no real property " + std::to_string(prop) + " in a digital run");
    return vpiUndefined;
  }

  // ======================================================================================
  // Values (27.14, 27.32)
  // ======================================================================================
  // The value of a value-carrying handle. False: it has none.
  bool read(Obj* o, Value& v, bool& isSigned, int32_t& kind) {
    kind = 0;   // 1 integer, 2 time, 3 real, 4 scalar
    if (isPrim(o)) {   // 26.6.13: a primitive's value is its (first) output's
      Obj t{};
      t.type = vpiPrimTerm, t.a = o->a, t.b = 1, t.c = o->b;
      return read(&t, v, isSigned, kind);
    }
    if (o->type == vpiPrimTerm && isPass(o)) {
      const SwitchRt& w = s.switches[o->a];
      kind = 4;
      if (o->b == 3) {
        uint32_t saved = s.curScope;
        s.curScope = w.scope;
        v = s.eval(w.ctl);
        s.curScope = saved;
      } else {
        const Terminal& t = o->b == 2 ? w.b : w.a;
        v.v = LogicVec::fromBit(s.objVal(s.rep(t.obj), t.elem).bit(static_cast<uint32_t>(t.lo)));
      }
      return true;
    }
    if (o->type == vpiContAssignBit) {
      if (!read(make(vpiContAssign, o->a), v, isSigned, kind)) return false;
      v.v = LogicVec::fromBit(v.isReal ? Bit::X : v.v.bit(static_cast<uint32_t>(o->b - 1)));
      v.isReal = isSigned = false;
      kind = 4;
      return true;
    }
    if isObject(o) {
      uint32_t id = s.rep(static_cast<uint32_t>(o->a));
      const Object& ob = s.objects[static_cast<uint32_t>(o->a)];
      if (isArray(o)) return fail("VPI-VALUE", "vpi_get_value: an array has no value; read its elements");
      uint32_t elem = o->c ? static_cast<uint32_t>(o->c - 1) : 0;
      isSigned = ob.isSigned;
      if (ob.kind == ObjKind::Real) {
        v.isReal = true;
        v.r = s.objReal(id, elem);
        kind = 3;
        return true;
      }
      LogicVec full = s.objVal(id, elem);
      if (ob.kind == ObjKind::Event) {
        v.v = LogicVec::fromBit(Bit::Z);   // an event has no value
        kind = 4;
        return true;
      }
      if (o->b) {
        v.v = LogicVec::fromBit(full.bit(static_cast<uint32_t>(o->b - 1)));
        kind = 4;
        isSigned = false;
        return true;
      }
      v.v = std::move(full);
      if (ob.kind == ObjKind::Var && ob.var == VarType::Integer) kind = 1;
      else if (ob.kind == ObjKind::Var && ob.var == VarType::Time) kind = 2;
      else if (v.v.width() == 1 && !ob.hasRange) kind = 4;
      return true;
    }
    if (o->type == vpiParameter || o->type == vpiSpecParam) {
      const Param& p = s.params[o->a];
      isSigned = p.isSigned;
      if (p.isReal) {
        v.isReal = true;
        v.r = p.real;
        kind = 3;
      } else {
        v.v = p.value;
      }
      return true;
    }
    if (isExprHandle(o) || o->type == vpiPortBit || o->type == vpiPort || o->type == vpiPrimTerm || (o->type == vpiSysFuncCall && o->c == 0)) {
      uint32_t e;
      uint32_t scope;
      if (o->type == vpiSysFuncCall && o->c == 0) {
        const Site& st = sites[o->a];
        // 26.6.19: reading a call evaluates it (its calltf runs), except while it is active
        // (or outside the simulation), where it reads the value put last.
        bool active = std::find(callStack.begin(), callStack.end(), static_cast<uint32_t>(o->a)) != callStack.end();
        if (!active && !callStack.empty() && !inCompiletf && st.expr != kNone32) {
          uint32_t saved = s.curScope;
          s.curScope = st.scope;
          v = s.eval(st.expr);
          s.curScope = saved;
        } else {
          v = st.ret;
        }
        isSigned = s.exprs[st.expr].isSigned();
        return true;
      }
      if (o->type == vpiPort || o->type == vpiPortBit) {
        const PortInfo& p = s.modulePorts[static_cast<uint32_t>(o->a)][o->b];
        if (p.obj == kNone32) {   // a port expression
          const uint32_t sc = static_cast<uint32_t>(o->a), pe = lowExpr(sc, static_cast<uint32_t>(o->b));
          if (pe == kNone32) return fail("VPI-VALUE", "vpi_get_value: a null port has no value");
          uint32_t saved = s.curScope;
          s.curScope = sc;
          v = s.eval(pe);
          s.curScope = saved;
          isSigned = false;
          if (o->type == vpiPortBit) v.v = LogicVec::fromBit(v.v.bit(static_cast<uint32_t>(o->c - 1))), kind = 4;
          return true;
        }
        Obj tmp = *o;
        tmp.type = objType(p.obj);
        tmp.a = p.obj;
        tmp.b = o->type == vpiPortBit ? o->c : 0;
        tmp.c = 0;
        return read(&tmp, v, isSigned, kind);
      }
      if (o->type == vpiPrimTerm) {
        const Gate& g = s.gates[o->a];
        uint32_t t = static_cast<uint32_t>(o->b - 1);
        if (t < g.outputs.size()) {
          const LVal& l = s.lvals[g.outputs[t]];
          if (l.obj == kNone32) return fail("VPI-VALUE", "no value");
          LogicVec full = s.objVal(s.rep(l.obj), 0);
          v.v = LogicVec::fromBit(full.bit(l.op == LOp::Part ? l.a : 0));
          kind = 4;
          return true;
        }
        e = g.inputs[t - g.outputs.size()];
        scope = g.scope;
      } else {
        e = static_cast<uint32_t>(o->a);
        scope = static_cast<uint32_t>(o->b);
      }
      const Expr& x = s.exprs[e];
      if (x.op == EOp::Empty) return fail("VPI-VALUE", "vpi_get_value: an empty argument has no value");
      uint32_t saved = s.curScope;
      s.curScope = scope;
      v = s.eval(e);
      s.curScope = saved;
      isSigned = x.isSigned();
      if (v.isReal) kind = 3;
      else if (v.v.width() == 1) kind = 4;   // 27.14: a scalar
      if (x.op == EOp::SysCall && (x.a & kUserSys)) {
        const vpi::Systf& f = V().systfs()[userSystf[x.a & ~kUserSys]];
        if (f.funcType() == vpiIntFunc) kind = 1;
        if (f.funcType() == vpiTimeFunc) kind = 2;
      }
      return true;
    }
    if (o->type == vpiContAssign) {   // 26.6.24: the value it drives (its right-hand side at the target's size)
      const ContAssign& a = s.assigns[o->a];
      uint32_t saved = s.curScope;
      s.curScope = a.scope;
      v = s.eval(a.expr);
      s.curScope = saved;
      isSigned = s.exprs[a.expr].isSigned();
      if (!v.isReal) v.v = lv::resize(v.v, s.lvals[a.lval].width, isSigned);
      kind = v.isReal ? 3 : 0;
      return true;
    }
    if (o->type == vpiSysTaskCall) return fail("VPI-VALUE", "vpi_get_value: a system task call has no value");
    return fail("VPI-VALUE", std::string("vpi_get_value: a ") + (vpi::typeName(o->type) ? vpi::typeName(o->type) : "object") + " has no value");
  }

  static int32_t scalarOf(Bit b) { return b == Bit::Zero ? vpi0 : b == Bit::One ? vpi1 : b == Bit::Z ? vpiZ : vpiX; }

  // Fills `out` (whose format is set) from a value; strings go to the buffer `buf`.
  bool format(const Value& v, bool isSigned, int32_t kind, p_vpi_value out, bool cbMemory, uint64_t strengthKey) {
    LogicVec bits;
    if (v.isReal) {
      if (out->format == vpiRealVal) {
        out->value.real = v.r;
        return true;
      }
      if (out->format == vpiObjTypeVal) {
        out->format = vpiRealVal;
        out->value.real = v.r;
        return true;
      }
      if (out->format == vpiStringVal) {   // 27.14: a real reads as its decimal string
        char buf[40];
        for (int prec = 1; prec <= 16; ++prec) {   // the shortest text that reads back as the value; at most 16 digits
          std::snprintf(buf, sizeof buf, "%.*g", prec, v.r);
          if (std::strtod(buf, nullptr) == v.r) break;
        }
        std::string t = buf;
        if (cbMemory) {
          char* p = static_cast<char*>(V().cbValueMem(t.size() + 1));
          std::memcpy(p, t.c_str(), t.size() + 1);
          out->value.str = p;
        } else {
          out->value.str = V().valueBuf(t);
        }
        return true;
      }
      bits = lv::fromReal(v.r, 64);   // other formats: the real rounded to an integer
      isSigned = true;
    } else {
      bits = v.v;
    }
    if (out->format == vpiObjTypeVal) {
      out->format = kind == 1 ? vpiIntVal : kind == 2 ? vpiTimeVal : kind == 4 ? vpiScalarVal : vpiVectorVal;
    }
    Vpi& vp = V();
    auto mem = [&](size_t bytes) { return cbMemory ? vp.cbValueMem(bytes) : vp.valueMem(bytes); };
    auto str = [&](std::string t) -> char* {
      if (cbMemory) {
        char* p = static_cast<char*>(vp.cbValueMem(t.size() + 1));
        std::memcpy(p, t.c_str(), t.size() + 1);
        return p;
      }
      return vp.valueBuf(std::move(t));
    };
    switch (out->format) {
      case vpiBinStrVal: out->value.str = str(lv::toBinary(bits)); return true;
      case vpiOctStrVal: out->value.str = str(lv::toOctal(bits)); return true;
      case vpiHexStrVal: out->value.str = str(lv::toHex(bits)); return true;
      case vpiDecStrVal: out->value.str = str(lv::toDecimal(bits, isSigned)); return true;
      case vpiScalarVal: out->value.scalar = scalarOf(bits.width() ? bits.bit(0) : Bit::X); return true;
      case vpiIntVal: {
        LogicVec known = bits;
        for (uint32_t i = 0; i < known.width(); ++i)
          if (known.bit(i) == Bit::X || known.bit(i) == Bit::Z) known.setBit(i, Bit::Zero);
        int64_t r = 0;
        LogicVec w = lv::resize(known, 64, isSigned && known.width() < 64);
        lv::toInt64(w, true, r);
        out->value.integer = static_cast<PLI_INT32>(static_cast<uint32_t>(static_cast<uint64_t>(r)));
        return true;
      }
      case vpiRealVal: {
        LogicVec known = bits;
        for (uint32_t i = 0; i < known.width(); ++i)
          if (known.bit(i) == Bit::X || known.bit(i) == Bit::Z) known.setBit(i, Bit::Zero);
        out->value.real = lv::toReal(known, isSigned);
        return true;
      }
      case vpiStringVal: {
        std::string t = lv::toChars(bits);
        size_t nz = 0;
        while (nz < t.size() && t[nz] == '\0') ++nz;
        out->value.str = str(t.substr(nz));
        return true;
      }
      case vpiVectorVal: {
        uint32_t n = (bits.width() + 31) / 32;
        if (n == 0) n = 1;
        auto* vec = static_cast<s_vpi_vecval*>(mem(sizeof(s_vpi_vecval) * n));
        for (uint32_t w = 0; w < n; ++w) {
          uint32_t a = 0, b = 0;
          for (uint32_t i = 0; i < 32; ++i) {
            uint32_t at = w * 32 + i;
            if (at >= bits.width()) break;
            Bit bt = bits.bit(at);
            if (bt == Bit::One || bt == Bit::X) a |= 1u << i;
            if (bt == Bit::Z || bt == Bit::X) b |= 1u << i;
          }
          vec[w].aval = static_cast<PLI_INT32>(a);
          vec[w].bval = static_cast<PLI_INT32>(b);
        }
        out->value.vector = vec;
        return true;
      }
      case vpiStrengthVal: {
        uint32_t n = bits.width() ? bits.width() : 1;
        auto* st = static_cast<s_vpi_strengthval*>(mem(sizeof(s_vpi_strengthval) * n));
        const std::vector<uint8_t>* packed = nullptr;
        if (auto it = s.netStrength.find(strengthKey); strengthKey != UINT64_MAX && it != s.netStrength.end()) packed = &it->second;
        for (uint32_t i = 0; i < n; ++i) {
          Bit bt = i < bits.width() ? bits.bit(i) : Bit::X;
          st[i].logic = scalarOf(bt);
          int32_t s0 = vpiStrongDrive, s1 = vpiStrongDrive;   // a variable's strength is strong (27.14)
          if (strengthKey != UINT64_MAX) {   // a net: the strengths of its 0 and its 1 component (7.10)
            const sim::SRange r = packed && i < packed->size() ? sim::unpackRange((*packed)[i]) : sim::rangeOf(bt, 6, 6);
            s0 = strengthOf(static_cast<uint8_t>(r.lo < 0 ? -r.lo : 0));
            s1 = strengthOf(static_cast<uint8_t>(r.hi > 0 ? r.hi : 0));
          }
          st[i].s0 = s0;
          st[i].s1 = s1;
        }
        out->value.strength = st;
        return true;
      }
      case vpiTimeVal: {
        auto* t = static_cast<s_vpi_time*>(mem(sizeof(s_vpi_time)));
        uint64_t u = 0;
        LogicVec known = lv::resize(bits, 64, false);
        for (uint32_t i = 0; i < 64; ++i)
          if (known.bit(i) == Bit::One) u |= uint64_t(1) << i;
        t->type = vpiSimTime;
        t->high = static_cast<PLI_UINT32>(u >> 32);
        t->low = static_cast<PLI_UINT32>(u);
        t->real = 0.0;
        out->value.time = t;
        return true;
      }
      case vpiSuppressVal: return true;
      default:
        return fail("VPI-FORMAT", "vpi_get_value: " + std::to_string(out->format) + " is not a value format");
    }
  }

  void getValue(Obj* o, p_vpi_value out) override {
    if (frameFreed(o)) return;
    const InFrame in(*this, o);
    if (udpValue(o, out)) return;
    if (isEvSel(o)) {
      fail("VPI-VALUE", "vpi_get_value: a named event has no value");
      return;
    }
    if (o->type == vpiAttribute) {
      Value v;
      bool sg = false, str = false;
      if (!attrValue(o, v, sg, str)) return;
      if (str && out->format == vpiObjTypeVal) out->format = vpiStringVal;
      format(v, sg, v.isReal ? 3 : 0, out, false, UINT64_MAX);
      return;
    }
    Value v;
    bool isSigned = false;
    int32_t kind = 0;
    if (o->type == vpiSchedEvent) {
      fail("VPI-VALUE", "vpi_get_value: a scheduled event has no value");
      return;
    }
    if (isObject(o) && s.objects[o->a].kind == ObjKind::Event) {   // 26.6.11
      fail("VPI-VALUE", "vpi_get_value: a named event has no value");
      return;
    }
    // 27.14: vpiStrengthVal fills the application's array (one element per bit).
    s_vpi_strengthval* userArray = nullptr;
    if (out->format == vpiStrengthVal) {
      userArray = out->value.strength;
      if (!userArray) {
        fail("VPI-VALUE", "vpi_get_value: vpiStrengthVal with a NULL strength array: value.strength must point to one element per bit (IEEE 1364-2005 27.14)");
        return;
      }
    }
    // 27.14: a string constant reads as vpiStringVal or vpiVectorVal; the closest is the string.
    if (out->format == vpiObjTypeVal && ((o->type == vpiConstant && constType(o->a) == vpiStringConst) || ((o->type == vpiParameter || o->type == vpiSpecParam) && s.params[o->a].isString)))
      out->format = vpiStringVal;
    if (isStringObject(o)) {
      if (out->format == vpiObjTypeVal) out->format = vpiStringVal;
      if (out->format != vpiStringVal) {
        fail("VPI-VALUE", "vpi_get_value: a variable of type string reads as vpiStringVal (Verilog-AMS 3.3)");
        return;
      }
      out->value.str = V().valueBuf(textOf(o));
      return;
    }
    if (!read(o, v, isSigned, kind)) return;
    auto copyOut = [&](uint32_t n) {
      if (!userArray) return;
      std::memcpy(userArray, out->value.strength, sizeof(s_vpi_strengthval) * n);
      out->value.strength = userArray;
    };
    uint64_t key = UINT64_MAX;
    if (isObject(o) && s.objects[o->a].kind == ObjKind::Net) key = (uint64_t(s.rep(static_cast<uint32_t>(o->a))) << 32) | (o->c ? o->c - 1 : 0);
    if (out->format == vpiStrengthVal && key != UINT64_MAX && o->b) {
      // One bit of a net: its strength from the whole net's.
      Value whole;
      Obj tmp = *o;
      tmp.b = 0;
      bool sg;
      int32_t k;
      if (!read(&tmp, whole, sg, k)) return;
      if (!format(whole, sg, k, out, false, key)) return;
      out->value.strength += o->b - 1;
      copyOut(1);
      return;
    }
    if (userArray && v.isReal) {
      fail("VPI-VALUE", "vpi_get_value: a real value has no strength (vpiStrengthVal)");
      return;
    }
    if (format(v, isSigned, kind, out, false, key)) copyOut(std::max<uint32_t>(1, v.v.width()));
  }

  // A value from the application, as `width` bits (or a real).
  bool convert(p_vpi_value in, uint32_t width, bool toReal, bool isSigned, Value& v, bool vectorTarget) {
    switch (in->format) {
      case vpiBinStrVal:
      case vpiOctStrVal:
      case vpiHexStrVal:
      case vpiDecStrVal: {
        if (!in->value.str) return fail("VPI-VALUE", "vpi_put_value: the string is NULL");
        unsigned base = in->format == vpiBinStrVal ? 2 : in->format == vpiOctStrVal ? 8 : in->format == vpiHexStrVal ? 16 : 10;
        std::string text = in->value.str;
        bool negative = base == 10 && !text.empty() && text[0] == '-';
        if (negative) text = text.substr(1);
        LogicVec parsed;
        char bad = 0;
        if (text.empty() || !lv::parseDigits(text, base, parsed, bad)) return fail("VPI-VALUE", "vpi_put_value: `" + std::string(in->value.str) + "` is not a number in this base");
        if (negative) parsed = lv::neg(lv::resize(parsed, std::max<uint32_t>(parsed.width() + 1, width), false));
        if (toReal) {
          v.isReal = true;
          v.r = lv::toReal(parsed, negative);
        } else {
          Bit top = parsed.width() ? parsed.bit(parsed.width() - 1) : Bit::Zero;
          LogicVec r = lv::resize(parsed, width, negative);
          if (!negative && (top == Bit::X || top == Bit::Z))   // an unknown leading digit extends (like a literal)
            for (uint32_t i = parsed.width(); i < width; ++i) r.setBit(i, top);
          v.v = r;
        }
        return true;
      }
      case vpiScalarVal: {
        Bit b;
        switch (in->value.scalar) {
          case vpi0: case vpiL: b = Bit::Zero; break;
          case vpi1: case vpiH: b = Bit::One; break;
          case vpiZ: b = Bit::Z; break;
          case vpiX: case vpiDontCare: b = Bit::X; break;
          default: return fail("VPI-VALUE", "vpi_put_value: " + std::to_string(in->value.scalar) + " is not a scalar value");
        }
        if (toReal) {
          v.isReal = true;
          v.r = b == Bit::One ? 1.0 : 0.0;
        } else {
          v.v = lv::resize(LogicVec::fromBit(b), width, false);
        }
        return true;
      }
      case vpiIntVal:
        if (toReal) {
          v.isReal = true;
          v.r = in->value.integer;
        } else {
          v.v = LogicVec::fromInt(width, in->value.integer);
        }
        return true;
      case vpiRealVal:
        if (toReal) {
          v.isReal = true;
          v.r = in->value.real;
        } else {
          v.v = lv::fromReal(in->value.real, width);
        }
        return true;
      case vpiStringVal: {
        if (toReal) return fail("VPI-VALUE", "vpi_put_value: vpiStringVal cannot be put onto a real (IEEE 1364-2005 27.32)");
        if (!in->value.str) return fail("VPI-VALUE", "vpi_put_value: the string is NULL");
        std::string t = in->value.str;
        LogicVec r(std::max<uint32_t>(width, 1));
        for (size_t i = 0; i < t.size(); ++i) {
          size_t charPos = t.size() - 1 - i;   // the last character is the least significant
          for (uint32_t b = 0; b < 8; ++b) {
            uint64_t at = uint64_t(i) * 8 + b;
            if (at >= width) break;
            r.setBit(static_cast<uint32_t>(at), ((static_cast<unsigned char>(t[charPos]) >> b) & 1) ? Bit::One : Bit::Zero);
          }
        }
        v.v = lv::resize(r, width, false);
        return true;
      }
      case vpiVectorVal: {
        if (!in->value.vector) return fail("VPI-VALUE", "vpi_put_value: the vector is NULL");
        LogicVec r(std::max<uint32_t>(width, 1));
        uint32_t w = toReal ? 64 : width;
        r = LogicVec(w);
        for (uint32_t i = 0; i < w; ++i) {
          uint32_t a = (static_cast<uint32_t>(in->value.vector[i / 32].aval) >> (i % 32)) & 1;
          uint32_t b = (static_cast<uint32_t>(in->value.vector[i / 32].bval) >> (i % 32)) & 1;
          r.setBit(i, a ? (b ? Bit::X : Bit::One) : (b ? Bit::Z : Bit::Zero));
        }
        if (toReal) {
          v.isReal = true;
          v.r = lv::toReal(r, true);
        } else {
          v.v = r;
        }
        return true;
      }
      case vpiStrengthVal: {
        if (vectorTarget) return fail("VPI-VALUE", "vpi_put_value: vpiStrengthVal cannot be put onto a vector (IEEE 1364-2005 27.32)");
        if (!in->value.strength) return fail("VPI-VALUE", "vpi_put_value: the strength is NULL");
        s_vpi_value sc;
        sc.format = vpiScalarVal;
        sc.value.scalar = in->value.strength->logic;
        return convert(&sc, width, toReal, isSigned, v, vectorTarget);
      }
      case vpiTimeVal: {
        if (!in->value.time) return fail("VPI-VALUE", "vpi_put_value: the time is NULL");
        uint64_t u = (uint64_t(in->value.time->high) << 32) | in->value.time->low;
        if (toReal) {
          v.isReal = true;
          v.r = static_cast<double>(u);
        } else {
          v.v = LogicVec(width, u);
        }
        return true;
      }
      default:
        return fail("VPI-VALUE", "vpi_put_value: " + std::to_string(in->format) + " is not a value format for a put");
    }
  }

  uint64_t after(uint64_t ticks) const { return ticks > UINT64_MAX - s.now ? UINT64_MAX : s.now + ticks; }   // time does not wrap
  uint64_t ticksOf(const s_vpi_time* t, uint32_t scope) {
    if (t->type == vpiSimTime) return (uint64_t(t->high) << 32) | t->low;
    if (t->type == vpiScaledRealTime) {
      if (scope == kNone32) {
        double ticks = std::round(t->real);
        return !(ticks > 0) ? 0 : ticks >= 0x1p64 ? UINT64_MAX : static_cast<uint64_t>(ticks);
      }
      return s.delayTicks(t->real, scope);
    }
    return 0;
  }
  // The scope an object belongs to, whose time unit its times have (27.16); kNone32: none, the simulation's unit.
  uint32_t scopeOf(Obj* o) const {
    if (!o) return kNone32;
    if (isSyntax(o) || isEvSel(o)) return static_cast<uint32_t>(o->b);
    if (isPrim(o) || o->type == vpiPrimTerm) return primScope(o);
    if (o->type == vpiContAssign || o->type == vpiContAssignBit) return s.assigns[o->a].scope;
    if (o->type == vpiInitial || o->type == vpiAlways) return s.design.items[o->a].scope;
    if (o->type == vpiModPath) return s.paths[o->a].scope;
    if (o->type == vpiTchk) return s.timingChecks[o->a].scope;
    if isObject(o) return s.objects[o->a].scope;
    if (isScopeType(o->type)) return static_cast<uint32_t>(o->a);
    if (o->type == vpiParameter || o->type == vpiSpecParam) return s.params[o->a].scope;
    if (o->type == vpiPort || o->type == vpiPortBit) return static_cast<uint32_t>(o->a);
    if (o->type == vpiSysTaskCall || (o->type == vpiSysFuncCall && o->c != 2)) return sites[o->a].scope;
    if (isExprHandle(o)) return static_cast<uint32_t>(o->b);
    return kNone32;
  }

  Obj* putValue(Obj* o, p_vpi_value in, p_vpi_time t, int32_t flags) override {
    if (frameFreed(o)) return nullptr;
    const InFrame inFrame(*this, o);
    int32_t mode = flags & 0xFFF;
    bool returnEvent = (flags & vpiReturnEvent) != 0;
    if (mode == vpiCancelEvent) {
      if (o->type != vpiSchedEvent) return failObj("VPI-ARG", "vpi_put_value: vpiCancelEvent takes a vpiSchedEvent handle");
      if (Put* p = livePut(o->a, static_cast<uint32_t>(o->b))) endPut(*p);   // cancelling an event that happened is no error
      return nullptr;
    }
    if (o->type == vpiSysFuncCall && o->c == 0) {
      Site& st = sites[o->a];
      if (mode != vpiNoDelay && mode != 0) return failObj("VPI-ARG", "vpi_put_value: the value of a system function is put with vpiNoDelay (IEEE 1364-2005 27.32)");
      if (!in) return failObj("VPI-ARG", "vpi_put_value: the value is NULL");
      const vpi::Systf& f = V().systfs()[st.systf];
      bool real = f.funcType() == vpiRealFunc;
      Value v;
      if (!convert(in, s.exprs[st.expr].width, real, s.exprs[st.expr].isSigned(), v, true)) return nullptr;
      // Verilog-AMS 12.30: a value put on a function that is not active (its calltf is not
      // running) is ignored.
      bool active = !inCompiletf && std::find(callStack.begin(), callStack.end(), static_cast<uint32_t>(o->a)) != callStack.end();
      if (active) st.ret = v;
      return nullptr;
    }
    if (o->type == vpiSysTaskCall) return failObj("VPI-ARG", "vpi_put_value: a system task returns no value");
    if (o->type == vpiAttribute) return failObj("VPI-ARG", "vpi_put_value: an attribute is a constant (IEEE 1364-2005 26.6.42)");
    if (isEvSel(o)) {
      Obj* el = nullptr;
      if (!evSelElement(o, el)) return nullptr;
      return putValue(el, in, t, flags);
    }
    if (isObject(o) && s.objects[o->a].kind == ObjKind::Event && s.objects[o->a].isAuto)
      return failObj("VPI-ARG", "vpi_put_value: an event of an automatic task or function lives in an activation frame, which the VPI does not reach (IEEE 1364-2005 26.6.20)");
    s_vpi_value asNumber;
    if (isStringObject(o) && in && mode != vpiReleaseFlag) {
      if (in->format != vpiStringVal || !in->value.str) return failObj("VPI-VALUE", "vpi_put_value: a variable of type string takes a vpiStringVal (Verilog-AMS 3.3)");
      asNumber.format = vpiIntVal;
      asNumber.value.integer = static_cast<int32_t>(s.stringId(in->value.str));
      in = &asNumber;
    }
    if (inReadOnly)
      return failObj("VPI-TIME", "vpi_put_value: no value can be written from a read-only synchronisation callback (IEEE 1364-2005 27.33.2)");
    if (o->type == vpiParameter || o->type == vpiSpecParam) return failObj("VPI-ARG", "vpi_put_value: a parameter's value cannot be changed (IEEE 1364-2005 27.32)");
    if (o->type == vpiUdp) {   // 27.32 / Verilog-AMS 12.30: a sequential UDP takes its new state now, whatever its delay
      Gate& g = s.gates[o->a];
      if (g.kind != GateKind::Udp || !s.udps[g.udp].table.sequential()) return failObj("VPI-ARG", "vpi_put_value: only a sequential UDP takes a value");
      if (mode != vpiNoDelay) return failObj("VPI-ARG", "vpi_put_value: a sequential UDP takes its value with vpiNoDelay (IEEE 1364-2005 27.32)");
      if (!in) return failObj("VPI-ARG", "vpi_put_value: the value is NULL");
      Value nv;
      if (!convert(in, 1, false, false, nv, false)) return nullptr;
      const Bit b = nv.v.bit(0);
      g.udpState = g.state = b;
      g.hasLast = true;
      ++g.generation;   // a change still scheduled from before is gone
      s.driveGate(static_cast<uint32_t>(o->a), b);
      return nullptr;
    }
    if (!isObject(o)) {
      const char* n = vpi::typeName(o->type);
      return failObj("VPI-ARG", std::string("vpi_put_value: a ") + (n ? n : "object") + " takes no value");
    }
    uint32_t id = s.rep(static_cast<uint32_t>(o->a));
    const Object& ob = s.objects[id];
    if (isArray(o)) return failObj("VPI-ARG", "vpi_put_value: put a value onto an element of an array");
    uint32_t elem = o->c ? static_cast<uint32_t>(o->c - 1) : 0;
    const bool isEvent = ob.kind == ObjKind::Event;
    if (isEvent && (mode == vpiNoDelay || mode == 0)) return trigger(id, elem), nullptr;   // 27.32: the named event toggles; no value is needed
    if (!in && !isEvent && mode != vpiReleaseFlag) return failObj("VPI-ARG", "vpi_put_value: the value is NULL");
    if (mode != vpiNoDelay && mode != vpiInertialDelay && mode != vpiTransportDelay && mode != vpiPureTransportDelay && mode != vpiForceFlag &&
        mode != vpiReleaseFlag)
      return failObj("VPI-ARG", "vpi_put_value: " + std::to_string(mode) + " is not a delay mode");
    bool real = ob.kind == ObjKind::Real;
    uint32_t width = o->b ? 1 : ob.width;
    int64_t lo = o->b ? static_cast<int64_t>(o->b - 1) : 0;
    bool vectorTarget = !real && width > 1;
    if (isEvent && (mode == vpiForceFlag || mode == vpiReleaseFlag)) return failObj("VPI-ARG", "vpi_put_value: a named event cannot be forced (IEEE 1364-2005 9.3.2)");
    Value v;
    // A release gives value_p the value after it (27.32): what it holds before is not read.
    if (!isEvent && mode != vpiReleaseFlag && !convert(in, width, real, ob.isSigned, v, vectorTarget)) return nullptr;
    if (mode == vpiForceFlag || mode == vpiReleaseFlag) {
      if (mode == vpiForceFlag) {
        OverrideRt ov;
        ov.obj = id, ov.elem = elem, ov.lo = lo, ov.width = width, ov.scope = ob.scope, ov.force = true, ov.isReal = real;
        ov.value = std::move(v.v), ov.real = v.r;
        s.startOverride(std::move(ov));
      } else {
        s.endOverride(id, elem, lo, width, true);
      }
      overrideDone(mode == vpiForceFlag ? cbForce : cbRelease, nullptr, id);
      if (mode == vpiReleaseFlag && in) getValue(o, in);   // 27.32: value_p holds the value after the release
      return nullptr;
    }
    if (mode == vpiNoDelay) {
      write(id, elem, lo, width, real, v);
      if (in->format == vpiStrengthVal && ob.kind == ObjKind::Net && ob.width == 1) {   // the strength it says, until a driver changes
        s.netStrength[(uint64_t(id) << 32) | elem] = {sim::packRange(sim::rangeOf(v.v.bit(0), static_cast<uint8_t>(levelOf(in->value.strength->s0)), static_cast<uint8_t>(levelOf(in->value.strength->s1))))};
        s.strengthChanged(id);
      }
      return nullptr;
    }
    if (s.objects[id].isAuto) return failObj("VPI-ARG", "vpi_put_value: a value with a delay cannot be put on an automatic variable (IEEE 1364-2005 26.6.20)");
    if (!t) return failObj("VPI-ARG", "vpi_put_value: a delay mode needs a time");
    if (t->type != vpiSimTime && t->type != vpiScaledRealTime) return failObj("VPI-ARG", "vpi_put_value: the delay is vpiSimTime or vpiScaledRealTime");
    const uint64_t at = after(ticksOf(t, ob.scope));
    // Inertial: every event scheduled on the object goes; transport: those later than this one. Another bit
    // of the same vector is another object.
    if (auto it = livePuts.find((uint64_t(id) << 32) | elem); it != livePuts.end())
      for (uint32_t other : std::vector<uint32_t>(it->second)) {
        const Put& q = puts[other];
        const bool same = q.lo < lo + int64_t(width) && lo < q.lo + int64_t(q.width);
        if (same && (mode == vpiInertialDelay || (mode == vpiTransportDelay && q.at > at))) endPut(puts[other]);
      }
    Put p;
    p.obj = id, p.elem = elem, p.lo = lo, p.width = width, p.isReal = real, p.at = at, p.event = isEvent;
    if (real) p.real = v.r;
    else p.value = v.v;
    p.serial = ++putSerial;
    uint32_t pid = static_cast<uint32_t>(puts.size());
    if (freePuts.empty()) puts.emplace_back();
    else pid = freePuts.back(), freePuts.pop_back();
    puts[pid] = std::move(p);
    livePuts[putKey(puts[pid])].push_back(pid);
    Event ev;
    ev.kind = Event::VpiPut;
    ev.a = pid, ev.b = putSerial;
    s.schedule(at, std::move(ev), at == s.now ? 1 : 0);
    return returnEvent ? make(vpiSchedEvent, pid, uint64_t(id) << 32 | putSerial) : nullptr;
  }
  void trigger(uint32_t id, uint32_t elem) {
    LogicVec& cur = s.objVal(id, elem);
    int64_t n = 0;
    lv::toInt64(cur, false, n);
    cur = LogicVec(32, static_cast<uint64_t>(n + 1));
    s.changed(id);
  }
  static uint32_t levelOf(int32_t st) {   // vpiStrongDrive -> 6: strengthOf's inverse
    for (uint8_t l = 0; l < 8; ++l)
      if (strengthOf(l) == st) return l;
    return 6;
  }
  void write(uint32_t id, uint32_t elem, int64_t lo, uint32_t width, bool real, const Value& v) {
    const Object& ob = s.objects[id];
    if (real) {
      s.writeReal(id, elem, v.r);
      return;
    }
    if (ob.kind == ObjKind::Net) {
      // 27.32: the value overrides the resolved value of the net until a driver changes.
      LogicVec& cur = s.objVal(id, elem);
      LogicVec next = cur;
      lv::assignPart(next, lo, lv::resize(v.v, width, false));
      if (next == cur) return;
      cur = std::move(next);
      s.changed(id);
      return;
    }
    s.writeBits(id, elem, lo, lv::resize(v.v, width, false), true);
  }

  // ======================================================================================
  // Delays and time (27.8, 27.16, 27.29)
  // ======================================================================================
  void fillTime(s_vpi_time& t, uint64_t ticks, uint32_t scope) {
    t.high = static_cast<PLI_UINT32>(ticks >> 32);
    t.low = static_cast<PLI_UINT32>(ticks);
    int unit = scope == kNone32 ? s.precision : s.scopes[scope].timeUnit;
    t.real = static_cast<double>(ticks) * std::pow(10.0, s.precision - unit);
  }
  void getTime(Obj* o, p_vpi_time t) override {
    if (o && o->type == vpiTimeQueue) {   // the time of the queue
      fillTime(*t, o->a, kNone32);
      return;
    }
    uint32_t scope = scopeOf(o);
    if (t->type == vpiAnalogTime) {
      t->real = static_cast<double>(s.now) * std::pow(10.0, s.precision);
      t->high = t->low = 0;
      return;
    }
    fillTime(*t, s.now, scope);
  }
  int32_t timePrecision() override { return s.precision; }

  void getDelays(Obj* o, p_vpi_delay d) override {
    if (specifyDelays(o, d, false)) return;
    if (o->type == vpiDelayControl) {   // Verilog-AMS 12.11: a delay control has its one delay
      Obj* e = handle(vpiDelay, o);
      V().clearError();
      if (!e || !isExprHandle(e)) {
        fail("VPI-DELAY", "vpi_get_delays: this delay control's delay is not a constant");
        return;
      }
      if (d->no_of_delays != 1) {
        fail("VPI-DELAY", "vpi_get_delays: a delay control has 1 delay");
        return;
      }
      uint32_t sc = scopeOf(e);
      setDelay(d, 0, s.delayOf(static_cast<uint32_t>(e->a), sc), sc);
      return;
    }
    const uint32_t* exprs3 = nullptr;
    uint8_t n = 0;
    uint32_t scope = 0;
    const bool net = isObject(o) && s.objects[o->a].kind == ObjKind::Net;
    if (isPrim(o)) {
      std::tie(exprs3, n, scope) = delaysOf(isPass(o) ? 3 : 1, static_cast<uint32_t>(o->a));
    } else if (o->type == vpiContAssign || o->type == vpiContAssignBit) {
      std::tie(exprs3, n, scope) = delaysOf(2, static_cast<uint32_t>(o->a));
    } else if (net) {   // 26.6.6: the net's own delay (7.14)
      if (s.netDelays.count(static_cast<uint32_t>(o->a))) std::tie(exprs3, n, scope) = delaysOf(4, static_cast<uint32_t>(o->a));
    } else if (o->type == vpiModPath) {
      const PathRt& p = s.paths[o->a];
      int k = d->no_of_delays;
      if (k != 1 && k != 2 && k != 3 && k != 6 && k != 12) {
        fail("VPI-DELAY", "vpi_get_delays: a module path has 1, 2, 3, 6 or 12 delays");
        return;
      }
      static const int idx[13][12] = {{}, {0}, {0, 1}, {0, 1, 2}, {}, {}, {0, 1, 2, 3, 4, 5}, {}, {}, {}, {}, {}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}};
      for (int i = 0; i < k; ++i) setDelay(d, i, p.delay[idx[k][i]], p.scope);
      return;
    } else {
      fail("VPI-DELAY", "vpi_get_delays: this object has no delays");
      return;
    }
    if (n == 0) {
      fail("VPI-DELAY", "vpi_get_delays: this object was written without a delay");
      return;
    }
    int k = d->no_of_delays;
    // 27.8: a primitive has 2 or 3 delays; a continuous assignment 1 to 3 (Verilog-AMS 12.11).
    if (k < (isPrim(o) ? 2 : 1) || k > 3) {
      fail("VPI-DELAY", !isPrim(o) ? "vpi_get_delays: a continuous assignment has 1, 2 or 3 delays (Verilog-AMS 12.11)"
                                                 : "vpi_get_delays: a primitive has 2 or 3 delays (IEEE 1364-2005 27.8)");
      return;
    }
    for (int i = 0; i < k; ++i) {
      uint64_t ticks = 0;
      uint32_t e = kNone32;
      if (n == 1) e = exprs3[0];
      else if (n >= 2) e = i < n ? exprs3[i] : kNone32;
      auto source = [&](uint32_t expr) {
        const uint64_t inUse = s.delayOf(expr, scope);
        const auto node = s.mtmDelays.find(expr);
        return node == s.mtmDelays.end() ? Mtm::all(inUse) : written(node->second.first, node->second.second, inUse);
      };
      Mtm m = Mtm::all(ticks);
      if (n == 2 && i == 2) {   // turn-off: the smaller of rise and fall
        const Mtm a = mtmOf(o, 0, source(exprs3[0])), b = mtmOf(o, 1, source(exprs3[1]));
        m = {std::min(a.min, b.min), std::min(a.typ, b.typ), std::min(a.max, b.max)};
      } else if (e != kNone32) {
        m = mtmOf(o, n == 1 ? 0 : i, source(e));
      }
      setDelay(d, i, m, scope);
    }
  }
  void setDelay(p_vpi_delay d, int i, uint64_t ticks, uint32_t scope) { setDelay(d, i, Mtm::all(ticks), scope); }
  void setDelay(p_vpi_delay d, int i, const Mtm& m, uint32_t scope) {
    int per = (d->mtm_flag ? 3 : 1) * (d->pulsere_flag ? 3 : 1);
    for (int j = 0; j < per; ++j) {
      s_vpi_time& t = d->da[i * per + j];
      t.type = d->time_type;
      fillTime(t, !d->mtm_flag || j % 3 == 1 ? m.typ : j % 3 == 0 ? m.min : m.max, scope);
    }
  }
  void putDelays(Obj* o, p_vpi_delay d) override {
    if (!d || !d->da) {
      fail("VPI-ARG", std::string("vpi_put_delays: ") + (d ? "the delay array (da) is NULL" : "the delay structure is NULL"));
      return;
    }
    if (d->time_type != vpiScaledRealTime && d->time_type != vpiSimTime) {
      fail("VPI-ARG", "vpi_put_delays: time_type is vpiScaledRealTime or vpiSimTime");
      return;
    }
    if (specifyDelays(o, d, true)) return;
    uint32_t* exprs3 = nullptr;
    uint8_t* n = nullptr;
    uint32_t scope = 0;
    if (isPrim(o) && isPass(o)) {
      exprs3 = s.switches[o->a].delay;
      n = &s.switches[o->a].delays;
      scope = s.switches[o->a].scope;
    } else if (isPrim(o)) {
      exprs3 = s.gates[o->a].delay;
      n = &s.gates[o->a].delays;
      scope = s.gates[o->a].scope;
    } else if (o->type == vpiContAssign) {
      exprs3 = s.assigns[o->a].delay;
      n = &s.assigns[o->a].delays;
      scope = s.assigns[o->a].scope;
    } else {
      fail("VPI-DELAY", "vpi_put_delays: this object's delays cannot be changed here");
      return;
    }
    int k = d->no_of_delays;
    if (k < (o->type == vpiContAssign ? 1 : 2) || k > 3) {
      fail("VPI-DELAY", o->type == vpiContAssign ? "vpi_put_delays: a continuous assignment takes 1, 2 or 3 delays (Verilog-AMS 12.29)"
                                                 : "vpi_put_delays: a primitive takes 2 or 3 delays (Verilog-AMS 12.29)");
      return;
    }
    int per = (d->mtm_flag ? 3 : 1) * (d->pulsere_flag ? 3 : 1);
    int pick = d->mtm_flag ? 1 : 0;   // the typical value
    for (int i = 0; i < k; ++i) {
      const s_vpi_time& t = d->da[i * per + pick];
      double units = d->time_type == vpiSimTime ? static_cast<double>((uint64_t(t.high) << 32) | t.low) * std::pow(10.0, s.precision - s.scopes[scope].timeUnit) : t.real;
      if (d->append_flag && i < *n) units += static_cast<double>(s.delayOf(exprs3[i], scope)) * std::pow(10.0, s.precision - s.scopes[scope].timeUnit);
      const uint64_t old = i < *n ? s.delayOf(exprs3[i], scope) : 0;
      exprs3[i] = s.addRealConst(units, 0);
      notePut(o, i, d, scope, s.delayOf(exprs3[i], scope), old);
    }
    *n = static_cast<uint8_t>(k);
  }

  // ======================================================================================
  // Callbacks (27.33)
  // ======================================================================================
  static bool isTimeReason(int32_t r) {
    return r == cbAtStartOfSimTime || r == cbReadWriteSynch || r == cbReadOnlySynch || r == cbNextSimTime || r == cbAfterDelay || r == cbNBASynch || r == cbAtEndOfSimTime;
  }
  static bool isActionReason(int32_t r) {   // 27.33.3: simulator actions and features, found by NULL
    return r == cbEndOfCompile || r == cbStartOfSimulation || r == cbEndOfSimulation || r == cbError || r == cbTchkViolation || r == cbStartOfSave ||
           r == cbEndOfSave || r == cbStartOfRestart || r == cbEndOfRestart || r == cbStartOfReset || r == cbEndOfReset || r == cbEnterInteractive ||
           r == cbExitInteractive || r == cbInteractiveScopeChange || r == cbUnresolvedSystf || r == cbPLIError || r == cbSignal;
  }
  // ---- action callbacks of the run's statements (27.33.1, 27.33.3) ----
  // A force, release, assign or deassign of object `target` (a statement's, or `stmt`
  // NULL: vpi_put_value's) has happened: the callbacks of `reason` on it or on NULL.
  // The force and procedural assign statements in effect, by target (26.6.6 i-j, 26.6.23):
  // drivers of their target, loads of what their right-hand side reads.
  std::unordered_map<uint32_t, Obj*> activeForce, activeAssign;
  bool stmtReads(Obj* stmt, uint32_t id) {
    uint32_t node = static_cast<uint32_t>(stmt->a), scope = static_cast<uint32_t>(stmt->b);
    uint32_t rhs = s.ast.rhs(NodeId(node));
    if (!rhs) return false;
    bool found = false;
    auto walk = [&](auto&& self, uint32_t n) -> void {
      if (found || !n) return;
      if (s.kind(n) == NodeKind::Ident) {
        if (Obj* o = nameFrom(scope, std::string(s.tokText(s.ast.mainToken(NodeId(n)))));
            o && isObject(o) && s.rep(static_cast<uint32_t>(o->a)) == s.rep(id))
          found = true;
        return;
      }
      s.ast.forEachChild(NodeId(n), [&](NodeId c) { self(self, c.v); });
    };
    walk(walk, rhs);
    return found;
  }
  void overrideDone(int32_t reason, Obj* stmt, uint32_t target) {
    if (target != kNone32) {
      uint32_t key = s.rep(target);
      if (reason == cbForce) {
        if (stmt) activeForce[key] = stmt;
        else activeForce.erase(key);   // a force from the application replaces the statement's
      } else if (reason == cbRelease) {
        activeForce.erase(key);
      } else if (reason == cbAssign) {
        activeAssign[key] = stmt;
      } else if (reason == cbDeassign) {
        activeAssign.erase(key);
      }
    }
    Vpi& v = V();
    for (size_t i = 0; i < v.callbackCount(); ++i) {
      vpi::Callback* cb = v.callback(static_cast<uint32_t>(i));
      if (!cb || cb->removed || cb->data.reason != reason) continue;
      Obj* on = cb->data.obj ? v.obj(cb->data.obj) : nullptr;
      if (on && (target == kNone32 || s.rep(static_cast<uint32_t>(on->a)) != s.rep(target))) continue;
      s_vpi_time t{};
      s_vpi_time* tp = nullptr;
      uint32_t scope = target == kNone32 ? kNone32 : s.objects[target].scope;
      if (!cb->hasTime || cb->time.type != vpiSuppressTime) {
        t.type = cb->hasTime && cb->time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
        fillTime(t, s.now, scope);
        tp = &t;
      }
      s_vpi_value val{};
      s_vpi_value* vp = nullptr;
      if (target != kNone32 && cb->hasValue && cb->value.format != vpiSuppressVal) {   // the resultant value of the target
        val.format = cb->value.format;
        getValue(objHandle(target), &val);
        vp = &val;
      }
      v.fire(*cb, stmt ? stmt : target != kNone32 ? objHandle(target) : nullptr, tp, vp);
    }
  }
  void scopeDisabled(uint32_t scope, Obj* stmt) {
    Vpi& v = V();
    for (size_t i = 0; i < v.callbackCount(); ++i) {
      vpi::Callback* cb = v.callback(static_cast<uint32_t>(i));
      if (!cb || cb->removed || cb->data.reason != cbDisable) continue;
      Obj* on = cb->data.obj ? v.obj(cb->data.obj) : nullptr;
      if (on && on->a != scope) continue;
      s_vpi_time t{};
      t.type = vpiSimTime;
      fillTime(t, s.now, scope);
      v.fire(*cb, stmt ? stmt : scopeHandle(scope), &t, nullptr);
    }
  }
  void tchkViolated(uint32_t id) {
    Vpi& v = V();
    for (size_t i = 0; i < v.callbackCount(); ++i) {
      vpi::Callback* cb = v.callback(static_cast<uint32_t>(i));
      if (!cb || cb->removed || cb->data.reason != cbTchkViolation) continue;
      s_vpi_time t{};
      t.type = vpiSimTime;
      fillTime(t, s.now, s.timingChecks[id].scope);
      v.fire(*cb, make(vpiTchk, id), &t, nullptr);
    }
  }
  // The object a procedural assign/force/deassign/release statement targets.
  uint32_t overrideTarget(Obj* stmt) {
    Obj* lhs = stmt ? stmtRelation(vpiLhs, stmt) : nullptr;
    V().clearError();
    if (!lhs) return kNone32;
    if isObject(lhs) return static_cast<uint32_t>(lhs->a);
    Obj* parent = handle(vpiParent, lhs);
    V().clearError();
    if (parent && isObject(parent)) return static_cast<uint32_t>(parent->a);
    return kNone32;
  }

  std::vector<uint8_t> strengthOfWatch(Obj* o) const {
    if (!isObject(o) || s.objects[o->a].kind != ObjKind::Net) return {};
    auto it = s.netStrength.find((uint64_t(s.rep(static_cast<uint32_t>(o->a))) << 32) | (o->c ? o->c - 1 : 0));
    if (it == s.netStrength.end()) return {};
    if (o->b) return o->b <= it->second.size() ? std::vector<uint8_t>{it->second[o->b - 1]} : std::vector<uint8_t>{};
    return it->second;
  }
  bool addCallback(vpi::Callback& cb) override {
    int32_t r = cb.data.reason;
    Obj* obj = cb.data.obj ? V().obj(cb.data.obj) : nullptr;
    if (obj && (isEvSel(obj) || obj->type == vpiAttribute || isUdpObj(obj)))
      return fail("VPI-ARG", std::string("vpi_register_cb: no callback can be placed on a ") + vpi::typeName(obj->type) + " of this kind");
    switch (r) {
      case cbValueChange: {
        if (!obj) return fail("VPI-ARG", "vpi_register_cb: cbValueChange needs an object");
        // No time or value structure: the callback reports neither (as vpiSuppressTime / vpiSuppressVal).
        if (isObject(obj) && s.objects[obj->a].isAuto)
          return fail("VPI-ARG", "vpi_register_cb: a value change callback on an automatic variable is illegal (IEEE 1364-2005 26.6.20)");
        if (obj->type == vpiEventStmt) {   // 27.33.1: each execution of the statement
          eventStmtCbs[static_cast<uint32_t>(obj->a)].push_back(cb.id);
          s.watchStatements();
          return true;
        }
        std::vector<uint32_t> over;   // the objects an expression is made of
        uint32_t id = 0;
        if isObject(obj) id = s.rep(static_cast<uint32_t>(obj->a));
        else if (obj->type == vpiPrimTerm || isPrim(obj)) {
          const uint32_t t = obj->type == vpiPrimTerm ? static_cast<uint32_t>(obj->b - 1) : 0;
          if (isPass(obj)) {
            const SwitchRt& w = s.switches[obj->a];
            if (t < 2) over.push_back((t ? w.b : w.a).obj);
            else s.collectReads(w.ctl, over);
          } else if (const Gate& g = s.gates[obj->a]; t < g.outputs.size()) {
            over.push_back(s.lvals[g.outputs[t]].obj);
          } else {
            s.collectReads(g.inputs[t - g.outputs.size()], over);
          }
        } else if (obj->type == vpiContAssign || obj->type == vpiContAssignBit) {   // 26.6.24 b
          s.collectReads(s.assigns[obj->a].expr, over);
        } else if (isExprHandle(obj) && obj->type != vpiConstant) {
          s.collectReads(static_cast<uint32_t>(obj->a), over);
        }
        if (!over.empty()) {
        } else if isObject(obj) {
        } else if (obj->type == vpiPort || obj->type == vpiPortBit) {
          const PortInfo& p = s.modulePorts[static_cast<uint32_t>(obj->a)][obj->b];
          for (const elab::PortPart& q : p.parts) over.push_back(q.obj);
          if (p.obj == kNone32 && over.empty()) return fail("VPI-ARG", "vpi_register_cb: a null port has no value");
          if (p.obj != kNone32) id = s.rep(p.obj);
        } else if (obj->type == vpiParameter || obj->type == vpiConstant) {
          return fail("VPI-ARG", "vpi_register_cb: a parameter or constant does not change");
        } else {
          return fail("VPI-ARG", "vpi_register_cb: cbValueChange takes an expression, a terminal, a continuous assignment, a named event or an event statement");
        }
        Watch w;
        w.cb = cb.id;
        w.obj = V().make(obj->type, obj->a, obj->b, obj->c);
        bool sg;
        int32_t k;
        if (isArray(w.obj)) {
          for (uint32_t e = 0; e < s.objects[w.obj->a].count; ++e) {
            Obj el = *w.obj;
            el.type = elemType(static_cast<uint32_t>(w.obj->a));
            el.c = e + 1;
            Value ev;
            read(&el, ev, sg, k);
            w.elems.push_back(ev);
          }
          w.hasLast = true;
        } else {
          w.hasLast = read(w.obj, w.last, sg, k);
        }
        V().clearError();
        if (cb.hasValue && cb.value.format == vpiStrengthVal) w.strength = strengthOfWatch(w.obj), w.hasStrength = true;
        s.vpiWatching = true;
        if (over.empty()) {
          watches[id].push_back(std::move(w));
          return true;
        }
        for (uint32_t& x : over) x = s.rep(x);
        std::ranges::sort(over);
        over.erase(std::unique(over.begin(), over.end()), over.end());
        for (uint32_t x : over) watches[x].push_back(w);
        return true;
      }
      case cbNBASynch:
      case cbAtEndOfSimTime:
      case cbReadWriteSynch:
      case cbReadOnlySynch:
      case cbAfterDelay:
      case cbAtStartOfSimTime: {
        if (!cb.hasTime || (cb.time.type != vpiSimTime && cb.time.type != vpiScaledRealTime))
          return fail("VPI-TIME", "vpi_register_cb: this reason needs a time of type vpiSimTime or vpiScaledRealTime (IEEE 1364-2005 27.33.2)");
        uint64_t ticks = ticksOf(&cb.time, scopeOf(obj));
        const uint64_t at = r == cbAtStartOfSimTime ? ticks : after(ticks);
        if (r == cbAtStartOfSimTime && at < s.now) return fail("VPI-TIME", "vpi_register_cb: cbAtStartOfSimTime for a time that has passed");
        if ((r == cbReadWriteSynch || r == cbNBASynch || r == cbAtEndOfSimTime) && inReadOnly && at == s.now)
          return fail("VPI-TIME", "vpi_register_cb: a synchronisation callback of delay zero from the read-only region of the same time (IEEE 1364-2005 27.33.2)");
        if (r == cbAtStartOfSimTime && at == s.now && !inAtStart && V().host())
          if (!s.elaborating && started)
            return fail("VPI-TIME", "vpi_register_cb: cbAtStartOfSimTime for the current time, from a later region of it (IEEE 1364-2005 27.33.2)");
        cb.when = at;
        (r == cbReadWriteSynch ? readWrite : r == cbNBASynch ? nbaSynch : r == cbAtEndOfSimTime ? atEnd : r == cbReadOnlySynch ? readOnly : atStart).emplace(at, cb.id);
        Event ev;
        ev.kind = Event::VpiMarker;
        s.schedule(at, std::move(ev), 0);
        return true;
      }
      case cbNextSimTime:
        nextTime.emplace_back(cb.id, s.now);   // the time structure is ignored (27.33.2)
        return true;
      case cbStmt: {
        if (!obj) return fail("VPI-ARG", "vpi_register_cb: cbStmt needs a statement, a named block or a module");
        if (isStmt(obj)) stmtCbs[static_cast<uint32_t>(obj->a)].push_back(cb.id);
        else if (obj->type == vpiNamedBegin || obj->type == vpiNamedFork) stmtCbs[s.scopes[obj->a].defNode].push_back(cb.id);
        else if (obj->type == vpiModule) moduleStmtCbs[static_cast<uint32_t>(obj->a)].push_back(cb.id);
        else return fail("VPI-ARG", "vpi_register_cb: cbStmt takes a statement (or a scope of statements), not this object");
        s.watchStatements();
        return true;
      }
      case cbForce:
      case cbRelease:
      case cbAssign:
      case cbDeassign:
        // 27.33.1: obj names the object whose force/assign is reported, NULL every one.
        if (obj && !isObject(obj))
          return fail("VPI-ARG", "vpi_register_cb: the object of a force, release, assign or deassign callback is a net or a variable (or NULL)");
        return true;
      case cbDisable:
        if (obj && !(isScopeType(obj->type) && obj->type != vpiModule))
          return fail("VPI-ARG", "vpi_register_cb: the object of cbDisable is a named block, task or function (or NULL)");
        return true;
      case cbTchkViolation:   // an action (27.33.3): obj is not used to find it
        return true;
      default:
        return fail("VPI-REASON", "vpi_register_cb: reason " + std::to_string(r) + " is not a digital simulation reason");
    }
  }
  void removeCallback(vpi::Callback& cb) override {
    for (auto& [id, list] : watches) std::erase_if(list, [&](const Watch& w) { return w.cb == cb.id; });
    for (auto* m : {&stmtCbs, &moduleStmtCbs, &eventStmtCbs})
      for (auto& [id, list] : *m) std::erase(list, cb.id);
  }

  void fireTimed(std::multimap<uint64_t, uint32_t>& m, uint64_t upTo, bool exact) {
    for (;;) {
      auto it = m.begin();
      if (it == m.end() || it->first > upTo || (exact && it->first != upTo && it->first > s.now)) break;
      uint32_t id = it->second;
      m.erase(it);
      vpi::Callback* cb = V().callback(id);
      if (!cb || cb->removed) continue;
      s_vpi_time t{};
      t.type = cb->time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
      fillTime(t, s.now, scopeOf(cb->data.obj ? V().obj(cb->data.obj) : nullptr));
      V().fire(*cb, nullptr, &t, nullptr);
      cb->removed = true;   // a time callback happens once
      if (s.finished) return;
    }
  }

  // ======================================================================================
  // vpi_control (27.5)
  // ======================================================================================
  int32_t control(int32_t op, va_list ap) override {
    switch (op) {
      case vpiStop:
      case vpiFinish: {
        s.endRun(va_arg(ap, int32_t), op == vpiStop, s.curScope < s.scopes.size() ? s.curScope : 0);
        s.sched.stop();
        return 1;
      }
      case vpiSetInteractiveScope: {   // 27.5: the interactive scope; cbInteractiveScopeChange
        vpiHandle h = va_arg(ap, vpiHandle);
        if (!h || !V().valid(h, "vpi_control")) return fail("VPI-CONTROL", "vpi_control: vpiSetInteractiveScope needs a scope handle") ? 1 : 0;
        Obj* o = V().obj(h);
        if (!isScopeType(o->type)) return fail("VPI-CONTROL", "vpi_control: vpiSetInteractiveScope needs a scope (a module, task, function, named block or generate scope)") ? 1 : 0;
        s.interactiveScope = static_cast<uint32_t>(o->a);
        for (size_t i = 0; i < V().callbackCount(); ++i) {
          vpi::Callback* cb = V().callback(static_cast<uint32_t>(i));
          if (!cb->removed && cb->data.reason == cbInteractiveScopeChange) V().fire(*cb, o, nullptr, nullptr);
        }
        return 1;
      }
      case vpiReset: {   // 12.36: stop_value, reset_value, diagnostic_level, as $reset (IEEE 1364-2005 C.7)
        int32_t stopValue = va_arg(ap, int32_t), resetValue = va_arg(ap, int32_t), diag = va_arg(ap, int32_t);
        (void)stopValue;   // no interactive mode: an application that asks goes on at once
        if (V().composite() || !s.resetRun(1, resetValue, diag, s.curScope < s.scopes.size() ? s.curScope : 0))
          return fail("VPI-CONTROL", "vpi_control: vpiReset restarts only a digital design run on its own (not a mixed-signal run)") ? 1 : 0;
        s.sched.stop();
        return 1;
      }
      default:
        return fail("VPI-CONTROL", "vpi_control: " + std::to_string(op) + " is not an operation") ? 1 : 0;
    }
  }

  sim::FileTable* files() override { return &s.fio; }
};

// ==========================================================================================
// The Sim side
// ==========================================================================================
Sim::~Sim() {
  if (vpi) Vpi::get().detachHost(vpi);
  delete vpi;
}

void Sim::vpiCreate() {
  vpi = new VpiHost(*this);
  vpiOn = true;
  fio.vpiChannels = true;
  fio.toStdout = [](std::string_view text) { std::fwrite(text.data(), 1, text.size(), stdout); };
}

const elab::Elaborator::UserSys* Sim::userSystf(std::string_view name) {
  if (!vpi) return nullptr;
  std::vector<vpi::Systf>& list = Vpi::get().systfs();
  for (uint32_t i = 0; i < list.size(); ++i) {
    const vpi::Systf& f = list[i];
    if (f.analog || f.name != name) continue;
    const size_t number = static_cast<size_t>(std::ranges::find(vpi->userSystf, i) - vpi->userSystf.begin());
    if (number == vpi->userSystf.size()) {
      vpi->userSystf.push_back(i);
      UserSys& u = vpi->userInfo.emplace_back();
      u.index = static_cast<uint32_t>(number);
      u.isFunction = f.isFunction();
      switch (f.funcType()) {
        case vpiRealFunc: u.width = 64, u.flags = EF_Real | EF_Signed; break;
        case vpiTimeFunc: u.width = 64, u.flags = 0; break;
        case vpiSizedFunc:
        case vpiSizedSignedFunc: {
          int32_t w = f.width;
          if (f.d.sizetf) {
            std::fflush(stdout);
            w = f.d.sizetf(f.d.user_data);
            std::fflush(stdout);
          }
          u.width = w > 0 ? static_cast<uint32_t>(w) : 32;
          u.flags = f.funcType() == vpiSizedSignedFunc ? EF_Signed : 0;
          break;
        }
        default: u.width = 32, u.flags = EF_Signed; break;
      }
    }
    return &vpi->userInfo[number];
  }
  // 27.33.3 cbUnresolvedSystf: a name nobody knows; the application may register it now.
  if (elab::sysTaskId(name) == kNone32 && elab::sysFuncId(name) == kNone32 && vpi->unresolved.insert(std::string(name)).second && Vpi::get().fireUnresolved(std::string(name)))
    return userSystf(name);
  return nullptr;
}

void Sim::userCallSite(uint32_t scope, uint32_t node, uint32_t index, uint32_t expr) {
  if (!vpi) return;
  uint64_t key = (uint64_t(scope) << 32) | node;
  auto it = vpi->siteOf.find(key);
  uint32_t site;
  if (it == vpi->siteOf.end()) {
    site = static_cast<uint32_t>(vpi->sites.size());
    VpiHost::Site st;
    st.scope = scope, st.node = node, st.systf = vpi->userSystf[index];
    vpi->sites.push_back(st);
    vpi->siteOf[key] = site;
  } else {
    site = it->second;
  }
  VpiHost::Site& st = vpi->sites[site];
  st.expr = expr;
  st.args = exprs[expr].b;
  const vpi::Systf& f = Vpi::get().systfs()[st.systf];
  st.ret.isReal = f.funcType() == vpiRealFunc;
  st.ret.v = LogicVec(exprs[expr].width);
  vpi->exprSite[expr] = site;
}

uint32_t Sim::vpiTaskSite(uint32_t scope, uint32_t node, uint32_t index, uint32_t args) {
  uint64_t key = (uint64_t(scope) << 32) | node;
  auto it = vpi->siteOf.find(key);
  if (it != vpi->siteOf.end()) {
    vpi->sites[it->second].args = args;
    return it->second;
  }
  uint32_t site = static_cast<uint32_t>(vpi->sites.size());
  VpiHost::Site st;
  st.scope = scope, st.node = node, st.systf = vpi->userSystf[index], st.args = args;
  vpi->sites.push_back(st);
  vpi->siteOf[key] = site;
  return site;
}

void Sim::vpiEndOfCompile() {
  Vpi& v = Vpi::get();
  v.attach(vpi);
  // From here on applications bind expressions while others are evaluated.
  exprs.keepOld(), extra.keepOld(), consts.keepOld(), realConsts.keepOld(), lvals.keepOld();
  if (v.restarting) {   // after vpiReset: the callbacks on objects again, on this run's design
    v.restarting = false;
    for (size_t i = 0; i < v.callbackCount(); ++i) {
      vpi::Callback* cb = v.callback(static_cast<uint32_t>(i));
      if (!cb || cb->removed) continue;
      int32_t r = cb->data.reason;
      if (r == cbValueChange || r == cbStmt || r == cbForce || r == cbRelease || r == cbAssign || r == cbDeassign || r == cbDisable) vpi->addCallback(*cb);
    }
    v.clearError();
    v.userdata.clear();   // 27.13, 27.31: gone after a reset
    for (VpiHost::Site& st : vpi->sites) st.compiled = true;
    v.fireReason(cbEndOfReset);
    return;
  }
  // compiletf: once per call of a system task or function in the elaborated design (27.34).
  for (uint32_t i = 0; i < vpi->sites.size(); ++i) {
    VpiHost::Site& st = vpi->sites[i];
    if (st.compiled) continue;
    st.compiled = true;
    const vpi::Systf& f = v.systfs()[st.systf];
    if (!f.d.compiletf) continue;
    vpi->callStack.push_back(i);
    vpi->inCompiletf = true;
    std::fflush(stdout);
    f.d.compiletf(f.d.user_data);
    std::fflush(stdout);
    vpi->inCompiletf = false;
    vpi->callStack.pop_back();
  }
  v.fireReason(cbEndOfCompile);
}

void Sim::vpiRunError(uint32_t node, const std::string& what) {
  std::string file;
  int32_t line = 0;
  if (node) vpi->where(ast.firstToken(NodeId(node)), file, line);
  if (Vpi::get().runError(vpiError, "RUN", what, file, line) > 0) errorTaken = true;   // the application took it
}

void Sim::vpiStartOfSimulation() {
  if (Vpi::get().resetRequested) {   // a run after vpiReset: the simulation started once
    Vpi::get().resetRequested = false;
    return;
  }
  Vpi::get().fireReason(cbStartOfSimulation);
  if (Vpi::get().endRequested) finished = true;
}

void Sim::vpiEndOfSimulation() {
  if (Vpi::get().resetRequested) return;   // vpiReset: the run goes on in a new one
  std::fflush(stdout);
  Vpi::get().fireReason(cbEndOfSimulation);
  std::fflush(stdout);
}

Value Sim::vpiCallFunction(uint32_t expr) {
  const Expr e = exprs[expr];
  uint32_t idx = e.a & ~kUserSys;
  uint32_t site = kNone32;
  if (auto it = vpi->exprSite.find(expr); it != vpi->exprSite.end()) site = it->second;
  if (site == kNone32)
    for (uint32_t i = 0; i < vpi->sites.size(); ++i)
      if (vpi->sites[i].node == e.node && vpi->sites[i].expr != kNone32) site = i;
  const vpi::Systf& f = Vpi::get().systfs()[vpi->userSystf[idx]];
  if (site == kNone32) return Value{LogicVec::filled(e.width, Bit::X), 0.0, f.funcType() == vpiRealFunc};
  auto zero = [&] {   // 27.32: the value of a call whose calltf puts none
    Value z;
    z.isReal = f.funcType() == vpiRealFunc;
    z.v = LogicVec(e.width);
    return z;
  };
  Value outer = vpi->sites[site].ret;   // of a call this one is inside of (a function that calls itself through the design)
  vpi->sites[site].ret = zero();
  if (f.d.calltf) {
    vpi->callStack.push_back(site);
    uint32_t savedScope = curScope;
    std::fflush(stdout);
    f.d.calltf(f.d.user_data);
    std::fflush(stdout);
    curScope = savedScope;
    vpi->callStack.pop_back();
  }
  Value result = vpi->sites[site].ret;
  if (std::ranges::contains(vpi->callStack, site)) vpi->sites[site].ret = outer;
  return result;
}

void Sim::vpiCallTask(const Instr& in) {
  uint32_t site = in.c;
  const vpi::Systf& f = Vpi::get().systfs()[vpi->sites[site].systf];
  if (!f.d.calltf) return;
  vpi->callStack.push_back(site);
  uint32_t savedScope = curScope;
  std::fflush(stdout);
  f.d.calltf(f.d.user_data);
  std::fflush(stdout);
  curScope = savedScope;
  vpi->callStack.pop_back();
}

void Sim::vpiChanged(uint32_t obj) {
  obj = rep(obj);
  if (!vpi->pendingEventStmts.empty() && objects[obj].kind == ObjKind::Event) {   // the event statement has run
    auto list = std::move(vpi->pendingEventStmts);
    vpi->pendingEventStmts.clear();
    for (auto [node, scope] : list)
      for (uint32_t id : std::vector<uint32_t>(vpi->eventStmtCbs[node])) {
        vpi::Callback* cb = Vpi::get().callback(id);
        if (!cb || cb->removed) continue;
        s_vpi_time t{};
        const bool timed = cb->hasTime && cb->time.type != vpiSuppressTime;
        t.type = timed ? cb->time.type : vpiSimTime;
        vpi->fillTime(t, now, scope);
        Vpi::get().fire(*cb, vpi->stmtHandle(node, scope), timed ? &t : nullptr, nullptr);
      }
  }
  auto it = vpi->watches.find(obj);
  if (it == vpi->watches.end() || it->second.empty()) return;
  Vpi& v = Vpi::get();
  // A copy: a callback may register or remove others.
  std::vector<uint32_t> ids;
  for (const VpiHost::Watch& w : it->second) ids.push_back(w.cb);
  bool isEvent = objects[obj].kind == ObjKind::Event;
  for (uint32_t id : ids) {
    auto& list = vpi->watches[obj];
    auto w = std::find_if(list.begin(), list.end(), [&](const VpiHost::Watch& x) { return x.cb == id; });
    if (w == list.end()) continue;
    vpi::Callback* cb = v.callback(id);
    if (!cb || cb->removed) continue;
    // What changed: the watched object, or the elements of a watched array.
    Obj* const on = w->obj;   // (`w` is gone after the first callback: it may register others)
    const bool elements = !w->elems.empty();
    std::vector<std::pair<Obj*, Value>> fired;
    bool sg = false;
    int32_t k = 0;
    if (!w->elems.empty()) {
      for (uint32_t e = 0; e < w->elems.size(); ++e) {
        Obj* el = v.make(vpi->elemType(obj), w->obj->a, 0, e + 1);
        Value cur;
        if (!vpi->read(el, cur, sg, k)) {
          v.clearError();
          continue;
        }
        Value& last = w->elems[e];
        if (!isEvent && cur.isReal == last.isReal && (cur.isReal ? cur.r == last.r : cur.v == last.v)) continue;
        last = cur;
        fired.emplace_back(el, cur);
      }
    } else {
      Value cur;
      if (!vpi->read(w->obj, cur, sg, k)) {
        v.clearError();
        continue;
      }
      const bool same = !isEvent && w->hasLast && cur.isReal == w->last.isReal && (cur.isReal ? cur.r == w->last.r : cur.v == w->last.v);
      if (std::vector<uint8_t> st; w->hasStrength) {
        st = vpi->strengthOfWatch(w->obj);
        if (same && st == w->strength) continue;
        w->strength = std::move(st);
      } else if (same) {
        continue;
      }
      w->last = cur;
      w->hasLast = true;
      // An expression over several objects is watched at each of them: all have seen this value.
      if (vpi->isExprHandle(w->obj) || !vpi->isObject(w->obj))
        for (auto& [other, l] : vpi->watches)
          for (VpiHost::Watch& x : l)
            if (x.cb == id) x.last = cur;
      fired.emplace_back(v.make(w->obj->type, w->obj->a, w->obj->b, w->obj->c), cur);
    }
    for (auto& [what, cur] : fired) {
      s_vpi_time t{};
      s_vpi_time* tp = nullptr;
      if (cb->hasTime && cb->time.type != vpiSuppressTime) {
        t.type = cb->time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
        vpi->fillTime(t, now, vpi->scopeOf(what));
        tp = &t;
      }
      s_vpi_value val{};
      s_vpi_value* vp = nullptr;
      if (cb->hasValue && cb->value.format != vpiSuppressVal && !isEvent) {
        val.format = cb->value.format;
        uint64_t key = objects[obj].kind == ObjKind::Net ? (uint64_t(obj) << 32) | (what->c ? what->c - 1 : 0) : UINT64_MAX;
        if (vpi->format(cur, sg, k, &val, true, key)) vp = &val;
        else v.clearError();
      }
      int32_t index = 0;
      if (elements && what->c) {
        std::string suf = vpi->elemSuffix(obj, static_cast<uint32_t>(what->c - 1));
        index = static_cast<int32_t>(std::strtol(suf.c_str() + suf.rfind('[') + 1, nullptr, 10));   // 27.33.1: of the rightmost range
      }
      // The callback reports the object it was registered on (27.33.1).
      Obj* reported = elements ? v.make(on->type, on->a, 0, 0) : what;
      v.fire(*cb, reported, tp, vp, index);
    }
  }
}

// After a procedural assign, force, deassign or release (27.33.1: cbAssign, cbForce, ...).
void Sim::vpiOverride(const Instr& in) {
  int32_t reason = in.op == SOp::Force ? cbForce : in.op == SOp::Release ? cbRelease : in.op == SOp::ProcAssign ? cbAssign : cbDeassign;
  Obj* stmt = vpi->stmtHandle(in.node, in.scope);
  vpi->overrideDone(reason, stmt, vpi->overrideTarget(stmt));
}

// A disable statement has disabled scope `in.a` (cbDisable).
void Sim::vpiDisabled(const Instr& in) { vpi->scopeDisabled(in.a, vpi->stmtHandle(in.node, in.scope)); }

// A timing check reported a violation (cbTchkViolation, 27.33.3).
void Sim::vpiTchkViolation(uint32_t id) { vpi->tchkViolated(id); }

void Sim::watchStatements() {
  hot.stepping = 1;
  if (!program || program == &stepped) return;
  stepped = *program;
  stepped.numCodes = 0;
  program = &stepped;
}

void Sim::vpiStatement(uint32_t code, uint32_t pc, uint32_t scope) {
  const std::vector<std::pair<uint32_t, uint32_t>>& st = codes[code].starts;
  auto it = std::lower_bound(st.begin(), st.end(), std::make_pair(pc, 0u));
  Vpi& v = Vpi::get();
  for (; it != st.end() && it->first == pc; ++it) {
    uint32_t node = it->second;
    std::vector<uint32_t> ids;
    if (auto f = vpi->stmtCbs.find(node); f != vpi->stmtCbs.end()) ids = f->second;
    if (auto f = vpi->moduleStmtCbs.find(vpi->moduleOf(scope)); f != vpi->moduleStmtCbs.end()) ids.insert(ids.end(), f->second.begin(), f->second.end());
    if (auto f = vpi->eventStmtCbs.find(node); f != vpi->eventStmtCbs.end()) vpi->pendingEventStmts.emplace_back(node, scope);
    if (ids.empty()) continue;
    Obj* stmt = vpi->stmtHandle(node, scope);
    for (uint32_t id : ids) {
      vpi::Callback* cb = v.callback(id);
      if (!cb || cb->removed) continue;
      s_vpi_time t{};
      s_vpi_time* tp = nullptr;
      if (!cb->hasTime || cb->time.type != vpiSuppressTime) {
        t.type = cb->hasTime && cb->time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
        vpi->fillTime(t, now, scope);
        tp = &t;
      }
      v.fire(*cb, stmt, tp, nullptr);
    }
  }
}

void Sim::vpiBeginSlot() {
  vpi->started = true;
  if (vpi::anySignal) Vpi::get().runSignals();
  // cbNextSimTime: the first slot after the time it was registered at (one registered
  // at the start of simulation waits for the queue after time 0's).
  if (!vpi->nextTime.empty()) {
    std::vector<uint32_t> ids;
    std::vector<std::pair<uint32_t, uint64_t>> keep;
    for (auto [id, at] : vpi->nextTime) {
      if (now > at) ids.push_back(id);
      else keep.emplace_back(id, at);
    }
    vpi->nextTime.swap(keep);
    for (uint32_t id : ids) {
      vpi::Callback* cb = Vpi::get().callback(id);
      if (!cb || cb->removed) continue;
      s_vpi_time t{};
      t.type = cb->hasTime && cb->time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
      vpi->fillTime(t, now, kNone32);
      Vpi::get().fire(*cb, nullptr, &t, nullptr);
      cb->removed = true;
    }
  }
  vpi->inAtStart = true;
  vpi->fireTimed(vpi->atStart, now, false);
  vpi->inAtStart = false;
}

bool Sim::vpiReadWrite() {
  auto it = vpi->readWrite.begin();
  if (it == vpi->readWrite.end() || it->first > now) return false;
  vpi->fireTimed(vpi->readWrite, now, false);
  return true;
}

// $stop (17.4.2) would hand control to the user: the application hears of it (27.33.3); then
// the batch run ends.
bool Sim::vpiResetting() {
  if (Vpi::get().composite()) return false;
  Vpi::get().fireReason(cbStartOfReset);
  Vpi::get().resetRequested = true;
  return true;
}

void Sim::vpiStopped() { Vpi::get().fireReason(cbEnterInteractive); }

bool Sim::vpiSynch(bool atEnd) {
  std::multimap<uint64_t, uint32_t>& m = atEnd ? vpi->atEnd : vpi->nbaSynch;
  if (m.empty() || m.begin()->first > now) return false;
  vpi->fireTimed(m, now, false);
  return true;
}

void Sim::vpiReadOnly() {
  vpi->inReadOnly = true;
  vpi->fireTimed(vpi->readOnly, now, false);
  vpi->inReadOnly = false;
}

void Sim::vpiExecute(const Event& ev) {
  if (ev.kind != Event::VpiPut) return;
  VpiHost::Put* due = vpi->livePut(ev.a, ev.b);
  if (!due) return;
  const VpiHost::Put p = *due;
  vpi->endPut(*due);
  if (p.event) return vpi->trigger(p.obj, p.elem);
  Value v;
  v.isReal = p.isReal;
  v.r = p.real;
  v.v = p.value;
  vpi->write(p.obj, p.elem, p.lo, p.width, p.isReal, v);
}

}  // namespace vams::dig
