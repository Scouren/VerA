// fold-branches: a branch on a constant goes one way, and what only the other way reaches is no longer there: blocks,
// phi inputs, contributions, derivative chains. Compact models are full of them (`if (0 != 0) d = Temp(t);` from their
// macros and switches: a fifth of HiSIM2's branches). After this pass no dependence set, tangent vector, set-up cell or
// matrix entry stands for code that never runs. The interpreter runs either form with the same result.
//
// One walk in layout order. A block's predecessors stand before it, but for the back edge of a loop, so
// when the walk reaches a block it is known which of them reach it; the simplifying builder folds what
// follows from a phi that has one input left, and so further branches.
#include <array>

#include "amir_rebuild.h"

namespace vams {
namespace {

// Whether some branch has a constant condition, looking no further than arithmetic on constants.
bool constantBranch(const AmirModule& m) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  std::vector<uint8_t> known(insts.size(), 0);
  for (uint32_t i = 0; i < insts.size(); ++i) {
    const ir::Inst& in = insts[i];
    const AOp op = static_cast<AOp>(in.op);
    const uint32_t traits = kAmirTraits[in.op];
    auto fixed = [&](uint32_t v) { return v < i && known[v]; };
    if (op == AOp::Const) known[i] = in.type != Type::String;
    else if (op == AOp::CondBr && (fixed(in.a) || in.b == in.c)) return true;
    else if ((traits & ir::kNumbered) && !(traits & ir::kLeaf) && op != AOp::Ddt)
      known[i] = (!(traits & ir::kRefA) || fixed(in.a)) && (!(traits & ir::kRefB) || fixed(in.b)) && (!(traits & ir::kRefC) || in.c == kNone32 || fixed(in.c));
  }
  return false;
}

}  // namespace

void runFoldBranches(AmirModule& m, PassContext& ctx) {
  if (!constantBranch(m)) return;
  const std::vector<ir::Inst>& insts = m.body.insts;
  const std::vector<ir::Block>& blocks = m.body.blocks;
  const uint32_t n = static_cast<uint32_t>(insts.size()), count = static_cast<uint32_t>(blocks.size());
  for (const ir::Block& b : blocks)
    for (uint32_t i = b.first; i < b.first + b.count; ++i)
      if (const ir::Inst& in = insts[i]; (in.op == ir::kOpPhi && (in.a >= i || in.b >= i)) || static_cast<AOp>(in.op) == AOp::JacResist || static_cast<AOp>(in.op) == AOp::JacReact)
        return;   // a value that goes round a loop (lowering makes none); after autodiff
  AmirModule out;
  out.body.insts.reserve(n), out.body.origin.reserve(n), out.body.blocks.reserve(count), out.consts.reserve(m.consts.size() + 8);
  AmirBuilder nb(out, true, ctx.fp, n);
  std::vector<uint32_t> remap(size_t(n) + 1, kNone32), start(count, kNone32), end(count, kNone32);
  std::vector<std::array<uint32_t, 2>> to(count, {kNone32, kNone32});   // the blocks an executed block can go to
  auto leads = [&](uint32_t from, uint32_t b) { return from != kNone32 && (to[from][0] == b || to[from][1] == b); };
  auto operand = [&](uint32_t v) {
    if (v >= n) return v;
    if (remap[v] != kNone32) return remap[v];
    return insts[v].type == Type::Real ? nb.zero() : nb.constant(0.0, insts[v].type);   // it never runs: its cell holds 0
  };
  uint32_t waiting = kNone32, waitingOrigin = 0;   // the block the last one goes on to, if to one only: no branch yet
  auto go = [&] {
    if (waiting != kNone32) nb.effect(AOp::Br, waiting, kNone32, kNone32, waitingOrigin);
    waiting = kNone32;
  };
  for (uint32_t k = 0; k < count; ++k) {
    const ir::Block& blk = blocks[k];
    const bool live[2] = {leads(blk.pred[0], k), leads(blk.pred[1], k)};
    const bool back = (blk.pred[0] != kNone32 && blk.pred[0] >= k) || (blk.pred[1] != kNone32 && blk.pred[1] >= k);
    if (k != 0 && !live[0] && !live[1]) continue;
    if (k != 0) {
      if (waiting == k && !back && live[0] != live[1]) {
        waiting = kNone32;   // its only way in: the same block goes on
      } else {
        go();
        // the numbers of `m`; the new ones below
        if (back || (live[0] && live[1])) nb.startBlock(blk.pred[0], blk.pred[1]);
        else nb.startBlock(blk.pred[live[0] ? 0 : 1]);
      }
    }
    start[k] = nb.currentBlock();
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const ir::Inst& in = insts[i];
      const uint32_t traits = kAmirTraits[in.op], origin = m.body.origin[i];
      const AOp op = static_cast<AOp>(in.op);
      if (op == AOp::Phi && k != 0 && live[0] != live[1] && !back) {
        remap[i] = operand(live[0] ? in.a : in.b);
        continue;
      }
      if (op == AOp::Br) {
        to[k] = {in.a, kNone32}, waiting = in.a, waitingOrigin = origin;
        break;
      }
      const uint32_t a = traits & ir::kRefA ? operand(in.a) : in.a, b = traits & ir::kRefB ? operand(in.b) : in.b, c = traits & ir::kRefC ? operand(in.c) : in.c;
      if (op == AOp::CondBr) {
        double v = 0.0;
        if (in.b == in.c || (nb.isConst(a, &v) && nb.inst(a).type != Type::Long)) {
          waiting = v != 0.0 ? in.b : in.c, waitingOrigin = origin;   // (NaN is not 0)
          to[k] = {waiting, kNone32};
        } else {
          to[k] = {in.b, in.c};
          nb.effect(op, a, b, c, origin);
        }
        break;
      }
      if (i == 0) remap[i] = nb.zero();
      else if (op == AOp::Const) remap[i] = nb.constant(m.consts[in.a], in.type);
      else if (!(traits & ir::kRoot)) remap[i] = nb.value(op, in.type, a, b, c, origin, in.flags & ir::kTangent);
      else {
        const uint32_t id = remap[i] = nb.effect(op, a, b, c, origin);
        nb.inst(id).type = in.type;
        nb.inst(id).flags = in.flags;
      }
    }
    end[k] = nb.currentBlock();
  }
  go();
  if (end[count - 1] == kNone32) return;   // a loop that never ends stands before the end
  std::vector<uint32_t> was(out.body.blocks.size(), kNone32);   // the block of `m` a new one begins with
  for (uint32_t k = count; k-- > 0;)
    if (start[k] != kNone32) was[start[k]] = k;
  for (uint32_t j = 0; j < out.body.blocks.size(); ++j) {
    ir::Block& blk = out.body.blocks[j];
    uint32_t kept = 0, preds[2] = {kNone32, kNone32};
    for (uint32_t p : blk.pred)
      if (leads(p, was[j])) preds[kept++] = end[p];   // a loop whose body never comes back has lost its back edge
    blk.pred[0] = preds[0], blk.pred[1] = preds[1];
    ir::Inst& last = out.body.insts[blk.first + blk.count - 1];
    if (last.op == ir::kOpBr) last.a = start[last.a];
    else if (last.op == ir::kOpCondBr) last.b = start[last.b], last.c = start[last.c];
  }
  m.body = std::move(out.body);
  m.consts = std::move(out.consts);
}

}  // namespace vams
