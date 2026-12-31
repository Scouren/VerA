// The elaborated design as RTLIL: one Module per module and distinct parameter set.
//
// Processes are executed symbolically, statement by statement as IEEE 1364-2005 says, on
// signals instead of values: after `if`, `case`, a loop or a `disable` a variable holds a
// multiplexer of what the ways through left in it. What is written is finished cells
// ($dff, $adff, $dlatch, $memwr, ...), not RTLIL processes (docs/rtlil.md says why).
//
//   design.cpp   which modules there are, their names, the driver of `--emit=rtlil`
//   module.cpp      one module: its declarations and items, the order of the work
//   instances.cpp   module instances, ports, names two objects would share
//   nets.cpp        what drives a net, and the value of several drivers
//   primitives.cpp  gates, switches, user-defined primitives
//   process.cpp     `always` and `initial`: latches, registers, clocks and resets, write ports
//   stmt.cpp        statements: branches, loops, tasks, $readmem
//   expr.cpp        bound expressions (elab/design.h) to signals, assignment targets
//   write.cpp       what is live, and the text
//   net.*           signals and cells: folding, sharing, cofactors, values with holes
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../run/digital_sim.h"
#include "net.h"

namespace vams::rtlil {

using elab::Decl;
using elab::Dim;
using elab::EOp;
using elab::Expr;
using elab::NetType;
using elab::ObjKind;
using elab::PortDir;
using TK = TokenKind;

inline constexpr uint8_t kStrong = 6, kPull = 5;  // drive strengths (Table 7-7)
inline bool isWiredLogic(NetType t) {
  return t == NetType::Wand || t == NetType::Triand || t == NetType::Wor || t == NetType::Trior;
}

// The simulator's elaborator (every compile-time check of `vamsc --run`), which accepts
// instances of modules nobody defines: they become black-box cells.
struct SynthSim : dig::Sim {
  using dig::Sim::Sim;
  std::vector<std::pair<uint32_t, uint32_t>> unknown;  // (scope, Instance)
  bool externalInstance(uint32_t scope, uint32_t node) override {
    unknown.emplace_back(scope, node);
    const uint32_t body = ast.rhs(NodeId(node));
    auto connections = [&](uint32_t b) {
      for (uint32_t c : ast.list(NodeId(b)))
        if (const uint32_t e = kind(c) == NodeKind::PortConn ? ast.lhs(NodeId(c)) : c;
            e != 0 && kind(e) != NodeKind::Range)
          alsoImplicit.emplace_back(scope, e);
    };
    if (kind(body) != NodeKind::InstanceBodies)
      connections(body);
    else
      for (uint32_t b : ast.list(NodeId(body))) connections(b);
    return true;
  }
};

// ---- a design's modules -----------------------------------------------------------------------
struct ModuleInfo {
  uint32_t scope = 0;      // the instance it is written from
  std::string name;        // as RTLIL writes it: `\m`, `$paramod\m\W=...`
  std::string sourceName;  // `\m`, when `name` is another
  bool blackbox = false, top = false;
  std::vector<uint8_t> portMayZ;  // per port: something inside may leave it undriven
};

void quoted(std::string& out, std::string_view s);  // appends s as RTLIL writes a string

struct DesignGen {
  explicit DesignGen(SynthSim& s) : sim(s) {}
  SynthSim& sim;
  std::vector<ModuleInfo> modules;
  std::vector<uint32_t> moduleOf;            // module instance scope -> index into modules
  std::vector<uint32_t> itemsAt, items;      // per module scope: Design::items of it and its generate blocks
  std::vector<uint32_t> objectsAt, objects;  // per module scope: its declarations, those of routines excluded
  std::vector<uint32_t> paramsAt, params;    // per scope
  std::unordered_map<uint32_t, std::vector<uint32_t>> attributes;  // syntax node -> its Attributes nodes
  std::vector<std::vector<uint32_t>> routineObjects;               // per routine: the declarations inside it
  std::unordered_map<uint32_t, std::vector<uint32_t>> unknown;     // module scope -> indices into sim.unknown

