// The run time of compiled digital Verilog (`vamsc --emit=exe design.v`).
//
// An executable built from a Verilog design is generated code plus this library
// (libvamsdig.a). The compiler elaborates the design with the digital reference
// simulator's front half (src/elab, src/run: dig::Sim::elaborate), and writes
//
//   * the bound design as an image (`Image`, below): declarations, scopes, routines, the
//     sized expression trees of elab/design.h, the statements as the reference
//     simulator's instructions, continuous assignments, drivers, primitives, switches,
//     module paths, timing checks, and the rendered diagnostics a run can print;
//   * machine code (src/backend/digital_codegen.cpp) for every process and routine body
//     (a state machine: one block per instruction, resumed at `Thread::pc`), every
//     continuous assignment and every event-control expression, with the operators of
//     clause 5 on two bit planes inline (four-state; a value with no x or z bit takes the
//     two-state path).
//
// The kernel here is the reference simulator's (src/run/digital_kernel.cpp and friends)
// without the syntax tree: the same stratified queue (sim/scheduler.h), the same net
// resolution (sim/net.h), UDP tables (sim/udp.h), formatting (sim/logic_format.h), files
// (sim/fileio.h), timing checks (sim/timing_check.h), value change dumps (sim/vcd.h),
// and elab::ExprEval for what generated code hands back (an expression wider than 64
// bits, a system function, a user function's arguments). Storage is flat: every
// non-automatic element is one LogicVec cell of `vals` (or one double of `reals`) at a
// slot the compiler assigned, declarations of one instance next to each other.
#pragma once
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/base/logic.h"
#include "vams/elab/design.h"
#include "vams/elab/eval.h"
#include "vams/elab/systf.h"
#include "vams/sim/fileio.h"
#include "vams/sim/logic_format.h"
#include "vams/sim/net.h"
#include "vams/sim/pla.h"
#include "vams/sim/queue.h"
#include "vams/sim/scheduler.h"
#include "vams/sim/timing_check.h"
#include "vams/sim/udp.h"
#include "vams/sim/vcd.h"

