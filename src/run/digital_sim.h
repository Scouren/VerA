// The digital reference simulator, internal header (see include/vams/run/digital.h).
//
// One object, `Sim`, holds the elaborated design and its run-time state. Everything is a
// flat array addressed by 32-bit ids: scopes, objects (nets and variables), parameters,
// expression nodes, lvalues, instructions. Elaboration and simulation share it because
// elaboration evaluates constant expressions (constant functions included) with the same
// evaluator that runs the design.
//
//   digital_elab.cpp     scopes, declarations, parameters, hierarchy, generate
//   digital_expr.cpp     binding names, sizing by 1364-2005 5.4 / 5.5, constant folding
//   digital_stmt.cpp     statements -> instructions; processes, continuous assignments, gates
//   digital_eval.cpp     evaluating expressions, writing lvalues, calling functions
//   digital_kernel.cpp   the stratified event queue (clause 11), threads, nets and drivers
//   digital_systf.cpp    system tasks and functions (clause 17)
//   digital_format.cpp   display formatting of four-state values (17.1.1)
#pragma once
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/ast/ast.h"
#include "vams/base/interner.h"
#include "vams/base/logic.h"
#include "vams/diag/diagnostic.h"
#include "vams/run/digital.h"
#include "vams/sim/logic_format.h"
#include "vams/sema/sema.h"

