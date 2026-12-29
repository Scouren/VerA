// Pass plumbing: rebuild a module by re-emitting every instruction through a
// simplifying AmirBuilder. A pass supplies a callback that runs after each instruction
// is re-emitted and may emit more. Building a fresh, compact instruction array (instead
// of patching in place) keeps passes simple and the data dense.
#pragma once
#include <algorithm>
#include <concepts>

#include "vams/ir/amir.h"

namespace vams {

// Re-emits `old` into the body and the constant table of `out`; nothing else of `out` is
// written. `expected`: about how many instructions that gives (0: as many as before).
// after(builder, oldModule, oldIndex, newId, remap)
// replace(builder, oldModule, oldIndex, a, b, c) -> id of a replacement value, or kNone32
// to emit the instruction unchanged (a, b, c are the already remapped operands).
// A re-emitted instruction keeps its kTangent flag (ir_core.h); `fp` is what the
// simplifier may assume (FpModel::Exact unless the caller has a fast-math permission).
template <class After, std::invocable<AmirBuilder&, const AmirModule&, uint32_t, uint32_t, uint32_t, uint32_t> Replace>
void rebuildInto(const AmirModule& old, AmirModule& out, After&& after, Replace&& replace, FpModel fp,
                 size_t expected = 0) {
  const uint32_t n = static_cast<uint32_t>(old.body.insts.size());
  if (expected == 0) expected = n;
  // The size of the new body is about known: no regrowth on the way.
  out.body.insts.reserve(expected);
  out.body.origin.reserve(expected);
  out.body.blocks.reserve(old.body.blocks.size());
  out.consts.reserve(old.consts.size() + 8);
  AmirBuilder nb(out, true, fp, expected);
  // remap[n]: where an operand slot that names no instruction looks.
  static thread_local std::vector<uint32_t> scratch;
  std::vector<uint32_t> own = std::move(scratch);
  own.assign(size_t(n) + 1, kNone32);
  uint32_t* remap = own.data();
  for (uint32_t bi = 0; bi < old.body.blocks.size(); ++bi) {
    const ir::Block& blk = old.body.blocks[bi];
    if (bi != 0) nb.startBlock(blk.pred[0], blk.pred[1]);  // block ids are preserved
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const ir::Inst& inst = old.body.insts[i];
      const uint32_t traits = kAmirTraits[inst.op];
      const AOp op = static_cast<AOp>(inst.op);
      const uint32_t ra = remap[std::min(inst.a, n)], rb = remap[std::min(inst.b, n)], rc = remap[std::min(inst.c, n)];
      const uint32_t a = traits & ir::kRefA ? ra : inst.a, b = traits & ir::kRefB ? rb : inst.b,
                     c = traits & ir::kRefC ? rc : inst.c;
      uint32_t id;
      if (i == 0)
        id = nb.zero();
      else if (op == AOp::Const)
        id = nb.constant(old.consts[inst.a], inst.type);
      else if (uint32_t r = replace(nb, old, i, a, b, c); r != kNone32)
        id = r;
      else if (!(traits & ir::kRoot))
        id = nb.value(op, inst.type, a, b, c, old.body.origin[i], inst.flags & ir::kTangent);
      else {
        id = nb.effect(op, a, b, c, old.body.origin[i]);
        nb.inst(id).type = inst.type;    // an impure value (ir::Value) keeps its type
        nb.inst(id).flags = inst.flags;  // ... and its flags (kInitialTask, kMonitorEmit: the back end reads them)
      }
      remap[i] = id;
      after(nb, old, i, id, remap);
    }
  }
  scratch = std::move(own);
}

inline constexpr auto kNoReplacement = [](AmirBuilder&, const AmirModule&, uint32_t, uint32_t, uint32_t, uint32_t) {
  return kNone32;
};

// The same in place: `m` gets the new body and constant table and keeps everything else.
template <class After, class Replace = decltype(kNoReplacement)>
void rebuildAmir(AmirModule& m, After&& after, Replace&& replace, FpModel fp = FpModel::Exact, size_t expected = 0) {
  AmirModule fresh;
  rebuildInto(m, fresh, after, replace, fp, expected);
  m.body = std::move(fresh.body);
  m.consts = std::move(fresh.consts);
}

inline constexpr auto kNothingAfter = [](AmirBuilder&, const AmirModule&, uint32_t, uint32_t, const uint32_t*) {
};

// autodiff.cpp: `old` with its Jacobian into the body and constant table of `out`.
void differentiate(const AmirModule& old, AmirModule& out, FpModel fp);

}  // namespace vams
