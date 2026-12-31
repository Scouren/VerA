// The semantic analysis of one module (analyzeModule in vams/sema/sema.h): names, types, constants and
// the rules of the analog language; syntax tree in, HModule out. Private to src/sema.
//
// The class is one, its subjects are files. Start with runModule (module.cpp), which takes the items of
// a module in order; expr (expressions.cpp) and stmt (statements.cpp) do an expression and a statement.
// Every rule is checked where the construct is analysed, with its clause of the standard beside it:
//
//   module.cpp            the items of a module, names and scopes, the checks at its end, attributes
//   nets.cpp              ports, nets, vector nets, ground, nodesets, branches (LRM 3.6, 3.12, 6.5)
//   parameters.cpp        parameters, value ranges, aliases, constant values (3.4)
//   functions.cpp         analog functions and their calls (4.7)
//   expressions.cpp       names, literals, operators, conversions (4.1, 4.2)
//   integers.cpp          width and signedness of integer expressions (IEEE 1364-2005 5.4, 5.5)
//   concatenation.cpp     concatenation and replication (LRM 4.2.13), values of more than 64 bits
//   four_state.cpp        x and z in analog code: discrete values, ===, casex, casez (7.3)
//   arrays.cpp            array values, assignment patterns, indices (3.2, 3.4.4, 5.7)
//   calls.cpp             built-in and system functions (4.3, clause 9)
//   analog_operators.cpp  arguments of analog operators, and the conditions they may stand under (4.5)
//   tables.cpp            $table_model, noise_table (9.21, 4.6.4)
//   access.cpp            access functions, probes, nature attributes (4.4, 5.4)
//   statements.cpp        blocks, assignments, contributions, events (clause 5)
//   control.cpp           loops, case, jumps (5.8, 5.9, 5.11)
//   system_tasks.cpp      display tasks and the other system tasks (9.4 to 9.7)
//
// An expression that breaks a rule is reported once and becomes an error expression (Type::Error),
// which is silent wherever it is used.
#pragma once
#include <array>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../vpi/analog_systf.h"
#include "vams/ast/ast_views.h"
#include "vams/base/arena.h"
#include "vams/sema/const_eval.h"
#include "vams/sema/sema.h"

namespace vams {
struct PublishedSimParam;  // sim/device.h
}

namespace vams::sema {

using TK = TokenKind;

// "an integer", "a real": a type with its article, for messages.
std::string aType(Type t);

// What a name of the module stands for.
struct Entity {
  enum Kind : uint8_t { Net, Param, Var, Branch, Instance, Function, Alias, Genvar, Event, Const };
  Kind kind;       // Const: a parameter of a block or an analog function
  uint32_t index;  // into the table of its kind
  uint32_t tok;    // the declaring token, for "previous declaration here"
};
const char* kindName(Entity::Kind k);
ScopeTable<Entity>& scratchScope();  // of this thread, for Analyzer

// The context of an expression or a statement: decides what is legal there. (A token of 0: none.)
struct Ctx {
  enum Mode : uint8_t { Constant, Analog, Digital } mode = Analog;
  uint32_t function = kNone32;  // the analog function whose body it is in
  uint32_t initialTok = 0;      // the `initial` of the enclosing analog initial block (LRM 5.2.1)
  uint32_t eventTok = 0;        // the `@` of the enclosing event-controlled statement
  uint32_t loopTok = 0;         // the keyword of the innermost loop with a run-time trip count
  uint32_t condDepth = 0;       // the enclosing conditionals whose condition is not constant
  uint32_t condTok = 0;         // the innermost of them
  uint32_t analysisTok = 0;     // the innermost `if` whose condition calls analysis() (LRM 5.6.7)
  // The innermost conditional whose condition reads variables that hold parameter values (an index
  // into Analyzer::provisional_).
  uint32_t provisional = kNone32;
  bool inEvent = false;  // in the event expression of `@(...)`: event functions are legal
  bool dead = false;     // not evaluated with the values parameters have here (`0 && x`, `1 ? a : x`): no value checks
  bool never = false;    // an arm that is dead with any values of the parameters
  bool lowBits = false;  // a value assigned to an integer variable: more than 64 bits may be cut
  bool wide = false;     // an operand of an operator that takes more than 64 bits (Analyzer::wide_)
  bool fourState = false;  // an operand of `===`, `!==` or `case` with x or z in it (Analyzer::planes)
};

inline Ctx constantCtx() {
  Ctx c;
  c.mode = Ctx::Constant;
  return c;
}

// A set of ids that is empty in nearly every module: one test then, a hash set else.
class IdSet {
 public:
  bool insert(uint32_t id) { return set_.insert(id).second; }  // true if it is new
  size_t count(uint32_t id) const { return set_.empty() ? 0 : set_.count(id); }
  bool empty() const { return set_.empty(); }

 private:
  std::unordered_set<uint32_t, std::hash<uint32_t>, std::equal_to<uint32_t>, ScratchAlloc<uint32_t>> set_;
};

// What the checks ask about an expression, worked out when it is made, from what is known about its operands.
enum ExprFact : uint8_t {
  kVarying = 1,       // its value can change during a simulation: not a constant expression
  kReadsParam = 2,    // it reads a parameter (whose value an instance may override)
  kReadsMore = 4,     // it reads something that is no constant, parameter or variable
  kAsksAnalysis = 8,  // it calls analysis()
  kSized = 16,        // an Integer that is, or is computed from, one of another shape than an `integer`'s (shapeOf)
  kNumber = 32,       // it is not just the 0 or 1 of comparisons and logical operations
};

// The one of `names` most like `name`, or "": for "did you mean".
template <class Names>
std::string closest(std::string_view name, const Names& names) {
  std::string best;
  size_t bestDist = name.size() < 6 ? 1 : 2;  // short names: one edit at most
  for (const auto& cand : names) {
    size_t d = editDistance(name, cand);
    if (d > 0 && (d < bestDist || (d == bestDist && best.empty()))) {  // the first of equally close names
      bestDist = d;
      best = std::string(cand);
    }
  }
  return best;
}

class Analyzer {
 public:
  // `scope` is scratch of the thread: cleared here, not allocated for every module.
  Analyzer(SemaContext& c, const HGlobals& g, HModule& m, ScopeTable<Entity>& scope)
      : c_(c), g_(g), m_(m), ast_(c.ast), scope_(scope) {
    scope_.clear();
  }

