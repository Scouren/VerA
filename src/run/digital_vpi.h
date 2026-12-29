// The digital simulator as a VPI host (IEEE 1364-2005 clauses 26 and 27; the part without a simulator: src/vpi/vpi.h).
//
// One object, Sim::VpiHost, answers for a design that is interpreted (`vamsc --run`), compiled
// (src/run/program_vpi.h) or the digital half of a mixed-signal one. Its functions are divided by subject:
//
//   digital_vpi.cpp              the host's life, system task and function calls, vpi_control, the hooks of Sim
//   digital_vpi_names.cpp        what a handle is: type, name, position; objects by name and index; activation frames
//   digital_vpi_relations.cpp    vpi_handle
//   digital_vpi_iterate.cpp      vpi_iterate
//   digital_vpi_connections.cpp  ports and their bits, drivers, loads
//   digital_vpi_index.cpp        what belongs to a scope, what is connected to a net
//   digital_vpi_statements.cpp   statements, event controls, event references, uses
//   digital_vpi_primitives.cpp   gates, switches, UDPs and their arrays
//   digital_vpi_specify.cpp      module paths, timing checks, inter-module paths
//   digital_vpi_delays.cpp       vpi_get_delays, vpi_put_delays
//   digital_vpi_attributes.cpp   attributes
//   digital_vpi_properties.cpp   vpi_get, vpi_get_str; digital_vpi_text.cpp: expressions as text
//   digital_vpi_values.cpp       vpi_get_value, vpi_put_value, vpi_get_time
//   digital_vpi_callbacks.cpp    vpi_register_cb and when callbacks run
//
// A handle is a vpi::Obj: a type and three numbers.
//   module, named begin/fork, task, function, generate scope   a = scope
//   module array                                               a = the scope of its first element
//   net, reg, integer, time, real, named event (and arrays)    a = declaration
//   ... an element of an array                                  a = declaration, c = element + 1
//   ... a bit (vpiNetBit, vpiRegBit)                            a = declaration, b = bit offset + 1, c = element + 1
//   parameter, specparam                                        a = parameter
//   port, port bit                                              a = module scope, b = port index, c = bit + 1
//   primitive (gate, UDP instance)                              a = Sim::gates index; vpiPrimTerm: b = terminal + 1
//   continuous assignment                                       a = Sim::assigns index
//   initial, always                                             a = design item
//   expression (constant, operation, part-select, call ...)     a = bound expression, b = its scope
//   system task or function call                                a = call site
//   scheduled event (vpi_put_value with a delay)                a = put
//   module path, timing check                                   a = Sim::paths / timingChecks index
//   statement, timing control, event expression                 a = syntax node, b = scope, c = which (kStmt ...)
#pragma once
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "digital_sim.h"
#include "../vpi/vpi.h"

namespace vams::dig {

using vpi::fail;
using vpi::failObj;
using vpi::Obj;
using vpi::Vpi;

inline Vpi& V() {
  return Vpi::get();
}

struct Sim::VpiHost final : vpi::Host {
  Sim& s;
  explicit VpiHost(Sim& sim) : s(sim) {}
  Obj* make(int32_t type, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) { return V().make(type, a, b, c); }

  // c of a handle that is no declared object and no port: what its a and b are.
  enum Kind : uint64_t {
    kExpr = 1,          // an expression: a = bound expression, b = its scope
    kBuiltinCall = 2,   // a call of a built-in system function: as kExpr
    kArrayPorts = 3,    // vpiOperation: the connections of a module array: a = its first element
    kTargetConcat = 4,  // vpiOperation: a concatenation that is assigned: a = Sim::lvals index
    // a = syntax node, b = scope (isSyntax):
    kStmt = 5,          // a statement
    kAlwaysCtl = 6,     // the event control of an `always`: a = the AlwaysBlock
    kAssignTiming = 8,  // the delay, event or repeat control inside an assignment
    kEdge = 9,          // `posedge e`: a = its EventExpr
    kEventOr = 10,      // `e1 or e2`: a = the EventControl
    // vpiOperation, a list:
    kDelays = 11,       // the delays of a primitive, assignment or net: a = its index, b = which (delaysOf)
    kPrimPorts = 12,    // the connections of an array of primitives: a = syntax node, b = scope
    kPathDelays = 13,   // the delays of a module path: a = syntax node, b = scope
    kCheckLimits = 14,  // the limits of a timing check: a = Sim::timingChecks index
    kUdp = 30,          // of a UDP definition
    kModIo = 31,        // of a task or function
    kEvSel =
        uint64_t(1)
        << 40,  // `-> arr[i]` (vpiNamedEvent): a = the reference's node, b = scope; its element is found when it is put
  };

