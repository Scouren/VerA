// The digital reference simulator's run time: the kernel of IEEE 1364-2005 clause 11
// (threads on the stratified event queue, nets and drivers, primitives, switches, module
// paths, timing checks), the system tasks and functions of clause 17, value change dumps
// (clause 18) and SDF annotation (clause 16), over the elaborated design (elab/design.h).
//
// It never sees the syntax tree, so one implementation serves both callers:
//
//   * `vera --run` (src/run/digital_*: `dig::Sim`, which elaborates the design, binds its
//     statements into this kernel's tables and runs it in place), and
//   * a compiled program (`vera --emit=exe design.v`: src/backend/digital_*.cpp writes
//     these tables as an image beside machine code for the bodies; runtime/vams_dig_main.cpp
//     reads the image back into a Kernel and runs it with that code).
//
// What a run needs to know about the syntax goes through the virtual hooks at the end of
// `Kernel` (diagnostics at a node, string literals, ...): Sim answers them from the
// syntax tree, a program from what the compiler recorded. Sources: src/dig/*.cpp
// (library vamsdig, which may include only vams/dig, vams/elab/{design,eval,systf}.h,
// vams/sim and vams/base headers: CMakeLists.txt checks it).
#pragma once
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/base/config.h"
#include "vams/base/interner.h"
#include "vams/base/logic.h"
#include "vams/dig/event.h"
#include "vams/dig/event_queue.h"
#include "vams/dig/evcd.h"
#include "vams/dig/netlist.h"
#include "vams/dig/plan.h"
#include "vams/dig/vcd.h"
#include "vams/dig/workers.h"
#include "vams/elab/design.h"
#include "vams/elab/eval.h"
#include "vams/elab/systf.h"
#include "vams/sim/fileio.h"
#include "vams/sim/logic_format.h"
#include "vams/sim/net.h"
#include "vams/sim/pla.h"
#include "vams/sim/queue.h"
#include "vams/sim/readmem.h"
#include "vams/sim/scheduler.h"
#include "vams/sim/timing_check.h"
#include "vams/sim/udp.h"

