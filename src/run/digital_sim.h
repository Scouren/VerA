// The digital reference simulator, internal header (see include/vams/run/digital.h).
//
// One object, `Sim`, is two clients of the language-neutral layers: it is an
// elab::Elaborator (the elaborated design, elab/design.h, and the expression binder) and an
// elab::ExprEval (the operators of clause 5) whose reads go to its storage. Its own state
// is flat arrays addressed by 32-bit ids, parallel to the design's: object storage,
// lvalues, instructions, threads, drivers.
//
//   src/elab/*           hierarchy, declarations, parameters, generate, port bindings,
//                        binding and sizing expressions, constant functions
//   digital_expr.cpp     binding lvalues
//   digital_stmt.cpp     statements -> instructions; processes, continuous assignments
//   digital_gates.cpp    gates, switches, UDP instances
//   digital_ports.cpp    port connections as drivers
//   digital_eval.cpp     storage, writing lvalues, calling functions
//   digital_kernel.cpp   threads, nets and drivers on the scheduler (sim/scheduler.h)
//   digital_systf.cpp    system tasks and functions (clause 17)
#pragma once
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/ast/ast.h"
#include "vams/base/interner.h"
#include "vams/base/logic.h"
#include "vams/diag/diagnostic.h"
#include "vams/run/digital.h"
#include "vams/elab/paramset_elab.h"
#include "vams/elab/eval.h"
#include "vams/elab/systf.h"
#include "vams/sim/fileio.h"
#include "vams/sim/logic_format.h"
#include "vams/sim/readmem.h"
#include "vams/sim/net.h"
#include "vams/sim/pla.h"
#include "vams/sim/queue.h"
#include "vams/sim/scheduler.h"
#include "vams/sim/timing_check.h"
#include "vams/sim/udp.h"
#include "vams/sema/sema.h"
#include "vams/dig/kernel.h"

namespace vams::dig {

using TK = TokenKind;

// The library map of --libmap (13.2) into elaboration options; false after an error.
bool loadLibraryMap(const DigitalRunOptions& o, elab::Options& eo, DiagSink& diags);

// The elaborator and binder of `vera --run` (and of `vera --emit=exe`, which writes what it
// bound as a program's image): an elab::Elaborator that binds the design's Items into the
// tables of the Kernel it also is, and answers the Kernel's questions about the syntax.
struct Sim : elab::ParamsetElab, Kernel {
  Sim(const Ast& a, const TokenStream& t, const SourceManager& s, StringInterner& st, const TokenValues& tv,
      const DigitalRunOptions& o, DiagSink& d, std::string& output, const elab::Options& eo);
  ~Sim() override;

  // Both bases name the design's tables; they are the same tables.
  using elab::Elaborator::collectReads;
  using elab::Elaborator::consts;
  using elab::Elaborator::design;
  using elab::Elaborator::exprs;
  using elab::Elaborator::extra;
  using elab::Elaborator::modulePorts;
  using elab::Elaborator::objects;
  using elab::Elaborator::params;
  using elab::Elaborator::realConsts;
  using elab::Elaborator::routines;
  using elab::Elaborator::scopes;
  using elab::Elaborator::strings;
  using elab::Elaborator::symText;
  using elab::Elaborator::topScopes;
  using elab::Elaborator::udps;
  using Kernel::callFunction;

  const DigitalRunOptions& options;

  bool elaborate();  // the design, then every Item bound into run-time objects
  void bindBehaviour();
  void bindNetInit(const elab::Item& item);
  void checkPathDestinations();
  void delayPathPorts();
  void checkDrivenInputs();
  void checkUwires();
  void bindNetDelays();

  // ---- digital_expr.cpp ----
  uint32_t bindLval(uint32_t scope, uint32_t node, bool net, bool procedural);
  uint32_t bindLvalConcat(uint32_t scope, uint32_t node, bool net, bool procedural);
  bool bindLvalIndex(uint32_t scope, const NameUse& use, const Object& o, bool net, LVal& l);
  bool bindLvalSelect(uint32_t scope, const NameUse& use, const Object& o, bool net, LVal& l);
  std::string notAssignable(elab::Entity target, bool net, bool procedural) const;
  uint32_t addLval(const LVal& l);
  void collectLvalReads(uint32_t lval, std::vector<uint32_t>& objs) const;