  void runModule(NodeId node, uint64_t stableId);

  // What analyzeGlobals (disciplines.cpp) needs of an expression.
  std::string_view text(uint32_t tok) const { return tokenText(c_.ts, c_.sm, tok); }
  Symbol sym(uint32_t tok) const { return Symbol(c_.values.value[tok]); }  // resolved by resolveTokens
  DiagSpan span(NodeId n) const { return tokenSpan(ast_, n); }
  bool isError(HExprId e) const { return m_.type(e) == Type::Error; }
  HExprId expr(NodeId n, Ctx& c);
  bool constValue(HExprId e, ConstValue& out);

 private:
  SemaContext& c_;
  const HGlobals& g_;
  HModule& m_;
  const Ast& ast_;
  ScopeTable<Entity>& scope_;
  ScratchVec<ConstValue> paramValues_;  // parallel to m_.params: the values known so far
  ScratchVec<uint8_t> facts_;           // parallel to m_.exprs: ExprFact bits

  // ---- tokens and names ----
  std::string str(Symbol s) const { return std::string(c_.strings.str(s)); }
  // Is this identifier written with a backslash? (Its Symbol does not say so.)
  bool escaped(uint32_t tok) const {
    return c_.values.escaped && c_.ts.kind(tok) == TK::Identifier && text(tok).starts_with('\\');
  }
  // The name a call or an access is made with, and the built-in it spells (kNone32: none).
  // A name the flattener wrote (`floor` in a geometry value, LRM 9.18) has its symbol, not
  // the text at its location; an escaped identifier keeps its spelling, and is never a built-in.
  std::string_view calleeName(uint32_t tok) const { return escaped(tok) ? text(tok) : c_.strings.str(sym(tok)); }
  uint32_t builtinNamed(uint32_t tok) const {
    if (escaped(tok)) return kNone32;
    uint8_t b = c_.values.name(sym(tok), c_.strings).builtin;
    return b == TokenValues::NameInfo::kNoBuiltin ? kNone32 : b;
  }
  NodeId unwrap(NodeId n) const {  // attribute instances carry no meaning here
    while (ast_.kind(n) == NodeKind::Attributed) n = ast_.rhsNode(n);
    return n;
  }

