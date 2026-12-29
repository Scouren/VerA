// The elaborated design: what a Verilog, Verilog-A or Verilog-AMS source means once its
// hierarchy is built (IEEE 1364-2005 clauses 4, 10 and 12; Verilog-AMS LRM 2023 clause 6).
//
// It holds the instance tree, a scope per module instance, generate block, named block,
// task and function, the declarations of every scope with their sizes, the parameters
// with their final values (after ordered, named and defparam overrides), the port
// bindings of every instance, and the items of every scope as syntax-tree handles
// (processes, continuous assignments, gates, analog blocks, ...). It has no processes,
// no event queue and no storage: a simulator, a compiled back end or the analog track
// reads it and builds its own run-time state from it (docs/notes/lang-digital.md,
// "Elaborated design: for other tracks").
//
// Everything is a flat array addressed by 32-bit ids. Expressions bound by the
// Elaborator (elab/elaborator.h) live here too: sized and signed by 1364-2005 5.4/5.5.
#pragma once
#include <algorithm>
#include <bit>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "vams/base/config.h"
#include "vams/base/grow_only.h"
#include "vams/base/interner.h"
#include "vams/base/logic.h"
#include "vams/sim/udp.h"

namespace vams::elab {

__extension__ typedef __int128 I128;   // exact range arithmetic on 64-bit bounds

// ---- declarations -------------------------------------------------------------------------------
enum class ObjKind : uint8_t { Net, Var, Real, Event };   // Real: a `real` / `realtime` variable
enum class NetType : uint8_t { None, Wire, Tri, Tri0, Tri1, Wand, Triand, Wor, Trior, Trireg, Supply0, Supply1, Uwire };
enum class VarType : uint8_t { Reg, Integer, Time, Real, Realtime, String };   // String (Verilog-AMS 3.3): 32 bits, the number of a string of the kernel, 0 the empty one
enum class PortDir : uint8_t { None, Input, Output, Inout };

// A range [left:right] of a vector or of an array dimension. The bounds are any 64-bit
// integers; the size is at most 2**26 (the elaborator checks).
struct Dim {
  int64_t left = 0, right = 0;
  uint32_t size() const { return static_cast<uint32_t>((left >= right ? (I128)left - right : (I128)right - left) + 1); }
  // Position of index `i` counted from `right` (bit 0 of the stored vector), or -1 outside.
  int64_t offset(I128 i) const {
    int64_t lo = std::min(left, right), hi = std::max(left, right);
    if (i < lo || i > hi) return -1;
    return static_cast<int64_t>(left >= right ? i - right : (I128)right - i);
  }
  // The offset from bit 0 of the lowest bit of the indexed part-select `base +: width`
  // (or `-:` when `down`); far outside the vector it is clamped to +-2**40.
  int64_t indexedLow(I128 base, uint32_t width, bool down) const {
    I128 low = down ? base - width + 1 : base;
    I128 high = low + width - 1;
    I128 off = left >= right ? low - right : (I128)right - high;
    return clampOffset(off);
  }
  // The offset from bit 0 of index `lsb` of a part-select [msb:lsb].
  int64_t partLow(int64_t lsb) const { return clampOffset(left >= right ? (I128)lsb - right : (I128)right - lsb); }
  static int64_t clampOffset(I128 off) {
    constexpr int64_t kFar = int64_t(1) << 40;
    return off > kFar ? kFar : off < -kFar ? -kFar : static_cast<int64_t>(off);
  }
};
// A range in a list of uint32 (Design::extra): four words.
inline void pushDim(GrowOnly<uint32_t>& v, Dim d) {
  v.push_back(static_cast<uint32_t>(uint64_t(d.left)));
  v.push_back(static_cast<uint32_t>(uint64_t(d.left) >> 32));
  v.push_back(static_cast<uint32_t>(uint64_t(d.right)));
  v.push_back(static_cast<uint32_t>(uint64_t(d.right) >> 32));
}
inline Dim dimAt(const GrowOnly<uint32_t>& v, uint32_t at) {
  return Dim{static_cast<int64_t>(uint64_t(v[at]) | uint64_t(v[at + 1]) << 32), static_cast<int64_t>(uint64_t(v[at + 2]) | uint64_t(v[at + 3]) << 32)};
}

// A net or a variable; an array of them when `dims` is not empty. (`Object` in the
// digital simulator, which keeps its storage beside it, indexed by the same id.)
struct Decl {
  Symbol name;
  uint32_t scope = 0;
  ObjKind kind = ObjKind::Var;
  NetType net = NetType::None;
  VarType var = VarType::Reg;
  PortDir dir = PortDir::None;
  bool isSigned = false;
  bool hasRange = false;     // declared with [msb:lsb] (a bit-select of a scalar is an error)
  bool isAuto = false;       // lives in the frame of an automatic task or function (`routine`)
  bool implicit = false;     // an implicitly declared net (4.5)
  bool initialised = false;  // has a declaration assignment (the Item that assigns it says how)
  bool isPort = false;       // named in the module's port list (or in a port expression)
  bool portDecl = false;     // has its direction declaration
  bool typeDecl = false;     // has its net or variable type declaration
  Dim range;                 // the vector range; [0:0] for a scalar
  uint32_t width = 1;
  std::vector<Dim> dims;     // array dimensions, outermost first
  uint32_t count = 1;        // number of elements
  uint32_t routine = kNone32;   // the automatic routine whose frame holds it
  uint32_t node = 0;         // declaring syntax node
  uint32_t declTok = 0;      // the name token
  uint8_t chargeStrength = 0;   // trireg: 1 small, 2 medium, 4 large
  uint32_t delayNode = 0;    // net delay: the Delay node of its declaration
  uint32_t delayScope = 0;
  Symbol discipline;         // Verilog-AMS: the discipline of a net declared with one
};

// One entry of a module's port list.
struct PortPart {            // bits of a declaration a port expression names: [lo, lo + width)
  uint32_t obj = kNone32, lo = 0, width = 0;
};
struct PortInfo {
  Symbol name;               // empty for an unnamed port expression
  uint32_t obj = kNone32;    // the port's declaration, when the port is a plain name
  uint32_t exprNode = 0;     // otherwise: the port expression (0 = none: `.name()` or a blank)
  uint32_t node = 0;
  std::vector<PortPart> parts = {};   // of a port expression: what it is made of, as written (12.3.3)
};

// What an instance connects to one port of its module (12.3.5, 12.3.6), matched by name
// or by position. `actual` 0: left unconnected.
struct PortBinding {
  uint32_t port = 0;         // index into the module's port list (Design::modulePorts)
  uint32_t actual = 0;       // expression node, evaluated in the instance's parent scope
};

// A parameter (4.10) or specparam, with its final value.
struct Param {
  Symbol name;
  uint32_t scope = 0;
  bool isLocal = false, isReal = false, isSigned = false, isString = false, stringType = false;   // stringType: `parameter string`
  bool hasRange = false, typed = false, resolved = false, specparam = false;
  bool fromSimulator = false;    // its value comes from $simparam (LRM 9.15): not known here, `value` and `real` say nothing
  bool presetDefparam = false;   // set by a defparam reached after it (Elaborator::presetDefparams): its value is the elaborated one
  Dim range;
  LogicVec value;            // when !isReal
  double real = 0.0;         // when isReal
  uint32_t node = 0;         // the ParamDecl (its rhs: a Verilog-AMS `from` range)
  uint32_t group = 0;        // its ParamGroup
  uint32_t valueNode = 0;    // the expression the value came from ...
  uint32_t valueScope = 0;   // ... evaluated in this scope (the parent's for an override)
  enum Source : uint8_t { Default, Ordered, Named, Defparam } source = Default;
};

// ---- scopes ---------------------------------------------------------------------------------------
enum class ScopeKind : uint8_t { Module, GenBlock, Block, Fork, Task, Function, Root };
struct Entity {
  enum Kind : uint8_t {
    None,
    Object,       // id: Decl
    Param,        // id: Param
    Scope,        // id: Scope (a module instance, generate block or named block)
    Function,     // id: Routine
    Task,         // id: Routine
    Genvar,       // id: genvar (its value exists only while its loop is elaborated)
    GenvarValue,  // id: the generate-loop block (Scope) that holds the value of this iteration
    Branch,       // id: Branch (Verilog-AMS)
  } kind = None;
  uint32_t id = 0;
};

// The names of one scope, with the interface of a map from symbols to entities. Most scopes
// hold a handful: those are searched in place, one small array per scope; a larger one gets
// a hash index beside the array.
class ScopeNames {
 public:
  using key_type = uint32_t;
  using mapped_type = Entity;
  using value_type = std::pair<uint32_t, Entity>;
  using iterator = value_type*;
  using const_iterator = const value_type*;