  // ---- digital_stmt.cpp ----
  void bindItem(uint32_t scope, uint32_t node);
  void compileProcess(uint32_t scope, uint32_t node);
  // How a process begins at time 0, in the order in which they do (orderProcesses).
  enum class Start : uint8_t { Value, Waiting, Initial, Running };
  std::vector<Start> startsAs;  // per process, while they are made
  void orderProcesses();
  void compileStmt(uint32_t scope, uint32_t node, Code& code);
  uint32_t compileEventControl(uint32_t scope, uint32_t node);
  std::vector<uint32_t> readsOf(const Code& code, size_t from) const;
  void readsOf(const Instr& in, std::vector<uint32_t>& objs) const;
  void implicitEvents(uint32_t control, std::vector<uint32_t> objs, uint32_t node);
  bool isWrittenOutStar(uint32_t control, const Code& code, size_t from) const;
  void compileInitialValue(uint32_t scope, uint32_t node, Code& code);
  bool assignPattern(uint32_t scope, uint32_t node, uint32_t pattern, uint32_t obj, std::vector<uint32_t>& index,
                     size_t level, Code& code);
  void compileRoutine(uint32_t routineId);
  void wideTerminal(uint32_t node, uint32_t expr);
  bool gateTerminal(Gate& g, uint32_t scope, uint32_t term, bool output, bool array, uint32_t count, uint32_t k,
                    const std::string& name, std::string_view of);
  void addGate(Gate&& g, uint32_t scope);
  std::set<uint32_t> wideTerminals;  // warned about
  bool onlyScalars(uint32_t lval) const;
  void bindContAssign(uint32_t scope, uint32_t node, uint32_t strengthNode, uint32_t delayNode);
  void makeContAssign(uint32_t scope, uint32_t lval, uint32_t expr, uint32_t node, uint8_t s0 = 6, uint8_t s1 = 6);
  void bindGate(uint32_t scope, uint32_t node);
  // What the instances of a gate statement share.
  struct GateStatement {
    std::string_view keyword;
    GateKind gate = GateKind::And;
    uint32_t delays = 0;
    uint8_t str0 = 6, str1 = 6;
    bool pull() const { return gate == GateKind::Pullup || gate == GateKind::Pulldown; }
    bool mos() const { return gate >= GateKind::Nmos && gate <= GateKind::Rcmos; }
  };
  void gateStrength(uint32_t node, GateStatement& statement);
  bool gateDelays(uint32_t node, const GateStatement& statement);
  void instanceTerminals(uint32_t body, std::vector<uint32_t>& terms, uint32_t& range) const;
  void bindGateInstance(uint32_t scope, uint32_t body, const GateStatement& statement);
  // One port and its connection. An array of instances: which element of how many `child` is, counted from the left
  // bound.
  struct PortJoin {
    const elab::PortInfo& port;
    uint32_t parent, child;  // scopes
    uint32_t actual;         // the connection, an expression of `parent`
    uint32_t index = 0, count = 0;
    uint32_t width = 1;  // of the port, seen from inside
    bool real = false;
    uint64_t allWidth() const { return uint64_t(width) * count; }
    uint32_t sliceAt() const { return (count - 1 - index) * width; }  // the leftmost instance has the high bits (7.1.6)
  };
  void bindPortConnections(uint32_t parentScope, uint32_t childScope);
  elab::PortDir portExpressionDir(uint32_t child, uint32_t exprNode);
  void pullUnconnected(uint32_t child, const elab::PortInfo& port);
  bool portSizesMatch(const PortJoin& j);
  bool fitsArray(const PortJoin& j, uint32_t width);
  bool isOneNet(const PortJoin& j, uint32_t lval) const;
  void joinInput(const PortJoin& j);
  void joinOutput(const PortJoin& j);
  void joinInout(const PortJoin& j);
  uint32_t wholeLval(uint32_t obj, uint32_t node);  // a declaration as a target
  bool udpStrengthAndDelays(uint32_t scope, uint32_t instNode, std::string_view udp, Gate& g);
  void bindUdpInstance(uint32_t scope, uint32_t instNode, uint32_t bodyNode, uint32_t udpIndex);
  void makeDrivers(uint32_t lval, std::vector<uint32_t>& out, uint8_t s0, uint8_t s1);
  uint32_t currentRoutine = kNone32;  // the routine whose body is being compiled
  bool inFunction = false;            // ... and it is a function: no timing controls (10.4.4)
  uint32_t emit(Code& code, SOp op, uint32_t scope, uint32_t node, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0,
                uint8_t flags = 0) {
    Instr in;
    in.op = op, in.a = a, in.b = b, in.c = c, in.flags = flags, in.node = node, in.scope = scope;
    code.ins.push_back(in);
    return static_cast<uint32_t>(code.ins.size() - 1);
  }
  bool hasSpecify(uint32_t scope) {
    if (specifyScopes.empty()) {  // the items are all there when behaviour is bound
      specifyScopes.assign(design.scopes.size(), 0);
      for (const elab::Item& it : design.items)
        if (it.kind == elab::Item::Specify && it.scope < specifyScopes.size())
          specifyScopes[it.scope] = hasModulePath(it.node) ? 3 : 1;
    }
    return scope < specifyScopes.size() && specifyScopes[scope];
  }
  bool hasPaths(uint32_t scope) { return hasSpecify(scope) && (specifyScopes[scope] & 2); }
  bool hasModulePath(uint32_t specify) const;
  std::vector<uint8_t> specifyScopes;  // per scope: 1 has a specify block, 2 with a module path
  void aliasNets(uint32_t from, uint32_t to);
  // Input ports connected to a whole net or variable of their width (assign id, port, actual):
  // collapsed onto the actual after binding when nothing else needs the port as a net of its own.
  struct PortCandidate {
    uint32_t assign, port, actual;
  };
  std::vector<PortCandidate> inputCandidates;
  void collapseInputPorts();
  std::vector<Terminal> lvalBits(uint32_t lval);
  void joinBits(uint32_t scope, uint32_t node, const std::vector<Terminal>& a, const std::vector<Terminal>& b);
  void compileCall(uint32_t scope, uint32_t node, Code& code);
  void compileSysTask(uint32_t scope, uint32_t node, Code& code);
  void compileUserSystf(uint32_t scope, uint32_t node, const UserSys& u, Code& code);
  void dropValue(uint32_t scope, uint32_t node, uint32_t expr, Code& code);
  void compileTrigger(uint32_t scope, uint32_t node, Code& code);
  void compileDisable(uint32_t scope, uint32_t node, Code& code);
  void compileRepeat(uint32_t scope, uint32_t node, Code& code);
  void compileAssign(uint32_t scope, uint32_t node, Code& code);
  bool checkContinuousTarget(uint32_t lval, bool force, uint32_t node);
  bool readsAutomatic(uint32_t expr) const;
  void compileBlock(uint32_t scope, uint32_t node, Code& code);
  void compileCase(uint32_t scope, uint32_t node, Code& code);
  bool timingAllowed(uint32_t node, const char* what);
  bool continuousInFunction(uint32_t node);
  // with an application: a bound delay expression -> scope, its min:typ:max node
  std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> mtmDelays;
  uint32_t delayExprs(uint32_t scope, uint32_t delayNode, uint32_t out[3],
                      bool structural = true);  // structural: `delay_mode_* applies (Annex D)
  bool delayModeDropsPaths(uint32_t scope) const {
    return scopes[moduleOfScope(scope)].delayMode >= 2;
  }  // distributed, unit, zero
  bool delayModeDropsChecks(uint32_t scope) const { return scopes[moduleOfScope(scope)].delayMode >= 3; }  // unit, zero
  uint32_t readExpr(uint32_t obj, uint32_t node);
  uint32_t driverUpdateItem(uint32_t scope,
                            uint32_t item);  // @(driver_update s): its counter (digital_driver_access.cpp)
  void markConnectModules();
  uint32_t driverScope = 0;  // the scope of the drivers makeDrivers creates