namespace vams::vd {

using elab::Decl;
using elab::Dim;
using elab::dimAt;
using elab::EOp;
using elab::Expr;
using elab::NetType;
using elab::ObjKind;
using elab::PortDir;
using elab::RoutineKind;
using elab::ScopeKind;
using elab::Value;
using elab::VarType;
using elab::EF_Real;
using elab::EF_Signed;
using elab::EF_String;
using Object = elab::Decl;
inline constexpr uint32_t kNone = 0xFFFFFFFFu;

// ---- the image: what the compiler hands the run time ----------------------------------------
// The bound structures are those of src/run/digital_sim.h (same names, same meaning).
enum class LOp : uint8_t { Whole, Elem, Bit, Part, IdxPart, Concat };
struct LVal {
  LOp op = LOp::Whole;
  uint32_t obj = 0, width = 1, index = kNone, a = 0, b = 0;
  bool isReal = false;
  uint32_t node = 0;
};
enum class SOp : uint8_t {
  Assign, AssignNB, Eval, AssignTemp, Jump, JumpIfNot, Case, RepeatBegin, RepeatTest, Delay, WaitEvent, WaitCond, Trigger, CallTask, Return, SysTask,
  Fork, EndThread, ScopeEnter, ScopeLeave, Disable, ProcAssign, Deassign, Force, Release, Error
};
struct Instr {
  SOp op = SOp::Jump;
  uint8_t flags = 0;
  uint32_t a = 0, b = 0, c = 0, node = 0, scope = 0;
};
struct Code {
  std::vector<Instr> ins;
};
struct EventItem {
  uint32_t expr = 0;
  uint8_t edge = 0;
};
struct EventControl {
  std::vector<EventItem> items;
  std::vector<std::vector<uint32_t>> deps;
};
struct Driver {
  uint32_t obj = 0, elem = 0;
  int32_t lo = 0;
  uint32_t width = 1;
  LogicVec value;
  uint8_t str0 = 6, str1 = 6;
  std::vector<uint8_t> strength;
};
struct ContAssign {
  uint32_t lval = 0, expr = 0, scope = 0, node = 0;
  std::vector<uint32_t> drivers;
  uint32_t delay[3] = {kNone, kNone, kNone};
  uint8_t delays = 0, str0 = 6, str1 = 6;
  bool pending = false, isReal = false;
  uint64_t generation = 0;
  LogicVec last;
  bool hasLast = false, isPort = false;
  uint32_t srcObj = kNone, pathOut = kNone;
};
enum class GateKind : uint8_t {
  And, Nand, Or, Nor, Xor, Xnor, Buf, Not, Bufif0, Bufif1, Notif0, Notif1,
  Nmos, Pmos, Rnmos, Rpmos, Cmos, Rcmos, Tran, Rtran, Tranif0, Tranif1, Rtranif0, Rtranif1, Pullup, Pulldown, Udp
};
struct Gate {
  GateKind kind = GateKind::And;
  uint32_t scope = 0, node = 0;
  std::vector<uint32_t> outputs, outDrivers, inputs;
  uint32_t delay[3] = {kNone, kNone, kNone};
  uint8_t delays = 0, str0 = 6, str1 = 6;
  uint32_t udp = kNone;
  bool pending = false;
  uint64_t generation = 0;
  Bit state = Bit::X, udpState = Bit::X;
  uint8_t outStrength = 0xFF, lastStrength = 0xFF;
  std::vector<Bit> lastInputs;
  bool hasLast = false;
};
struct Terminal {
  uint32_t obj = 0, elem = 0;
  int64_t lo = 0;
};
struct SwitchRt {
  Terminal a, b;
  uint32_t ctl = kNone;
  bool enable = false, activeHigh = true, resistive = false;
  uint8_t state = 2, pendingState = 2;
  bool hasPending = false;
  uint32_t delay[3] = {kNone, kNone, kNone};
  uint8_t delays = 0;
  uint64_t generation = 0;
  uint32_t scope = 0, node = 0;
};
struct PathRt {
  uint32_t dst = 0;
  std::vector<uint32_t> srcs, srcExprs;
  uint64_t delay[12] = {};
  uint32_t cond = kNone;
  bool ifnone = false;
  uint8_t edge = 0;
  bool edgeSensitive = false;
  uint32_t scope = 0;
  uint64_t srcTime = 0;
  bool srcSeen = false;
  std::vector<LogicVec> srcLast;
};
struct TimingCond {
  uint32_t full = kNone, sig = kNone;
  bool nondeterministic = false;
};
struct TimingCheckRt {
  sim::TimingCheck check{sim::TimingCheckSpec{}};
  uint32_t scope = 0, node = 0, refExpr = 0, dataExpr = kNone;
  TimingCond refCond, dataCond, stampCond, checkCond;
  uint32_t notifier = kNone;
  LogicVec lastRef, lastData;
  bool seenRef = false, seenData = false;
  uint64_t timerAt = sim::TimingCheck::kNever, timerGen = 0;
  std::string name;   // the check's name as written (`$setup`)
};
struct NetDelayRt {
  uint32_t delay[3] = {kNone, kNone, kNone};
  uint8_t n = 0;
  uint32_t scope = 0;
};
struct Watch {
  enum Kind : uint8_t { Waiter, Assign, Gate, Monitor, Timing, Switch, Pla, Override, PathSource } kind;
  uint32_t id;
  uint32_t serial = 0;
};
struct ScopeImg {
  ScopeKind kind = ScopeKind::Module;
  uint32_t parent = kNone, module = kNone;
  int8_t timeUnit = 0, timePrec = 0;
  std::string path, name, moduleName, library;
  std::vector<uint32_t> children;
};
struct RoutineImg {
  RoutineKind kind = RoutineKind::Function;
  bool automatic = false;
  uint32_t scope = 0, result = kNone, code = kNone, frameVals = 0, frameReals = 0;
  std::vector<uint32_t> ports, autoObjects;
  std::vector<PortDir> portDirs;
  std::string name;
};
struct UdpImg {
  uint32_t inputs = 0;
  bool sequential = false;
  std::vector<std::string> rows;
};
// A diagnostic the run may print at a syntax node, rendered by the compiler with the
// message `\x01` (and `\x02`, a second argument): the run puts the text in.
struct DiagSite {
  uint32_t file = 0, offset = 0;   // the sort key of src/diag/render.cpp (file 0: no location)
  std::string error, warning, noProgress;
};
struct CompiledDiag {   // a diagnostic of the compilation, as `vamsc --run` prints it
  uint32_t file = 0, offset = 0, seq = 0;
  uint8_t severity = 0;   // 0 note, 1 warning, 2 error
  std::string text;
};

struct Image {
  // the design
  int8_t precision = 0;
  std::vector<Decl> objects;
  std::vector<std::string> objNames;
  std::vector<uint32_t> slot, alias;   // per declaration: its first cell (frame-relative when automatic), the net an inout port stands for
  uint32_t numVals = 0, numReals = 0;
  std::vector<ScopeImg> scopes;
  std::vector<uint32_t> topScopes;
  std::vector<RoutineImg> routines;
  std::vector<UdpImg> udps;
  std::vector<Expr> exprs;
  std::vector<uint32_t> extra;
  std::vector<LogicVec> consts;
  std::vector<double> realConsts;
  std::vector<uint8_t> stringLiteral;   // per expression: a string literal as written (17.1.1)
  // what the reference simulator bound
  std::vector<LVal> lvals;
  std::vector<Code> codes;
  std::vector<EventControl> eventControls;
  std::vector<ContAssign> assigns;
  std::vector<Driver> drivers;
  std::vector<Gate> gates;
  std::vector<std::string> messages, gateNames;
  std::vector<uint32_t> processCode, processScope;
  std::vector<SwitchRt> switches;
  std::vector<std::vector<uint32_t>> objSwitches;
  std::vector<PathRt> paths;
  std::map<uint32_t, std::vector<uint32_t>> portPaths;
  std::vector<TimingCheckRt> timingChecks;
  std::map<uint32_t, NetDelayRt> netDelays;
  std::vector<std::vector<Watch>> watchers;
  std::vector<std::vector<uint32_t>> objDrivers;
  bool settleFirst = true;
  // syntax the run looks at, resolved by the compiler
  std::map<uint32_t, std::string> nodeText;                       // expression node -> its tokens ($dumpfile's argument)
  std::map<uint32_t, std::pair<uint32_t, std::string>> printTimescale;   // $printtimescale node -> (scope, name)
  // running and printing
  uint64_t eventBudget = 50'000'000;
  uint32_t errorLimit = 0xFFFFFFFFu;
  std::string inputName, sourceDir;
  std::vector<std::string> plusargs;
  std::map<uint32_t, DiagSite> diagSites;   // syntax node -> its rendered run-time diagnostics
  DiagSite noSite;                          // a run-time diagnostic without a location
  std::vector<CompiledDiag> compiled;
  uint32_t compiledErrors = 0, compiledWarnings = 0;
  // The digital half of a split Verilog-AMS design (src/mixed): diagnostics are printed as
  // `vamsc --run` prints the digital half's (src/mixed/run.cpp, flushDiags): `compiled`
  // (its elaboration) again for every run of the half, then the run's, sorted, with no
  // summary, after `prefix` (what the compiler printed).
  bool mixed = false;
  std::string prefix;

