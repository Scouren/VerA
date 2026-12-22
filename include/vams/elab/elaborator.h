// Building the elaborated design (elab/design.h) from a syntax tree.
//
//   elab::Options opts;  opts.top = "tb";
//   elab::Elaborator el(ast, tokens, sm, strings, tokenValues, opts, diags);
//   if (el.elaborate()) use(el.design);
//
// elaborate() walks the hierarchy from the top modules (12.1.1): a scope per instance,
// generate block, named block, task and function; every declaration with its size;
// every parameter with its final value (ordered, named and defparam overrides, 12.2);
// generate loops, conditionals and case (12.4); arrays of instances (7.1.5, 12.1.2); the
// port bindings of every instance (12.3); implicit nets (4.5). Items that carry
// behaviour are recorded as syntax handles in Design::items.
//
// The same object binds expressions (bindExpr and friends): names resolved, sizes and
// signs by 1364-2005 5.4 and 5.5, into Design::exprs. A client (the digital simulator,
// a compiled back end) binds the expressions of its processes with it. Constant
// expressions, constant functions included (10.4.5), are evaluated by elab::ConstEval
// (elab/eval.h), which reads no run-time state.
//
// Source: src/elab/elaborate.cpp (hierarchy), src/elab/bind.cpp (expressions),
// src/elab/eval.cpp (evaluation), src/elab/const_func.cpp (constant functions).
#pragma once
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "vams/ast/ast.h"
#include "vams/diag/diagnostic.h"
#include "vams/elab/design.h"
#include "vams/elab/systf.h"

namespace vams {
struct TokenValues;
}

namespace vams::elab {

struct Options {
  Options() = default;
  Options(std::string t) : top(std::move(t)) {}   // NOLINT: Options{top}
  std::string top;   // the top-level module (default: every module nobody instantiates)
  // A library map (13.2): the library of each source file (absolute, normalized paths;
  // a file not listed is in `work`), the libraries in declaration order, and the search
  // order the command line gives (13.7.1; empty: the declaration order, then `work`).
  bool libraryMap = false;
  std::unordered_map<std::string, std::string> fileLibrary;
  std::vector<std::string> libraryOrder, searchOrder;
  // Verilog-AMS: the analog math functions (`pow`, `sqrt`, `ln`, ...) are also functions of
  // digital expressions (LRM 4.3), as the 1364 system functions of the same meaning.
  bool analogMath = false;
};

class ConstEval;

struct Elaborator {
  Elaborator(const Ast& a, const TokenStream& t, const SourceManager& s, StringInterner& st, const TokenValues& tv, const Options& o, DiagSink& d);
  virtual ~Elaborator();
  Elaborator(const Elaborator&) = delete;
  Elaborator& operator=(const Elaborator&) = delete;

  // Builds `design`. False when errors were reported. `built`: the hierarchy exists (the
  // errors, if any, are in port bindings or implicit nets, and a client may still bind
  // the Items to report its own).
  bool elaborate();
  bool reportInstanceCycle();
  std::string_view firstDeclared(uint32_t decl) const;   // the first name of a declaration
  bool built = false;
  // A defparam whose target was elaborated before the defparam was reached (IEEE 1364
  // 12.8.1 b: "any defparam statement whose target can be resolved within the hierarchy
  // elaborated so far must have its target resolved and its value applied"): its value, and
  // where it stands. `lateDefparams` is what an elaboration found (by the target's full
  // name); a client elaborates again with them as `presetDefparams`, which give those
  // targets their values from the start (hier/flatten.cpp).
  struct PresetDefparam {
    std::string scopePath;
    uint32_t assign = 0;
    Value value;
  };
  std::unordered_map<std::string, PresetDefparam> presetDefparams, lateDefparams;
  bool collectLateDefparams = false;   // else such a defparam is an error ("names no parameter")

  Design design;
  const Ast& ast;
  const TokenStream& ts;
  const SourceManager& sm;
  StringInterner& strings;
  const TokenValues& values;
  Options elabOptions;
  DiagSink& diags;

