// The state of lowering one module or its parameter set-up (HIR -> AMIR). Private to src/lower/; start with
// lowerModuleToAmir() in lower_amir.cpp. The members are defined by subject:
//   lower_amir.cpp        statements, expressions, calls
//   place_variables.cpp   which variables live in memory and which are SSA values
//   constant_loops.cpp    what is known at compile time, and loops written out turn by turn
//   branches.cpp          which branch flows are unknowns of the system, and branches that share their nets
#pragma once
#include <algorithm>
#include <functional>
#include <optional>
#include <unordered_map>

#include "assigned.h"
#include "live.h"
#include "settle.h"
#include "vams/base/int_semantics.h"
#include "vams/base/arena.h"
#include "vams/base/pair_table.h"
#include "vams/lower/lower.h"

namespace vams {

// Column 4 of hir_ops.def: the AMIR op a unary/binary HIR op lowers to.
constexpr AOp kHopToAop[] = {
#define HOP(name, mnemonic, shape, aop) AOp::aop,
#include "vams/defs/hir_ops.def"
};

struct Lowering {
  // Temporaries of one module: they all go at once when the next module resets the arena.
  Arena& arena;
  const HModule& h;
  const Ast& ast;
  const InternPool& pool;
  const StringInterner& strings;
  DiagSink& diags;
  AmirModule& out;
  AmirBuilder b;
  ArenaVec<uint32_t> vars{arena};  // current SSA value of each variable

  // Undo log. Inside a conditional arm every assignment records (variable, value before).
  // Leaving the arm restores the variables from the log, and only variables in the log
  // can need a phi at the merge. (Copying `vars` at every `if` instead, as this code
  // used to, costs O(variables) per `if`: quadratic for a model with many of both.)
  struct Saved {
    uint32_t var, value;
  };
  ArenaVec<Saved> trail{arena};  // assignments of the arms being lowered, innermost last
  ArenaVec<Saved> joins{arena};  // scratch stack: (variable, value at the end of an arm)
  unsigned armDepth = 0;

  Lowering(Arena& scratch, const HModule& module, const Ast& tree, const InternPool& p, const StringInterner& s,
           DiagSink& d, AmirModule& o)
      : arena(scratch),
        h(module),
        ast(tree),
        pool(p),
        strings(s),
        diags(d),
        out(o),
        b(o, false, FpModel::Exact, module.exprs.size() + module.stmts.size()) {}

  void assign(uint32_t var, uint32_t value) {
    if (vars[var] == value) return;
    if (armDepth != 0) trail.push_back(Saved{var, vars[var]});
    vars[var] = value;
  }
  void leaveArm(size_t mark);

  // cur: condbr cond, T, E     T: thenArm(); br M     E: elseArm(); br M     M:
  // Blocks are appended in layout order. Returns what the arms returned.
  template <class Then, class Else>
  std::pair<uint32_t, uint32_t> diamond(uint32_t cond, uint32_t origin, Then&& thenArm, Else&& elseArm) {
    uint32_t from = b.currentBlock();
    uint32_t br = b.effect(AOp::CondBr, cond, 0, 0, origin);
    uint32_t thenBlock = b.startBlock(from);
    b.inst(br).b = thenBlock;
    uint32_t x = thenArm();
    uint32_t thenEnd = b.currentBlock(), thenBr = b.effect(AOp::Br, 0);
    uint32_t elseBlock = b.startBlock(from);
    b.inst(br).c = elseBlock;
    uint32_t y = elseArm();
    uint32_t elseEnd = b.currentBlock(), elseBr = b.effect(AOp::Br, 0);
    uint32_t merge = b.startBlock(thenEnd, elseEnd);
    b.inst(thenBr).a = merge;
    b.inst(elseBr).a = merge;
    return {x, y};
  }
  bool callsAnalogOperator(HExprId e) const;

  // A string value never holds a NUL character: a literal's \0 is removed (LRM 3.7).
  static std::string withoutNul(std::string_view text) {
    std::string out(text);
    std::erase(out, '\0');
    return out;
  }

  // A number as a cell of its type holds it: 64-bit integers by their bits.
  static double slotOf(const ConstValue& c) {
    return c.type == Type::Long ? longSlot(c.i) : c.isNumeric() ? c.asReal() : 0.0;
  }
  bool nothingToEvaluate(HExprId e) const {
    HOp op = h.op(e);
    return op == HOp::Const || op == HOp::ParamRef || op == HOp::VarRef || op == HOp::Error;
  }
  uint32_t unimplemented(NodeId node, const char* what);