  iterator begin() { return items_.data(); }
  iterator end() { return items_.data() + items_.size(); }
  const_iterator begin() const { return items_.data(); }
  const_iterator end() const { return items_.data() + items_.size(); }
  size_t size() const { return items_.size(); }
  void clear() {
    items_.clear();
    index_.clear();
  }

  const_iterator find(uint32_t name) const {
    if (index_.empty()) {
      const_iterator it = begin(), last = end();
      while (it != last && it->first != name) ++it;
      return it;
    }
    const uint32_t at = index_[slot(name)];
    return at == kNone32 ? end() : begin() + at;
  }
  iterator find(uint32_t name) { return begin() + (std::as_const(*this).find(name) - std::as_const(*this).begin()); }
  size_t count(uint32_t name) const { return find(name) != end(); }
  const Entity& at(uint32_t name) const {
    const_iterator it = find(name);
    VAMS_ASSERT(it != end());
    return it->second;
  }
  std::pair<iterator, bool> emplace(uint32_t name, Entity e) {   // keeps an entry that is there
    if (iterator it = find(name); it != end()) return {it, false};
    if (items_.empty()) items_.reserve(kSearched);
    items_.push_back({name, e});
    if (!index_.empty() && items_.size() * 2 <= index_.size()) index_[slot(name)] = static_cast<uint32_t>(items_.size() - 1);
    else if (items_.size() > kSearched) reindex();
    return {end() - 1, true};
  }
  Entity& operator[](uint32_t name) { return emplace(name, Entity{}).first->second; }

