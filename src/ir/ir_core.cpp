#include "vams/ir/ir_core.h"

#include <algorithm>

#include "vams/base/hash.h"
#include "vams/ir/dataflow.h"

namespace vams {
namespace ir {

// ---- Builder ------------------------------------------------------------------------------
namespace {
// Cleared value-numbering tables, kept per thread for the next Builder (a handful: two
// builders are alive at once at most in practice). Very large tables are not kept.
constexpr size_t kPooledTables = 8, kPooledSlotLimit = 4096;
std::vector<FlatIndex>& tablePool() {
  static thread_local std::vector<FlatIndex> pool;
  return pool;
}
FlatIndex takeTable() {
  std::vector<FlatIndex>& pool = tablePool();
  if (pool.empty()) return FlatIndex();
  FlatIndex t = std::move(pool.back());
  pool.pop_back();
  return t;
}
void giveTable(FlatIndex& t) {
  if (t.capacity() == 0 || t.capacity() > kPooledSlotLimit) return;
  std::vector<FlatIndex>& pool = tablePool();
  if (pool.size() >= kPooledTables) return;
  t.clear();
  pool.push_back(std::move(t));
}
}  // namespace

Builder::Builder(Body& body, const Dialect& dialect, bool cse) : body_(body), dialect_(dialect), cse_(cse) {
  body_.insts.clear();
  body_.blocks.clear();
  body_.origin.clear();
  body_.blocks.push_back(Block{});
  if (cse_) {
    local_ = takeTable();
    entry_ = takeTable();
  }
}

Builder::~Builder() {
  giveTable(local_);
  giveTable(entry_);
}

uint32_t Builder::startBlock(uint32_t pred0, uint32_t pred1) {
  body_.blocks.push_back(Block{.first = static_cast<uint32_t>(body_.insts.size()), .count = 0, .pred = {pred0, pred1}});
  // Values of the previous block do not dominate the new one. clear() keeps the table's
  // memory and costs its capacity, so after one large block every later block would pay
  // for that block's size again (quadratic in a body of one big block and many small
  // ones). Release the memory when the table is much larger than the block that just
  // ended needed.
  if (local_.capacity() > 2048 && size_t(local_.size()) * 16 < local_.capacity()) local_ = FlatIndex();
  else local_.clear();
  return currentBlock();
}

uint32_t Builder::emit(uint8_t op, Type type, uint32_t a, uint32_t b, uint32_t c, uint32_t origin, uint16_t flags) {
  const OpInfo& oi = dialect_.info(op);
  bool pure = (oi.flags & Pure) != 0 && op != kOpPhi;
  uint64_t h = keyHash(op, type, a, b, c);
  bool leaf = oi.a != Operand::V && oi.b != Operand::V && oi.c != Operand::V && oi.b != Operand::O && oi.c != Operand::O;
  if (cse_ && pure) {
    auto same = [&](uint32_t id) {
      const Inst& i = body_.insts[id];
      return i.op == op && i.type == type && i.a == a && i.b == b && i.c == c;
    };
    uint32_t hit = local_.find(h, same);
    if (hit == FlatIndex::kAbsent) hit = entry_.find(h, same);
    if (hit != FlatIndex::kAbsent) {
      // One instruction now serves both requests: it stays a tangent only if both are.
      body_.insts[hit].flags &= static_cast<uint16_t>(flags | static_cast<uint16_t>(~kTangent));
      return hit;
    }
  }
  uint32_t id = static_cast<uint32_t>(body_.insts.size());
  body_.insts.push_back(Inst{.op = op, .type = type, .flags = flags, .a = a, .b = b, .c = c});
  body_.origin.push_back(origin);
  ++body_.blocks.back().count;
  if (cse_ && pure) {
    // Leaf values of the entry block dominate everything, so they can be reused anywhere.
    (leaf && currentBlock() == 0 ? entry_ : local_).insert(h, id, [this](uint32_t i) { return hashOf(i); });
  }
  return id;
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

namespace {
struct DominatorAnalysis {
  using Fact = std::vector<uint64_t>;
  size_t words;
  Fact boundary() { return Fact(words, 0); }
  Fact top() { return Fact(words, ~uint64_t(0)); }
  void meet(Fact& into, const Fact& from) {
    for (size_t i = 0; i < words; ++i) into[i] &= from[i];
  }
  void transfer(uint32_t block, Fact& f) { f[block >> 6] |= uint64_t(1) << (block & 63); }
};
bool testBit(const std::vector<uint64_t>& s, uint32_t i) { return (s[i >> 6] >> (i & 63)) & 1; }
}  // namespace

std::vector<std::vector<uint64_t>> dominators(const Body& body) {
  DominatorAnalysis a{(body.blocks.size() + 63) / 64};
  return solveForward(body, a);
}

// ---- verifier -----------------------------------------------------------------------------
std::expected<void, std::string> verify(const Body& body, const Dialect& d, const DialectHooks& hooks) {
  auto fail = [&](uint32_t inst, const std::string& what) { return std::unexpected(std::string(d.name) + ": %" + std::to_string(inst) + ": " + what); };
  auto failBody = [&](const std::string& what) { return std::unexpected(std::string(d.name) + ": " + what); };
  if (body.blocks.empty()) return failBody("no entry block");
  if (body.origin.size() != body.insts.size()) return failBody("origin table out of sync");
  std::vector<uint32_t> blockOf(body.insts.size(), kNone32);
  uint32_t expectFirst = 0;
  for (uint32_t b = 0; b < body.blocks.size(); ++b) {
    const Block& blk = body.blocks[b];
    if (blk.first != expectFirst || blk.count == 0) return failBody("block b" + std::to_string(b) + " is empty or not contiguous");
    expectFirst += blk.count;
    bool inPhis = true;
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const Inst& inst = body.insts[i];
      if (inst.op >= d.numOps) return fail(i, "unknown op");
      blockOf[i] = b;
      bool term = (d.info(inst.op).flags & Term) != 0;
      if (term != (i == blk.first + blk.count - 1)) return fail(i, term ? "terminator in the middle of a block" : "block does not end in a terminator");
      if (inst.op == kOpPhi) {
        if (!inPhis) return fail(i, "phi after a non-phi instruction");
        if (blk.pred[0] == kNone32 || blk.pred[1] == kNone32) return fail(i, "phi in a block without two predecessors");
      } else {
        inPhis = false;
      }
    }
    for (uint32_t p : blk.pred)
      if (p != kNone32 && p >= body.blocks.size()) return failBody("block b" + std::to_string(b) + " has an out-of-range predecessor");
  }
  if (expectFirst != body.insts.size()) return failBody("instructions outside any block");
  std::vector<std::vector<uint64_t>> dom = dominators(body);
  for (uint32_t i = 0; i < body.insts.size(); ++i) {
    const Inst& inst = body.insts[i];
    const OpInfo& oi = d.info(inst.op);
    uint32_t b = blockOf[i];
    for (int slot = 0; slot < 3; ++slot) {
      Operand kind = slot == 0 ? oi.a : slot == 1 ? oi.b : oi.c;
      uint32_t v = slot == 0 ? inst.a : slot == 1 ? inst.b : inst.c;
      switch (kind) {
        case Operand::X:
          break;
        case Operand::O:
          if (v == kNone32) break;
          [[fallthrough]];
        case Operand::V: {
          if (v >= body.insts.size()) return fail(i, "value operand out of range");
          if (!d.isValue(body.insts[v])) return fail(i, "operand %" + std::to_string(v) + " is not a value");
          // SSA dominance. A phi's operand must be available at the end of the matching predecessor.
          uint32_t useBlock = inst.op == kOpPhi ? body.blocks[b].pred[slot] : b;
          uint32_t defBlock = blockOf[v];
          bool ok = defBlock == useBlock ? (inst.op == kOpPhi || v < i) : testBit(dom[useBlock], defBlock);
          if (!ok) return fail(i, "use of %" + std::to_string(v) + " is not dominated by its definition");
          break;
        }
        case Operand::L:
          if (v >= body.blocks.size()) return fail(i, "branch target out of range");
          if (body.blocks[v].pred[0] != b && body.blocks[v].pred[1] != b) return fail(i, "branch target b" + std::to_string(v) + " does not list this block as a predecessor");
          break;
        case Operand::R:
          if (v >= body.insts.size() || !(d.info(body.insts[v].op).flags & Effect)) return fail(i, "instruction reference is not an effect");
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
        if (kind == Operand::V || kind == Operand::O) out += "%" + std::to_string(v);
        else if (kind == Operand::L) out += "b" + std::to_string(v);
        else if (kind == Operand::R) out += "@" + std::to_string(v);
        else if (hooks.print) hooks.print(kind, v, inst, out);
        else out += std::to_string(v);
      }
      out += "\n";
    }
  }
}

// ---- dead-code elimination --------------------------------------------------------------------
uint32_t removeDeadCode(Body& body, const Dialect& d) {
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  // Per op: which operand slots name another instruction (bit 0: a, 1: b, 2: c), and
  // whether it is a root (not pure: kept for its effect).
  uint8_t refs[256] = {}, root[256] = {};
  auto isRef = [](Operand k) { return k == Operand::V || k == Operand::O || k == Operand::R; };
  for (uint32_t op = 0; op < d.numOps; ++op) {
    const OpInfo& oi = d.info(static_cast<uint8_t>(op));
    refs[op] = static_cast<uint8_t>(isRef(oi.a) | (isRef(oi.b) << 1) | (isRef(oi.c) << 2));
    root[op] = (oi.flags & Pure) == 0;
  }
  // remap[i]: kNone32 while instruction i is dead, its new index once compacted. The
  // scratch vectors are per thread: dce runs once per module.
  static thread_local std::vector<uint32_t> remap, work;
  remap.assign(n, kNone32);
  work.clear();
  Inst* insts = body.insts.data();
  for (uint32_t i = 0; i < n; ++i)
    if (root[insts[i].op] || (insts[i].flags & kPinned)) {
      remap[i] = 0;
      work.push_back(i);
    }
  auto mark = [&](uint32_t v) {
    if (v != kNone32 && remap[v] == kNone32) {
      remap[v] = 0;
      work.push_back(v);
    }
  };
  while (!work.empty()) {
    const Inst& inst = insts[work.back()];
    work.pop_back();
    uint8_t r = refs[inst.op];
    if (r & 1) mark(inst.a);
    if (r & 2) mark(inst.b);
    if (r & 4) mark(inst.c);
  }
  // Compact in place: the blocks are in layout order, so an instruction only ever moves
  // down. (A body whose blocks are not in order is compacted from a copy.)
  bool ordered = true;
  for (size_t b = 1; b < body.blocks.size() && ordered; ++b) ordered = body.blocks[b].first >= body.blocks[b - 1].first + body.blocks[b - 1].count;
  std::vector<Inst> instCopy;
  std::vector<uint32_t> originCopy;
  if (!ordered) {
    instCopy = body.insts;
    originCopy = body.origin;
  }
  const Inst* srcInst = ordered ? insts : instCopy.data();
  const uint32_t* srcOrigin = ordered ? body.origin.data() : originCopy.data();
  uint32_t* origin = body.origin.data();
  uint32_t out = 0;
  for (Block& blk : body.blocks) {
    uint32_t first = out;
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      if (remap[i] == kNone32) continue;
      remap[i] = out;
      insts[out] = srcInst[i];
      origin[out] = srcOrigin[i];
      ++out;
    }
    blk.first = first;
    blk.count = out - first;
  }
  for (uint32_t i = 0; i < out; ++i) {
    Inst& inst = insts[i];
    uint8_t r = refs[inst.op];
    if ((r & 1) && inst.a != kNone32) inst.a = remap[inst.a];
    if ((r & 2) && inst.b != kNone32) inst.b = remap[inst.b];
    if ((r & 4) && inst.c != kNone32) inst.c = remap[inst.c];
  }
  body.insts.resize(out);
  body.origin.resize(out);
  return n - out;
}

uint64_t fingerprint(const Body& body) {
  uint64_t h = hashBytes(body.insts.data(), body.insts.size() * sizeof(Inst), body.blocks.size());
  h = hashBytes(body.blocks.data(), body.blocks.size() * sizeof(Block), h);
  return hashBytes(body.origin.data(), body.origin.size() * 4, h);
}

}  // namespace ir
}  // namespace vams