  std::string serialize() const;
  bool deserialize(const char* data, size_t size);
};

// ---- the program the compiler emits (generated code + image) ---------------------------------
struct Rt;
struct Thread;
extern "C" {
// What generated code reads and writes directly (a plain struct: its offsets are fixed).
struct vd_hot {
  uint64_t statements, stepBudget;   // statements run in this time slot, and the limit (a runaway)
  LogicVec* vals;                    // the cells of the non-automatic vector declarations
  double* reals;                     // ... and of the real ones
  uint32_t curScope;                 // the scope of the executing statement (%m, $time)
  uint8_t finished;                  // $finish, or a run-time error that ends the run
  Rt* rt;
};
// A process or routine body: runs from th->pc until the thread stops (0), or until it
// must be dispatched again at th->code/th->pc (1); 2: the statement budget is spent.
typedef int32_t (*vd_code_fn)(vd_hot* h, Thread* th);
// A narrow expression (at most 64 bits): its two planes into out[0], out[1].
typedef void (*vd_narrow_fn)(vd_hot* h, uint64_t* out);
struct vd_program {
  const char* image;
  uint64_t imageSize;
  uint32_t numCodes;
  const vd_code_fn* codes;     // per Code (null: interpreted)
  uint32_t numExprs;
  const vd_narrow_fn* exprs;   // per expression the compiler compiled on its own (continuous assignments, event controls); null elsewhere
};
// The program's entry: runs the design, prints what `vamsc --run` prints.
int vams_dig_main(const vd_program* program, int argc, char** argv);
}

// ---- run time ---------------------------------------------------------------------------------------
struct Frame {
  uint32_t routine = 0;
  std::vector<LogicVec> vals;
  std::vector<double> reals;
};
struct ScopeEntry {
  uint32_t scope = 0, exit = 0, callDepth = 0, loopDepth = 0, tempDepth = 0, frameDepth = 0, code = 0;
  bool inherited = false, isCall = false;
};
struct CallEntry {
  uint32_t code = 0, pc = 0, outputs = kNone, routine = 0;
  bool pushedFrame = false;
};
enum class ThreadState : uint8_t { Ready, Waiting, Done };
// Generated code reads `pc` and `tid` (offsets in VD_THREAD_*), the rest is the kernel's.
struct Thread {
  uint32_t pc = 0;
  uint32_t tid = kNone;   // kNone: a function body (no timing controls)
  uint32_t code = 0;
  ThreadState state = ThreadState::Ready;
  uint64_t gen = 0;
  uint32_t parent = kNone, joinCount = 0, joinTarget = 0;
  bool waitingJoin = false, detached = false;
  std::vector<CallEntry> calls;
  std::vector<ScopeEntry> scopes;
  std::vector<int64_t> loops;
  std::vector<Value> temps;
  std::vector<std::shared_ptr<Frame>> frames;
  std::vector<uint32_t> waiters;
  uint32_t homeScope = 0;
  struct NbaPart {
    uint32_t obj, elem;
    int64_t lo;
    uint32_t width;
    bool valid, isReal;
  };
  std::vector<NbaPart> nbaParts;
  LogicVec nbaValue;
  double nbaReal = 0.0;
  uint32_t nbaEvent = 0;
  int64_t nbaRepeat = 0;
};
struct Waiter {
  uint32_t thread = kNone;
  uint64_t gen = 0;
  uint32_t expr = 0;
  uint8_t edge = 0;
  bool live = false, isReal = false;
  uint32_t serial = 0;
  LogicVec last;
  double lastReal = 0.0;
  std::vector<std::shared_ptr<Frame>> frames;
};
struct Event {
  enum Kind : uint8_t { Resume, EvalAssign, EvalGate, DriveAssign, DriveGate, Nba, NbaReal, Strobe, Finish, TimingTimer, SwitchState, PlaEval, OverrideEval, NetUpdate } kind = Resume;
  uint32_t a = 0, b = 0;
  int64_t lo = 0;
  uint32_t width = 0;
  uint64_t gen = 0;
  LogicVec value;
  double real = 0.0;
};
struct MonitorState {
  bool active = false, enabled = true;
  uint32_t sysTask = 0, args = kNone, firstArg = 0, fd = 1, scope = 0, node = 0;
  std::vector<Value> last, seen;
  bool changed = false;
  uint32_t serial = 0;
  bool first = true;
};
struct OverrideRt {
  uint32_t obj = 0, elem = 0;
  int64_t lo = 0;
  uint32_t width = 1, expr = 0, offset = 0, scope = 0;
  bool force = false, net = false, isReal = false, live = false, pending = false;
  LogicVec value;
  double real = 0.0;
};
struct PlaRt {
  uint32_t mem = 0, inputs = 0, outputs = 0, scope = 0;
  sim::PlaGate gate = sim::PlaGate::And;
  bool plane = false, pending = false;
};

// The kernel.
struct Rt final : elab::ExprEval {
  vd_hot hot{};   // read and written by generated code
  uint64_t& statements = hot.statements;
  uint64_t& stepBudget = hot.stepBudget;
  uint32_t& curScope = hot.curScope;
  uint8_t& finished = hot.finished;

