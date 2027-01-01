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
// Source, in src/elab: elaborate.cpp (start here: the walk from the top), names.cpp, declarations.cpp, parameters.cpp,
// instances.cpp, generate.cpp, config.cpp, udp.cpp, ports.cpp; bind.cpp, bind_operators.cpp, bind_names.cpp and
// bind_calls.cpp (expressions), eval.cpp (their values), const_func.cpp (constant functions); paramset.cpp and
// analog_consts.cpp (what Verilog-AMS adds).
#pragma once
#include <functional>
#include <memory>
#include <optional>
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
  Options(std::string t) : top(std::move(t)) {}  // NOLINT: Options{top}
  // the top-level module or configuration (`[library.]cell[:config]`; default: every module nobody instantiates)
  std::string top;
  // A library map (13.2): the library of a source file (an absolute, normalized path; "": the
  // map names none; `other`: a second library that matches as well), the libraries in
  // declaration order, and the search order the command line gives (13.7.1; empty: the
  // declaration order, then `work`).
  bool libraryMap = false;
  std::function<std::string(const std::string& path, std::string& other)> libraryOfFile;
  std::vector<std::string> libraryOrder, searchOrder;
  // Files the command line gives as libraries (-y, -v): their cells define what the design
  // needs and the sources do not define; they are not top-level modules (absolute, normalized paths).
  std::unordered_set<std::string> libraryFiles;
  // Verilog-AMS: the analog math functions (`pow`, `sqrt`, `ln`, ...) are also functions of
  // digital expressions (LRM 4.3), as the 1364 system functions of the same meaning.
  bool analogMath = false;
  // Verilog-AMS: the parameters of the top level that the run sets ($param_given)
  const std::unordered_set<std::string>* givenAtTop = nullptr;
  // --delay-mode: Scope::delayMode of every module, before the directives of the source; 0: these
  uint8_t delayMode = 0;
};

class ConstEval;

struct Elaborator {
  Elaborator(const Ast& a, const TokenStream& t, const SourceManager& s, StringInterner& st, const TokenValues& tv,
             const Options& o, DiagSink& d);
  virtual ~Elaborator();
  Elaborator(const Elaborator&) = delete;
  Elaborator& operator=(const Elaborator&) = delete;