  bool run(std::string& out);
  uint32_t moduleScope(uint32_t scope) const {
    return sim.scopes[scope].kind == elab::ScopeKind::Module ? scope : sim.scopes[scope].module;
  }
  bool hasAttribute(uint32_t node, std::string_view name) const;
  const std::string& source(uint32_t node);  // `"file.v:12.3-12.20"`, as it is written (quoted)
  uint32_t counter = 0;                      // of the names of cells
  // The state of a process by declaration (ModuleGen::cur): one table for all modules, left
  // empty by each process.
  std::vector<Sig> cur;
  std::vector<uint32_t> stampOf, slotOf;
  uint32_t stamp = 0;
  void parameterValue(const elab::Param& p, std::string& out) const;  // as Yosys puts it into a derived name

 private:
  void index();
  void name(uint32_t scope);
  std::unordered_map<std::string, uint32_t> known_;  // definition, parameters, modules below -> module
  std::unordered_set<std::string> names_;
  std::unordered_map<uint32_t, std::string> sources_;
};

// ---- one module -------------------------------------------------------------------------------
class ModuleGen {
 public:
  ModuleGen(DesignGen& d, uint32_t module)
      : D(d),
        sim(d.sim),
        self(module),
        M(d.modules[module].scope),
        cur(d.cur),
        stampOf(d.stampOf),
        slotOf(d.slotOf),
        stamp(d.stamp) {}
  void run(std::string& out);

 private:
  DesignGen& D;
  SynthSim& sim;
  uint32_t self;  // index into D.modules
  uint32_t M;     // the instance's scope
  Net net;

  // ---- declarations ----
  struct Obj {
    uint32_t home = kNone32;        // its first wire: one per element
    bool memory = false;            // an array kept as a memory
    bool written = false;           // assigned by a clocked process
    uint32_t blockingIn = kNone32;  // the clocked process that assigns it with `=`
    bool raceReported = false;
    bool omitted = false;           // nothing reads it: not written
    std::vector<uint32_t> drivers;  // indices into drivers_
  };
  std::unordered_map<uint32_t, uint32_t> objIndex;
  std::vector<Obj> objs;
  std::unordered_set<uint32_t> forceRegs;  // arrays that have to be registers: found out while building
  bool restart = false;
  Obj& ob(uint32_t obj);
  const Decl& decl(uint32_t obj) const { return sim.objects[obj]; }
  bool isLocal(uint32_t obj) const { return sim.scopes[decl(obj).scope].routine != kNone32; }
  uint32_t totalWidth(uint32_t obj) const { return decl(obj).width * decl(obj).count; }
  Sig home(uint32_t obj);
  std::string nameOf(uint32_t obj) const;    // `q`, `gen[0].q`
  bool usable(uint32_t obj, uint32_t node);  // a declaration this module can name
  void toRegisters(uint32_t obj, uint32_t node, const char* why);

  // ---- diagnostics ----
  bool failed = false;
  std::unordered_set<uint64_t> reported;
  void refuse(uint32_t node, const std::string& what, const std::string& why = "");
  void ignored(uint32_t node, const std::string& what);  // once per module and construct
  void mismatch(uint32_t node, const std::string& what);
  std::unordered_set<std::string> ignoredKinds;

