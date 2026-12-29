// Lowering: HIR -> AMIR. Structured statements become a control-flow graph in SSA form;
// unary and binary operations are translated through the table in defs/hir_ops.def.
//
// `?:`, `&&` and `||` evaluate only the operand that is selected (the LRM requires
// short-circuit evaluation of exactly these three), so they are lowered to control
// flow like an `if`, not to a `select` or a strict `and` / `or`. An operand that is a
// constant, a parameter or a variable has nothing to evaluate, so with such operands
// the plain instruction is the same thing and is used instead.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <functional>
#include <unordered_map>

#include "vams/base/arena.h"
#include "vams/base/int_semantics.h"
#include "vams/base/pair_table.h"
#include "vams/lower/lower.h"
#include "assigned.h"
#include "live.h"
#include "settle.h"

namespace vams {
namespace {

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
  // Ends an arm that began when the log had `mark` entries: appends what the arm
  // assigned to `joins` (sorted by variable, one entry each) and undoes it.
  void leaveArm(size_t mark) {
    size_t first = joins.size();
    for (size_t k = mark; k < trail.size(); ++k) joins.push_back(Saved{trail[k].var, vars[trail[k].var]});
    for (size_t k = trail.size(); k-- > mark;) vars[trail[k].var] = trail[k].value;
    trail.resize(mark);
    if (joins.size() - first < 2) return;
    Saved* begin = joins.begin() + first;
    std::sort(begin, joins.end(), [](const Saved& x, const Saved& y) { return x.var < y.var; });
    joins.resize(static_cast<size_t>(
        std::unique(begin, joins.end(), [](const Saved& x, const Saved& y) { return x.var == y.var; }) -
        joins.begin()));
  }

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
  // An operand whose evaluation executes nothing.
  // Does the expression call an analog operator or event function? Such a call keeps
  // state from step to step, so it is evaluated at every step even where the expression
  // around it would skip it (a short-circuited operand, LRM 4.2.3 with 4.5.15).
  bool callsAnalogOperator(HExprId e) const {
    if (!e.valid()) return false;
    switch (h.op(e)) {
      case HOp::Call: {
        BuiltinClass cls = info(static_cast<Builtin>(h.a(e))).cls;
        if (cls == BuiltinClass::AnalogOp || cls == BuiltinClass::Event) return true;
        [[fallthrough]];
      }
      case HOp::UserCall: {
        uint32_t x = h.b(e);
        for (uint32_t i = 0; i < h.extra[x]; ++i)
          if (callsAnalogOperator(HExprId(h.extra[x + 1 + i]))) return true;
        return false;
      }
      case HOp::Select:
        return callsAnalogOperator(HExprId(h.a(e))) || callsAnalogOperator(HExprId(h.extra[h.b(e)])) ||
               callsAnalogOperator(HExprId(h.extra[h.b(e) + 1]));
      case HOp::VarIndex: return callsAnalogOperator(HExprId(h.b(e)));
      default:
        if (info(h.op(e)).shape == HShape::Unary) return callsAnalogOperator(HExprId(h.a(e)));
        if (info(h.op(e)).shape == HShape::Binary)
          return callsAnalogOperator(HExprId(h.a(e))) || callsAnalogOperator(HExprId(h.b(e)));
        return false;
    }
  }

  // A string value never holds a NUL character: a literal's \0 is removed (LRM 3.7).
  static std::string withoutNul(std::string_view text) {
    std::string out(text);
    std::erase(out, '\0');
    return out;
  }

  bool nothingToEvaluate(HExprId e) const {
    HOp op = h.op(e);
    return op == HOp::Const || op == HOp::ParamRef || op == HOp::VarRef || op == HOp::Error;
  }

  uint32_t unimplemented(NodeId node, const char* what) {
    diags.report(DiagId::Unimplemented, tokenSpan(ast, node))
        .arg(what)
        .label("the analog lowering cannot translate this yet")
        .note("see README.md, \"Where to change what\"");
    return b.zero();
  }

  struct Ddt {
    AmirModule::DdtSite site;
    HExprId call;
  };
  ArenaVec<Ddt> ddts{arena};
  bool callsDdx = false;
  // Of the ddt() calls from `first` on: those that are terms of the contributed value `e` are no unknowns.
  void contributedDdts(HExprId e, uint32_t first) {
    const HOp op = h.op(e);
    if (op == HOp::Call)
      for (uint32_t k = first; k < ddts.size(); ++k) ddts[k].site.unknown &= ddts[k].call != e;
    if (op == HOp::Add || op == HOp::Sub || op == HOp::Neg) contributedDdts(HExprId(h.a(e)), first);
    if (op == HOp::Add || op == HOp::Sub) contributedDdts(HExprId(h.b(e)), first);
  }

  uint32_t expr(HExprId e) {
    HOp op = h.op(e);
    Type type = h.type(e);
    uint32_t origin = h.nodeOf(e).v;
    switch (op) {
      case HOp::Error: return b.zero();
      case HOp::Const: {
        ConstValue v = pool.value(InternId(h.a(e)));
        if (v.type == Type::String)
          return b.stringConstant(strings.str(v.s));  // a literal keeps its \0 bytes until it is stored
        if (!v.isNumeric()) return b.zero();
        if (v.type == Type::Long) return b.constant(longSlot(v.i), Type::Long);
        return b.constant(v.asReal(), v.type);
      }
      case HOp::LongNorm: {  // the low w bits, extended by the signedness
        uint32_t x = expr(HExprId(h.a(e))), w = h.b(e) & 0xffff;
        if (w >= 64 || w == 0) return x;
        if (h.b(e) & 0x10000) {
          uint32_t k = b.constant(longSlot(64 - w), Type::Long);
          return b.value(AOp::AShr, Type::Long, b.value(AOp::Shl, Type::Long, x, k, kNone32, origin), k, kNone32,
                         origin);
        }
        return b.value(AOp::BitAnd, Type::Long, x,
                       b.constant(longSlot(static_cast<int64_t>((uint64_t(1) << w) - 1)), Type::Long), kNone32, origin);
      }
      case HOp::ParamRef: return b.value(AOp::Param, type, h.a(e), kNone32, kNone32, origin);
      case HOp::VarRef: return readVar(h.a(e), kNone32, origin);
      case HOp::IntImm: return b.constant(static_cast<double>(static_cast<int32_t>(h.a(e))), Type::Integer);
      case HOp::VarIndex: return readVar(h.a(e), cellIndex(h.a(e), expr(HExprId(h.b(e))), origin), origin);
      case HOp::UserCall: return inlineCall(e);
      case HOp::Potential: return b.value(AOp::Potential, Type::Real, h.a(e), h.b(e), kNone32, origin);
      case HOp::PortFlow: return b.value(AOp::FlowUnknown, Type::Real, portFlow[h.a(e)], kNone32, kNone32, origin);
      case HOp::Flow: {
        // The flow of a branch that has it as an unknown is that unknown; the flow of a
        // flow source is what the module contributes to the branch (LRM 5.4.2.2).
        double sign = 1.0;
        if (uint32_t key = keyOf(e, sign); key != kNone32) {
          uint32_t v = out.keyed[key].flow != kNone32
                           ? b.value(AOp::FlowUnknown, Type::Real, out.keyed[key].flow, kNone32, kNone32, origin)
                           : b.value(AOp::FlowProbeKeyed, Type::Real, key, kNone32, kNone32, origin);
          return sign > 0 ? v : b.value(AOp::Neg, Type::Real, v, kNone32, kNone32, origin);
        }
        uint32_t k = flowOf(h.a(e), h.b(e), sign);
        if (k == kNone32) return b.value(AOp::FlowProbe, Type::Real, h.a(e), h.b(e), kNone32, origin);
        uint32_t flow = b.value(AOp::FlowUnknown, Type::Real, k, kNone32, kNone32, origin);
        return sign > 0 ? flow : b.value(AOp::Neg, Type::Real, flow, kNone32, kNone32, origin);
      }
      case HOp::SignalRef:  // EXTEND: needs connect-module insertion
        return unimplemented(h.nodeOf(e), "reading a digital signal from analog code (connect modules)");
      case HOp::Select: {  // c ? x : y evaluates only x or only y
        HExprId thenExpr(h.extra[h.b(e)]), elseExpr(h.extra[h.b(e) + 1]);
        uint32_t c = expr(HExprId(h.a(e)));
        if (nothingToEvaluate(thenExpr) && nothingToEvaluate(elseExpr)) {
          uint32_t x = expr(thenExpr), y = expr(elseExpr);
          return b.value(AOp::Select, type, c, x, y, origin);
        }
        auto [x, y] = exprDiamond(c, origin, [&] { return expr(thenExpr); }, [&] { return expr(elseExpr); });
        return b.value(AOp::Phi, type, x, y, kNone32, origin);
      }
      case HOp::LogAnd:
      case HOp::LogOr: {  // the right operand is evaluated only if the left one does not decide
        HExprId right(h.b(e));
        uint32_t x = expr(HExprId(h.a(e)));
        if (nothingToEvaluate(right) || callsAnalogOperator(right)) {
          uint32_t y = expr(right);
          return b.value(kHopToAop[idx(op)], type, x, y, kNone32, origin);
        }
        auto truthOfRight = [&] {
          uint32_t y = expr(right);
          return b.value(AOp::CmpNe, type, y, b.zero(), kNone32, origin);
        };
        auto decided = [&] {
          return op == HOp::LogAnd ? b.zero() : b.constant(1.0, type);
        };
        auto [t, f] = op == HOp::LogAnd ? exprDiamond(x, origin, truthOfRight, decided)
                                        : exprDiamond(x, origin, decided, truthOfRight);
        return b.value(AOp::Phi, type, t, f, kNone32, origin);
      }
      case HOp::NetRef:  // only meaningful as an argument (see callArgs)
        return b.constant(static_cast<double>(h.a(e)), Type::Integer);
      case HOp::Call: {
        Builtin bi = static_cast<Builtin>(h.a(e));
        uint32_t x = h.b(e), n = h.extra[x];
        // EXTEND(builtin): how a new class of built-in is lowered.
        switch (info(bi).cls) {
          case BuiltinClass::Math: {
            uint32_t a0 = expr(HExprId(h.extra[x + 1]));
            uint32_t a1 = n > 1 ? expr(HExprId(h.extra[x + 2])) : kNone32;
            return b.value(AOp::Call, type, static_cast<uint32_t>(bi), a0, a1, origin);
          }
          case BuiltinClass::AnalogOp:
            // ddt(x [, abstol]): the tolerance is advice to the simulator, not part of the value.
            // (what a runner that controls its steps reads: AmirModule::ddts)
            if (bi == Builtin::Ddt) {
              ConstValue abstol;
              if (const HExprId t = n > 1 ? HExprId(h.extra[x + 2]) : HExprId(); t.valid())
                abstol = h.op(t) == HOp::Const                                  ? pool.value(InternId(h.a(t)))
                         : h.op(t) == HOp::ParamRef && h.a(t) < h.params.size() ? h.params[h.a(t)].value
                                                                                : ConstValue();
              ddts.push_back(Ddt{{out.numStates, origin, abstol.isNumeric() ? abstol.asReal() : NAN, true}, e});
              return b.value(AOp::Ddt, Type::Real, expr(HExprId(h.extra[x + 1])), out.numStates++, kNone32, origin);
            }
            if (bi == Builtin::Ddx) return ddx(e);
            [[fallthrough]];
          case BuiltinClass::Event: {
            uint32_t list = callArgs(e);
            return b.value(AOp::CallOp, type, static_cast<uint32_t>(bi), list, out.numStates++, origin);
          }
          case BuiltinClass::Impure: {
            // The call itself, then one `$scan$item` per variable it fills: item k of what
            // the call read, assigned only if the call produced that many items.
            // A $table_model site keeps its captured data: one state slot per site, even when
            // the site is in an analog function inlined at several calls (LRM 9.21.1).
            uint32_t slot = bi == Builtin::TableModel ? tableSlot(e) : out.numStates++;
            uint32_t count = b.value(AOp::CallOp, type, static_cast<uint32_t>(bi), callArgs(e), slot, origin);
            if (n > 0 &&
                builtinArgKind(bi, 0) == ArgKind::Seed) {  // the seed variable takes the advanced seed (item 0)
              HExprId seed(h.extra[x + 1]);
              if (seed.valid() && (h.op(seed) == HOp::VarRef || h.op(seed) == HOp::VarIndex)) {
                uint32_t which = b.constant(0.0, Type::Integer);
                uint32_t item = b.value(AOp::CallOp, Type::Integer, static_cast<uint32_t>(Builtin::ScanItem),
                                        b.value(AOp::Arg, Type::Integer, which, kNone32, argclass::kInteger, origin),
                                        out.numStates++, origin);
                uint32_t index =
                    h.op(seed) == HOp::VarIndex ? cellIndex(h.a(seed), expr(HExprId(h.b(seed))), origin) : kNone32;
                writeVar(h.a(seed), index, item, origin);
              }
              return count;
            }
            uint32_t k = 0;
            for (uint32_t i = 0; i < n; ++i) {
              HExprId a(h.extra[x + 1 + i]);
              if (!a.valid() || !isOutput(builtinArgKind(bi, i))) continue;
              uint32_t which = b.constant(static_cast<double>(k++), Type::Integer);
              uint32_t item = b.value(AOp::CallOp, h.type(a), static_cast<uint32_t>(Builtin::ScanItem),
                                      b.value(AOp::Arg, Type::Integer, which, kNone32, argclass::kInteger, origin),
                                      out.numStates++, origin);
              uint32_t index = h.op(a) == HOp::VarIndex ? cellIndex(h.a(a), expr(HExprId(h.b(a))), origin) : kNone32;
              uint32_t has = b.value(AOp::CmpGt, Type::Integer, count, which, kNone32, origin);
              uint32_t old = readVar(h.a(a), index, origin);
              writeVar(h.a(a), index, b.value(AOp::Select, h.type(a), has, item, old, origin), origin);
            }
            return count;
          }
          case BuiltinClass::SysFunc:
            if (n == 0 && (bi == Builtin::Temperature || bi == Builtin::Vt || bi == Builtin::Abstime))
              return b.value(AOp::SysQuery, Type::Real, static_cast<uint32_t>(bi), kNone32, kNone32, origin);
            if (bi == Builtin::Vt &&
                h.type(HExprId(h.extra[x + 1])) ==
                    Type::Real)  // as vams_sys_vt; no call, so that a class of repeated instances can hold it
              return b.value(AOp::Div, Type::Real,
                             b.value(AOp::Mul, Type::Real, b.constant(1.380649e-23, Type::Real),
                                     expr(HExprId(h.extra[x + 1])), kNone32, origin),
                             b.constant(1.602176634e-19, Type::Real), kNone32, origin);
            [[fallthrough]];
          case BuiltinClass::MathN:
          case BuiltinClass::Noise:
            return b.value(AOp::CallN, type, static_cast<uint32_t>(bi), callArgs(e), kNone32, origin);
        }
        return b.zero();
      }
      default: {  // Unary and Binary shapes: table-driven
        AOp aop = kHopToAop[idx(op)];
        if (aop == AOp::None_) return unimplemented(h.nodeOf(e), "this operation in analog code");
        uint32_t x = expr(HExprId(h.a(e)));
        uint32_t y = info(op).shape == HShape::Binary ? expr(HExprId(h.b(e))) : kNone32;
        if (info(op).shape == HShape::Binary &&
            h.type(HExprId(h.a(e))) == Type::String) {  // a string value: a literal's \0 removed
          x = storedString(x);
          y = storedString(y);
        }
        constantArithmetic |= isNumber(x) && isNumber(y);
        return b.value(aop, type, x, y, kNone32, origin);
      }
    }
  }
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

