// The split of a mixed-signal design (LRM chapter 7) into its analog and its digital program: the class that
// does it. Private to src/mixed/; mixed.h says what the two programs are, split() in split.cpp is the order of
// the work. The members are defined by subject:
//   modules.cpp           what each module declares, assigns and reads, in which context (ModuleInfo)
//   rules.cpp             the rules of the two contexts (VA14xx)
//   analog_program.cpp    the analog program: digital behaviour goes, events and probes become variables
//   discrete_reads.cpp    ... and what a read of a discrete object becomes in it
//   digital_program.cpp   the digital program: analog blocks go, real-valued nets become nets of 64 bits
//   program_edits.cpp     what both write their tokens with
//
// Domains (LRM 7.2, 7.3): a net is continuous when its discipline has the continuous
// domain (or binds natures), discrete otherwise; a variable is continuous when an analog
// block assigns it, discrete when a digital process does (both: an error). An analog
// block reads a discrete object through a cell `<name>$mxd` of the analog program; a
// digital process reads a continuous variable directly (the runner writes it); a digital
// probe `V(a)` becomes the real `mx$v<k>` of the digital program, fed by the analog
// program's `mx$p<k>`; an analog event in a digital event control becomes the named event
// `mx$a<k>`, triggered by the count in `mx$c<k>`; a digital event in an analog event
// control is counted by `mx$n<k>` in the digital program and seen as the flag `mx$f<k>`.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../hier/token_extent.h"
#include "mixed_impl.h"
#include "rewriter.h"
#include "vams/driver/compilation.h"

namespace vams::mixed {

// ---- what the analysis knows of a module ---------------------------------------------------------
enum class Domain : uint8_t { None, Continuous, Discrete };

struct DeclInfo {
  enum Kind : uint8_t { Net, Var, Event, Param, Genvar, Branch } kind = Net;
  TK type = TK::KwWire;  // Var: reg, integer, real, time, realtime, string
  bool vector = false, array = false;
  std::string discipline;
  bool port = false;
  bool assignedA = false, assignedD = false, readA = false, readD = false;
  bool assignedAFree = false;  // assigned by an analog block outside any analog event statement
  bool digitalEvent = false;   // a digital event control waits on it (7.3.6.1: an A2D event per assignment)
  uint32_t wrealRange = 0;     // the Range of a vector of wreal, 0: none
  uint32_t node = 0;           // the declaration item
  uint32_t tok = 0;            // the name's token
  uint32_t assignTokA = 0, assignTokD = 0;  // the first assignment in each context (0: none, or in the declaration)
  uint32_t scope = 0;       // the generate block that declares it (ModuleInfo::Leaf::scope), 0: the module
  uint32_t netDeclTok = 0;  // the main token of its net declaration (`wire p;`), if any
};

struct ModuleInfo {
  uint32_t node = 0;
  std::string name;
  bool connectModule = false;
  std::vector<uint32_t> items;     // unwrapped module items
  std::vector<uint32_t> rawItems;  // as listed (Attributed kept)
  std::unordered_map<std::string, DeclInfo> decls;
  bool analog = false, digital = false;  // has analog blocks / digital behaviour
  bool relevantA = false;                // kept in the analog program
  uint32_t headerSemi = 0, endTok = 0;
  std::vector<std::string> ports;  // in the order of the header
  std::unordered_set<std::string> analogFunctions, digitalFunctions;
  // task or function -> which arguments it assigns (output, inout)
  std::unordered_map<std::string, std::vector<bool>> writes;
  struct Leaf {
    uint32_t node, a, b;  // an item inside a generate construct and its tokens
    // the generate block it is in (its node; the item itself where it is written without begin-end), 0: the module's own scope
    uint32_t scope = 0;
    bool bare = false;  // the body of a generate construct without begin-end
  };
  std::vector<Leaf> genLeaves;
};

bool isDigitalBehaviour(NodeKind k);  // a process, an assignment, a primitive, a specify block

struct Splitter {
  Compilation& c;
  const Ast& ast;
  const TokenStream& ts;
  std::shared_ptr<MixedDesign> md = std::make_shared<MixedDesign>();
  Splitter(Compilation& comp) : c(comp), ast(comp.ast), ts(comp.tokens) {}