  // Builds `design`. False when errors were reported. `built`: the hierarchy exists (the
  // errors, if any, are in port bindings or implicit nets, and a client may still bind
  // the Items to report its own).
  bool elaborate();
  bool reportInstanceCycle();
  std::vector<uint32_t> elaborationOrder(std::span<const uint32_t> tops) const;
  bool defparamsMoved();
  void checkUnusedDefparams();
  void checkTimescales();
  void checkAttributes();
  std::string_view firstDeclared(uint32_t decl) const;  // the first name of a declaration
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
    bool isSigned = false, isString = false;  // of the value, for a parameter without a type
    bool fromSimulator = false;               // Param::fromSimulator
  };
  std::unordered_map<std::string, PresetDefparam> presetDefparams, lateDefparams;
  bool lateAsPreset() const;  // none is new, and none has another value than it was preset to
  // False: elaborate() finds them itself, elaborating plain modules on the side. A client whose hierarchy
  // has more than modules (paramsets, SPICE models) sets it and does the rounds.
  bool collectLateDefparams = false;
  bool defparamsReachBack() const;
  std::unordered_map<std::string, PresetDefparam> settledDefparams() const;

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
  GrowOnly<Expr>& exprs = design.exprs;
  GrowOnly<uint32_t>& extra = design.extra;
  GrowOnly<LogicVec>& consts = design.consts;
  GrowOnly<double>& realConsts = design.realConsts;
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
  uint32_t addExtra(const std::vector<uint32_t>& list);  // [n, items...]

  // ---- scopes and names (names.cpp) ----
  uint32_t newScope(ScopeKind kind, Symbol name, uint32_t parent, uint32_t defNode);
  void declarePrimitive(uint32_t scope, uint32_t body);
  bool declare(uint32_t scope, Symbol name, Entity e, uint32_t tok, const char* what);
  Entity lookupLexical(uint32_t scope, Symbol name, uint32_t* foundScope) const {
    return design.lookupLexical(scope, name, foundScope);
  }
  Entity lookup(uint32_t scope, Symbol name, uint32_t* foundScope = nullptr) const {
    return lookupLexical(scope, name, foundScope);
  }
  struct PathComp {
    bool isIndex;
    uint32_t tok;   // name token
    uint32_t node;  // index expression
  };
  void flattenPath(uint32_t node, std::vector<PathComp>& out) const;
  // Resolves the leading components of a hierarchical name; `used` is how many were
  // consumed (the rest are selects of what was found).
  Entity resolvePath(uint32_t scope, const std::vector<PathComp>& comps, size_t& used, uint32_t* foundScope);
  Entity lookupHier(uint32_t scope, uint32_t node, uint32_t* foundScope = nullptr,
                    bool quiet = false);                // Ident | Member | Index chain
  std::string pathText(uint32_t scope, uint32_t node);  // a hierarchical name as text, constant indices evaluated
  std::string scopePath(uint32_t scope) const { return scopes[scope].path; }
  uint32_t implicitNet(uint32_t scope, uint32_t nameTok);
  void strengthOf(uint32_t strengthNode, uint8_t& s0, uint8_t& s1) const;  // (strong0, weak1) -> 6, 3
  bool checkDriveStrength(uint32_t strengthNode, bool single);
  bool rangeContext = false;  // evaluating the range of a declaration: no specparams (4.10.3)
  bool paramContext = false;  // evaluating a parameter's value: no specparams either
  bool eventContext = false;  // binding an event control or a trigger: a named event is allowed (9.7.3)
  bool evalRange(uint32_t scope, uint32_t rangeNode, Dim& out);
  bool evalDeclRange(uint32_t scope, uint32_t rangeNode, Dim& out);

  // ---- hierarchy (elaborate.cpp, declarations.cpp, parameters.cpp, instances.cpp, generate.cpp) ----
  void collectDefinitions();
  void defineUdp(Udp& u);
  uint32_t instantiateModule(uint32_t moduleNode, Symbol instName, uint32_t parent, uint32_t instNode,
                             uint32_t overrides, uint32_t overrideScope);
  void elabModuleItems(uint32_t scope, std::span<const uint32_t> items, bool inGenerate);
  void elabItem(uint32_t scope, uint32_t node, bool inGenerate);
  void declarePorts(uint32_t scope, uint32_t moduleNode);
  void defaultCharge(Decl& d) const;
  void declareData(uint32_t scope, uint32_t node, bool ansiPort = false);
  struct DataDecl {  // a declaration of data while its parts are read
    Decl proto;      // what every name of it has
    uint32_t node = 0;
    TokenKind keyword = TokenKind::Eof;  // the first word
    bool typeGiven = false;              // it says what kind of net or variable, not only a direction
    uint32_t strengthNode = 0, vectoredNode = 0;
    bool anyInit = false;
  };
  DataDecl startDecl(uint32_t scope, uint32_t node);
  void applyModifier(DataDecl& d, uint32_t modifier);
  bool rangeNamesDeclared(uint32_t decl, uint32_t rangeNode);
  void declareItem(DataDecl& d, uint32_t item, bool ansiPort);
  void initialise(uint32_t id, uint32_t item, uint32_t init, uint32_t strengthNode);
  uint32_t declareObject(uint32_t scope, uint32_t nameTok, Decl proto, bool typeGiven, bool portDecl, bool ansiPort);
  void checkPortExpr(uint32_t scope, uint32_t node);
  void portParts(uint32_t scope, uint32_t node, std::vector<PortPart>& out);
  uint32_t declareName(uint32_t scope, uint32_t nameTok, Decl proto, bool typeGiven, bool portDecl, bool ansiPort);
  void predeclareBlocks(uint32_t scope, uint32_t stmt);
  uint32_t blockScope(uint32_t scope, uint32_t node, ScopeKind kind);
  void declareBlockItems(uint32_t scope, uint32_t node);
  void registerDefparams(uint32_t scope, std::span<const uint32_t> items);
  std::string defparamPath(uint32_t scope, uint32_t target);  // the full name a defparam target resolves to now (12.5)
  struct DefparamSeen {
    uint32_t scope, assign;
    std::string full;
  };
  // scope << 32 | name: an instance among its items, elaborated or not yet
  std::unordered_map<uint64_t, uint8_t> itemInstances;
  std::unordered_set<uint64_t> instanceArrays;  // scope << 32 | name of an array of instances
  // resolved when their scope was opened: checked again after elaboration (12.8.2)
  std::vector<DefparamSeen> defparamsSeen;
  void declareParams(uint32_t scope, uint32_t group, bool inPortList);
  void declareSpecparams(uint32_t scope, uint32_t block);
  struct ParamType {  // what a parameter declaration says of its type
    TokenKind type = TokenKind::Eof;
    bool isSigned = false, hasRange = false;
    Dim range;
    bool isReal() const { return type == TokenKind::KwReal || type == TokenKind::KwRealtime; }
    bool isWord() const { return type == TokenKind::KwInteger || type == TokenKind::KwTime; }
    // The bits of the parameter; 0: as many as its value has (4.10.1).
    uint32_t width() const {
      return isReal()                       ? 0
             : type == TokenKind::KwInteger ? 32
             : type == TokenKind::KwTime    ? 64
             : hasRange                     ? range.size()
                                            : 0;
    }
  };
  struct ParamSource {
    uint32_t node = 0, scope = 0;            // the expression, and where it is read
    const PresetDefparam* preset = nullptr;  // ... or its value, known already
  };
  struct ParamValue {
    Value value;
    bool isSigned = false, isString = false;
  };
  ParamSource paramSource(Param& p, bool overridable);
  bool evalParam(const ParamType& type, bool specparam, const ParamSource& from, Param& p, ParamValue& out);
  void storeParam(const ParamType& type, const ParamValue& from, Param& p);
  void declareRoutine(uint32_t scope, uint32_t node, RoutineKind kind);
  void elabInstance(uint32_t scope, uint32_t node);
  bool selectTops(std::vector<uint32_t>& tops, uint32_t& config);
  // An instance of a name that is no module and no UDP: a client may elaborate it (true)
  // before it is reported as unknown. The analog hierarchy (src/hier/) elaborates
  // paramsets and SPICE models here.
  virtual bool externalInstance(uint32_t scope, uint32_t node) {
    (void)scope;
    (void)node;
    return false;
  }
  void elabGenerate(uint32_t scope, uint32_t node);
  void elabGenerateLoop(uint32_t scope, uint32_t node, uint32_t number);
  uint32_t loopGenvar(uint32_t scope, uint32_t init, uint32_t step);
  uint32_t chosenGenCase(uint32_t scope, uint32_t node);
  void elabGenBlock(uint32_t scope, uint32_t node, Symbol name, bool makeScope);
  void elabGenItems(uint32_t scope, uint32_t body);
  uint32_t genLabel(uint32_t block) const;
  Symbol genBlockName(uint32_t scope, uint32_t block, uint32_t number);
  bool claimBlockNames(uint32_t scope, uint32_t node);
  void applyTimescale(uint32_t scope, uint32_t moduleNode);
  std::unordered_map<uint32_t, uint32_t> directivesOf;  // module node -> the first scope that has its directives
  void takeOverrides(uint32_t scope, Symbol instName, uint32_t overrides, uint32_t overrideScope);
  void resolveAliasedOverrides(uint32_t scope, std::span<const uint32_t> items);
  void checkInstance(uint32_t scope);
  void bindPorts(uint32_t child);  // Scope::bindings of a module instance
  void declareImplicitNets();      // 4.5: names used where a net may be implied
  void implicitNetsIn(uint32_t scope, uint32_t node);
  // (scope, expression): connections of a client's externalInstance, in which a net may be implied
  std::vector<std::pair<uint32_t, uint32_t>> alsoImplicit;
  uint32_t addItem(Item::Kind k, uint32_t scope, uint32_t node, uint32_t aux = 0, uint32_t aux2 = 0);

  // ---- configurations (config.cpp) ----
  struct ConfigRule {
    uint8_t kind = 0;  // 0 default, 1 instance, 2 cell
    std::string path;  // instance: the hierarchical name from the design cell
    Symbol lib, cell;  // cell: the cell (lib empty when omitted)
    bool liblist = false, use = false, useConfig = false;
    Symbol useLib, useCell;
    std::vector<Symbol> libs;  // the liblist
    uint32_t node = 0;
    mutable bool matched = false;  // instance: the design has it
  };
  struct ConfigDef {
    Symbol name, library;
    uint32_t node = 0;
    std::vector<Symbol> design, designLibs;  // the design cells, and their libraries
    std::vector<uint32_t> designNodes;
    std::vector<ConfigRule> rules;
  };
  std::vector<ConfigDef> configs;
  // For the next instantiateModule: the configuration that applies below it, its name there, its library list.
  uint32_t pendingConfig = kNone32;
  std::string pendingConfigPath;
  const ConfigRule* pendingLiblist = nullptr;
  // configured module, generate block -> the rule whose liblist it was given
  std::unordered_map<uint32_t, const ConfigRule*> scopeLiblist;
  // (config, path): instances it binds to another config
  std::vector<std::pair<uint32_t, std::string>> configBoundElsewhere;
  struct Cell {  // a module (its node) or a primitive (its index in udps)
    uint32_t module = 0, udp = kNone32;
    Symbol library;
    explicit operator bool() const { return module != 0 || udp != kNone32; }
  };
  bool cellRef(uint32_t node, Symbol& lib, Symbol& cell);
  void collectConfig(uint32_t node);
  void definedTwice(uint32_t node, const char* what, Symbol name);
  uint32_t findConfig(Symbol lib, Symbol name) const;       // lib 0: in any library
  uint32_t designCell(const ConfigDef& c, size_t i) const;  // the module of a design statement's cell (0: none)
  const ConfigRule* ownLiblist(const ConfigDef& c, const std::string& path, Symbol cell) const;
  const ConfigRule* rootLiblist(const ConfigDef& c, const std::string& path, Symbol cell) const;
  Cell bindCell(uint32_t parent, Symbol modName, Symbol instName, uint32_t at, bool& reported);
  void checkConfigRules();
  // Libraries (13.2): a cell's library from its source file, the search order without a
  // configuration, the first of `libs` that holds `cell`.
  std::unordered_map<uint64_t, uint32_t> libCells, libUdps;  // (library, cell) -> its module; its primitive
  std::unordered_map<uint32_t, Symbol> moduleLibrary;
  mutable std::unordered_map<uint32_t, Symbol> fileLibraries;  // FileId -> the library its cells are in
  Symbol libraryOf(uint32_t node) const;
  std::string fileOf(uint32_t node) const;
  std::vector<Symbol> searchOrder() const;
  Cell findCell(std::span<const Symbol> libs, Symbol cell) const;
  bool libraryDeclared(Symbol lib) const;

  struct OverrideSet {   // the parameter overrides of one module instance
    uint32_t scope = 0;  // where the values are evaluated
    std::vector<uint32_t> ordered;
    std::vector<std::pair<Symbol, uint32_t>> named;
    std::vector<uint8_t> namedUsed;
    uint32_t nextOrdered = 0;
    uint32_t node = 0;
    std::vector<uint32_t> byName;  // the indexes of `named`, by name; of one name, as written (sortNames)
    void sortNames();              // after every change of a name: a model card gives hundreds
    std::span<const uint32_t> of(Symbol name) const;
  };
  std::unordered_map<uint32_t, OverrideSet> overrideSets;  // module scope -> overrides given by its instance
  struct DefparamValue {
    uint32_t scope = 0, assign = 0;  // where the DefparamAssign is evaluated, and it
    bool used = false;               // a parameter took it
    bool pending() const { return !used; }
  };
  std::unordered_map<std::string, DefparamValue> paramOverrides;  // by the target's full name
  bool laterInText(uint32_t a, uint32_t b) const { return ast.mainToken(NodeId(a)) > ast.mainToken(NodeId(b)); }
  // The system parameters of an instance (Verilog-AMS 6.3.6, 9.18): per module or paramset
  // scope, the values its instance (`#(.$angle(90))`), a defparam (`defparam u.$angle = 90`,
  // over the instance's) or the paramset statements above it (`.$angle = 90;`) give,
  // directly or through an alias (`aliasparam rot = $angle;`). which: 0 $mfactor,
  // 1 $xposition, 2 $yposition, 3 $angle, 4 $hflip, 5 $vflip.
  struct SysAssign {
    uint8_t which = 0;
    uint32_t value = 0, scope = 0;  // the value expression and the scope it is read in
  };
  std::unordered_map<uint32_t, std::vector<SysAssign>> sysAssigns;
  static int systemParamIndex(std::string_view name);
  // Records sysAssigns[scope] from `named` (marking in `used` the entries it takes), the
  // aliases of system parameters `items` declares, and the defparams of `path` (if
  // `defparams`, consumed).
  void systemAssigns(uint32_t scope, std::span<const uint32_t> items,
                     const std::vector<std::pair<Symbol, uint32_t>>& named, uint32_t valueScope,
                     const std::string& path, bool defparams, std::vector<uint8_t>* used);
  // a parameter set by a preset defparam -> the defparam's scope path
  std::vector<std::pair<uint32_t, std::string>> presetScopes;
  struct NestedInstance {
    uint32_t module = 0;     // its node
    bool generated = false;  // the instance is in a generate block
  };
  std::vector<NestedInstance> instanceStack;  // the instances being elaborated, each inside the one before
  bool recursionReported = false;
  bool endlessInstances(uint32_t module, uint32_t parent) const;
  std::vector<int64_t> genvarVals;  // genvar id -> value while its loop is evaluated
  std::vector<uint8_t> genvarLive;
  // (scope, block name) -> the generate construct naming it (12.4.2)
  std::unordered_map<uint64_t, uint32_t> genConstructOf;
  bool nestedConditional = false;  // elabGenerate of an `else if` or a directly nested case
  uint32_t pendingArrayCount = 0;  // instantiateModule of an element of an array of instances: how many there are
  std::unordered_set<uint64_t> routinesDeclared;  // (scope, FunctionDecl/TaskDecl node)
  bool strictTop = false;  // no top-level module is an error (a simulation needs one), not a warning
  // resolvePath does not enter an unnamed generate block from outside (12.4.2); a client that reports this itself
  // leaves it off
  bool hideUnnamedGen = false;
  std::unordered_set<uint32_t> pendingTops;  // the names of the top-level modules (12.2.1 defparam paths)
  // module or block node -> the names it declares that look like `genblk<n>`
  std::unordered_map<uint32_t, std::vector<uint32_t>> genblkNames;
  const std::vector<uint32_t>& declaredGenblks(uint32_t defNode);
  std::unordered_map<uint32_t, uint32_t> genblkCounter;  // scope -> generate constructs seen (12.4.3 numbering)
  std::unordered_map<uint64_t, uint32_t> blockScopes;    // (parent scope, node) -> scope

  // ---- expressions (bind*.cpp) ----
  // Binds and sizes an expression. `ctxWidth` 0: self-determined.
  uint32_t bindExpr(uint32_t scope, uint32_t node, uint32_t ctxWidth = 0, bool constant = false);
  uint32_t bindSelf(uint32_t scope, uint32_t node, bool constant);  // names resolved, self-determined widths
  uint32_t fixWidth(uint32_t expr, uint32_t width, bool isSigned);  // propagate a context (5.4.1)
  uint32_t toRealExpr(uint32_t expr);
  uint32_t toVecExpr(uint32_t expr, uint32_t width, bool isSigned);
  uint32_t neededBits(uint32_t expr) const;
  std::unordered_set<uint32_t> warned_;  // right-hand sides the lint `truncation` has named: once, not per instance
  uint32_t bindAssignRhs(uint32_t scope, uint32_t node, uint32_t lhsWidth, bool lhsReal,
                         bool lhsString = false);  // right-hand side in an assignment context
  uint32_t bindCondition(uint32_t scope, uint32_t node);
  // The expressions of a case statement or a generate-case (9.5, 12.4.2) in one context: the selector, then
  // those of the items in source order.
  std::vector<uint32_t> bindCase(uint32_t scope, uint32_t node, bool constant);
  // A constant expression's value; optionally whether it is signed and whether it is a string.
  bool replicationInConcat = false;  // the Replicate being bound is an operand of a concatenation (5.1.14)
  // When set, the binder records (constant expression, parameter) for every parameter read
  // it folds into a constant: a client can refresh the constant when the parameter changes.
  std::vector<std::pair<uint32_t, uint32_t>>* paramConstsOut = nullptr;
  bool constValue(uint32_t scope, uint32_t node, Value& out, bool quietly = false, bool* isSigned = nullptr,
                  bool* isString = nullptr, uint32_t ctxWidth = 0);
  bool evalConst(uint32_t expr, Value& out);  // a bound constant expression; false: an error was reported
  bool constInt(uint32_t scope, uint32_t node, int64_t& out, const char* what);
  bool isConstExpr(uint32_t expr,
                   bool (*pure)(uint32_t function) = nullptr) const;  // `pure`: the system functions that count
  uint32_t literal(uint32_t node);
  uint32_t readLiteral(uint32_t node);
  // A literal is read once, not per instance: its row, a copy for each use, and one constant for all of them and one
  // per width a context extends it to. (The constant of a parameter is its own: an SDF file changes it.)
  std::vector<uint32_t> literalOf_;  // per syntax node: its row of literals_, or kNone32
  std::vector<Expr> literals_;
  std::unordered_map<uint64_t, uint32_t> extended_;  // (constant, width, extended with its top bit) -> constant
  bool declareCalledFunction(uint32_t scope, uint32_t nameTok, uint32_t found);
  uint32_t bindCall(uint32_t scope, uint32_t node, bool constant);
  Entity calledFunction(uint32_t scope, uint32_t node, std::string& name, std::span<const uint32_t>& args);
  uint32_t bindAbsMinMax(uint32_t scope, uint32_t node, std::string_view name, bool constant);
  bool hasCall(uint32_t node) const;  // whether an expression calls a function
  uint32_t bindSysCall(uint32_t scope, uint32_t node, bool constant, std::string_view as = {});
  std::vector<uint32_t> bindSysArgs(uint32_t scope, uint32_t node, bool constant, const char* noStrings = nullptr);
  bool driverAccessAllowed(uint32_t scope, uint32_t node, std::string_view name);
  double timeScaleRatio(uint32_t scope, uint32_t value);  // $scale
  // System tasks and functions an application registered through the VPI (IEEE 1364-2005
  // 27.34): a client says which names it has. A user one is bound as EOp::SysCall with
  // a = kUserSys | index; it takes precedence over a built-in of the same name (20.4).
  static constexpr uint32_t kUserSys = elab::kUserSys;
  struct UserSys {
    bool isFunction = false;
    uint32_t width = 32;
    uint8_t flags = 0;  // EF_Signed, EF_Real
    uint32_t index = 0;
  };
  virtual const UserSys* userSystf(std::string_view name) {
    (void)name;
    return nullptr;
  }
  uint32_t bindUserSysCall(uint32_t scope, uint32_t node, const UserSys& u, std::string_view name, bool constant);
  // A call of one was bound: the client records the call site (scope, syntax node).
  virtual void userCallSite(uint32_t scope, uint32_t node, uint32_t index, uint32_t expr) {
    (void)scope, (void)node, (void)index, (void)expr;
  }
  // One operator or construct each (bind_operators.cpp).
  uint32_t bindUnary(uint32_t scope, uint32_t node, bool constant);
  uint32_t bindBinary(uint32_t scope, uint32_t node, bool constant);
  uint32_t bindTernary(uint32_t scope, uint32_t node, bool constant);
  uint32_t bindConcat(uint32_t scope, uint32_t node, bool constant);
  uint32_t bindReplicate(uint32_t scope, uint32_t node, bool constant);
  bool replicationCount(uint32_t scope, uint32_t node, uint64_t& n);
  uint32_t realOperand(uint32_t node);  // reports a real operand of the operator `node`
  // Names (bind_names.cpp). A use of one in an expression: `path` without the part-select `rangeNode`, its
  // components, how many of them name the declaration, and the scope it was found in.
  struct NameUse {
    uint32_t node = 0, path = 0, rangeNode = 0;
    std::vector<PathComp> comps;
    size_t used = 0;
    uint32_t found = kNone32;
    std::string name;
    bool constant = false;
    bool impliesNet = false;  // a name declared nowhere is a net (4.5)
  };
  bool readUse(uint32_t node, NameUse& use) const;
  Entity resolveUse(uint32_t scope, NameUse& use);
  uint32_t bindName(uint32_t scope, uint32_t node, bool constant);
  Entity undeclaredName(uint32_t scope, NameUse& use);
  uint32_t bindObject(uint32_t scope, const NameUse& use, uint32_t id);
  uint32_t bindParam(uint32_t scope, const NameUse& use, uint32_t id);
  bool eventUsable(uint32_t scope, const NameUse& use, const Decl& event);
  void eventDeclared(uint32_t scope, uint32_t node, const Decl& event);
  uint32_t errorExpr(uint32_t node) { return addConst(LogicVec::filled(1, Bit::X), false, node); }
  // The type string (Verilog-AMS 3.3): a literal becomes one where an operand is one.
  bool isString(uint32_t expr) const { return (exprs[expr].flags & EF_StrId) != 0; }
  bool isStringLike(uint32_t expr) const;  // a string, a string literal, or a concatenation of literals
  uint32_t toStringExpr(uint32_t expr);
  uint32_t stringCall(Sys f, const std::vector<uint32_t>& args, uint32_t node);
  uint32_t noString(uint32_t expr, const char* where);  // an operand that cannot be a string
  uint32_t finish(uint32_t expr) {
    return fixWidth(expr, exprs[expr].width, exprs[expr].isSigned());
  }  // a self-determined operand
  bool partSelect(uint32_t scope, uint32_t rangeNode, Dim range, std::string_view name, int32_t& low, uint32_t& width);
  bool indexedSelect(uint32_t scope, uint32_t rangeNode, std::string_view name, bool constant, uint32_t& index,
                     uint32_t& width, bool& down);
  bool integralIndex(uint32_t index, std::string_view name);  // reports a real one (4.8.1)
  uint32_t selectOf(uint32_t scope, uint32_t base, Dim range, bool hasRange, const std::vector<PathComp>& comps,
                    size_t from, uint32_t rangeNode, uint32_t node, std::string_view name, bool constant);
  // What Verilog-AMS adds to the constants of the hierarchy (analog_consts.cpp).
  std::span<const uint32_t> paramDimensions(
      uint32_t param) const;  // the Ranges of an array parameter (LRM 3.4.4), else none
  uint32_t bindParamElement(uint32_t scope, uint32_t param, std::span<const PathComp> selects, uint32_t node);
  uint32_t bindHierarchyDetection(uint32_t scope, uint32_t node,
                                  std::string_view name);  // $param_given, $port_connected (LRM 9.19)
  double systemParamValue(uint32_t scope, int which);
  uint32_t constantDraw(uint32_t scope, uint32_t node, uint32_t function);
  uint32_t ownSeeds = 0;  // calls of $arandom and $rdist_* with a constant seed bound so far
  bool portConnected(uint32_t module, Symbol port);
  // Whether a parameter's value takes something from $simparam (LRM 9.15), itself or through a parameter that does.
  bool asksSimulator(uint32_t scope, uint32_t node);
  static constexpr uint8_t kLooked = 1, kSimparam = 2, kNames = 4;
  uint8_t simulatorParts(uint32_t node);
  std::vector<uint8_t> partsOf_;  // per syntax node: what simulatorParts found, 0 not looked yet
  bool anyFromSimulator = false;  // whether a parameter so far is Param::fromSimulator
  void collectReads(uint32_t expr, std::vector<uint32_t>& objs) const;  // the declarations an expression reads
  std::string unescape(std::string_view literal) const;
  // System task and function arguments (systf_check.cpp): their number and kinds, and
  // the format strings of the display family.
  void checkSystemCall(uint32_t node, uint32_t sysId, const std::vector<uint32_t>& args);
  void checkLogicArray(uint32_t node, const std::string& name, const std::vector<uint32_t>& args);
  void checkFormat(uint32_t node, const std::string& name, const std::vector<uint32_t>& args, size_t first,
                   bool single);
  bool isVariableArg(uint32_t expr) const;
  bool inConnectModule(uint32_t scope) const;  // Verilog-AMS 7.6: inside an instance of a `connectmodule`
  bool formatLiteral(uint32_t expr, std::string& out) const;
  // an undeclared name becomes a scalar net (4.5): port connections, assign targets, gate terminals
  bool implicitNetsAllowed = false;
  bool routineArgs = false;        // ... and tasks and functions by name ($list, $scope)
  bool getpatternAllowed = false;  // binding the right-hand side of `assign {scalar nets} = ...` (1364-2005 Annex C.2)
  bool sysTaskArgs = false;        // binding the arguments of a system task: scopes and whole arrays may appear
  bool constantContext = false;
  std::unique_ptr<ConstEval> constEval;
};

}  // namespace vams::elab