  // What the loops of statement `s` assign (`inLoop`: the statement is in one).
  void loopAssignments(HStmtId s, bool inLoop, VarSet& into) {
    uint32_t a = h.stmts.at<HModule::SA>(s.v), bb = h.stmts.at<HModule::SB>(s.v), c = h.stmts.at<HModule::SC>(s.v);
    switch (h.stmts.at<HModule::SKind>(s.v)) {
      case HStmtKind::Block:
        for (uint32_t i = 0; i < h.extra[a]; ++i) loopAssignments(HStmtId(h.extra[a + 1 + i]), inLoop, into);
        break;
      case HStmtKind::Assign:
        if (inLoop) into.insert(a);
        outputsOf(HExprId(bb), inLoop, into);
        break;
      case HStmtKind::AssignIndex:
        if (inLoop) into.insert(a);
        outputsOf(HExprId(bb), inLoop, into);
        outputsOf(HExprId(c), inLoop, into);
        break;
      case HStmtKind::If:
        outputsOf(HExprId(a), inLoop, into);
        loopAssignments(HStmtId(bb), inLoop, into);
        if (c != kNone32) loopAssignments(HStmtId(c), inLoop, into);
        break;
      case HStmtKind::Event: loopAssignments(HStmtId(bb), inLoop, into); break;
      case HStmtKind::While:
        outputsOf(HExprId(a), true, into);
        loopAssignments(HStmtId(bb), true, into);
        break;
      case HStmtKind::Contribute: outputsOf(HExprId(bb), inLoop, into); break;
      case HStmtKind::SysTask:
        for (uint32_t i = 0; i < h.extra[bb]; ++i) outputsOf(HExprId(h.extra[bb + 1 + i]), inLoop, into);
        break;
      default: break;
    }
  }
  bool assigns(HStmtId s, uint32_t var) {
    VarSet assigned(arena);
    if (s.valid()) loopAssignments(s, true, assigned);
    return assigned.has(var);
  }
  // A call inside a loop assigns its `output` arguments there: those of an analog
  // function, the variables a system function fills ($fgets, $sscanf, ...) and the seed
  // of a random function. Calls anywhere in the expression count.
  void outputsOf(HExprId e, bool inLoop, VarSet& into) {
    if (!inLoop || !e.valid()) return;
    HOp op = h.op(e);
    if (op == HOp::UserCall) {
      const HFunction& f = h.functions[h.a(e)];
      uint32_t cell = 0;
      for (uint32_t i = 0; i < f.args.size(); ++i)
        for (uint32_t k = 0; k < h.vars[f.args[i].var].count; ++k) {
          HExprId actual(h.extra[h.b(e) + 1 + cell++]);
          if (f.args[i].dir != PortDir::Input && (h.op(actual) == HOp::VarRef || h.op(actual) == HOp::VarIndex))
            into.insert(h.a(actual));
        }
    }
    if (op == HOp::Call) {
      Builtin bi = static_cast<Builtin>(h.a(e));
      for (uint32_t i = 0; i < h.extra[h.b(e)]; ++i) {
        HExprId actual(h.extra[h.b(e) + 1 + i]);
        ArgKind kind = builtinArgKind(bi, i);
        if ((isOutput(kind) || kind == ArgKind::Seed) && actual.valid() &&
            (h.op(actual) == HOp::VarRef || h.op(actual) == HOp::VarIndex))
          into.insert(h.a(actual));
      }
    }
    switch (op) {
      case HOp::Call:
      case HOp::UserCall:
        for (uint32_t i = 0; i < h.extra[h.b(e)]; ++i) outputsOf(HExprId(h.extra[h.b(e) + 1 + i]), inLoop, into);
        break;
      case HOp::Select:
        outputsOf(HExprId(h.a(e)), inLoop, into);
        outputsOf(HExprId(h.extra[h.b(e)]), inLoop, into);
        outputsOf(HExprId(h.extra[h.b(e) + 1]), inLoop, into);
        break;
      case HOp::VarIndex: outputsOf(HExprId(h.b(e)), inLoop, into); break;
      default:
        if (info(op).shape == HShape::Unary) outputsOf(HExprId(h.a(e)), inLoop, into);
        if (info(op).shape == HShape::Binary) {
          outputsOf(HExprId(h.a(e)), inLoop, into);
          outputsOf(HExprId(h.b(e)), inLoop, into);
        }
        break;
    }
  }

  // The scalar variables the loop `s` assigns that are SSA values where it stands: `found`
  // carry a value from turn to turn or out of the loop, `local` do not.
  void loopVariables(HStmtId s, ArenaVec<uint32_t>& found, ArenaVec<uint32_t>& local) {
    VarSet assigned(arena);
    loopAssignments(s, true, assigned);
    assigned.each([&](uint32_t v) {
      if (!inMemory[v]) (memoryOf[v] != kNone32 && (!carried || carried->carried(s, v)) ? found : local).push_back(v);
    });
  }