  // The steps, in this order.
  void analyseAll();
  void keepAnalogModules();
  void listDigitalModules();
  void buildAnalog(Rewriter& rw);  // numbers the links both programs share
  void buildDigital(Rewriter& rw);

  // ---- the source ----
  std::unordered_map<std::string, Domain> disciplines;
  std::unordered_set<std::string> access;  // access functions of the natures
  std::vector<ModuleInfo> modules;
  std::unordered_map<std::string, size_t> moduleIndex;
  std::unordered_set<std::string> udps, paramsets;
  std::vector<uint32_t> rootItems;
  hier::TokenExtents extents{ast, ts};
  std::string text(uint32_t tok) const {
    return std::string(identName(tokenText(ts, c.sm, tok)));
  }  // `\q ` is the name q (IEEE 1364 3.7.1)
  NodeKind kind(uint32_t n) const { return ast.kind(NodeId(n)); }
  uint32_t mainTok(uint32_t n) const { return ast.mainToken(NodeId(n)); }
  uint32_t lhs(uint32_t n) const { return ast.lhs(NodeId(n)); }
  uint32_t rhs(uint32_t n) const { return ast.rhs(NodeId(n)); }
  std::span<const uint32_t> list(uint32_t n) const { return ast.list(NodeId(n)); }
  uint32_t unwrap(uint32_t n) const {
    while (n && kind(n) == NodeKind::Attributed) n = rhs(n);
    return n;
  }
  DiagSink::Builder report(DiagId id, uint32_t node) { return c.diags.report(id, tokenSpan(ast, NodeId(node))); }
  uint32_t matching(uint32_t t) const { return extents.matching(t); }
  uint32_t exprStart(uint32_t n) const { return extents.expression(n).first; }
  uint32_t exprEnd(uint32_t n) const { return extents.expression(n).last; }

  // ---- declarations and their domains (modules.cpp) ----
  uint32_t declScope = 0;  // the generate block being read (ModuleInfo::Leaf::scope)
  void readGlobals();
  void readDecl(ModuleInfo& m, uint32_t n);
  void declareList(ModuleInfo& m, uint32_t n, DeclInfo proto);
  void declare(ModuleInfo& m, uint32_t nameTok, DeclInfo d);
  void mergeWrealNets();
  void declareImplicit(ModuleInfo& m, uint32_t item);
  Domain domainOf(const std::string& discipline) const;
  Domain netDomain(const DeclInfo& d) const;
  // A real-valued net (LRM 3.7): `wreal` is no discipline of the design.
  bool isWreal(const DeclInfo& d) const {
    return d.kind == DeclInfo::Net && d.discipline == "wreal" && !disciplines.count("wreal");
  }
  void wrealVector(DeclInfo& d) const;
  bool discreteRead(const DeclInfo& d) const;
  bool isAccess(uint32_t call) const;
  static bool isAnalogEventFn(const std::string& f) {
    return f == "cross" || f == "above" || f == "timer" || f == "absdelta";
  }
  bool digitalEventItem(ModuleInfo& m, uint32_t item);
  bool isDigitalRoutine(uint32_t u) const;
  // A bound or a width that is known here.
  bool constInt(uint32_t n, int64_t& v) const;
  bool boundValue(const ModuleInfo* m, uint32_t n, int64_t& v, int depth = 0, bool defaults = false) const;
  bool paramsFixed(const ModuleInfo& m) const;
  int64_t vectorWidth(const DeclInfo& d, const ModuleInfo* m = nullptr) const;
  uint32_t rangeOf(const DeclInfo& d) const;
  std::vector<uint32_t> dimensionsOf(const DeclInfo& d) const;
  // The value of a net declaration assignment, `wire w = a & b;`, `wreal y = 2.0 * x;`: a continuous assignment
  // (IEEE 1364-2005 6.1.1). `ch`: a child of the declaration; 0: it assigns none.
  uint32_t netAssignment(uint32_t decl, uint32_t ch) const;
  bool assignsNets(uint32_t decl) const;
  bool isWrealDecl(uint32_t decl) const { return text(mainTok(decl)) == "wreal" && !disciplines.contains("wreal"); }
  bool isDeclaredName(uint32_t ch) const { return kind(ch) == NodeKind::Ident || kind(ch) == NodeKind::Declarator; }
  static bool isVariableType(TK k) {
    return k == TK::KwReg || k == TK::KwInteger || k == TK::KwReal || k == TK::KwTime || k == TK::KwRealtime;
  }
  bool hasDigitalExpressions(uint32_t u) const {
    return isDigitalBehaviour(kind(u)) || isDigitalRoutine(u) || assignsNets(u);
  }
  std::span<const uint32_t> instanceBodies(uint32_t inst) const;
  std::string connectedPort(const ModuleInfo& child, uint32_t conn, size_t at) const;
  // The items of a module, with those inside its generate constructs, and their tokens.
  struct Item {
    uint32_t u, a, b, scope;  // an item, its tokens, the generate block it is in (0: none)
    bool bare;                // the whole body of a construct, without begin-end
  };
  std::vector<Item> itemsOf(const ModuleInfo& m) const;
  static bool isGenerate(NodeKind k) {
    return k == NodeKind::GenerateRegion || k == NodeKind::GenIf || k == NodeKind::GenFor || k == NodeKind::GenCase ||
           k == NodeKind::GenBlock;
  }
  void genChildren(std::span<const uint32_t> kids, uint32_t lastB, std::vector<ModuleInfo::Leaf>& out, uint32_t scope);
  void genLeaves(uint32_t n, uint32_t a, uint32_t b, std::vector<ModuleInfo::Leaf>& out, uint32_t scope, bool body);
  uint32_t itemFirst(uint32_t raw) const;
  uint32_t itemEndRaw(const ModuleInfo& m, size_t i) const;
  uint32_t itemEnd(const ModuleInfo& m, size_t i) const;

