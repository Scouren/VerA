#include "vams/ir/ir_core.h"

#include <algorithm>

#include "vams/base/hash.h"

namespace vams {
namespace ir {

// ---- Builder ------------------------------------------------------------------------------
Builder::Builder(Body& body, const Dialect& dialect, bool cse, size_t expected)
    : body_(body), traits_(dialect.traits), numbered_(cse ? kNumbered : 0), table_(cse ? expected : 0) {
  body_.insts.clear();
  body_.blocks.clear();
  body_.origin.clear();
  body_.blocks.push_back(Block{});
}

// The dominators' table goes from builder to builder: thousands of small modules make one allocation.
static thread_local std::vector<uint32_t> spareAbove, spareBlockAt;
Builder::~Builder() {
  if (above_.capacity() > spareAbove.capacity() && above_.capacity() <= 1u << 16)
    spareAbove = std::move(above_), spareBlockAt = std::move(blockAt_);
}

uint32_t Builder::startBlock(uint32_t pred0, uint32_t pred1) {
  const uint32_t first = static_cast<uint32_t>(body_.insts.size()), last = currentBlock(), block = last + 1;
  blockFirst_ = first;
  body_.blocks.push_back(Block{.first = first, .count = 0, .pred = {pred0, pred1}});
  if (!numbered_) return block;
  if (above_.empty()) {
    entryEnd_ = first;
    above_ = std::move(spareAbove), blockAt_ = std::move(spareBlockAt);
    above_.reserve(4096), blockAt_.reserve(1024);
    above_.assign(1, kDominates), blockAt_.clear();
  }
  while (blockAt_.size() * kStride < first) blockAt_.push_back(last);
  // The immediate dominator: where the ways through the predecessors meet. A block nothing before it leads to has none.
  uint32_t up = pred0 < block ? pred0 : pred1 < block ? pred1 : block;
  if (up != block && pred1 < block)
    for (uint32_t p = pred1; up != p;) {
      uint32_t& later = up > p ? up : p;
      const uint32_t above = above_[later] & ~kDominates;
      if (above == later) {  // not reached from the entry
        up = block;
        break;
      }
      later = above;
    }
  above_.push_back(up | kDominates);
  // The marks go from the dominators of the last block to those of this one: up to where the two chains meet. They do
  // not if one of the blocks is not reached from the entry: afresh.
  uint32_t from = last, to = up == block ? kNone32 : up;
  while (from != to && to != kNone32) {
    uint32_t& k = from > to ? from : to;
    const uint32_t above = above_[k] & ~kDominates;
    above_[k] = above | (from < to ? kDominates : 0);
    k = above == k ? kNone32 : above;
    if (from == kNone32) break;
  }
  if (from != to || to == kNone32) {
    for (uint32_t k = 0; k < block; ++k) above_[k] &= ~kDominates;
    for (uint32_t k = block, next; (next = above_[k] & ~kDominates) != k; k = next) above_[next] |= kDominates;
  }
  return block;
}

bool Builder::dominated(uint32_t id) const {
  size_t at = blockAt_[id / kStride];  // an instruction's block in constant time: at most kStride blocks on from here
  while (body_.blocks[at + 1].first <= id) ++at;
  return (above_[at] & kDominates) != 0;
}

// ---- CFG ----------------------------------------------------------------------------------
int successors(const Body& body, uint32_t block, uint32_t out[2]) {
  const Block& b = body.blocks[block];
  if (b.count == 0) return 0;
  const Inst& t = body.insts[b.first + b.count - 1];
  if (t.op == kOpBr) {
    out[0] = t.a;
    return 1;
  }
  if (t.op == kOpCondBr) {
    out[0] = t.b;
    out[1] = t.c;
    return 2;
  }
  return 0;
}

Dominators::Dominators(const Body& body, bool reverse) {
  const uint32_t nb = static_cast<uint32_t>(body.blocks.size()), n = nb + reverse, root = reverse ? nb : 0;
  // The blocks an edge of the walk leads to from v (`forward`), or comes from.
  auto each = [&](uint32_t v, bool forward, auto&& f) {
    if (v == nb) {  // the virtual exit
      for (uint32_t k = 0, s[2]; forward && k < nb; ++k)
        if (successors(body, k, s) == 0) f(k);
      return;
    }
    if (forward != reverse) {
      uint32_t s[2];
      const int count = successors(body, v, s);
      for (int k = 0; k < count; ++k)
        if (s[k] < nb) f(s[k]);
      if (count == 0 && reverse) f(nb);
    } else {
      for (uint32_t p : body.blocks[v].pred)
        if (p < nb) f(p);
    }
  };
  idom.assign(n, kNone32), in.assign(n, kNone32), out.assign(n, 1);
  // The blocks in postorder of a walk from the root. One stays on the stack until all that is behind it is done.
  std::vector<uint32_t> order, stack{root}, number(n, kNone32);
  order.reserve(n);
  while (!stack.empty()) {
    const uint32_t v = stack.back();
    if (in[v] == kNone32) {
      in[v] = 0;
      each(v, true, [&](uint32_t w) {
        if (in[w] == kNone32) stack.push_back(w);
      });
      continue;
    }
    stack.pop_back();
    if (number[v] == kNone32) number[v] = static_cast<uint32_t>(order.size()), order.push_back(v);
  }
  idom[root] = root;
  const size_t last = order.size() - 1;  // the root
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t k = last; k-- > 0;) {
      const uint32_t v = order[k];
      uint32_t d = kNone32;
      each(v, false, [&](uint32_t p) {
        if (idom[p] == kNone32) return;
        if (d == kNone32) d = p;
        while (d != p) {
          uint32_t& later = number[d] < number[p] ? d : p;
          later = idom[later];
        }
      });
      if (idom[v] != d) idom[v] = d, changed = true;
    }
  }
  for (size_t k = 0; k < last; ++k) out[idom[order[k]]] += out[order[k]];  // the size of the subtree
  std::vector<uint32_t>& next = number;                                    // the first number of the next child
  next[root] = 1;
  for (size_t k = last; k-- > 0;) {
    const uint32_t v = order[k];
    in[v] = next[idom[v]], next[idom[v]] += out[v], next[v] = in[v] + 1;
    out[v] += in[v];
  }
}

