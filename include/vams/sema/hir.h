// HIR: the typed, name-resolved form of a module. Names are gone (everything is an
// index), types are known, natures and disciplines are interned, and errors are
// poisoned (Type::Error) so one mistake is reported once.
//
// One HModule is self-contained: analysing or lowering module A never reads module B.
// That is what makes modules the unit of incremental and parallel compilation.
#pragma once
#include <algorithm>
#include <functional>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/ast/ast.h"
#include "vams/base/intern_pool.h"
#include "vams/sema/builtins.h"
#include "vams/sema/systasks.h"

namespace vams {

enum class HOp : uint8_t {
#define HOP(name, mnemonic, shape, aop) name,
#include "vams/defs/hir_ops.def"
  Count_
};
enum class HShape : uint8_t { Leaf, Unary, Binary, Special };
struct HOpInfo {
  std::string_view name, mnemonic;
  HShape shape;
};
inline constexpr HOpInfo kHOpInfo[] = {
#define HOP(name, mnemonic, shape, aop) {#name, mnemonic, HShape::shape},
#include "vams/defs/hir_ops.def"
};
constexpr const HOpInfo& info(HOp op) {
  return kHOpInfo[idx(op)];
}

// Operator token -> HIR op (from operators.def).
consteval std::array<HOp, kNumTokens> makeBinaryHops() {
  std::array<HOp, kNumTokens> t{};
#define BINOP(tok, prec, rassoc, hop) t[idx(TokenKind::tok)] = HOp::hop;
#include "vams/defs/operators.def"
  return t;
}
consteval std::array<HOp, kNumTokens> makeUnaryHops() {
  std::array<HOp, kNumTokens> t{};
#define UNOP(tok, hop) t[idx(TokenKind::tok)] = HOp::hop;
#include "vams/defs/operators.def"
  return t;
}
inline constexpr auto kBinaryHops = makeBinaryHops();
inline constexpr auto kUnaryHops = makeUnaryHops();

struct HGlobals {
  struct Decl {
    Symbol name;
    InternId id;  // interned nature / discipline
    NodeId node;
  };
  std::vector<Decl> natures, disciplines;
  const Decl* findNature(Symbol s) const;
  const Decl* findDiscipline(Symbol s) const;
};

enum class NetKind : uint8_t { Unknown, Analog, Wire, Reg };
enum class PortDir : uint8_t { None, Input, Output, Inout };
struct HNet {
  Symbol name;
  InternId discipline;  // valid for analog nets
  NetKind kind = NetKind::Unknown;
  PortDir dir = PortDir::None;
  bool isPort = false;
  bool reported = false;    // a "no discipline" error was already issued
  bool ground = false;      // `ground n;` (LRM 3.6.4): the global reference node; accesses read it as ground
  bool hasNodeset = false;  // `electrical n = 1.5;` (LRM 3.6.3.2): where Newton's method starts for this net
  double nodeset = 0.0;
  Symbol desc;  // (* desc = "..." *) on its port or net declaration (LRM 3.6.3.1; the last one wins)
  NodeId node;
};
struct HRange {
  bool present = false;
  double lo = 0, hi = 0;
  bool loInclusive = false, hiInclusive = false;
  // A bound that reads a parameter: its expression (lo and hi are its value with every default).
  HExprId loExpr{}, hiExpr{};
  bool contains(double v) const {
    if (!present) return true;
    return (loInclusive ? v >= lo : v > lo) && (hiInclusive ? v <= hi : v < hi);
  }
};
// One dimension of an array: `[left:right]`.
struct HDim {
  int64_t left = 0, right = 0;
  uint64_t size() const { return static_cast<uint64_t>(left > right ? left - right : right - left) + 1; }
  uint32_t count() const { return static_cast<uint32_t>(size()); }  // of a dimension sema has accepted
  bool descending() const { return left > right; }
  // The position of index i in this dimension (0 = the left bound), or -1 if i is outside it.
  int64_t cell(int64_t i) const {
    int64_t k = descending() ? left - i : i - left;
    return k >= 0 && k < static_cast<int64_t>(count()) ? k : -1;
  }
};
// One `from` or `exclude` interval of a parameter (LRM 3.4.2); `exclude v` is [v:v].
struct HValueRange {
  bool exclude = false;
  HRange r;
};
struct HParam {
  Symbol name;
  Type type = Type::Real;
  uint32_t longShape = 0;  // an integer parameter's shape (HModule::shapeOf); 0: that of its type, signed
  uint32_t words =
      0;  // more than 32 bits: the first of the hidden parameters that hold it, 32 bits each; this one is a real
  bool local = false;      // a localparam (no instance or card overrides it)
  bool ranged = false;     // `parameter [msb:lsb] p`: a value given to it is cut to that shape (IEEE 1364-2005 12.2)
  HExprId init;            // invalid for an array parameter (see elems)
  HRange range;            // the first `from` interval (what the OSDI table can express)
  ConstValue value;        // default value, evaluated by sema (an array: its first element)
  NodeId node, rangeNode;
  // Every value-range clause in source order, and the string sets of `from '{...}` /
  // `exclude '{...}` (a string parameter).
  std::vector<HValueRange> ranges;
  std::vector<Symbol> fromStrings, excludeStrings;
  bool fromStringSet = false;
  // An array parameter `parameter real p[0:3] = '{...}` (LRM 3.4.4): its dimensions and
  // its elements, row-major (each a constant expression over the parameters before it).
  std::vector<HDim> dims;
  std::vector<HExprId> elems;
  // Attributes (LRM 3.4.1, 3.2.1): desc, units, and type = "instance" (an instance
  // parameter; else a model parameter).
  Symbol desc, units;
  bool instance = false;
  bool shape = false;  // the structure of the design depends on it, read by the code or not (Compilation::shapeNames)
  // Its value shaped the module (an array bound, a loop count, a generate construct): a card cannot change it.
  bool compileTime = false;
  bool isArray() const { return !dims.empty(); }
  bool hasConstraints() const { return !ranges.empty() || fromStringSet || !excludeStrings.empty(); }
  // True if v satisfies every value-range clause: inside one `from` (if there is any) and
  // inside no `exclude`.
  bool allows(const ConstValue& v) const;
};
struct HVar {
  Symbol name;
  Type type = Type::Real;
  NodeId node;
  bool read = false;
  // An array `real x[left:right]` has `count` elements; element i is cell
  // (descending ? left - i : i - left). A scalar has count 1.
  // A multi-dimensional array keeps its dimensions in `dims` and is stored row-major as
  // left = 0, ascending, count = the product (sema computes the flat cell index).
  bool isArray = false, descending = false;
  int64_t left = 0;
  uint32_t count = 1;
  std::vector<HDim> dims;  // the declared dimensions of an array (one or more)
  ConstValue init;         // `real x = 1.0;`: the value before the first assignment (type Error = none)
  // (* desc = "...", units = "..." *) on a module-level variable makes it an output
  // variable (LRM 3.2.1): its value after an evaluation is observable (AmirModule::outputs).
  Symbol desc, units;
  bool output = false;
  std::vector<ConstValue> inits;  // `real x[0:1] = '{1, 2};`: per cell (empty: `init` for every cell)
  uint32_t function = kNone32;    // the analog function that owns it (formals, locals, the result), else kNone32
  // The seed of a call in an analog function's body (LRM 9.13.1): the module's, not a call's, so it stays in memory.
  bool seedInFunction = false;
  // (* vera_scratch *), VerA 0.23's: every evaluation begins with its initial value, 0 without one; nothing is kept.
  bool scratch = false;
};
// An analog function (LRM 4.7). Its variables are entries of HModule::vars; a call is
// inlined by the lowering, with fresh storage for each call.
struct HFunction {
  Symbol name;
  Type type = Type::Real;
  uint32_t result = kNone32;  // VarId of the variable named like the function
  struct Arg {
    uint32_t var;
    PortDir dir;
    // An inout argument that only some paths of the body assign: the variable that is 1 once one has (LRM 4.7.2.4).
    uint32_t assigned = kNone32;
  };
  std::vector<Arg> args;               // in declaration order
  uint32_t firstVar = 0, numVars = 0;  // its entries of HModule::vars
  HStmtId body;
  NodeId node;
};
// `aliasparam name = target;` (LRM 3.4.7): a second name for a parameter (or for a
// system parameter such as $mfactor), by which the card or an instance sets it.
struct HAlias {
  Symbol name;
  uint32_t param = kNone32;  // index into params, or kNone32 for a system parameter
  Symbol system;             // the system parameter (`$mfactor`) when param is kNone32
  NodeId node;
};
struct HBranch {
  Symbol name;
  NetId pos, neg;
  bool port = false;  // `branch (<p>) b;`: the port branch of pos
  NodeId node;
};
struct HOverride {
  Symbol param;
  HExprId value;
  NodeId node;
};
struct HInstance {
  Symbol name, module;
  NodeId node;
  std::vector<HOverride> overrides;
  std::vector<NetId> connections;
};
enum class ProcessKind : uint8_t { Analog, Assign, Always, Initial };
enum class Edge : uint8_t { Any, Pos, Neg };
struct HEvent {
  Edge edge;
  NetId net;
};
struct HProcess {
  ProcessKind kind;
  HStmtId body;
  std::vector<HEvent> events;  // empty for @(*) and for analog/assign/initial
  NodeId node;
};
enum class HStmtKind : uint8_t {
  Error,
  Block,           // a = extra index of [n, stmt ids...]
  If,              // a = condition, b = then, c = else (kNone32 if absent)
  Contribute,      // a = target expr (Potential/Flow), b = value
  Assign,          // a = VarId, b = value
  SignalAssign,    // a = NetId, b = value            (blocking `=`)
  SignalAssignNB,  // a = NetId, b = value            (non-blocking `<=`)
  AssignIndex,     // a = VarId (an array), b = value, c = index expr
  While,           // a = condition, b = body          (for, while and repeat all become this)
  SysTask,  // a = SysTask, b = extra index of [n, argument exprs...] (kNone32 = an omitted argument); c = 1 in an analog initial block, 2 the end-of-evaluation check of an armed $monitor
  Event,    // a = condition (event functions joined by `or`), b = the controlled statement
};

struct HModule {
  Symbol name;
  NodeId node;
  uint64_t stableId = 0;
  std::vector<HNet> nets;
  std::vector<HParam> params;
  std::vector<HVar> vars;
  std::vector<HBranch> branches;
  std::vector<HInstance> instances;
  std::vector<HProcess> processes;
  std::vector<HFunction> functions;
  std::vector<HAlias> aliases;
  std::vector<Symbol> previous;  // names for the variables of $prev, one a call
  // Potential and Flow expressions written on a named branch (`I(br)`): expression id ->
  // index into branches. An access on nets (`I(a, b)`) is the unnamed branch of the pair.
  std::vector<std::pair<uint32_t, uint32_t>> accessBranch;
  // The shape (see shapeOf) of an Integer expression where its operation does not tell it: a
  // select, a concatenation, an operation on operands of fewer than 32 bits. By expression id.
  std::unordered_map<uint32_t, uint32_t> exprShape;
  // An expression that so many statements in a row take a part of each: it is evaluated once, for the first of them.
  std::unordered_map<uint32_t, uint32_t> partsTaken;
  uint32_t branchOf(HExprId e) const {
    for (const auto& [x, br] : accessBranch)
      if (x == e.v) return br;
    return kNone32;
  }