  // ---- System task and function calls (digital_vpi.cpp) -------------------------------------------------------------
  struct Site {
    uint32_t scope = 0, node = 0, systf = 0;
    uint32_t expr = kNone32;  // a function call: its bound expression
    uint32_t args = 0;        // extra -> [n, argument exprs...]
    Value ret;
    bool compiled = false;
  };
  std::vector<Site> sites;
  std::unordered_map<uint64_t, uint32_t> siteOf;    // (scope, node) -> site
  std::unordered_map<uint32_t, uint32_t> exprSite;  // bound expression -> site
  std::vector<uint32_t> callStack;
  bool inCompiletf = false;  // the call on top of callStack is in its compiletf, not active
  // The application's tasks and functions the design calls, numbered as elaboration meets them: the bound tables
  // hold these numbers, so a compiled program's do not hang on the order in which an application registers.
  std::deque<Sim::UserSys> userInfo;
  std::vector<uint32_t> userSystf;   // ... their indices in Vpi::systfs
  std::set<std::string> unresolved;  // names cbUnresolvedSystf was called for

  // ---- What a handle is: type, name, position (digital_vpi_names.cpp) -----------------------------------------------
  int32_t objType(uint32_t id) const;
  int32_t elemType(uint32_t id) const;
  bool isStringObject(Obj* o) const {
    return (o->type == vpiStringVar || (o->type == vpiVarSelect && !isExprHandle(o))) &&
           s.objects[o->a].kind == ObjKind::Var && s.objects[o->a].var == VarType::String;
  }
  std::string textOf(const Obj* o);
  Obj* objHandle(uint32_t id) { return make(objType(id), id); }
  Obj* elemHandle(uint32_t id, uint32_t elem) { return make(elemType(id), id, 0, elem + 1); }
  int32_t scopeType(uint32_t sc) const;
  Obj* scopeHandle(uint32_t sc) { return make(scopeType(sc), sc); }
  bool isObjType(int32_t t) const {
    return t == vpiNet || t == vpiReg || t == vpiIntegerVar || t == vpiTimeVar || t == vpiRealVar ||
           t == vpiStringVar || t == vpiNamedEvent || t == vpiNetArray || t == vpiRegArray || t == vpiNamedEventArray ||
           t == vpiVarSelect || t == vpiMemoryWord || t == vpiNetBit || t == vpiRegBit;
  }
  bool isScopeType(int32_t t) const {
    return t == vpiModule || t == vpiNamedBegin || t == vpiNamedFork || t == vpiTask || t == vpiFunction ||
           t == vpiGenScope;
  }
  // A declared object, an element or a bit of one (a = declaration), not an expression of such a type.
  bool isObject(const Obj* o) const { return isObjType(o->type) && !isExprHandle(o) && !isEvSel(o); }
  bool isWholeObj(const Obj* o) const { return isObject(o) && o->c == 0 && o->b == 0; }
  bool isArray(const Obj* o) const { return isWholeObj(o) && !s.objects[o->a].dims.empty(); }
  std::string objName(uint32_t id) const { return std::string(s.symText(s.objects[id].name)); }
  std::string scopeName(uint32_t sc) const { return std::string(s.symText(s.scopes[sc].name)); }
  std::string scopeFull(uint32_t sc) const { return s.scopes[sc].path; }
  std::string elemSuffix(uint32_t id, uint32_t elem) const;
  bool elemOf(uint32_t id, std::span<const int64_t> index, uint32_t& elem) const;
  std::string paramFull(uint32_t p) const {
    return scopeFull(s.params[p].scope) + "." + std::string(s.symText(s.params[p].name));
  }
  void where(uint32_t tok, std::string& file, int32_t& line) const;
  uint8_t protection(Obj* o) override;
  uint32_t tokenOf(Obj* o) const;
  Obj* member(uint32_t sc, const std::string& name);
  Obj* byPath(const std::string& path);
  // Frames (26.6.20): an activation of an automatic task or function. a = its number
  // here. An automatic variable reached through a frame (Obj::frame) is the frame's own.
  std::vector<std::shared_ptr<dig::Frame>> frames_;
  Obj* frameHandle(const std::shared_ptr<dig::Frame>& frame);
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
  std::shared_ptr<dig::Frame> activeFrame() const;
  bool inScope(uint32_t sc, uint32_t outer) const;
  bool frameValid(const Obj* o);
  uint32_t frameScope(const Obj* o) const { return s.routines[frames_[o->a]->routine].scope; }
  Obj* ofFrame(Obj* frame, Obj* o);
  // While it lives the kernel reads and writes automatic variables in the frame of `o`.
  std::vector<std::shared_ptr<dig::Frame>>* outside_ = nullptr;  // the thread's own frames meanwhile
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
  bool frameFreed(const Obj* o);
  void release(Obj* o) override {
    frames_[o->a] = std::make_shared<dig::Frame>(*frames_[o->a]);
  }  // no activation's any more
  Obj* frameRelation(int32_t type, Obj* o);
  Obj* handleByName(const std::string& name, Obj* scope) override;
  uint32_t moduleOf(uint32_t sc) const { return s.scopes[sc].module == kNone32 ? sc : s.scopes[sc].module; }
  // The IO declarations of a task or function (26.6.3): vpiIODecl a = its scope, b = the port.
  const auto* routineOf(uint32_t sc) const {
    return s.scopes[sc].routine == kNone32 ? nullptr : &s.routines[s.scopes[sc].routine];
  }
  std::vector<uint32_t> arrayElements(uint32_t first) const;
  // Loop generate blocks (26.6.44): a member is a generate block with a genvar; its array
  // is every sibling of the same name, the handle (vpiGenScopeArray, first member).
  bool genMember(uint32_t sc) const {
    return s.scopes[sc].kind == ScopeKind::GenBlock && s.scopes[sc].genvarName.valid();
  }
  std::string genBase(uint32_t sc) const;
  std::vector<uint32_t> genElements(uint32_t member) const;
  Obj* handleByIndex(Obj* o, int32_t index) override;
  Obj* handleByMultiIndex(Obj* o, int32_t n, const int32_t* index) override;