  struct Ddt {
    AmirModule::DdtSite site;
    HExprId call;
  };
  ArenaVec<Ddt> ddts{arena};
  bool callsDdx = false;
  void contributedDdts(HExprId e, uint32_t first);
  uint32_t expr(HExprId e);
  uint32_t elementOfList(HExprId e);
  // Integers of more than 64 bits (wide.cpp).
  std::unordered_map<uint32_t, std::pair<std::vector<uint32_t>, uint32_t>>
      parts;  // of an expression, and for how many statements yet
  uint32_t ofWide(HExprId e);
  std::vector<uint32_t> words(HExprId e);
  void startScratch(uint32_t v);
  // Was an operation on two numbers of the source lowered? Without one, and without a constant
  // that is not finite itself, no value is known to be infinite (refuseNonFiniteContributions).
  bool constantArithmetic = false;
  bool isNumber(uint32_t v) const {
    while (v < out.body.insts.size() &&
           (out.body.insts[v].op == idx(AOp::Neg) || out.body.insts[v].op == idx(AOp::IntToReal)))
      v = out.body.insts[v].a;
    return b.isConst(v);
  }

  // ---- variables that keep their value from point to point ------------------------------------
  // A variable is an SSA value while every read of it follows an assignment in the same
  // evaluation. A read that an assignment does not always precede sees what the last
  // accepted point left in the variable (LRM 3.2), so such a variable lives in memory:
  // loaded on entry, stored on exit (assigned.h).
  ArenaVec<uint32_t> memoryOf{arena};  // per variable: its AmirModule::memory entry, or kNone32
  // Variables that are read and written through memory at every use, instead of being an
  // SSA value: arrays, and in a loop what the loop assigns (so that a loop needs no phi):
  // stored before it, loaded after it (loopVariables).
  ArenaVec<uint8_t> inMemory{arena};
  std::optional<LiveInLoops> carried;  // of a module with a loop: what goes from turn to turn
  unsigned loopDepth = 0;
  unsigned inlineDepth = 0;
  // What one call of the source may take with the calls it makes. Both bounds are needed: calls
  // with constant arguments fold to no instruction at all, and still take their time and space.
  static constexpr size_t kMostInlined = size_t(1) << 22;  // instructions
  static constexpr size_t kMostCalls = size_t(1) << 18;
  size_t callStart = 0;  // where that call began
  size_t callsInlined = 0;
  bool callTooLarge = false;
  void loopAssignments(HStmtId s, bool inLoop, VarSet& into);
  bool assigns(HStmtId s, uint32_t var);
  void outputsOf(HExprId e, bool inLoop, VarSet& into);
  void loopVariables(HStmtId s, ArenaVec<uint32_t>& found, ArenaVec<uint32_t>& local);
  uint32_t addMemory(uint32_t v);
  uint32_t internString(std::string_view text);
  bool assignedFirst();
  void placeVariables();

  // The cell of an array element: the index as the source writes it, mapped to 0..count-1.
  uint32_t cellIndex(uint32_t var, uint32_t index, uint32_t origin) {
    const HVar& hv = h.vars[var];
    uint32_t left = b.constant(static_cast<double>(hv.left), Type::Integer);
    return hv.descending ? b.value(AOp::Sub, Type::Integer, left, index, kNone32, origin)
                         : b.value(AOp::Sub, Type::Integer, index, left, kNone32, origin);
  }
  uint32_t readVar(uint32_t var, uint32_t index, uint32_t origin) {
    if (inMemory[var] && memoryOf[var] != kNone32)
      return b.value(AOp::Load, h.vars[var].type, memoryOf[var], index, kNone32, origin);
    return vars[var];
  }
  // A string value holds no NUL character: a literal keeps its \0 bytes only as an
  // argument of a display or format task (`%s` pads them, `%h` shows them); stored in a
  // variable or compared, it is the text without them (LRM 3.7; $sformat and $swrite
  // drop them from what they store as well).
  uint32_t storedString(uint32_t value) {
    if (value >= out.body.insts.size() || static_cast<AOp>(out.body.insts[value].op) != AOp::Const ||
        out.body.insts[value].type != Type::String)
      return value;
    std::string text = out.strings[static_cast<size_t>(out.consts[out.body.insts[value].a])];
    return text.find('\0') == std::string::npos ? value : b.stringConstant(withoutNul(text));
  }
  void writeVar(uint32_t var, uint32_t index, uint32_t value, uint32_t origin) {
    if (h.vars[var].type == Type::String) value = storedString(value);
    if (inMemory[var] && memoryOf[var] != kNone32)
      b.effect(AOp::Store, memoryOf[var], index, value, origin);
    else
      assign(var, value);
  }