  // The design's tables under their short names.
  std::vector<Scope>& scopes = design.scopes;
  std::vector<Decl>& objects = design.objects;
  std::vector<Param>& params = design.params;
  std::vector<Routine>& routines = design.routines;
  std::vector<Expr>& exprs = design.exprs;
  std::vector<uint32_t>& extra = design.extra;
  std::vector<LogicVec>& consts = design.consts;
  std::vector<double>& realConsts = design.realConsts;
  std::vector<Udp>& udps = design.udps;
  std::unordered_map<uint32_t, uint32_t>& moduleDefs = design.moduleDefs;
  std::unordered_map<uint32_t, uint32_t>& udpDefs = design.udpDefs;
  std::vector<uint32_t>& topScopes = design.topScopes;
  std::unordered_map<uint32_t, std::vector<PortInfo>>& modulePorts = design.modulePorts;

  // ---- syntax helpers ----
  std::string_view tokText(uint32_t tok) const;
  Symbol tokSym(uint32_t tok) const;
  std::string_view symText(Symbol s) const { return strings.str(s); }
  DiagSpan span(uint32_t node) const { return tokenSpan(ast, NodeId(node)); }
  NodeKind kind(uint32_t node) const { return ast.kind(NodeId(node)); }
  uint32_t unwrap(uint32_t node) const {
    while (ast.kind(NodeId(node)) == NodeKind::Attributed) node = ast.rhs(NodeId(node));
    return node;
  }
  TokenKind tokKind(uint32_t tok) const { return ts.kind(tok); }

  // ---- diagnostics ----
  // A probing evaluation (is this name a constant index?) reports into a scratch sink.
  DiagSink quietSink;
  uint32_t quiet = 0;
  DiagSink& sink() { return quiet ? quietSink : diags; }
  DiagSink::Builder err(DiagId id, uint32_t node) { return sink().report(id, span(node)); }
  DiagSink::Builder errTok(DiagId id, uint32_t tok) { return sink().report(id, DiagSpan::token(tok)); }

  // ---- arenas ----
  uint32_t addExpr(const Expr& e) {
    exprs.push_back(e);
    return static_cast<uint32_t>(exprs.size() - 1);
  }
  uint32_t addConst(LogicVec v, bool isSigned, uint32_t node, uint8_t moreFlags = 0);
  uint32_t addRealConst(double r, uint32_t node);
  uint32_t addExtra(const std::vector<uint32_t>& list);   // [n, items...]

  // ---- scopes and names (elaborate.cpp) ----
  uint32_t newScope(ScopeKind kind, Symbol name, uint32_t parent, uint32_t defNode);
  bool declare(uint32_t scope, Symbol name, Entity e, uint32_t tok, const char* what);
  Entity lookupLexical(uint32_t scope, Symbol name, uint32_t* foundScope) const { return design.lookupLexical(scope, name, foundScope); }
  Entity lookup(uint32_t scope, Symbol name, uint32_t* foundScope = nullptr) const { return lookupLexical(scope, name, foundScope); }
  struct PathComp {
    bool isIndex;
    uint32_t tok;    // name token
    uint32_t node;   // index expression
  };
  void flattenPath(uint32_t node, std::vector<PathComp>& out) const;
  // Resolves the leading components of a hierarchical name; `used` is how many were
  // consumed (the rest are selects of what was found).
  Entity resolvePath(uint32_t scope, const std::vector<PathComp>& comps, size_t& used, uint32_t* foundScope);
  Entity lookupHier(uint32_t scope, uint32_t node, uint32_t* foundScope = nullptr, bool quiet = false);   // Ident | Member | Index chain
  std::string pathText(uint32_t scope, uint32_t node);   // a hierarchical name as text, constant indices evaluated
  std::string scopePath(uint32_t scope) const { return scopes[scope].path; }
  uint32_t implicitNet(uint32_t scope, uint32_t nameTok);
  void strengthOf(uint32_t strengthNode, uint8_t& s0, uint8_t& s1) const;   // (strong0, weak1) -> 6, 3
  bool checkDriveStrength(uint32_t strengthNode, bool single);
  bool paramContext = false;
  bool eventContext = false;   // binding an event control or a trigger: a named event is allowed (9.7.3)   // evaluating a parameter's value: specparams are not allowed (4.10.3)
  bool evalRange(uint32_t scope, uint32_t rangeNode, Dim& out);

