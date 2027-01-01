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
#include "vams/base/arena.h"

namespace vams {
namespace {

// Whether value `v` is arithmetic on constants, looking a few operations deep.
bool fixed(const AmirModule& m, uint32_t v, int depth) {
  const ir::Inst& in = m.body.insts[v];
  const AOp op = static_cast<AOp>(in.op);
  if (op == AOp::Const) return in.type != Type::String;
  const uint32_t traits = kAmirTraits[in.op];
  if (depth == 0 || !(traits & ir::kNumbered) || (traits & ir::kLeaf) || op == AOp::Ddt) return false;
  auto operand = [&](uint32_t slot, uint32_t o) {
    return !(traits & slot) || o == kNone32 || fixed(m, o, depth - 1);
  };
  return operand(ir::kRefA, in.a) && operand(ir::kRefB, in.b) && operand(ir::kRefC, in.c);
}
// Whether some branch has a constant condition.
bool constantBranch(const AmirModule& m) {
  for (const ir::Block& b : m.body.blocks)
    if (b.count != 0)
      if (const ir::Inst& last = m.body.insts[b.first + b.count - 1];
          static_cast<AOp>(last.op) == AOp::CondBr && (last.b == last.c || fixed(m, last.a, 4)))
        return true;
  return false;
}

// A value that goes round a loop (lowering makes none), or derivatives (after autodiff).
bool refuses(const AmirModule& m) {
  for (const ir::Block& b : m.body.blocks)
    for (uint32_t i = b.first; i < b.first + b.count; ++i) {
      const ir::Inst& in = m.body.insts[i];
      if (in.op == ir::kOpPhi && (in.a >= i || in.b >= i)) return true;
      if (static_cast<AOp>(in.op) == AOp::JacResist || static_cast<AOp>(in.op) == AOp::JacReact) return true;
    }
  return false;
}

class BranchFolder {
 public:
  BranchFolder(AmirModule& module, AmirModule& made, Arena& arena, FpModel fp)
      : m(module),
        out(made),
        insts(module.body.insts),
        blocks(module.body.blocks),
        n(static_cast<uint32_t>(insts.size())),
        count(static_cast<uint32_t>(blocks.size())),
        nb(made, true, fp, n),
        remap(arena, size_t(n) + 1, kNone32),
        start(arena, count, kNone32),
        end(arena, count, kNone32),
        to(arena, count, std::array<uint32_t, 2>{kNone32, kNone32}) {}

  void run() {
    for (uint32_t k = 0; k < count; ++k) block(k);
    flushBranch();
    if (end[count - 1] == kNone32) return;  // a loop that never ends stands before the end
    linkBlocks();
    m.body.insts.assign(out.body.insts.begin(), out.body.insts.end());
    m.body.origin.assign(out.body.origin.begin(), out.body.origin.end());
    m.body.blocks.assign(out.body.blocks.begin(), out.body.blocks.end());
    m.consts.assign(out.consts.begin(), out.consts.end());
  }

 private:
  static constexpr uint32_t kLater = kNone32 - 1;  // a block that is not made yet

  bool leads(uint32_t from, uint32_t b) const { return from != kNone32 && (to[from][0] == b || to[from][1] == b); }
  uint32_t operand(uint32_t v) {
    if (v >= n) return v;
    if (remap[v] != kNone32) return remap[v];
    // It never runs: its cell holds 0.
    return insts[v].type == Type::Real ? nb.zero() : nb.constant(0.0, insts[v].type);
  }
  void flushBranch() {
    if (waiting != kNone32) nb.effect(AOp::Br, waiting, kNone32, kNone32, waitingOrigin);
    waiting = kNone32;
  }