  // An integer or real value as a variable of type `to` takes it.
  uint32_t converted(uint32_t value, Type from, Type to, uint32_t origin) {
    if (from == Type::Real && to == Type::Integer) return b.value(AOp::RealToInt, to, value, kNone32, kNone32, origin);
    if (from == Type::Integer && to == Type::Real) return b.value(AOp::IntToReal, to, value, kNone32, kNone32, origin);
    return value;
  }

  struct FunctionPlace {
    bool known = false;
    uint32_t active = 0;        // calls being inlined
    uint32_t* slots = nullptr;  // per variable of the function: its memory entry, or kNone32
  };
  ArenaVec<FunctionPlace> functionPlaces{arena};  // by function
  bool inlinesTooMuch(HExprId call);
  FunctionPlace& placeOf(uint32_t function);
  void startVariable(uint32_t v, uint32_t origin);
  uint32_t inlineCall(HExprId call);

  // The argument list of a call: `arg` cells chained back to front, evaluated front to
  // back. A parameter or port named as an argument is passed as its index.
  struct ArgValue {
    uint32_t value;
    HExprId expr;
    uint32_t cls = 0;  // argclass::kMore: a further word of the argument before
  };
  void evaluated(HExprId e, ArenaVec<ArgValue>& values);
  uint32_t argList(const ArenaVec<ArgValue>& values, uint32_t origin);
  std::unordered_map<uint32_t, uint32_t> tableSlots;  // $table_model call (HIR) -> its state slot
  uint32_t tableSlot(HExprId call);
  uint32_t callArgs(HExprId call);
  uint32_t ddx(HExprId call);

  // The flow unknown of the branch between two nets (its first, in AmirModule::flows), and
  // whether it is written the other way round; I(<p>) is no branch between nets.
  uint32_t flowOf(uint32_t pos, uint32_t neg, double& sign) {
    uint32_t p = flowPairs.find(pos, neg);
    if (p == PairTable::kNone) return kNone32;
    uint32_t k = flowOfPair[p];
    sign = out.flows[k].pos == pos && out.flows[k].neg == neg ? 1.0 : -1.0;
    return k;
  }
  bool readsFlowOf(HExprId e, uint32_t pos, uint32_t neg) const;

  void classifyBranches();
  bool onlyNoise(HExprId e) const;
  struct NoiseKey {
    uint32_t of, key;
  };
  ArenaVec<NoiseKey> noiseKeys{arena};  // the target's key or flow unknown -> its keyed noise branch
  uint32_t noiseBeside(HExprId target, double& sign);
  struct Flags {
    std::vector<uint8_t> on;
    bool has(uint32_t k) const { return k < on.size() && on[k]; }
  } potentialFlows;                      // the flow unknowns of branches with potential contributions
  PairTable flowPairs;                   // the pairs of nets of a branch with a flow unknown ...
  ArenaVec<uint32_t> flowOfPair{arena};  // ... and that unknown
  ArenaVec<uint32_t> portFlow{arena};    // per net: the flow unknown of its port branch, or kNone32
  ArenaVec<uint32_t> keyOfExpr{
      arena};  // per HIR expression: its keyed branch (kNone32: keyed by nets); empty if no pair has one
  ArenaVec<int8_t> keySign{arena};
  uint32_t keyOf(HExprId e, double& sign) const {
    if (e.v >= keyOfExpr.size() || keyOfExpr[e.v] == kNone32) return kNone32;
    sign = keySign[e.v];
    return keyOfExpr[e.v];
  }
  uint32_t argClass(HExprId e) const;
  uint32_t eventCondition(HExprId e);
  // ---- loops with a constant trip count ---------------------------------------------------------
  bool constantOf(uint32_t id, double& v, int depth = 6) const;
  bool known(HExprId e, double& v, uint32_t var = kNone32, double value = 0.0) const;
  // The size of a statement or an expression that computes and assigns, no more; 0 for one that
  // keeps a state, has an effect or is a loop: it stays one site.
  static constexpr uint32_t kUnrolledSize = 256, kMostTurns = 16;
  uint32_t plainSize(HExprId e) const;
  uint32_t plainSize(HStmtId s, uint32_t var, uint32_t& assignments) const;
  bool unrolled(HExprId cond, HStmtId body);