 private:
  static constexpr size_t kSearched = 8;
  size_t slot(uint32_t name) const {   // of `name`, or the empty one where it belongs
    size_t s = (name * 0x9E3779B1u) >> shift_;
    while (index_[s] != kNone32 && items_[index_[s]].first != name) s = (s + 1) & (index_.size() - 1);
    return s;
  }
  void reindex() {
    const size_t cap = std::bit_ceil(items_.size() * 4);
    index_.assign(cap, kNone32);
    shift_ = 32 - std::countr_zero(cap);
    for (uint32_t i = 0; i < items_.size(); ++i) index_[slot(items_[i].first)] = i;
  }
  std::vector<value_type> items_;   // in the order they were declared: what iterates sees no hash order
  std::vector<uint32_t> index_;     // open addressing, a power of two; empty: search items_
  int shift_ = 0;
};

struct Scope {
  ScopeKind kind = ScopeKind::Module;
  Symbol name;                                  // a generate-loop block or an array instance: `name[i]`
  uint32_t parent = kNone32;
  uint32_t module = kNone32;    // the enclosing module instance (itself for a module)
  uint32_t defNode = 0;         // the Module / GenBlock / Block / FunctionDecl ... node
  uint32_t routine = kNone32;   // the function or task this scope is, or is inside of
  bool automatic = false;
  int8_t timeUnit = 0, timePrec = 0;   // powers of ten, in seconds: `timescale 1ns/10ps -> -9, -11
  bool hasTimescale = false;
  uint8_t unconnectedDrive = 0;   // a module instance: `unconnected_drive in force at its module (19.9): 0 none, 1 pull0, 2 pull1
  // Annex D: the directives in force at a module (informative).
  uint8_t delayMode = 0;           // `delay_mode_*: 0 none, 1 path, 2 distributed, 3 unit, 4 zero
  int16_t triregStrength = -1;     // `default_trireg_strength 0 to 250, -1: none
  double decayTime = -1.0;         // `default_decay_time in the module's time unit, negative: no decay
  ScopeNames names;                             // Symbol -> entity
  std::vector<uint32_t> children;               // child scopes, in elaboration order
  std::string path;                             // hierarchical name
  bool unnamedGen = false;                      // a generate block without a name (genblk<n>): hidden from outside references (12.4.2)
  Symbol moduleName;                            // a module instance: the module's own name
  int64_t genvarValue = 0;                      // a generate-loop block: the value of its genvar
  Symbol genvarName;
  // A module instance:
  uint32_t instNode = 0;                        // its InstanceBody (0 for a top-level module)
  uint32_t instanceOf = 0;                      // its Instance (the statement: module name, overrides)
  int64_t arrayIndex = 0;                       // an element of an array of instances: its index ...
  uint32_t arrayCount = 0;                      // ... and the number of elements (0: not an array)
  uint32_t arrayPos = 0;                        // ... and its position, counted from the left bound
  std::vector<PortBinding> bindings;            // its port connections (12.3)
  Symbol library;                               // the library of its cell (13.2): `work` without a library map
  uint32_t config = kNone32;                    // the configuration that binds below it (13.3), if any
  std::string configPath;                       // its name in that configuration (from the design cell; names separated by blanks)
  Symbol configName;                            // that configuration as `library.cell` (13.6, vpiConfig)
  std::vector<uint32_t> items;                  // ids of the Items of this scope, in source order
};

// Tasks and functions (clause 10).
enum class RoutineKind : uint8_t { Function, Task };
struct Routine {
  RoutineKind kind = RoutineKind::Function;
  Symbol name;
  uint32_t scope = 0;                   // its own scope
  uint32_t node = 0;                    // FunctionDecl / TaskDecl (the last child is the body)
  bool automatic = false;
  bool analog = false;                  // a Verilog-AMS analog function
  uint32_t result = kNone32;            // function: the declaration named like the function
  std::vector<uint32_t> ports;          // declarations, in declaration order
  std::vector<PortDir> portDirs;
  std::vector<uint32_t> autoObjects;    // automatic: every declaration of the frame
};

// A Verilog-AMS branch declaration: syntax handles only (the analog track gives them meaning).
struct Branch {
  Symbol name;
  uint32_t scope = 0;
  uint32_t node = 0;                    // BranchDecl: lhs, rhs = the two net names
};

// What a scope contains besides declarations: behaviour, as syntax handles. A consumer
// walks Design::items (or Scope::items) and builds its own run-time objects.
struct Item {
  enum Kind : uint8_t {
    Process,      // node: InitialBlock or AlwaysBlock
    Assign,       // node: ContinuousAssign or AssignGroup
    NetInit,      // node: the Declarator of `wire w = e;` (a continuous assignment, 6.1.1); aux: the Decl; aux2: its Strength node or 0
    VarInit,      // node: the Declarator of `reg r = e;` (assigned as by an initial construct, 6.2.1); aux: the Decl
    Gate,         // node: GateInst (clause 7)
    UdpInstance,  // node: Instance of a primitive; aux: the Udp; aux2: its InstanceBody (0: every body of the statement)
    ModuleInstance,   // node: InstanceBody; aux: the child module scope (Scope::bindings say what connects where)
    Specify,      // node: SpecifyBlock
    Analog,       // node: AnalogBlock (Verilog-AMS)
    Other,        // node: anything else a module may hold that elaboration keeps for a consumer
  } kind = Process;
  uint32_t scope = 0;
  uint32_t node = 0;
  uint32_t aux = 0, aux2 = 0;
};

// A user-defined primitive (clause 8): its ports and its checked state table (sim/udp.h).
struct Udp {
  Symbol name;
  uint32_t node = 0;                    // Primitive
  bool sequential = false;
  uint32_t inputs = 0;
  Bit initial = Bit::X;                 // the `initial` statement of a sequential UDP
  bool hasInitial = false;
  std::vector<Symbol> portNames;        // output first
  std::vector<std::string> rows;        // one table row per entry, its symbols in order: "01:?:1", inputs then (state) then output
  sim::UdpTable table;
  bool valid = false;                   // the definition passed its checks
};

// ---- bound expressions (5.4, 5.5) --------------------------------------------------------------------
enum class EOp : uint8_t {
  Const,       // a = constant index
  RealConst,   // a = real constant index
  Read,        // a = declaration
  ReadElem,    // a = declaration; b = extra -> [n, index expr...]
  BitSel,      // a = base expr; b = index expr; c = extra -> the base's range (pushDim)
  PartSel,     // a = base expr; b = low bit offset (int32, may be negative)
  IdxPartSel,  // a = base expr; b = base index expr; c = extra -> the base's range (pushDim), then down
  Concat,      // a = extra -> [n, parts...]
  Repl,        // a = count; b = Concat expr
  Neg, BitNot, LogNot, RedAnd, RedNand, RedOr, RedNor, RedXor, RedXnor,   // a = operand
  Add, Sub, Mul, Div, Mod, Pow, BitAnd, BitOr, BitXor, BitXnor,          // a, b (Pow: c = 1 when the exponent is signed)
  LogAnd, LogOr, Lt, Le, Gt, Ge, Eq, Ne, CaseEq, CaseNe, Shl, Shr, AShl, AShr,   // comparisons: c = 1 signed, 2 real
  Cond,        // a = condition; b = then; c = else
  Resize,      // a = operand: extended or truncated to `width` (sign-extended when the node is signed)
  ToReal,      // a = vector operand (its own signedness decides)
  ToVec,       // a = real operand, rounded
  Call,        // a = function (Routine); b = extra -> [n, argument expr...]
  SysCall,     // a = system function id (elab/systf.h); b = extra -> [n, argument expr or Empty...]; c = syntax node
  Scope,       // a = scope id: only as an argument of a system task ($dumpvars(1, top.u))
  Empty,       // a blank argument of a system task
  Resolve,     // a = extra -> [2n, (value, enable)...]: what a wire with n strong drivers has (7.9): the plan's own (dig/plan.h), of `assign` (enable: Empty) and bufif1;
               // c = 1 where nobody drives something weaker pulls the net to 1, 2 to 0; 3 a `wand`, 4 a `wor` (4.6.2)
};
enum : uint8_t { EF_Signed = 1, EF_Real = 2, EF_String = 4, EF_Unsized = 8, EF_Lvalue = 16, EF_StrId = 32 };   // EF_StrId: the value is of type string (VarType::String)
struct Expr {
  EOp op = EOp::Const;
  uint8_t flags = 0;
  uint32_t width = 1;       // the size of the result (64 for a real)
  uint32_t a = 0, b = 0, c = 0;
  uint32_t node = 0;        // syntax node, for diagnostics
  bool isSigned() const { return flags & EF_Signed; }
  bool isReal() const { return flags & EF_Real; }
};

// A value: four-state vector or real.
struct Value {
  LogicVec v;
  double r = 0.0;
  bool isReal = false;
  bool operator==(const Value&) const = default;
};

// ---- the design ----------------------------------------------------------------------------------------
struct Design {
  std::vector<Scope> scopes;            // scope 0 is the root; module instances are scopes
  std::vector<uint32_t> topScopes;      // the top-level module instances, in source order
  std::vector<Decl> objects;            // nets and variables
  std::vector<Param> params;
  std::vector<Routine> routines;
  std::vector<Branch> branches;
  std::vector<Item> items;
  std::vector<Udp> udps;
  std::unordered_map<uint32_t, std::vector<PortInfo>> modulePorts;   // module instance scope -> its port list
  std::unordered_map<uint32_t, uint32_t> moduleDefs;   // Symbol -> Module node (the last definition of a name)
  std::unordered_map<uint32_t, uint32_t> udpDefs;      // Symbol -> index into udps
  int8_t precision = 0;        // the simulation time step: the finest `timescale precision, a power of ten (seconds)
  bool anyTimescale = false;