  uint32_t addMemory(uint32_t v) {
    AmirModule::MemoryVar mv{h.vars[v].name, h.vars[v].type, out.memoryCells(), h.vars[v].count, {}};
    const ConstValue& init = h.vars[v].init;
    auto cellValue = [&](const ConstValue& cv) {
      return cv.type == Type::String ? static_cast<double>(internString(withoutNul(strings.str(cv.s))))
             : cv.isNumeric()        ? cv.asReal()
                                     : 0.0;
    };
    if (!h.vars[v].inits.empty()) {  // real x[0:1] = '{1, 2}: per cell
      for (uint32_t k = 0; k < mv.count; ++k)
        mv.init.push_back(k < h.vars[v].inits.size() ? cellValue(h.vars[v].inits[k]) : 0.0);
      if (h.vars[v].type == Type::String) internString("");
    } else if (init.type == Type::String) {
      mv.init.assign(mv.count, cellValue(init));
    } else if (init.isNumeric()) {
      mv.init.assign(mv.count, init.asReal());
    }
    out.memory.push_back(std::move(mv));
    return static_cast<uint32_t>(out.memory.size() - 1);
  }
  uint32_t internString(std::string_view text) {
    if (out.strings.empty())
      out.strings.emplace_back();  // entry 0 is "": what a string variable holds before it is assigned
    for (uint32_t i = 0; i < out.strings.size(); ++i)
      if (out.strings[i] == text) return i;
    out.strings.emplace_back(text);
    return static_cast<uint32_t>(out.strings.size() - 1);
  }

  // Does a statement of the analog block itself (not one inside an `if`, a loop, an event) assign
  // every variable before the first expression that reads it? Expressions are numbered in source
  // order, so one pass over them tells. Most small models are like this; for any other one
  // ReadBeforeAssigned finds out which variables are not.
  bool assignedFirst() {
    if (!h.functions.empty() || h.processes.size() != 1 || h.processes[0].kind != ProcessKind::Analog) return false;
    ArenaVec<uint32_t> since(arena, h.vars.size(), kNone32);  // the expression a variable is assigned first
    const uint32_t body = h.processes[0].body.v;
    if (h.stmts.at<HModule::SKind>(body) != HStmtKind::Block) return false;
    const uint32_t* list = &h.extra[h.stmts.at<HModule::SA>(body)];
    for (uint32_t i = 1; i <= list[0]; ++i)
      if (h.stmts.at<HModule::SKind>(list[i]) == HStmtKind::Assign) {
        uint32_t& at = since[h.stmts.at<HModule::SA>(list[i])];
        at = std::min(at, h.stmts.at<HModule::SB>(list[i]));
      }
    const HOp* op = h.exprs.col<HModule::EOp>();
    const uint32_t* a = h.exprs.col<HModule::EA>();
    for (uint32_t e = 0; e < h.exprs.size(); ++e)
      if (op[e] == HOp::VarRef && since[a[e]] >= e) return false;
    return true;
  }
  void placeVariables() {
    internString("");  // string handle 0 is "": what a string variable holds before it is assigned
    if (h.vars.empty()) return;
    inMemory.assign(h.vars.size(), 0);
    VarSet persistent(arena), looped(arena);
    if (!assignedFirst()) {
      ReadBeforeAssigned scan(arena, h, pool, persistent);
      for (const HProcess& p : h.processes)
        if (p.kind == ProcessKind::Analog) scan.scan(p.body);
    }
    bool loops = false;  // what a loop assigns is only looked for where there is one
    for (HStmtKind k : h.stmts.column<HModule::SKind>()) loops |= k == HStmtKind::While;
    for (const HProcess& p : h.processes)
      if (p.kind == ProcessKind::Analog && loops) loopAssignments(p.body, false, looped);
    if (loops) {
      carried.emplace(arena, h, [this](HExprId e, double& v) { return known(e, v); });
      VarSet live(arena);  // read after the evaluation
      for (uint32_t v = 0; v < h.vars.size(); ++v)
        if (persistent.has(v) || h.vars[v].output || h.vars[v].isArray) live.insert(v);
      for (size_t k = h.processes.size(); k-- > 0;)
        if (h.processes[k].kind == ProcessKind::Analog) carried->scan(h.processes[k].body, live);
      for (const HFunction& f : h.functions) {
        if (!f.body.valid()) continue;
        VarSet after(arena);
        after.insert(f.result);
        for (const auto& arg : f.args)
          if (arg.dir != PortDir::Input) after.insert(arg.var);
        carried->scan(f.body, after);
      }
      looped.each([&](uint32_t v) { inMemory[v] = h.vars[v].isArray || carried->carriedByAny(v); });
    }
    memoryOf.assign(h.vars.size(), kNone32);
    for (uint32_t v = 0; v < h.vars.size(); ++v) {
      if (h.vars[v].function != kNone32) continue;  // placed per call, when the call is inlined
      if (h.vars[v].isArray) inMemory[v] = 1;
      if (!persistent.has(v) && !inMemory[v] && !h.vars[v].output)
        continue;  // an output variable: observable after the evaluation
      memoryOf[v] = addMemory(v);
      out.memory.back().retained = persistent.has(v) || h.vars[v].isArray;
      inMemory[v] = h.vars[v].isArray;
      if (h.vars[v].output)
        out.outputs.push_back(AmirModule::OutputVar{h.vars[v].name, h.vars[v].desc, h.vars[v].units, memoryOf[v]});
    }
  }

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
  // A call of an analog function, inlined: fresh storage for the function's variables
  // (they start at zero on every call, LRM 4.7.1), the arguments copied in, the body, the
  // `output` and `inout` arguments copied back, and the result read.
  uint32_t inlineCall(HExprId call) {
    const HFunction& f = h.functions[h.a(call)];
    uint32_t origin = h.nodeOf(call).v;
    if (inlineDepth > 64) return unimplemented(h.nodeOf(call), "a chain of more than 64 nested analog function calls");
    // Functions that call others twice double at every level: 25 of them make 2^25 copies of the last one.
    if (callTooLarge) return b.zero();
    if (inlineDepth == 0) {
      callStart = out.body.insts.size();
      callsInlined = 0;
    }
    if (++callsInlined > kMostCalls || out.body.insts.size() - callStart > kMostInlined) {
      callTooLarge = true;
      return unimplemented(
          h.nodeOf(call),
          "a function call that makes more than 262,144 calls or takes more than 4,194,304 operations, all told");
    }
    uint32_t x = h.b(call);
    // Arguments are evaluated in the caller's frame, before the callee's storage exists.
    // The call has one actual per cell of each formal (an array formal: one per element).
    struct Cell {
      uint32_t formal, k;  // argument i, its element k
    };
    ArenaVec<Cell> cells(arena);
    for (uint32_t i = 0; i < f.args.size(); ++i)
      for (uint32_t k = 0; k < h.vars[f.args[i].var].count; ++k) cells.push_back(Cell{i, k});
    ArenaVec<uint32_t> actual(arena, cells.size(), kNone32), actualIndex(arena, cells.size(), kNone32);
    for (uint32_t j = 0; j < cells.size(); ++j) {
      HExprId a(h.extra[x + 1 + j]);
      PortDir dir = f.args[cells[j].formal].dir;
      if (dir != PortDir::Input && h.op(a) == HOp::VarIndex)
        actualIndex[j] = cellIndex(h.a(a), expr(HExprId(h.b(a))), origin);
      if (dir == PortDir::Input)
        actual[j] = expr(a);
      else if (dir == PortDir::Inout)
        actual[j] = converted(readVar(h.a(a), actualIndex[j], origin), h.type(a),
                              h.vars[f.args[cells[j].formal].var].type, origin);
    }
    auto formalCell = [&](uint32_t j) {
      return h.vars[f.args[cells[j].formal].var].isArray ? b.constant(static_cast<double>(cells[j].k), Type::Integer)
                                                         : kNone32;
    };
    // Storage of the function's variables: SSA values like the module's, but memory for arrays
    // and for what a loop of the body assigns. The cells are the same for every call (no two
    // calls of one function are active at once, but for a recursion, which is refused above).
    if (functionPlaces.empty()) functionPlaces.assign(h.functions.size(), FunctionPlace());
    FunctionPlace& place = functionPlaces[h.a(call)];
    if (!place.known) {
      place.known = true;
      place.slots = arena.array<uint32_t>(f.numVars);
      VarSet looped(arena);
      if (f.body.valid()) loopAssignments(f.body, false, looped);
      for (uint32_t k = 0; k < f.numVars; ++k) {
        const uint32_t v = f.firstVar + k;
        place.slots[k] =
            (looped.has(v) && (!carried || carried->carriedByAny(v))) || h.vars[v].isArray ? addMemory(v) : kNone32;
        if (place.slots[k] != kNone32) out.memory.back().retained = false;
      }
    }
    const bool nested = place.active++ != 0;
    ArenaVec<uint32_t> savedSlot(arena, f.numVars, 0), savedMem(arena, f.numVars, 0), savedValue(arena, f.numVars, 0);
    for (uint32_t k = 0; k < f.numVars; ++k) {
      uint32_t v = f.firstVar + k;
      savedSlot[k] = memoryOf[v];
      savedMem[k] = inMemory[v];
      savedValue[k] = vars[v];
      memoryOf[v] = place.slots[k];
      if (nested && memoryOf[v] != kNone32) memoryOf[v] = addMemory(v);
      inMemory[v] = memoryOf[v] != kNone32 && h.vars[v].isArray;
      // Not static: every call starts from zero (or the declared initial value).
      if (!inMemory[v]) {
        const ConstValue& init = h.vars[v].init;
        assign(v, h.vars[v].type == Type::String
                      ? b.stringConstant(init.type == Type::String ? withoutNul(strings.str(init.s)) : std::string())
                      : b.constant(init.isNumeric() ? init.asReal() : 0.0, h.vars[v].type));
        continue;
      }
      const AmirModule::MemoryVar& mv = out.memory[memoryOf[v]];
      for (uint32_t cell = 0; cell < mv.count; ++cell) {
        double init = mv.init.empty() ? 0.0 : mv.init[cell];
        uint32_t value =
            h.vars[v].type == Type::String
                ? b.stringConstant(mv.init.empty() ? std::string_view()
                                                   : std::string_view(out.strings[static_cast<size_t>(init)]))
                : b.constant(init, h.vars[v].type);
        b.effect(AOp::Store, memoryOf[v], mv.count > 1 ? b.constant(static_cast<double>(cell), Type::Integer) : kNone32,
                 value, origin);
      }
    }
    for (uint32_t j = 0; j < cells.size(); ++j)
      if (actual[j] != kNone32) writeVar(f.args[cells[j].formal].var, formalCell(j), actual[j], origin);
    ++inlineDepth;
    if (f.body.valid()) stmt(f.body);
    --inlineDepth;
    uint32_t result = readVar(f.result, kNone32, origin);
    ArenaVec<uint32_t> outputs(arena, cells.size(), kNone32);
    for (uint32_t j = 0; j < cells.size(); ++j) {
      const HFunction::Arg& arg = f.args[cells[j].formal];
      if (arg.dir == PortDir::Input) continue;
      const Type from = h.vars[arg.var].type, to = h.type(HExprId(h.extra[x + 1 + j]));
      if (arg.dir == PortDir::Inout && from != to && !assigns(f.body, arg.var))
        continue;  // left untouched (LRM 4.7.2.4), not rounded
      outputs[j] = converted(readVar(arg.var, formalCell(j), origin), from, to, origin);
    }
    for (uint32_t k = 0; k < f.numVars; ++k) {
      memoryOf[f.firstVar + k] = savedSlot[k];
      inMemory[f.firstVar + k] = static_cast<uint8_t>(savedMem[k]);
      assign(f.firstVar + k, savedValue[k]);
    }
    --functionPlaces[h.a(call)].active;
    for (uint32_t j = 0; j < cells.size(); ++j)
      if (outputs[j] != kNone32) writeVar(h.a(HExprId(h.extra[x + 1 + j])), actualIndex[j], outputs[j], origin);
    return result;
  }