  // ---- the walk over behaviour (modules.cpp) ----
  // In the analog context (`ctx` 'A') or the digital ('D'): records what is assigned and read, and shows
  // `onExpr` the nodes it may want to rewrite.
  using Visit = std::function<void(uint32_t node)>;
  void analyse(ModuleInfo& m);
  void readPort(ModuleInfo& m, uint32_t port);
  void readRoutine(ModuleInfo& m, uint32_t u);
  std::unordered_set<std::string> blockNames(uint32_t block);
  void walk(ModuleInfo& m, uint32_t n, char ctx, const Visit* onExpr = nullptr);
  void walkBlock(ModuleInfo& m, uint32_t block, char ctx, const Visit* onExpr);
  void walkLvalueIndices(ModuleInfo& m, uint32_t n, char ctx, const Visit* onExpr);
  void walkDigitalItem(ModuleInfo& m, uint32_t n, const Visit* onExpr = nullptr);
  void walkRoutine(ModuleInfo& m, uint32_t u, const Visit* onExpr = nullptr);
  void markAssigned(DeclInfo* d, char ctx, uint32_t tok);
  static bool assignsArgument(const ModuleInfo& m, const std::string& callee, uint32_t index);
  // declarations of the named blocks around: they hide the module's
  std::vector<std::unordered_set<std::string>> locals;
  bool local(const std::string& name) const;
  DeclInfo* find(ModuleInfo& m, uint32_t nameTok);
  uint32_t lvalueName(uint32_t n) const;
  void lvalues(uint32_t n, std::vector<uint32_t>& out) const;
  bool namesNets(const ModuleInfo& m, uint32_t e) const;
  int eventDepth = 0;  // inside an event statement
  // Inside the statement of an explicit D2A event (`@(posedge d) s` of an analog block):
  // its discrete reads have cells of their own, which hold the values after region 1 of
  // the cycle the event happened in (LRM 8.5.3.6; mixedLinkPlan, sim/mixed_runner.cpp).
  int explicitDepth = 0;
  std::string atEvent() const { return explicitDepth ? std::string(kAtEvent) : std::string(); }
  // Hierarchical names (LRM 6.7).
  const std::unordered_set<std::string>& labelsOf(const ModuleInfo& m);
  ModuleInfo* instanceOf(const ModuleInfo& m, const std::string& name);
  bool hierDecl(ModuleInfo& m, uint32_t n, const DeclInfo*& found, ModuleInfo*& of, std::string& path, bool& element);
  bool hierDigital(ModuleInfo& m, uint32_t n, const DeclInfo*& found, const ModuleInfo*& of, std::string& path,
                   bool event = false);
  std::map<std::string, std::string> hierIds;  // reading module and path -> the name of its cells
  std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>>
      instancesOf;  // per module: instance -> its module's index
  std::unordered_map<std::string, std::unordered_set<std::string>> blockLabels;  // per module: its generate blocks