namespace vams::dig {

using TK = TokenKind;

// ---- the elaborated design ---------------------------------------------------------------------
enum class ObjKind : uint8_t { Net, Var, Real, Event };
enum class NetType : uint8_t { None, Wire, Tri, Tri0, Tri1, Wand, Triand, Wor, Trior, Trireg, Supply0, Supply1, Uwire };
enum class VarType : uint8_t { Reg, Integer, Time, Real, Realtime };
enum class PortDir : uint8_t { None, Input, Output, Inout };

struct Dim {
  int32_t left = 0, right = 0;
  uint32_t size() const { return static_cast<uint32_t>(left >= right ? left - right : right - left) + 1; }
  // Position of index `i` counted from `right`, or -1 when it is outside.
  int64_t offset(int64_t i) const {
    int64_t lo = std::min(left, right), hi = std::max(left, right);
    if (i < lo || i > hi) return -1;
    return left >= right ? i - right : right - i;
  }
};

// A net or a variable; an array of them when `dims` is not empty.
struct Object {
  Symbol name;
  uint32_t scope = 0;
  ObjKind kind = ObjKind::Var;
  NetType net = NetType::None;
  VarType var = VarType::Reg;
  PortDir dir = PortDir::None;
  bool isSigned = false;
  bool hasRange = false;     // declared with [msb:lsb] (a bit-select of a scalar is an error)
  bool isAuto = false;       // lives in the frame of an automatic task or function
  bool implicit = false;     // an implicitly declared net
  bool initialised = false;  // has a declaration assignment
  bool isPort = false;       // named in the module's port list (or in a port expression)
  bool portDecl = false;     // has its direction declaration
  bool typeDecl = false;     // has its net or variable type declaration
  bool ready = false;        // its storage holds an initial value
  Dim range;                 // the vector range; [0:0] for a scalar
  uint32_t width = 1;
  std::vector<Dim> dims;     // array dimensions
  uint32_t count = 1;        // number of elements
  uint32_t slot = 0;         // first value slot (vals or reals; frame-relative when isAuto)
  uint32_t routine = kNone32;   // the automatic routine whose frame holds it
  uint32_t node = 0;         // declaring syntax node
  uint32_t declTok = 0;
  uint8_t chargeStrength = 0;   // trireg: small / medium / large
  uint32_t delayNode = 0;    // net delay: the Delay node of its declaration
  uint32_t delayScope = 0;
  uint32_t alias = kNone32;  // an inout port collapsed onto the net it is connected to
};

struct PortInfo {            // one entry of a module's port list
  Symbol name;               // empty for an unnamed port expression
  uint32_t obj = kNone32;    // the port's object, when the port is a plain name
  uint32_t exprNode = 0;     // otherwise: the port expression (0 = none: `.name()` or a blank)
  uint32_t node = 0;
};

struct OverrideSet {         // the parameter overrides of one module instance
  uint32_t scope = 0;        // where the values are evaluated
  std::vector<uint32_t> ordered;
  std::vector<std::pair<Symbol, uint32_t>> named;
  std::vector<uint8_t> namedUsed;
  uint32_t nextOrdered = 0;
  uint32_t node = 0;
};

struct Param {
  Symbol name;
  uint32_t scope = 0;
  bool isLocal = false, isReal = false, isSigned = false, isString = false;
  bool hasRange = false, typed = false, resolved = false, specparam = false;
  Dim range;
  LogicVec value;
  double real = 0.0;
  uint32_t node = 0;   // the ParamDecl
  uint32_t group = 0;  // its ParamGroup
};

enum class ScopeKind : uint8_t { Module, GenBlock, Block, Fork, Task, Function, Root };
struct Entity {
  enum Kind : uint8_t { None, Object, Param, Scope, Function, Task, Genvar, GenvarValue } kind = None;
  uint32_t id = 0;
};
struct Scope {
  ScopeKind kind = ScopeKind::Module;
  Symbol name;
  uint32_t parent = kNone32;
  uint32_t module = kNone32;    // the enclosing module instance (itself for a module)
  uint32_t defNode = 0;         // the Module / Block / FunctionDecl ... node
  uint32_t routine = kNone32;   // the function or task this scope is, or is inside of
  bool automatic = false;
  int8_t timeUnit = 0, timePrec = 0;   // powers of ten, in seconds: `timescale 1ns/10ps -> -9, -11
  bool hasTimescale = false;
  std::unordered_map<uint32_t, Entity> names;   // Symbol -> entity
  std::vector<uint32_t> children;               // child scopes, in elaboration order
  std::string path;                             // hierarchical name
  Symbol moduleName;                            // for a module instance: the module's own name
  int64_t genvarValue = 0;                      // a generate-loop block: the value of its genvar
  Symbol genvarName;
  uint32_t arrayIndexBase = 0;                  // instance arrays: set when name carries [i]
};

// ---- expressions ----------------------------------------------------------------------------------
enum class EOp : uint8_t {
  Const,       // a = constant index
  RealConst,   // a = real constant index
  Read,        // a = object
  ReadElem,    // a = object; b = extra -> [n, index expr...]
  BitSel,      // a = base expr; b = index expr; c = extra -> [left, right] of the base's range
  PartSel,     // a = base expr; b = low bit offset (int32, may be negative)
  IdxPartSel,  // a = base expr; b = base index expr; c = extra -> [left, right, down]
  Concat,      // a = extra -> [n, parts...]
  Repl,        // a = count; b = Concat expr
  Neg, BitNot, LogNot, RedAnd, RedNand, RedOr, RedNor, RedXor, RedXnor,   // a = operand
  Add, Sub, Mul, Div, Mod, Pow, BitAnd, BitOr, BitXor, BitXnor,          // a, b
  LogAnd, LogOr, Lt, Le, Gt, Ge, Eq, Ne, CaseEq, CaseNe, Shl, Shr, AShl, AShr,
  Cond,        // a = condition; b = then; c = else
  Resize,      // a = operand: extended or truncated to `width` (sign-extended when the node is signed)
  ToReal,      // a = vector operand (its own signedness decides)
  ToVec,       // a = real operand, rounded
  Call,        // a = function; b = extra -> [n, argument expr...]
  SysCall,     // a = system function id; b = extra -> [n, argument expr or kNone32...]; c = syntax node
  Scope,       // a = scope id: only as an argument of a system task ($dumpvars(1, top.u))
  Empty,       // a blank argument of a system task
};
enum : uint8_t { EF_Signed = 1, EF_Real = 2, EF_String = 4, EF_Unsized = 8, EF_Lvalue = 16 };
struct Expr {
  EOp op = EOp::Const;
  uint8_t flags = 0;
  uint32_t width = 1;
  uint32_t a = 0, b = 0, c = 0;
  uint32_t node = 0;   // syntax node, for diagnostics
  bool isSigned() const { return flags & EF_Signed; }
  bool isReal() const { return flags & EF_Real; }
};

// ---- lvalues ---------------------------------------------------------------------------------------
enum class LOp : uint8_t { Whole, Elem, Bit, Part, IdxPart, Concat };
struct LVal {
  LOp op = LOp::Whole;
  uint32_t obj = 0;
  uint32_t width = 1;
  uint32_t index = kNone32;   // extra -> [n, element index expr...] for an array element (any op but Concat)
  uint32_t a = 0;             // Bit: index expr.  Part: low bit offset (int32).  IdxPart: base expr.  Concat: extra -> [n, lvals...]
  uint32_t b = 0;             // IdxPart: 1 = descending (-:)
  bool isReal = false;
  uint32_t node = 0;
};

// ---- statements as instructions --------------------------------------------------------------------
enum class SOp : uint8_t {
  Assign,       // a = lval; b = expr
  AssignNB,     // a = lval; b = expr; c = extra -> timing [kind, expr/event, count expr] or kNone32
  Eval,         // b = expr: push its value on the thread's temporaries (intra-assignment delay)
  AssignTemp,   // a = lval: pop a temporary and assign it
  Jump,         // a = target
  JumpIfNot,    // a = target; b = condition (x and z are false, 9.4)
  Case,         // a = selector expr; b = extra -> [n, (item expr, target)...]; c = default target; flags = 0 case, 1 casez, 2 casex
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
  Disable,      // a = scope
  ProcAssign,   // a = lval; b = expr        (procedural continuous assignment, 9.3.1)
  Deassign,     // a = lval
  Force,        // a = lval; b = expr        (9.3.2)
  Release,      // a = lval
  Error,        // a run-time error: a = message index
};
struct Instr {
  SOp op = SOp::Jump;
  uint8_t flags = 0;
  uint32_t a = 0, b = 0, c = 0;
  uint32_t node = 0;
  uint32_t scope = 0;   // the scope the statement is in (for %m, time units)
};
struct Code {
  std::vector<Instr> ins;
};

struct EventItem {
  uint32_t expr = 0;
  uint8_t edge = 0;   // 0 any change, 1 posedge, 2 negedge
};
struct EventControl {
  std::vector<EventItem> items;            // edge 4: fires whenever one of its objects changes (the implicit list @*)
  std::vector<std::vector<uint32_t>> deps; // per item: the objects whose change makes the item worth evaluating
};

enum class RoutineKind : uint8_t { Function, Task };
struct Routine {
  RoutineKind kind = RoutineKind::Function;
  Symbol name;
  uint32_t scope = 0;
  uint32_t node = 0;
  bool automatic = false;
  bool compiled = false, compiling = false;
  uint32_t code = kNone32;
  uint32_t result = kNone32;            // function: the object named like the function
  std::vector<uint32_t> ports;          // objects, in declaration order
  std::vector<PortDir> portDirs;
  uint32_t frameVals = 0, frameReals = 0;   // automatic: slots per frame
  std::vector<uint32_t> autoObjects;    // automatic: every object of the frame (initialised on entry)
};

// ---- structure: processes, continuous assignments, primitives ---------------------------------------
struct Driver {
  uint32_t obj = 0, elem = 0;
  int32_t lo = 0;                // low bit of the driven part
  uint32_t width = 1;
  LogicVec value;                // what this driver puts on its bits
  uint8_t str0 = 6, str1 = 6;    // drive strengths (strong = 6)
  std::vector<uint8_t> strength; // per bit, when the source carries strengths (gates, ports); else empty
};

struct ContAssign {
  uint32_t lval = 0;
  uint32_t expr = 0;
  uint32_t scope = 0;
  uint32_t node = 0;
  std::vector<uint32_t> drivers;      // one per leaf of the lvalue, msb part first
  uint32_t delay[3] = {kNone32, kNone32, kNone32};   // rise, fall, turn-off (exprs)
  uint8_t delays = 0;
  uint8_t str0 = 6, str1 = 6;
  bool pending = false;               // an evaluation is scheduled
  bool isReal = false;
  uint64_t generation = 0;            // cancels a scheduled update (inertial delay)
  LogicVec last;                      // the value last scheduled or driven
  bool hasLast = false;
  bool isPort = false;                // a port connection: passes strengths through
  uint32_t srcObj = kNone32;          // ... from this net
};

enum class GateKind : uint8_t {
  And, Nand, Or, Nor, Xor, Xnor, Buf, Not, Bufif0, Bufif1, Notif0, Notif1,
  Nmos, Pmos, Rnmos, Rpmos, Cmos, Rcmos, Tran, Rtran, Tranif0, Tranif1, Rtranif0, Rtranif1, Pullup, Pulldown, Udp
};
struct Gate {
  GateKind kind = GateKind::And;
  uint32_t scope = 0;
  uint32_t node = 0;
  std::vector<uint32_t> outputs;   // lvals (drivers are made for them)
  std::vector<uint32_t> outDrivers;
  std::vector<uint32_t> inputs;    // exprs
  uint32_t delay[3] = {kNone32, kNone32, kNone32};
  uint8_t delays = 0;
  uint8_t str0 = 6, str1 = 6;
  uint32_t udp = kNone32;
  bool pending = false;
  uint64_t generation = 0;
  Bit state = Bit::X;              // sequential UDP: current state; any gate: last scheduled output
  std::vector<Bit> lastInputs;     // UDP: previous input values (edge detection)
  bool hasLast = false;
  Symbol name;
};

struct UdpRow {
  std::vector<uint8_t> in;   // per input: a level char (0 1 x ? b) or an edge encoded as 0x80 | from<<3 | to (levels as indices)
  char state = '?';          // sequential: current state
  char out = 'x';            // 0 1 x -
};
struct Udp {
  Symbol name;
  uint32_t node = 0;
  bool sequential = false;
  uint32_t inputs = 0;
  Bit initial = Bit::X;
  std::vector<UdpRow> rows;
  std::vector<Symbol> portNames;
};

// ---- run time ------------------------------------------------------------------------------------------
struct Value {   // what an expression evaluates to
  LogicVec v;
  double r = 0.0;
  bool isReal = false;
};

struct Frame {   // the storage of one activation of an automatic task or function
  uint32_t routine = 0;
  std::vector<LogicVec> vals;
  std::vector<double> reals;
};

struct ScopeEntry {
  uint32_t scope = 0;
  uint32_t exit = 0;        // pc where a disable of the scope continues
  uint32_t callDepth = 0, loopDepth = 0, tempDepth = 0, frameDepth = 0;
  uint32_t code = 0;
  bool inherited = false;   // entered by the thread that forked this one
  bool isCall = false;      // the scope of a task activation: leaving it is a return
};
struct CallEntry {
  uint32_t code = 0, pc = 0;
  uint32_t outputs = kNone32;   // extra -> the copy-out list of the CallTask
  uint32_t routine = 0;
  bool pushedFrame = false;
};

enum class ThreadState : uint8_t { Ready, Waiting, Done };
struct Thread {
  uint32_t code = 0, pc = 0;
  ThreadState state = ThreadState::Ready;
  uint64_t gen = 0;                 // bumps on every wake-up: stale wake-ups are ignored
  uint32_t parent = kNone32;        // the thread waiting at the join
  uint32_t joinCount = 0;           // children still running
  uint32_t joinTarget = 0;
  bool waitingJoin = false;
  bool detached = false;            // a non-blocking assignment waiting for its event control
  std::vector<CallEntry> calls;
  std::vector<ScopeEntry> scopes;
  std::vector<int64_t> loops;
  std::vector<Value> temps;
  std::vector<std::shared_ptr<Frame>> frames;
  std::vector<uint32_t> waiters;    // registrations to drop on wake-up
  uint32_t homeScope = 0;
  bool alwaysLoop = false;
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

struct Waiter {
  uint32_t thread = kNone32;
  uint64_t gen = 0;
  uint32_t expr = 0;
  uint8_t edge = 0;       // 0 any, 1 pos, 2 neg, 3 level (wait): true when the condition holds
  bool live = false;
  bool isReal = false;
  uint32_t serial = 0;
  LogicVec last;
  double lastReal = 0.0;
  std::vector<std::shared_ptr<Frame>> frames;   // the frames the expression reads (automatic variables)
};

struct Watch {   // who to tell when an object changes
  enum Kind : uint8_t { Waiter, Assign, Gate, Monitor } kind;
  uint32_t id;
  uint32_t serial = 0;   // Waiter: the registration it belongs to (a slot is reused)
};

struct Event {
  enum Kind : uint8_t {
    Resume,       // a = thread; gen
    EvalAssign,   // a = continuous assignment
    EvalGate,     // a = gate
    DriveAssign,  // a = continuous assignment; gen; value
    DriveGate,    // a = gate; gen; value (per-bit strengths in the low byte for 1-bit outputs)
    Nba,          // lval resolved: obj, elem, lo, width; value
    NbaReal,
    Strobe,       // a = system task id; b = extra -> its arguments; lo = scope; width = syntax node
    Finish,
  } kind = Resume;
  uint32_t a = 0, b = 0;
  int64_t lo = 0;
  uint32_t width = 0;
  uint64_t gen = 0;
  LogicVec value;
  double real = 0.0;
  std::shared_ptr<Frame> frame;   // NBA to an automatic variable is illegal; kept for symmetry (unused)
};

struct TimeSlot {
  std::deque<Event> active, inactive, nba, postponed;
};

struct MonitorState {
  bool active = false, enabled = true;
  uint32_t sysTask = 0;
  uint32_t args = kNone32;     // extra -> [n, exprs...]
  uint32_t firstArg = 0;       // 1 when the first argument is the file descriptor ($fmonitor)
  uint32_t fd = 1;
  uint32_t scope = 0;
  uint32_t node = 0;
  std::vector<Value> last;
  bool first = true;
  std::vector<std::shared_ptr<Frame>> frames;
};

struct FileState {
  uint32_t id = 0;       // the descriptor: an mcd bit (1 << n) or 0x8000'0000 | n
  FILE* f = nullptr;
  std::string name;
  bool isMcd = false;
  bool eof = false;
};

struct Sim {
  Sim(const Ast& a, const TokenStream& t, const SourceManager& s, StringInterner& st, const TokenValues& tv, const DigitalRunOptions& o, DiagSink& d,
      std::string& output)
      : ast(a), ts(t), sm(s), strings(st), values(tv), options(o), diags(d), out(output) {}

