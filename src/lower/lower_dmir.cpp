// Lowering: HIR -> DMIR. One CFG body per digital process (assign / always / initial).
#include "vams/lower/lower.h"

namespace vams {
namespace {

// Column 5 of hir_ops.def: the DMIR op a unary/binary HIR op lowers to.
constexpr DOp kHopToDop[] = {
#define HOP(name, mnemonic, shape, aop, dop) DOp::dop,
#include "vams/defs/hir_ops.def"
};

struct Lowering {
  const HModule& h;
  const Ast& ast;
  const InternPool& pool;
  DiagSink& diags;
  ir::Builder b;

  uint32_t emit(DOp op, Type t, uint32_t a = kNone32, uint32_t bb = kNone32, uint32_t c = kNone32, uint32_t origin = 0) {
    return b.emit(static_cast<uint8_t>(op), t, a, bb, c, origin);
  }
  uint32_t unimplemented(NodeId node, const char* what) {
    diags.report(DiagId::Unimplemented, tokenSpan(ast, node)).arg(what).label("the digital lowering cannot translate this yet")
        .note("see README.md, \"Where to change what\"");
    return emit(DOp::Const, Type::Integer, 0);
  }

  uint32_t expr(HExprId e) {
    HOp op = h.op(e);
    uint32_t origin = h.nodeOf(e).v;
    switch (op) {
      case HOp::Error:
        return emit(DOp::Const, Type::Integer, 0);
      case HOp::Const: {
        ConstValue v = pool.value(InternId(h.a(e)));
        if (v.type != Type::Integer) return unimplemented(h.nodeOf(e), "a real or string constant in a digital process");
        return emit(DOp::Const, Type::Integer, static_cast<uint32_t>(v.i), kNone32, kNone32, origin);
      }
      case HOp::SignalRef:
        return emit(DOp::ReadSig, Type::Integer, h.a(e), kNone32, kNone32, origin);
      case HOp::Select: {
        uint32_t c = expr(HExprId(h.a(e)));
        uint32_t x = expr(HExprId(h.extra[h.b(e)])), y = expr(HExprId(h.extra[h.b(e) + 1]));
        return emit(DOp::Select, Type::Integer, c, x, y, origin);
      }
      case HOp::ParamRef:   // EXTEND: parameters and variables in digital processes
      case HOp::VarRef:
        return unimplemented(h.nodeOf(e), "a parameter or variable in a digital process");
      case HOp::Call:
      case HOp::Potential:
      case HOp::Flow:
      case HOp::PortFlow:
        return unimplemented(h.nodeOf(e), "this expression in a digital process");
      default: {
        DOp dop = kHopToDop[idx(op)];
        if (dop == DOp::None_ || h.type(e) != Type::Integer) return unimplemented(h.nodeOf(e), "real arithmetic in a digital process");
        uint32_t x = expr(HExprId(h.a(e)));
        uint32_t y = info(op).shape == HShape::Binary ? expr(HExprId(h.b(e))) : kNone32;
        return emit(dop, Type::Integer, x, y, kNone32, origin);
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
      case HStmtKind::SignalAssign:
        emit(DOp::WriteBlocking, Type::Void, a, expr(HExprId(bb)), kNone32, origin);
        break;
      case HStmtKind::SignalAssignNB:
        emit(DOp::WriteNonBlocking, Type::Void, a, expr(HExprId(bb)), kNone32, origin);
        break;
      case HStmtKind::If: {
        // Signals are memory, so no phis are needed: the two arms just write.
        uint32_t cond = expr(HExprId(a));
        uint32_t from = b.currentBlock();
        uint32_t br = emit(DOp::CondBr, Type::Void, cond, 0, 0, origin);
        b.body().insts[br].b = b.startBlock(from);
        stmt(HStmtId(bb));
        uint32_t thenEnd = b.currentBlock(), thenBr = emit(DOp::Br, Type::Void, 0);
        b.body().insts[br].c = b.startBlock(from);
        if (c != kNone32) stmt(HStmtId(c));
        uint32_t elseEnd = b.currentBlock(), elseBr = emit(DOp::Br, Type::Void, 0);
        uint32_t merge = b.startBlock(thenEnd, elseEnd);
        b.body().insts[thenBr].a = merge;
        b.body().insts[elseBr].a = merge;
        break;
      }
      case HStmtKind::Assign:
        unimplemented(NodeId(origin), "assigning a variable in a digital process");
        break;
      case HStmtKind::Event:
        break;   // an analog event control: rejected by sema in digital code
      case HStmtKind::AssignIndex:
      case HStmtKind::While:   // EXTEND: digital loops and memories
        unimplemented(NodeId(origin), "a loop or an array element in a digital process");
        break;
      case HStmtKind::SysTask:   // EXTEND: the digital simulator's display tasks
        unimplemented(NodeId(origin), "a system task in a digital process");
        break;
      case HStmtKind::Contribute:
        break;   // rejected by sema
    }
  }
};

}  // namespace

void lowerModuleToDmir(const HModule& h, const Ast& ast, const InternPool& pool, DiagSink& diags, DmirModule& out) {
  out = DmirModule();
  out.name = h.name;
  out.stableId = h.stableId;
  for (const HNet& n : h.nets) {
    out.signals.push_back(n.name);
    out.isReg.push_back(n.kind == NetKind::Reg);
    out.dir.push_back(n.isPort ? n.dir : PortDir::None);
  }
  for (const HProcess& p : h.processes) {
    if (p.kind == ProcessKind::Analog) continue;
    out.processes.emplace_back();
    DmirProcess& dp = out.processes.back();
    dp.kind = p.kind;
    dp.events = p.events;
    Lowering l{h, ast, pool, diags, ir::Builder(dp.body, kDmirDialect, false)};   // no CSE: reads are not pure across writes
    l.stmt(p.body);
    l.emit(DOp::Ret, Type::Void);
  }
}

}  // namespace vams