namespace vams::dig {

// ---- the elaborated design (elab/design.h) ------------------------------------------------------------

// ---- the elaborated design (elab/design.h) ------------------------------------------------------------
using elab::Dim;
using elab::dimAt;
using elab::EF_Lvalue;
using elab::EF_Real;
using elab::EF_Signed;
using elab::EF_StrId;
using elab::EF_String;
using elab::EF_Unsized;
using elab::Entity;
using elab::EOp;
using elab::Expr;
using elab::NetType;
using elab::ObjKind;
using elab::Param;
using elab::PortDir;
using elab::PortInfo;
using elab::pushDim;
using elab::Routine;
using elab::RoutineKind;
using elab::Scope;
using elab::ScopeKind;
using elab::Value;
using elab::VarType;
using Object = elab::Decl;

// Run-time state beside a declaration and a routine (same ids as the design's).
struct ObjRt {
  uint32_t slot = kNone32;   // first value slot (vals or reals; frame-relative when isAuto)
  bool ready = false;        // its storage holds an initial value
  uint32_t alias = kNone32;  // an inout port collapsed onto the net it is connected to
};
struct RoutineRt {
  bool compiled = false, compiling = false;
  uint32_t code = kNone32;
  uint32_t frameVals = 0, frameReals = 0;  // automatic: slots per frame
};

// ---- lvalues ---------------------------------------------------------------------------------------
enum class LOp : uint8_t { Whole, Elem, Bit, Part, IdxPart, Concat };
struct LVal {
  LOp op = LOp::Whole;
  uint32_t obj = 0;
  uint32_t width = 1;
  uint32_t index = kNone32;  // extra -> [n, element index expr...] for an array element (any op but Concat)
  uint32_t a =
      0;  // Bit: index expr.  Part: low bit offset (int32).  IdxPart: base expr.  Concat: extra -> [n, lvals...]
  uint32_t b = 0;  // IdxPart: 1 = descending (-:)
  bool isReal = false;
  bool isString = false;  // a string variable (elab::VarType::String)
  uint32_t node = 0;
};

// ---- statements as instructions --------------------------------------------------------------------
enum class SOp : uint8_t {
  Assign,  // a = lval; b = expr
  Show,    // a = lval; b = expr: gives a variable of a routine whose call is written out what a value change dump shows
           // (rewrite.h)
  AssignNB,    // a = lval; b = expr; c = extra -> timing [kind, expr/event, count expr] or kNone32
  Eval,        // b = expr: push its value on the thread's temporaries (intra-assignment delay)
  AssignTemp,  // a = lval: pop a temporary and assign it
  Jump,        // a = target
  JumpIfNot,   // a = target; b = condition (x and z are false, 9.4)
  Case,  // a = selector expr; b = extra -> [n, (item expr, target)...]; c = default target; flags = 0 case, 1 casez, 2
         // casex
  RepeatBegin,  // b = count expr: push the loop counter
  RepeatTest,   // a = exit target: leave when the counter is 0, else count down
  Delay,        // b = delay expr (in the time unit of the module)
  WaitEvent,    // a = event control id
  WaitCond,     // b = condition
  Trigger,      // a = lval of the named event
  CallTask,     // a = task id; b = extra -> [n, input argument exprs..., m, (formal object, actual lval)...]
  Return,       // end of a task or function body
  SysTask,      // a = system task id; b = extra -> [n, args...]; c = syntax node
  Fork,         // a = extra -> [n, entry...]; b = target after the join
  EndThread,    // end of a fork branch, of an initial construct, of a detached thread
  ScopeEnter,   // a = scope; b = exit target (where a `disable` of that scope continues)
  ScopeLeave,
  Disable,     // a = scope
  ProcAssign,  // a = lval; b = expr        (procedural continuous assignment, 9.3.1)
  Deassign,    // a = lval
  Force,       // a = lval; b = expr        (9.3.2)
  Release,     // a = lval
  Error,       // a run-time error: a = message index
};
struct Instr {
  SOp op = SOp::Jump;
  uint8_t flags = 0;
  uint32_t a = 0, b = 0, c = 0;
  uint32_t node = 0;
  uint32_t scope = 0;  // the scope the statement is in (for %m, time units)
};
struct Code {
  std::vector<Instr> ins;
  std::vector<std::pair<uint32_t, uint32_t>>
      starts;  // (pc, statement node) where a statement begins: only with a VPI application (cbStmt)
  std::vector<std::vector<uint32_t>>
      caseTables;  // of an unrolled copy only (unrollLoops): a Case's b is an index here, of [n, (item, target)...]
};

struct EventItem {
  uint32_t expr = 0;
  uint8_t edge = 0;  // 0 any change, 1 posedge, 2 negedge
};
struct EventControl {
  std::vector<EventItem> items;             // edge 4: fires whenever one of its objects changes (the implicit list @*)
  std::vector<std::vector<uint32_t>> deps;  // per item: the objects whose change makes the item worth evaluating
};

// ---- structure: processes, continuous assignments, primitives ---------------------------------------
struct Driver {
  uint32_t obj = 0, elem = 0;
  int32_t lo = 0;  // low bit of the driven part
  uint32_t width = 1;
  LogicVec value;                 // what this driver puts on its bits
  uint8_t str0 = 6, str1 = 6;     // drive strengths (strong = 6)
  std::vector<uint8_t> strength;  // per bit, when the source carries strengths (gates, ports); else empty
  uint32_t scope = 0;             // the scope of what drives (for $dumpports: inside or outside a port)
};

struct PathBit {  // one bit of a path-delayed output (14.6): its newest transition in flight
  bool active = false;
  uint64_t at = 0, src = 0;  // when it arrives, when its cause was seen
  uint64_t alive = 0;        // scheduled transitions of an earlier generation are cancelled
};
struct LoadDelay {             // the delay of one way into an input port (16.2.4)
  uint32_t src = kNone32;      // the output port it comes from (INTERCONNECT); none: from any
  uint32_t lo = 0, width = 0;  // the bits of the port; 0: all
  LogicVec last;               // the value of `src` when the port last looked
  uint64_t ticks[12] = {};     // by transition, as a module path's
};
struct ContAssign {
  uint32_t lval = 0;
  uint32_t expr = 0;
  uint32_t scope = 0;
  uint32_t node = 0;
  std::vector<uint32_t> drivers;                    // one per leaf of the lvalue, msb part first
  uint32_t delay[3] = {kNone32, kNone32, kNone32};  // rise, fall, turn-off (exprs)
  uint8_t delays = 0;
  uint8_t str0 = 6, str1 = 6;
  bool isReal = false;
  uint64_t generation = 0;  // cancels a scheduled update (inertial delay)
  LogicVec last;            // the value last scheduled or driven
  bool hasLast = false;
  bool isPort = false;         // a port connection: passes strengths through
  bool collapsed = false;      // an input port collapsed onto its actual (12.3.10): never evaluated, drives nothing
  uint32_t srcObj = kNone32;   // ... from this net
  uint32_t pathOut = kNone32;  // an output port connection: the port, whose module paths delay it (14)
  bool pathInside = false;     // ... which act on the port's net itself (Sim::pathOntoPort), not here
  bool sdfDelay = false;       // SDF INTERCONNECT, PORT or NETDELAY delays of an input port (16.2.4): `loads`
  std::vector<LoadDelay> loads;
  std::vector<PathBit> pathBits;  // a path-delayed output: each bit on its way (Kernel::evalPath)
  LogicVec driven;                // ... and what the output drives now
};

enum class GateKind : uint8_t {
  And,
  Nand,
  Or,
  Nor,
  Xor,
  Xnor,
  Buf,
  Not,
  Bufif0,
  Bufif1,
  Notif0,
  Notif1,
  Nmos,
  Pmos,
  Rnmos,
  Rpmos,
  Cmos,
  Rcmos,
  Tran,
  Rtran,
  Tranif0,
  Tranif1,
  Rtranif0,
  Rtranif1,
  Pullup,
  Pulldown,
  Udp
};
struct Gate {
  GateKind kind = GateKind::And;
  uint32_t scope = 0;
  uint32_t node = 0;
  std::vector<uint32_t> outputs;  // lvals (drivers are made for them)
  std::vector<uint32_t> outDrivers;
  std::vector<uint32_t> inputs;  // exprs
  uint32_t delay[3] = {kNone32, kNone32, kNone32};
  uint8_t delays = 0;
  uint8_t str0 = 6, str1 = 6;
  uint32_t udp = kNone32;
  uint64_t generation = 0;
  Bit state = Bit::X;  // the last scheduled output
  Bit udpState = Bit::X;
  uint8_t outStrength = 0xFF;   // a MOS switch: the packed strength range it drives (0xFF: its drive strengths)
  uint8_t lastStrength = 0xFF;  // a UDP: its output as the table computes it (a sequential UDP's current state)
  std::vector<Bit> lastInputs;  // a UDP: the input values it last saw (edge detection)
  bool hasLast = false;
  Symbol name;
  std::vector<WaitPlace> inputPlaces;  // of `inputs` (Kernel::placeOf), or empty
};

struct Terminal {  // one bit of a net
  uint32_t obj = 0, elem = 0;
  int64_t lo = 0;
};
struct SwitchRt {  // a bidirectional pass switch (7.6, 7.7), one bit of an instance
  Terminal a, b;
  uint32_t ctl = kNone32;  // tranif: the control (one bit)
  bool enable = false, activeHigh = true, resistive = false;
  uint8_t state = 2;  // 0 off, 1 on, 2 unknown (control x or z); tran: always on
  uint8_t pendingState = 2;
  bool hasPending = false;
  uint32_t delay[3] = {kNone32, kNone32, kNone32};
  uint8_t delays = 0;
  uint64_t generation = 0;
  uint32_t scope = 0, node = 0;
  bool isPort = false;  // not a primitive: an inout port and its net, joined bit by bit (joinBits)
};
struct OverrideRt {  // an active assign or force (9.3), one part of its target
  uint32_t obj = 0, elem = 0;
  int64_t lo = 0;
  uint32_t width = 1;
  uint32_t expr = kNone32;         // kNone32: a constant (of an application), already in value or real
  uint32_t offset = 0, scope = 0;  // offset: where the part's bits are in the expression's value
  uint32_t serial = 0;             // which override this is; 0: a free slot
  bool force = false, isReal = false, pending = false;
  LogicVec value;
  double real = 0.0;
};
struct PlaRt {  // an asynchronous logic array (17.5)
  uint32_t mem = 0, inputs = 0, outputs = 0, scope = 0;
  sim::PlaGate gate = sim::PlaGate::And;
  bool plane = false, pending = false;
};
struct PathRt {                           // a module path (14.2): its delays by transition, in ticks
  uint32_t dst = 0;                       // the output port
  uint32_t dstLo = 0, dstWidth = 1;       // ... and the bits of it the path ends at
  bool full = true;                       // *>; else bit k of the source leads to bit k of the destination (14.2.5)
  std::vector<uint32_t> srcs;             // the input ports (objects)
  std::vector<uint32_t> srcExprs;         // their terminal expressions (selects included)
  std::vector<uint32_t> srcLo, srcWidth;  // ... and the bits of the ports these are
  bool sameTerminals(const PathRt& o) const {
    return dst == o.dst && dstLo == o.dstLo && dstWidth == o.dstWidth && srcs == o.srcs && srcLo == o.srcLo &&
           srcWidth == o.srcWidth;
  }
  uint64_t delay[12] = {};          // 01 10 0z z1 1z z0 0x x1 1x x0 xz zx (Table 14-2, 14-3)
  uint32_t delayNode = 0;           // where they came from
  uint32_t node = 0, condNode = 0;  // the PathDecl and its `if` condition (the VPI's view of the path)
  std::vector<uint32_t>
      delayExprs;           // the delay values as constant expressions (an SDF LABEL re-evaluates them, 16.2.4)
  uint32_t cond = kNone32;  // a state-dependent path's condition
  bool ifnone = false;
  std::string condText;          // the condition as SDF COND has to match it (16.2.1): without blanks and parentheses
  std::vector<uint64_t> limits;  // pulse limits by transition (14.6): 12 reject, 12 error; empty: the delays
  uint8_t edge = 0;              // 1 posedge, 2 negedge (an edge-sensitive path)
  bool edgeSensitive = false;    // an edge or a data source
  uint32_t scope = 0;
  std::vector<uint64_t> srcTime;  // when its source last changed (with its edge), kNever before: one time, or one a bit
                                  // of a vector `=>` path
  static constexpr uint64_t kNever = UINT64_MAX;
  std::vector<LogicVec> srcLast;
  std::vector<WaitPlace> srcPlaces;  // of srcExprs (Kernel::placeOf), or empty
};
struct TimingCond {  // a `&&&` condition (15.6): the conditioning signal decides about x
  uint32_t full = kNone32, sig = kNone32;
  bool nondeterministic = false;  // == or !=: an x signal enables the check
  std::string text;               // as PathRt::condText
};
struct TimingCheckRt {  // a system timing check (clause 15) and what the simulator keeps for it
  sim::TimingCheck check{sim::TimingCheckSpec{}};
  uint32_t scope = 0, node = 0;
  std::string name;  // as written: `$setup`
  uint32_t refExpr = 0, dataExpr = kNone32;
  TimingCond refCond, dataCond;     // `&&&` conditions
  TimingCond stampCond, checkCond;  // $setuphold / $recrem condition arguments
  uint32_t notifier = kNone32;      // lval
  LogicVec lastRef, lastData;
  WaitPlace refPlace, dataPlace;  // Kernel::placeOf
  bool seenRef = false, seenData = false;
  uint64_t timerAt = sim::TimingCheck::kNever, timerGen = 0;
  // Negative timing checks (15.5): the limits as written (ticks, signed), the signals
  // they constrain, and the delays of the delayed signals the check then reads.
  bool hasSigned = false;
  int64_t rawLimit = 0, rawLimit2 = 0;
  uint32_t refSig = kNone32, dataSig = kNone32;
  uint64_t refDelay = 0, dataDelay = 0;
};

// ---- run time ------------------------------------------------------------------------------------------
struct Frame {  // the storage of one activation of an automatic task or function
  uint32_t routine = 0;
  std::vector<LogicVec> vals;
  std::vector<double> reals;
  std::shared_ptr<Frame> caller;  // the activation it was called from: kept only for an application (vpiFrame)
};

struct ScopeEntry {
  uint32_t scope = 0;
  uint32_t exit = 0;  // pc where a disable of the scope continues
  uint32_t callDepth = 0, loopDepth = 0, tempDepth = 0, frameDepth = 0;
  uint32_t code = 0;
  bool inherited = false;  // entered by the thread that forked this one
  bool isCall = false;     // the scope of a task activation: leaving it is a return
};
struct CallEntry {
  uint32_t code = 0, pc = 0;
  uint32_t outputs = kNone32;  // extra -> the copy-out list of the CallTask
  uint32_t routine = 0;
  bool pushedFrame = false;
};

enum class ThreadState : uint8_t { Ready, Waiting, Done };
struct Thread {
  uint32_t code = 0, pc = 0;
  uint32_t tid = kNone32;  // its id; kNone32: a function body (no timing controls). Generated code reads code, pc, tid.
  ThreadState state = ThreadState::Ready;
  uint64_t gen = 0;           // bumps on every wake-up: stale wake-ups are ignored
  uint32_t parent = kNone32;  // the thread waiting at the join
  uint32_t joinCount = 0;     // children still running
  uint32_t joinTarget = 0;
  bool waitingJoin = false;
  bool detached = false;  // a non-blocking assignment waiting for its event control
  std::vector<CallEntry> calls;
  std::vector<ScopeEntry> scopes;
  std::vector<int64_t> loops;
  std::vector<Value> temps;
  std::vector<std::shared_ptr<Frame>> frames;
  std::vector<uint32_t> waiters;  // registrations to drop on wake-up
  // A detached thread carries a non-blocking assignment that waits for its event control (9.2.2).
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

extern "C" struct vd_hot;
// What waits for an event control item. The fields notify() and checkWaiter() read come
// first, in the first cache line (a waiter per process instance: thousands of them).
struct alignas(64) Waiter {
  uint32_t thread = kNone32;
  uint32_t serial = 0;
  uint32_t expr = 0;
  uint8_t edge = 0;  // 0 any, 1 pos, 2 neg, 3 level (wait): true when the condition holds
  bool live = false;
  bool isReal = false;
  void (*fn)(vd_hot*, uint64_t*) = nullptr;  // the program's function for expr (at most 64 bits), or null
  WaitPlace place;                           // or where its bits lie
  LogicVec last;
  LogicVec lastIndex;  // @(arr[i]) of a named event array: the element waited on (9.7.3)
  double lastReal = 0.0;
  std::vector<std::shared_ptr<Frame>> frames;  // the frames the expression reads (automatic variables)
};

struct Watch {  // who to tell when an object changes
  enum Kind : uint8_t { Waiter, Assign, Gate, Monitor, Timing, Switch, Pla, Override, PathSource } kind;
  uint32_t id;
  uint32_t serial = 0;  // Waiter, Override: the registration it belongs to (a slot is reused)
};

// "10ns" for -8: a time unit or precision, a power of ten in seconds, as the source writes it (19.8).
std::string unitText(int exponent);

struct DisplayCall {        // of a task that prints
  uint32_t task = 0;        // Sys
  uint32_t args = kNone32;  // extra -> [n, exprs...]
  uint32_t scope = 0, node = 0;
};
struct DisplayKind;
// ... as it is printed: read at its first execution (display.cpp).
struct ShownCall {
  struct Operand {  // what is evaluated each time
    uint32_t expr;
    uint32_t argument;                                        // of the task
    uint32_t shown;                                           // in `args`
    enum How : uint8_t { Object, Vector, Real, String } how;  // Object: a whole one; String: of the type string
  };
  std::vector<Operand> operands;
  uint64_t wanted = 0,
           wantedLate = 0;     // the arguments that are operands, a bit each: the first 64, and some behind them
  std::vector<LogicArg> args;  // of `line`: the values are filled in each time
  LogicFormat line;
  LogicFormatContext context;
  uint32_t format = kNone32;              // $sformat: the format, an expression
  bool sameFormat = false, made = false;  // ... a constant; `line` is there
  std::vector<std::string> literals;
  std::vector<LogicVec> constants;
  std::string hierName, libraryCell;
};

struct MonitorState {
  bool active = false, enabled = true;
  DisplayCall call;
  uint32_t firstArg = 0;  // 1 when the first argument is the file descriptor ($fmonitor)
  uint32_t fd = 1;
  std::vector<Value> seen;  // the values at the last change seen during the step
  bool changed = false;     // an argument changed value during this step (even if it changed back)
  uint32_t serial = 0;      // the watches registered for this monitor
  bool first = true;
  std::vector<std::shared_ptr<Frame>> frames;
};

// ---- a compiled program (src/backend/digital_code.h) ------------------------------------------------
struct Kernel;
extern "C" {
struct vd_fuse;
// What generated code reads and writes directly (a plain struct: its offsets are fixed).
struct vd_hot {
  uint64_t statements, stepBudget;  // statements run in this time slot, and the limit (a runaway)
  LogicVec* vals;                   // the cells of the non-automatic vector declarations
  double* reals;                    // ... and of the real ones
  uint32_t curScope;                // the scope of the executing statement (%m, $time)
  uint8_t finished;                 // $finish, or a run-time error that ends the run
  uint8_t stepping;  // a program that takes VPI applications: from its next statement on a body is interpreted
                     // (Sim::watchStatements); vpiStatement is called
  Kernel* kernel;
  uint32_t xid;   // the expression whose vd_narrow_fn is called (a function shared by several instances' expressions
                  // finds its ids by it)
  uint32_t lazy;  // the components hold everything (CycleRun::hide): vd_touch before a cell of theirs is read
};
// A loop of a bench's thread with the kernels of the components in it (the compiler writes it
// beside the body: src/backend/digital_code_loops.cpp), while the thread is all there is.
struct vd_loop {
  uint8_t* state;  // the tiles
  uint64_t* uniforms;
  uint64_t now, until;           // nothing else is scheduled before `until`
  uint64_t cycles, steps;        // edges the kernels ran; statements since the last delay
  uint32_t pending;              // groups whose edge has come: they run when the thread waits
  uint32_t unsettled, netFirst;  // which of the inputs were written since then; before the first of those edges
  uint32_t dumps;                // a value change dump looks at the end of every time step (vd_dump)
  int32_t* seed;                 // of `$random` without an argument
  const uint32_t* objs;          // the variables the loop writes: first the `inputs` the design reads
  uint32_t inputs, count;
  uint64_t before[2 * 32];  // per input: the value the logic goes by
};
// A process or routine body: runs from th->pc until the thread stops (0), or until it
// must be dispatched again at th->code/th->pc (1); 2: the statement budget is spent.
typedef int32_t (*vd_code_fn)(vd_hot* h, Thread* th);
// A narrow expression (at most 64 bits): its two planes into out[0], out[1].
typedef void (*vd_narrow_fn)(vd_hot* h, uint64_t* out);
// A value of a component's tile: `lanes` elements of `bytes` bytes (0: a bit each) at `offset`,
// `depth` times over for a memory (all the lanes of word 0, then of word 1, ...).
struct vd_field {
  enum Kind : uint32_t {
    Reg,
    Memory,
    Bits /* `depth` one-bit registers of the lane, as one element: slots and objs [lane * depth + bit] */,
    Rom /* a memory no component writes */,
    Unknown /* of the field before it (a Memory or Rom, or a Reg of a `flow`): the x and z bits */,
    Const,
    ExtRun,
    ExtNet,
    Out /* a net others read, when view `depth` has run */,
    OutX /* the x and z bits of the Out before it */,
    Last /* of a `flow`: what a clock of the design's own was when its edges were last looked for */,
    Held /* of a `flow`: what one driver gives a net that keeps its value (a latch, a loop, a selector with unknown
            bits), as it was last evaluated: its bits from `depth` on */
    ,
    HeldX /* its x and z bits */
  };
  uint32_t kind, offset, bytes, width, depth;
  const uint32_t* slots;   // per lane: its cell in vals (Const: null)
  const uint32_t* objs;    // per lane: its object
  const uint64_t* consts;  // Const: per lane
};
// Something every lane reads alike and no component writes (a reset): its value when the group
// ran, or (net) when the combinational logic last settled.
struct vd_uniform {
  uint32_t slot, obj, width, net;  // net: 2: only views read it
  uint32_t word;                   // of the value: a wide one is several, one after the other
};
// `cycles` clock cycles of tiles [0, count) at `tiles`. Returns `cycles`, or the first one
// that would have written an x or z bit (the state is then of no use: the caller has a copy).
// uniforms[-1 - n]: the unknown bits of uniforms[n], for a `flow` (the others only run while there are none).
typedef uint64_t (*vd_cycle_fn)(uint8_t* tiles, const uint64_t* uniforms, uint64_t count, uint64_t cycles,
                                uint32_t fired);
// Whole periods of a clock: in each, `steps` times the clock (uniforms `run` and `net`) gets a
// value, which wakes the groups `fired`.
struct vd_steps {
  uint64_t cycles, steps;
  const uint32_t* fired;
  const uint64_t* values;
  uint64_t run, net;
};
typedef void (*vd_window_fn)(uint8_t* tiles, uint64_t* uniforms, const vd_steps* w);
struct vd_component {
  uint32_t lanes, tileLanes, tileBytes, numFields;
  uint32_t groups;   // the groups its processes belong to, a bit each
  uint32_t mayStop;  // some operation may give x: `cycles` can end early
  uint32_t numUniforms;
  enum : uint32_t {
    kUnknownInputs = 48
  };  // of a flow's state: 8 bytes, not 0 while something it reads from outside has unknown bits
  enum : uint32_t { kFlow = 1, kOwnVariables = 2, kOwnNets = 4, kOwnClocks = kOwnVariables | kOwnNets };
  uint32_t flow;  // kFlow: a kernel that never stops: its variables may have x and z bits (an Unknown field after
                  // each); kOwnVariables, kOwnNets: some of its clocks are its own variables, or nets that hang on them
  uint32_t
      wokenAt;  // Plan::wide: where the state has a bit for each group from the 32nd on that is to run (0: nowhere)
  uint32_t
      ordered;  // its groups that write one memory: a cycle of several does their writes in the order of the groups
  const uint32_t* uniforms;  // which it reads
  const vd_field* fields;
  vd_cycle_fn run, check;  // check: one cycle, nothing stored (null when it cannot stop); 0: it is not to be done, 1:
                           // it can be; 2 (a `flow`): when the system tasks that it comes to have been done
                           // (vd_program::says). `run` stops before such a cycle, but does the first
  vd_cycle_fn runUnknown, checkUnknown;  // while a memory has unknown words (null without memories)
  uint64_t numViews;
  const vd_cycle_fn (*views)[2];  // compute Out fields of `count` tiles; [1]: while a memory has unknown words
  // Of a `flow` (null: nothing): view v reads what the views needs[needs[v]] up to needs[needs[v + 1]] compute. They
  // have to be run before it.
  const uint32_t* needs;
  // Of a `flow`. `run` goes on with the groups that its own clocks wake; `single` does not, and
  // `edges` says which they are (`cycles`: 1 by variables, 2 by nets, 3 both): once each time.
  vd_cycle_fn single, edges;
  vd_window_fn window;
};
// A system task of a process that a `flow` runs: `check` sets a byte of its state when the next cycle comes to it, and
// leaves the values of its arguments there.
struct vd_say {
  uint32_t member, comp;  // index in Plan::members
  uint32_t on, pc;        // the byte; the statement (all ones: the process has some, and Kernel::sayOnly finds which)
  uint32_t values, pad;   // where the values of its arguments lie: Kernel::Given
  uint64_t given;
};
struct vd_fusion;  // vams/dig/fuse.h
struct vd_program {
  uint64_t layout;  // programLayout() of the compiler that made it
  const void* abi;  // ProgramAbi<layout>::tag: only a library of the same layout has it
  const char* image;
  uint64_t imageSize;
  uint32_t numCodes;
  const vd_code_fn* codes;  // per Code (null: interpreted)
  uint32_t numExprs;
  const vd_narrow_fn* exprs;  // per expression the compiler compiled on its own (continuous assignments, event
                              // controls); null elsewhere
  // Components (src/backend/digital_cycle.cpp): the state of the groups and the logic that
  // computes it, as kernels over tiles of lanes; the storage of the kernel (vals) follows.
  uint32_t numComponents, numUniforms, numCaptured, numLeads, numMembers;
  const vd_component* components;
  const vd_uniform* uniforms;
  const uint32_t* captured;  // (object, component): whose values the components hold
  const uint32_t* leads;  // (component, field, lane) of the registers whose every change is an event, in the order the
                          // processes write them
  const uint32_t* members;  // (index in Plan::members, component): the processes the components run
  uint32_t numEvaluated, numSays;
  const uint32_t* evaluated;  // the `always` blocks among Plan::units that a kernel evaluates
  const vd_say* says;  // the system tasks of the processes that components run, by member and as a member comes to them
  const vd_fusion* fusion;  // null: none
};
}

// `run(v)` for the views that view `view` needs, each after what it needs itself. `fresh(v)`: this one is still to be run,
// and not the next time.
template <class Fresh, class Run>
void eachNeeded(const vd_component& c, uint32_t view, const Fresh& fresh, const Run& run) {
  for (uint32_t i = c.needs[view]; i < c.needs[view + 1]; ++i)
    if (const uint32_t v = c.needs[i]; fresh(v)) eachNeeded(c, v, fresh, run), run(v);
}
// What a program and its run-time library must agree on: the layouts generated code uses, and
// a version to raise when their meaning changes without their size (the image: image.cpp).
constexpr uint64_t programLayout() {
  constexpr uint64_t kVersion = 14;
  uint64_t h = kVersion;
  for (uint64_t v :
       {uint64_t(sizeof(vd_program)), uint64_t(sizeof(vd_component)), uint64_t(sizeof(vd_say)),
        uint64_t(sizeof(vd_field)), uint64_t(sizeof(vd_uniform)), uint64_t(sizeof(vd_hot)), uint64_t(sizeof(vd_loop)),
        uint64_t(sizeof(LogicVec)), uint64_t(offsetof(vd_program, components)),
        uint64_t(offsetof(vd_component, fields)), uint64_t(offsetof(vd_component, run)), uint64_t(vd_field::ExtNet),
        uint64_t(offsetof(vd_field, slots)), uint64_t(offsetof(vd_hot, vals)), uint64_t(offsetof(vd_hot, reals)),
        uint64_t(offsetof(vd_hot, curScope)), uint64_t(offsetof(vd_hot, finished)), uint64_t(offsetof(vd_hot, xid))})
    h = (h ^ v) * 0x100000001B3ull;
  return h;
}
// Defined by the library for its own layout only: a program made for another does not link.
template <uint64_t Layout>
struct ProgramAbi {
  static const char tag;
};
extern template struct ProgramAbi<programLayout()>;

// ---- the kernel ---------------------------------------------------------------------------------------
struct Kernel : elab::ExprEval {
  static constexpr uint32_t kMaxCallDepth =
      50000;  // the run's stack (src/run/digital_run.cpp, runtime/vams_dig_main.cpp) holds this many calls
  Kernel(elab::Design& d, StringInterner& s, std::string& output);
  ~Kernel() override;
  Kernel(const Kernel&) = delete;
  Kernel& operator=(const Kernel&) = delete;