  // The argument list of a call: `arg` cells chained back to front, evaluated front to
  // back. A parameter or port named as an argument is passed as its index.
  struct ArgValue {
    uint32_t value;
    HExprId expr;
  };
  uint32_t argList(const ArenaVec<ArgValue>& values, uint32_t origin) {
    uint32_t list = kNone32;
    for (size_t i = values.size(); i-- > 0;) {
      HExprId e = values[i].expr;
      list = b.value(AOp::Arg, e.valid() ? h.type(e) : Type::Void, values[i].value, list,
                     e.valid() ? argClass(e) : argclass::kNull, origin);
    }
    return list;
  }
  std::unordered_map<uint32_t, uint32_t> tableSlots;  // $table_model call (HIR) -> its state slot
  uint32_t tableSlot(HExprId call) {
    auto [it, fresh] = tableSlots.try_emplace(call.v, out.numStates);
    if (fresh) ++out.numStates;
    return it->second;
  }
  uint32_t callArgs(HExprId call) {
    Builtin bi = static_cast<Builtin>(h.a(call));
    uint32_t x = h.b(call), n = h.extra[x];
    ArenaVec<ArgValue> values(arena);
    for (uint32_t i = 0; i < n; ++i) {
      HExprId a(h.extra[x + 1 + i]);
      ArgKind kind = builtinArgKind(bi, i);
      if (isOutput(kind)) continue;  // filled after the call (see the Impure case)
      if (!a.valid()) {              // a null argument of $swrite
        values.emplace_back(b.zero(), HExprId(kNone32 - 1));
        continue;
      }
      if (kind == ArgKind::Param && h.op(a) == HOp::ParamRef) {  // $param_given(p): which parameter, not its value
        values.emplace_back(b.constant(static_cast<double>(h.a(a)), Type::Integer), HExprId());
        continue;
      }
      values.emplace_back(expr(a), a);
    }
    uint32_t list = kNone32;
    for (size_t i = values.size(); i-- > 0;) {
      HExprId e = values[i].expr;
      if (e.v == kNone32 - 1) {
        list = b.value(AOp::Arg, Type::Void, values[i].value, list, argclass::kNull, h.nodeOf(call).v);
        continue;
      }
      Type t = e.valid() ? h.type(e) : Type::Integer;
      list =
          b.value(AOp::Arg, t, values[i].value, list, e.valid() ? argClass(e) : argclass::kInteger, h.nodeOf(call).v);
    }
    return list;
  }

  // ddx(expr, unknown): the partial derivative of expr with respect to one unknown of
  // the system (LRM 4.5.6). The unknown is passed as its index in the unknown vector.
  uint32_t ddx(HExprId call) {
    uint32_t x = h.b(call);
    HExprId operand(h.extra[x + 1]), access(h.extra[x + 2]);
    uint32_t value = expr(operand);
    uint32_t origin = h.nodeOf(call).v;
    uint32_t unknown = kNone32;
    double sign = 1.0;
    if (h.op(access) == HOp::Potential) {
      // V(a): the potential of net a. V(a,b) is taken as the unknown V(a) with b held.
      unknown = h.a(access);
    } else if (h.op(access) == HOp::Flow) {
      uint32_t key = keyOf(access, sign);
      uint32_t k = key != kNone32 ? out.keyed[key].flow : flowOf(h.a(access), h.b(access), sign);
      if (k != kNone32) unknown = static_cast<uint32_t>(out.nets.size()) + k;
    }
    // A flow that is no unknown of the system (its branch has only flow contributions, or
    // none): no expression depends on it as a variable; the derivative is 0 (LRM 4.5.6).
    if (unknown == kNone32) return b.constant(0.0, Type::Real);
    uint32_t index = b.constant(static_cast<double>(unknown), Type::Integer);
    uint32_t list = b.value(AOp::Arg, Type::Integer, index, kNone32, argclass::kInteger, origin);
    list = b.value(AOp::Arg, Type::Real, value, list, 0, origin);
    callsDdx = true;
    uint32_t d = b.value(AOp::CallOp, Type::Real, static_cast<uint32_t>(Builtin::Ddx), list, out.numStates++, origin);
    return sign > 0 ? d : b.value(AOp::Neg, Type::Real, d, kNone32, kNone32, origin);
  }

  // The flow unknown of the branch between two nets (its first, in AmirModule::flows), and
  // whether it is written the other way round; I(<p>) is no branch between nets.
  uint32_t flowOf(uint32_t pos, uint32_t neg, double& sign) {
    uint32_t p = flowPairs.find(pos, neg);
    if (p == PairTable::kNone) return kNone32;
    uint32_t k = flowOfPair[p];
    sign = out.flows[k].pos == pos && out.flows[k].neg == neg ? 1.0 : -1.0;
    return k;
  }

  bool readsFlowOf(HExprId e, uint32_t pos, uint32_t neg) const {
    if (!e.valid()) return false;
    HOp op = h.op(e);
    if (op == HOp::Flow) return (h.a(e) == pos && h.b(e) == neg) || (h.a(e) == neg && h.b(e) == pos);
    switch (op) {
      case HOp::Call:
      case HOp::UserCall: {
        uint32_t x = h.b(e);
        for (uint32_t i = 0; i < h.extra[x]; ++i)
          if (readsFlowOf(HExprId(h.extra[x + 1 + i]), pos, neg)) return true;
        return false;
      }
      case HOp::Select:
        return readsFlowOf(HExprId(h.a(e)), pos, neg) || readsFlowOf(HExprId(h.extra[h.b(e)]), pos, neg) ||
               readsFlowOf(HExprId(h.extra[h.b(e) + 1]), pos, neg);
      case HOp::VarIndex: return readsFlowOf(HExprId(h.b(e)), pos, neg);
      default:
        if (info(op).shape == HShape::Unary) return readsFlowOf(HExprId(h.a(e)), pos, neg);
        if (info(op).shape == HShape::Binary)
          return readsFlowOf(HExprId(h.a(e)), pos, neg) || readsFlowOf(HExprId(h.b(e)), pos, neg);
        return false;
    }
  }

  // What each variable and each flow source is computed from, without regard to the order of
  // the statements: node v < vars.size() is a variable, vars.size() + u is `uses[u]`, the
  // rest stand for conditions and for calls that assign their arguments.
  struct FlowCycles {
    const Lowering& l;
    std::vector<std::vector<uint32_t>> edges;
    std::vector<uint32_t> stack;
    std::vector<uint8_t> seen;
    std::function<uint32_t(uint32_t)> useOf;  // a Flow expression's flow source, or kNone32

    uint32_t node() {
      edges.emplace_back();
      return static_cast<uint32_t>(edges.size() - 1);
    }
    void reads(HExprId e, uint32_t from) {
      if (!e.valid()) return;
      const HModule& h = l.h;
      HOp op = h.op(e);
      switch (op) {
        case HOp::Flow:
          if (uint32_t u = useOf(e.v); u != kNone32) edges[from].push_back(static_cast<uint32_t>(h.vars.size()) + u);
          return;
        case HOp::VarRef: edges[from].push_back(h.a(e)); return;
        case HOp::VarIndex:
          edges[from].push_back(h.a(e));
          reads(HExprId(h.b(e)), from);
          return;
        case HOp::Call:
        case HOp::UserCall: {
          uint32_t call = node();
          edges[from].push_back(call);
          const uint32_t n = h.extra[h.b(e)];
          for (uint32_t i = 0; i < n; ++i) reads(HExprId(h.extra[h.b(e) + 1 + i]), call);
          auto assigned = [&](HExprId actual) {
            if (actual.valid() && (h.op(actual) == HOp::VarRef || h.op(actual) == HOp::VarIndex))
              edges[h.a(actual)].push_back(call);
          };
          if (op == HOp::Call) {
            for (uint32_t i = 0; i < n; ++i)
              if (ArgKind kind = builtinArgKind(static_cast<Builtin>(h.a(e)), i);
                  isOutput(kind) || kind == ArgKind::Seed)
                assigned(HExprId(h.extra[h.b(e) + 1 + i]));
          } else {
            uint32_t cell = 0;
            for (const auto& arg : h.functions[h.a(e)].args)
              for (uint32_t k = 0; k < h.vars[arg.var].count; ++k, ++cell)
                if (arg.dir != PortDir::Input) assigned(HExprId(h.extra[h.b(e) + 1 + cell]));
          }
          return;
        }
        case HOp::Select:
          reads(HExprId(h.a(e)), from);
          reads(HExprId(h.extra[h.b(e)]), from);
          reads(HExprId(h.extra[h.b(e) + 1]), from);
          return;
        default:
          if (info(op).shape == HShape::Unary || info(op).shape == HShape::Binary) reads(HExprId(h.a(e)), from);
          if (info(op).shape == HShape::Binary) reads(HExprId(h.b(e)), from);
      }
    }
    void statement(HStmtId s, uint32_t control) {
      const HModule& h = l.h;
      uint32_t a = h.stmts.at<HModule::SA>(s.v), b = h.stmts.at<HModule::SB>(s.v), c = h.stmts.at<HModule::SC>(s.v);
      auto assign = [&](uint32_t to) {
        if (control != kNone32) edges[to].push_back(control);
        reads(HExprId(b), to);
      };
      auto condition = [&] {
        uint32_t n = node();
        if (control != kNone32) edges[n].push_back(control);
        reads(HExprId(a), n);
        return n;
      };
      switch (h.stmts.at<HModule::SKind>(s.v)) {
        case HStmtKind::Block:
          for (uint32_t i = 0; i < h.extra[a]; ++i) statement(HStmtId(h.extra[a + 1 + i]), control);
          break;
        case HStmtKind::Assign: assign(a); break;
        case HStmtKind::AssignIndex:
          assign(a);
          reads(HExprId(c), a);
          break;
        case HStmtKind::Contribute: {
          uint32_t u = h.op(HExprId(a)) == HOp::Flow && c != 1 ? useOf(a) : kNone32;
          assign(u == kNone32 ? node() : static_cast<uint32_t>(h.vars.size()) + u);
          break;
        }
        case HStmtKind::If: {
          uint32_t n = condition();
          statement(HStmtId(b), n);
          if (c != kNone32) statement(HStmtId(c), n);
          break;
        }
        case HStmtKind::While:
        case HStmtKind::Event: statement(HStmtId(b), condition()); break;
        case HStmtKind::SysTask: {
          uint32_t n = node();
          for (uint32_t i = 0; i < h.extra[b]; ++i) reads(HExprId(h.extra[b + 1 + i]), n);
          break;
        }
        default: break;
      }
    }
    bool reachesItself(uint32_t start) {
      seen.assign(edges.size(), 0);
      stack.assign(1, start);
      while (!stack.empty()) {
        uint32_t n = stack.back();
        stack.pop_back();
        for (uint32_t t : edges[n]) {
          if (t == start) return true;
          if (!seen[t]) seen[t] = 1, stack.push_back(t);
        }
      }
      return false;
    }
  };