  Rt(Image&& image, elab::Design&& design, const vd_program* program);
  ~Rt() override { delete &design; }
  Image img;
  elab::Design& design;   // the expression tables (ExprEval reads them)
  const vd_program* prog;

  // the image's tables under the reference simulator's names
  std::vector<Decl>& objects;
  std::vector<Expr>& exprs;
  std::vector<uint32_t>& extra;
  std::vector<LVal>& lvals;
  std::vector<Code>& codes;
  std::vector<EventControl>& eventControls;
  std::vector<ContAssign>& assigns;
  std::vector<Driver>& drivers;
  std::vector<Gate>& gates;
  std::vector<SwitchRt>& switches;
  std::vector<std::vector<uint32_t>>& objSwitches;
  std::vector<PathRt>& paths;
  std::map<uint32_t, std::vector<uint32_t>>& portPaths;
  std::vector<TimingCheckRt>& timingChecks;
  std::vector<ScopeImg>& scopes;
  std::vector<RoutineImg>& routines;
  std::vector<std::vector<Watch>>& watchers;
  std::vector<std::vector<uint32_t>>& objDrivers;
  std::vector<sim::UdpTable> udpTables;
  int8_t precision = 0;

  // ---- state ----
  std::vector<LogicVec> vals;
  std::vector<double> reals;
  std::vector<Waiter> waiters;
  std::vector<uint32_t> freeWaiters;
  std::deque<Thread> threads;
  std::vector<uint32_t> freeThreads;
  uint32_t waiterSerial = 0;
  sim::Scheduler<Event> sched;
  uint64_t now = 0;
  int exitCode = 0;
  uint32_t curThread = kNone;
  std::vector<std::shared_ptr<Frame>>* curFrames = nullptr;
  MonitorState monitor;
  std::vector<MonitorState> fmonitors;
  sim::FileTable fio;
  std::string out;   // the transcript (standard output)
  int32_t timeFormatUnit = 127, timeFormatPrecision = 0, timeFormatWidth = 20;
  std::string timeFormatSuffix;
  uint32_t callDepth = 0;
  bool elaborating = false;
  std::unordered_map<uint64_t, std::vector<uint8_t>> netStrength;
  std::unordered_map<uint64_t, std::pair<uint64_t, bool>> unused_;
  int32_t hiddenSeed = 0;
  uint32_t monitorSerial = 0;
  std::vector<OverrideRt> overrides;
  std::unordered_map<uint32_t, std::vector<uint32_t>> objOverrides;
  bool overrideWriting = false;
  std::vector<PlaRt> plas;
  sim::QueueSet queues;
  struct NetPending {
    uint64_t gen = 0;
    LogicVec target;
    bool active = false;
  };
  std::unordered_map<uint64_t, NetPending> netPending;
  struct DumpVar {
    uint32_t obj = 0, vcd = 0;
    uint64_t events = 0;
  };
  struct DumpState {
    std::string file = "dump.vcd", fileText;
    bool requested = false, started = false, off = false;
    uint64_t time = 0, limit = 0;
    std::vector<std::pair<uint32_t, int64_t>> scopes;
    std::vector<uint32_t> objs;
    std::vector<DumpVar> vars;
  } dump;
  sim::VcdWriter vcd;
  // run-time diagnostics: (file, offset, seq, severity, text); several runs (a mixed
  // design's analyses) may share one list.
  struct DiagList {
    std::vector<CompiledDiag> diags;
    uint32_t errors = 0, warnings = 0;
  };
  DiagList ownDiags;
  DiagList* diagList = &ownDiags;
  std::vector<CompiledDiag>& runDiags = ownDiags.diags;