  const Ast& ast;
  const TokenStream& ts;
  const SourceManager& sm;
  StringInterner& strings;
  const TokenValues& values;
  const DigitalRunOptions& options;
  DiagSink& diags;
  std::string& out;

  // ---- design ----
  std::vector<Scope> scopes;
  std::vector<Object> objects;
  std::vector<Param> params;
  std::vector<Routine> routines;
  std::vector<Expr> exprs;
  std::vector<uint32_t> extra;
  std::vector<LogicVec> consts;
  std::vector<double> realConsts;
  std::vector<LVal> lvals;
  std::vector<Code> codes;
  std::vector<EventControl> eventControls;
  std::vector<ContAssign> assigns;
  std::vector<Driver> drivers;
  std::vector<Gate> gates;
  std::vector<Udp> udps;
  std::vector<std::string> messages;
  std::unordered_map<uint32_t, uint32_t> moduleDefs;   // Symbol -> Module node
  std::unordered_map<uint32_t, uint32_t> udpDefs;      // Symbol -> index in udps
  std::vector<uint32_t> topScopes;
  int8_t precision = 0;        // the simulation time step, a power of ten (seconds)
  bool anyTimescale = false;
  std::unordered_map<uint32_t, std::vector<PortInfo>> modulePorts;   // module scope -> its ports, in order
  std::unordered_map<uint32_t, OverrideSet> overrideSets;            // module scope -> overrides given by its instance
  std::vector<int64_t> genvarVals;                                   // genvar id -> value while its loop is evaluated
  std::vector<uint8_t> genvarLive;
  std::unordered_map<uint32_t, uint32_t> genblkCounter;              // scope -> generate constructs seen (12.4.3 numbering)