  // ---- vpi_handle (digital_vpi_relations.cpp) -----------------------------------------------------------------------
  Obj* exprHandle(uint32_t e, uint32_t scope);
  bool isExprHandle(const Obj* o) const;
  // An expression of the syntax tree, bound once per (scope, node): one handle each.
  std::unordered_map<uint64_t, uint32_t> boundExpr;
  Obj* nodeExpr(uint32_t scope, uint32_t node);
  Obj* handle(int32_t type, Obj* ref) override;
  Obj* exprRelation(int32_t type, Obj* ref);
  Obj* otherRelation(int32_t type, Obj* ref);
  Obj* scopeRelation(int32_t type, Obj* ref);
  Obj* objectRelation(int32_t type, Obj* ref);
  Obj* timingRelation(int32_t type, Obj* ref);
  Obj* relationFromNull(int32_t type);
  Obj* constHandle(const LogicVec& v, bool isSigned);
  Obj* lvalHandle(uint32_t l, uint32_t scope);

  // ---- Statements (digital_vpi_statements.cpp) ----------------------------------------------------------------------
  // Statements (26.6.27-26.6.38), on the syntax tree: a = node, b = scope, c = kStmt
  // c tags a handle's kind, except on nets and variables, where c is an element + 1.
  // A handle of a syntax node: a statement, a timing control (6, 7, 8) or an event expression (9, 10).
  // (c of a port's bit is the bit.)
  bool isSyntax(const Obj* o) const {
    return o->c >= kStmt && o->c <= kEventOr && !isObjType(o->type) && o->type != vpiPortBit;
  }
  bool isStmt(const Obj* o) const { return isSyntax(o) && o->c <= kAlwaysCtl; }
  uint32_t blockScope(uint32_t node, uint32_t inScope);
  Obj* stmtHandle(uint32_t node, uint32_t scope);
  std::vector<uint32_t> blockStmts(uint32_t node) const;
  static bool isStmtKind(NodeKind k);
  void usesOf(uint32_t id, std::vector<Obj*>& out);
  Obj* eventCondition(uint32_t ctl, uint32_t scope);
  Obj* eventExpr(uint32_t ev, uint32_t scope);
  Obj* nameFrom(uint32_t scope, const std::string& name);
  Obj* stmtRelation(int32_t type, Obj* ref);
  bool stmtIterate(int32_t type, Obj* ref, std::vector<Obj*>& out);
  // Event references of event statements (26.6.11, 26.6.27): `-> name`, `-> arr[k]` with
  // constant indices (the element itself), `-> arr[expr]` (an event select: vpiNamedEvent
  // a = the reference's node, b = scope, c = kEvSel; its element is found when it is put)
  bool isEvSel(const Obj* o) const { return o->type == vpiNamedEvent && o->c == kEvSel; }
  uint32_t eventBase(uint32_t node, std::vector<uint32_t>& idx) const;
  Obj* eventRef(uint32_t scope, uint32_t node);
  uint32_t evSelArray(Obj* o);
  bool evSelHandle(int32_t type, Obj* o, Obj*& out);
  bool evSelGet(int32_t prop, Obj* o, int32_t& out);
  bool evSelElement(Obj* o, Obj*& elem);
  void callsIn(int32_t type, uint32_t sc, std::vector<Obj*>& out);
  void collectSysTasks(uint32_t n, uint32_t self, std::vector<uint32_t>& out) const;