  uint32_t rep(uint32_t obj) const {
    while (obj < img.alias.size() && img.alias[obj] != kNone) obj = img.alias[obj];
    return obj;
  }
  void watch(uint32_t obj, Watch w) {
    obj = rep(obj);
    if (watchers.size() <= obj) watchers.resize(objects.size());
    watchers[obj].push_back(w);
  }
  std::string_view symText(uint32_t obj) const { return img.objNames[obj]; }

  // ---- ExprEval's hooks ----
  LogicVec readObject(uint32_t obj, uint32_t elem) override { return objVal(rep(obj), elem); }
  double readReal(uint32_t obj, uint32_t elem) override { return objReal(rep(obj), elem); }
  Value callFunction(const Expr& e) override { return callFunction(e.a, e.b, e.node); }
  Value callSystem(const Expr& e) override { return evalSysCall(e); }

  // ---- storage and writes (vams_dig_kernel.cpp) ----
  void initObject(uint32_t obj);
  LogicVec& objVal(uint32_t obj, uint32_t elem);
  double& objReal(uint32_t obj, uint32_t elem);
  struct ResolvedLval {
    uint32_t obj, elem;
    int64_t lo;
    uint32_t width;
    bool valid, isReal;
  };
  void resolveLval(uint32_t lval, std::vector<ResolvedLval>& out);
  void assign(uint32_t lval, const Value& v);
  void writeBits(uint32_t obj, uint32_t elem, int64_t lo, const LogicVec& v, bool procedural);
  void writeReal(uint32_t obj, uint32_t elem, double r);
  void changed(uint32_t obj);
  Value callFunction(uint32_t routine, uint32_t argList, uint32_t node);
  void collectReads(uint32_t expr, std::vector<uint32_t>& objs) const;