  // ---- state ----
  std::vector<LogicVec> vals;
  std::vector<double> reals;
  std::vector<std::vector<Watch>> watchers;            // per object
  std::vector<std::vector<uint32_t>> objDrivers;       // per object: drivers
  std::vector<Waiter> waiters;
  std::vector<uint32_t> freeWaiters;
  std::deque<Thread> threads;                           // a deque: references stay valid when a fork adds threads
  std::vector<uint32_t> freeThreads;
  uint32_t waiterSerial = 0;
  bool monitorDirty = false;
  std::map<uint64_t, TimeSlot> queue;
  uint64_t now = 0;
  TimeSlot* current = nullptr;
  bool finished = false;
  int exitCode = 0;
  uint64_t stepBudget = 0;
  uint32_t curThread = kNone32;
  std::vector<std::shared_ptr<Frame>>* curFrames = nullptr;   // the frames expressions are evaluated against
  uint32_t curScope = 0;                                       // the scope of the executing statement
  MonitorState monitor;
  std::vector<MonitorState> fmonitors;
  std::vector<FileState> files;
  uint64_t randomSeed = 0;
  int32_t timeFormatUnit = 127;   // $timeformat: 127 = not set
  int32_t timeFormatPrecision = 0;
  std::string timeFormatSuffix;
  int32_t timeFormatWidth = 20;
  uint32_t callDepth = 0;
  bool elaborating = true;