// ---- verifier -----------------------------------------------------------------------------
std::expected<void, std::string> verify(const Body& body, const Dialect& d, const DialectHooks& hooks) {
  auto fail = [&](uint32_t inst, const std::string& what) {
    return std::unexpected(std::string(d.name) + ": %" + std::to_string(inst) + ": " + what);
  };
  auto failBody = [&](const std::string& what) {
    return std::unexpected(std::string(d.name) + ": " + what);
  };
  if (body.blocks.empty()) return failBody("no entry block");
  if (body.origin.size() != body.insts.size()) return failBody("origin table out of sync");
  std::vector<uint32_t> blockOf(body.insts.size(), kNone32);
  uint32_t expectFirst = 0;
  for (uint32_t b = 0; b < body.blocks.size(); ++b) {
    const Block& blk = body.blocks[b];
    if (blk.first != expectFirst || blk.count == 0)
      return failBody("block b" + std::to_string(b) + " is empty or not contiguous");
    expectFirst += blk.count;
    bool inPhis = true;
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const Inst& inst = body.insts[i];
      if (inst.op >= d.numOps) return fail(i, "unknown op");
      blockOf[i] = b;
      bool term = (d.info(inst.op).flags & Term) != 0;
      if (term != (i == blk.first + blk.count - 1))
        return fail(i, term ? "terminator in the middle of a block" : "block does not end in a terminator");
      if (inst.op == kOpPhi) {
        if (!inPhis) return fail(i, "phi after a non-phi instruction");
        if (blk.pred[0] == kNone32 || blk.pred[1] == kNone32) return fail(i, "phi in a block without two predecessors");
      } else {
        inPhis = false;
      }
    }
    for (uint32_t p : blk.pred)
      if (p != kNone32 && p >= body.blocks.size())
        return failBody("block b" + std::to_string(b) + " has an out-of-range predecessor");
  }
  if (expectFirst != body.insts.size()) return failBody("instructions outside any block");
  const Dominators dom(body);
  for (uint32_t i = 0; i < body.insts.size(); ++i) {
    const Inst& inst = body.insts[i];
    const OpInfo& oi = d.info(inst.op);
    uint32_t b = blockOf[i];
    for (int slot = 0; slot < 3; ++slot) {
      Operand kind = slot == 0 ? oi.a : slot == 1 ? oi.b : oi.c;
      uint32_t v = slot == 0 ? inst.a : slot == 1 ? inst.b : inst.c;
      switch (kind) {
        case Operand::X: break;
        case Operand::O:
          if (v == kNone32) break;
          [[fallthrough]];
        case Operand::V: {
          if (v >= body.insts.size()) return fail(i, "value operand out of range");
          if (!d.isValue(body.insts[v])) return fail(i, "operand %" + std::to_string(v) + " is not a value");
          // SSA dominance. A phi's operand must be available at the end of the matching predecessor.
          uint32_t useBlock = inst.op == kOpPhi ? body.blocks[b].pred[slot] : b;
          uint32_t defBlock = blockOf[v];
          bool ok = defBlock == useBlock ? (inst.op == kOpPhi || v < i) : dom.dominates(defBlock, useBlock);
          if (!ok) return fail(i, "use of %" + std::to_string(v) + " is not dominated by its definition");
          break;
        }
        case Operand::L:
          if (v >= body.blocks.size()) return fail(i, "branch target out of range");
          if (body.blocks[v].pred[0] != b && body.blocks[v].pred[1] != b)
            return fail(i, "branch target b" + std::to_string(v) + " does not list this block as a predecessor");
          break;
        case Operand::R:
          if (v >= body.insts.size() || !(d.info(body.insts[v].op).flags & Effect))
            return fail(i, "instruction reference is not an effect");
          break;
        default: {
          uint32_t limit = hooks.limit ? hooks.limit(kind) : kNone32;
          if (limit != kNone32 && v != kNone32 && v >= limit) return fail(i, "immediate operand out of range");
          break;
        }
      }
    }
  }
  return {};
}

