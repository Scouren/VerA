// The analog runner as a VPI host, its class (analog_host.h is what others use). One file a subject:
//
//   analog_host.cpp        the runner's points, callbacks, building the instances, nets and branches
//   analog_relations.cpp   vpi_handle, vpi_iterate, names and scopes
//   analog_properties.cpp  vpi_get, vpi_get_str, vpi_get_value
//   analog_nets.cpp        nets, ports, branches
//   analog_syntax.cpp      statements and expressions as written, natures, disciplines
//   analog_variables.cpp   variables and parameters
//   analog_attributes.cpp  attributes, connections, constant expressions
//   analog_banner.cpp      the testbench in the banner of an application
//
// Handles: a module (vpiModule, a = instance), a net or node (vpiNet, vpiNode, a = flat net + 1; one that shares its
// flat net with a net above it, a vector or a bit of one: NetRef), a branch (vpiBranch, a = branch + 1; a vector of
// them: c = kLocal), a quantity of a branch (vpiQuantity, b = 1 potential, 2 flow), and those the parts below name.
#pragma once
#include <map>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "analog_host.h"
#include "analog_systf.h"
#include "vams/driver/compilation.h"
#include "vams/ir/amir.h"
#include "vams/run/amir_device.h"
#include "vams/sim/testbench.h"

namespace vams::vpi {

std::string number(const char* fmt, double v);  // with printf's format

class AnalogHost final : public Host, public RunObserver {
 public:
  // The contributions of a module instance (11.6.20), scope by scope in source order, those of its generate
  // blocks included, each with the innermost scope it is in.
  struct Site {
    uint32_t node, scope;
  };
  // The overrides in the instance's `#( ... )` (11.6.12 param assign).
  struct Override {
    uint32_t node, position;
  };
  struct AttrSite {
    uint32_t node, inst;
    bool definition;
  };
  struct Inst {
    std::string path, module, prefix, file;  // prefix: what the flat names of its own nets start with ("" for the top)
    uint32_t parent = UINT32_MAX, line = 0;
    int32_t type =
        vpiModule;       // or vpiGenScope, vpiNamedBegin; of a block, `module` is empty and `parent` the scope it is in
    uint32_t node = 0;   // its declaration (moduleNode)
    std::string genvar;  // a block of a generate loop: ... and its value
    int64_t genvarValue = 0;
    bool unnamed = false;
  };
  // A net of an instance (11.6.5, 11.6.8) as its module declares it: `bits` are its flat nets.
  struct Local {
    uint32_t inst = 0;
    std::string name;
    std::vector<uint32_t> bits;
    int64_t left = 0, right = 0;
    bool vector = false, implicit = false;
    uint32_t file = 0, line = 0;
  };
  struct NetRef {
    uint32_t flat = kNone32, local = kNone32, inst = 0;
    int32_t bit = -1;
  };
  // ---- branches (11.6.6) ----
  struct BranchGroup {  // `branch (bus1, bus2) b;`: a branch per bit
    uint32_t inst = 0;
    std::string name;
    std::vector<uint32_t> members;  // indices into branches_
    std::vector<int64_t> index;
  };
  struct Branch {
    std::string name;
    uint32_t pos = kNone32, neg = kNone32;        // flat nets; kNone32 = ground
    uint32_t ownPos = kNone32, ownNeg = kNone32;  // as declared: a `ground` net too
    uint32_t group = kNone32;                     // the vector it is an element of
    bool probe = false;                           // unnamed, and only probed
    uint32_t inst = 0;
    uint32_t rawPos = kNone32, rawNeg = kNone32;  // as the flat module has them (an isolated branch: its own net)
    uint32_t flowUnknown = kNone32;               // the unknown that is its flow, if any
  };
  struct ContribAt {              // where a contribution instruction comes from
    uint32_t inst = 0, loc = 0;   // the instance; the source position of the statement
    std::vector<uint32_t> named;  // the declared branch (more than one: of a generate loop's copies)
  };
  struct ContribValue {
    bool flow;
    uint32_t pos, neg;
    double value, re, im;  // re, im: of a small-signal solution
    uint32_t inst, loc;
    std::vector<uint32_t> named;
  };