  // ---- helpers ----
  std::string_view tokText(uint32_t tok) const { return tokenText(ts, sm, tok); }
  Symbol tokSym(uint32_t tok) const { return Symbol(values.value[tok]); }
  std::string_view symText(Symbol s) const { return strings.str(s); }
  DiagSpan span(uint32_t node) const { return tokenSpan(ast, NodeId(node)); }
  NodeKind kind(uint32_t node) const { return ast.kind(NodeId(node)); }
  uint32_t unwrap(uint32_t node) const {
    while (ast.kind(NodeId(node)) == NodeKind::Attributed) node = ast.rhs(NodeId(node));
    return node;
  }
  TK tokKind(uint32_t tok) const { return ts.kind(tok); }

  uint32_t addExpr(const Expr& e) {
    exprs.push_back(e);
    return static_cast<uint32_t>(exprs.size() - 1);
  }
  uint32_t addConst(LogicVec v, bool isSigned, uint32_t node, uint8_t moreFlags = 0) {
    Expr e;
    e.op = EOp::Const;
    e.width = v.width();
    e.flags = static_cast<uint8_t>((isSigned ? EF_Signed : 0) | moreFlags);
    e.a = static_cast<uint32_t>(consts.size());
    e.node = node;
    consts.push_back(std::move(v));
    return addExpr(e);
  }
  uint32_t addRealConst(double r, uint32_t node) {
    Expr e;
    e.op = EOp::RealConst;
    e.width = 64;
    e.flags = EF_Real | EF_Signed;
    e.a = static_cast<uint32_t>(realConsts.size());
    e.node = node;
    realConsts.push_back(r);
    return addExpr(e);
  }
  uint32_t addExtra(const std::vector<uint32_t>& list) {   // [n, items...]
    uint32_t at = static_cast<uint32_t>(extra.size());
    extra.push_back(static_cast<uint32_t>(list.size()));
    extra.insert(extra.end(), list.begin(), list.end());
    return at;
  }