  elab::Design& design;
  StringInterner& strings;
  std::string& out;  // the transcript (standard output)
  // The design's tables under their short names.
  std::vector<Scope>& scopes = design.scopes;
  std::vector<Object>& objects = design.objects;
  std::vector<Param>& params = design.params;
  std::vector<Routine>& routines = design.routines;
  GrowOnly<Expr>& exprs = design.exprs;
  GrowOnly<uint32_t>& extra = design.extra;
  GrowOnly<LogicVec>& consts = design.consts;
  GrowOnly<double>& realConsts = design.realConsts;
  std::vector<elab::Udp>& udps = design.udps;
  std::unordered_map<uint32_t, std::vector<PortInfo>>& modulePorts = design.modulePorts;
  std::vector<uint32_t>& topScopes = design.topScopes;
  int8_t& precision = design.precision;  // the simulation time step, a power of ten (seconds)
  std::string_view symText(Symbol s) const { return strings.str(s); }

  // ---- run options ----
  uint64_t eventBudget = 50'000'000;  // statements a run may execute in one time step before it is ended as a runaway
  std::vector<std::string> plusargs;  // +name, +name=value
  bool vamsFormats = false;           // Verilog-AMS: `%r` (9.4.7) in the format strings
  std::function<bool()> explicitEvents;  // ... region 1b (DigitalHalf::setExplicitEvents)
  std::function<bool()>
      macroProcess;  // a mixed-signal run: region 3b of each slot (Verilog-AMS 8.5.1; DigitalHalf::setMacroProcess)

