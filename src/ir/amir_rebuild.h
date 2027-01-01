// Pass plumbing: rebuild a module by re-emitting every instruction through a
// simplifying AmirBuilder. A pass supplies a callback that runs after each instruction
// is re-emitted and may emit more. Building a fresh, compact instruction array (instead
// of patching in place) keeps passes simple and the data dense.
#pragma once
#include <algorithm>
#include <concepts>

#include "from_card.h"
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

// A call of ddx left in the module names its unknown by number: a branch flow's follows the nets. The
// cells that hold such a number, and the cell with `added` nets more.
inline std::vector<uint8_t> unknownCells(const AmirModule& m) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  std::vector<uint8_t> is(n, 0);
  for (const ir::Inst& in : insts)
    if (static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Ddx && in.b < n &&
        insts[in.b].b < n)
      is[insts[in.b].b] = 1;
  return is;
}
inline uint32_t shifted(AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t b, uint32_t c, uint32_t first,
                        uint32_t added) {
  const ir::Inst& cell = old.body.insts[i];
  if (cell.a >= old.body.insts.size()) return kNone32;
  const ir::Inst& number = old.body.insts[cell.a];
  if (static_cast<AOp>(number.op) != AOp::Const || old.consts[number.a] < first) return kNone32;
  return nb.value(AOp::Arg, cell.type, nb.constant(old.consts[number.a] + added, number.type), b, c,
                  old.body.origin[i]);
}

// autodiff.cpp: `old` with its Jacobian into the body and constant table of `out`.
void differentiate(const AmirModule& old, AmirModule& out, FpModel fp);

// The two vectors in the arguments of a laplace_* or zi_* call (x, a length, its elements, a length, its elements, ...): instructions that the
// card decides. The place of the argument behind them; 0: one is not the card's.
inline size_t filterVectors(const AmirModule& m, const std::vector<uint32_t>& args, FromCard& fromCard,
                            std::vector<uint32_t>& first, std::vector<uint32_t>& second) {
  size_t at = 1;
  for (std::vector<uint32_t>* v : {&first, &second}) {
    if (at >= args.size() || args[at] >= m.body.insts.size()) return 0;
    uint32_t counted = args[at++];
    if (static_cast<AOp>(m.body.insts[counted].op) == AOp::IntToReal)
      counted = m.body.insts[counted].a;  // (before the passes)
    const ir::Inst& length = m.body.insts[counted];
    if (static_cast<AOp>(length.op) != AOp::Const) return 0;
    const size_t n = static_cast<size_t>(m.consts[length.a]);
    if (at + n > args.size()) return 0;
    for (size_t k = 0; k < n; ++k, ++at) {
      if (!fromCard(args[at])) return 0;
      v->push_back(args[at]);
    }
  }
  return at;
}

}  // namespace vams