  void block(uint32_t k) {
    const ir::Block& blk = blocks[k];
    const std::array<bool, 2> live{leads(blk.pred[0], k), leads(blk.pred[1], k)};
    const bool back = (blk.pred[0] != kNone32 && blk.pred[0] >= k) || (blk.pred[1] != kNone32 && blk.pred[1] >= k);
    const bool oneWay = k != 0 && live[0] != live[1] && !back;
    if (k != 0) {
      if (!live[0] && !live[1]) return;
      enter(k, live, back, oneWay);
    }
    start[k] = nb.currentBlock();
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const ir::Inst& in = insts[i];
      if (in.op == ir::kOpPhi && oneWay)
        remap[i] = operand(live[0] ? in.a : in.b);
      else if (in.op == ir::kOpBr || in.op == ir::kOpCondBr) {
        branch(k, i);
        break;
      } else
        instruction(i);
    }
    end[k] = nb.currentBlock();
  }
  void enter(uint32_t k, const std::array<bool, 2>& live, bool back, bool oneWay) {
    if (waiting == k && oneWay) {
      waiting = kNone32;  // its only way in: the same block goes on
      return;
    }
    flushBranch();
    // The builder needs the new numbers, to know what dominates the block; that of a loop's end is only known to come
    // later.
    auto now = [&](uint32_t p) {
      return p == kNone32 ? kNone32 : p >= k ? kLater : end[p];
    };
    const ir::Block& blk = blocks[k];
    if (back || (live[0] && live[1]))
      nb.startBlock(now(blk.pred[0]), now(blk.pred[1]));
    else
      nb.startBlock(now(blk.pred[live[0] ? 0 : 1]));
  }
  void branch(uint32_t k, uint32_t i) {
    const ir::Inst& in = insts[i];
    uint32_t only = in.a;  // where it goes, if to one block only
    if (in.op == ir::kOpCondBr) {
      const uint32_t cond = operand(in.a);
      double v = 0.0;
      if (in.b != in.c && (!nb.isConst(cond, &v) || nb.inst(cond).type == Type::Long)) {
        to[k] = {in.b, in.c};
        nb.effect(AOp::CondBr, cond, in.b, in.c, m.body.origin[i]);
        return;
      }
      only = v != 0.0 ? in.b : in.c;  // (NaN is not 0)
    }
    to[k] = {only, kNone32};
    waiting = only, waitingOrigin = m.body.origin[i];
  }
  void instruction(uint32_t i) {
    const ir::Inst& in = insts[i];
    const AOp op = static_cast<AOp>(in.op);
    const uint32_t traits = kAmirTraits[in.op], origin = m.body.origin[i];
    const uint32_t a = traits & ir::kRefA ? operand(in.a) : in.a, b = traits & ir::kRefB ? operand(in.b) : in.b,
                   c = traits & ir::kRefC ? operand(in.c) : in.c;
    if (i == 0) {
      remap[i] = nb.zero();
    } else if (op == AOp::Const) {
      remap[i] = nb.constant(m.consts[in.a], in.type);
    } else if (!(traits & ir::kRoot)) {
      remap[i] = nb.value(op, in.type, a, b, c, origin, in.flags & ir::kTangent);
    } else {
      const uint32_t id = remap[i] = nb.effect(op, a, b, c, origin);
      nb.inst(id).type = in.type;
      nb.inst(id).flags = in.flags;
    }
  }
  // Predecessors and targets by their new numbers.
  void linkBlocks() {
    std::vector<uint32_t> was(out.body.blocks.size(), kNone32);  // the block of `m` a new one begins with
    for (uint32_t k = count; k-- > 0;)
      if (start[k] != kNone32) was[start[k]] = k;
    for (uint32_t j = 0; j < out.body.blocks.size(); ++j) {
      ir::Block& blk = out.body.blocks[j];
      uint32_t kept = 0, preds[2] = {kNone32, kNone32};
      for (uint32_t p : blocks[was[j]].pred)
        if (leads(p, was[j])) preds[kept++] = end[p];  // a loop whose body never comes back has lost its back edge
      blk.pred[0] = preds[0], blk.pred[1] = preds[1];
      ir::Inst& last = out.body.insts[blk.first + blk.count - 1];
      if (last.op == ir::kOpBr)
        last.a = start[last.a];
      else if (last.op == ir::kOpCondBr)
        last.b = start[last.b], last.c = start[last.c];
    }
  }

  AmirModule &m, &out;
  const std::vector<ir::Inst>& insts;
  const std::vector<ir::Block>& blocks;
  const uint32_t n, count;
  AmirBuilder nb;
  ArenaVec<uint32_t> remap;                       // per instruction: its value now
  ArenaVec<uint32_t> start, end;                  // per block that runs: the new blocks it begins and ends in
  ArenaVec<std::array<uint32_t, 2>> to;           // per block that runs: the blocks it can go to
  uint32_t waiting = kNone32, waitingOrigin = 0;  // the block the last one goes on to, if to one only: no branch yet
};

}  // namespace

void runFoldBranches(AmirModule& m, PassContext& ctx) {
  if (!constantBranch(m) || refuses(m)) return;
  static thread_local AmirModule out;  // its tables are reused from module to module: `m` gets a copy
  static thread_local Arena arena;
  out.body.insts.clear(), out.body.origin.clear(), out.body.blocks.clear(), out.consts.clear();
  arena.reset();
  BranchFolder(m, out, arena, ctx.fp).run();
}

}  // namespace vams
