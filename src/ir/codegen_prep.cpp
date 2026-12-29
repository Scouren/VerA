// What the back end does to a module before it makes kernels of it.
//   if-convert    control flow becomes data flow (one block, selects instead of phis): bodies that are cut into repeated
//                 components (src/backend/reroll.h)
//   freezeParams  parameters become constants (--freeze-params)
#include <algorithm>
#include <format>

#include "amir_rebuild.h"
#include "domain.h"
#include "vams/backend/codegen.h"
#include "vams/sema/builtins.h"

namespace vams {

using ir::Operand;

bool amirDomainChecks(const AmirModule& m) {
  return m.domainErrors && std::ranges::any_of(m.body.insts, domainChecked);
}
std::string amirKernelGap(const AmirModule& m) {
  if (amirDomainChecks(m)) return "operands checked against the domain of their function (--domain-errors)";
  for (const ir::Inst& inst : m.body.insts) {
    switch (static_cast<AOp>(inst.op)) {
      case AOp::SysTask: return "system task `" + std::string(kSysTasks[inst.a].spelling) + "`";
      case AOp::CallN:
      case AOp::CallOp: return "`" + std::string(kBuiltins[inst.a].spelling) + "`";
      case AOp::Load:
      case AOp::Store: return "a variable that keeps its value from one point to the next";
      case AOp::ContribIndirect: return "an indirect branch assignment (LRM 5.6.7)";
      case AOp::FlowUnknown: return "a branch flow that is an unknown (a potential contribution or a current probe)";
      case AOp::FlowProbe: return "reading the flow of a branch (`I(a,b)` on the right-hand side)";
      case AOp::ContribKeyed:
      case AOp::FlowProbeKeyed: return "several branches over one pair of nets (LRM 3.12)";
      default: break;
    }
  }
  for (const ir::Inst& inst : m.body.insts) {
    if (inst.type == Type::Long) return "a 64-bit integer value (lang-analog.md, \"For the back end\", Type::Long)";
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Cvt:
      case AOp::Bitcast: return "a 64-bit integer value (lang-analog.md, \"For the back end\", Type::Long)";
      case AOp::Same: return "a loop that ends when it has settled";
      case AOp::Arg: return "an argument list";
      case AOp::Const:
      case AOp::Param:
        if (inst.type == Type::String) return "a string value";
        break;
      default: break;
    }
  }
  return {};
}

// ---- if-conversion -------------------------------------------------------------------------
namespace {

// Every block gets a mask: the condition under which it runs. Pure instructions are
// simply emitted (computing a value that is not needed is harmless), a phi becomes a
// select on the mask of its first incoming edge, and an effect in a conditional block
// contributes select(mask, value, 0). The result is one straight-line block.
class IfConverter {
 public:
  IfConverter(const AmirModule& from, AmirModule& to, FpModel fp)
      : old(from),
        body(from.body),
        dom(from.body),
        after(from.body, true),
        nb(to, true, fp),
        remap(body.insts.size(), kNone32),
        mask(body.blocks.size(), kNone32),
        cond(body.blocks.size(), kNone32) {}

  void run() {
    for (uint32_t b = 0; b < body.blocks.size(); ++b) {
      const uint32_t firstEdge = b == 0 ? kNone32 : enter(b);
      for (uint32_t i = body.blocks[b].first; i < body.blocks[b].first + body.blocks[b].count; ++i)
        instruction(b, firstEdge, i);
    }
    nb.effect(AOp::Ret);
  }

 private:
  // Mask of the edge from -> to.
  uint32_t edge(uint32_t from, uint32_t to) {
    const ir::Block& fb = body.blocks[from];
    const ir::Inst& term = body.insts[fb.first + fb.count - 1];
    if (term.op != ir::kOpCondBr) return mask[from];
    const uint32_t taken = term.b == to ? cond[from] : nb.value(AOp::LogNot, Type::Integer, cond[from]);
    return mask[from] == kNone32 ? taken : nb.value(AOp::LogAnd, Type::Integer, mask[from], taken);
  }
  // The mask of block b; returns that of its first edge.
  uint32_t enter(uint32_t b) {
    const ir::Block& blk = body.blocks[b];
    const uint32_t first = edge(blk.pred[0], b);
    if (blk.pred[1] == kNone32) {
      mask[b] = first;
    } else if (dom.reached(b) && after.dominates(b, dom.idom[b])) {
      // A merge runs exactly when its immediate dominator ran, provided every path
      // from that dominator comes through here (true for if/else).
      mask[b] = mask[dom.idom[b]];
    } else {
      const uint32_t second = edge(blk.pred[1], b);
      if (first != kNone32 && second != kNone32) mask[b] = nb.value(AOp::LogOr, Type::Integer, first, second);
    }
    return first;
  }