  // Expressions and statements are SoA tables; the last column of each is the source
  // map (the AST node it came from), read only when a diagnostic needs a location.
  enum : size_t { EOp, EType, EA, EB, ENode };
  MultiArray<HOp, Type, uint32_t, uint32_t, uint32_t> exprs;
  enum : size_t { SKind, SA, SB, SC, SNode };
  MultiArray<HStmtKind, uint32_t, uint32_t, uint32_t, uint32_t> stmts;
  std::vector<uint32_t> extra;

  // Takes the contents of `from` into tables of exactly their size; `from` is empty
  // afterwards and keeps the memory of its own. A new field of the module goes here too.
  void takeExact(HModule& from);  // (src/sema/module.cpp)

  HOp op(HExprId e) const { return exprs.at<EOp>(e.v); }
  Type type(HExprId e) const { return exprs.at<EType>(e.v); }
  uint32_t a(HExprId e) const { return exprs.at<EA>(e.v); }
  uint32_t b(HExprId e) const { return exprs.at<EB>(e.v); }
  // Calls `f` with every variable that evaluating `e` assigns: `output` and `inout` arguments of analog functions, what
  // system functions fill ($fgets, $sscanf, ...) and the seeds of random functions.
  void eachOutput(HExprId e, const std::function<void(uint32_t)>& f) const;
  // The shape of an integer expression (IEEE 1364-2005 5.4.1, 5.5.1): its width in bits, 1 for a
  // comparison and a logical operation, | kSignedShape. It sizes a display field, a
  // concatenation, and in sema the operations on it.
  static constexpr uint32_t kSignedShape = 0x10000;
  static constexpr uint32_t kSignedImm = 0x100;  // IntImm: b = the width | this
  static constexpr uint32_t widthOf(uint32_t shape) { return shape & 0xffff; }
  static constexpr uint32_t commonShape(uint32_t x, uint32_t y) {
    return std::max(widthOf(x), widthOf(y)) | (x & y & kSignedShape);
  }
  uint32_t shapeOf(HExprId e) const;
  // An integer of more than 64 bits: only its consumers know (sema/wide_expr.h); as a value of its type Long it is its low 64 bits.
  bool isWide(HExprId e) const { return anyWide && type(e) == Type::Long && widthOf(shapeOf(e)) > 64; }
  bool anyWide = false;
  bool isTruth(HExprId e) const;  // the 0 or 1 of comparisons and logical operations, combined by & | ^ ?:
  NodeId nodeOf(HExprId e) const { return NodeId(exprs.at<ENode>(e.v)); }
  uint32_t portCount() const {
    uint32_t n = 0;
    for (const HNet& net : nets) n += net.isPort;
    return n;
  }
};

struct Hir {
  HGlobals globals;
  std::vector<HModule> modules;
  const HModule* findModule(Symbol name) const {
    for (const HModule& m : modules)
      if (m.name == name) return &m;
    return nullptr;
  }
};

void dumpGlobals(const HGlobals& g, const StringInterner& strings, const InternPool& pool, std::string& out);
void dumpModule(const HModule& m, const StringInterner& strings, const InternPool& pool, std::string& out);
void dumpExpr(const HModule& m, HExprId e, const StringInterner& strings, const InternPool& pool, std::string& out);
void dumpParamValues(const HModule& m, const StringInterner& strings, std::string& out);  // --dump=consts
std::string formatConst(const ConstValue& v, const StringInterner& strings);
std::string formatRange(const HRange& r);
std::string formatRanges(const HParam& p, const StringInterner& strings);  // every value-range clause of p, as written
// Every syntax node of `m`, by reference: for moving a module with its text.
template <class F>
void forEachNode(HModule& m, F&& f);
// Fingerprint of the module's content: the dump, the tables, and where in the module (not
// where in the file) every node it refers to stands.
uint64_t fingerprint(const HModule& m, const StringInterner& strings, const InternPool& pool);
// Fingerprint of what other modules and elaboration can observe of `m`: its ports,
// parameters and instances, not its behaviour. Editing an analog or digital block
// leaves it unchanged.
uint64_t interfaceFingerprint(const HModule& m, const StringInterner& strings, const InternPool& pool);

template <class F>
void forEachNode(HModule& m, F&& f) {
  f(m.node);
  for (HNet& n : m.nets) f(n.node);
  for (HParam& p : m.params) f(p.node), f(p.rangeNode);
  for (HVar& v : m.vars) f(v.node);
  for (HBranch& b : m.branches) f(b.node);
  for (HInstance& i : m.instances) {
    f(i.node);
    for (HOverride& o : i.overrides) f(o.node);
  }
  for (HProcess& p : m.processes) f(p.node);
  for (HFunction& fn : m.functions) f(fn.node);
  for (HAlias& a : m.aliases) f(a.node);
  auto column = [&](uint32_t* ids, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
      NodeId id(ids[i]);
      f(id);
      ids[i] = id.v;
    }
  };
  column(m.exprs.col<HModule::ENode>(), m.exprs.size());
  column(m.stmts.col<HModule::SNode>(), m.stmts.size());
}

}  // namespace vams