  // Which branches have their flow as an unknown of the system (AmirModule::flows): the
  // ones the module contributes a potential to, the ones whose flow it reads without
  // contributing to them (a short circuit, LRM 5.4.2), and flow sources whose
  // contribution reads their own flow (`I(b) <+ g*(V(b) - r*I(b))`): the branch equation
  // I = contributed is solved with the rest of the system. Other probed flow sources are
  // read with flow_probe.
  void classifyBranches() {
    // The common module only contributes flows to pairs of nets: then no flow is an
    // unknown and no pair needs a key, and there is nothing to work out. That is so if no
    // access is on a named branch, every contribution is a direct one to a flow, and there
    // is no flow (or port flow) expression besides those targets.
    if (h.accessBranch.empty()) {
      uint32_t flowExprs = 0, portFlows = 0, targets = 0, last = 0;
      for (HOp op : h.exprs.column<HModule::EOp>()) flowExprs += op == HOp::Flow, portFlows += op == HOp::PortFlow;
      bool plain = portFlows == 0;
      const uint32_t* target = h.stmts.col<HModule::SA>();
      const uint32_t* indirect = h.stmts.col<HModule::SC>();
      std::span<const HStmtKind> kinds = h.stmts.column<HModule::SKind>();
      for (uint32_t s = 0; s < kinds.size(); ++s)
        if (kinds[s] == HStmtKind::Contribute) {  // in rising order, so no target counts twice
          plain &= h.op(HExprId(target[s])) == HOp::Flow && indirect[s] != 1 && target[s] >= last;
          last = target[s] + 1;
          ++targets;
        }
      if (plain && targets == flowExprs) return;
    }
    // Which branch an access names: a named branch by its declaration, an access on nets
    // the unnamed branch of the pair. Pairs that only one branch uses keep the plain,
    // net-keyed operations; a pair that several use (LRM 3.12: each is its own branch)
    // gets keyed branches (AmirModule::keyed).
    ArenaVec<uint32_t> named(arena, h.exprs.size(), kNone32);
    for (const auto& [x, br] : h.accessBranch)
      if (x < named.size()) named[x] = br;
    keyOfExpr.assign(h.exprs.size(), kNone32);
    keySign.assign(h.exprs.size(), 1);
    ArenaVec<uint8_t> isTarget(arena, h.exprs.size(), 0);
    ArenaVec<uint32_t> accesses(arena);  // contribution targets and flow reads
    for (uint32_t s = 0; s < h.stmts.size(); ++s)
      if (h.stmts.at<HModule::SKind>(s) == HStmtKind::Contribute) {
        isTarget[h.stmts.at<HModule::SA>(s)] = 1;
        accesses.push_back(h.stmts.at<HModule::SA>(s));
      }
    for (uint32_t e = 0; e < h.exprs.size(); ++e)
      if (h.op(HExprId(e)) == HOp::Flow && !isTarget[e]) accesses.push_back(e);
    // What accesses each pair of nets: the unnamed branch, one named branch, or several.
    struct Pair {
      bool unnamed = false, unnamedTarget = false, severalNamed = false;
      uint32_t named = kNone32;     // the first named branch
      uint32_t firstUse = kNone32;  // its uses, a list
      bool ambiguous() const { return severalNamed || (unnamed && named != kNone32); }
    };
    PairTable pairTable(accesses.size());
    ArenaVec<Pair> pairs(arena);
    auto pairOf = [&](uint32_t pos, uint32_t neg) {
      uint32_t p = pairTable.add(pos, neg);
      if (p == pairs.size()) pairs.push_back(Pair{});
      return p;
    };
    for (uint32_t e : accesses) {
      Pair& pr = pairs[pairOf(h.a(HExprId(e)), h.b(HExprId(e)))];
      if (named[e] == kNone32)
        pr.unnamed = true, pr.unnamedTarget |= isTarget[e] != 0;
      else if (pr.named == kNone32)
        pr.named = named[e];
      else
        pr.severalNamed |= pr.named != named[e];
    }
    // An access on nets is an alias of the one named branch over them, unless the module
    // contributes to the nets themselves (then that unnamed branch is a branch of its own).
    bool aliased = false;
    for (Pair& pr : pairs)
      if (pr.unnamed && !pr.unnamedTarget && pr.named != kNone32 && !pr.severalNamed) {
        pr.unnamed = false;
        aliased = true;
      }
    if (aliased)
      for (uint32_t e = 0; e < h.exprs.size(); ++e) {
        HExprId x(e);
        if ((h.op(x) != HOp::Flow && h.op(x) != HOp::Potential) || named[e] != kNone32) continue;
        uint32_t p = pairTable.find(h.a(x), h.b(x));
        if (p != PairTable::kNone && !pairs[p].unnamed && !pairs[p].severalNamed) named[e] = pairs[p].named;
      }
    auto ambiguous = [&](uint32_t pos, uint32_t neg) {
      uint32_t p = pairTable.find(pos, neg);
      return p != PairTable::kNone && pairs[p].ambiguous();
    };
    // The branches the module uses, in order of first use.
    struct Use {
      uint32_t pos, neg;
      uint32_t branch = kNone32;  // the named branch, or kNone32: the unnamed one
      bool potential = false, flow = false, probed = false;
      bool implicit = false;    // a flow contribution to it reads its own flow
      uint32_t next = kNone32;  // the next use of the same pair of nets
    };
    ArenaVec<Use> uses(arena);
    auto use = [&](HExprId x) -> Use& {
      uint32_t p = pairOf(h.a(x), h.b(x));
      uint32_t br = pairs[p].ambiguous() ? named[x.v] : kNone32;
      for (uint32_t u = pairs[p].firstUse; u != kNone32; u = uses[u].next)
        if (uses[u].branch == br) return uses[u];
      Use added{h.a(x), h.b(x), br};
      if (br != kNone32) {
        // A declared ground net is the reference node (LRM 3.6.4), as in the accesses (sema).
        auto node = [&](NetId n) {
          return n.valid() && h.nets[n.v].ground ? kNone32 : n.v;
        };
        added.pos = node(h.branches[br].pos);
        added.neg = node(h.branches[br].neg);
        p = pairOf(added.pos, added.neg);
      }
      added.next = pairs[p].firstUse;
      pairs[p].firstUse = uses.size();
      uses.push_back(added);
      return uses.back();
    };
    for (uint32_t e : accesses) {
      HExprId x(e);
      if (!isTarget[e]) use(x).probed = true;
    }
    for (uint32_t s = 0; s < h.stmts.size(); ++s) {
      if (h.stmts.at<HModule::SKind>(s) != HStmtKind::Contribute) continue;
      HExprId target(h.stmts.at<HModule::SA>(s));
      bool indirect = h.stmts.at<HModule::SC>(s) == 1;  // its flow is an unknown, like a potential source's
      (h.op(target) == HOp::Flow && !indirect ? use(target).flow : use(target).potential) = true;
    }
    for (uint32_t s = 0; s < h.stmts.size(); ++s) {
      if (h.stmts.at<HModule::SKind>(s) != HStmtKind::Contribute) continue;
      HExprId target(h.stmts.at<HModule::SA>(s));
      if (h.op(target) != HOp::Flow) continue;
      Use& u = use(target);
      if (readsFlowOf(HExprId(h.stmts.at<HModule::SB>(s)), u.pos, u.neg)) u.implicit = true;
    }
    if (std::ranges::any_of(uses, [](const Use& u) { return u.probed && u.flow && !u.potential; })) {
      // ... and those whose contributions read it by way of others: through variables, and
      // through other flow sources (`I(b1) <+ g*V(b1) - k*I(b2); I(b2) <+ h*V(b2) - k*I(b1);`).
      FlowCycles g{*this, {}, {}, {}, [&](uint32_t e) {
                     const Use& u = use(HExprId(e));
                     return u.flow && !u.potential ? static_cast<uint32_t>(&u - uses.data()) : kNone32;
                   }};
      g.edges.resize(h.vars.size() + uses.size());
      for (const HProcess& p : h.processes) g.statement(p.body, kNone32);
      for (uint32_t i = 0; i < uses.size(); ++i)
        if (uses[i].probed && uses[i].flow && !uses[i].potential && !uses[i].implicit)
          uses[i].implicit = g.reachesItself(static_cast<uint32_t>(h.vars.size()) + i);
    }
    // Port branches (LRM 5.4.3): one flow unknown per port read with I(<p>).
    portFlow.assign(h.nets.size(), kNone32);
    for (uint32_t e = 0; e < h.exprs.size(); ++e)
      if (h.op(HExprId(e)) == HOp::PortFlow && portFlow[h.a(HExprId(e))] == kNone32) {
        portFlow[h.a(HExprId(e))] = static_cast<uint32_t>(out.flows.size());
        AmirModule::FlowBranch fb{h.a(HExprId(e)), kNone32, false};
        fb.port = true;
        out.flows.push_back(fb);
      }
    ArenaVec<uint32_t> keyOfUse(arena, uses.size(), kNone32);
    for (size_t i = 0; i < uses.size(); ++i) {
      const Use& u = uses[i];
      bool unknown = u.potential || (u.probed && (!u.flow || u.implicit));
      uint32_t flow = kNone32;
      if (unknown) {
        flow = static_cast<uint32_t>(out.flows.size());
        out.flows.push_back(AmirModule::FlowBranch{u.pos, u.neg, !u.potential && !u.flow});
        if (flowPairs.add(u.pos, u.neg) == flowOfPair.size()) flowOfPair.push_back(flow);
        if (u.potential) potentialFlows.on.resize(flow + 1, 0), potentialFlows.on[flow] = 1;
      }
      if (ambiguous(u.pos, u.neg)) {
        keyOfUse[i] = static_cast<uint32_t>(out.keyed.size());
        out.keyed.push_back(AmirModule::KeyedBranch{u.pos, u.neg, flow});
      }
    }
    // Every access on an ambiguous pair names its keyed branch (sign: written reversed).
    for (uint32_t e = 0; e < h.exprs.size(); ++e) {
      HExprId x(e);
      if (h.op(x) != HOp::Flow && h.op(x) != HOp::Potential) continue;
      if (!ambiguous(h.a(x), h.b(x))) continue;
      for (uint32_t i = pairs[pairOf(h.a(x), h.b(x))].firstUse; i != kNone32; i = uses[i].next)
        if (keyOfUse[i] != kNone32 && uses[i].branch == named[e]) {
          keyOfExpr[e] = keyOfUse[i];
          keySign[e] = uses[i].pos == h.a(x) && uses[i].neg == h.b(x) ? 1 : -1;
          break;
        }
    }
  }
  // A flow contribution of nothing but noise is 0 at every large-signal point, and published
  // models make it whatever the branch is (`V(d, di) <+ 0.0; ... I(d, di) <+ white_noise(...)`:
  // BSIM4 without a drain resistance). It does not turn a potential source into a flow source
  // (LRM 5.6.1.2 would): the generator lies beside the branch, on a branch of its own.
  bool onlyNoise(HExprId e) const {
    if (!e.valid()) return false;
    switch (h.op(e)) {
      case HOp::Neg: return onlyNoise(HExprId(h.a(e)));
      case HOp::Add:
      case HOp::Sub: return onlyNoise(HExprId(h.a(e))) && onlyNoise(HExprId(h.b(e)));
      case HOp::Mul: return onlyNoise(HExprId(h.a(e))) || onlyNoise(HExprId(h.b(e)));
      case HOp::Div: return onlyNoise(HExprId(h.a(e)));
      case HOp::Call:
        return info(static_cast<Builtin>(h.a(e))).cls == BuiltinClass::Noise &&
               static_cast<Builtin>(h.a(e)) != Builtin::AcStim;
      default: return false;
    }
  }
  struct NoiseKey {
    uint32_t of, key;
  };
  ArenaVec<NoiseKey> noiseKeys{arena};                  // the target's key or flow unknown -> its keyed noise branch
  uint32_t noiseBeside(HExprId target, double& sign) {  // kNone32: the branch is never a potential source
    uint32_t pos = h.a(target), neg = h.b(target), flow = kNone32, mark;
    if (const uint32_t key = keyOf(target, sign); key != kNone32) {
      pos = out.keyed[key].pos, neg = out.keyed[key].neg, flow = out.keyed[key].flow, mark = key | 0x80000000u;
    } else {
      if (const uint32_t p = flowPairs.find(pos, neg); p != PairTable::kNone) flow = flowOfPair[p];
      mark = flow;
      if (flow != kNone32 && out.flows[flow].pos != pos) std::swap(pos, neg), sign = -sign;
    }
    if (flow == kNone32 || out.flows[flow].probeOnly || !potentialFlows.has(flow)) return kNone32;
    for (const auto& [of, key] : noiseKeys)
      if (of == mark) return key;
    out.keyed.push_back(AmirModule::KeyedBranch{pos, neg, kNone32});
    noiseKeys.push_back(NoiseKey{mark, static_cast<uint32_t>(out.keyed.size() - 1)});
    return noiseKeys.back().key;
  }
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

