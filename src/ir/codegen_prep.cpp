// What the back end does to a module before it makes kernels of it.
//   if-convert    control flow becomes data flow (one block, selects instead of phis): bodies that are cut into repeated
//                 components (src/backend/reroll.h)
//   freezeParams  parameters become constants (--freeze-params)
#include <algorithm>
#include <format>

#include "amir_rebuild.h"
#include "vams/backend/codegen.h"
#include "vams/sema/builtins.h"

namespace vams {
namespace {

using ir::Operand;

// Can control reach the end of the body from `from` without passing through `avoid`?
bool reachesExitAvoiding(const ir::Body& body, uint32_t from, uint32_t avoid) {
  std::vector<uint32_t> work{from};
  std::vector<uint8_t> seen(body.blocks.size(), 0);
  while (!work.empty()) {
    uint32_t b = work.back();
    work.pop_back();
    if (b == avoid || seen[b]) continue;
    seen[b] = 1;
    uint32_t succ[2];
    int n = ir::successors(body, b, succ);
    if (n == 0) return true;
    for (int i = 0; i < n; ++i) work.push_back(succ[i]);
  }
  return false;
}

}  // namespace

// ---- if-conversion -------------------------------------------------------------------------
// Every block gets a mask: the condition under which it runs. Pure instructions are
// simply emitted (computing a value that is not needed is harmless), a phi becomes a
// select on the mask of its first incoming edge, and an effect in a conditional block
// contributes select(mask, value, 0). The result is one straight-line block.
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
  std::vector<std::vector<uint64_t>> dom = ir::dominators(m.body);

  AmirModule old = std::move(m);
  m = AmirModule();
  m.name = old.name;
  m.stableId = old.stableId;
  m.nets = old.nets;
  m.params = old.params;
  m.paramDefaults = old.paramDefaults;
  m.numStates = old.numStates;
  AmirBuilder nb(m, true, ctx.fp);

  const ir::Body& body = old.body;
  std::vector<uint32_t> remap(body.insts.size(), kNone32);
  std::vector<uint32_t> mask(numBlocks, kNone32);       // kNone32 = always runs
  std::vector<uint32_t> cond(numBlocks, kNone32);       // new id of the block's branch condition
  auto both = [&](uint32_t a, uint32_t b) {
    if (a == kNone32) return b;
    if (b == kNone32) return a;
    return nb.value(AOp::LogAnd, Type::Integer, a, b);
  };
  // Mask of the edge from -> to.
  auto edge = [&](uint32_t from, uint32_t to) {
    const ir::Block& fb = body.blocks[from];
    const ir::Inst& term = body.insts[fb.first + fb.count - 1];
    if (term.op != ir::kOpCondBr) return mask[from];
    uint32_t taken = term.b == to ? cond[from] : nb.value(AOp::LogNot, Type::Integer, cond[from]);
    return both(mask[from], taken);
  };

  for (uint32_t b = 0; b < numBlocks; ++b) {
    const ir::Block& blk = body.blocks[b];
    uint32_t firstEdge = kNone32;
    if (b != 0) {
      firstEdge = edge(blk.pred[0], b);
      if (blk.pred[1] == kNone32) {
        mask[b] = firstEdge;
      } else {
        // A merge runs exactly when its immediate dominator ran, provided every path
        // from that dominator comes through here (true for if/else). Otherwise the
        // mask is the union of the two incoming edges.
        uint32_t idom = kNone32;
        for (uint32_t d = 0; d < b; ++d)
          if (dom[b][d / 64] >> (d % 64) & 1) idom = d;
        if (idom != kNone32 && !reachesExitAvoiding(body, idom, b)) {
          mask[b] = mask[idom];
        } else {
          uint32_t second = edge(blk.pred[1], b);
          mask[b] = (firstEdge == kNone32 || second == kNone32) ? kNone32 : nb.value(AOp::LogOr, Type::Integer, firstEdge, second);
        }
      }
    }
    auto guarded = [&](uint32_t value) { return mask[b] == kNone32 ? value : nb.value(AOp::Select, Type::Real, mask[b], value, nb.zero()); };
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const ir::Inst& inst = body.insts[i];
      const ir::OpInfo& oi = kAmirOps[inst.op];
      AOp op = static_cast<AOp>(inst.op);
      auto mapped = [&](Operand kind, uint32_t v) {
        bool ref = kind == Operand::V || kind == Operand::O || kind == Operand::R;
        return ref && v != kNone32 ? remap[v] : v;
      };
      uint32_t a = mapped(oi.a, inst.a), bb = mapped(oi.b, inst.b), c = mapped(oi.c, inst.c);
      uint32_t origin = body.origin[i];
      if (i == 0) remap[i] = nb.zero();
      else if (op == AOp::Const) remap[i] = nb.constant(old.consts[inst.a], inst.type);
      // A re-emitted instruction keeps its tangent flag (ir_core.h: kTangent).
      else if (op == AOp::Phi) remap[i] = firstEdge == kNone32 ? a : nb.value(AOp::Select, inst.type, firstEdge, a, bb, origin, inst.flags & ir::kTangent);
      else if (op == AOp::Ddt) remap[i] = nb.value(op, inst.type, guarded(a), bb, c, origin);   // its state is written unconditionally
      else if (oi.flags & ir::Pure) remap[i] = nb.value(op, inst.type, a, bb, c, origin, inst.flags & ir::kTangent);
      else if (op == AOp::CondBr) cond[b] = a;
      else if (oi.flags & ir::Term) continue;   // br, ret: the single block gets one ret below
      else remap[i] = nb.effect(op, a, bb, guarded(c), origin);   // contributions and Jacobian entries: value is operand c
    }
  }
  nb.effect(AOp::Ret);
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