  // ---- drivers ----
  struct Driver {
    enum Kind : uint8_t { Value, Register, Latch, Instance } kind = Value;
    uint32_t obj = 0, lo = 0;
    Sig val;                  // Value: what it drives; else its width only
    uint32_t cell = kNone32;  // Register, Latch: the cell
    uint32_t node = 0;
    uint8_t s0 = kStrong, s1 = kStrong;  // strengths (7.10)
    bool mayZ = false;                   // Instance: the port inside may be undriven
  };
  std::vector<Driver> drivers_;
  void drive(Driver d);
  void driveSignal(Sig to, Sig val, const Driver& like);
  Sig targetSig(uint32_t lval, uint32_t node);  // the wires a net lvalue names, constant selects only
  struct Source {                               // a driver of some bits of a net: `val` where `en` is 1
    Sig val, en;
    uint8_t strength;
  };
  void resolve(uint32_t obj);
  void netRun(uint32_t obj, uint32_t lo, uint32_t width, const std::vector<uint32_t>& ds);
  void conflict(uint32_t obj, const std::vector<uint32_t>& ds, const char* why);
  bool addSource(const Driver& d, uint32_t lo, uint32_t width, std::vector<Source>& out);
  Sig wiredLogic(const std::vector<Source>& sources, uint32_t width, bool isAnd);
  bool mayLetGo(Sig enable) const;
  template <class F>
  void forRunsOfEnables(std::span<const Source> sources, uint32_t width, F&& each);
  void tristate(Sig to, const std::vector<Source>& sources);
  void constantDrives();
  struct Connect {
    Sig lhs, rhs;
    uint32_t obj;
  };
  std::vector<Connect> connects;
  struct Instance {
    std::string type, name;
    uint32_t node = 0, attrNode = 0;
    std::vector<std::pair<std::string, Sig>> ports;
    uint32_t paramScope = kNone32;              // a black box: the parameters of this scope, as given
    uint32_t overrides = 0, overrideScope = 0;  // an unknown module: its #( ... )
  };
  std::vector<Instance> instances;

  // ---- items ----
  void build();
  void item(const elab::Item& it);
  void continuousAssign(uint32_t scope, uint32_t node, uint32_t strength);

  // ---- instances (instances.cpp) ----
  struct Port {  // of the module an instance is of
    std::string name;
    std::vector<elab::PortPart> parts;  // most significant first
    PortDir dir = PortDir::None;
    uint32_t width = 0;
    bool isSigned = false, real = false;
    bool pulled = false;  // a net of type tri0 or tri1
    bool mayZ = false;    // the net inside may be undriven
  };
  void moduleInstance(uint32_t parent, uint32_t child, uint32_t body);
  void unknownInstance(uint32_t scope, uint32_t node);
  Port portOf(const elab::PortInfo& p, size_t index) const;
  Sig openPort(const Port& port, uint8_t unconnectedDrive);
  Sig inputPort(const Port& port, uint32_t parent, uint32_t child, uint32_t actual);
  Sig outputPort(const Port& port, uint32_t parent, uint32_t child, uint32_t actual);
  std::optional<uint32_t> sliceOfArray(uint32_t child, uint32_t portWidth, uint32_t width) const;

  // ---- primitives (primitives.cpp) ----
  void gate(uint32_t scope, uint32_t node);
  Sig gateValue(TK kind, std::span<const Sig> in);
  void udpInstance(uint32_t scope, uint32_t node, uint32_t body, uint32_t udp);
  std::vector<std::vector<Sig>> terminals(uint32_t scope, uint32_t body, bool lastIsInput);

  // ---- processes (process.cpp) ----
  struct Event {
    Sig sig;
    bool negative = false;
    uint32_t node = 0;
  };
  struct Clocked {  // the edges of a clocked process
    uint32_t node = 0;
    Event clock;
    std::vector<Event> controls;  // asynchronous sets, resets and loads
    // Each signal at its value after the edge, and at the other one.
    std::optional<Net::Cofactor> atEdge;
    std::vector<Net::Cofactor> active, inactive;
  };
  struct AsyncValue {  // what a control puts into a variable
    Sig on;            // it is active and none with priority over it is
    size_t event;      // into Clocked::controls
    Sig value;
    std::vector<Net::Part> parts;
  };
  void process(uint32_t scope, uint32_t node);
  void initialProcess(uint32_t scope, uint32_t node);
  void alwaysProcess(uint32_t scope, uint32_t node);
  void execBody(uint32_t node, uint32_t body);
  void initialValue(uint32_t scope, uint32_t node, uint32_t obj);
  void setInitial(uint32_t node, uint32_t obj, Sig value);
  bool edgesOf(uint32_t scope, uint32_t control, std::vector<Event>& edges);
  void sensitivity(uint32_t scope, uint32_t control);
  Net::Hole ownValue(uint32_t obj);  // the bits of `obj` themselves: where a value keeps what is there
  void finishLevel(uint32_t node);
  void finishClocked(uint32_t node, uint32_t body, std::vector<Event> edges);
  std::vector<Net::Part> assignedRuns(uint32_t obj, Sig value);
  std::vector<Sig> firstConditions(uint32_t body);
  bool splitEdges(Clocked& p, uint32_t body, std::vector<Event> edges, const std::vector<Sig>& finals);
  Sig atClockEdge(Clocked& p, Sig s);
  bool asyncValues(Clocked& p, uint32_t obj, Sig& value, std::vector<AsyncValue>& out);
  void registers(Clocked& p, uint32_t obj, Sig value);
  struct Next {                      // what a variable takes at the clock edge
    Sig value;                       // what it had included
    std::vector<Net::Part> parts;    // ... or without that, by enables, and
    std::vector<Net::Reset> resets;  // without synchronous resets
  };
  bool registerRun(const Clocked& p, uint32_t obj, const Next& next, const std::vector<AsyncValue>& controls,
                   uint32_t lo, uint32_t width, Cell& c);
  bool joinRegister(Cell& a, const Cell& b);
  bool writePorts(Clocked& p);