  // ---- Module paths, timing checks, inter-module paths (digital_vpi_specify.cpp) ------------------------------------
  // Module paths and timing checks (26.6.15, 27.8, 27.29)
  //   vpiModPath  a = the first PathRt of its declaration (one per output of a full path)
  //   vpiPathTerm a = that path, b = the terminal's position, c = 1 input, 2 output, 3 data
  //   vpiTchkTerm a = the timing check, b = 1 reference, 2 data
  struct PathShape {
    bool full = false;
    std::vector<uint32_t> ins, outs;
    uint32_t data = 0;
    int32_t edge = vpiNoEdge, polarity = vpiUnknown, dataPolarity = vpiUnknown;
  };
  PathShape pathShape(uint32_t node) const;
  bool firstOfPath(uint32_t p) const;
  std::vector<uint32_t> pathGroup(uint32_t p) const;
  // A timing check's arguments: the reference and data events, the limits, the notifier.
  struct TchkShape {
    uint32_t ref = 0, data = 0, notifier = 0;
    int limits = 1;
  };
  TchkShape tchkShape(const TimingCheckRt& t) const;
  std::vector<uint32_t> tchkLimits(const TimingCheckRt& t) const;
  std::pair<uint32_t, int32_t> tchkSignal(uint32_t n) const;
  uint64_t limitOf(const TimingCheckRt& t, int i) const;
  // Inter-module paths (26.6.16, Verilog-AMS 12.22): an output port and an input port of
  // two instances that one net joins. They hold the delays an application puts (no
  // simulation effect: SDF INTERCONNECT is where they would apply).
  struct InterMod {
    uint32_t outScope = 0, outPort = 0, inScope = 0, inPort = 0;
    uint64_t delay[3] = {};
  };
  std::vector<InterMod> interMods;
  Obj* handleMulti(int32_t type, Obj* a, Obj* b) override;
  Obj* delayExpr(uint32_t scope, uint32_t node);
  bool specifyHandle(int32_t type, Obj* ref, Obj*& out);
  bool specifyIterate(int32_t type, Obj* ref, std::vector<Obj*>& out);
  bool specifyGet(int32_t prop, Obj* o, int32_t& out);
  bool specifyDelays(Obj* o, p_vpi_delay d, bool put);
  void pathDelays(Obj* o, p_vpi_delay d, bool put);
  void interModuleDelays(Obj* o, p_vpi_delay d, bool put);
  void portDelays(Obj* o, p_vpi_delay d, bool put);
  void checkLimits(Obj* o, p_vpi_delay d, bool put);
  void specifyTerms(int32_t type, uint32_t id, std::vector<Obj*>& out);
  int32_t tchkType(const TimingCheckRt& t) const;