  // How a display task formats this argument when no conversion says otherwise
  // (the U operand of `arg`; see argclass in ir/amir.h).
  uint32_t argClass(HExprId e) const {
    switch (h.type(e)) {
      case Type::String: return h.op(e) == HOp::Const ? argclass::kLiteral : 0;
      case Type::Integer:
      case Type::
          Long: {  // a relational, equality or logical result is one bit (1364 5.1.7 to 5.1.9): `%d` of it is one column
        const uint32_t shape = h.shapeOf(e);
        return std::min<uint32_t>(HModule::widthOf(shape), argclass::kBitsMask) |
               ((shape & HModule::kSignedShape) ? argclass::kSigned : 0);
      }
      default:
        if (h.op(e) == HOp::Call &&
            (static_cast<Builtin>(h.a(e)) == Builtin::Abstime || static_cast<Builtin>(h.a(e)) == Builtin::Realtime))
          return argclass::kTime;
        return 0;
    }
  }

  uint32_t eventCondition(HExprId e) {
    if (h.op(e) != HOp::LogOr) return expr(e);
    uint32_t x = eventCondition(HExprId(h.a(e)));
    uint32_t y = eventCondition(HExprId(h.b(e)));
    return b.value(AOp::LogOr, Type::Integer, x, y, kNone32, h.nodeOf(e).v);
  }

  // `if (cond) thenBody else elseBody`. Structured control flow -> CFG, then SSA: a
  // variable that ends the two arms with different values becomes a phi (in variable order).
  // ---- loops with a constant trip count ---------------------------------------------------------
  // The number an instruction computes from constants alone.
  bool constantOf(uint32_t id, double& v, int depth = 6) const {
    if (b.isConst(id, &v)) return true;
    if (depth == 0 || id >= out.body.insts.size()) return false;
    const ir::Inst& i = out.body.insts[id];
    const AOp op = static_cast<AOp>(i.op);
    if (i.type != Type::Real && i.type != Type::Integer) return false;
    const bool unary = op == AOp::Neg || op == AOp::IntToReal || op == AOp::RealToInt;
    double x = 0.0, y = 0.0;
    if (!unary && op != AOp::Add && op != AOp::Sub && op != AOp::Mul) return false;
    if (!constantOf(i.a, x, depth - 1) || (!unary && !constantOf(i.b, y, depth - 1))) return false;
    v = evalArith(op, i.type, x, y);
    return true;
  }
  // The number an expression has here, if it follows from constants; `var` counts as `value`.
  bool known(HExprId e, double& v, uint32_t var = kNone32, double value = 0.0) const {
    if (!e.valid()) return false;
    const HOp op = h.op(e);
    if (op == HOp::IntImm) return v = static_cast<double>(static_cast<int32_t>(h.a(e))), true;
    if (op == HOp::Const) {
      const ConstValue c = pool.value(InternId(h.a(e)));
      return (c.type == Type::Real || c.type == Type::Integer) && (v = c.asReal(), true);
    }
    if (op == HOp::VarRef) {
      const uint32_t which = h.a(e);
      if (which == var) return v = value, true;
      if (vars.empty() || (h.vars[which].type != Type::Real && h.vars[which].type != Type::Integer))
        return false;  // empty: before the first statement
      return !inMemory[which] && constantOf(vars[which], v);
    }
    const HShape shape = info(op).shape;
    if (shape != HShape::Unary && shape != HShape::Binary) return false;
    const HExprId x(h.a(e)), y(shape == HShape::Binary ? h.b(e) : kNone32);
    const AOp aop = kHopToAop[idx(op)];
    if (aop == AOp::None_ || op == HOp::Cvt || op == HOp::Bitcast || op == HOp::Div || op == HOp::Mod) return false;
    auto number = [&](HExprId o) {
      return h.type(o) == Type::Real || h.type(o) == Type::Integer;
    };
    double p = 0.0, q = 0.0;
    if (!number(e) || !number(x) || (y.valid() && !number(y))) return false;
    if (!known(x, p, var, value) || (y.valid() && !known(y, q, var, value))) return false;
    v = evalArith(aop, h.type(e), p, q);
    return true;
  }
  // The size of a statement or an expression that computes and assigns, no more; 0 for one that
  // keeps a state, has an effect or is a loop: it stays one site.
  static constexpr uint32_t kUnrolledSize = 256, kMostTurns = 16;
  uint32_t plainSize(HExprId e) const {
    if (!e.valid()) return 0;
    const HOp op = h.op(e);
    uint32_t size = 1;
    auto add = [&](HExprId x) {
      const uint32_t n = size ? plainSize(x) : 0;
      size = n ? size + n : 0;
    };
    switch (info(op).shape) {
      case HShape::Leaf: return op == HOp::Error ? 0 : 1;
      case HShape::Unary: add(HExprId(h.a(e))); return size;
      case HShape::Binary: add(HExprId(h.a(e))), add(HExprId(h.b(e))); return size;
      case HShape::Special: break;
    }
    const uint32_t x = h.b(e);
    if (op == HOp::VarIndex) return add(HExprId(x)), size;
    if (op == HOp::Select) return add(HExprId(h.a(e))), add(HExprId(h.extra[x])), add(HExprId(h.extra[x + 1])), size;
    if (op != HOp::Call || info(static_cast<Builtin>(h.a(e))).cls != BuiltinClass::Math) return 0;
    for (uint32_t i = 0; i < h.extra[x]; ++i) add(HExprId(h.extra[x + 1 + i]));
    return size;
  }
  uint32_t plainSize(HStmtId s, uint32_t var, uint32_t& assignments) const {
    const uint32_t a = h.stmts.at<HModule::SA>(s.v), bb = h.stmts.at<HModule::SB>(s.v),
                   c = h.stmts.at<HModule::SC>(s.v);
    switch (h.stmts.at<HModule::SKind>(s.v)) {
      case HStmtKind::Block: {
        uint32_t size = 1;
        for (uint32_t i = 0; i < h.extra[a]; ++i) {
          const uint32_t n = plainSize(HStmtId(h.extra[a + 1 + i]), var, assignments);
          if (n == 0 || (size += n) > kUnrolledSize) return 0;
        }
        return size;
      }
      case HStmtKind::Assign: assignments += a == var; return plainSize(HExprId(bb));
      case HStmtKind::AssignIndex: {
        const uint32_t x = plainSize(HExprId(bb)), y = plainSize(HExprId(c));
        return x && y ? x + y : 0;
      }
      case HStmtKind::If: {
        const uint32_t x = plainSize(HExprId(a)), y = plainSize(HStmtId(bb), var, assignments),
                       z = c == kNone32 ? 1 : plainSize(HStmtId(c), var, assignments);
        return x && y && z ? x + y + z : 0;
      }
      default: return 0;
    }
  }
  // `for (k = 0; k < 3; k = k + 1) ...` with a small body: its turns one after the other.
  bool unrolled(HExprId cond, HStmtId body) {
    HExprId counter = cond;  // the variable on the left of the comparison
    if (h.op(cond) < HOp::CmpLt || h.op(cond) > HOp::CmpNe) return false;
    counter = HExprId(h.a(cond));
    while (counter.valid() && h.op(counter) == HOp::IntToReal) counter = HExprId(h.a(counter));
    double value, holds;
    if (!counter.valid() || h.op(counter) != HOp::VarRef || !known(counter, value) || !known(cond, holds) ||
        holds == 0.0)
      return false;
    const uint32_t var = h.a(counter);
    if (h.stmts.at<HModule::SKind>(body.v) != HStmtKind::Block) return false;
    uint32_t assignments = 0;
    const uint32_t size = plainSize(body, var, assignments), list = h.stmts.at<HModule::SA>(body.v);
    if (size == 0 || assignments != 1) return false;
    HExprId next;  // the counter's assignment, on every way through the body
    for (uint32_t i = 0; i < h.extra[list]; ++i) {
      const HStmtId s(h.extra[list + 1 + i]);
      if (h.stmts.at<HModule::SKind>(s.v) == HStmtKind::Assign && h.stmts.at<HModule::SA>(s.v) == var)
        next = HExprId(h.stmts.at<HModule::SB>(s.v));
    }
    if (!next.valid()) return false;
    VarSet assigned(arena);  // what the body assigns is no constant of the loop
    ArenaVec<uint32_t> hidden(arena);
    loopAssignments(body, true, assigned);
    assigned.each([&](uint32_t v) {
      if (!inMemory[v]) inMemory[v] = 1, hidden.push_back(v);
    });
    double after[kMostTurns];  // the counter after each turn
    uint32_t turns = 0;
    bool counted = true;
    while (counted && holds != 0.0 && turns < kMostTurns && (turns + 1) * size <= kUnrolledSize) {
      counted = known(next, value, var, value) && known(cond, holds, var, value);
      after[turns++] = value;
    }
    counted = counted && holds == 0.0;
    for (uint32_t v : hidden) inMemory[v] = 0;
    if (!counted) return false;
    for (uint32_t k = 0; k < turns; ++k) {
      stmt(body);
      assign(var, b.constant(after[k], h.vars[var].type));
    }
    return true;
  }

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