// ---- printer ------------------------------------------------------------------------------
void print(const Body& body, const Dialect& d, const DialectHooks& hooks, int indent, std::string& out) {
  std::string pad(static_cast<size_t>(indent), ' ');
  for (uint32_t b = 0; b < body.blocks.size(); ++b) {
    const Block& blk = body.blocks[b];
    out += pad + "b" + std::to_string(b) + ":";
    if (blk.pred[0] != kNone32) {
      out += "  ; preds: b" + std::to_string(blk.pred[0]);
      if (blk.pred[1] != kNone32) out += ", b" + std::to_string(blk.pred[1]);
    }
    out += "\n";
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const Inst& inst = body.insts[i];
      const OpInfo& oi = d.info(inst.op);
      out += pad + "  ";
      if (oi.flags & (Pure | Value)) out += "%" + std::to_string(i) + " = ";
      out += oi.mnemonic;
      bool first = true;
      for (int slot = 0; slot < 3; ++slot) {
        Operand kind = slot == 0 ? oi.a : slot == 1 ? oi.b : oi.c;
        uint32_t v = slot == 0 ? inst.a : slot == 1 ? inst.b : inst.c;
        if (kind == Operand::X || ((kind == Operand::O || kind == Operand::U) && v == kNone32)) continue;
        out += first ? " " : ", ";
        first = false;
        if (kind == Operand::V || kind == Operand::O)
          out += "%" + std::to_string(v);
        else if (kind == Operand::L)
          out += "b" + std::to_string(v);
        else if (kind == Operand::R)
          out += "@" + std::to_string(v);
        else if (hooks.print)
          hooks.print(kind, v, inst, out);
        else
          out += std::to_string(v);
      }
      out += "\n";
    }
  }
}