  // ---- Delays (digital_vpi_delays.cpp) ------------------------------------------------------------------------------
  uint64_t putTicks(const s_vpi_delay* d, size_t i, uint32_t scope, uint64_t old) const;
  // As written in `min:typ:max`, or as an application put them; where the delay in use is neither
  // (SDF, a specparam that changed), it is all three.
  struct Mtm {
    uint64_t min = 0, typ = 0, max = 0;
    static Mtm all(uint64_t t) { return {t, t, t}; }
    static Mtm of(const Mtm& known, uint64_t inUse) { return known.typ == inUse ? known : all(inUse); }
  };
  std::map<std::tuple<int32_t, uint64_t, int>, Mtm> putMtm_;  // object type and id, which delay -> what was put
  uint64_t constTicks(uint32_t scope, uint32_t node, uint64_t otherwise);
  Mtm written(uint32_t scope, uint32_t node, uint64_t inUse);
  Mtm mtmOf(const Obj* o, int i, Mtm source);
  Mtm delayAt(const Obj* o, const uint32_t* d, uint8_t n, uint32_t scope, int i);
  void notePut(const Obj* o, int i, const s_vpi_delay* d, uint32_t scope, uint64_t inUse, uint64_t old);
  uint64_t ticksOf(const s_vpi_time& t, uint32_t scope) const;
  std::tuple<const uint32_t*, uint8_t, uint32_t> delaysOf(uint32_t kind, uint32_t i) const;
  Obj* delayHandle(uint32_t kind, uint32_t i);
  uint64_t ticksOf(const s_vpi_time* t, uint32_t scope);
  void getDelays(Obj* o, p_vpi_delay d) override;
  void setDelay(p_vpi_delay d, int i, uint64_t ticks, uint32_t scope) { setDelay(d, i, Mtm::all(ticks), scope); }
  void setDelay(p_vpi_delay d, int i, const Mtm& m, uint32_t scope);
  void putDelays(Obj* o, p_vpi_delay d) override;

  // ---- Attributes (digital_vpi_attributes.cpp) ----------------------------------------------------------------------
  // Attributes (IEEE 1364-2005 3.8, 26.6.42): vpiAttribute a = its AttrSpec node,
  // b = (scope its value is read in) << 1 | (on a module definition), c = the owner's handle
  std::unordered_map<uint32_t, std::vector<uint32_t>> attrsOwn, attrsShared;
  bool attrsBuilt = false;
  void buildAttrs();
  const std::vector<uint32_t>* attrsAt(uint32_t node);
  // Where an object's attributes are written: (node, scope of their values, on a definition).
  struct AttrSite {
    uint32_t node, scope;
    bool definition;
  };
  std::vector<AttrSite> attrSites(Obj* o);
  bool attrIterate(Obj* owner, std::vector<Obj*>& out);
  bool attrValue(Obj* o, Value& v, bool& isSigned, bool& isString);

  // ---- Primitives and UDP definitions (digital_vpi_primitives.cpp) --------------------------------------------------
  // UDP definitions (26.6.14): vpiUdpDefn a = udp; vpiTableEntry a = udp, b = row;
  // vpiIODecl a = udp, b = port, c = kUdp; vpiInitial a = udp, c = kUdp
  bool isUdpObj(Obj* o) const;
  bool udpHandle(int32_t type, Obj* ref, Obj*& out);
  bool udpIterate(int32_t type, Obj* ref, std::vector<Obj*>& out);
  static size_t udpSymbols(const std::string& row);
  bool udpGet(int32_t prop, Obj* o, int32_t& out);
  bool udpStr(int32_t prop, Obj* o, std::string& out);
  bool udpValue(Obj* o, p_vpi_value out);
  // Primitive instances: s.gates (b = 0), and the bidirectional switches s.switches (vpiSwitch,
  // b = 1; the terminals of one: c = 1). Both hold one entry for each instance of an array,
  // in the order of its range: they share the InstanceBody node.
  bool isPrim(const Obj* o) const { return o->type == vpiGate || o->type == vpiSwitch || o->type == vpiUdp; }
  bool isPass(const Obj* o) const {
    return ((o->type == vpiSwitch || o->type == vpiSwitchArray) && o->b == 1) || (o->type == vpiPrimTerm && o->c == 1);
  }
  uint32_t primNode(const Obj* o) const { return isPass(o) ? s.switches[o->a].node : s.gates[o->a].node; }
  uint32_t primScope(const Obj* o) const { return isPass(o) ? s.switches[o->a].scope : s.gates[o->a].scope; }
  uint32_t primRange(uint32_t body) const;
  bool primDim(const Obj* o, Dim& d);
  std::vector<uint32_t> primSiblings(const Obj* o) const;
  bool primIndex(const Obj* o, int64_t& index);
  static bool isPrimArray(int32_t t) { return t == vpiGateArray || t == vpiSwitchArray || t == vpiUdpArray; }
  Obj* passHandle(uint32_t i) { return make(vpiSwitch, i, 1); }
  Obj* memberOf(Obj* array, uint32_t i) {
    return array->b ? passHandle(i) : primHandle(i);
  }  // an array's handle: a = its first instance, b as there
  Obj* arrayOfPrim(Obj* prim);
  Obj* firstPrim(Obj* array) { return memberOf(array, static_cast<uint32_t>(array->a)); }
  int32_t passType(const Obj* o) const;
  uint32_t passTerms(const Obj* o) const { return s.switches[o->a].ctl == kNone32 ? 2 : 3; }
  std::vector<uint32_t> termNodes(uint32_t body) const;
  Obj* termHandle(const Terminal& t);
  std::string primName(Obj* o);
  bool passHandleOf(int32_t type, Obj* ref, Obj*& out);
  bool passIterate(int32_t type, Obj* ref, std::vector<Obj*>& out);
  bool passGet(int32_t prop, Obj* o, int32_t& out);
  Obj* primHandle(uint32_t g);
  static int32_t primType(const Gate& g);