  // ---- hierarchy (elaborate.cpp) ----
  void collectDefinitions();
  void defineUdp(Udp& u);
  uint32_t instantiateModule(uint32_t moduleNode, Symbol instName, uint32_t parent, uint32_t instNode, uint32_t overrides, uint32_t overrideScope);
  void elabModuleItems(uint32_t scope, std::span<const uint32_t> items, bool inGenerate);
  void elabItem(uint32_t scope, uint32_t node, bool inGenerate);
  void declarePorts(uint32_t scope, uint32_t moduleNode);
  void declareData(uint32_t scope, uint32_t node, bool ansiPort = false);
  uint32_t declareObject(uint32_t scope, uint32_t nameTok, Decl proto, bool typeGiven, bool portDecl, bool ansiPort);
  void checkPortExpr(uint32_t scope, uint32_t node);
  uint32_t declareName(uint32_t scope, uint32_t nameTok, Decl proto, bool typeGiven, bool portDecl, bool ansiPort);
  void predeclareBlocks(uint32_t scope, uint32_t stmt);
  uint32_t blockScope(uint32_t scope, uint32_t node, ScopeKind kind);
  void declareBlockItems(uint32_t scope, uint32_t node);
  void registerDefparams(uint32_t scope, std::span<const uint32_t> items);
  std::string defparamPath(uint32_t scope, uint32_t target);   // the full name a defparam target resolves to now (12.5)
  struct DefparamSeen {
    uint32_t scope, assign;
    std::string full;
  };
  std::unordered_map<uint64_t, uint8_t> itemInstances;   // scope << 32 | name: an instance among its items, elaborated or not yet
  std::unordered_set<uint64_t> instanceArrays;   // scope << 32 | name of an array of instances
  std::vector<DefparamSeen> defparamsSeen;   // resolved when their scope was opened: checked again after elaboration (12.8.2)
  void declareParams(uint32_t scope, uint32_t group, bool inPortList);
  void declareRoutine(uint32_t scope, uint32_t node, RoutineKind kind);
  void elabInstance(uint32_t scope, uint32_t node);
  // An instance of a name that is no module and no UDP: a client may elaborate it (true)
  // before it is reported as unknown. The analog hierarchy (src/hier/) elaborates
  // paramsets and SPICE models here.
  virtual bool externalInstance(uint32_t scope, uint32_t node) {
    (void)scope;
    (void)node;
    return false;
  }
  void elabGenerate(uint32_t scope, uint32_t node);
  uint32_t elabGenBlock(uint32_t scope, uint32_t node, Symbol name, bool makeScope);
  void applyTimescale(uint32_t scope, uint32_t moduleNode);
  void bindPorts(uint32_t child);                   // Scope::bindings of a module instance
  void declareImplicitNets();                       // 4.5: names used where a net may be implied
  void implicitNetsIn(uint32_t scope, uint32_t node);
  uint32_t addItem(Item::Kind k, uint32_t scope, uint32_t node, uint32_t aux = 0, uint32_t aux2 = 0);

  // ---- configurations (config.cpp) ----
  struct ConfigRule {
    uint8_t kind = 0;         // 0 default, 1 instance, 2 cell
    std::string path;         // instance: the hierarchical name from the design cell
    Symbol lib, cell;         // cell: the cell (lib empty when omitted)
    bool liblist = false, use = false, useConfig = false;
    Symbol useLib, useCell;
    std::vector<Symbol> libs;   // the liblist
    uint32_t node = 0;
  };
  struct ConfigDef {
    Symbol name;
    uint32_t node = 0;
    std::vector<Symbol> design, designLibs;   // the design cells, and their libraries (0 when not written)
    std::vector<uint32_t> designNodes;
    std::vector<ConfigRule> rules;
  };
  std::vector<ConfigDef> configs;
  uint32_t pendingConfig = kNone32;   // for the next instantiateModule
  std::string pendingConfigPath;
  void collectConfig(uint32_t node);
  uint32_t findConfig(Symbol name) const;
  uint32_t designCell(const ConfigDef& c, size_t i) const;   // the module of a design statement's cell (0: none)
  // Libraries (13.2): a module's library from its source file, the search order without a
  // configuration, the first of `libs` that holds `cell`.
  std::unordered_map<uint64_t, uint32_t> libCells;   // (library, cell) -> its module
  std::unordered_map<uint32_t, Symbol> moduleLibrary;
  Symbol libraryOf(uint32_t moduleNode) const;
  std::vector<Symbol> searchOrder() const;
  uint32_t searchLibraries(const std::vector<Symbol>& libs, Symbol cell) const;
  bool libraryDeclared(Symbol lib) const;
  uint32_t bindCell(uint32_t parent, Symbol modName, Symbol instName, uint32_t at, uint32_t& config, std::string& configPath);