  // ---- the runner: points, callbacks, building the model (analog_host.cpp) ---------------------------------
  AnalogHost(const Compilation& c, size_t top, AmirDevice* device, int analyses)
      : c_(c), top_(top), device_(device), analyses_(analyses) {
    build();
  }
  ~AnalogHost() override { Vpi::get().detachHost(this); }
  void begin(const std::string& module, std::span<const DeviceUnknown> unknowns, AnalysisKind analysis,
             std::vector<double>& times) override;
  void accepted(double time, double dt, AnalysisKind analysis, bool initialStep, bool finalStep,
                const std::vector<double>& x) override;
  int converged(double time, double dt, AnalysisKind analysis, const std::vector<double>& x) override;
  bool stopRequested() override { return stop_; }
  void smallSignal(double freq, const std::vector<double>& re, const std::vector<double>& im) override;
  void frequencies(double first, double last) override { firstFreq_ = first, lastFreq_ = last; }
  // A point of an external host (`*! external`): nothing solved, every call called once.
  void setSecondary(bool on) { secondary_ = on; }
  void externalPoint(const ExternalPoint& p, uint32_t firstSite, uint32_t endSite);
  void end() override;
  bool addCallback(Callback& cb) override;
  int32_t control(int32_t op, va_list) override;
  bool compare(Obj* a, Obj* b) override { return a->type == b->type && a->a == b->a && a->b == b->b && a->c == b->c; }
  void build();
  void buildLocals(const HModule& m);
  bool isZero(const HModule& m, HExprId e) const;
  // A net as a node of a branch: kNone32 for ground (a `ground` net, as the machine has it).
  uint32_t ground(uint32_t n) const {
    return n == kNone32 || n >= nets_.size() || c_.hir.modules[top_].nets[n].ground ? kNone32 : n;
  }
  uint32_t node(uint32_t n) const;
  void attributeContributions();
  uint32_t instanceOf(NodeId node) const;
  uint32_t flowBranch(size_t unknown);
  void readContributions();
  bool isDc() const { return analysis_ != AnalysisKind::Tran; }
  Obj* module(uint32_t i) { return Vpi::get().make(vpiModule, moduleOf(i)); }
  Obj* net(uint32_t n, int32_t type = vpiNet) {
    if (home_[n].first == kNone32) return Vpi::get().make(type, n + 1);
    return netObj(type, home_[n].first, locals_[home_[n].first].vector ? static_cast<int32_t>(home_[n].second) : -1);
  }
  double flow(uint32_t index, bool imaginary) const;
  bool valueOf(Obj* o, double& value, bool imaginary = false);
  void force(double at);
  void fireOne(Callback& cb);
  void fireAll(int32_t reason);

  // ---- scopes, vpi_handle, vpi_iterate (analog_relations.cpp) ----------------------------------------------
  // ---- scopes: a module instance, a generate block, a named block of an analog block ----
  // (vpiModule | vpiGenScope | vpiNamedBegin, scope); the blocks of a generate loop together:
  // (vpiGenScopeArray, the first of them).
  static bool isScope(const Obj* o) {
    return o && o->c == 0 && (o->type == vpiModule || o->type == vpiGenScope || o->type == vpiNamedBegin);
  }
  bool isModule(uint32_t i) const { return insts_[i].type == vpiModule; }
  bool isBlock(uint32_t i) const { return insts_[i].type == vpiNamedBegin; }
  uint32_t moduleOf(uint32_t i) const {
    while (!isModule(i)) i = insts_[i].parent;
    return i;
  }
  Obj* unit(uint32_t i) { return Vpi::get().make(insts_[i].type, i); }
  static std::string lastName(const std::string& path) { return path.substr(path.rfind('.') + 1); }
  std::vector<uint32_t> loopBlocks(uint32_t member) const;
  std::string loopName(uint32_t member) const {
    const std::string& path = insts_[member].path;
    return path.substr(0, path.rfind('['));
  }
  Obj* scopeHandle(int32_t type, Obj* ref);
  bool scopeIterate(int32_t type, uint32_t m, std::vector<Obj*>& out);
  Obj* handle(int32_t type, Obj* ref) override;
  Obj* handleByIndex(Obj* obj, int32_t index) override;
  Obj* handleByMultiIndex(Obj* obj, int32_t n, const int32_t* index) override;
  Obj* handleMulti(int32_t type, Obj* a, Obj* b) override { return systfHandleMulti(type, a, b); }
  Obj* putValue(Obj* o, p_vpi_value v, p_vpi_time, int32_t) override;
  Obj* handleByName(const std::string& name, Obj* scope) override;
  bool iterate(int32_t type, Obj* ref, std::vector<Obj*>& out) override;