  // ---- the kernel (vams_dig_kernel.cpp) ----
  int run();
  void start();
  void schedule(uint64_t time, Event ev, int region = 0) { sched.schedule(time, std::move(ev), static_cast<sim::Region>(region)); }
  uint32_t spawnThread(uint32_t code, uint32_t pc, uint32_t scope);
  void runThread(uint32_t t);
  int runCode(Thread& th);   // compiled code (or step) until the thread stops (0) or the budget is spent (2)
  bool step(Thread& th, uint32_t tid);
  void wake(uint32_t tid);
  void endThread(uint32_t tid);
  void registerWait(uint32_t tid, uint32_t eventControl);
  void registerCondWait(uint32_t tid, uint32_t cond);
  void notify(uint32_t obj);
  void strengthChanged(uint32_t obj);
  void checkWaiter(uint32_t wid);
  void scheduleNba(const std::vector<Thread::NbaPart>& parts, const LogicVec& value, double real, uint64_t time);
  void execute(Event& ev);
  void strobe(const Event& ev);
  uint64_t pickDelay(const uint32_t delay[3], uint8_t n, uint32_t scope, Bit from, Bit to, bool vectorRule, const LogicVec* fromV, const LogicVec* toV);
  Bit gateValue(Gate& g);
  sim::SRange exprStrength(uint32_t expr);
  uint8_t mosStrength(const Gate& g, Bit out);
  void disableScope(uint32_t scope, uint32_t byThread);
  uint64_t delayTicks(double amount, uint32_t scope) const;
  uint64_t delayOf(uint32_t expr, uint32_t scope);
  void evalAssign(uint32_t id);
  void driveAssign(uint32_t id, const LogicVec& v);
  void evalGate(uint32_t id);
  void driveGate(uint32_t id, Bit v);
  void resolveNet(uint32_t obj, uint32_t elem);
  std::vector<sim::SRange> ownRanges(uint32_t obj, uint32_t elem);
  bool delayNetUpdate(uint32_t obj, uint32_t elem, const LogicVec& nv);
  LogicVec evalNarrowCompiled(uint32_t expr);   // through the compiler's own function when there is one
  bool compiledVec(uint32_t expr, LogicVec& out);

  // ---- diagnostics (vams_dig_main.cpp) ----
  void runTimeError(uint32_t node, const std::string& what);
  void runTimeWarning(uint32_t node, const std::string& what);
  void noProgress(uint32_t node);
  void report(uint32_t node, int severity, const std::string& text);
  void reportElaboration();

  // ---- system tasks and functions (vams_dig_systf.cpp) ----
  void execSysTask(const Instr& in, Thread* th);
  std::string formatArgs(uint32_t sysId, uint32_t argList, size_t first, uint32_t scope, uint32_t node, bool sformat = false);
  double scaledTime(uint32_t scope) const;
  void display(uint32_t fd, const std::string& text) { fio.write(fd, text); }
  void flushFiles();
  void checkMonitors();
  bool monitorDue(MonitorState& m, std::string& text);
  bool monitorValues(MonitorState& m, std::vector<Value>& cur);
  void monitorTouched(uint32_t which, uint32_t serial);
  std::string stringArg(uint32_t expr);
  bool assignToArg(uint32_t expr, const Value& v);
  uint32_t fdArg(uint32_t expr);
  void readmem(const Instr& in, bool hex);
  Value evalSysCall(const Expr& e);
  Value fileFunction(const Expr& e);
  void plaTask(const Instr& in);
  void plaEvaluate(PlaRt& p);
  void queueTask(const Instr& in);
  void dumpTask(const Instr& in);
  void dumpStart();
  void dumpStep();
  void dumpValues(bool all);

  // ---- assign/force, switches, specify (vams_dig_net.cpp) ----
  bool variableHeld(uint32_t obj, uint32_t elem) const;
  void startOverride(const Instr& in, bool force);
  void applyOverride(uint32_t id);
  void endOverride(const Instr& in, bool force);
  void applyNetForces(uint32_t obj, uint32_t elem, LogicVec& value);
  void switchControl(uint32_t id);
  void applySwitchState(uint32_t id, uint8_t state);
  void solveSwitchGroup(uint32_t obj, uint32_t elem);
  void pathSourceChanged(uint32_t path);
  bool pathDelay(uint32_t port, const LogicVec& from, const LogicVec& to, uint64_t& at);
  bool timingCondTrue(const TimingCond& c);
  void timingEvent(uint32_t id);
  void armTimingTimer(uint32_t id);
  void timingTimer(uint32_t id, uint64_t gen);
  void timingViolation(uint32_t id);
};

std::string renderSorted(std::vector<CompiledDiag> ds);
// A design from its program (the image read, the expression tables set up), or null.
Rt* makeRt(const vd_program* program);

using elab::kSysTable;
using elab::Sys;

}  // namespace vams::vd