  struct OverrideSet {   // the parameter overrides of one module instance
    uint32_t scope = 0;  // where the values are evaluated
    std::vector<uint32_t> ordered;
    std::vector<std::pair<Symbol, uint32_t>> named;
    std::vector<uint8_t> namedUsed;
    uint32_t nextOrdered = 0;
    uint32_t node = 0;
  };
  std::unordered_map<uint32_t, OverrideSet> overrideSets;                          // module scope -> overrides given by its instance
  std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> paramOverrides;   // full name -> (scope, DefparamAssign) from defparam
  // The system parameters of an instance (Verilog-AMS 6.3.6, 9.18): per module or paramset
  // scope, the values its instance (`#(.$angle(90))`), a defparam (`defparam u.$angle = 90`,
  // over the instance's) or the paramset statements above it (`.$angle = 90;`) give,
  // directly or through an alias (`aliasparam rot = $angle;`). which: 0 $mfactor,
  // 1 $xposition, 2 $yposition, 3 $angle, 4 $hflip, 5 $vflip.
  struct SysAssign {
    uint8_t which = 0;
    uint32_t value = 0, scope = 0;   // the value expression and the scope it is read in
  };
  std::unordered_map<uint32_t, std::vector<SysAssign>> sysAssigns;
  static int systemParamIndex(std::string_view name);
  // Records sysAssigns[scope] from `named` (marking in `used` the entries it takes), the
  // aliases of system parameters `items` declares, and the defparams of `path` (if
  // `defparams`, consumed).
  void systemAssigns(uint32_t scope, std::span<const uint32_t> items, const std::vector<std::pair<Symbol, uint32_t>>& named, uint32_t valueScope, const std::string& path,
                     bool defparams, std::vector<uint8_t>* used);
  std::vector<std::pair<uint32_t, std::string>> presetScopes;                      // a parameter set by a preset defparam -> the defparam's scope path
  std::vector<uint32_t> instanceStack;                                             // module nodes being instantiated (recursion check)
  std::vector<int64_t> genvarVals;                                                 // genvar id -> value while its loop is evaluated
  std::vector<uint8_t> genvarLive;
  std::unordered_map<uint64_t, uint32_t> genConstructOf;   // (scope, block name) -> the generate construct naming it (12.4.2)
  bool nestedConditional = false;
  uint32_t pendingArrayCount = 0;
  std::unordered_set<uint64_t> routinesDeclared;   // (scope, FunctionDecl/TaskDecl node)
  bool strictTop = false;        // no top-level module is an error (a simulation needs one), not a warning
  bool hideUnnamedGen = false;   // resolvePath does not enter an unnamed generate block from outside (12.4.2); a client that reports this itself leaves it off
  std::unordered_set<uint32_t> pendingTops;                 // the names of the top-level modules (12.2.1 defparam paths)                           // instantiateModule of an element of an array of instances                           // elabGenerate of an `else if` / directly nested case
  std::unordered_map<uint32_t, uint32_t> genblkCounter;                            // scope -> generate constructs seen (12.4.3 numbering)
  std::unordered_map<uint64_t, uint32_t> blockScopes;                              // (parent scope, node) -> scope