  // ---- digital_switch.cpp, digital_specify.cpp: binding ----
  void bindSwitch(uint32_t scope, uint32_t node, TK kw);
  void bindSpecify(uint32_t scope, uint32_t node);
  void bindPath(uint32_t scope, uint32_t node, uint32_t cond, bool ifnone);
  struct PathSyntax {  // a module path as written
    uint32_t node = 0, delays = 0, dataSource = 0;
    bool full = false;
    uint8_t edge = 0;  // PathRt::edge
    std::span<const uint32_t> sources, destinations;
  };
  struct PathTerminal {
    uint32_t port = 0, low = 0, width = 0, expr = kNone32;
  };
  bool readPath(uint32_t node, PathSyntax& path);
  bool pathTerminal(uint32_t scope, uint32_t node, bool source, PathTerminal& terminal);
  bool bindPathDelays(PathRt& path);
  bool samePortReferences(const PathSyntax& path, const std::vector<PathTerminal>& sources,
                          const std::vector<PathTerminal>& destinations);
  void checkPathCondition(uint32_t node);
  void pathPulseLimits(uint32_t scope, uint32_t specifyNode, size_t firstPath);
  std::string conditionText(uint32_t node) const;
  uint32_t sliceLval(uint32_t l, uint32_t lo, uint32_t width);
  uint32_t wholeNet(uint32_t lval);
  void pathOntoPort(uint32_t port);
  std::unordered_map<std::string, std::string> pathPortRefs;  // ports of a state-dependent path -> how it names them
  // Timing checks (digital_timing_checks.cpp): the events, the limits, the notifier, then what a check has of its own.
  struct CheckForm {
    std::string_view name;
    sim::TimingCheckKind kind;
    uint8_t minArgs, maxArgs;
    bool hasData;       // the second argument is a data event
    uint8_t limits;     // how many limits follow the events
    bool signedLimits;  // limits may be negative ($setuphold, $recrem: 15.5.1)
  };
  static const CheckForm* checkForm(std::string_view name);  // nullptr: not a timing check
  void bindTimingCheck(uint32_t scope, uint32_t node);
  bool timingEvents(const CheckForm& form, const std::vector<uint32_t>& args, TimingCheckRt& rt,
                    sim::TimingCheckSpec& spec);
  bool timingTerminal(uint32_t scope, uint32_t node, uint32_t& expr, sim::EdgeSet& edges, TimingCond& cond,
                      bool& edged);
  bool edgeList(uint32_t node, sim::EdgeSet& edges);
  TimingCond timingCondition(uint32_t scope, uint32_t node);
  bool timingLimits(const CheckForm& form, const std::vector<uint32_t>& args, size_t& at, TimingCheckRt& rt,
                    sim::TimingCheckSpec& spec);
  bool timingLimit(uint32_t scope, uint32_t node, std::string_view check, const std::string& what, bool allowNegative,
                   int64_t& ticks);
  bool timingNotifier(uint32_t node, std::string_view check, TimingCheckRt& rt);
  void timingOptions(const CheckForm& form, const std::vector<uint32_t>& args, size_t at, TimingCheckRt& rt,
                     sim::TimingCheckSpec& spec);