  // ---- the rules of the two contexts (rules.cpp) ----
  int underEvent = 0;
  bool inInitial = false;                             // in an analog initial block
  std::unordered_map<std::string, int> wrealDrivers;  // of a net, or an element of a vector by its index as written
  void rule(uint32_t node, const std::string& msg, const std::string& label = "");
  void checkModule(ModuleInfo& m);
  void checkPortTypes(uint32_t pd);
  void checkInstance(ModuleInfo& m, uint32_t inst);
  void checkAnalog(ModuleInfo& m, uint32_t n);
  bool checkAnalogRead(ModuleInfo& m, uint32_t n);
  bool checkAnalogStatement(ModuleInfo& m, uint32_t n);
  void checkAnalogEventBody(ModuleInfo& m, uint32_t n);
  void checkFourState(ModuleInfo& m, uint32_t n);
  void checkDigital(ModuleInfo& m, uint32_t n, bool inEvent);
  void checkDelay(uint32_t n);
  void checkFormat(uint32_t call);
  void checkPullStrength(uint32_t gate);
  void checkSpecify(uint32_t blk);
  bool usesDigitally(const ModuleInfo& m, const std::string& net);
  bool continuousNet(ModuleInfo& m, uint32_t n);
  bool literalPlanes(uint32_t n, int64_t& a, int64_t& b) const;
  bool fourStateLiteral(uint32_t n) const;
  std::string spelled(uint32_t n) const;

  // ---- the tokens of the programs (program_edits.cpp) ----
  using Toks = std::vector<Rewriter::Tok>;
  struct ModuleEdits {
    Toks declsA, declsD;  // declarations after the header
    Toks preA, postA;     // statements at the start / end of the analog behaviour
    Toks processesD;      // items added to the digital program
  };
  // The edits of one scope: the module's own, or a generate block's, whose declarations and
  // statements go into that block (each of its instances has its own cells).
  struct ScopeEdits : ModuleEdits {
    std::unordered_set<std::string> cells;   // the cells of discrete values it declares (Read, below)
    std::unordered_set<std::string> events;  // the `$mxe` counters declared
  };
  ScopeEdits* cur = nullptr;  // of the scope being rewritten
  void insertInScope(Rewriter& rw, const std::vector<Item>& items, uint32_t scope, const Toks& head, const Toks& tail);
  void addDecl(Rewriter& rw, Toks& to, TK type, const std::string& name, const char* init = nullptr);
  static void append(Toks& to, const Toks& with) { to.insert(to.end(), with.begin(), with.end()); }
  void appendRange(Rewriter& rw, Toks& to, uint32_t range);
  void copyRange(Rewriter& rw, Toks& to, uint32_t a, uint32_t b);
  uint32_t rootStart(uint32_t item) const;
  void drop(Rewriter& rw, uint32_t rootItem);
  void dropModule(Rewriter& rw, const ModuleInfo& m);
  // Drops the names of declaration `u` (tokens a..b) for which `gone` holds; the declaration when every name goes.
  template <class Gone>
  void dropNames(Rewriter& rw, uint32_t u, uint32_t a, uint32_t b, Gone&& gone) {
    std::vector<uint32_t> names;
    std::vector<bool> drop;
    for (uint32_t ch : list(u))
      if (isDeclaredName(ch)) {
        names.push_back(mainTok(ch));
        drop.push_back(gone(text(mainTok(ch))));
      }
    rw.dropListItems(names, drop, a, b, extents);
  }

