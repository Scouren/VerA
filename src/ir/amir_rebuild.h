// Pass plumbing: rebuild a module by re-emitting every instruction through a
// simplifying AmirBuilder. A pass supplies a callback that runs after each instruction
// is re-emitted and may emit more. Building a fresh, compact instruction array (instead
// of patching in place) keeps passes simple and the data dense.
#pragma once
#include <concepts>

#include "vams/ir/amir.h"

namespace vams {

// after(builder, oldModule, oldIndex, newId, remap)
// replace(builder, oldModule, oldIndex, a, b, c) -> id of a replacement value, or kNone32
// to emit the instruction unchanged (a, b, c are the already remapped operands).
// A re-emitted instruction keeps its kTangent flag (ir_core.h); `fp` is what the
// simplifier may assume (FpModel::Exact unless the caller has a fast-math permission).
template <class After, std::invocable<AmirBuilder&, const AmirModule&, uint32_t, uint32_t, uint32_t, uint32_t> Replace>
void rebuildAmir(AmirModule& m, After&& after, Replace&& replace, FpModel fp = FpModel::Exact) {
  AmirModule old = std::move(m);
  m = AmirModule();
  // The parameter set-up module is carried over, not copied (a deep copy per pass); no
  // pass reads it through `old`.
  std::vector<AmirModule> setup = std::move(old.setup);
  old.setup.clear();
  m.copyHeader(old);
  m.setup = std::move(setup);

  AmirBuilder nb(m, true, fp);
  // The new body is about the size of the old one: no regrowth on the way.
  m.body.insts.reserve(old.body.insts.size());
  m.body.origin.reserve(old.body.insts.size());
  m.body.blocks.reserve(old.body.blocks.size());
  m.consts.reserve(old.consts.size());
  std::vector<uint32_t> remap(old.body.insts.size(), kNone32);
  auto mapped = [&](ir::Operand kind, uint32_t v) {
    bool ref = kind == ir::Operand::V || kind == ir::Operand::O || kind == ir::Operand::R;
    return ref && v != kNone32 ? remap[v] : v;
  };
  for (uint32_t bi = 0; bi < old.body.blocks.size(); ++bi) {
    const ir::Block& blk = old.body.blocks[bi];
    if (bi != 0) nb.startBlock(blk.pred[0], blk.pred[1]);   // block ids are preserved
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const ir::Inst& inst = old.body.insts[i];
      const ir::OpInfo& oi = kAmirOps[inst.op];
      AOp op = static_cast<AOp>(inst.op);
      uint32_t a = mapped(oi.a, inst.a), b = mapped(oi.b, inst.b), c = mapped(oi.c, inst.c);
      uint32_t id;
      if (i == 0) id = nb.zero();
      else if (op == AOp::Const) id = nb.constant(old.consts[inst.a], inst.type);
      else if (uint32_t r = replace(nb, old, i, a, b, c); r != kNone32) id = r;
      else if (oi.flags & ir::Pure) id = nb.value(op, inst.type, a, b, c, old.body.origin[i], inst.flags & ir::kTangent);
      else {
        id = nb.effect(op, a, b, c, old.body.origin[i]);
        nb.inst(id).type = inst.type;   // an impure value (ir::Value) keeps its type
        nb.inst(id).flags = inst.flags;  // ... and its flags (kInitialTask, kMonitorEmit: the back end reads them)
      }
      remap[i] = id;
      after(nb, old, i, id, remap);
    }
  }
}

template <std::invocable<AmirBuilder&, const AmirModule&, uint32_t, uint32_t, const std::vector<uint32_t>&> After>
void rebuildAmir(AmirModule& m, After&& after, FpModel fp = FpModel::Exact) {
  rebuildAmir(m, after, [](AmirBuilder&, const AmirModule&, uint32_t, uint32_t, uint32_t, uint32_t) { return kNone32; }, fp);
}

}  // namespace vams