  // ---- the Kernel's questions about the syntax (digital_elab.cpp) ----
  void report(Severity s, uint32_t node, const std::string& what) override;
  void reportNoProgress(uint32_t node) override;
  bool isStringLiteral(uint32_t node) override;
  std::string nodeText(uint32_t node) override;
  std::string scopeText(uint32_t scope) override;
  bool printtimescaleName(uint32_t scope, uint32_t node, uint32_t& found, std::string& name) override;
  bool ensureCompiled(uint32_t routine, uint32_t node) override;

  // ---- digital_vpi*.cpp: the VPI of IEEE 1364-2005 clauses 26 and 27 (src/vpi) ----
  struct VpiHost;
  VpiHost* vpi = nullptr;  // set when an application is loaded (--vpi)
  void vpiCreate();        // before elaboration: the registered system tasks are known
  const UserSys* userSystf(std::string_view name) override;
  void userCallSite(uint32_t scope, uint32_t node, uint32_t index, uint32_t expr) override;
  uint32_t vpiTaskSite(uint32_t scope, uint32_t node, uint32_t index, uint32_t args);
  void vpiEndOfCompile();                                    // compiletf of every call, cbEndOfCompile
  bool vpiCalls(bool elaborated) const;                      // whether an application can be called from here on
  void vpiRunError(uint32_t node, const std::string& what);  // a run-time error: vpi_chk_error's status, cbError
  void vpiStartOfSimulation() override;
  void vpiEndOfSimulation() override;
  Value vpiCallFunction(uint32_t expr) override;
  void vpiCallTask(const Instr& in) override;
  void vpiChanged(uint32_t obj, uint32_t elem) override;
  void vpiBeginSlot() override;
  bool vpiReadWrite() override;        // true: callbacks ran (they may have scheduled events)
  bool vpiSynch(bool atEnd) override;  // cbNBASynch; cbAtEndOfSimTime
  void vpiReadOnly() override;
  bool vpiResetting() override;  // cbStartOfReset
  void vpiStopped() override;    // $stop: cbEnterInteractive
  void vpiExecute(const Event& ev) override;
  void vpiStatement(uint32_t code, uint32_t pc, uint32_t scope) override;
  void watchStatements();  // ... for every statement from now on (cbStmt)
  vd_program stepped{};    // ... when a program goes on as this: itself without its bodies
  void vpiOverride(const Instr& in) override;
  void vpiDisabled(const Instr& in) override;
  void vpiTchkViolation(uint32_t id) override;
};

}  // namespace vams::dig
