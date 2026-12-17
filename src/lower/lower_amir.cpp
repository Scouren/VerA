// Lowering: HIR -> AMIR. Structured statements become a control-flow graph in SSA form;
// unary and binary operations are translated through the table in defs/hir_ops.def.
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
        // Structured control flow -> CFG. Blocks are appended in layout order:
        //   cur: condbr c, T, E     T: then...; br M     E: else...; br M     M: phis
        uint32_t cond = expr(HExprId(a));
        uint32_t from = b.currentBlock();
        uint32_t br = b.effect(AOp::CondBr, cond, 0, 0, origin);
        std::vector<uint32_t> before = vars;
        b.inst(br).b = b.startBlock(from);
        stmt(HStmtId(bb));
        uint32_t thenEnd = b.currentBlock(), thenBr = b.effect(AOp::Br, 0);
        std::vector<uint32_t> thenVars = vars;
        vars = before;
        b.inst(br).c = b.startBlock(from);
        if (c != kNone32) stmt(HStmtId(c));
        uint32_t elseEnd = b.currentBlock(), elseBr = b.effect(AOp::Br, 0);
        uint32_t merge = b.startBlock(thenEnd, elseEnd);
        b.inst(thenBr).a = merge;
        b.inst(elseBr).a = merge;
        for (size_t v = 0; v < vars.size(); ++v)   // SSA: variables assigned differently on the two paths
          if (thenVars[v] != vars[v]) vars[v] = b.value(AOp::Phi, h.vars[v].type, thenVars[v], vars[v]);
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
        uint32_t list = kNone32;
        for (size_t i = values.size(); i-- > 0;) {
          HExprId e = values[i].second;
          list = b.value(AOp::Arg, e.valid() ? h.type(e) : Type::Void, values[i].first, list, e.valid() ? argClass(e) : argclass::kNull, origin);
        }
        b.effect(AOp::SysTask, a, list, kNone32, origin);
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
  Lowering l{h, ast, pool, strings, diags, out, AmirBuilder(out, false), {}};
  l.classifyBranches();
  l.vars.assign(h.vars.size(), l.b.zero());   // variables start at 0
  for (const HProcess& p : h.processes)
    if (p.kind == ProcessKind::Analog) l.stmt(p.body);
  l.b.effect(AOp::Ret);
}

}  // namespace vams