  // ---- what the binder (src/run) adds to the design ----
  std::vector<ObjRt> objRt;          // per declaration
  std::vector<RoutineRt> routineRt;  // per routine
  GrowOnly<LVal> lvals;
  std::vector<Code> codes;
  std::vector<EventControl> eventControls;
  std::vector<ContAssign> assigns;
  std::vector<Driver> drivers;
  std::vector<Gate> gates;
  std::vector<std::string> messages;
  std::vector<std::pair<uint32_t, uint32_t>> processes;  // (code, scope) of initial/always, in order
  static constexpr uint8_t kRunsAtStart = 2;
  std::vector<uint8_t> processIsAlways;           // kRunsAtStart: `always @*`, which runs once at time 0 (hasValue)
  std::vector<std::vector<Watch>> watchers;       // per object
  std::vector<std::vector<uint32_t>> objDrivers;  // per object: drivers
  // Per object with many drivers: its drivers by element (a net array driven element by
  // element, one port connection each), so that resolving one element does not walk the
  // drivers of all of them. Built when first needed, again if objDrivers[obj] grew.
  struct ElemDrivers {
    size_t builtFor = 0;
    std::vector<uint32_t> start;  // per element + 1: where its drivers begin in `list` (counting sort by element)
    std::vector<uint32_t> list;
  };
  std::vector<uint32_t> elemDriversOf_;  // per object: index into elemDrivers_ + 1 (0: none built)
  std::vector<ElemDrivers> elemDrivers_;
  struct DriverSpan {
    const uint32_t* first;
    const uint32_t* last;
    const uint32_t* begin() const { return first; }
    const uint32_t* end() const { return last; }
    size_t size() const { return static_cast<size_t>(last - first); }
  };
  DriverSpan driversOf(
      uint32_t obj, uint32_t elem);  // objDrivers[obj], or only element elem's (callers skip other elements' drivers)
  bool settleFirst = true;           // continuous assignments settle at time 0 before processes start
  ObjRt& ort(uint32_t obj) {
    if (objRt.size() <= obj) objRt.resize(objects.size() > obj ? objects.size() : obj + 1);
    return objRt[obj];
  }
  RoutineRt& rrt(uint32_t r) {
    if (routineRt.size() <= r) routineRt.resize(routines.size() > r ? routines.size() : r + 1);
    return routineRt[r];
  }
  uint32_t rep(uint32_t obj) const {  // the net an aliased port stands for
    while (obj < objRt.size() && objRt[obj].alias != kNone32) obj = objRt[obj].alias;
    return obj;
  }
  uint32_t notifyDepth_ = 0;      // notify() is walking a list of watchers: they stay where they are
  void dropStale(uint32_t obj) {  // the watches of waiters and overrides that have ended
    std::erase_if(watchers[obj], [&](const Watch& w) {
      return (w.kind == Watch::Waiter && (!waiters[w.id].live || waiters[w.id].serial != w.serial)) ||
             (w.kind == Watch::Override && overrides[w.id].serial != w.serial);
    });
    noteWatches(obj);
  }
  void noteWatches(uint32_t obj) {
    if (netlist.made) netlist.fans[obj].waited = watchers[obj].size() > netlist.fans[obj].dynamic;
  }
  void watch(uint32_t obj, Watch w) {
    obj = rep(obj);
    if (watchers.size() <= obj) watchers.resize(objects.size());
    if (plan.on && !elaborating && !plan.observed[obj]) [[unlikely]]
      planMissed(obj);
    std::vector<Watch>& list = watchers[obj];
    if (list.size() == list.capacity() && list.size() >= 64 && !notifyDepth_)
        [[unlikely]] {  // full: of watches that have ended?
      dropStale(obj);
      if (list.size() > list.capacity() / 2) list.reserve(2 * list.capacity());
    }
    list.push_back(w);
    noteWatches(obj);
  }

  // ---- state ----
  vd_hot hot{};  // read and written by generated code
  uint64_t& statements = hot.statements;
  uint64_t& stepBudget = hot.stepBudget;
  uint32_t& curScope = hot.curScope;    // the scope of the executing statement
  uint8_t& finished = hot.finished;     // $finish, or a run-time error that ends the run; 2: $stop
  const vd_program* program = nullptr;  // a compiled program's code, or null (--run)
  std::vector<LogicVec> vals;
  std::vector<double> reals;
  std::vector<Waiter> waiters;
  std::vector<uint32_t> freeWaiters;
  std::deque<Thread> threads;  // a deque: references stay valid when a fork adds threads
  std::vector<uint32_t> freeThreads;
  uint32_t waiterSerial = 0;
  EventQueue<Event> sched;  // event_queue.h: flat, recycled time slots
  uint64_t now = 0;
  int exitCode = 0;
  uint32_t curThread = kNone32;
  std::vector<std::shared_ptr<Frame>>* curFrames = nullptr;  // the frames expressions are evaluated against
  MonitorState monitor;
  std::vector<MonitorState> fmonitors;
  sim::FileTable fio;            // $fopen and friends (17.2)
  int32_t timeFormatUnit = 127;  // $timeformat: 127 = not set
  int32_t timeFormatPrecision = 0;
  std::string timeFormatSuffix;
  int32_t timeFormatWidth = 20;
  std::pair<uint32_t, uint32_t> activeTimeformat{kNone32, 0};  // (scope, statement) of the last $timeformat run
  uint32_t callDepth = 0;
  bool elaborating = true;