  // ---- symbolic state (stmt.cpp) ----
  // A key is a declaration * 2, + 1 for what non-blocking assignments will leave in it;
  // memory writes have three keys of their own each (enable, address, data) past the declarations.
  enum class Mode : uint8_t { Expression, Level, Clocked, Initial } mode = Mode::Expression;
  uint32_t processId = 0;
  std::vector<Sig>& cur;  // width 0: as at the start of the process
  struct Undo {
    uint32_t key;
    Sig old;
  };
  std::vector<Undo> log;
  using Delta = std::vector<std::pair<uint32_t, Sig>>;
  std::vector<uint32_t>&stampOf, &slotOf;
  uint32_t& stamp;
  std::unordered_set<uint32_t> mixed;                  // assigned with both `=` and `<=` in this process
  std::unordered_map<uint32_t, uint32_t> pendingWire;  // of those: "no `<=` so far"
  Sig base(uint32_t key);
  Sig get(uint32_t key) { return cur[key].width ? cur[key] : base(key); }
  void set(uint32_t key, Sig v) {
    log.push_back({key, cur[key]});
    cur[key] = v;
  }
  Delta collect(size_t mark, bool restore);
  Delta merge(Sig cond, const Delta& ifZero, const Delta& ifOne);
  void apply(const Delta& d) {
    for (const auto& [k, v] : d) set(k, v);
  }
  void resetState();
  Sig finalValue(uint32_t obj);
  std::vector<uint32_t> changedObjects();

  struct Exit {
    Sig cond;
    Delta delta;
  };
  struct Target {  // what a `disable` or a loop condition leaves
    uint32_t scope = kNone32;
    size_t mark = 0, path = 0;
    std::vector<Exit> exits;
  };
  std::vector<Target> targets;
  std::vector<Sig> path;  // conditions on the way here, where a `disable` may need them
  bool live = true;
  void enter(uint32_t scope) { targets.push_back(Target{scope, log.size(), path.size(), {}}); }
  void leave(size_t target, Sig extra);  // records an exit; the caller says whether `live` ends
  void finishTarget();

  struct MemWrite {
    uint32_t obj = 0, key = 0, node = 0;  // key: enable, + 1 address, + 2 data
    bool blocking = false;
  };
  std::vector<MemWrite> memWrites;  // of the process being executed
  struct Rom {
    uint32_t width = 0, node = 0;
    std::string words;  // its bits
  };
  static constexpr uint32_t kRom = 1u << 31;          // Cell::aux of a memory that is roms[aux - kRom]
  std::vector<Rom> roms;                              // tables that a `case` spells out: ...
  std::unordered_map<std::string, uint32_t> romOf;    // ... each once, by width and bits
  std::unordered_map<uint32_t, std::string> memInit;  // memory -> its initial bits
  std::unordered_map<uint32_t, uint32_t> memPorts;    // memory -> write ports so far
  std::unordered_map<uint32_t, bool> memVariable;     // memory -> accessed with an index that is not constant
  std::unordered_map<uint32_t, LogicVec> initVal;     // declaration -> value of its initial blocks
  std::unordered_set<uint32_t> outsideReads;          // what the process read of the values before it ...
  std::unordered_set<uint32_t> hiddenReads;           // ... and what of it only inside functions and tasks
  void hidden(uint32_t node);
  std::vector<std::pair<uint32_t, uint32_t>> clockedReads;  // (declaration, process)

