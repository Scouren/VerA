// Lowering: HIR -> AMIR. Structured statements become a control-flow graph in SSA form;
// unary and binary operations are translated through the table in defs/hir_ops.def.
#include "vams/lower/lower.h"

#include <functional>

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
  const StringInterner& strings;
  DiagSink& diags;
  AmirModule& out;
  AmirBuilder b;
  std::vector<uint32_t> vars;   // current SSA value of each variable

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
        if (v.type == Type::String) return b.stringConstant(strings.str(v.s));
        if (!v.isNumeric()) return b.zero();
        return b.constant(v.asReal(), v.type);
      }
      case HOp::ParamRef:
        if (type == Type::String) return unimplemented(h.nodeOf(e), "a string parameter in analog code");
        return b.value(AOp::Param, type, h.a(e), kNone32, kNone32, origin);
      case HOp::VarRef:
        return vars[h.a(e)];
      case HOp::Potential:
        return b.value(AOp::Potential, Type::Real, h.a(e), h.b(e), kNone32, origin);
      case HOp::Flow: {
        // The flow of a branch that has it as an unknown is that unknown; the flow of a
        // flow source is what the module contributes to the branch (LRM 5.4.2.2).
        double sign = 1.0;
        uint32_t k = flowOf(h.a(e), h.b(e), sign);
        if (k == kNone32) return b.value(AOp::FlowProbe, Type::Real, h.a(e), h.b(e), kNone32, origin);
        uint32_t flow = b.value(AOp::FlowUnknown, Type::Real, k, kNone32, kNone32, origin);
        return sign > 0 ? flow : b.value(AOp::Neg, Type::Real, flow, kNone32, kNone32, origin);
      }
      case HOp::SignalRef:   // EXTEND: needs connect-module insertion
        return unimplemented(h.nodeOf(e), "reading a digital signal from analog code (connect modules)");
      case HOp::Select: {
        uint32_t c = expr(HExprId(h.a(e)));
        uint32_t x = expr(HExprId(h.extra[h.b(e)])), y = expr(HExprId(h.extra[h.b(e) + 1]));
        return b.value(AOp::Select, type, c, x, y, origin);
      }
      case HOp::NetRef:   // only meaningful as an argument (see callArgs)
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
            if (bi == Builtin::Ddt) return b.value(AOp::Ddt, Type::Real, expr(HExprId(h.extra[x + 1])), out.numStates++, kNone32, origin);
            if (bi == Builtin::Ddx) return ddx(e);
            [[fallthrough]];
          case BuiltinClass::Event: {
            uint32_t list = callArgs(e);
            return b.value(AOp::CallOp, type, static_cast<uint32_t>(bi), list, out.numStates++, origin);
          }
          case BuiltinClass::SysFunc:
            if (n == 0 && (bi == Builtin::Temperature || bi == Builtin::Vt || bi == Builtin::Abstime))
              return b.value(AOp::SysQuery, Type::Real, static_cast<uint32_t>(bi), kNone32, kNone32, origin);
            [[fallthrough]];
          case BuiltinClass::MathN:
          case BuiltinClass::Noise:
            return b.value(AOp::CallN, type, static_cast<uint32_t>(bi), callArgs(e), kNone32, origin);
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

  // ---- variables that keep their value from point to point ------------------------------------
  // A variable is an SSA value while every read of it follows an assignment in the same
  // evaluation. A read that an assignment does not always precede sees what the last
  // accepted point left in the variable (LRM 3.2), so such a variable lives in memory:
  // loaded on entry, stored on exit. `assigned` is the set of variables definitely
  // assigned at this point of the walk.
  std::vector<uint8_t> persistent;
  void readsOf(HExprId e, const std::vector<uint8_t>& assigned) {
    if (!e.valid()) return;
    switch (info(h.op(e)).shape) {
      case HShape::Leaf:
        if (h.op(e) == HOp::VarRef && !assigned[h.a(e)]) persistent[h.a(e)] = 1;
        return;
      case HShape::Unary: readsOf(HExprId(h.a(e)), assigned); return;
      case HShape::Binary:
        readsOf(HExprId(h.a(e)), assigned);
        readsOf(HExprId(h.b(e)), assigned);
        return;
      case HShape::Special:
        if (h.op(e) == HOp::Select) {
          readsOf(HExprId(h.a(e)), assigned);
          readsOf(HExprId(h.extra[h.b(e)]), assigned);
          readsOf(HExprId(h.extra[h.b(e) + 1]), assigned);
        } else if (h.op(e) == HOp::Call) {
          for (uint32_t i = 0; i < h.extra[h.b(e)]; ++i) readsOf(HExprId(h.extra[h.b(e) + 1 + i]), assigned);
        }
        return;
    }
  }
  void scanAssignments(HStmtId s, std::vector<uint8_t>& assigned) {
    uint32_t a = h.stmts.at<HModule::SA>(s.v), bb = h.stmts.at<HModule::SB>(s.v), c = h.stmts.at<HModule::SC>(s.v);
    switch (h.stmts.at<HModule::SKind>(s.v)) {
      case HStmtKind::Error:
      case HStmtKind::SignalAssign:
      case HStmtKind::SignalAssignNB:
        break;
      case HStmtKind::Block:
        for (uint32_t i = 0; i < h.extra[a]; ++i) scanAssignments(HStmtId(h.extra[a + 1 + i]), assigned);
        break;
      case HStmtKind::Assign:
        readsOf(HExprId(bb), assigned);
        assigned[a] = 1;
        break;
      case HStmtKind::Contribute:
        readsOf(HExprId(bb), assigned);
        break;
      case HStmtKind::SysTask:
        for (uint32_t i = 0; i < h.extra[bb]; ++i) readsOf(HExprId(h.extra[bb + 1 + i]), assigned);
        break;
      case HStmtKind::If: {
        readsOf(HExprId(a), assigned);
        std::vector<uint8_t> thenSet = assigned, elseSet = assigned;
        scanAssignments(HStmtId(bb), thenSet);
        if (c != kNone32) scanAssignments(HStmtId(c), elseSet);
        for (size_t v = 0; v < assigned.size(); ++v) assigned[v] = thenSet[v] && elseSet[v];
        break;
      }
      case HStmtKind::Event: {   // the statement may not run: nothing it assigns is assigned afterwards
        readsOf(HExprId(a), assigned);
        std::vector<uint8_t> body = assigned;
        scanAssignments(HStmtId(bb), body);
        break;
      }
    }
  }
  std::vector<uint32_t> memoryOf;   // per variable: its AmirModule::memory entry, or kNone32
  void placeVariables() {
    persistent.assign(h.vars.size(), 0);
    std::vector<uint8_t> assigned(h.vars.size(), 0);
    for (const HProcess& p : h.processes)
      if (p.kind == ProcessKind::Analog) scanAssignments(p.body, assigned);
    memoryOf.assign(h.vars.size(), kNone32);
    for (uint32_t v = 0; v < h.vars.size(); ++v) {
      if (!persistent[v]) continue;
      memoryOf[v] = static_cast<uint32_t>(out.memory.size());
      out.memory.push_back(AmirModule::MemoryVar{h.vars[v].name, h.vars[v].type, out.memoryCells(), 1});
    }
  }

  // The argument list of a call: `arg` cells chained back to front, evaluated front to
  // back. A parameter or port named as an argument is passed as its index.
  uint32_t argList(const std::vector<std::pair<uint32_t, HExprId>>& values, uint32_t origin) {
    uint32_t list = kNone32;
    for (size_t i = values.size(); i-- > 0;) {
      HExprId e = values[i].second;
      list = b.value(AOp::Arg, e.valid() ? h.type(e) : Type::Void, values[i].first, list, e.valid() ? argClass(e) : argclass::kNull, origin);
    }
    return list;
  }
  uint32_t callArgs(HExprId call) {
    Builtin bi = static_cast<Builtin>(h.a(call));
    uint32_t x = h.b(call), n = h.extra[x];
    std::vector<std::pair<uint32_t, HExprId>> values;
    for (uint32_t i = 0; i < n; ++i) {
      HExprId a(h.extra[x + 1 + i]);
      ArgKind kind = builtinArgKind(bi, i);
      if (kind == ArgKind::Param && h.op(a) == HOp::ParamRef) {   // $param_given(p): which parameter, not its value
        values.emplace_back(b.constant(static_cast<double>(h.a(a)), Type::Integer), HExprId());
        continue;
      }
      values.emplace_back(expr(a), a);
    }
    uint32_t list = kNone32;
    for (size_t i = values.size(); i-- > 0;) {
      HExprId e = values[i].second;
      Type t = e.valid() ? h.type(e) : Type::Integer;
      list = b.value(AOp::Arg, t, values[i].first, list, e.valid() ? argClass(e) : argclass::kInteger, h.nodeOf(call).v);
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
      uint32_t k = flowOf(h.a(access), h.b(access), sign);
      if (k != kNone32) unknown = static_cast<uint32_t>(out.nets.size()) + k;
    }
    if (unknown == kNone32) return unimplemented(h.nodeOf(call), "`ddx` with respect to a flow that is not an unknown of the system");
    uint32_t index = b.constant(static_cast<double>(unknown), Type::Integer);
    uint32_t list = b.value(AOp::Arg, Type::Integer, index, kNone32, argclass::kInteger, origin);
    list = b.value(AOp::Arg, Type::Real, value, list, 0, origin);
    uint32_t d = b.value(AOp::CallOp, Type::Real, static_cast<uint32_t>(Builtin::Ddx), list, out.numStates++, origin);
    return sign > 0 ? d : b.value(AOp::Neg, Type::Real, d, kNone32, kNone32, origin);
  }

  uint32_t flowOf(uint32_t pos, uint32_t neg, double& sign) const {
    for (uint32_t k = 0; k < out.flows.size(); ++k) {
      if (out.flows[k].pos == pos && out.flows[k].neg == neg) return sign = 1.0, k;
      if (out.flows[k].pos == neg && out.flows[k].neg == pos) return sign = -1.0, k;
    }
    return kNone32;
  }

  // Which branches have their flow as an unknown of the system (AmirModule::flows): the
  // ones the module contributes a potential to, and the ones whose flow it reads without
  // contributing to them at all (LRM 5.4.2: an unassigned branch that is probed for its
  // flow is a short circuit, and the flow through it is what is read).
  void classifyBranches() {
    struct Use {
      uint32_t pos, neg;
      bool potential = false, flow = false, probed = false;
    };
    std::vector<Use> uses;
    auto use = [&](uint32_t pos, uint32_t neg) -> Use& {
      for (Use& u : uses)
        if ((u.pos == pos && u.neg == neg) || (u.pos == neg && u.neg == pos)) return u;
      uses.push_back(Use{pos, neg});
      return uses.back();
    };
    std::vector<uint8_t> isTarget(h.exprs.size(), 0);
    for (uint32_t s = 0; s < h.stmts.size(); ++s) {
      if (h.stmts.at<HModule::SKind>(s) != HStmtKind::Contribute) continue;
      HExprId target(h.stmts.at<HModule::SA>(s));
      isTarget[target.v] = 1;
      (h.op(target) == HOp::Flow ? use(h.a(target), h.b(target)).flow : use(h.a(target), h.b(target)).potential) = true;
    }
    for (uint32_t e = 0; e < h.exprs.size(); ++e)
      if (h.op(HExprId(e)) == HOp::Flow && !isTarget[e]) use(h.a(HExprId(e)), h.b(HExprId(e))).probed = true;
    for (const Use& u : uses)
      if (u.potential || (u.probed && !u.flow)) out.flows.push_back(AmirModule::FlowBranch{u.pos, u.neg, !u.potential && !u.flow});
  }

  // How a display task formats this argument when no conversion says otherwise
  // (the U operand of `arg`; see argclass in ir/amir.h).
  uint32_t argClass(HExprId e) const {
    switch (h.type(e)) {
      case Type::String: return h.op(e) == HOp::Const ? argclass::kLiteral : 0;
      case Type::Integer:
        switch (h.op(e)) {
          // A relational, equality or logical result is one bit (1364 5.1.7 to 5.1.9), so `%d` of it is one column.
          case HOp::CmpLt:
          case HOp::CmpLe:
          case HOp::CmpGt:
          case HOp::CmpGe:
          case HOp::CmpEq:
          case HOp::CmpNe:
          case HOp::LogAnd:
          case HOp::LogOr:
          case HOp::LogNot: return 1;
          case HOp::Select: {   // the wider of the two alternatives (1364 5.4.1)
            uint32_t x = argClass(HExprId(h.extra[h.b(e)])), y = argClass(HExprId(h.extra[h.b(e) + 1]));
            return (x & argclass::kBitsMask) >= (y & argclass::kBitsMask) ? x : y;
          }
          default: return argclass::kInteger;
        }
      default: return 0;
    }
  }

  // Structured control flow -> CFG. Blocks are appended in layout order:
  //   cur: condbr c, T, E     T: then...; br M     E: else...; br M     M: phis
  void conditional(uint32_t cond, uint32_t origin, const std::function<void()>& thenArm, const std::function<void()>* elseArm) {
    uint32_t from = b.currentBlock();
    uint32_t br = b.effect(AOp::CondBr, cond, 0, 0, origin);
    std::vector<uint32_t> before = vars;
    b.inst(br).b = b.startBlock(from);
    thenArm();
    uint32_t thenEnd = b.currentBlock(), thenBr = b.effect(AOp::Br, 0);
    std::vector<uint32_t> thenVars = vars;
    vars = before;
    b.inst(br).c = b.startBlock(from);
    if (elseArm) (*elseArm)();
    uint32_t elseEnd = b.currentBlock(), elseBr = b.effect(AOp::Br, 0);
    uint32_t merge = b.startBlock(thenEnd, elseEnd);
    b.inst(thenBr).a = merge;
    b.inst(elseBr).a = merge;
    for (size_t v = 0; v < vars.size(); ++v)   // SSA: variables assigned differently on the two paths
      if (thenVars[v] != vars[v]) vars[v] = b.value(AOp::Phi, h.vars[v].type, thenVars[v], vars[v]);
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
      case HStmtKind::Assign:
        vars[a] = expr(HExprId(bb));
        break;
      case HStmtKind::Contribute: {
        HExprId target(a);
        uint32_t value = expr(HExprId(bb));
        b.effect(h.op(target) == HOp::Flow ? AOp::ContribFlow : AOp::ContribPotential, h.a(target), h.b(target), value, origin);
        break;
      }
      case HStmtKind::If: {
        uint32_t cond = expr(HExprId(a));
        std::function<void()> elseArm = [&] { stmt(HStmtId(c)); };
        conditional(cond, origin, [&] { stmt(HStmtId(bb)); }, c != kNone32 ? &elseArm : nullptr);
        break;
      }
      case HStmtKind::SysTask: {
        // The arguments are evaluated in source order, then chained back to front:
        //   %k = arg value, %rest, class      systask $strobe, %first
        std::vector<std::pair<uint32_t, HExprId>> values;
        for (uint32_t i = 0; i < h.extra[bb]; ++i) {
          HExprId e(h.extra[bb + 1 + i]);
          values.emplace_back(e.valid() ? expr(e) : b.zero(), e);
        }
        b.effect(AOp::SysTask, a, argList(values, origin), kNone32, origin);
        break;
      }
      case HStmtKind::Event: {
        // An event-controlled statement is a conditional whose condition is the event:
        //   cur: condbr ev, T, M     T: body; br M     M: phis
        // The event function is evaluated at every point (it watches a signal over time).
        uint32_t cond = expr(HExprId(a));
        conditional(cond, origin, [&] { stmt(HStmtId(bb)); }, nullptr);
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

void lowerModuleToAmir(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings, DiagSink& diags,
                       AmirModule& out) {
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
  Lowering l{h, ast, pool, strings, diags, out, AmirBuilder(out, false), {}, {}, {}};
  l.classifyBranches();
  l.placeVariables();
  l.vars.assign(h.vars.size(), l.b.zero());   // a variable that is always assigned before it is read needs no storage
  for (uint32_t v = 0; v < h.vars.size(); ++v)
    if (l.memoryOf[v] != kNone32) l.vars[v] = l.b.value(AOp::Load, h.vars[v].type, l.memoryOf[v]);
  for (const HProcess& p : h.processes)
    if (p.kind == ProcessKind::Analog) l.stmt(p.body);
  for (uint32_t v = 0; v < h.vars.size(); ++v)
    if (l.memoryOf[v] != kNone32) l.b.effect(AOp::Store, l.memoryOf[v], kNone32, l.vars[v]);
  l.b.effect(AOp::Ret);
}

}  // namespace vams