  // ---- digital_elab.cpp ----
  // Diagnostics go through sink(): a probing evaluation (is this name a constant index?)
  // reports into a scratch sink that is thrown away.
  DiagSink quietSink;
  uint32_t quiet = 0;
  DiagSink& sink() { return quiet ? quietSink : diags; }
  DiagSink::Builder err(DiagId id, uint32_t node) { return sink().report(id, span(node)); }
  DiagSink::Builder errTok(DiagId id, uint32_t tok) { return sink().report(id, DiagSpan::token(tok)); }
  bool elaborate();
  void collectDefinitions();
  uint32_t newScope(ScopeKind kind, Symbol name, uint32_t parent, uint32_t defNode);
  uint32_t instantiateModule(uint32_t moduleNode, Symbol instName, uint32_t parent, uint32_t instNode, uint32_t overrides, uint32_t overrideScope);
  void elabModuleItems(uint32_t scope, std::span<const uint32_t> items, bool inGenerate);
  void elabItem(uint32_t scope, uint32_t node, bool inGenerate);
  void declarePorts(uint32_t scope, uint32_t moduleNode);
  void declareData(uint32_t scope, uint32_t node, bool ansiPort = false);
  uint32_t declareObject(uint32_t scope, uint32_t nameTok, Object proto, bool typeGiven, bool portDecl, bool ansiPort);
  void initObject(Object& o);
  void predeclareBlocks(uint32_t scope, uint32_t stmt);
  void registerDefparams(uint32_t scope, std::span<const uint32_t> items);
  std::string pathText(uint32_t scope, uint32_t node);   // a hierarchical name as text, constant indices evaluated
  struct PathComp {
    bool isIndex;
    uint32_t tok;    // name token
    uint32_t node;   // index expression
  };
  void flattenPath(uint32_t node, std::vector<PathComp>& out) const;
  Entity resolvePath(uint32_t scope, const std::vector<PathComp>& comps, size_t& used, uint32_t* foundScope);
  Entity lookupLexical(uint32_t scope, Symbol name, uint32_t* foundScope) const;
  uint32_t implicitNet(uint32_t scope, uint32_t nameTok);
  void strengthOf(uint32_t strengthNode, uint8_t& s0, uint8_t& s1) const;   // (strong0, weak1) -> 6, 3
  void declareParams(uint32_t scope, uint32_t group, bool inPortList);
  void declareRoutine(uint32_t scope, uint32_t node, RoutineKind kind);
  void elabInstance(uint32_t scope, uint32_t node);
  void elabGenerate(uint32_t scope, uint32_t node);
  uint32_t elabGenBlock(uint32_t scope, uint32_t node, Symbol name, bool makeScope);
  bool declare(uint32_t scope, Symbol name, Entity e, uint32_t tok, const char* what);
  Entity lookup(uint32_t scope, Symbol name, uint32_t* foundScope = nullptr) const;
  Entity lookupHier(uint32_t scope, uint32_t node, uint32_t* foundScope = nullptr, bool quiet = false);   // Ident | Member | Index chain
  std::string scopePath(uint32_t scope) const { return scopes[scope].path; }
  bool evalRange(uint32_t scope, uint32_t rangeNode, Dim& out);
  void allocStorage(Object& o);
  void applyTimescale(uint32_t scope, uint32_t moduleNode);

  struct Pending {   // behaviour bound after every declaration of the design is known
    uint32_t scope, node;
    uint8_t what;    // 0 item, 1 port connections of an instance, 2 net declaration assignments
    uint32_t aux = 0, aux2 = 0;
  };
  std::vector<Pending> pending;
  void bindBehaviour();
  struct DefparamRec {
    uint32_t scope, node;
  };
  std::vector<DefparamRec> defparams;
  std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> paramOverrides;   // full name -> (scope, value node) from defparam
  std::vector<uint32_t> instanceStack;                                             // module nodes being instantiated (recursion check)

