// Lowering: HIR -> AMIR. Structured statements become a control-flow graph in SSA form;
// unary and binary operations are translated through the table in defs/hir_ops.def.
//
// `?:`, `&&` and `||` evaluate only the operand that is selected (the LRM requires
// short-circuit evaluation of exactly these three), so they are lowered to control
// flow like an `if`, not to a `select` or a strict `and` / `or`. An operand that is a
// constant, a parameter or a variable has nothing to evaluate, so with such operands
// the plain instruction is the same thing and is used instead.
#include <algorithm>

#include "vams/lower/lower.h"

namespace vams {
namespace {

// Column 4 of hir_ops.def: the AMIR op a unary/binary HIR op lowers to.
constexpr AOp kHopToAop[] = {
#define HOP(name, mnemonic, shape, aop, dop) AOp::aop,
#include "vams/defs/hir_ops.def"
};

struct Lowering {
  const HModule& h;
  const Ast& ast;
  const InternPool& pool;
  DiagSink& diags;
  AmirModule& out;
  AmirBuilder b;
  std::vector<uint32_t> vars;   // current SSA value of each variable

  // Undo log. Inside a conditional arm every assignment records (variable, value before).
  // Leaving the arm restores the variables from the log, and only variables in the log
  // can need a phi at the merge. (Copying `vars` at every `if` instead, as this code
  // used to, costs O(variables) per `if`: quadratic for a model with many of both.)
  struct Saved {
    uint32_t var, value;
  };
  std::vector<Saved> trail;     // assignments of the arms being lowered, innermost last
  std::vector<Saved> joins;     // scratch stack: (variable, value at the end of an arm)
  unsigned armDepth = 0;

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
    auto begin = joins.begin() + static_cast<ptrdiff_t>(first);
    std::sort(begin, joins.end(), [](const Saved& x, const Saved& y) { return x.var < y.var; });
    joins.erase(std::unique(begin, joins.end(), [](const Saved& x, const Saved& y) { return x.var == y.var; }), joins.end());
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
  bool nothingToEvaluate(HExprId e) const {
    HOp op = h.op(e);
    return op == HOp::Const || op == HOp::ParamRef || op == HOp::VarRef || op == HOp::Error;
  }

  uint32_t unimplemented(NodeId node, const char* what) {
    diags.report(DiagId::Unimplemented, tokenSpan(ast, node)).arg(what).label("the analog lowering cannot translate this yet")
        .note("see README.md, \"Where to change what\"");
    return b.zero();
  }

  uint32_t expr(HExprId e) {
    HOp op = h.op(e);
    Type type = h.type(e);
    uint32_t origin = h.nodeOf(e).v;
    switch (op) {
      case HOp::Error:
        return b.zero();
      case HOp::Const: {
        ConstValue v = pool.value(InternId(h.a(e)));
        if (!v.isNumeric()) return unimplemented(h.nodeOf(e), "a string value in analog code");
        return b.constant(v.asReal(), v.type);
      }
      case HOp::ParamRef:
        if (type == Type::String) return unimplemented(h.nodeOf(e), "a string parameter in analog code");
        return b.value(AOp::Param, type, h.a(e), kNone32, kNone32, origin);
      case HOp::VarRef:
        return vars[h.a(e)];
      case HOp::Potential:
        return b.value(AOp::Potential, Type::Real, h.a(e), h.b(e), kNone32, origin);
      case HOp::Flow:   // EXTEND: needs a branch-current unknown
        return unimplemented(h.nodeOf(e), "reading a flow (a current probe such as `I(a,b)` on the right-hand side)");
      case HOp::SignalRef:   // EXTEND: needs connect-module insertion
        return unimplemented(h.nodeOf(e), "reading a digital signal from analog code (connect modules)");
      case HOp::Select: {   // c ? x : y evaluates only x or only y
        HExprId thenExpr(h.extra[h.b(e)]), elseExpr(h.extra[h.b(e) + 1]);
        uint32_t c = expr(HExprId(h.a(e)));
        if (nothingToEvaluate(thenExpr) && nothingToEvaluate(elseExpr)) {
          uint32_t x = expr(thenExpr), y = expr(elseExpr);
          return b.value(AOp::Select, type, c, x, y, origin);
        }
        auto [x, y] = diamond(c, origin, [&] { return expr(thenExpr); }, [&] { return expr(elseExpr); });
        return b.value(AOp::Phi, type, x, y, kNone32, origin);
      }
      case HOp::LogAnd:
      case HOp::LogOr: {   // the right operand is evaluated only if the left one does not decide
        HExprId right(h.b(e));
        uint32_t x = expr(HExprId(h.a(e)));
        if (nothingToEvaluate(right)) {
          uint32_t y = expr(right);
          return b.value(kHopToAop[idx(op)], type, x, y, kNone32, origin);
        }
        auto truthOfRight = [&] {
          uint32_t y = expr(right);
          return b.value(AOp::CmpNe, type, y, b.zero(), kNone32, origin);
        };
        auto decided = [&] { return op == HOp::LogAnd ? b.zero() : b.constant(1.0, type); };
        auto [t, f] = op == HOp::LogAnd ? diamond(x, origin, truthOfRight, decided) : diamond(x, origin, decided, truthOfRight);
        return b.value(AOp::Phi, type, t, f, kNone32, origin);
      }
      case HOp::Call: {
        Builtin bi = static_cast<Builtin>(h.a(e));
        uint32_t x = h.b(e), n = h.extra[x];
        switch (info(bi).cls) {
          case BuiltinClass::Math: {
            uint32_t a0 = expr(HExprId(h.extra[x + 1]));
            uint32_t a1 = n > 1 ? expr(HExprId(h.extra[x + 2])) : kNone32;
            return b.value(AOp::Call, Type::Real, static_cast<uint32_t>(bi), a0, a1, origin);
          }
          case BuiltinClass::AnalogOp:
            if (bi == Builtin::Ddt) return b.value(AOp::Ddt, Type::Real, expr(HExprId(h.extra[x + 1])), out.numStates++, kNone32, origin);
            return unimplemented(h.nodeOf(e), "this analog operator");   // EXTEND(builtin): idt, transition, ...
          case BuiltinClass::SysFunc:
            return b.value(AOp::SysQuery, Type::Real, static_cast<uint32_t>(bi), kNone32, kNone32, origin);
        }
        return b.zero();
      }
      default: {   // Unary and Binary shapes: table-driven
        AOp aop = kHopToAop[idx(op)];
        if (aop == AOp::None_) return unimplemented(h.nodeOf(e), "this operation in analog code");
        uint32_t x = expr(HExprId(h.a(e)));
        uint32_t y = info(op).shape == HShape::Binary ? expr(HExprId(h.b(e))) : kNone32;
        return b.value(aop, type, x, y, kNone32, origin);
      }
    }
  }