  // ---- the analog program (analog_program.cpp) ----
  int linkCounter = 0;                                       // the k of `mx$p<k>`, `mx$f<k>`, ...
  std::vector<std::pair<uint32_t, int>> probeIds, eventIds;  // node -> k, for the digital program
  // What the analog program's rewrite asks of the digital program, per module and generate block: declarations, processes.
  std::unordered_map<std::string, std::map<uint32_t, std::pair<Toks, Toks>>> digitalAdds;
  std::unordered_set<uint32_t> countedAssigns;  // statements with their event counters written
  void buildAnalogModule(Rewriter& rw, ModuleInfo& m);
  void analogItem(Rewriter& rw, ModuleInfo& m, const Item& it, ScopeEdits& in,
                  const std::unordered_set<std::string>& withDiscipline);
  void analogWire(Rewriter& rw, const Item& it, const std::unordered_set<std::string>& withDiscipline);
  void analogPort(Rewriter& rw, ModuleInfo& m, const Item& it);
  void plainNets(Rewriter& rw, const Item& it, Rewriter::Tok head, const std::unordered_set<std::string>& but);
  void addToModule(Rewriter& rw, const ModuleInfo& m, const std::vector<Item>& items, const ScopeEdits& e);
  void rewriteAnalog(Rewriter& rw, ModuleInfo& m, ScopeEdits& e, uint32_t block);
  void rewriteAnalogEvent(Rewriter& rw, ModuleInfo& m, ModuleEdits& e, uint32_t ctl);
  uint32_t eventStart(uint32_t item) const;
  uint32_t eventEnd(uint32_t item) const;
  void linkDigitalItem(Rewriter& rw, ModuleInfo& m, ScopeEdits& e, uint32_t item);
  void keep(Rewriter& rw, ModuleEdits& e, const std::string& name);
  Toks analogBlock(Rewriter& rw, const Toks& body);
  std::vector<hier::TokenExtent> connections(uint32_t body) const;
  void blankDigitalConnections(Rewriter& rw, ModuleInfo& m, uint32_t inst);

  // ---- reads of discrete objects in the analog program (LRM 7.3.1, 7.3.2) ----
  // A read becomes a call that sema knows (src/sema/four_state.cpp), of the value's two planes (a: 1 or x, b: x or z),
  // cells the runner fills: `d` is `$mx$known(d$mxa, d$mxb, <left>, <right>)`, `r[i]` of an array
  // `$mx$word(0, r$mxa, r$mxb, i, <left>, <right>)`, and bits at a run-time place are `$mx$bit(<lowest>,
  // <how many>, <width>, <cells>...)` and `$mx$word(<how many>, <width>, <cells>..., i, <lowest>)`. x or z
  // in it is an error where a solution uses the value; `===`, `!==` and `case` compare the planes.
  // A `time` (Table 7-1 does not have it) is read as its value; one beyond 31 bits is an error of the run.
  // The cells' names (mixedLinkPlan, run.cpp): `$mxa`, `$mxb` the whole value; `$mxsa7_4`, `$mxsb7_4`
  // the bits [7:4]; `$mxoad[k]`, `$mxobd[k]` 31 bits from the offset 31*k of a range that depends on a
  // parameter (`d` or `u`: which way it runs); `$mxd` a real or a string.
  struct Read {
    const DeclInfo* d = nullptr;
    const ModuleInfo* of = nullptr;  // the module that declares it
    std::string base, name;          // what its cells' names start with; its own name
    bool here = true;                // declared in the reading module: a parameter in its ranges means the same here
    std::vector<uint32_t> chain;     // the selects written, innermost first
    std::vector<uint32_t> index;     // the word of an array: an expression per dimension; empty: no word is selected
    uint32_t bits = 0;               // the select of the vector or the word: an Index or a RangeSelect, 0: none
  };
  bool readOf(ModuleInfo& m, uint32_t n, Read& r);
  struct Shape {            // the bits of what is read
    uint32_t vector = 0;    // the Range of a vector, 0: none
    bool variable = false;  // an integer or a time
    bool known = true;      // the bounds are known here: leftBound, rightBound
    bool constant = true;   // ... or are constants of the analog program, not cells (boundCell)
    bool sized = true;      // left and right are the bounds' tokens (false: a parameter of another module is in them)
    bool down = true;       // the range runs downward
    int64_t leftBound = 0, rightBound = 0;
    Toks left, right, width;  // width: `left, right`
  };
  Shape shapeOf(Rewriter& rw, const Read& r);
  bool tooWide(uint32_t at, int64_t bits);
  Toks cellsUnderSelects(Rewriter& rw, ModuleInfo& m, const Read& r);
  Toks wholeCells(Rewriter& rw, ModuleInfo& m, const Read& r, const std::string& suffixA, const std::string& suffixB,
                  const Toks& width);
  void inParentheses(Rewriter& rw, ModuleInfo& m, uint32_t e, Toks& to);
  bool constantBits(Rewriter& rw, ModuleInfo& m, const Read& r, const Shape& shape, Toks& out);
  Toks runTimeBits(Rewriter& rw, ModuleInfo& m, const Read& r, const Shape& shape);
  std::vector<std::string> pieceCells(Rewriter& rw, const Read& r, const Shape& shape);
  bool readTokens(Rewriter& rw, ModuleInfo& m, uint32_t n, Toks& out);
  void copyReads(Rewriter& rw, ModuleInfo& m, uint32_t e, uint32_t from, uint32_t to, Toks& out);
  void copyReads(Rewriter& rw, ModuleInfo& m, uint32_t e, Toks& out);
  std::string cell(Rewriter& rw, const Read& r, const std::string& suffix, TK type, bool chunks = false,
                   bool down = true);
  bool boundTokens(Rewriter& rw, const Read& r, uint32_t bound, Toks& to);
  bool boundCell(Rewriter& rw, const Read& r, const std::string& side, Toks& to);
  bool declaredDown(const ModuleInfo& m, uint32_t range) const;
  TK varTypeFor(const DeclInfo& d) const;