  // ---- digital_expr.cpp ----
  // Binds and sizes an expression. `ctxWidth` 0: self-determined.
  uint32_t bindExpr(uint32_t scope, uint32_t node, uint32_t ctxWidth = 0, bool constant = false);
  uint32_t bindSelf(uint32_t scope, uint32_t node, bool constant);          // names resolved, self-determined widths
  uint32_t fixWidth(uint32_t expr, uint32_t width, bool isSigned);          // propagate a context (5.4.1)
  uint32_t toRealExpr(uint32_t expr);
  uint32_t toVecExpr(uint32_t expr, uint32_t width, bool isSigned);
  uint32_t bindAssignRhs(uint32_t scope, uint32_t node, uint32_t lhsWidth, bool lhsReal);   // right-hand side in an assignment context
  uint32_t bindCondition(uint32_t scope, uint32_t node);
  uint32_t bindLval(uint32_t scope, uint32_t node, bool net, bool procedural);
  // A constant expression's value; optionally whether the expression is signed and whether it is a string.
  bool constValue(uint32_t scope, uint32_t node, Value& out, bool quietly = false, bool* isSigned = nullptr, bool* isString = nullptr);
  bool constInt(uint32_t scope, uint32_t node, int64_t& out, const char* what);
  bool isConstExpr(uint32_t expr) const;
  uint32_t literal(uint32_t node);
  uint32_t bindCall(uint32_t scope, uint32_t node, bool constant);
  uint32_t bindSysCall(uint32_t scope, uint32_t node, bool constant);
  uint32_t bindName(uint32_t scope, uint32_t node, bool constant);
  uint32_t errorExpr(uint32_t node) { return addConst(LogicVec::filled(1, Bit::X), false, node); }
  uint32_t finish(uint32_t expr) { return fixWidth(expr, exprs[expr].width, exprs[expr].isSigned()); }   // a self-determined operand
  uint32_t selectOf(uint32_t scope, uint32_t base, Dim range, bool hasRange, const std::vector<PathComp>& comps, size_t from, uint32_t rangeNode, uint32_t node,
                    std::string_view name, bool constant);
  bool implicitNetsAllowed = false;   // an undeclared name becomes a scalar net (4.5): port connections, assign targets, gate terminals
  bool sysTaskArgs = false;           // binding the arguments of a system task: scopes and whole arrays may appear
  void collectReads(uint32_t expr, std::vector<uint32_t>& objs) const;
  void collectLvalReads(uint32_t lval, std::vector<uint32_t>& objs) const;
  bool constantContext = false;
  void ensureParam(uint32_t paramId);
  void resolveParam(uint32_t paramId);

  // ---- digital_stmt.cpp ----
  void bindItem(uint32_t scope, uint32_t node);
  void compileProcess(uint32_t scope, uint32_t node);
  void compileStmt(uint32_t scope, uint32_t node, Code& code);
  uint32_t compileEventControl(uint32_t scope, uint32_t node, uint32_t stmtForStar);
  void compileRoutine(uint32_t routineId);
  void bindContAssign(uint32_t scope, uint32_t node, uint32_t strengthNode, uint32_t delayNode);
  void makeContAssign(uint32_t scope, uint32_t lval, uint32_t expr, uint32_t node, uint8_t s0 = 6, uint8_t s1 = 6);
  void bindGate(uint32_t scope, uint32_t node);
  void bindPortConnections(uint32_t parentScope, uint32_t childScope, uint32_t bodyNode);
  void bindUdpInstance(uint32_t scope, uint32_t instNode, uint32_t bodyNode, uint32_t udpIndex);
  uint32_t makeDrivers(uint32_t lval, std::vector<uint32_t>& out, uint8_t s0, uint8_t s1);
  uint32_t blockScope(uint32_t scope, uint32_t node, ScopeKind kind);
  void declareBlockItems(uint32_t scope, uint32_t node);
  void collectStmtReads(uint32_t scope, uint32_t node, std::vector<uint32_t>& objs);
  std::unordered_map<uint64_t, uint32_t> blockScopes;   // (parent scope, node) -> scope
  std::vector<std::pair<uint32_t, uint32_t>> processes; // (code, scope) of initial/always, in order
  std::vector<uint8_t> processIsAlways;
  uint32_t currentRoutine = kNone32;                    // the routine whose body is being compiled
  bool inFunction = false;                              // ... and it is a function: no timing controls (10.4.4)
  uint32_t emit(Code& code, SOp op, uint32_t scope, uint32_t node, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint8_t flags = 0) {
    Instr in;
    in.op = op, in.a = a, in.b = b, in.c = c, in.flags = flags, in.node = node, in.scope = scope;
    code.ins.push_back(in);
    return static_cast<uint32_t>(code.ins.size() - 1);
  }
  uint32_t rep(uint32_t obj) const {   // the net an aliased port stands for
    while (objects[obj].alias != kNone32) obj = objects[obj].alias;
    return obj;
  }
  void watch(uint32_t obj, Watch w) {
    obj = rep(obj);
    if (watchers.size() <= obj) watchers.resize(objects.size());
    watchers[obj].push_back(w);
  }
  void aliasNets(uint32_t from, uint32_t to);
  void compileCall(uint32_t scope, uint32_t node, Code& code);
  void compileAssign(uint32_t scope, uint32_t node, Code& code);
  void compileBlock(uint32_t scope, uint32_t node, Code& code);
  void compileCase(uint32_t scope, uint32_t node, Code& code);
  bool timingAllowed(uint32_t node, const char* what);
  uint32_t delayExprs(uint32_t scope, uint32_t delayNode, uint32_t out[3]);
  uint32_t readExpr(uint32_t obj, uint32_t node);