  // ---- the static schedule (dig/plan.h; planrun.cpp runs it) ----
  Plan plan;
  void buildPlan();                           // plan.cpp: before start(); a program finds it in its image
  bool closed = false;                        // the design is all there is: no host writes its ports or variables
  void (*verifier)(const Kernel&) = nullptr;  // --verify-each: looks at the design and the plan (verify.cpp)
  struct PlanRun {
    std::vector<uint64_t> dirty,
        armed;                // per unit of the sweep, a bit: something it reads changed; it waits for such a change
    bool sweepDirty = false;  // some unit of the sweep is dirty
    std::vector<uint8_t>
        ran;  // per unit: an `always` block that has run: from then on what it computes is a function of what it reads
    uint32_t unran = 0;
    std::vector<uint8_t> memberArmed, queued;  // per member; per target of a Sense
    std::vector<uint32_t> armedMembers;        // per group: how many of its processes wait
    std::vector<uint32_t> serial;              // per target: when it last began to wait (as Waiter::serial)
    std::vector<uint8_t> last;                 // per object with a Sense: bit 0 when last looked at
    uint32_t unarmed = 0;                      // processes that have not started
    uint32_t starting = 0;                     // RunMember events that are queued
    bool sweepQueued = false, inSweep = false;
    bool cellsMoved =
        false;  // a register of a primitive has been written, and nobody has been run since (Kernel::settleCells)
    Thread* thread = nullptr;  // what a body runs on (none of its own: tid kNone32)
  } planRun;
  std::deque<Thread> planThread_;
  // The components' state (cycle.cpp). While a component is `in`, it holds the variables its
  // processes read and write, and vals has what they were when last settled.
  struct CycleRun {
    struct Component {
      size_t at = 0;                           // its first tile in `state`
      bool in = false, pending = false;        // pending: its next cycle waits in the Nba region ...
      uint32_t fired = 0;                      // ... for these groups
      std::vector<uint32_t> ext[2];            // the fields that hold what its processes, its logic read from outside
      uint64_t firedAt = 0;                    // the time at which they ran
      bool unknown = false, memories = false;  // a memory has unknown words
      bool unknownInputs[2] = {false,
                               false};  // a `flow`: something it reads from outside has unknown bits (variables, nets)
      bool blind = false;               // an input that only its views read has unknown bits: they are not to be used
      bool leads = false;               // it has registers whose every change is an event
      uint64_t tried = 0;               // the time at which it was last asked to enter, + 1
      bool asksLate = false;            // clocks of the design's own wake one of its processes that has a system task
      uint64_t wait = 0, backoff = 1, runs = 0;  // wait: runs of a group before the next attempt to enter
      void pause() {                             // it could not enter, or had to leave: twice as long the next time
        wait = backoff;
        backoff = std::min<uint64_t>(backoff * 2, 1024);
      }
    };
    std::vector<Component> comps;
    uint32_t active = 0;               // components that are in
    bool listed = false;               // some logic keeps its value until what it names changes (Plan::naming)
    bool afterSweep = false;           // one could not enter for the logic had not settled: when it has
    uint32_t blind = 0;                // ... and blind
    uint32_t dim = 0;                  // ... and with `unknownInputs`
    uint32_t threads = 1;              // VERA_DIG_THREADS
    std::shared_ptr<Workers> workers;  // made when there is work for them
    bool stale = false;                // vals is behind
    bool hide = false;                 // all are in: vals has what somebody has looked at since the last cycle (touch)
    std::vector<uint8_t> apart;        // per group: some of its processes are in no component
    bool queued = false;               // the Cycle event is in the queue
    bool due = false;                  // ... or is about to be (Kernel::queueCycle)
    bool hasTurn = false;              // ... or has just been taken out of it, and is carried out
    // `q <= #d`: a cycle is done at once if nothing happens until d has passed: nobody can tell. Else it waits.
    uint64_t delay = 0;                  // Plan::reach
    bool mayEarly = false;               // nobody waits for what is written
    uint32_t waits = 0, waitSerial = 0;  // the Cycle event that a cycle waits for (Event::b), or 0
    bool still = false;                  // the logic is evaluated for a value it had: no edges
    bool netLater = false;  // the logic settled after the groups ran: its inputs are loaded after their cycle
    // While `hide`: a cell of a component's variable, or of a net the sweep computes, is right if
    // it was touched in this epoch; a cycle, or new inputs of the logic, start another.
    uint32_t epoch = 1;
    std::vector<uint32_t> touched;  // per cell of vals: the epoch
    std::vector<uint8_t> derived;   // per object: 1 a component's variable, 2 a net of the sweep
    struct Place {
      uint32_t comp = kNone32, field = 0, lane = 0;
    };
    std::vector<Place> place;  // per object of kind 1
    // Per net of the sweep: a number shared by the nets that depend on one another, seen as whole
    // vectors (the carries and sums of an adder); per number, those nets and the units that
    // drive them, in the order of the sweep.
    std::vector<uint32_t> knot;  // kNone32: not looked at yet (Kernel::tieKnots)
    Rows<uint32_t> nets, units;
    Rows<uint32_t> driven;            // per object: the units that drive it
    std::vector<uint32_t> seen, low;  // per object: the search of the knots
    uint32_t seenCount = 0;
    Rows<uint32_t> cellUnits;  // per cell of vals: the units that drive it, in the order of the sweep
    struct Net {               // a net that a component computes on demand (vd_field::Out)
      uint32_t comp = 0, field = 0, lane = 0, viewed = 0;  // viewed: the epoch of its view of its tile, in `viewed`
    };
    std::vector<Net> outs;
    std::vector<uint32_t> outOf;   // per cell of vals: its place in `outs` + 1, or 0
    std::vector<uint32_t> viewed;  // per view of a tile: the epoch it is of
    struct Cell {  // where a cell of a tile lies: the bits `mask` of the eight bytes at `at`, `shift` down
      const uint8_t *at = nullptr, *unknown = nullptr;  // unknown: its x and z bits, if it can have any
      uint32_t shift = 0;
      uint64_t mask = 0;
    };
    // How a cell somebody keeps asking for is brought up to date (Kernel::runRecipe).
    struct Step {
      enum Kind : uint32_t {
        Load,  // cell = the bits `mask` of the eight bytes at `from`, `pos` down; those at `plane` are its x and z bits
        View,  // the tile's nets, unless they are of this epoch: outs[id]
        Eval,  // the value of `expr`, in scope `id`
        Store,  // ... its bits [pos, pos + width) into the cell at `lo`
        Pick,   // the element of net or variable `id` that index list `expr` (cell: a variable) names
        Run,    // the body of an `always` block, code `id`
      } kind = Load;
      uint32_t id = 0, expr = 0, slot = 0, pos = 0, lo = 0;
      uint64_t mask = 0;
      uint64_t* cell = nullptr;  // the two planes of vals[slot]
      const uint8_t* plane = nullptr;
      union {
        const uint8_t* from = nullptr;
        vd_narrow_fn fn;
      };
    };
    std::vector<uint32_t>
        recipeOf;  // per cell of vals: how often it was asked for (0..2), 3: no recipe, else its recipe + 4
    std::vector<std::vector<Step>> recipes;
    std::vector<uint8_t> plain;  // per object: Kernel::findPlain
    uint32_t fresh = 0;          // the groups whose components have loaded what they read from outside as it is
    uint32_t quick =
        0;  // the groups that quickCycle may run: no clock that it moves can wake what is in no kernel, or prints
    struct Before {
      uint32_t obj, elem, slot;
      LogicVec value;
    };
    std::vector<Before> before;  // cells the logic reads that were written since it settled: what it still goes by
    std::vector<uint32_t>
        beforeAt;  // per cell of vals: where it is in `before`, if it is (nobody takes back what is not true any more)
    bool remembers(uint32_t slot) const {
      return beforeAt[slot] < before.size() && before[beforeAt[slot]].slot == slot;
    }
    void remember(uint32_t obj, uint32_t elem, uint32_t slot, LogicVec value) {
      beforeAt[slot] = static_cast<uint32_t>(before.size());
      before.push_back({obj, elem, slot, std::move(value)});
    }
    bool touching = false;
    // The last window with unknown words: twice as long the next time, up to the longest there is; then they are looked for again.
    uint64_t span = 32;
    uint64_t entered = 0, single = 0, windowed = 0, stopped = 0;  // VERA_DIG_STATS
    uint8_t* state = nullptr;                                     // the tiles of every component, 64-byte aligned
    size_t bytes = 0;
    std::vector<uint8_t> store, saved;
    std::vector<uint64_t> uniformStore;  // the unknown bits of all, backwards, then their values
    uint64_t* uniforms = nullptr;        // (vd_cycle_fn)
    std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>>
        held;                                // object -> components and fields (vd_field::Held)
    std::vector<uint32_t> captured, member;  // per object, per index in Plan::members: its component + 1, or 0
    std::vector<uint32_t>
        says;          // per index in Plan::members: its first in vd_program::says, and one more; empty: none has any
    bool dry = false;  // Kernel::sayOnly
    uint32_t group = kNone32,
             turn = kNone32;  // while Kernel::groupEvent runs a process on vals: its group, its index in Plan::members
    bool told = false;        // what the processes print has been printed (Kernel::runPendingInCells)
    struct Written {
      uint32_t slot;
      LogicVec value;
    };
    std::vector<Written> dryWrites;  // what it has written, and what was there
    // The `always` blocks of the sweep that have not run yet (PlanRun::unran) do not have the value of their text: they
    // are left alone while the components are in, and the first change that would run one makes all leave
    // (Kernel::mayEnter).
    uint32_t unranSeen = 0;   // PlanRun::unran, when the rest was found
    bool unranApart = false;  // no component evaluates them, and none writes what they hang on
    std::vector<uint8_t> evaluated,
        wakes;                     // per unit: a component evaluates it; a change of what it reads can run one of them
    std::vector<uint8_t> wakesBy;  // per object: ... a change of it
  } cycle;
  void startCycles();
  void runsHere();  // compiled code that this thread runs from here on is this kernel's
  bool enterCycles(uint32_t comp);
  bool mayEnter();
  void firstRun(uint32_t unit);
  std::function<void()> onStuck;  // a program: prints what it has, and exits (vd_stuck)
  void leaveCycles(uint32_t comp);
  void leaveAll();  // ... every component, because something begins that needs `vals` after every change (a dump, a
                    // force): they come back when it ends (mayReturn)
  void mayReturn();
  void unhide();
  // The delays of the design (Plan::delays, settled.cpp). While `settled_` everything has its value after the last
  // change, whatever time it takes to get there, and nobody asks when: neither module paths nor timing checks are told.
  bool settled_ = false;
  uint64_t movedAt_ = 0;                         // when something with a delay, or a timing check, was last at work
  uint32_t settleWait_ = 0, settleBackoff_ = 1;  // wake-ups to let pass before the next enterSettled that may succeed
  bool settles();
  void enterSettled();
  bool settledStep();
  bool wakeSettled(uint32_t woken);
  void unsettle();
  uint32_t passedOn(const std::vector<uint32_t>& ownerOf, uint32_t o) const;  // ownerOf: per driver, its assignment
  bool pathDelayed(const ContAssign& a) const {  // a module path delays what leaves through its output port (14)
    return a.pathOut != kNone32 && !a.pathInside && !a.delays && portPaths.contains(a.pathOut);
  }
  void loadHeld(uint32_t obj);              // such a net into vals: what its logic, evaluated next, may leave
  void touch(uint32_t obj, uint32_t elem);  // brings a cell up to date (while `hide`)
  void touchUnit(uint32_t unit, uint32_t obj, uint32_t elem);  // obj kNone32: all it drives
  template <class Fn>
  void eachDriven(uint32_t unit, Fn&& fn) const;
  void findDrivers();
  void tieKnots(uint32_t net);
  bool aloneIn(uint32_t knot, uint32_t obj) const;
  void keepForLogic(uint32_t obj, uint32_t elem);
  // A net is about to change by an event: as a variable does (Kernel::writeNarrow).
  void netMoves(uint32_t net, uint32_t elem) {
    if (hot.lazy) [[unlikely]]
      keepForLogic(net, elem);
  }
  // May a unit of the sweep be evaluated now? Asked by whoever wants its value although nothing that it waits for has
  // changed: a reader of a cell (touchUnit, makeRecipe), and the components when they leave (sweepAnew). Everything
  // else goes through `mark`: a change.
  enum class Wanted : uint8_t {
    Evaluate,  // yes, with what it may have held in place first (loadHeld): its value then is what it was, or follows
               // from what it reads
    Recall,    // no: its value is that of its last run, which the component holds
    Leave,     // no: it has never run, and vals has what its variables began with
  };
  Wanted whenWanted(uint32_t unit) const {
    if (!planRun.ran[unit]) return Wanted::Leave;
    return plan.keep(unit) == Plan::Keep::Listed ? Wanted::Recall : Wanted::Evaluate;
  }
  template <class Fn>
  void sweepAnew(Fn&& load);
  CycleRun::Cell cellPlace(uint32_t obj, uint32_t elem) const;
  CycleRun::Cell outPlace(const CycleRun::Net& n) const;
  static CycleRun::Cell elementAt(const uint8_t* tile, const vd_field& f, uint32_t lanes, uint32_t row, uint32_t lane);
  void view(const CycleRun::Net& n);
  [[gnu::noinline]] void viewBehind(const CycleRun::Net& n);  // ... and before them those that it needs
  uint32_t makeRecipe(uint32_t obj, uint32_t elem);
  void runRecipe(uint32_t number);
  // What the running thread woke, while nothing else is waiting: done when it stops, without events.
  std::vector<uint32_t> direct_;  // groups in order, kNone32: the sweep
  bool segment_ = false;          // a thread runs, and may leave things there
  bool free_ = false;             // Kernel::run: time is nobody else's
  uint64_t sleep_ = 0;            // the running thread sleeps so long (0: it does not)
  // A quiet stretch (ondemand.cpp): nothing is scheduled before quietUntil_, and `now` may be ahead of the queue.
  bool quiet_ = false;
  uint64_t quietUntil_ = 0;
  void beginQuiet();
  void endQuiet() {
    if (!quiet_) return;
    quiet_ = false;
    if (sched.now() != now) sched.advance(now);
  }
  bool quietWait(uint64_t ticks);
  vd_loop loop_ = {};
  uint32_t loopWait_ = 0, loopBackoff_ = 1;  // tries to let pass before the next loopEnter that may succeed
  vd_loop* loopEnter(const uint32_t* objs, uint32_t inputs, uint32_t count);
  void loopLeave();
  std::shared_ptr<vd_fuse> fuse_;  // the bench's threads as one function (fuse.cpp)
  uint32_t fuseWait_ = 0, fuseBackoff_ = 1, quietWaits_ = 0;
  std::vector<uint32_t> fuseTask_;                 // per code: its (first) task + 1
  std::vector<std::vector<uint32_t>> fuseBlocks_;  // ... and where a thread of it enters a block that somebody disables
  uint32_t fuse(uint32_t tid);
  bool quickCycle(uint32_t group);
  void findPlain();
  bool notifyPlain(uint32_t obj);
  void flushDirect();
  void runDirect();
  bool skipAhead(uint64_t ticks);
  void settleAll(uint32_t comp);
  bool loadExternal(uint32_t comp, bool net, bool compare);
  void loadNets();
  uint32_t groupBit(uint32_t comp,
                    uint32_t group);  // for the masks of a kernel (Plan::bitOf); beyond them: notes it in the state
  bool dropBit(uint32_t comp, uint32_t group);  // ... no longer; false: nor any other
  void fireWoken(uint32_t mask);                // the groups that ownEdges names
  void settleCycles();
  void settleForReaders();
  // After $finish the last time step is still shown (18.1). Logic that is evaluated only then had its value before: its blocks and functions
  // run to their end, as if nothing had.
  struct Whole {
    uint8_t& finished;
    const uint8_t was = std::exchange(finished, uint8_t(0));
    ~Whole() {
      if (was) finished = was;
    }
  };
  void settleLeads(bool tell = true);
  void settleLane(uint32_t comp, uint32_t field, uint32_t lane, bool tell = true);
  void runPendingInCells(uint32_t comp);
  void takeCyclePlace(uint32_t first);
  void capturedWrite(uint32_t obj, uint32_t elem);
  uint64_t cycleAllowed(uint32_t comp, uint32_t fired);
  bool asks(uint32_t comp) const {
    return program->components[comp].flow && program->components[comp].mayStop;
  }  // its `check` finds system tasks
  void sayOnly(uint32_t member);
  void say(uint32_t member);
  // Values of arguments of the task that prints next, evaluated by the program: bit i of `which`: the i-th is there. They
  // lie one after the other, each as its plane a and then its plane b, in words.
  struct Given {
    uint64_t which = 0;
    const uint64_t* values = nullptr;
    bool has(size_t argument) const { return argument < 64 && which >> argument & 1; }
    const uint64_t* take(size_t argument, uint32_t width) {  // in their order; null: not there
      return has(argument) ? std::exchange(values, values + 2 * ((size_t(width) + 63) / 64)) : nullptr;
    }
  } given_;
  // A time step's work, in the order of step_order.h. `woken`: Kernel::runDirect's list, in place of events.
  void sweepEvent(std::vector<uint32_t>* woken = nullptr);
  void groupEvent(uint32_t group, std::vector<uint32_t>* woken = nullptr);
  void queueCycle();
  bool cycleWaits();
  bool cycleMayBeEarly() const;
  void lookForUnknown(uint32_t comp);
  void cycleGroup(uint32_t group, bool direct = false);  // RunGroup: the components take their processes
  bool cycleTook(uint32_t member) const {                // ... this one
    return !cycle.member.empty() && cycle.member[member] && cycle.comps[cycle.member[member] - 1].in;
  }
  void cycleEvent();
  uint32_t ownEdges(uint32_t which);
  std::vector<uint32_t>* woken_ = nullptr;  // where `fire` puts groups while runDirect runs
  uint64_t runTiles(const vd_component& c, vd_cycle_fn run, uint8_t* tiles, uint64_t cycles, uint32_t fired);
  uint64_t runCycles(uint32_t comp, uint64_t cycles, uint32_t fired, bool watched = false);
  bool clockWindow(Thread& th,
                   uint32_t code);  // the clock's thread at the head of its loop: runs cycles without the event queue
  void startPlan();
  void startMade();
  [[noreturn]] void planMissed(uint32_t obj);  // the plan did not know somebody would watch it: an internal error
  void mark(uint32_t unit);
  void requestSweep();
  void queueSweep();
  void markReaders(uint32_t obj, const Change& c, bool again = false);
  void markSwept(uint32_t obj, const Change& c, uint64_t mask);
  bool isArmed(uint32_t unit) const { return planRun.armed[unit >> 6] >> (unit & 63) & 1; }
  bool sweepReads(uint32_t obj);
  void fire(uint32_t target);
  void runBody(uint32_t code, bool interpret = false, uint32_t pc = 1);
  void runSweep();
  void evalUnit(uint32_t unit);
  void driveWide(const ContAssign& a, const LogicVec& v, uint32_t obj, uint32_t elem, bool tell);
  void planEvent(const Event& ev);
  bool hasValue(const EventControl& ec);
  void initObject(uint32_t obj);
  void allocateStorage();  // a slot for every non-automatic declaration that has none (a compiled program's layout)