  // ---- statements ----
  struct Stmt {
    enum Kind : uint8_t {
      Nop,
      Block,
      If,
      Case,
      Loop,
      Repeat,
      Forever,
      Assign,
      Call,
      Disable,
      Readmem,
      Unsupported
    } kind = Nop;
    uint8_t flags = 0;    // Case: 1 casez, 2 casex, 4 full, 8 parallel; Assign: 1 non-blocking
    bool leaves = false;  // a `disable` may be inside
    uint32_t node = 0, scope = 0, a = 0, b = 0, c = 0, d = 0;
  };
  std::vector<Stmt> stmts{Stmt{}};  // 0: nothing
  std::vector<uint32_t> list;       // lists of statements: [n, ...]
  std::vector<std::string> texts;   // of what is not supported
  std::unordered_map<uint32_t, uint32_t> routineBody;
  uint32_t compile(uint32_t scope, uint32_t node);
  uint32_t compileCase(uint32_t scope, uint32_t node, uint8_t flags);
  uint32_t compileCall(uint32_t scope, uint32_t node);
  uint32_t unsupported(uint32_t scope, uint32_t node, const std::string& what);
  uint32_t routine(uint32_t id);
  void assignedIn(uint32_t stmt, std::unordered_set<uint32_t>& blocking, std::unordered_set<uint32_t>& later,
                  std::unordered_set<uint32_t>& seen);
  void exec(uint32_t stmt);
  void execCase(const Stmt& s);
  struct CaseItems {
    struct Item {
      Sig match;
      uint32_t stmt;
    };
    std::vector<Item> items;  // those that can match, in their order
    bool always = false;      // the last one matches whatever comes
    bool exclusive = false;   // no value matches two
    bool full = false;        // every value matches one
    Sig address;              // the selector without its constant bits, where each item is a few values of it ...
    std::vector<std::vector<uint32_t>> values;  // ... those of item i
  };
  CaseItems caseItems(const Stmt& s);
  void tableValues(CaseItems& out, Sig sel, std::span<const uint32_t> itemOf, std::span<const std::string> patterns);
  std::string casePattern(Sig sel, Sig item, uint8_t kind) const;
  struct Way {  // a branch of a `case` that was executed
    Sig match;
    Delta delta;
    bool live = true;  // it reaches the statement after the `case`
  };
  Way execWay(const Stmt& s, uint32_t stmt, Sig match, Sig taken);
  void mergeWays(const std::vector<Way>& ways, const Way& rest, bool restNever, const CaseItems& found);
  Sig table(const CaseItems& found, std::span<const Net::Arm> arms, Sig other);
  void execLoop(const Stmt& s);
  void readmem(const Stmt& s);
  uint32_t callDepth = 0;
  void callBody(uint32_t routineId, std::span<const uint32_t> ins, const std::vector<Sig>& args, std::vector<Sig>& outs,
                std::span<const uint32_t> outPorts);
  Sig matches(Sig sel, Sig item, uint8_t kind, uint32_t node);