  void stmt(HStmtId s) {
    uint32_t a = h.stmts.at<HModule::SA>(s.v), bb = h.stmts.at<HModule::SB>(s.v), c = h.stmts.at<HModule::SC>(s.v);
    uint32_t origin = h.stmts.at<HModule::SNode>(s.v);
    switch (h.stmts.at<HModule::SKind>(s.v)) {
      case HStmtKind::Error: break;
      case HStmtKind::Block:
        for (uint32_t i = 0; i < h.extra[a]; ++i) stmt(HStmtId(h.extra[a + 1 + i]));
        break;
      case HStmtKind::Assign: {
        uint32_t value = expr(HExprId(bb));
        writeVar(a, kNone32, value, origin);
        break;
      }
      case HStmtKind::AssignIndex: {
        uint32_t index = cellIndex(a, expr(HExprId(c)), origin);
        uint32_t value = expr(HExprId(bb));
        writeVar(a, index, value, origin);
        break;
      }
      case HStmtKind::While: {
        // pre: br H     H: cond; condbr cond, B, X     B: body; br H     X:
        // Every variable that carries a value around the back edge or out of the loop lives in
        // memory (placeVariables), so the loop needs no phi.
        if (unrolled(HExprId(a), HStmtId(bb))) break;
        ArenaVec<uint32_t> assigned(arena), local(arena), before(arena);
        loopVariables(s, assigned, local);
        for (uint32_t v : local) before.push_back(vars[v]);
        for (uint32_t v : assigned) {
          uint32_t value = vars[v];
          if (value == b.zero() && h.vars[v].type != Type::Real)
            value = h.vars[v].type == Type::String ? b.stringConstant("")
                                                   : b.constant(0.0, h.vars[v].type);  // not assigned yet
          b.effect(AOp::Store, memoryOf[v], kNone32, value, origin);
          inMemory[v] = 1;
        }
        uint32_t pre = b.currentBlock();
        uint32_t enter = b.effect(AOp::Br, 0, kNone32, kNone32, origin);
        uint32_t header = b.startBlock(pre, kNone32);
        b.inst(enter).a = header;
        uint32_t cond = expr(HExprId(a));
        uint32_t headerEnd = b.currentBlock();
        uint32_t br = b.effect(AOp::CondBr, cond, 0, 0, origin);
        uint32_t bodyBlock = b.startBlock(headerEnd);
        b.inst(br).b = bodyBlock;
        ++loopDepth;
        SettlingLoop turns(arena, h, [this](HExprId e, double& v) { return known(e, v); });
        ArenaVec<uint32_t> same(arena),
            found(arena);  // the variables one turn reads from the one before; as this turn finds them
        const char* everyTurn = std::getenv("VAMSC_SETTLED_LOOPS");  // measurement switch: 0: all of them
        const bool settles =
            !(everyTurn && everyTurn[0] == '0') && carried && turns.of(HExprId(a), HStmtId(bb)) &&
            turns.compare([&](uint32_t v) { return carried->carried(s, v); },
                          [&](uint32_t v) { same.push_back(v), found.push_back(readVar(v, kNone32, origin)); });
        stmt(HStmtId(bb));
        if (settles) {  // it left them all as they were: so will every turn after it (settle.h)
          uint32_t all = b.constant(1.0, Type::Integer);
          for (uint32_t k = 0; k < same.size(); ++k)
            all =
                b.value(AOp::LogAnd, Type::Integer, all,
                        b.value(AOp::Same, Type::Integer, found[k], readVar(same[k], kNone32, origin), kNone32, origin),
                        kNone32, origin);
          ifElse(
              all, origin,
              [&] {
                const uint32_t bound = expr(turns.bound);
                writeVar(turns.counter, kNone32,
                         turns.past == 0.0 ? bound
                                           : b.value(AOp::Add, Type::Integer, bound,
                                                     b.constant(turns.past, Type::Integer), kNone32, origin),
                         origin);
              },
              [] {});
        }
        --loopDepth;
        uint32_t latch = b.currentBlock();
        b.effect(AOp::Br, header, kNone32, kNone32, origin);
        out.body.blocks[header].pred[1] = latch;
        uint32_t exit = b.startBlock(headerEnd);
        b.inst(br).c = exit;
        for (uint32_t k = 0; k < local.size(); ++k)
          assign(local[k], before[k]);  // the body does not dominate what follows; nothing there reads it
        for (uint32_t v : assigned) {
          inMemory[v] = 0;
          assign(v, b.value(AOp::Load, h.vars[v].type, memoryOf[v], kNone32, kNone32, origin));
        }
        break;
      }
      case HStmtKind::Contribute: {
        HExprId target(a);
        const uint32_t before = ddts.size();
        uint32_t value = expr(HExprId(bb));
        if (ddts.size() != before) contributedDdts(HExprId(bb), before);
        double sign = 1.0;
        if (c == 1) {  // indirect (LRM 5.6.7): the equation of the branch's flow unknown
          b.effect(AOp::ContribIndirect, h.a(target), h.b(target), value, origin);
          break;
        }
        if (!potentialFlows.on.empty() && h.op(target) == HOp::Flow && onlyNoise(HExprId(bb))) {
          if (uint32_t key = noiseBeside(target, sign); key != kNone32) {
            if (sign < 0) value = b.value(AOp::Neg, Type::Real, value, kNone32, kNone32, origin);
            b.effect(AOp::ContribKeyed, key, 1u, value, origin);
            break;
          }
        }
        if (uint32_t key = keyOf(target, sign); key != kNone32) {
          if (sign < 0) value = b.value(AOp::Neg, Type::Real, value, kNone32, kNone32, origin);
          b.effect(AOp::ContribKeyed, key, h.op(target) == HOp::Flow ? 1u : 0u, value, origin);
          break;
        }
        b.effect(h.op(target) == HOp::Flow ? AOp::ContribFlow : AOp::ContribPotential, h.a(target), h.b(target), value,
                 origin);
        break;
      }
      case HStmtKind::If: {
        // Where the condition is a constant, a number the taken arm assigns stays one after the
        // `if`: the trip count of a loop may depend on it.
        std::optional<bool> taken;
        double number;
        if (carried && known(HExprId(a), number)) taken = number != 0.0;  // (carried: the module has a loop)
        uint32_t cond = expr(HExprId(a));
        ifElse(
            cond, origin, [&] { stmt(HStmtId(bb)); },
            [&] {
              if (c != kNone32) stmt(HStmtId(c));
            },
            taken);
        break;
      }
      case HStmtKind::SysTask: {
        // The arguments are evaluated in source order, then chained back to front:
        //   %k = arg value, %rest, class      systask $strobe, %first
        ArenaVec<ArgValue> values(arena);
        for (uint32_t i = 0; i < h.extra[bb]; ++i) {
          HExprId e(h.extra[bb + 1 + i]);
          values.emplace_back(e.valid() ? expr(e) : b.zero(), e);
        }
        uint32_t task = b.effect(AOp::SysTask, a, argList(values, origin), kNone32, origin);
        if (c == 1) b.inst(task).flags |= ir::kInitialTask;
        if (c == 2) b.inst(task).flags |= ir::kMonitorEmit;
        break;
      }
      case HStmtKind::Event: {
        // An event-controlled statement is a conditional whose condition is the event.
        // Every event function of an `or` list is evaluated at every point (it watches a
        // signal over time), so the list is a strict `or`, not a short-circuit one.
        uint32_t cond = eventCondition(HExprId(a));
        ifElse(cond, origin, [&] { stmt(HStmtId(bb)); }, [] {});
        break;
      }
      case HStmtKind::SignalAssign:
      case HStmtKind::SignalAssignNB: unimplemented(NodeId(origin), "driving a digital signal from analog code"); break;
    }
  }
};

}  // namespace

void lowerParamSetup(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings,
                     DiagSink& diags, AmirModule& main);