  // ---- driver access functions and driver_update (Verilog-AMS 9.22, 9.23; driver_access.cpp) ----
  // The binder marks connect module instances and gives each `@(driver_update s)` a counter
  // variable its waiters wait on; start() finds each signal's ordinary drivers and receivers.
  struct AccessDriver {
    uint32_t driver = kNone32;
    uint32_t assign = kNone32, gate = kNone32;  // what owns the driver
    uint32_t srcVar = kNone32;  // a port connection from a variable: the process that assigns it is the driver
    uint32_t type = 0;          // driver_access.vams bits
  };
  struct AccessSignal {
    uint32_t net = kNone32;             // the signal: the net outside the connect module's port
    std::vector<AccessDriver> drivers;  // ordinary drivers, numbered 0..N-1
    uint32_t receivers = 0;
  };
  std::vector<uint8_t> connectScope;                         // per scope: inside a connect module instance
  std::vector<std::pair<uint32_t, uint32_t>> driverUpdates;  // (signal as written, counter variable)
  std::vector<std::pair<uint32_t, uint32_t>>
      segregated;  // 9.22.6: (connect module input port, signal) its receivers read
  std::vector<uint32_t>
      segregatedAssigns;  // the receivers' port connections that segregateReceivers rewired (binding only)
  std::vector<AccessSignal> accessSignals;
  std::unordered_map<uint32_t, uint32_t> accessNet;    // a connect module's port -> the net outside it
  std::vector<uint32_t> accessIndex, accessReceivers;  // by net: its accessSignals index, its ordinary receivers
  std::vector<uint32_t> accessAssignOf, accessGateOf;  // by driver: the assignment, the gate it belongs to
  std::unordered_map<uint32_t, std::vector<uint32_t>> accessVarWatch,
      accessAssignWatch;  // source variable / assignment -> counters
  bool accessBound = false;
  bool inConnect(uint32_t scope) const { return scope < connectScope.size() && connectScope[scope]; }
  void segregateReceivers();  // the binder, after the port connections
  void bindDriverAccess();    // start()
  void indexAccess();
  uint32_t accessSignal(uint32_t obj);
  Value driverAccessCall(const Expr& e);
  void bumpDriverUpdates(const std::vector<uint32_t>& counters);

  // ---- storage, writes, functions (store.cpp) ----
  // ExprEval's hooks: storage, functions, system functions.
  LogicVec readObject(uint32_t obj, uint32_t elem) override { return objVal(rep(obj), elem); }
  double readReal(uint32_t obj, uint32_t elem) override { return objReal(rep(obj), elem); }
  Value callFunction(const Expr& e) override { return callFunction(e.a, e.b, e.node); }
  Value callSystem(uint32_t expr) override {
    return exprs[expr].a & elab::kUserSys ? vpiCallFunction(expr) : evalSysCall(exprs[expr]);
  }
  void modulusByZero(const Expr& e) override {
    runTimeError(e.node, "the second operand of `%` is 0 (Verilog-AMS LRM 4.2.4)");
  }
  // The cell of element elem of a declaration (inline: a static vector declaration's slot
  // from staticSlot_, which start() fills once every such declaration has its storage).
  LogicVec& objVal(uint32_t obj, uint32_t elem) {
    if (hot.lazy) [[unlikely]]
      touch(obj, elem);
    if (obj < staticSlot_.size() && staticSlot_[obj] != kNone32) return vals[staticSlot_[obj] + elem];
    return objValSlow(obj, elem);
  }
  LogicVec& objValSlow(uint32_t obj, uint32_t elem);
  std::vector<uint32_t>
      staticSlot_;  // per object: its first cell in vals (a ready, non-automatic, non-real declaration), else kNone32
  // The assignments and gates as the event queue runs them (dig/netlist.h; netlist.cpp makes it, elements.cpp runs it).
  Netlist netlist;
  FlatCode flat;
  void makeNetlist();
  void tellTables();  // assignments, gates and drivers get what only the netlist knows
  void dissolveNetlist();
  uint32_t nodeOf(uint32_t element) const;
  void takePending(uint32_t element);
  bool giveForm(uint32_t element);
  bool arrived(const ContAssign& a);
  void findPlace(uint32_t expr, WaitPlace& p);
  // Where an expression lies that is asked for again and again, and has `p` to remember it.
  const WaitPlace& placeOf(uint32_t expr, WaitPlace& p) {
    if (p.width == WaitPlace::kNotAsked) [[unlikely]]
      findPlace(expr, p);
    return p;
  }
  // ... its value.
  LogicVec evalPlaced(uint32_t expr, WaitPlace& p) {
    if (!placeOf(expr, p).width || hot.lazy) return evalVec(expr);
    const Planes v = valueAt(p.bits, p.width);
    return LogicVec(p.width, v.a, v.b);
  }
  Planes evalFlat(uint32_t first);                          // flat_expr.cpp
  Planes valueAt(const Operand& o, uint32_t width) const {  // bits of a cell
    const LogicVec& cell = vals[o.cell];
    const uint64_t mask = ~uint64_t(0) >> (64 - width);
    if (!o.wide) return {cell.inlineA() >> o.shift & mask, cell.inlineB() >> o.shift & mask};
    const uint64_t* const a = cell.a() + o.word;
    return {a[0] >> o.shift & mask, a[cell.words()] >> o.shift & mask};
  }
  Planes bitAt(const Operand& o) const {
    const LogicVec& cell = vals[o.cell];
    if (!o.wide) return {cell.inlineA() >> o.shift & 1, cell.inlineB() >> o.shift & 1};
    const uint64_t* const a = cell.a() + o.word;
    return {a[0] >> o.shift & 1, a[cell.words()] >> o.shift & 1};
  }
  void wakeElements(uint32_t first, uint32_t count, bool stale);
  void wakeReaders(uint32_t obj, const Change& c);
  void evaluate(const Event& ev);
  void evalSwept(uint32_t element);
  void arrive(const Event& ev);
  void drive(uint32_t driver, const LogicVec& v);
  LogicVec driven(uint32_t driver);
  void holdNet(uint32_t obj);
  void freeNet(uint32_t obj);
  double& objReal(uint32_t obj, uint32_t elem);
  void assign(uint32_t lval, const Value& v);
  // Does a write of a variable or net have an effect? One held by assign or force ignores procedural writes (9.3).
  bool takesWrite(uint32_t obj, uint32_t elem) {
    return !(overrideWriting || !objOverrides.empty() || !accessVarWatch.empty()) || takesWriteNow(obj, elem);
  }
  bool takesWriteNow(uint32_t obj, uint32_t elem);
  void writeBits(uint32_t obj, uint32_t elem, int64_t lo, const LogicVec& v);
  void writeNarrow(uint32_t obj, uint32_t elem, int64_t lo, uint32_t width, Planes v);
  void writeReal(uint32_t obj, uint32_t elem, double r);
  void changed(uint32_t obj, const Change& change = {});
  void changedIn(uint32_t obj, const Change& change = {});  // changed(), for a variable that may be automatic
  Frame* notifyFrame = nullptr;  // while an automatic variable's change is notified: its activation
  uint32_t notifyRoutine = 0;
  Value callFunction(uint32_t routine, uint32_t argList, uint32_t node);
  using ResolvedLval = Thread::NbaPart;
  void resolveLval(uint32_t lval, std::vector<ResolvedLval>& out);
  ResolvedLval resolveLeaf(uint32_t lval);
  Value evalSysCall(const Expr& e);
  void collectReads(uint32_t expr, std::vector<uint32_t>& objs) const { design.collectReads(expr, objs); }