  // ---- Ports, drivers and loads (digital_vpi_connections.cpp) -------------------------------------------------------
  // Bits of ports, drivers and loads (26.6.5 to 26.6.8, 26.6.22 to 26.6.24)
  struct Part {  // bits [lo, lo + width) of a declaration (element `elem` of an array)
    uint32_t obj = 0, elem = 0;
    int64_t lo = 0;
    uint32_t width = 0;
  };
  bool exprParts(uint32_t e, std::vector<Part>& out, bool holes = false);
  // What drivers, loads and ports are looked for: a net or variable, one element or bit of it (-1: any), and
  // whether only by its own name (else by that of every net that is one with it, 12.3.10).
  struct Wanted {
    uint32_t obj = 0;
    int64_t elem = -1, bit = -1;
    bool local = false;
  };
  bool touches(const Part& p, const Wanted& w) const;
  bool reads(uint32_t e, const Wanted& w);
  void lvalParts(uint32_t l, std::vector<Part>& out);
  bool drives(uint32_t l, const Wanted& w);
  uint32_t highExpr(uint32_t sc, uint32_t port);
  uint32_t lowExpr(uint32_t sc, uint32_t port);
  uint32_t portWidth(uint32_t sc, uint32_t port);
  int32_t portDirection(uint32_t sc, uint32_t port);
  Obj* bitHandle(const Part& p, int64_t bit);
  Obj* exprBit(uint32_t e, uint32_t bit);
  void portInstances(Wanted w, std::vector<Obj*>& out);
  void driversLoads(const Wanted& w, bool driver, std::vector<Obj*>& out);

  // ---- Tables over the design (digital_vpi_index.cpp) ---------------------------------------------------------------
  struct Lists {  // numbers by a key
    std::vector<uint32_t> first, numbers;
    void build(const std::vector<std::pair<uint32_t, uint32_t>>& keyed, size_t keys);
    std::span<const uint32_t> of(uint32_t key) const {
      if (key + size_t(1) >= first.size()) return {};
      return std::span(numbers).subspan(first[key], first[key + 1] - first[key]);
    }
  };
  // The numbers of those of `all` that are in scope `sc`, in order.
  template <class C>
  std::span<const uint32_t> inScope(Lists& lists, const C& all, uint32_t sc) {
    if (lists.numbers.size() != all.size()) {
      std::vector<std::pair<uint32_t, uint32_t>> keyed;
      keyed.reserve(all.size());
      for (uint32_t i = 0; i < all.size(); ++i) keyed.emplace_back(all[i].scope, i);
      lists.build(keyed, s.scopes.size());
    }
    return lists.of(sc);
  }
  Lists objectsIn_, paramsIn_, gatesIn_, switchesIn_, assignsIn_, pathsIn_, checksIn_;
  struct Users {  // by Sim::rep of a net or variable
    Lists assigns, gates, switches, ports;
    std::vector<std::pair<uint32_t, uint32_t>> portOf;  // `ports` are numbers of these: (module scope, port)
    size_t assignCount = SIZE_MAX, gateCount = SIZE_MAX;
  };
  const Users& users();
  Users users_;
  std::unordered_map<uint64_t, uint32_t> blocks_;  // (syntax node, module scope) -> the scope of a named block
  uint32_t blocksSeen_ = 0;