// ---- dead-code elimination --------------------------------------------------------------------
//
// Both steps are straight-line code per instruction: whether one is live is as good as
// random to a branch predictor, so it is data here, not control flow.
namespace {
// remap[i] = 1 if instruction i is live, 0 if not; remap[n] is a sentinel that operand
// slots which name no instruction point at.
void markLive(const Body& body, const uint8_t* traits, uint32_t* remap) {
  const Inst* insts = body.insts.data();
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  static_assert(kPinned == 1 && kRefA == 1 && kRefB == 2 && kRefC == 4 && kRoot == 32);
  for (uint32_t i = 0; i < n; ++i) remap[i] = (traits[insts[i].op] >> 5) | (insts[i].flags & kPinned);
  // A definition stands before its uses in layout order (structured control flow, and no
  // value goes round a loop), so one walk from the end sees every use before the
  // definition. `forward` notices an operand for which that is not so: then again.
  bool forward;
  do {
    forward = false;
    for (uint32_t i = n; i-- > 0;) {
      const Inst& inst = insts[i];
      const uint32_t t = traits[inst.op], live = remap[i];
      const uint32_t a = (t & kRefA) ? std::min(inst.a, n) : n, b = (t & kRefB) ? std::min(inst.b, n) : n,
                     c = (t & kRefC) ? std::min(inst.c, n) : n;
      forward |= (live != 0) & (((a > i) & (a != n) & (remap[a] == 0)) | ((b > i) & (b != n) & (remap[b] == 0)) |
                                ((c > i) & (c != n) & (remap[c] == 0)));
      remap[a] |= live;
      remap[b] |= live;
      remap[c] |= live;
    }
  } while (forward);
}
// Copies the live instructions of [first, first + count) to `insts` / `origin` from `at`
// on and turns remap[i] into the new index (kNone32 for a dead one). An instruction is
// always written; only a live one advances the output.
uint32_t compact(const Inst* from, const uint32_t* fromOrigin, uint32_t first, uint32_t count, uint32_t* remap,
                 Inst* insts, uint32_t* origin, uint32_t at) {
  for (uint32_t i = first; i < first + count; ++i) {
    const uint32_t live = remap[i];
    insts[at] = from[i];
    origin[at] = fromOrigin[i];
    remap[i] = at | (live - 1);
    at += live;
  }
  return at;
}
void renumber(Inst* insts, uint32_t count, const uint8_t* traits, const uint32_t* remap, uint32_t n) {
  for (uint32_t i = 0; i < count; ++i) {
    Inst& inst = insts[i];
    const uint32_t t = traits[inst.op];
    const uint32_t a = remap[std::min(inst.a, n)], b = remap[std::min(inst.b, n)], c = remap[std::min(inst.c, n)];
    inst.a = (t & kRefA) ? a : inst.a;
    inst.b = (t & kRefB) ? b : inst.b;
    inst.c = (t & kRefC) ? c : inst.c;
  }
}
uint32_t* liveScratch(size_t n) {
  static thread_local std::vector<uint32_t> remap;  // dce runs once per module
  if (remap.size() < n + 1) remap.resize(n + 1);
  remap[n] = 0;
  return remap.data();
}
}  // namespace

uint32_t removeDeadCode(const Body& body, const Dialect& d, Body& out) {
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  uint32_t* remap = liveScratch(n);
  markLive(body, d.traits, remap);
  uint32_t live = 0;
  for (uint32_t i = 0; i < n; ++i) live += remap[i];
  out.insts.clear();
  out.origin.clear();
  out.insts.resize(live + 1);  // one more: the slot a dead instruction at the end is written to
  out.origin.resize(live + 1);
  out.blocks = body.blocks;
  uint32_t at = 0;
  for (Block& blk : out.blocks) {
    uint32_t first = at;
    at = compact(body.insts.data(), body.origin.data(), blk.first, blk.count, remap, out.insts.data(),
                 out.origin.data(), at);
    blk.first = first;
    blk.count = at - first;
  }
  remap[n] = kNone32;
  renumber(out.insts.data(), at, d.traits, remap, n);
  out.insts.resize(at);
  out.origin.resize(at);
  return n - at;
}

uint32_t removeDeadCode(Body& body, const Dialect& d) {
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  // In place if the blocks are in layout order: an instruction then only ever moves down.
  for (size_t b = 1; b < body.blocks.size(); ++b)
    if (body.blocks[b].first < body.blocks[b - 1].first + body.blocks[b - 1].count) {
      Body out;
      removeDeadCode(body, d, out);
      body = std::move(out);
      return n - static_cast<uint32_t>(body.insts.size());
    }
  uint32_t* remap = liveScratch(n);
  markLive(body, d.traits, remap);
  uint32_t at = 0;
  for (Block& blk : body.blocks) {
    uint32_t first = at;
    at = compact(body.insts.data(), body.origin.data(), blk.first, blk.count, remap, body.insts.data(),
                 body.origin.data(), at);
    blk.first = first;
    blk.count = at - first;
  }
  remap[n] = kNone32;
  renumber(body.insts.data(), at, d.traits, remap, n);
  body.insts.resize(at);
  body.origin.resize(at);
  return n - at;
}

uint64_t fingerprint(const Body& body) {
  uint64_t h = hashBytes(body.insts.data(), body.insts.size() * sizeof(Inst), body.blocks.size());
  h = hashBytes(body.blocks.data(), body.blocks.size() * sizeof(Block), h);
  return hashBytes(body.origin.data(), body.origin.size() * 4, h);
}

}  // namespace ir
}  // namespace vams