  // ---- kernel.cpp ----
  int run();
  void start();  // run() is start() and the scheduler until no event is left
  void runUntil(
      uint64_t horizon);  // after start(): every time slot at times <= horizon, without the VPI (a host steps the run)
  void schedule(uint64_t time, const Event& ev, sim::Region region = sim::Region::Active) {
    eventsAt(time, region).push() = ev;
  }
  // The events of a region of a time, to look at the last one before another goes there.
  EventQueue<Event>::List& eventsAt(uint64_t time, sim::Region region = sim::Region::Active) {
    if (quiet_) [[unlikely]]
      endQuiet();
    if (!direct_.empty()) [[unlikely]]
      flushDirect();
    return sched.list(time, region);
  }
  // The values of events that are wider than 64 bits; a place is used again with its memory.
  struct WideValues {
    std::deque<LogicVec> values;  // (a deque: a value that is being written stays where it is)
    std::vector<uint32_t> free;
    uint32_t put(const LogicVec& v);
  } wideValues;
  void scheduleWrite(uint64_t time, uint32_t obj, uint32_t elem, int64_t lo, const LogicVec& v, sim::Region region);
  LogicVec writtenValue(const Event& ev) const;
  void nbaWrite(const Event& ev);
  uint32_t spawnThread(uint32_t code, uint32_t pc);
  void runThread(uint32_t t);
  int runCode(Thread& th);  // the thread's compiled body (or step) until it stops (0) or the budget is spent (2)
  bool step(Thread& th, uint32_t tid);
  void wake(uint32_t tid);
  void endThread(uint32_t tid);
  Waiter& addWaiter(uint32_t tid, uint32_t expr, uint8_t edge);
  void registerWait(uint32_t tid, uint32_t eventControl);
  void assignLater(const Thread& th, const Instr& in);
  void registerCondWait(uint32_t tid, uint32_t cond);
  void notify(uint32_t obj, const Change& change, bool sweepToo = true);
  uint8_t edgesNow(uint32_t obj);
  void tellWaiters(uint32_t obj, uint8_t edges);
  void strengthChanged(uint32_t obj);
  void checkWaiter(uint32_t wid);
  void scheduleNba(std::span<const Thread::NbaPart> parts, const LogicVec& value, double real, uint64_t time);
  void execute(const Event& ev);
  bool readsNow(const Event& ev) const;
  bool isKept(uint32_t element) const;
  bool holdsKept(const Event& ev) const;
  void settleCells(const Event* own);
  uint64_t pickDelay(const uint32_t delay[3], uint8_t n, uint32_t scope, Bit from, Bit to, bool vectorRule,
                     const LogicVec* fromV, const LogicVec* toV);
  Bit gateValue(Gate& g);
  Bit inputOf(Gate& g, size_t i) {
    if (g.inputPlaces.empty()) g.inputPlaces.resize(g.inputs.size());
    return evalPlaced(g.inputs[i], g.inputPlaces[i]).bit(0);
  }
  const uint8_t* netBitStrength(uint32_t expr,
                                int64_t bit = 0);  // null: not a net's bit, or all its drivers are strong
  bool passStrength(uint32_t expr, const LogicVec& v, int64_t lo, Driver& dr);
  sim::SRange exprStrength(uint32_t expr);
  uint8_t mosStrength(const Gate& g, Bit out);
  void disableScope(uint32_t scope, uint32_t byThread);
  static constexpr double kOneTick =
      5e-324;  // as a delay: one simulation time unit, whatever the module's (`delay_mode_unit)
  uint64_t delayTicks(double amount, uint32_t scope) const;
  mutable std::array<double, 32>
      tenTo_{};  // the powers of ten that delayTicks has asked for: 0 for one that it has not
  double tenTo(int exponent) const {
    if (exponent < 0 || exponent >= static_cast<int>(tenTo_.size())) return std::pow(10.0, exponent);
    double& p = tenTo_[static_cast<size_t>(exponent)];
    return p != 0.0 ? p : p = std::pow(10.0, exponent);
  }
  uint64_t delayOf(uint32_t expr, uint32_t scope);
  uint64_t vecDelayTicks(LogicVec v, bool isSigned, uint32_t scope);  // a vector delay value in ticks (9.7.1)
  void delayThread(Thread& th, uint32_t tid, uint64_t ticks, uint32_t nextPc);
  void evalAssign(uint32_t id);
  void driveUnit(const ContAssign& a, Planes v);
  void driveAssign(uint32_t id, const LogicVec& v);
  void udpInputs(Gate& g);
  void evalGate(uint32_t id);
  void driveGate(uint32_t id, Bit v);
  void resolveNet(uint32_t obj, uint32_t elem);
  void resolveNet(uint32_t driver);
  void resolveNets(const std::vector<uint32_t>& changedDrivers);
  void resolveBits(uint32_t obj, uint32_t elem, uint32_t lo, uint32_t width);
  bool bitByBit(uint32_t obj, uint32_t elem) const;
  // Per object whose drivers have strengths: the drivers of each bit of each element (made when first needed).
  struct BitDriver {
    uint32_t driver = 0, bit = 0;
  };
  std::vector<uint32_t> bitDriversOf_;  // index in bitDrivers_ + 1, 0: none made
  std::vector<Rows<BitDriver>> bitDrivers_;
  const Rows<BitDriver>& bitDrivers(uint32_t obj);
  void runTimeError(uint32_t node, const std::string& what);
  LogicVec eventIndex(uint32_t expr);  // the element indices of @(arr[i]) of a named event array
  void runTimeWarning(uint32_t node, const std::string& what);
  // (Both are inline in kernel.cpp, which alone asks for them.)
  [[gnu::always_inline]] inline bool compiledValue(uint32_t expr, Planes& v);  // by the program's function, if any
  [[gnu::always_inline]] inline bool fastValue(uint32_t expr, Planes& v);      // ... or by its flat operations
  LogicVec evalNarrow(uint32_t expr);                                          // ... or by the tree
  Planes lowPlanes(uint32_t expr);                                             // the lowest 64 bits
  Value value(uint32_t expr);
  bool condition(uint32_t expr);
  std::unordered_map<uint64_t, std::vector<uint8_t>>
      netStrength;  // (obj, elem) -> per-bit strength of the resolved value

  // ---- display.cpp ----
  bool displayTask(const Instr& in);
  void strobe(const Event& ev);
  std::string_view displayText(const DisplayCall& c, const DisplayKind& k);
  void readCall(ShownCall& s, const DisplayCall& c, const DisplayKind& k);
  void readOperand(ShownCall& s, uint32_t x, uint32_t i);
  void evalOperands(const ShownCall& s, const Given& given, size_t base);
  void fillArguments(ShownCall& s, Given given, size_t base);
  void fillSeldom(ShownCall& s);
  std::unordered_map<uint64_t, ShownCall> shown_;  // by scope and argument list; an entry stays where it is
  std::vector<Value> shownValues_;                 // of the operands of the calls under way, up to shownTop_
  size_t shownTop_ = 0;
  TextBuffer shownText_;
  void startMonitor(const DisplayCall& c, bool file, uint32_t fd);
  bool monitorValues(MonitorState& m);
  void monitorTouched(uint32_t which, uint32_t serial);
  void showMonitor(MonitorState& m);
  void checkMonitors();
  uint32_t monitorSerial = 0;

  // ---- systf.cpp, files.cpp ----
  void execSysTask(const Instr& in, Thread* th);
  double scaledTime(uint32_t scope) const;  // $realtime in the scope's unit
  void flushFiles();
  void endRun(int32_t level, bool stop, uint32_t scope);  // $finish, $stop
  std::string stringArg(uint32_t expr);
  // The strings of the type string (Verilog-AMS 3.3): a variable holds a number, equal
  // strings have equal numbers, 0 is the empty one.
  uint32_t stringId(std::string_view text);
  const std::string& stringOf(uint32_t id) const {
    return id < stringTable.size() ? *stringTable[id] : *stringTable[0];
  }
  uint32_t stringIdOf(uint32_t expr);  // of an expression of type string (x: the empty one)
  std::unordered_map<std::string, uint32_t> stringNumbers{{std::string(), 0}};
  std::vector<const std::string*> stringTable{&stringNumbers.begin()->first};
  bool assignToArg(uint32_t expr, const Value& v);  // an output argument of a system task
  uint32_t fdArg(uint32_t expr);
  int32_t hiddenSeed = 0;                        // the seed of a `$random` with no argument
  std::vector<std::optional<int32_t>> ownSeeds;  // of the $arandom and $rdist_* calls with a constant seed, once drawn
  void readmem(const Instr& in, bool hex, bool fromStrings = false);
  // ---- Annex C (annexc.cpp) ----
  bool annexTask(const Instr& in);    // false: not one of its tasks
  Value countDrivers(const Expr& e);  // $countdrivers
  void showVariable(uint32_t obj, std::string& text);
  // $reset and vpi_control(vpiReset): the run ends and its host starts another one of the same
  // design (simulateDigital, runProgram); without one it cannot (`restartable` false).
  struct Reset {
    bool requested = false;
    int32_t count = 0, value = 0;  // $reset_count, $reset_value
    int32_t next = 0;              // $reset_value of the run after this one
  } reset;
  bool restartable = false;
  bool resetRun(int32_t stop, int32_t value, int32_t diagnostics, uint32_t scope);  // false: cannot
  void continueFrom(Kernel& old);  // the run after a reset: what outlives it
  // $save, $incsave, $restart (save.cpp).
  std::unique_ptr<std::string>
      restart;  // the state that $restart has read: the host starts a run that goes on from there
  uint32_t restartNode = 0;
  uint32_t goesOn =
      kNone32;             // the thread that called $save: in such a run it comes first, in the middle of its time step
  bool annotated = false;  // $sdf_annotate has changed the tables: a state has them, too
  uint64_t digest = 0;     // ... designDigest() before that
  uint64_t designDigest() const;
  void saveState(uint32_t node, const std::string& name);
  void restartFrom(uint32_t node, const std::string& name);
  void loadState();        // (start)
  bool stateFits() const;  // every number in what has been read is a place that there is
  void findPlaces();       // of the waiters, as registerWait does
  uint32_t interactiveScope =
      kNone32;  // $scope, vpi_control(vpiSetInteractiveScope); none: the first top-level module (C.10)
  uint32_t currentScope() const {
    return interactiveScope != kNone32 ? interactiveScope : topScopes.empty() ? 0 : topScopes[0];
  }
  Value fileFunction(const Expr& e);  // $fgetc ... $ferror

  // ---- dump.cpp ----
  struct DumpVar {  // the i-th is the variable i of `vcd`
    uint32_t obj = 0;
    uint64_t events = 0;  // an event's trigger count when it was last looked at
  };
  struct DumpState {
    std::string file = "dump.vcd";
    std::string fileText;  // the argument of $dumpfile as written
    bool requested = false, started = false, off = false;
    uint64_t time = 0, limit = 0;
    std::vector<std::pair<uint32_t, int64_t>> scopes;  // (scope, levels)
    std::vector<uint32_t> objs;
    std::vector<DumpVar> vars;
  } dump;
  // The end of every time step matters: something is written there, or a dump goes on later that shows what the kernels
  // pass over.
  bool dumping() const { return dump.requested && (!dump.started || !dump.off || plan.shows); }
  // ... or the thread that is all there is can see to it itself (skipAhead, quietWait, vd_dump).
  // Not of a design with delays, or that writes with `<= #d`: its kernels have the values before their time (settled.cpp,
  // cycleWaits).
  bool dumpsInPassing() const { return !dumping() || (dump.started && !plan.shows && !plan.delays.on && !cycle.delay); }
  VcdWriter vcd;
  // $dumpports (18.3): one extended VCD file per call.
  struct DumpPorts {
    std::string file;
    std::vector<uint32_t> scopes;
    struct Port {
      uint32_t obj, lo, width, scope, code;  // bits [lo, lo + width) of a port of module instance `scope`
      PortDir dir;
    };
    std::vector<Port> ports;
    std::unique_ptr<EvcdWriter> w = std::make_unique<EvcdWriter>();
    bool started = false, off = false;
    uint64_t limit = 0;
  };
  std::vector<DumpPorts> dumpPorts;
  uint64_t dumpPortsTime = 0;
  void dumpPortsTask(const Instr& in);
  void dumpPortsStart(DumpPorts& d);
  void dumpPortsValues(DumpPorts& d, bool unknown);
  char portState(const DumpPorts::Port& p, uint32_t bit, sim::SRange& all);
  void dumpPortsStep();
  void dumpTask(const Instr& in);
  std::vector<uint32_t> dumpSame() const;
  void dumpStart();
  void dumpStep();
  void dumpValues(bool all, bool resume = false);
  // Which variables of the dump have changed (dump_values.cpp). Sets of them have a bit for each, in blocks of 64.
  struct DumpWatch {
    std::vector<uint64_t> look;            // they have something to write: a scratch set
    std::vector<uint64_t> others;          // real, an event, or wider than 64 bits
    std::vector<VcdWriter::Place> stored;  // where the values of the rest are, in vals
    // While every component is in (CycleRun::hide):
    bool made = false, good = false;     // what follows is there; and `before` is of the last step
    uint32_t epoch = 0;                  // ... and of this CycleRun::epoch: the state changes with it
    std::vector<VcdWriter::Place> held;  // where the values are
    std::vector<uint64_t> always;        // no place is known: they are looked at in every step
    std::vector<uint64_t> apart;         // `others` and `always`
    std::vector<uint32_t> outside;       // they are in vals, not in the state
    struct View {                        // that has a net of the dump, or is needed for one: Kernel::view, made ready
      const vd_cycle_fn* run;            // by whether a memory has unknown words
      uint8_t* tile;
      const bool* unknown;
      uint32_t viewed;
    };
    std::vector<View> views;
    struct Run {  // words of the state that lie one behind the other
      const uint8_t* at;
      uint32_t first, words;  // `first`: in `before` and `parts`
    };
    std::vector<Run> runs;
    std::vector<uint64_t> before, changed;  // the words then; of a run, a bit for each that is another
    struct Part {
      uint32_t word;  // of the state
      uint32_t var;
      uint64_t mask;  // which bits of the word are its
    };
    Rows<Part> parts;  // by word
  } dumpWatch;
  void startDumpWatch();
  void writeDump(const std::vector<VcdWriter::Place>& places, const std::vector<uint64_t>& apart, bool all,
                 bool resume);
  void dumpOne(uint32_t var, bool all, bool resume);
  void lookAtAll(bool all);
  bool lookAtState();
  void compareState();
  CycleRun::Cell dumpPlace(uint32_t obj, bool& inState);
  void findDumpPlaces();
  static void addDumpParts(std::vector<DumpWatch::Part>& parts, uint64_t from, uint32_t width, uint32_t var);
  void makeDumpRuns(std::vector<DumpWatch::Part>& parts);
  void dumpSection(const char* keyword);
  // The variables that `$dumpvars` with these scopes, each with its levels below, and objects selects (18.1.2); `want`:
  // per scope.
  std::vector<uint8_t> dumpSelects(const std::vector<std::pair<uint32_t, int64_t>>& from,
                                   const std::vector<uint32_t>& objs) const;