  // ---- vpi_iterate (digital_vpi_iterate.cpp) ------------------------------------------------------------------------
  bool iterate(int32_t type, Obj* ref, std::vector<Obj*>& out) override;
  bool iterateOther(int32_t type, Obj* ref, std::vector<Obj*>& out);
  bool iterateObject(int32_t type, Obj* ref, std::vector<Obj*>& out);
  bool callbacksOf(Obj* ref, std::vector<Obj*>& out);
  bool iterateDesign(int32_t type, std::vector<Obj*>& out);
  bool operands(Obj* ref, std::vector<Obj*>& out);
  bool iterateScope(int32_t type, uint32_t sc, std::vector<Obj*>& out);

  // ---- vpi_get, vpi_get_str (digital_vpi_properties.cpp) ------------------------------------------------------------
  int32_t undefinedProp(int32_t prop, Obj* o);  // reports it
  static int32_t netTypeOf(NetType t);
  // The directives in force where the module of a scope is defined (19.1, 19.2).
  struct Defaults {
    int32_t netType = vpiWire;
    bool cell = false;
  };
  Defaults defaultsAt(const Scope& scope) const;
  static int32_t dirOf(PortDir d);
  bool declWord(const Object& ob, TK word) const;
  int32_t get(int32_t prop, Obj* o) override;
  int32_t exprProperty(int32_t prop, Obj* o);
  int32_t scopeProperty(int32_t prop, Obj* o);
  int32_t objectProperty(int32_t prop, Obj* o);
  static int32_t strengthOf(uint8_t st);
  int32_t constType(uint64_t e) const;
  static int32_t opType(EOp op);
  bool getStr(int32_t prop, Obj* o, std::string& out) override;
  double getReal(int32_t prop, Obj* o) override;

  // ---- Expressions as text (digital_vpi_text.cpp) -------------------------------------------------------------------
  static int precedence(TK op);
  std::string decompile(uint32_t node, int least = 0) const;
  bool exprStr(int32_t prop, Obj* o, std::string& out);
  std::string sourceText(uint32_t node) const;

  // ---- Values and time (digital_vpi_values.cpp) ---------------------------------------------------------------------
  struct Put {
    uint32_t obj = 0, elem = 0;
    int64_t lo = 0;
    uint32_t width = 0;
    bool isReal = false, live = true, event = false;
    LogicVec value;
    double real = 0.0;
    uint64_t at = 0;
    // which put this is: a slot is used again (its event keeps it, and its handle: b = object << 32 | serial)
    uint32_t serial = 0;
  };
  std::vector<Put> puts;
  std::vector<uint32_t> freePuts;
  uint32_t putSerial = 0;
  std::unordered_map<uint64_t, std::vector<uint32_t>> livePuts;  // (object, element) -> the puts on it still to come
  static uint64_t putKey(const Put& p) { return (uint64_t(p.obj) << 32) | p.elem; }
  Put* livePut(uint64_t id, uint32_t serial) {
    return id < puts.size() && puts[id].live && puts[id].serial == serial ? &puts[id] : nullptr;
  }
  void endPut(Put& p);
  bool read(Obj* o, Value& v, bool& isSigned, int32_t& kind);
  static int32_t scalarOf(Bit b) { return b == Bit::Zero ? vpi0 : b == Bit::One ? vpi1 : b == Bit::Z ? vpiZ : vpiX; }
  // Where the strengths of a handle's value are (Sim::netStrength): a net, or a port that is one; false: it is none.
  struct NetBits {
    uint32_t net = 0, elem = 0, first = 0;
    bool whole = true;  // all its bits, or the one at `first`
  };
  bool netBits(const Obj* o, NetBits& n) const;
  bool format(const Value& v, bool isSigned, int32_t kind, p_vpi_value out, bool cbMemory, const Obj* of);
  void getValue(Obj* o, p_vpi_value out) override;
  bool convert(p_vpi_value in, uint32_t width, bool toReal, bool isSigned, Value& v, bool vectorTarget);
  uint64_t after(uint64_t ticks) const {
    return ticks > UINT64_MAX - s.now ? UINT64_MAX : s.now + ticks;
  }  // time does not wrap
  uint32_t scopeOf(Obj* o) const;
  Obj* putValue(Obj* o, p_vpi_value in, p_vpi_time t, int32_t flags) override;
  Obj* putResult(Obj* o, p_vpi_value in, int32_t mode);
  Obj* putState(Obj* o, p_vpi_value in, int32_t mode);
  uint32_t schedulePut(Put&& p, int32_t mode);
  void trigger(uint32_t id, uint32_t elem);
  static uint32_t levelOf(int32_t st);
  void write(uint32_t id, uint32_t elem, int64_t lo, uint32_t width, bool real, const Value& v);
  void fillTime(s_vpi_time& t, uint64_t ticks, uint32_t scope);
  void getTime(Obj* o, p_vpi_time t) override;
  int32_t timePrecision() override { return s.precision; }