  void stmt(HStmtId s) {
    uint32_t a = h.stmts.at<HModule::SA>(s.v), bb = h.stmts.at<HModule::SB>(s.v), c = h.stmts.at<HModule::SC>(s.v);
    uint32_t origin = h.stmts.at<HModule::SNode>(s.v);
    switch (h.stmts.at<HModule::SKind>(s.v)) {
      case HStmtKind::Error:
        break;
      case HStmtKind::Block:
        for (uint32_t i = 0; i < h.extra[a]; ++i) stmt(HStmtId(h.extra[a + 1 + i]));
        break;
      case HStmtKind::Assign: {
        uint32_t value = expr(HExprId(bb));
        assign(a, value);
        break;
      }
      case HStmtKind::Contribute: {
        HExprId target(a);
        uint32_t value = expr(HExprId(bb));
        b.effect(h.op(target) == HOp::Flow ? AOp::ContribFlow : AOp::ContribPotential, h.a(target), h.b(target), value, origin);
        break;
      }
      case HStmtKind::If: {
        // Structured control flow -> CFG, then SSA: a variable that ends the two arms
        // with different values becomes a phi (in variable order).
        uint32_t cond = expr(HExprId(a));
        size_t mark = trail.size(), firstJoin = joins.size(), elseJoin = 0;
        ++armDepth;
        diamond(
            cond, origin,
            [&] {
              stmt(HStmtId(bb));
              leaveArm(mark);
              elseJoin = joins.size();
              return kNone32;
            },
            [&] {
              if (c != kNone32) stmt(HStmtId(c));
              leaveArm(mark);
              return kNone32;
            });
        --armDepth;
        // `vars` is back to what it was before the `if`; joins[firstJoin, elseJoin) is
        // what the then-arm assigned and joins[elseJoin, end) what the else-arm did.
        size_t t = firstJoin, e = elseJoin, end = joins.size();
        while (t < elseJoin || e < end) {
          bool inThen = t < elseJoin && (e == end || joins[t].var <= joins[e].var);
          bool inElse = e < end && (t == elseJoin || joins[e].var <= joins[t].var);
          uint32_t var = inThen ? joins[t].var : joins[e].var;
          uint32_t thenValue = inThen ? joins[t++].value : vars[var];
          uint32_t elseValue = inElse ? joins[e++].value : vars[var];
          uint32_t merged = thenValue == elseValue ? elseValue : b.value(AOp::Phi, h.vars[var].type, thenValue, elseValue);
          assign(var, merged);   // an assignment of the enclosing arm, if there is one
        }
        joins.resize(firstJoin);
        break;
      }
      case HStmtKind::SignalAssign:
      case HStmtKind::SignalAssignNB:
        unimplemented(NodeId(origin), "driving a digital signal from analog code");
        break;
    }
  }
};

}  // namespace

void lowerModuleToAmir(const HModule& h, const Ast& ast, const InternPool& pool, DiagSink& diags, AmirModule& out) {
  out = AmirModule();
  out.name = h.name;
  out.stableId = h.stableId;
  for (const HNet& n : h.nets) out.nets.push_back(n.name);
  for (const HParam& p : h.params) {
    out.params.push_back(p.name);
    out.paramDefaults.push_back(p.value.isNumeric() ? p.value.asReal() : 0.0);
  }
  // Lowering emits what the source says; the `simplify` pass cleans up. That keeps
  // `--passes=none --dump=amir` an honest picture of the lowering.
  Lowering l{h, ast, pool, diags, out, AmirBuilder(out, false), {}, {}, {}, 0};
  l.vars.assign(h.vars.size(), l.b.zero());   // variables start at 0
  for (const HProcess& p : h.processes)
    if (p.kind == ProcessKind::Analog) l.stmt(p.body);
  l.b.effect(AOp::Ret);
}

}  // namespace vams