  // ---- expressions (bind.cpp) ----
  // Binds and sizes an expression. `ctxWidth` 0: self-determined.
  uint32_t bindExpr(uint32_t scope, uint32_t node, uint32_t ctxWidth = 0, bool constant = false);
  uint32_t bindSelf(uint32_t scope, uint32_t node, bool constant);          // names resolved, self-determined widths
  uint32_t fixWidth(uint32_t expr, uint32_t width, bool isSigned);          // propagate a context (5.4.1)
  uint32_t toRealExpr(uint32_t expr);
  uint32_t toVecExpr(uint32_t expr, uint32_t width, bool isSigned);
  uint32_t bindAssignRhs(uint32_t scope, uint32_t node, uint32_t lhsWidth, bool lhsReal);   // right-hand side in an assignment context
  uint32_t bindCondition(uint32_t scope, uint32_t node);
  // A constant expression's value; optionally whether it is signed and whether it is a string.
  bool replicationInConcat = false;   // the Replicate being bound is an operand of a concatenation (5.1.14)
  // When set, the binder records (constant expression, parameter) for every parameter read
  // it folds into a constant: a client can refresh the constant when the parameter changes.
  std::vector<std::pair<uint32_t, uint32_t>>* paramConstsOut = nullptr;
  bool constValue(uint32_t scope, uint32_t node, Value& out, bool quietly = false, bool* isSigned = nullptr, bool* isString = nullptr, uint32_t ctxWidth = 0);
  bool constInt(uint32_t scope, uint32_t node, int64_t& out, const char* what);
  bool isConstExpr(uint32_t expr) const;
  uint32_t literal(uint32_t node);
  uint32_t bindCall(uint32_t scope, uint32_t node, bool constant);
  uint32_t bindSysCall(uint32_t scope, uint32_t node, bool constant, std::string_view as = {});
  // System tasks and functions an application registered through the VPI (IEEE 1364-2005
  // 27.34): a client says which names it has. A user one is bound as EOp::SysCall with
  // a = kUserSys | index; it takes precedence over a built-in of the same name (20.4).
  static constexpr uint32_t kUserSys = elab::kUserSys;
  struct UserSys {
    bool isFunction = false;
    uint32_t width = 32;
    uint8_t flags = 0;    // EF_Signed, EF_Real
    uint32_t index = 0;
  };
  virtual const UserSys* userSystf(std::string_view name) { (void)name; return nullptr; }
  // A call of one was bound: the client records the call site (scope, syntax node).
  virtual void userCallSite(uint32_t scope, uint32_t node, uint32_t index, uint32_t expr) { (void)scope, (void)node, (void)index, (void)expr; }
  uint32_t bindName(uint32_t scope, uint32_t node, bool constant);
  uint32_t errorExpr(uint32_t node) { return addConst(LogicVec::filled(1, Bit::X), false, node); }
  uint32_t finish(uint32_t expr) { return fixWidth(expr, exprs[expr].width, exprs[expr].isSigned()); }   // a self-determined operand
  uint32_t selectOf(uint32_t scope, uint32_t base, Dim range, bool hasRange, const std::vector<PathComp>& comps, size_t from, uint32_t rangeNode, uint32_t node,
                    std::string_view name, bool constant);
  void collectReads(uint32_t expr, std::vector<uint32_t>& objs) const;   // the declarations an expression reads
  std::string unescape(std::string_view literal) const;
  // System task and function arguments (systf_check.cpp): their number and kinds, and
  // the format strings of the display family.
  void checkSystemCall(uint32_t node, uint32_t sysId, const std::vector<uint32_t>& args);
  void checkFormat(uint32_t node, const std::string& name, const std::vector<uint32_t>& args, size_t first, bool single);
  bool isVariableArg(uint32_t expr) const;
  bool inConnectModule(uint32_t scope) const;   // Verilog-AMS 7.6: inside an instance of a `connectmodule`
  bool formatLiteral(uint32_t expr, std::string& out) const;
  bool implicitNetsAllowed = false;   // an undeclared name becomes a scalar net (4.5): port connections, assign targets, gate terminals
  bool sysTaskArgs = false;           // binding the arguments of a system task: scopes and whole arrays may appear
  bool constantContext = false;
  std::unique_ptr<ConstEval> constEval;
};

}  // namespace vams::elab