namespace {
// LRM 7.3.2.1: a contribution shall not be infinite or NaN; one that is at every point is
// refused here (a constant, or a variable assigned one, through + - * /). An infinity or
// NaN operand of + - * absorbs the other operand, as does the numerator of a quotient.
// Only a contribution every evaluation makes: one in a block on every path from the entry
// to the return (a guarded one may never be taken where it would be infinite).
void refuseNonFiniteContributions(const AmirModule& m, const Ast& ast, Arena& arena, DiagSink& diags) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  // Forward over the values (an operand stands before its use): is it a number computed
  // from constants, and is it never finite?
  enum : uint8_t { kNumber = 1, kNeverFinite = 2 };
  uint8_t* state = arena.array<uint8_t>(n + 1);
  double* number = arena.array<double>(n + 1);
  uint8_t anyNeverFinite = 0;
  state[n] = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = insts[i];
    const AOp op = static_cast<AOp>(in.op);
    uint8_t s = 0;
    if (in.type == Type::Real || in.type == Type::Integer) {
      auto operand = [&](uint32_t v) {
        return v < i ? v : n;
      };
      switch (op) {
        case AOp::Const:
          number[i] = m.consts[in.a];
          s = kNumber;
          break;
        case AOp::Neg:
        case AOp::IntToReal: {
          const uint32_t a = operand(in.a);
          s = state[a] & (op == AOp::Neg ? kNumber | kNeverFinite : kNumber);
          if (s & kNumber) number[i] = evalArith(op, in.type, number[a], 0.0);
          break;
        }
        case AOp::Add:
        case AOp::Sub:
        case AOp::Mul:
        case AOp::Div: {
          const uint32_t a = operand(in.a), b = operand(in.b);
          s = static_cast<uint8_t>((state[a] & state[b] & kNumber) |
                                   ((op == AOp::Div ? state[a] : state[a] | state[b]) & kNeverFinite));
          if (s & kNumber) number[i] = evalArith(op, in.type, number[a], number[b]);
          break;
        }
        case AOp::Select: s = state[operand(in.b)] & state[operand(in.c)] & kNeverFinite; break;
        case AOp::Phi: s = state[operand(in.a)] & state[operand(in.b)] & kNeverFinite; break;
        default: break;
      }
      if (s & kNumber) s = static_cast<uint8_t>(kNumber | (std::isfinite(number[i]) ? 0 : kNeverFinite));
      if (in.type == Type::Integer) s &= kNumber;
    }
    state[i] = s;
    anyNeverFinite |= s;
  }
  if (!(anyNeverFinite & kNeverFinite)) return;

  const auto& blocks = m.body.blocks;
  if (blocks.size() > 256) return;
  auto always = [&](uint32_t skip) {  // the return cannot be reached from the entry without block `skip`
    if (skip == 0) return true;
    std::vector<uint8_t> seen(blocks.size(), 0);
    std::vector<uint32_t> work{0};
    seen[0] = 1;
    while (!work.empty()) {
      uint32_t bk = work.back();
      work.pop_back();
      if (blocks[bk].count == 0) continue;
      if (static_cast<AOp>(insts[blocks[bk].first + blocks[bk].count - 1].op) == AOp::Ret) return false;
      uint32_t next[2];
      for (int k = ir::successors(m.body, bk, next); k-- > 0;)
        if (next[k] < blocks.size() && next[k] != skip && !seen[next[k]]) seen[next[k]] = 1, work.push_back(next[k]);
    }
    return true;
  };
  for (uint32_t bk = 0; bk < blocks.size(); ++bk)
    for (uint32_t i = blocks[bk].first; i < blocks[bk].first + blocks[bk].count; ++i) {
      const ir::Inst& in = insts[i];
      const AOp op = static_cast<AOp>(in.op);
      if (op != AOp::ContribFlow && op != AOp::ContribPotential && op != AOp::ContribKeyed) continue;
      if (in.c >= n || !(state[in.c] & kNeverFinite) || !always(bk)) continue;
      uint32_t origin = i < m.body.origin.size() ? m.body.origin[i] : 0;
      const bool known = (state[in.c] & kNumber) != 0;
      diags.report(DiagId::ContribNotFinite, origin ? tokenSpan(ast, NodeId(origin)) : DiagSpan())
          .arg(known && std::isnan(number[in.c]) ? "NaN"
               : known                           ? "infinite"
                                                 : "infinite or NaN")
          .label("the value contributed")
          .note("a contribution must be a finite number (LRM 7.3.2.1)");
    }
}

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

// Returns whether the body calls ddx().
bool lowerBody(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings, DiagSink& diags,
               AmirModule& out) {
  static thread_local Arena arena;
  arena.reset();
  BodyInScratch scratch(out);
  // Lowering emits what the source says; the `simplify` pass cleans up. That keeps
  // `--passes=none --dump=amir` an honest picture of the lowering.
  Lowering l(arena, h, ast, pool, strings, diags, out);
  l.classifyBranches();
  l.placeVariables();
  l.vars.assign(h.vars.size(), l.b.zero());  // a variable that is always assigned before it is read needs no storage
  auto kept = [&](uint32_t v) {
    return l.memoryOf[v] != kNone32 && !l.inMemory[v] && (h.vars[v].output || out.memory[l.memoryOf[v]].retained);
  };
  for (uint32_t v = 0; v < h.vars.size(); ++v)
    if (kept(v)) l.vars[v] = l.b.value(AOp::Load, h.vars[v].type, l.memoryOf[v]);
  for (const HProcess& p : h.processes)
    if (p.kind == ProcessKind::Analog) l.stmt(p.body);
  for (uint32_t v = 0; v < h.vars.size(); ++v)
    if (kept(v)) l.b.effect(AOp::Store, l.memoryOf[v], kNone32, l.vars[v]);
  l.b.effect(AOp::Ret);
  for (const Lowering::Ddt& d : l.ddts)
    if (d.site.unknown || !std::isnan(d.site.abstol)) out.ddts.push_back(d.site);
  if (l.constantArithmetic || !std::ranges::all_of(out.consts, [](double c) { return std::isfinite(c); }))
    refuseNonFiniteContributions(out, ast, arena, diags);
  return l.callsDdx;
}
}  // namespace

void lowerModuleToAmir(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings,
                       DiagSink& diags, AmirModule& out, bool paramSetup) {
  out = AmirModule();
  out.name = h.name;
  out.stableId = h.stableId;
  out.nets.reserve(h.nets.size());
  for (const HNet& n : h.nets) out.nets.push_back(n.name);
  out.params.reserve(h.params.size());
  out.paramDefaults.reserve(h.params.size());
  for (const HParam& p : h.params) {
    out.params.push_back(p.name);
    out.paramDefaults.push_back(p.value.type == Type::Long ? longSlot(p.value.i)
                                : p.value.isNumeric()      ? p.value.asReal()
                                                           : 0.0);
  }
  if (lowerBody(h, ast, pool, strings, diags, out)) expandDdx(out);
  if (paramSetup) lowerParamSetup(h, ast, pool, strings, diags, out);
}

// The parameter set-up module (AmirModule::setup): every parameter from the card, its
// dependent default computed from the parameters before it, its range checked.
void lowerParamSetup(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings,
                     DiagSink& diags, AmirModule& main) {
  main.setup.clear();
  if (h.params.empty()) return;
  static thread_local Arena arena;
  arena.reset();
  main.setup.reserve(1);
  AmirModule& out = main.setup.emplace_back();
  out.name = main.name;
  out.stableId = main.stableId;
  out.nets = main.nets;
  out.params = main.params;
  out.paramDefaults = main.paramDefaults;
  BodyInScratch scratch(out);
  Lowering l(arena, h, ast, pool, strings, diags, out);
  AmirBuilder& b = l.b;
  for (uint32_t i = 0; i < h.params.size(); ++i) {
    const HParam& p = h.params[i];
    uint32_t origin = p.node.v;
    uint32_t index = b.constant(static_cast<double>(i), Type::Integer);
    uint32_t list = b.value(AOp::Arg, Type::Integer, index, kNone32, argclass::kInteger, origin);
    uint32_t given =
        b.value(AOp::CallN, Type::Integer, static_cast<uint32_t>(Builtin::ParamGiven), list, kNone32, origin);
    uint32_t in = b.value(AOp::ParamIn, p.type, i, kNone32, kNone32, origin);
    uint32_t fallback;
    if (p.init.valid() && h.type(p.init) != Type::Error)
      fallback = l.expr(p.init);
    else if (p.type == Type::String)
      fallback = b.stringConstant(p.value.type == Type::String ? std::string(strings.str(p.value.s)) : std::string());
    else if (p.type == Type::Long)
      fallback =
          b.constant(longSlot(p.value.type == Type::Long || p.value.type == Type::Integer ? p.value.i : 0), Type::Long);
    else
      fallback = b.constant(p.value.isNumeric() ? p.value.asReal() : 0.0, p.type);
    uint32_t v = b.value(AOp::Select, p.type, given, in, fallback, origin);
    b.effect(AOp::ParamSet, i, v, kNone32, origin);
    // The value-range clauses (LRM 3.4.2): inside one `from` interval or string (if any),
    // inside no `exclude`.
    if (p.hasConstraints() && !p.isArray()) {
      if (p.type == Type::Long) v = b.value(AOp::Cvt, Type::Real, v, kNone32, kNone32, origin);  // the bounds are reals
      auto inRange = [&](const HRange& r) {
        // A bound that reads a parameter is the card's (LRM 3.4.2: checked against the values in use).
        uint32_t lo = r.loExpr.valid() ? l.expr(r.loExpr) : b.constant(r.lo),
                 hi = r.hiExpr == r.loExpr && r.lo == r.hi ? lo
                      : r.hiExpr.valid()                   ? l.expr(r.hiExpr)
                                                           : b.constant(r.hi);
        if (r.loInclusive && r.hiInclusive && lo == hi)
          return b.value(AOp::CmpEq, Type::Integer, v, lo, kNone32, origin);
        uint32_t above = b.value(r.loInclusive ? AOp::CmpGe : AOp::CmpGt, Type::Integer, v, lo, kNone32, origin);
        uint32_t below = b.value(r.hiInclusive ? AOp::CmpLe : AOp::CmpLt, Type::Integer, v, hi, kNone32, origin);
        return b.value(AOp::LogAnd, Type::Integer, above, below, kNone32, origin);
      };
      auto isString = [&](Symbol sym) {
        return b.value(AOp::CmpEq, Type::Integer, v, b.stringConstant(Lowering::withoutNul(strings.str(sym))), kNone32,
                       origin);
      };
      uint32_t inFrom = kNone32, excluded = kNone32;
      auto any = [&](uint32_t& acc, uint32_t c) {
        acc = acc == kNone32 ? c : b.value(AOp::LogOr, Type::Integer, acc, c, kNone32, origin);
      };
      if (p.type == Type::String) {
        for (Symbol sym : p.fromStrings) any(inFrom, isString(sym));
        if (p.fromStringSet && inFrom == kNone32) inFrom = b.constant(0.0, Type::Integer);
        for (Symbol sym : p.excludeStrings) any(excluded, isString(sym));
      } else {
        for (const HValueRange& vr : p.ranges) any(vr.exclude ? excluded : inFrom, inRange(vr.r));
      }
      uint32_t ok = inFrom == kNone32 ? b.constant(1.0, Type::Integer) : inFrom;
      if (excluded != kNone32)
        ok = b.value(AOp::LogAnd, Type::Integer, ok,
                     b.value(AOp::LogNot, Type::Integer, excluded, kNone32, kNone32, origin), kNone32, origin);
      b.effect(AOp::ParamCheck, i, ok, kNone32, origin);
    }
  }
  b.effect(AOp::Ret);
}

}  // namespace vams