  // ---- Callbacks (digital_vpi_callbacks.cpp) ------------------------------------------------------------------------
  // A value-change callback: what it is on, and the value it has seen.
  struct Watch {
    uint32_t cb = kNone32;  // kNone32: removed
    Obj* obj = nullptr;
    std::vector<uint32_t> on;  // the declarations looked at: the object's, or those an expression is made of
    Value last;
    bool hasLast = false, hasStrength = false;
    bool reading = false;           // the value is being evaluated
    std::vector<uint8_t> strength;  // format vpiStrengthVal: a change of strength alone counts, too (27.33.1)
    std::vector<Value> elems;       // an array: every element as last seen
  };
  std::vector<Watch> watches;
  std::vector<uint32_t> freeWatches;
  std::vector<std::vector<std::pair<uint32_t, uint32_t>>> watching;  // declaration -> (watch, its callback)
  bool madeOf(Obj* obj, std::vector<uint32_t>& on);
  bool evaluatesFreely(uint32_t e) const;
  void watch(vpi::Callback& cb, Obj* obj, std::vector<uint32_t> on);
  void valueChanged(uint32_t number, uint32_t decl, uint32_t elem);
  void fireChange(vpi::Callback& cb, Obj* what, Obj* reported, int32_t index, const Value& now, bool isSigned,
                  int32_t kind);
  void eventStatementsDone();
  // `->` statement node -> its cbValueChange callbacks
  std::unordered_map<uint32_t, std::vector<uint32_t>> eventStmtCbs;
  std::multimap<uint64_t, uint32_t> atStart, readWrite, nbaSynch, atEnd, readOnly;  // due time -> callback
  std::vector<std::pair<uint32_t, uint64_t>> nextTime;          // cbNextSimTime: (callback, time it was registered at)
  bool started = false;                                         // time 0 has begun
  std::unordered_map<uint32_t, std::vector<uint32_t>> stmtCbs;  // statement node -> cbStmt callbacks
  // module scope -> cbStmt callbacks of every statement in it
  std::unordered_map<uint32_t, std::vector<uint32_t>> moduleStmtCbs;
  // about to run: their callbacks come after the event (vpiChanged)
  std::vector<std::pair<uint32_t, uint32_t>> pendingEventStmts;
  bool inReadOnly = false, inAtStart = false;
  struct Moment {
    s_vpi_time time{};
    bool given = false;
    const s_vpi_time* get() const { return given ? &time : nullptr; }
  };
  Moment momentOf(const vpi::Callback& cb, uint32_t scope, bool always);
  // A force, release, assign or deassign of object `target` (a statement's, or `stmt`
  // NULL: vpi_put_value's) has happened: the callbacks of `reason` on it or on NULL.
  // The force and procedural assign statements in effect, by target (26.6.6 i-j, 26.6.23):
  // drivers of their target, loads of what their right-hand side reads.
  std::unordered_map<uint32_t, Obj*> activeForce, activeAssign;
  bool stmtReads(Obj* stmt, uint32_t id);
  void overrideDone(int32_t reason, Obj* stmt, Obj* what);
  void scopeDisabled(uint32_t scope, Obj* stmt);
  void tchkViolated(uint32_t id);
  Obj* overrideTarget(Obj* stmt);
  std::vector<uint8_t> strengthOfWatch(Obj* o) const;
  bool addCallback(vpi::Callback& cb) override;
  bool removeCallback(vpi::Callback& cb) override;
  bool fireTimed(std::multimap<uint64_t, uint32_t>& due);

  // ---- vpi_control, files (digital_vpi.cpp) -------------------------------------------------------------------------
  int32_t control(int32_t op, va_list ap) override;
  sim::FileTable* files() override { return &s.fio; }
};

}  // namespace vams::dig