  // ---- digital_eval.cpp ----
  Value eval(uint32_t expr);
  LogicVec evalVec(uint32_t expr);
  double evalReal(uint32_t expr);
  Bit evalCond(uint32_t expr);
  bool evalInt(uint32_t expr, int64_t& out);   // false when x/z
  LogicVec& objVal(const Object& o, uint32_t elem);
  double& objReal(const Object& o, uint32_t elem);
  bool elemIndex(const Object& o, uint32_t indexList, uint32_t& elem);   // false: out of range or x
  void assign(uint32_t lval, const Value& v);
  void writeBits(uint32_t obj, uint32_t elem, int64_t lo, const LogicVec& v, bool procedural);
  void writeReal(uint32_t obj, uint32_t elem, double r);
  void changed(uint32_t obj);
  Value callFunction(uint32_t routine, uint32_t argList, uint32_t node);
  bool runFunctionBody(uint32_t codeId);
  struct ResolvedLval {
    uint32_t obj, elem;
    int64_t lo;
    uint32_t width;
    bool valid, isReal;
  };
  void resolveLval(uint32_t lval, std::vector<ResolvedLval>& out);
  Value evalSysCall(const Expr& e);

  // ---- digital_kernel.cpp ----
  int run();
  void schedule(uint64_t time, Event ev, int region = 0);   // 0 active, 1 inactive, 2 nba, 3 postponed
  uint32_t spawnThread(uint32_t code, uint32_t pc, uint32_t scope);
  void runThread(uint32_t t);
  bool step(Thread& th, uint32_t tid);
  void wake(uint32_t tid);
  void endThread(uint32_t tid);
  void registerWait(uint32_t tid, uint32_t eventControl);
  void registerCondWait(uint32_t tid, uint32_t cond);
  void notify(uint32_t obj);
  void checkWaiter(uint32_t wid);
  void scheduleNba(const std::vector<Thread::NbaPart>& parts, const LogicVec& value, double real, uint64_t time);
  void execute(Event& ev);
  void strobe(const Event& ev);
  uint64_t pickDelay(const uint32_t delay[3], uint8_t n, uint32_t scope, Bit from, Bit to, bool vectorRule, const LogicVec* fromV, const LogicVec* toV);
  Bit gateValue(const Gate& g);
  void disableScope(uint32_t scope, uint32_t byThread);
  uint64_t delayTicks(double amount, uint32_t scope) const;
  uint64_t delayOf(uint32_t expr, uint32_t scope);
  void evalAssign(uint32_t id);
  void driveAssign(uint32_t id, const LogicVec& v);
  void evalGate(uint32_t id);
  void driveGate(uint32_t id, Bit v);
  void resolveNet(uint32_t obj, uint32_t elem);
  void runTimeError(uint32_t node, const std::string& what);
  void runTimeWarning(uint32_t node, const std::string& what);
  std::unordered_map<uint64_t, std::vector<uint8_t>> netStrength;   // (obj, elem) -> per-bit strength of the resolved value
  uint64_t statements = 0;

  // ---- digital_systf.cpp ----
  uint32_t sysTaskId(std::string_view name) const;
  uint32_t sysFuncId(std::string_view name) const;
  void execSysTask(const Instr& in, Thread* th);
  // The text the display-family task `sysId` prints for the arguments from `first` on.
  std::string formatArgs(uint32_t sysId, uint32_t argList, size_t first, uint32_t scope, uint32_t node, bool sformat = false);
  double scaledTime(uint32_t scope) const;            // $realtime in the scope's unit
  void display(uint32_t fd, const std::string& text);
  void flushFiles();
  void checkMonitors();
  bool monitorDue(MonitorState& m, std::string& text);
  std::string stringArg(uint32_t expr);
  std::string unescape(std::string_view literal) const;
  bool assignToArg(uint32_t expr, const Value& v);    // an output argument of a system task
  uint32_t fdArg(uint32_t expr);
  FileState* fileOf(uint32_t fd);
  int32_t hiddenSeed = 0;                             // the seed of a `$random` with no argument
  uint32_t nextMcd = 1, nextFd = 3;
};

// Tables of the system tasks and functions (digital_systf.cpp).
struct SysInfo {
  std::string_view name;
  bool isFunction;
  uint32_t width;       // function result width (0: depends on the arguments)
  uint8_t flags;        // EF_Signed, EF_Real
};
extern const SysInfo kSysTable[];
extern const size_t kNumSys;

}  // namespace vams::dig