  // ---- the digital program (digital_program.cpp) ----
  std::unordered_map<uint32_t, int> probeOf, eventOf;  // probeIds, eventIds
  std::unordered_set<std::string> eventsDeclared;      // of the module being written: `x$ev`
  void buildDigitalModule(Rewriter& rw, ModuleInfo& m);
  void digitalDeclarations(Rewriter& rw, ModuleInfo& m, const std::vector<Item>& items);
  void rewriteDigital(Rewriter& rw, ModuleInfo& m, const Item& it, std::map<uint32_t, Toks>& decls);
  void dropDiscipline(Rewriter& rw, uint32_t decl);
  void wrealNet(Rewriter& rw, uint32_t decl);
  void wrealPorts(Rewriter& rw, ModuleInfo& m, uint32_t inst);
  void wrealAssignment(Rewriter& rw, ModuleInfo& m, uint32_t assign);
  void toBits(Rewriter& rw, uint32_t e);
  void keepSelection(Rewriter& rw, uint32_t paramset);
  Toks wrealBits(Rewriter& rw, uint32_t range);
  // How far an index is from the right bound, whichever way the range runs: `(L>=R?i-R:R-i)`.
  template <class F>
  void wrealSpan(Rewriter& rw, Toks& t, uint32_t range, F&& index) {
    auto bound = [&](uint32_t n) {
      t.push_back(rw.punct(TK::LParen));
      copyRange(rw, t, exprStart(n), exprEnd(n));
      t.push_back(rw.punct(TK::RParen));
    };
    auto at = [&] {
      t.push_back(rw.punct(TK::LParen));
      index();
      t.push_back(rw.punct(TK::RParen));
    };
    t.push_back(rw.punct(TK::LParen));
    bound(lhs(range)), t.push_back(rw.punct(TK::Ge)), bound(rhs(range)), t.push_back(rw.punct(TK::Question));
    at(), t.push_back(rw.punct(TK::Minus)), bound(rhs(range)), t.push_back(rw.punct(TK::Colon));
    bound(rhs(range)), t.push_back(rw.punct(TK::Minus)), at(), t.push_back(rw.punct(TK::RParen));
  }
  Toks wrealElement(Rewriter& rw, uint32_t index, uint32_t range);
  Toks wrealValue(Rewriter& rw, const Toks& b);
  void wrealConnection(Rewriter& rw, ModuleInfo& m, uint32_t e);
  void wrealDeclaration(Rewriter& rw, ModuleInfo& m, uint32_t decl, const Item* item);  // null: in the module's header
  void replaceRange(Rewriter& rw, uint32_t range);
};

}  // namespace vams::mixed