  template <class Then, class Else>
  void ifElse(uint32_t cond, uint32_t origin, Then&& thenBody, Else&& elseBody, std::optional<bool> taken = {}) {
    size_t mark = trail.size(), firstJoin = joins.size(), elseJoin = 0;
    ++armDepth;
    diamond(
        cond, origin,
        [&] {
          thenBody();
          leaveArm(mark);
          elseJoin = joins.size();
          return kNone32;
        },
        [&] {
          elseBody();
          leaveArm(mark);
          return kNone32;
        });
    --armDepth;
    // `vars` is back to what it was before the `if`; joins[firstJoin, elseJoin) is
    // what the then-arm assigned and joins[elseJoin, end) what the else-arm did.
    size_t t = firstJoin, e = elseJoin, end = joins.size();
    ArenaVec<Saved> numbers(arena);
    ArenaVec<double> values(arena);
    while (t < elseJoin || e < end) {
      bool inThen = t < elseJoin && (e == end || joins[t].var <= joins[e].var);
      bool inElse = e < end && (t == elseJoin || joins[e].var <= joins[t].var);
      uint32_t var = inThen ? joins[t].var : joins[e].var;
      uint32_t thenValue = inThen ? joins[t++].value : vars[var];
      uint32_t elseValue = inElse ? joins[e++].value : vars[var];
      double number;
      if (thenValue != elseValue && taken && constantOf(*taken ? thenValue : elseValue, number)) {
        numbers.push_back(Saved{var, 0});  // after the block's phis
        values.push_back(number);
        continue;
      }
      uint32_t merged = thenValue == elseValue ? elseValue : b.value(AOp::Phi, h.vars[var].type, thenValue, elseValue);
      assign(var, merged);  // an assignment of the enclosing arm, if there is one
    }
    for (uint32_t k = 0; k < numbers.size(); ++k)
      assign(numbers[k].var, b.constant(values[k], h.vars[numbers[k].var].type));
    joins.resize(firstJoin);
  }

  // A conditional inside an expression (`c ? x : y`, a short-circuit operand): like an
  // `if`, so that what an arm assigns (an inout argument of a function) is merged after it.
  // Returns the two arm values, for the caller's phi.
  template <class Then, class Else>
  std::pair<uint32_t, uint32_t> exprDiamond(uint32_t cond, uint32_t origin, Then&& thenArm, Else&& elseArm) {
    uint32_t x = kNone32, y = kNone32;
    ifElse(cond, origin, [&] { x = thenArm(); }, [&] { y = elseArm(); });
    return {x, y};
  }
  uint32_t callExpr(HExprId e, uint32_t origin);
  uint32_t impureCall(HExprId e, uint32_t origin);
  void stmt(HStmtId s);
  void whileLoop(HStmtId s, uint32_t origin);
  void contribute(HStmtId s, uint32_t origin);
};

// LRM 7.3.2.1: a contribution shall not be infinite or NaN; one that is at every point is refused (finite_check.cpp).
void refuseNonFiniteContributions(const AmirModule& m, const Ast& ast, Arena& arena, DiagSink& diags);
// AmirModule::setup (param_setup.cpp).
void lowerParamSetup(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings,
                     DiagSink& diags, AmirModule& main);

// A module being lowered grows its body in tables that every module of the thread reuses;
// the finished one is copied into tables of its exact size.
struct BodyInScratch {
  AmirModule& m;
  ir::Body& body;
  std::vector<double>& consts;
  explicit BodyInScratch(AmirModule& module) : m(module), body(spare().body), consts(spare().consts) { swap(); }
  ~BodyInScratch() {
    swap();
    m.body.insts.assign(body.insts.begin(), body.insts.end());
    m.body.origin.assign(body.origin.begin(), body.origin.end());
    m.body.blocks.assign(body.blocks.begin(), body.blocks.end());
    m.consts.assign(consts.begin(), consts.end());
    constexpr size_t kKeptInsts = 1u << 16;  // one huge module does not hold its memory for the rest of the run
    if (body.insts.capacity() > kKeptInsts) spare() = AmirModule();
  }
  BodyInScratch(const BodyInScratch&) = delete;
  BodyInScratch& operator=(const BodyInScratch&) = delete;

 private:
  static AmirModule& spare() {
    static thread_local AmirModule s;
    return s;
  }
  void swap() {
    std::swap(m.body, body);
    std::swap(m.consts, consts);
  }
};

}  // namespace vams