  // Bound expressions: sized and signed (1364-2005 5.4, 5.5).
  GrowOnly<Expr> exprs;
  GrowOnly<uint32_t> extra;           // lists: [n, items...]
  GrowOnly<LogicVec> consts;
  GrowOnly<double> realConsts;

  // ---- name lookup ----
  // A simple name, from `scope` outward (12.7): a net, variable or parameter only up to the
  // enclosing module; a task, function or named scope also in the enclosing instances.
  Entity lookupLexical(uint32_t scope, Symbol name, uint32_t* foundScope = nullptr) const;
  // The module instances whose instance or module name is `name`, from `scope` up, then
  // the top-level modules (upward name referencing, 12.5).
  uint32_t upwardScope(uint32_t scope, Symbol name) const;
  // A member of a scope, or None.
  Entity member(uint32_t scope, Symbol name) const {
    auto it = scopes[scope].names.find(name.v);
    return it == scopes[scope].names.end() ? Entity{} : it->second;
  }
  // The scope a hierarchical path names, e.g. "top.u1.genblk1[2]", or kNone32.
  uint32_t findScope(std::string_view path) const;
  // The declarations an expression reads (for @*, continuous assignments, waits).
  void collectReads(uint32_t expr, std::vector<uint32_t>& objs) const;

 private:
  mutable std::vector<uint32_t> scopeByPath_;   // the scopes in the order of their paths, for findScope
};

// The rows of a table of the design (Design::objects, Design::params) by the scope they are declared
// in, in declaration order: for a client that walks the scopes and wants those of one (searching the
// table per scope is quadratic in the instances). Valid until rows are added.
class RowsByScope {
 public:
  RowsByScope() = default;
  template <class Row>
  RowsByScope(const std::vector<Row>& table, size_t scopes) : first_(scopes + 1, 0), ids_(table.size()) {
    for (const Row& row : table) ++first_[row.scope + 1];
    for (size_t s = 1; s < first_.size(); ++s) first_[s] += first_[s - 1];
    std::vector<uint32_t> at(first_.begin(), first_.end() - 1);
    for (uint32_t k = 0; k < table.size(); ++k) ids_[at[table[k].scope]++] = k;
  }
  std::span<const uint32_t> of(uint32_t scope) const { return std::span(ids_).subspan(first_[scope], first_[scope + 1] - first_[scope]); }

 private:
  std::vector<uint32_t> first_, ids_;   // scope s: ids_[first_[s] .. first_[s + 1])
};

}  // namespace vams::elab