  // ---- vpi_get, vpi_get_str, vpi_get_value (analog_properties.cpp) -----------------------------------------
  int32_t get(int32_t prop, Obj* o) override;
  bool getStr(int32_t prop, Obj* o, std::string& out) override;
  double getReal(int32_t prop, Obj* o) override;
  void getAnalogValue(Obj* o, p_vpi_analog_value v) override;
  void getValue(Obj* o, p_vpi_value v) override;
  void getTime(Obj*, p_vpi_time t) override {
    t->real = time_;
    t->high = t->low = 0;
  }
  double analogTime() override { return isDc() ? 0.0 : time_; }
  double analogDelta() override { return isDc() ? 0.0 : dt_; }
  double analogFreq() override { return freq_; }

  // ---- nets, ports, branches (analog_nets.cpp) -------------------------------------------------------------
  std::vector<uint32_t> portNames(uint32_t inst);
  uint32_t instanceItem(uint32_t inst, uint32_t* body = nullptr);
  uint32_t declOf(uint32_t inst, std::string_view name, NodeKind kind);
  // What a net or node handle means. A scalar net with the flat net's own name:
  // (a = flat + 1); else b = local + 1, c = kLocal | bit + 1 (kLocal: the whole vector, or a
  // scalar whose flat net has another name).
  static constexpr uint64_t kLocal = 0x4c6f'0000'0000'0000, kPortBit = 0x5062'0000'0000'0000;
  NetRef netRef(const Obj* o) const;
  bool whole(const NetRef& n) const { return n.local != kNone32 && locals_[n.local].vector && n.bit < 0; }
  Obj* netObj(int32_t type, uint32_t local, int32_t bit = -1);
  static int64_t bitIndex(const Local& l, int32_t bit) { return l.left >= l.right ? l.left - bit : l.left + bit; }
  bool visibleLocal(uint32_t inst, const std::string& name, uint32_t& local, int32_t& bit) const;
  bool findLocal(uint32_t inst, const std::string& name, uint32_t& local, int32_t& bit) const;
  Obj* localNode(uint32_t inst, uint32_t flat);
  std::string localName(uint32_t inst, std::string_view flat) const {
    return std::string(flat.starts_with(insts_[inst].prefix) ? flat.substr(insts_[inst].prefix.size()) : flat);
  }
  int32_t nodeLine(uint32_t n) const {
    return n ? static_cast<int32_t>(c_.sm.lineCol(c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n))))).line) : 0;
  }
  std::string nodeFile(uint32_t n) const {
    return n ? std::string(c_.sm.path(c_.sm.fileOf(c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n)))))))
             : std::string();
  }
  int32_t timescaleAt(uint32_t at, bool precision) const;
  uint32_t placeOf(Obj* o);
  uint32_t varDecl(Obj* o) {
    const uint32_t inst = static_cast<uint32_t>(o->b);
    return declOf(inst, varName(static_cast<uint32_t>(o->a)), NodeKind::VarDecl);
  }
  NetRef portNet(uint32_t inst, uint32_t k);
  Obj* portHandle(int32_t type, Obj* ref);
  int32_t portDirection(uint32_t inst, uint32_t k);
  int32_t portGet(int32_t prop, Obj* o);
  Obj* varHandle(int32_t type, Obj* ref);
  int32_t varGet(int32_t prop, Obj* o);
  bool netIterate(int32_t type, Obj* ref, std::vector<Obj*>& out);
  Obj* branchObj(uint32_t i) { return Vpi::get().make(vpiBranch, i + 1); }
  Obj* branchGroup(uint32_t g) { return Vpi::get().make(vpiBranch, groups_[g].members[0] + 1, 0, kLocal | g); }
  const BranchGroup* groupOf(const Obj* o) const {
    return (o->c & kHigh) == kLocal ? &groups_[o->c & 0xffff'ffffu] : nullptr;
  }
  bool bitRelation(int32_t type, const BranchGroup* g, uint32_t i, Obj*& r);
  Obj* terminal(Obj* ref, bool positive);
  uint32_t branchNode(uint32_t i);
  bool branchIterate(int32_t type, Obj* ref, std::vector<Obj*>& out);

  // ---- the design as written: statements, expressions, natures, disciplines (analog_syntax.cpp) ------------
  // ======================================================================================
  // The analog statement object model (Verilog-AMS 11.6.16-11.6.21), on the syntax tree
  // of each instance's module: processes (vpiAnalog), statements, contributions,
  // expressions, access functions, disciplines. A handle: a = node, b = instance,
  // c = kSyn; a discipline: (vpiDiscipline, its declaration node, 0, kSyn).
  // ======================================================================================
  static constexpr uint64_t kSyn = 0x53796e00;  // "Syn"
  static bool isSyn(const Obj* o) { return o && o->c == kSyn; }
  // The design as written (a flattened hierarchy keeps it beside the flat one).
  const Ast& ast() const { return c_.sourceAst ? *c_.sourceAst : c_.ast; }
  const TokenStream& toks() const { return c_.sourceTokens ? *c_.sourceTokens : c_.tokens; }
  std::string_view tok(uint32_t t) const { return tokenText(toks(), c_.sm, t); }
  uint32_t unwrapNode(uint32_t n) const {
    while (n && ast().kind(NodeId(n)) == NodeKind::Attributed) n = ast().rhs(NodeId(n));
    return n;
  }
  NodeKind kindOf(uint32_t n) const { return ast().kind(NodeId(n)); }
  uint32_t moduleNode(uint32_t inst);
  std::vector<uint32_t> itemsOf(uint32_t inst);
  void buildNatures();
  uint32_t disciplineOfNet(uint32_t net);
  Obj* syn(int32_t type, uint32_t node, uint32_t inst) { return Vpi::get().make(type, node, inst, kSyn); }
  int32_t stmtType(uint32_t n);
  Obj* stmtObj(uint32_t n, uint32_t inst);
  bool isAccess(uint32_t call, bool* flow = nullptr);
  Obj* exprObj(uint32_t n, uint32_t inst);
  Obj* accessBranch(uint32_t call, uint32_t inst);
  bool nameOf(uint32_t n, uint32_t inst, std::string& name);
  Obj* disciplineObj(uint32_t decl) { return decl ? Vpi::get().make(vpiDiscipline, decl, 0, kSyn) : nullptr; }
  std::vector<uint32_t> natureDecls();
  uint32_t natureNamed(std::string_view name);
  uint32_t natureBase(uint32_t nature);
  uint32_t disciplineNature(uint32_t discipline, bool flow);
  Obj* natureObj(uint32_t decl) { return decl ? Vpi::get().make(vpiNature, decl, 0, kSyn) : nullptr; }
  Obj* branchDiscipline(uint32_t branch);
  std::vector<Site> contribNodes(uint32_t module);
  uint32_t blockOf(uint32_t n, uint32_t scope) const;
  std::vector<Site> contribsOf(uint32_t branch, uint64_t quantity);
  bool indirect(uint32_t contrib) const { return tok(ast().mainToken(NodeId(contrib))) == ":"; }
  bool contribValue(uint32_t n, uint32_t inst, double& value);
  static bool paramAttr(NodeKind k) { return k == NodeKind::NatureAttr; }
  std::string attrName(uint32_t n) const;
  Obj* synHandle(int32_t type, Obj* ref);
  void blockStmts(uint32_t block, uint32_t inst, std::vector<Obj*>& out);
  bool synIterate(int32_t type, Obj* ref, std::vector<Obj*>& out);
  void attrIterateOf(uint32_t decl, std::vector<Obj*>& out) {  // 11.6.2: the attributes a nature or discipline gives
    for (uint32_t a : ast().list(NodeId(decl)))
      if (kindOf(a) == NodeKind::NatureAttr && tok(ast().mainToken(NodeId(a))) != ":")
        out.push_back(syn(vpiParamAssign, a, 0));
  }
  static int32_t opType(std::string_view op, NodeKind k);
  int32_t synGet(int32_t prop, Obj* o);
  bool synGetStr(int32_t prop, Obj* o, std::string& out);
  void synGetValue(Obj* o, p_vpi_value v);

  // ---- variables, parameters, values (analog_variables.cpp) ------------------------------------------------
  // ---- ports, variables and attributes of the analog modules (11.6.1, 2.9 / 26.6.42) ----
  // A port: (vpiPort, instance, index, kPort); a variable: (vpiRealVar | vpiIntegerVar,
  // variable of the flat module, instance, kVar); an attribute: (vpiAttribute, AttrSpec,
  // instance << 1 | on a definition, the owner's handle).
  static constexpr uint64_t kPort = 0x506f7274, kVar = 0x56617200;
  Obj* varObj(uint32_t inst, uint32_t i) {
    const HVar& v = c_.hir.modules[top_].vars[i];
    return Vpi::get().make(v.type == Type::Integer  ? vpiIntegerVar
                           : v.type == Type::String ? vpiStringVar
                                                    : vpiRealVar,
                           i, inst, kVar);
  }
  Obj* varByName(uint32_t inst, const std::string& rest);
  uint32_t ownerOf(std::string_view flat) const;
  // The scope a variable is declared in and its name there. The flat module names one of a named
  // block as the block does, so that it is found by its declaration (findBlockVars).
  uint32_t varInst(uint32_t i) const {
    auto b = blockVars_.find(i);
    return b != blockVars_.end() ? b->second : ownerOf(c_.strings.str(c_.hir.modules[top_].vars[i].name));
  }
  std::string varName(uint32_t i) const;
  void findBlockVars();
  static std::vector<HDim> varDims(const HVar& v);
  // An element (vpiVarSelect, a = variable, b = instance, c = kVarSel | its position).
  static constexpr uint64_t kVarSel = 0x5673'0000'0000'0000, kConst = 0x436f'0000'0000'0000,
                            kHigh = 0xffff'0000'0000'0000;
  Obj* varElement(Obj* var, std::span<const int32_t> index);
  static bool isVarSel(const Obj* o) { return o->type == vpiVarSelect && (o->c & kHigh) == kVarSel; }
  std::vector<int64_t> varIndex(const Obj* sel) const;
  // An integer that a relation stands for (vpiLeftRange, vpiIndex, ...): (vpiConstant, value, 0, kConst).
  Obj* constant(int64_t v) { return Vpi::get().make(vpiConstant, static_cast<uint64_t>(v), 0, kConst); }
  static bool isConst(const Obj* o) { return o->type == vpiConstant && o->c == kConst; }
  bool varCell(Obj* o, const char* routine, uint32_t& cell);
  void varValue(Obj* o, p_vpi_value v);
  Obj* putVar(Obj* o, p_vpi_value v);
  void putNumber(p_vpi_value v, double x, bool integer);
  void putText(p_vpi_value v, const std::string& text);
  // Parameters (11.6.12): (vpiParameter, parameter of the flat module, instance, kPar).
  static constexpr uint64_t kPar = 0x50617200;
  std::vector<Obj*> paramsOf(uint32_t inst, bool locals = true);
  Obj* paramByName(uint32_t inst, const std::string& name);
  uint32_t paramDecl(uint32_t inst, uint32_t i);
  bool localParam(uint32_t inst, uint32_t i);
  void paramValue(Obj* o, p_vpi_value v);

  // ---- attributes, connections, constants (analog_attributes.cpp) ------------------------------------------
  std::vector<Override> overridesOf(uint32_t inst);
  const std::vector<uint32_t>* attrsAt(uint32_t node);
  std::vector<AttrSite> attrSites(Obj* o);
  uint32_t connection(uint32_t inst, uint32_t k, bool& byName);
  Obj* netExpr(uint32_t n, uint32_t inst);
  bool constOf(uint32_t n, uint32_t inst, double& v, bool& integer);
  bool attrIterate(Obj* owner, std::vector<Obj*>& out);
  void attrValue(Obj* o, p_vpi_value v);
  // The analog blocks of an instance's module.
  void processes(uint32_t inst, std::vector<Obj*>& out) {
    for (uint32_t u : itemsOf(inst))
      if (kindOf(u) == NodeKind::AnalogBlock) out.push_back(syn(vpiAnalog, u, inst));
  }

  // ---- the state -------------------------------------------------------------------------------------
  std::unordered_map<uint32_t, uint32_t> blockVars_;
  std::unordered_map<uint32_t, std::vector<uint32_t>> attrsOwn_, attrsShared_;
  bool attrsBuilt_ = false;
  const Compilation& c_;
  bool naturesBuilt_ = false;
  std::map<std::string, bool> access_;  // access function -> it is a flow
  std::vector<uint32_t> disciplines_;   // discipline declarations
  size_t top_;
  AmirDevice* device_;
  std::vector<Inst> insts_;        // the scopes: module instances, generate blocks, then named blocks
  std::vector<uint32_t> scopeOf_;  // hier::flatten's instance -> its scope here
  std::vector<std::string> nets_;
  std::vector<uint32_t> alias_;  // a net hier::flatten made for an isolated branch -> the net it stands for
  std::vector<bool> tie_;        // per statement: the 0 V source of an isolated branch
  uint32_t groundNet_ = kNone32;
  std::vector<Branch> branches_;
  std::vector<DeviceUnknown> unknowns_;
  std::vector<double> x_;
  std::vector<ContribValue> contributions_;
  std::vector<ContribAt> contribAt_;  // per AMIR instruction
  std::vector<Local> locals_;
  std::vector<std::pair<uint32_t, uint32_t>>
      home_;  // flat net -> the local net whose name it has (kNone32: none), and which bit
  std::vector<BranchGroup> groups_;
  std::vector<uint32_t> hirBranch_;  // HModule::branches -> branches_
  double firstFreq_ = 0.0, lastFreq_ = -1.0;
  std::vector<double>* times_ = nullptr;
  std::vector<std::pair<double, uint32_t>> timed_;
  AnalysisKind analysis_ = AnalysisKind::Dc;
  double time_ = 0.0, dt_ = 0.0;
  bool stop_ = false, inPoint_ = false, inConvergence_ = false, building_ = false, inFinal_ = false,
       noSolution_ = false;
  double freq_ = 0.0;
  bool secondary_ = false;                         // an external host's later library: no simulator actions of its own
  std::vector<double> imag_;                       // in a small-signal point: the imaginary parts of the unknowns
  int analyses_ = 1, run_ = 0;                     // the analyses of the run, and how many began
  std::vector<std::pair<double, uint32_t>> next_;  // time callbacks for the next analysis
  int verdict_ = 0;
};

}  // namespace vams::vpi