  // ---- expressions (expr.cpp) ----
  Sig ev(uint32_t expr);
  Sig condition(uint32_t expr) { return net.truth(ev(expr)); }
  bool constantOnly(uint32_t expr) const;
  Sig read(uint32_t obj, uint32_t node);
  Sig readElement(uint32_t obj, uint32_t indices, uint32_t node);
  Sig call(const Expr& e);
  Sig systemCall(const Expr& e);
  struct Offset {
    Sig sig;
    bool sgn = false;
  };
  Offset indexOf(uint32_t expr);                   // an index expression's value
  Offset addTo(Offset i, int64_t k, bool negate);  // k + i, or k - i
  Offset scale(Offset i, uint64_t k);
  Offset bitOffset(uint32_t index, Dim range);  // of index `i` in a vector [left:right]
  Offset partOffset(uint32_t base, Dim range, uint32_t width, bool down);
  Offset elementOffset(uint32_t obj, uint32_t indices, Sig* valid);  // in elements, by ascending index
  bool constantIndices(uint32_t indices);
  Sig memoryAddress(uint32_t obj, uint32_t indices, Sig* valid);
  struct Place {             // a part of an assignment's target
    uint32_t obj = kNone32;  // kNone32: nothing is written
    uint32_t width = 0;      // of the value it takes
    bool part = false;       // only some bits of the element, from `bit` on
    Offset bit, element;     // `element`: of an array; of a memory the address
    Sig valid;               // 1 bit: the indices are inside their ranges
  };
  void places(uint32_t lval, bool later, uint32_t node, std::vector<Place>& out);
  void assign(uint32_t lval, Sig val, bool later, uint32_t node);
  void storeVariable(const Place& p, Sig val, bool later);
  void storeWord(const Place& p, Sig val, bool later, uint32_t node);
  void storeInitialWord(const Place& p, Sig val, uint32_t node);
  Sig writeAt(Sig old, Offset lo, Sig val, bool exactHoles);
  Sig indexIs(const Net::Affine& index, int64_t at);

  // ---- ports ----
  std::unordered_map<uint32_t, uint32_t> directPort;  // declaration -> its number: a port that is a plain name
  struct ExtraPort {                                  // a port that is an expression of the module's nets
    std::string name;
    uint32_t wire = 0, number = 0;
    PortDir dir = PortDir::None;
  };
  std::vector<ExtraPort> extraPorts;
  void ports();
  void portFlags();
  std::unordered_set<uint32_t> tristateNets() const;  // declarations with a driver that may let go
  struct PulledInput {                                // an instance's input of type tri0 or tri1
    std::string name;
    Sig actual;
    uint32_t node = 0;
  };
  std::vector<PulledInput> pulledInputs;
  void checkPulledInputs();

  // ---- names in the text ----
  std::unordered_map<uint32_t, std::string> renamed;  // declarations whose own name another object has
  std::unordered_set<std::string> taken;              // names in use; empty: no two can be the same
  void separateNames();
  std::string unique(const std::string& name);
  std::string textName(uint32_t obj) const;                               // `q`, `gen[0].q`, or the name in `renamed`
  void elementName(std::string& out, uint32_t obj, uint32_t elem) const;  // `m[3][1]`

  // ---- text (write.cpp) ----
  bool droppable(uint32_t obj) const;  // need not be written when nothing reads it
  void markLive();
  void reach(uint32_t obj);
  void markSig(Sig s);
  void markPending();
  std::vector<uint32_t> pendingCells;
  std::unordered_map<uint32_t, std::vector<uint32_t>> connectsOf;
  std::unordered_set<uint32_t> reached, liveMemories;
  std::vector<uint32_t> looseWires;  // wires without a declaration or a cell, in use
  std::unordered_set<uint32_t> looseSeen;
  void write(std::string& out);
  void writeSig(std::string& out, Sig s);
  void writeChunk(std::string& out, Chunk c);
  void writeSource(std::string& out, uint32_t node, const char* indent);
  void writeBlackBox(std::string& out);
  void writeDeclarations(std::string& out);
  LogicVec initOf(uint32_t obj);
  void writeInternalWires(std::string& out);
  void writeMemories(std::string& out);
  void writeMemoryContents(std::string& out, const std::string& name, uint32_t width, int64_t low,
                           std::string_view words);
  std::string memoryName(uint32_t memory) const;
  void writeInstance(std::string& out, const Instance& i);
  void writeConnect(std::string& out, const char* port, Sig s);
  void writeCell(std::string& out, const Cell& c, uint32_t number);
  void writeLogic(std::string& out, const Cell& c, uint8_t kind);
  void writeMemoryPort(std::string& out, const Cell& c);
  void writeRegister(std::string& out, const Cell& c);
  void writeAttributes(std::string& out, uint32_t node, uint32_t scope, const char* indent);
  void writeParameters(std::string& out, const Instance& i);
  std::unordered_map<uint32_t, std::string> looseNames;
  std::vector<uint32_t> cellNumber;
};

}  // namespace vams::rtlil