  // What a name stands for; null: nothing, or `n` is no plain name.
  const Entity* entityOf(NodeId n) const {
    return ast_.kind(n) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(n))) : nullptr;
  }
  // Whether an analog function names a variable of the module (LRM 4.7.1): reported at the token `tok`.
  bool outsideFunction(uint32_t var, uint32_t tok, const Ctx& c) {
    if (c.function == kNone32 || m_.vars[var].function == c.function) return false;
    reportOutside(tok);
    return true;
  }
  void reportOutside(uint32_t tok);

  // ---- making HIR ----
  HStmtId addStmt(HStmtKind k, uint32_t a, uint32_t b, uint32_t c, NodeId n) {
    return HStmtId(m_.stmts.push(k, a, b, c, n.v));
  }
  HExprId errorExpr(NodeId n) { return add(HOp::Error, Type::Error, 0, 0, n); }
  HExprId intImm(int32_t v, NodeId n) { return add(HOp::IntImm, Type::Integer, static_cast<uint32_t>(v), 0, n); }
  HExprId stringImm(std::string_view s, NodeId n) {
    return add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern(s)).v, 0, n);
  }
  HExprId realImm(double v, NodeId n) { return add(HOp::Const, Type::Real, c_.pool.getReal(v).v, 0, n); }
  uint32_t listOf(std::span<const uint32_t> ids);  // their number and they, in m_.extra: where
  HExprId callOf(Builtin b, Type t, std::span<const uint32_t> args, NodeId n) {
    return add(HOp::Call, t, static_cast<uint32_t>(b), listOf(args), n);
  }
  HExprId callOf(Builtin b, Type t, std::initializer_list<uint32_t> args, NodeId n) {
    return callOf(b, t, std::span(args.begin(), args.size()), n);
  }
  HStmtId errorStmt(NodeId n) { return addStmt(HStmtKind::Error, 0, 0, 0, n); }
  HStmtId blockOf(std::span<const uint32_t> stmts, NodeId n) {
    return addStmt(HStmtKind::Block, listOf(stmts), 0, 0, n);
  }
  HStmtId blockOf(std::initializer_list<uint32_t> stmts, NodeId n) {
    return blockOf(std::span(stmts.begin(), stmts.size()), n);
  }
  uint8_t factOf(uint32_t e) const { return e < facts_.size() ? facts_[e] : 0; }
  bool has(HExprId e, ExprFact f) const { return (facts_[e.v] & f) != 0; }
  bool isConstant(HExprId e) const { return !has(e, kVarying); }
  bool usesParam(HExprId e) const { return has(e, kReadsParam); }
  bool callsAnalysis(HExprId e) const { return has(e, kAsksAnalysis); }
  bool isStringLiteral(HExprId e) const { return e.valid() && m_.op(e) == HOp::Const && m_.type(e) == Type::String; }
  std::string_view literalText(HExprId e) const { return c_.strings.str(c_.pool.value(InternId(m_.a(e))).s); }

  // ---- module.cpp ----
  std::span<const uint32_t> items_;  // of the module, as written
  struct Shadow {                    // what a name stood for outside the block or function that declares it
    Symbol s;
    bool had;
    Entity prev;
  };
  ScratchVec<Shadow> shadows_;
  // The declarations of the block being read (varDecl).
  Ctx* blockInitCtx_ = nullptr;                          // its context, in a named analog block
  HExprId pendingInit_;                                  // the initializer to assign where the declaration stands
  ScratchVec<std::pair<uint32_t, HExprId>> blockInits_;  // (variable, initializer)
  size_t scopeMark() const { return shadows_.size(); }
  void unimplemented(NodeId n);
  bool plainName(NodeId child);
  void declareLocal(Symbol s, Entity e, size_t mark);
  void leaveScope(size_t mark);
  uint32_t hiddenVar(Type type, NodeId n, uint32_t function);
  void declarator(NodeId d, HVar& v);
  void varDecl(NodeId n, size_t mark, uint32_t function);
  bool reservedName(Symbol s, uint32_t tok);
  bool declare(Symbol s, Entity e, const char* what);
  void keepAttributes(NodeId item, size_t params, size_t vars);
  void scratchVariables(NodeId item, size_t vars);
  void instanceDecl(NodeId n);
  void moduleItem(NodeId n);
  void checkErrorStatements();
  void checkUnusedVariables();
  void checkAttributes(NodeId n);
  static bool hasAttribute(const Ast& ast, NodeId n);
  void checkAttrSpec(NodeId spec);

  // ---- nets.cpp ----
  // A vector net `electrical [3:0] b;` (LRM 3.6.3) is the nets b[3] ... b[0]. The name keeps the
  // entity of its first element; buses_ has all of them.
  struct Bus {
    HDim dim;
    ScratchVec<uint32_t> nets;  // element k is index left -/+ k
  };
  using Buses = std::unordered_map<uint32_t, Bus>;  // by Symbol
  Buses buses_;
  struct PortForm {  // what a port declaration says of each of its names
    PortDir dir;
    std::optional<HDim> range;
    const HGlobals::Decl* discipline = nullptr;
    bool variable = false;  // `output integer o;`
  };
  struct PortRange {  // `inout [3:0] b;`: a vector port, once a discipline declares it
    Symbol name;
    HDim dim;
    NodeId node;
    bool used;
  };
  ScratchVec<PortRange> portRanges_;
  // A vector whose bits the port list names: (index, net) by Symbol.
  std::unordered_map<uint32_t, std::vector<std::pair<int64_t, uint32_t>>> portBits_;
  IdSet refusedPorts_;
  // Name -> the net type keyword (`tri q;`) of its last declaration; made when first asked for.
  std::optional<std::unordered_map<uint32_t, uint32_t>> netTypes_;
  ScratchVec<NodeId> groundsAhead_;  // names of `ground` declarations with no declaration before them
  struct PendingNodeset {
    Symbol name;
    NodeId value;
  };
  ScratchVec<PendingNodeset> pendingNodesets_;
  static constexpr uint32_t kBranchArrayBit = 0x8000'0000u;  // Entity::index: one of branchArrays_, not of m_.branches
  struct BranchArr {
    Symbol name;
    HDim dim;
    ScratchVec<uint32_t> pos, neg;  // per element (k from `left`), or one for all; neg kNone32: ground
    bool port = false;
    NodeId node;
    std::unordered_map<int64_t, uint32_t> made;  // index -> branch
  };
  ScratchVec<BranchArr> branchArrays_;
  bool compatibleDisciplines(InternId a, InternId b) const;
  bool defaultDiscipline(HNet& net);
  DiagSpan directionOf(const HNet& net) const;
  bool digitalNet(const HNet& net) const;
  std::string accessHelp(const HNet& net) const;
  uint32_t portBranchNet(NodeId pb);
  uint32_t netElementAt(uint32_t tok, NodeId index, NodeId where);
  uint32_t netElement(NodeId ix);
  struct BranchEnd {  // a terminal of a branch declaration
    bool ok = true;   // false: reported
    bool isVector = false;
    bool port = false;          // `<p>`
    ScratchVec<uint32_t> nets;  // one, those of the vector, or none
  };
  BranchEnd vectorPart(NodeId part);
  BranchEnd branchEnd(NodeId end);
  void branchDecl(NodeId n, NodeId range);
  bool sameDiscipline(uint32_t pos, uint32_t neg, NodeId branch);
  uint32_t branchElement(NodeId ix, uint32_t array);
  // The vector net of that name; end(): none. Most modules have none.
  Buses::iterator findBus(uint32_t name) {
    const auto it = buses_.empty() ? buses_.end() : buses_.find(name);
    return it != buses_.end() || !c_.flatBuses || c_.flatBuses->empty() ? it : makeBus(name);
  }
  Buses::iterator makeBus(uint32_t name);
  bool disciplineFollows(Symbol port);
  void busify(uint32_t net, HDim dim);
  void groundDecl(NodeId n);
  uint32_t declareNet(uint32_t tok, NodeId node, bool isPort);
  uint32_t netForDecl(NodeId ident, const char* what);
  void applyNodesets();
  bool portBit(NodeId n, int64_t& v);
  void portExpr(NodeId p);
  void redeclared(NodeId where, Symbol name, const char* why, const HNet* first = nullptr);
  void portDecl(NodeId n);
  void directPort(NodeId name, const PortForm& form);
  bool isModuleName(std::string_view name) const;
  const HGlobals::Decl* declaredDiscipline(uint32_t tok);
  void checkNodesetList(NodeId n, const HGlobals::Decl* d);
  void netDecl(NodeId n);
  void disciplineNet(NodeId name, uint32_t net, const HGlobals::Decl* d, std::optional<HDim>& range);
  void wireDecl(NodeId n);
  bool analogOnly() const;
  void finishNets();
  void checkPort(const HNet& net);

  // ---- parameters.cpp ----
  // Parameters of a named block or an analog function (LRM 3.4, A.2.8): constants of that scope.
  ScratchVec<HExprId> localConsts_;                               // by Entity::index
  std::map<std::pair<uint32_t, uint32_t>, Entity> blockMembers_;  // (block, name) -> entity, for `block.name`
  struct ParamForm {                                              // what a parameter group says of each of its names
    TK type = TK::Eof;                                            // `real`, `integer` or `string`; Eof: none given
    uint32_t rangeWidth = 0;                                      // of `[msb:lsb]`; 0: none
    bool isSigned = false;
    bool local = false;      // no card or instance sets it
    size_t mark = SIZE_MAX;  // the scope of a block or an analog function; SIZE_MAX: the module
    Symbol block = {};       // the block, if it has a name
  };
  bool paramDecl_ = false;  // reading a parameter's default or range: the set-up code computes it again
  bool paramInit_ = false;  // ... of a parameter of the module
  uint32_t geometryParam(std::string_view name) const;
  uint32_t declareGeometryParam(std::string_view name, NodeId where);
  const PublishedSimParam* simulatorNumber(NodeId call) const;
  void declareSimParams(NodeId init);
  void aliasDecl(NodeId n);
  void localParamGroup(NodeId g, size_t mark, Symbol block);
  void paramGroup(NodeId n);
  bool paramQualifier(NodeId n, ParamForm& form);
  void localConstant(NodeId n, const ParamForm& form);
  void declareParam(NodeId n, const ParamForm& form);
  void declareElements(uint32_t index, std::span<const ConstValue> values);
  void paramSpec(NodeId spec, HParam& p, ScratchVec<NodeId>& clauses);
  void arrayDefault(HParam& p, const ParamDeclView& v, const ParamForm& form, ScratchVec<ConstValue>& elements);
  void scalarDefault(HParam& p, const ParamDeclView& v, const ParamForm& form);
  HExprId rangedDefault(HParam& p, HExprId init, const ParamForm& form);
  void checkDefault(const HParam& p, const ParamDeclView& v, std::span<const ConstValue> values);
  void valueRanges(HParam& p, const ScratchVec<NodeId>& clauses);
  void intervalClause(HParam& p, NodeId clause, bool exclude);
  void stringSetClause(HParam& p, NodeId set, bool exclude);
  void excludedValue(HParam& p, NodeId what);
  void shapedBy(HExprId e);

  // ---- functions.cpp ----
  IdSet recursiveCalls_;  // calls (their tokens) refused by itemOrder
  void functionDecl(NodeId n);
  void digitalFunction(std::span<const uint32_t> parts);
  void formals(NodeId decl, uint32_t fi, size_t mark);
  void functionItem(NodeId n, uint32_t fi, size_t mark);
  void checkFormals(uint32_t fi);
  enum class Assigned : uint8_t { Never, Sometimes, Always };
  bool outputs(HExprId e, uint32_t var) const;
  Assigned assignedBy(HStmtId s, uint32_t var) const;
  void flagAssignments(HStmtId s, uint32_t var, uint32_t flag);
  bool isVariable(HExprId e, const char* rule, const HFunction& f);
  HExprId scalarActual(NodeId an, const HVar& formal, bool input, const std::string& what, const HFunction& f, Ctx& c);
  HExprId userCall(NodeId n, uint32_t fi, Ctx& c);
  void itemOrder(ScratchVec<uint32_t>& order);

  // ---- expressions.cpp ----
  HExprId add(HOp op, Type t, uint32_t a, uint32_t b, NodeId n);
  uint8_t listFacts(HOp op, uint32_t a, uint32_t b) const;
  std::string closestInScope(std::string_view name) const;
  void unknownName(const char* what, uint32_t tok);
  bool numeric(HExprId e);
  HExprId literalAsInt(HExprId e);
  HExprId toReal(HExprId e);
  HExprId toInt(HExprId e);
  HExprId toType(HExprId e, Type t);
  HExprId unaryExpr(NodeId n, Ctx& c);
  HExprId ternaryExpr(NodeId n, Ctx& c);
  HExprId basedNumber(NodeId n, Ctx& c);
  HExprId elementExpr(NodeId n, Ctx& c);
  HExprId partExpr(NodeId n, Ctx& c);
  HExprId reductionExpr(NodeId n, Ctx& c);
  HExprId operand(NodeId n, Ctx& c) {
    n = unwrap(n);
    const NodeKind k = ast_.kind(n);
    const bool mayBeWide = k == NodeKind::Concat || k == NodeKind::Replicate || k == NodeKind::SizedLit;
    return mayBeWide ? wideOperand(n, c) : expr(n, c);
  }
  HExprId wideOperand(NodeId n, Ctx& c);
  HExprId requireInt(HExprId e);
  HExprId select(HExprId cond, HExprId a, HExprId b, Type t, NodeId n);
  HExprId derivedBinary(TK tok, HExprId l, HExprId r, NodeId n);
  HExprId binaryExpr(NodeId n, Ctx& c);
  HExprId stringComparison(HOp op, HExprId l, HExprId r, NodeId n);
  HExprId shiftOrCaseEquality(NodeId n, TK tok, Ctx& c);
  bool powDomainOk(HExprId l, HExprId r, NodeId n, const char* name);
  bool mathDomainOk(Builtin b, const ScratchVec<uint32_t>& ids, NodeId n);
  HExprId notAValue(NodeId n, const char* kind, const char* label, const std::string& help = {});
  HExprId undeclaredName(NodeId n, const Ctx& c);
  HExprId identExpr(NodeId n, Ctx& c, const Entity* named = nullptr);
  std::optional<ConstValue> quietConst(HExprId e);

  // ---- integers.cpp ----
  static constexpr uint32_t kSignedShape = HModule::kSignedShape;
  static constexpr uint32_t kIntegerShape = 32 | kSignedShape;  // of an `integer`
  static constexpr uint32_t kLongShape = 64 | kSignedShape;
  static constexpr uint32_t widthOf(uint32_t shape) { return HModule::widthOf(shape); }
  static constexpr bool isSignedShape(uint32_t shape) { return (shape & kSignedShape) != 0; }
  static constexpr uint32_t commonShape(uint32_t x, uint32_t y) { return HModule::commonShape(x, y); }
  static constexpr uint32_t lowMask(uint32_t width) { return width >= 32 ? ~uint32_t(0) : (uint32_t(1) << width) - 1; }
  static bool isComparison(HOp op) {
    return op == HOp::CmpLt || op == HOp::CmpLe || op == HOp::CmpGt || op == HOp::CmpGe || op == HOp::CmpEq ||
           op == HOp::CmpNe;
  }
  // An operation as it was written, its operands as they are on their own.
  struct IntegerOperation {
    TK op = TK::Eof;  // the operator; TK::Question for `cond ? a : b`; Eof: none
    HExprId a, b;
    HExprId cond = {};
  };
  std::unordered_map<uint32_t, IntegerOperation> operations_;  // by expression, where the HIR does not say it itself
  bool integral(HExprId e) const { return m_.type(e) == Type::Integer || m_.type(e) == Type::Long; }
  bool isTruth(HExprId e) const { return m_.type(e) == Type::Integer && !has(e, kNumber); }
  bool isSized(HExprId e) const { return m_.type(e) == Type::Long || has(e, kSized); }
  // The shape of an operand of an arithmetic operation or of `?:`.
  uint32_t operandShape(HExprId e) const { return isTruth(e) || isKnownBits(e) ? kIntegerShape : shapeOf(e); }
  HExprId longOp(HOp op, HExprId x, HExprId y, NodeId n) { return fold(add(op, Type::Long, x.v, y.v, n)); }
  HExprId norm(HExprId e, uint32_t shape) { return fold(add(HOp::LongNorm, Type::Long, e.v, shape, m_.nodeOf(e))); }
  bool integralObject(const Entity& e) const;
  uint32_t shapeOf(HExprId e) const;
  HExprId withShape(HExprId e, uint32_t shape);
  HExprId sizedInt(uint32_t v, uint32_t shape, NodeId n);
  HExprId sizedLiteral(uint32_t v, uint32_t shape, NodeId n);
  HExprId paramRef(uint32_t index, NodeId n);
  HExprId longConst(int64_t v, uint32_t shape, NodeId n);
  HExprId fold(HExprId e);
  HExprId heldBits(HExprId e);
  HExprId longValue(HExprId e);
  HExprId unsignedBits(HExprId e);
  bool notNegative(HExprId e) const;
  bool isUnsized(HExprId e) const;
  IntegerOperation operationOf(HExprId e) const;
  bool dependsOnSign(HExprId e, uint32_t width) const;
  HExprId inContext(HExprId e, uint32_t to);
  HExprId sizedResult(HExprId x, uint32_t shape, bool mayOverflow);
  HExprId operation(const IntegerOperation& o, uint32_t shape, NodeId n);
  HExprId shifted(TK tok, HExprId a, HExprId count, uint32_t shape, NodeId n);
  HExprId power(HExprId a, HExprId exponent, uint32_t shape, NodeId n);
  HExprId integerExpr(const IntegerOperation& o, NodeId n);
  HExprId compared(HOp op, HExprId l, HExprId r, NodeId n);
  HExprId truthOf(HExprId e);
  HExprId integerToReal(HExprId e);
  HExprId assignedInteger(HExprId e);
  HExprId selectBits(NodeId n, HExprId value, HExprId low, uint32_t width);

  // ---- concatenation.cpp ----
  struct CatItem {
    HExprId e;
    NodeId node;
    bool noBits = false;  // an operand of a zero replication: evaluated, no bits (1364 5.1.14)
    HExprId xz = {};      // an operand of a four-state comparison: its x and z bits (`e`: those that are 1 or x)
    uint32_t width = 0;   // ... and how wide it is; 0: as `e` says
  };
  struct Bits {  // the `width` low bits of `e`; 0: evaluated for its effect
    HExprId e;
    uint32_t width;
  };
  // An unsigned value of more than 64 bits, where an operator takes one: its bits in pieces of 32, the
  // lowest first, each a Long. The expression that stands for it is its real value.
  std::unordered_map<uint32_t, ScratchVec<HExprId>> wide_;
  // An operand of a four-state comparison: a, the bits that are 1 or x; b, those that are x or z (invalid: none).
  struct Planes {
    HExprId a, b;
    uint32_t width = 32;
    bool isSigned = false, literal = false, ok = false;
  };
  bool actsWhenEvaluated(HExprId e) const;
  void concatError(NodeId n, const std::string& what, const char* label);
  bool catItems(NodeId n, Ctx& c, ScratchVec<CatItem>& out);
  bool replicated(NodeId n, Ctx& c, ScratchVec<CatItem>& out);
  bool repeatedString(const ScratchVec<CatItem>& items, HExprId count, NodeId n, ScratchVec<CatItem>& out);
  bool copiedOnce(const ScratchVec<CatItem>& items, uint64_t k, NodeId n, const Ctx& c, ScratchVec<CatItem>& out);
  HExprId stringCat(const ScratchVec<CatItem>& items, NodeId n);
  HExprId joinBits(const ScratchVec<Bits>& parts, uint64_t total, NodeId n);
  HExprId concatExpr(NodeId n, Ctx& c, Planes* four = nullptr);
  HExprId joinItems(const ScratchVec<CatItem>& items, NodeId n, bool lowBits, Planes* four = nullptr,
                    uint32_t* width = nullptr, bool wide = false);
  HExprId wideValue(ScratchVec<HExprId> pieces, NodeId n);
  HExprId wideJoin(const ScratchVec<Bits>& parts, uint64_t total, NodeId n);
  HExprId wideBinary(HOp op, HExprId l, HExprId r, NodeId n);
  HExprId tooManyBits(NodeId n, uint64_t bits);

  // ---- four_state.cpp ----
  // The width of a discrete value in a concatenation, by its KnownBits call: the bits of its
  // declaration, though in an expression it is an integer (LRM 7.3.1). 0: not known.
  std::unordered_map<uint32_t, uint32_t> mixedWidth_;
  bool isPieces(uint32_t var) const { return str(m_.vars[var].name).find("$mxo") != std::string::npos; }
  bool literalPlanes(NodeId n, uint32_t& width, bool& isSigned, uint64_t& a, uint64_t& b, bool& xz);
  HExprId fourStateCaseEquality(TK tok, NodeId n, Ctx& c);
  static bool mixedRead(std::string_view name);
  bool fourStateOperand(NodeId n, bool literals = true);
  bool readsFourState(NodeId n);
  HExprId bitsConst(uint64_t v, uint32_t width, bool isSigned, NodeId n);
  Planes planes(NodeId n, Ctx& c0);
  void extendLiterals(Planes& x, Planes& y);
  HExprId planeOp(TK op, HExprId x, HExprId y, NodeId n);
  HExprId planeNot(HExprId x, NodeId n);
  HExprId planesEqual(bool equalWanted, NodeId n, Ctx& c);
  bool fourStateCase(std::span<const uint32_t> parts, TK caseKind);
  HStmtId planesCase(NodeId n, TK caseKind, Ctx& c);
  HExprId selectWidth(NodeId n);
  HExprId knownBits(HExprId a, HExprId b, uint32_t width, NodeId n);
  bool isKnownBits(HExprId e) const;
  uint32_t mixedWidthArg(std::span<const uint32_t> args, Ctx& c);
  HExprId mixedValue(NodeId n, Ctx& c);
  HExprId cellElement(uint32_t var, HExprId index, NodeId n);
  struct MixedCells {  // the variables that hold a discrete vector for analog code: pairs of planes, 31 bits each
    NodeId node;
    HExprId width;  // of the vector
    ScratchVec<uint32_t> cells;
    ScratchVec<HExprId> word;  // the indices of a word of an array
    bool pieces = false;       // one pair of arrays, with a dimension for the pieces of 31 bits
  };
  HExprId mixedBits(NodeId n, bool isWord, Ctx& c0);
  HExprId guardWord(MixedCells& m);
  HExprId mixedCell(const MixedCells& m, size_t k, HExprId piece);
  std::pair<HExprId, HExprId> cellBits(const MixedCells& m, HExprId low, uint32_t bits);
  std::pair<HExprId, HExprId> gatheredBits(const MixedCells& m, HExprId low, uint32_t bits);
  bool wildcardLabel(NodeId n, bool casex, uint64_t& care, uint64_t& value);
  HExprId maskConst(uint64_t bits, HExprId like, NodeId n);

  // ---- arrays.cpp ----
  static constexpr uint64_t kMaxArrayElements = uint64_t(1) << 24;  // the LRM sets no bound: 128 MiB of storage
  static constexpr uint64_t kMaxVectorNet = uint64_t(1) << 20;
  // An array value: an assignment pattern, an array variable or an array parameter, flattened
  // row-major, with its shape (elements per dimension, outermost first).
  struct ArrayVal {
    bool ok = false;
    ScratchVec<HExprId> elems;
    ScratchVec<uint32_t> shape;
    Type arrayType = Type::Error;  // the element type of a named array (a pattern has none)
  };
  bool constDim(NodeId range, HDim& out);
  bool tooManyElements(uint64_t n, uint64_t most, Symbol name, NodeId where);
  void setArrayShape(HVar& v, NodeId where);
  static ScratchVec<uint32_t> shapeOf(const std::vector<HDim>& dims);
  static std::string shapeText(const ScratchVec<uint32_t>& s);
  bool isPattern(NodeId n) const;
  void arrayError(NodeId n, const std::string& what, const char* label);
  ArrayVal arrayValue(NodeId n, Ctx& c);
  ArrayVal patternValue(NodeId n, Ctx& c);
  ArrayVal repeatedPattern(NodeId n, Ctx& c);
  bool arrayReadable(uint32_t var, uint32_t tok, NodeId n, const Ctx& c);
  bool namedArray(NodeId n, const Ctx& c, ArrayVal& out);
  bool constBounds(NodeId select, HDim& out);
  bool partSelect(NodeId n, const Ctx& c, ArrayVal& out);
  bool arraySlice(NodeId n, Ctx& c, ArrayVal& out);
  HExprId cellIndexExpr(const HVar& v, uint32_t k, NodeId n);
  bool fitArray(ArrayVal& a, Type t, const ScratchVec<uint32_t>& shape, NodeId where, const std::string& what);
  HExprId flatIndex(const std::vector<HDim>& dims, const ScratchVec<HExprId>& idx, NodeId n);
  NodeId indexChain(NodeId n, ScratchVec<NodeId>& idx);
  bool rankOk(size_t want, size_t got, NodeId n, Symbol name, const char* what);
  HExprId arrayIndex(NodeId n, const char* what, Symbol name, Ctx& c);
  HExprId varElement(NodeId n, uint32_t var, const ScratchVec<NodeId>& idxNodes, Ctx& c);
  bool sliceCells(NodeId n, uint32_t var, const ScratchVec<NodeId>& idxNodes, Ctx& c, ScratchVec<HExprId>& cells,
                  ScratchVec<uint32_t>& shape);
  HExprId paramElement(NodeId n, uint32_t pi, const ScratchVec<NodeId>& idxNodes, Ctx& c);
  static size_t shapeCount(const std::vector<HDim>& dims);
  HStmtId arrayAssign(uint32_t var, const ArrayVal& a, Ctx& c, NodeId n);

  // ---- calls.cpp ----
  IdSet aliasedNets_;             // the nets of $analog_node_alias calls
  ScratchVec<uint32_t> ownNets_;  // of ownUnknown, in the order of the source
  IdSet ziZeroTau_;               // zi_* calls with an explicit transition time of 0
  HExprId userSystf(NodeId n, const vpi::AnalogSystfFound& u, Ctx& c, bool asTask,
                    ScratchVec<uint32_t>* outs = nullptr);
  HExprId misusedSystf(NodeId n, bool asTask, const char* why);
  vpi::AnalogSiteArg systfArg(NodeId an, HExprId e);
  static bool standardSystfName(std::string_view name);
  HExprId unregisteredSystf(NodeId n, Ctx& c, bool asTask);
  HExprId bitsCall(NodeId n, bool toBits, Ctx& c);
  HExprId callExpr(NodeId n, Ctx& c);
  std::optional<HExprId> calledEntity(NodeId n, const Entity& e, Ctx& c);
  HExprId unknownFunction(NodeId n, std::string_view name, bool otherLanguage, const Ctx& c);
  struct BuiltinCall {
    NodeId node;
    Builtin b;
    std::span<const uint32_t> args;  // as written
    ScratchVec<uint32_t> ids = {};   // their expressions; an invalid one: a null argument, or a vector
    std::optional<std::array<ArrayVal, 2>> vectors = {};  // arguments 1 and 2 of a filter
    bool has(size_t k) const { return k < ids.size() && HExprId(ids[k]).valid(); }
    bool omitted(size_t k) const {
      return k < ids.size() && !HExprId(ids[k]).valid() && !(k - 1 < 2 && vectors && (*vectors)[k - 1].ok);
    }
  };
  void wrongCount(NodeId call, std::string_view name, size_t least, size_t most, size_t got);
  HExprId wrongType(NodeId at, std::string_view wanted, HExprId got, const std::string& label = {});
  HExprId builtinArg(Builtin b, size_t index, NodeId an, Ctx& c);
  HExprId seedArg(Builtin b, NodeId an, Ctx& c);
  HExprId toleranceArg(Builtin b, NodeId an, Ctx& c);
  DiagSpan spanOf(const BuiltinCall& call, size_t arg) const;
  bool argError(const BuiltinCall& call, size_t arg, std::string_view name, const std::string& rule);
  std::optional<double> constArg(const BuiltinCall& call, size_t arg);
  bool systemFunctionArgsOk(const BuiltinCall& call, const Ctx& c);
  bool limitArgsOk(const BuiltinCall& call, std::optional<std::string_view> function);
  bool scanFormatOk(NodeId at, std::string_view format);
  HExprId aliasCall(NodeId n, Builtin b, Ctx& c);
  HExprId simprobeCall(NodeId n, Ctx& c);
  bool randomArgsOk(const BuiltinCall& call, const Ctx& c);
  HExprId limitUserFunction(NodeId n, uint32_t fi, Ctx& c);
  HExprId clog2Call(NodeId n, Ctx& c);
  HExprId idtUnknown(HExprId x, NodeId n);
  HExprId filterUnknown(const BuiltinCall& call);
  template <class Flow>
  HExprId ownUnknown(std::string_view name, NodeId n, Flow&& flow);
  uint32_t armWithoutNets(uint32_t arm, size_t from, size_t to, NodeId n);
  struct OwnMark {  // how far pendingStmts_ and ownNets_ are
    size_t stmts, nets;
  };
  OwnMark ownMark() const { return {pendingStmts_.size(), ownNets_.size()}; }
  HExprId netsOfArms(HExprId cond, OwnMark first, OwnMark second, NodeId n);
  void neverTaken(HExprId cond, Ctx& thenC, Ctx& elseC);
  InternId ownDiscipline() const;
  std::optional<HExprId> specialCall(NodeId n, Builtin b, Ctx& c);
  HExprId builtinCall(NodeId n, Builtin b, Ctx& c);
  bool callArguments(BuiltinCall& call, const Ctx& c);
  bool argumentsOk(const BuiltinCall& call, const Ctx& c);
  bool builtinAllowed(const BuiltinCall& call, const Ctx& c);
  bool evaluatedAlways(const BuiltinCall& call, const Ctx& c);
  HExprId builtinResult(BuiltinCall& call);

  // ---- analog_operators.cpp ----
  // The conditions that hold as long as their variables keep parameter values (LRM 4.5.15): decided
  // at the end of the module, when every assignment is known.
  struct Provisional {
    ScratchVec<uint32_t> vars;
    uint32_t condTok = 0;
    uint32_t enclosing = kNone32;  // the one around it
  };
  ScratchVec<Provisional> provisional_;
  struct ProvisionalOp {  // an analog operator under one of them
    uint32_t tok;
    Builtin op;
    uint32_t under;
  };
  ScratchVec<ProvisionalOp> provisionalOps_;
  ScratchVec<uint8_t> varState_;  // per variable: 0 not assigned yet, 1 only constant values, 2 some other value
  IdSet solutionVars_;            // the variables assigned from the solution
  uint32_t solutionStmts_ = 0;    // ... by the first statements, this many
  bool readsSolution(HExprId e);
  bool readsSolution(HExprId e, int depth) const;
  bool paramValued(HExprId e, ScratchVec<uint32_t>& vars) const;
  void noteAssign(uint32_t var, HExprId value);
  void conditionedBy(HExprId cond, uint32_t condTok, Ctx& arms);
  void checkProvisional();
  void applyDefaultTransition(ScratchVec<uint32_t>& ids, uint32_t tok, NodeId n);
  bool argMissing(const BuiltinCall& call, size_t arg, const std::string& name, const char* why);
  bool operatorArgsOk(const BuiltinCall& call);
  static constexpr bool isZiFilter(Builtin b) {
    return b == Builtin::ZiZp || b == Builtin::ZiZd || b == Builtin::ZiNp || b == Builtin::ZiNd;
  }
  static constexpr bool isFilter(Builtin b) {
    return isZiFilter(b) || b == Builtin::LaplaceZp || b == Builtin::LaplaceZd || b == Builtin::LaplaceNp ||
           b == Builtin::LaplaceNd;
  }
  bool filterVector(BuiltinCall& call, size_t arg, Ctx& c);
  bool filterArgsOk(const BuiltinCall& call);
  ScratchVec<std::optional<double>> constValues(const ScratchVec<HExprId>& elems);
  bool rootsOk(const BuiltinCall& call, size_t arg, const char* name);
  bool denominatorOk(const BuiltinCall& call);
  HExprId filterCall(const BuiltinCall& call, HExprId own);
  bool poleAtDc(const BuiltinCall& call);

  // ---- tables.cpp ----
  struct TableSource {  // the data of a $table_model
    bool file = false;
    std::string name;            // of the file, if it is a literal
    ScratchVec<HExprId> values;  // the file name, or (length, elements...) per array
    size_t columns = 0;          // of arrays
  };
  HExprId tableError(NodeId call, NodeId at, const std::string& what);
  bool isArrayArg(NodeId an);
  HExprId tableModelCall(NodeId n, Ctx& c);
  bool tableArrays(NodeId n, std::span<const uint32_t> args, size_t& next, TableSource& source, Ctx& c);
  ArrayVal tableArray(NodeId n, Ctx& c);
  size_t fileColumns(const std::string& name) const;
  HExprId noiseTableCall(NodeId n, Builtin b, Ctx& c);
  bool noiseTable(NodeId call, NodeId input, Builtin b, ScratchVec<HExprId>& out, Ctx& c);

  // ---- access.cpp ----
  struct BranchUse {
    uint32_t pos, neg;
    NodeId node;
  };
  ScratchVec<BranchUse> directPairs_, indirectPairs_;  // of contributions, of indirect assignments
  IdSet targetExprs_;                                  // access expressions that are contribution targets, not reads
  size_t flowTargets_ = 0;                             // ... that are flows
  struct Terminals {                                   // of a branch that is accessed: nets
    uint32_t pos = kNone32, neg = kNone32;
    uint32_t branch = kNone32;  // the named branch
    bool port = false;          // I(<p>)
    void ofBranch(const HBranch& b, uint32_t index) { *this = {b.pos.v, b.neg.v, index, b.port}; }
  };
  bool natureAttribute(NodeId n, HExprId& out);
  InternId attributedDiscipline(NodeId n, NodeId base, const std::string& attr);
  NodeId declaredAttribute(Symbol discipline, TK which, Symbol nature, std::string_view attr) const;
  Symbol parentNature(NodeId parent) const;
  bool looksLikeAccess(NodeId n, Symbol callee);
  HExprId accessExpr(NodeId n, Ctx& c);
  bool accessAllowed(NodeId n, const Ctx& c);
  bool terminalsOf(NodeId call, Terminals& t);
  bool namedTerminal(NodeId arg, NodeId call, bool only, uint32_t& end, Terminals& t, bool& understood);
  uint32_t rootedNet(NodeId member) const;
  bool terminalsOk(NodeId n, const Terminals& t);
  bool tiedToGround(HExprId access) const;
  bool isProbe(HExprId e) const;
  void addTarget(HExprId e);
  void checkProbeBranches();
  void checkIndirect();

  // ---- statements.cpp ----
  ScratchVec<uint32_t> pendingStmts_;  // what the expressions of the statement being read need before it
  std::vector<uint32_t> namedEvents_;  // the hidden variables of the named events (LRM 5.10.4)
  std::vector<uint32_t> newEvents_;    // ... those no analog block clears yet
  size_t initialBlocks_ = 0;           // `analog initial` blocks so far
  bool inAnalogInitial(const Ctx& c, DiagSpan at, const std::string& what);
  HStmtId stmt(NodeId n, Ctx& c);
  HStmtId stmtInner(NodeId n, Ctx& c);
  HStmtId blockStmt(NodeId n, Ctx& c);
  void blockVariables(NodeId decl, size_t mark, Symbol block, Ctx& c, ScratchVec<uint32_t>& stmts);
  HStmtId ifStmt(NodeId n, Ctx& c);
  HStmtId contribution(NodeId n, Ctx& c);
  HExprId branchTarget(NodeId n, Ctx& c);
  HStmtId indirectStmt(NodeId n, Ctx& c);
  HExprId equal(HExprId a, HExprId b, NodeId n);
  HStmtId analogEvent(NodeId n, Ctx& c);
  bool eventAllowed(NodeId n, const Ctx& c);
  HExprId eventTerm(NodeId n, const Ctx& c);
  HStmtId assignStmt(NodeId n, Ctx& c);
  HStmtId variableAssign(NodeId n, uint32_t var, NodeId base, const ScratchVec<NodeId>& indices, Ctx& c);
  HStmtId wholeArrayAssign(NodeId n, uint32_t var, Ctx& c);
  HStmtId sliceAssign(NodeId n, uint32_t var, const ScratchVec<NodeId>& indices, Ctx& c);
  HStmtId bitAssign(NodeId n, uint32_t var, HExprId index, HExprId value, Ctx& c);
  HStmtId signalAssign(NodeId n, uint32_t net, HExprId value, bool nonBlocking);
  void process(ProcessKind kind, NodeId n, NodeId body, NodeId events);
  HStmtId eventTrigger(NodeId n, Ctx& c);
  void analogInitial(NodeId n);
  void continuousAssign(NodeId n);
  void eventDecl(NodeId n);

  // ---- control.cpp ----
  struct JumpTarget {
    enum Kind : uint8_t { Loop, GenLoop, Block, Function } kind;
    Symbol name;              // Block: its name
    uint32_t brk = kNone32;   // Loop: the flag of `break`
    uint32_t cont = kNone32;  // Loop: the flag of `continue`
    uint32_t flag = kNone32;  // Block: of `disable`; Function: of `return`
  };
  ScratchVec<JumpTarget> jumps_;
  IdSet jumpSets_;       // the assignments that set a flag
  IdSet resolvedFlags_;  // the flags that guard nothing any more
  struct Genvar {
    Symbol name;
    bool bound;  // inside the loop it controls: its value is `value`
    int64_t value;
  };
  ScratchVec<Genvar> genvars_;
  HStmtId analogControl(NodeId n, Ctx& c);
  void pendingJumps(uint32_t s, ScratchVec<uint32_t>& out) const;
  HExprId anyFlag(const ScratchVec<uint32_t>& flags, NodeId n);
  ScratchVec<uint32_t> guardSeq(ScratchVec<uint32_t> ids, NodeId n, uint32_t exclude = kNone32);
  HStmtId setFlag(uint32_t flag, int32_t v, NodeId n);
  struct LoopBody {
    HStmtId stmt;
    JumpTarget jumps;  // the flags its `break` and `continue` set
  };
  HExprId condition(NodeId n, Ctx& c);
  LoopBody loopBody(NodeId body, Ctx& inner);
  HStmtId whileLoop(NodeId n, Ctx& c);
  HStmtId forLoop(NodeId n, Ctx& c);
  HStmtId repeatLoop(NodeId n, Ctx& c);
  ScratchVec<uint32_t> jumpLoop(HExprId cond, const LoopBody& body, uint32_t step, NodeId n);
  HStmtId jumpStmt(NodeId n, Ctx& c);
  HStmtId jumpError(NodeId n, const char* where, const char* note);
  HStmtId returnStmt(NodeId n, Ctx& c);
  HStmtId disableStmt(NodeId n, Ctx& c);
  Ctx loopCtx(const Ctx& c, NodeId n);
  struct CaseSelector {
    NodeId node;  // the case statement
    TK keyword;   // `case`, `casex`, `casez`
    HExprId e;
    uint32_t temp = 0;  // the hidden variable that holds it
    bool bad = false;   // it or a label is wrong: reported
  };
  HStmtId caseStmt(NodeId n, Ctx& c);
  HExprId caseLabel(NodeId label, CaseSelector& selector, Ctx& c, Ctx& arms);
  void genvarDecl(NodeId n);
  uint32_t genvarOf(NodeId assign) const;
  bool genvarValue(NodeId n, int64_t& out);
  HStmtId genvarLoop(NodeId n, uint32_t g, Ctx& c);

  // ---- system_tasks.cpp ----
  struct Monitor {
    SysTask task;
    uint32_t args, flag;
    NodeId node;
  };
  ScratchVec<Monitor> monitors_;
  struct SeedInit {  // the hidden seed variable of a call whose seed is a parameter expression
    uint32_t var, value;
    NodeId node;
  };
  ScratchVec<SeedInit> seedInits_;
  HStmtId taskEnable(NodeId n, Ctx& c);
  bool displayArgs(std::span<const uint32_t> args, ScratchVec<uint32_t>& ids, Ctx& c);
  HStmtId stringTask(NodeId n, Builtin b, Ctx& c);
  HStmtId systemTask(NodeId n, SysTask task, Ctx& c);
  bool taskArgsOk(SysTask task, const ScratchVec<uint32_t>& ids, std::span<const uint32_t> args);
  bool controlValueOk(SysTask task, HExprId e, NodeId at);
  void insertSeedInits();
  void appendMonitorChecks();
  HExprId displayed(HExprId e);
  bool checkDisplayArgs(std::span<const uint32_t> args, bool onlyFirstIsFormat);
};

}  // namespace vams::sema