  void instruction(uint32_t block, uint32_t firstEdge, uint32_t i) {
    const ir::Inst& inst = body.insts[i];
    const ir::OpInfo& oi = kAmirOps[inst.op];
    const AOp op = static_cast<AOp>(inst.op);
    auto mapped = [&](Operand kind, uint32_t v) {
      const bool ref = kind == Operand::V || kind == Operand::O || kind == Operand::R;
      return ref && v != kNone32 ? remap[v] : v;
    };
    auto guarded = [&](uint32_t value) {
      return mask[block] == kNone32 ? value : nb.value(AOp::Select, Type::Real, mask[block], value, nb.zero());
    };
    const uint32_t a = mapped(oi.a, inst.a), b = mapped(oi.b, inst.b), c = mapped(oi.c, inst.c);
    const uint32_t origin = body.origin[i];
    const uint16_t tangent = inst.flags & ir::kTangent;  // a re-emitted instruction keeps it
    if (i == 0)
      remap[i] = nb.zero();
    else if (op == AOp::Const)
      remap[i] = nb.constant(old.consts[inst.a], inst.type);
    else if (op == AOp::Phi)
      remap[i] = firstEdge == kNone32 ? a : nb.value(AOp::Select, inst.type, firstEdge, a, b, origin, tangent);
    else if (op == AOp::Ddt)
      remap[i] = nb.value(op, inst.type, guarded(a), b, c, origin);  // its state is written unconditionally
    else if (oi.flags & ir::Pure)
      remap[i] = nb.value(op, inst.type, a, b, c, origin, tangent);
    else if (op == AOp::CondBr)
      cond[block] = a;
    else if (!(oi.flags & ir::Term))                       // (br, ret: the single block gets one ret)
      remap[i] = nb.effect(op, a, b, guarded(c), origin);  // contributions and Jacobian entries: value is operand c
  }

  const AmirModule& old;
  const ir::Body& body;
  const ir::Dominators dom, after;
  AmirBuilder nb;
  std::vector<uint32_t> remap;
  std::vector<uint32_t> mask, cond;  // per block; mask: kNone32 = always runs; cond: of its branch
};

}  // namespace

// A body whose layout is not a topological order (a loop) is left as it is.
void runIfConvert(AmirModule& m, PassContext& ctx) {
  const size_t numBlocks = m.body.blocks.size();
  if (numBlocks <= 1) return;
  for (uint32_t b = 0; b < numBlocks; ++b)
    for (uint32_t p : m.body.blocks[b].pred)
      if (p != kNone32 && p >= b) return;
  // Only a body of plain computation (amirKernelGap): one with an op of the interpreter
  // alone (load, store, a system task, ...) keeps its blocks, as `--passes=if-convert` on
  // any module must not lose them.
  if (!amirKernelGap(m).empty()) return;
  const AmirModule old = std::move(m);
  m = AmirModule();
  m.name = old.name;
  m.stableId = old.stableId;
  m.nets = old.nets;
  m.params = old.params;
  m.paramDefaults = old.paramDefaults;
  m.numStates = old.numStates;
  IfConverter(old, m, ctx.fp).run();
}

void freezeParams(AmirModule& m) {
  for (ir::Inst& inst : m.body.insts)
    if (static_cast<AOp>(inst.op) == AOp::Param && inst.type != Type::String) {
      double value = inst.a < m.paramDefaults.size() ? m.paramDefaults[inst.a] : 0.0;
      inst.op = static_cast<uint8_t>(AOp::Const);
      inst.a = static_cast<uint32_t>(m.consts.size());
      m.consts.push_back(value);
    }
}

}  // namespace vams