  // Net delays (7.14): a net's resolved value reaches the net after its delay.
  struct NetDelayRt {
    uint32_t delay[3] = {kNone32, kNone32, kNone32};
    uint8_t n = 0;
    uint32_t scope = 0;
  };
  struct NetPending {
    uint64_t gen = 0;
    LogicVec target;
    bool active = false;
  };
  std::unordered_map<uint32_t, NetDelayRt> netDelays;
  std::unordered_map<uint64_t, NetPending> netPending;
  bool delayNetUpdate(uint32_t obj, uint32_t elem, const LogicVec& nv);
  // A trireg in charge storage: when it started storing (the decay is cancelled when a driver returns).
  struct DecayState {
    uint64_t gen = 0;
    bool storing = false;
  };
  std::unordered_map<uint64_t, DecayState> decays;
  void chargeState(uint32_t obj, uint32_t elem, bool storing);

  // ---- force.cpp ----
  std::vector<OverrideRt> overrides;
  std::vector<uint32_t> freeOverrides;
  uint32_t overrideSerial = 0;
  std::unordered_map<uint32_t, std::vector<uint32_t>>
      objOverrides;              // object -> its overrides, the newest last; none: no entry
  bool overrideWriting = false;  // the next writeBits or writeReal is an override's
  bool variableHeld(uint32_t obj, uint32_t elem) const;
  void startOverride(const Instr& in, bool force);
  void startOverride(OverrideRt ov);
  void endOverride(const Instr& in, bool force);
  void endOverride(uint32_t obj, uint32_t elem, int64_t lo, uint32_t width, bool force);
  uint32_t addOverride(OverrideRt ov, size_t at);
  bool cutOverrides(uint32_t obj, uint32_t elem, int64_t lo, uint32_t width, bool force);
  void scheduleOverride(uint32_t id, uint32_t serial);
  void applyOverride(uint32_t id, uint32_t serial);
  void applyNetForces(uint32_t obj, uint32_t elem, LogicVec& value);
  // The sweep (dig/plan.h) writes its nets, not their drivers. While a net is held the drivers are kept, as resolveNet
  // wants them.
  std::vector<uint8_t> driverSwept_;  // per driver; empty: not asked yet
  void keepDrivers(uint32_t obj);
  bool driveHeld(uint32_t driver, const LogicVec& value, uint32_t pos);
  std::vector<uint32_t> afterForce_;  // units of the sweep whose variable has the value of a force that has ended,
                                      // until they are evaluated (9.3.2)

  // ---- pla.cpp ----
  std::vector<PlaRt> plas;
  sim::QueueSet queues;
  void plaTask(const Instr& in);
  void plaEvaluate(PlaRt& p);
  void queueTask(const Instr& in);

  // ---- switch.cpp ----
  std::vector<SwitchRt> switches;
  std::vector<std::vector<uint32_t>> objSwitches;  // per object
  void switchControl(uint32_t id);
  void applySwitchState(uint32_t id, uint8_t state);
  void solveSwitchGroup(uint32_t obj, uint32_t elem);
  uint64_t switchSolves_ = 0;
  std::vector<sim::SRange> ownRanges(uint32_t obj, uint32_t elem);  // a net's bits from its own drivers and type

  // ---- specify.cpp, sdf.cpp ----
  std::vector<TimingCheckRt> timingChecks;
  std::vector<PathRt> paths;
  std::string endText;                                            // what $finish or $stop says about itself (17.4)
  bool negativeTiming = false;                                    // --negative-timing (15.5.1)
  std::unordered_map<uint32_t, std::vector<uint32_t>> portPaths;  // output port -> its paths
  struct PulseStyle {
    bool onDetect = false, showCancelled = false;  // 14.6.4
  };
  std::unordered_map<uint32_t, PulseStyle> pulseStyles;  // output port object -> its style
  static void spreadDelays(const std::vector<uint64_t>& v, uint64_t out[12]);
  // (constant expression, parameter) of the parameter reads in path delays: what an SDF
  // LABEL refreshes before the delays are evaluated again.
  std::vector<std::pair<uint32_t, uint32_t>> paramConsts;
  bool pathDelayValues(PathRt& p);  // p.delay from p.delayExprs, evaluated now
  void pathSourceChanged(uint32_t path);
  void activePaths(uint32_t port, std::vector<uint32_t>& active);
  bool pathDelay(const std::vector<uint32_t>& active, uint32_t bit, Bit from, Bit to, uint64_t& at, uint32_t& chosen,
                 uint64_t& delay);
  struct PathMove {  // the bits `mask` of a path-delayed output change to those of `value`
    LogicVec value, mask;
  };
  void evalPath(uint32_t assign, const LogicVec& v);
  void evalLoad(uint32_t assign, const LogicVec& v);
  LoadDelay& loadDelay(ContAssign& a, uint32_t src, uint32_t lo, uint32_t width);  // made if it is not there
  bool within(uint32_t scope, uint32_t outer) const {                              // `scope` is `outer` or lies in it
    for (; scope != kNone32 && scope != 0; scope = scopes[scope].parent)
      if (scope == outer) return true;
    return false;
  }
  template <class Choose>
  void sendDelayed(uint32_t assign, const LogicVec& v, PulseStyle style, Choose&& choose);
  void setPathLimits(PathRt& p, uint64_t reject, uint64_t error) {
    p.limits.assign(12, reject), p.limits.insert(p.limits.end(), 12, error);
  }
  void splitPath(uint32_t id);
  void negativeTimingDelays(size_t first, size_t last);
  void schedulePath(uint64_t time, uint32_t assign, uint64_t generation, const PathMove& m);
  PathMove pathMove(const Event& ev) const;
  void drivePath(const Event& ev);
  void drivePath(uint32_t assign, uint64_t generation, const PathMove& m);
  bool timingCondTrue(const TimingCond& c);
  void timingEvent(uint32_t id);
  void timingTransition(uint32_t id, bool data, Bit from, Bit to, bool cond);
  void armTimingTimer(uint32_t id);
  void timingTimer(uint32_t id, uint64_t gen);
  void timingViolation(uint32_t id);
  // A condition's text with its scalar constants in one form: 1'b1, 1'B1, 'b1 and 1 are the same (A.7.5.3).
  static std::string normalCondition(const std::string& text);
  void sdfAnnotate(const Instr& in);  // $sdf_annotate (clause 16)
  void annotate(const Instr& in);

  // ---- what the run asks of the syntax tree (Sim answers from the tree, a program from
  // what the compiler recorded) ----
  enum class Severity : uint8_t { Warning, Error };
  virtual void report(Severity s, uint32_t node, const std::string& what) = 0;  // a run-time diagnostic (node 0: none)
  virtual void reportNoProgress(uint32_t node) = 0;   // a time step that ran more than eventBudget statements
  virtual bool isStringLiteral(uint32_t node) = 0;    // a constant expression written as a string literal (17.1.1)
  virtual std::string nodeText(uint32_t node) = 0;    // an argument as written ($dumpfile)
  virtual std::string scopeText(uint32_t scope) = 0;  // the source of a scope ($list)
  // $printtimescale(name): the scope a hierarchical name names, and the name as printed.
  virtual bool printtimescaleName(uint32_t scope, uint32_t node, uint32_t& found, std::string& name) = 0;
  // A routine's body as instructions (Sim binds it on its first call during elaboration).
  virtual bool ensureCompiled(uint32_t routine, uint32_t node) = 0;

  // ---- the VPI (src/vpi; Sim implements these) ----
  uint32_t moduleOfScope(uint32_t s) const { return scopes[s].module == kNone32 ? s : scopes[s].module; }
  bool vpiOn = false;        // an application is loaded
  bool errorTaken = false;   // report(): a VPI application's cbError took the error
  bool vpiWatching = false;  // some value-change callback is registered
  virtual Value vpiCallFunction(uint32_t expr);
  virtual void vpiCallTask(const Instr& in);
  virtual void vpiChanged(uint32_t obj, uint32_t elem) { (void)obj, (void)elem; }  // elem: kNone32: any
  virtual void vpiBeginSlot() {}
  virtual bool vpiReadWrite() { return false; }  // true: callbacks ran (they may have scheduled events)
  virtual bool vpiSynch(bool) { return false; }  // cbNBASynch, or (true) cbAtEndOfSimTime: as vpiReadWrite
  virtual void vpiReadOnly() {}
  virtual bool vpiResetting() { return true; }  // a reset ends the run: cbStartOfReset
  virtual void vpiStopped() {}                  // $stop: cbEnterInteractive
  virtual void vpiExecute(const Event&) {}
  virtual void vpiStatement(uint32_t, uint32_t, uint32_t) {}
  virtual void vpiOverride(const Instr&) {
  }  // after a procedural assign/force/deassign/release (cbAssign, cbForce, ...)
  virtual void vpiDisabled(const Instr&) {}   // after a disable (cbDisable)
  virtual void vpiTchkViolation(uint32_t) {}  // a timing violation (cbTchkViolation)
  virtual void vpiStartOfSimulation() {}
  virtual void vpiEndOfSimulation() {}

  const struct TrialRun* seen = nullptr;  // the compiler's: what a trial run has shown (trial.h)
};

using elab::kSysTable;
using elab::kUserSys;
using elab::Sys;
using elab::sysFuncId;
using elab::sysTaskId;

// What unit u of the sweep drives: fn(object, element), the element kNone32 when any of them.
template <class Fn>
void Kernel::eachDriven(uint32_t u, Fn&& fn) const {
  const Plan::Unit& un = plan.units[u];
  if (!un.proc) {
    for (uint32_t d : assigns[un.id].drivers) fn(rep(drivers[d].obj), drivers[d].elem);
    return;
  }
  auto leaves = [&](auto&& self, uint32_t lval) -> void {
    const LVal& l = lvals[lval];
    if (l.op != LOp::Concat) return fn(rep(l.obj), kNone32);
    for (uint32_t i = 0; i < extra[l.a]; ++i) self(self, extra[l.a + 1 + i]);
  };
  for (const Instr& in : codes[processes[un.id].first].ins)
    if (in.op == SOp::Assign) leaves(leaves, in.a);
}

}  // namespace vams::dig
