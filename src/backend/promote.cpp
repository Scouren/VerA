#include "promote.h"

#include <algorithm>
#include <bit>
#include <utility>

namespace vams {
namespace be {
namespace {



// One bit per memory variable and block.
struct BlockSets {
  size_t words;
  std::vector<uint64_t> bits;
  BlockSets(size_t blocks, size_t vars) : words((vars + 63) / 64), bits(blocks * words, 0) {}
  uint64_t* at(size_t block) { return bits.data() + block * words; }
  const uint64_t* at(size_t block) const { return bits.data() + block * words; }
};
bool has(const uint64_t* s, uint32_t v) { return (s[v >> 6] >> (v & 63)) & 1; }
void add(uint64_t* s, uint32_t v) { s[v >> 6] |= uint64_t(1) << (v & 63); }
template <class F>
void each(const uint64_t* s, size_t words, F&& f) {
  for (size_t w = 0; w < words; ++w)
    for (uint64_t rest = s[w]; rest != 0; rest &= rest - 1) f(static_cast<uint32_t>(w * 64 + static_cast<size_t>(std::countr_zero(rest))));
}

class Promoter {
 public:
  explicit Promoter(const AmirModule& module)
      : m(module), body(module.body), n(static_cast<uint32_t>(body.insts.size())), blocks(static_cast<uint32_t>(body.blocks.size())),
        vars(static_cast<uint32_t>(module.memory.size())), in_(blocks, vars), out_(blocks, vars) {}

  std::optional<AmirModule> run() {
    if (vars == 0 || blocks == 0 || body.blocks[0].pred[0] != kNone32) return std::nullopt;
    candidates();
    if (std::ranges::none_of(candidate_, [](uint8_t c) { return c != 0; })) return std::nullopt;
    liveness();
    loops();
    if (std::ranges::none_of(candidate_, [](uint8_t c) { return c != 0; })) return std::nullopt;
    return rebuild();
  }

 private:
  const AmirModule& m;
  const ir::Body& body;
  const uint32_t n, blocks, vars;
  std::vector<uint8_t> candidate_, output_;
  BlockSets in_, out_;   // the candidates live at the start and the end of each block

  static bool isLoad(const ir::Inst& i) { return static_cast<AOp>(i.op) == AOp::Load; }
  static bool isStore(const ir::Inst& i) { return static_cast<AOp>(i.op) == AOp::Store; }

  void candidates() {
    candidate_.assign(vars, 0);
    output_.assign(vars, 0);
    for (uint32_t v = 0; v < vars; ++v) candidate_[v] = m.memory[v].count == 1 && (m.memory[v].type == Type::Real || m.memory[v].type == Type::Integer);
    for (const AmirModule::OutputVar& o : m.outputs)
      if (o.memory < vars) output_[o.memory] = 1;
    for (const ir::Inst& in : body.insts) {
      const ir::OpInfo& oi = kAmirOps[in.op];
      if (isLoad(in)) {
        if (in.b != kNone32 || in.type != m.memory[in.a].type) candidate_[in.a] = 0;
      } else if (isStore(in)) {
        if (in.b != kNone32 || in.c >= n || body.insts[in.c].type != m.memory[in.a].type) candidate_[in.a] = 0;
      } else {
        if (oi.a == ir::Operand::M && in.a < vars) candidate_[in.a] = 0;
        if (oi.b == ir::Operand::M && in.b < vars) candidate_[in.b] = 0;
        if (oi.c == ir::Operand::M && in.c < vars) candidate_[in.c] = 0;
      }
    }
  }

  // Live: read later before it is written, or observed after the evaluation. A variable live at the very
  // start holds its value from point to point, so what the end leaves in it is observed as well.
  void liveness() {
    BlockSets use(blocks, vars), def(blocks, vars);
    std::vector<uint8_t> ends(blocks, 0);
    for (uint32_t k = 0; k < blocks; ++k) {
      const ir::Block& blk = body.blocks[k];
      for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
        const ir::Inst& in = body.insts[i];
        if (isLoad(in) && candidate_[in.a] && !has(def.at(k), in.a)) add(use.at(k), in.a);
        if (isStore(in) && candidate_[in.a]) add(def.at(k), in.a);
        if (static_cast<AOp>(in.op) == AOp::Ret) ends[k] = 1;
      }
    }
    std::vector<uint64_t> observed(in_.words, 0);
    for (uint32_t v = 0; v < vars; ++v)
      if (candidate_[v] && output_[v]) add(observed.data(), v);
    for (;;) {
      for (uint32_t k = 0; k < blocks; ++k)
        if (ends[k])
          for (size_t w = 0; w < in_.words; ++w) out_.at(k)[w] |= observed[w];
      for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t k = blocks; k-- > 0;) {
          for (size_t w = 0; w < in_.words; ++w) {
            const uint64_t live = use.at(k)[w] | (out_.at(k)[w] & ~def.at(k)[w]);
            if (live == in_.at(k)[w]) continue;
            in_.at(k)[w] = live, changed = true;
          }
          for (uint32_t p : body.blocks[k].pred)
            if (p != kNone32)
              for (size_t w = 0; w < in_.words; ++w) {
                const uint64_t more = in_.at(k)[w] & ~out_.at(p)[w];
                if (more != 0) out_.at(p)[w] |= more, changed = true;
              }
        }
      }
      bool grown = false;
      for (size_t w = 0; w < in_.words; ++w) {
        const uint64_t more = in_.at(0)[w] & ~observed[w];
        if (more != 0) observed[w] |= more, grown = true;
      }
      if (!grown) break;
    }
  }

  // A variable assigned in a loop and live at its head would need a phi with the back edge: it stays.
  void loops() {
    for (uint32_t k = 0; k < blocks; ++k)
      for (uint32_t p : body.blocks[k].pred) {
        if (p == kNone32 || p < k) continue;
        for (uint32_t i = body.blocks[k].first; i < body.blocks[p].first + body.blocks[p].count; ++i) {
          const ir::Inst& in = body.insts[i];
          if (isStore(in) && candidate_[in.a] && has(in_.at(k), in.a)) candidate_[in.a] = 0;
        }
      }
    for (uint32_t k = 0; k < blocks; ++k)
      for (uint32_t v = 0; v < vars; ++v)
        if (!candidate_[v]) {
          in_.at(k)[v >> 6] &= ~(uint64_t(1) << (v & 63));
          out_.at(k)[v >> 6] &= ~(uint64_t(1) << (v & 63));
        }
  }

  AmirModule rebuild() {
    AmirModule out = m;
    out.body = {};
    out.consts.clear();
    // The cells that stay: the others' numbers close up.
    std::vector<uint32_t> number(vars, kNone32);
    out.memory.clear();
    uint32_t cells = 0;
    for (uint32_t v = 0; v < vars; ++v) {
      if (candidate_[v] && !output_[v] && !has(in_.at(0), v)) continue;
      number[v] = static_cast<uint32_t>(out.memory.size());
      out.memory.push_back(m.memory[v]);
      out.memory.back().first = cells;
      cells += m.memory[v].count;
    }
    for (AmirModule::OutputVar& o : out.outputs)
      if (o.memory < vars) o.memory = number[o.memory];

    out.body.insts.reserve(n);
    out.body.origin.reserve(n);
    out.body.blocks.reserve(blocks);
    AmirBuilder b(out, true, FpModel::Exact, n);
    std::vector<uint32_t> remap(size_t(n) + 1, kNone32), current(vars, kNone32);
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> leaves(blocks);   // per block: the live variables' values at its end
    auto valueOf = [&](uint32_t block, uint32_t v) {
      const auto& list = leaves[block];
      auto it = std::ranges::lower_bound(list, v, {}, &std::pair<uint32_t, uint32_t>::first);
      return it != list.end() && it->first == v ? it->second : b.zero();   // (not reached from the start: an unreachable block)
    };
    for (uint32_t k = 0; k < blocks; ++k) {
      const ir::Block& blk = body.blocks[k];
      if (k != 0) b.startBlock(blk.pred[0], blk.pred[1]);
      bool entered = false;
      auto enter = [&](uint32_t origin) {   // after the block's own phis: a phi per variable that differs between the predecessors
        entered = true;
        each(in_.at(k), in_.words, [&](uint32_t v) {
          const Type type = m.memory[v].type;
          if (k == 0) {
            current[v] = b.effect(AOp::Load, number[v], kNone32, kNone32, origin);
            b.inst(current[v]).type = type;
            return;
          }
          uint32_t from[2], count = 0;
          for (int side = 0; side < 2; ++side)
            if (blk.pred[side] != kNone32 && blk.pred[side] < k) from[count++] = valueOf(blk.pred[side], v);   // nothing in a loop changes it
          current[v] = count == 0 ? b.zero() : count == 1 || from[0] == from[1] ? from[0] : b.value(AOp::Phi, type, from[0], from[1], kNone32, origin);
        });
      };
      for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
        const ir::Inst& in = body.insts[i];
        const AOp op = static_cast<AOp>(in.op);
        const uint32_t origin = body.origin[i];
        if (i == 0) {
          remap[0] = b.zero();
          continue;
        }
        if (op != AOp::Phi && !entered) enter(origin);
        if (op == AOp::JacResist || op == AOp::JacReact) continue;
        if (isLoad(in) && candidate_[in.a]) {
          remap[i] = current[in.a];
          continue;
        }
        if (isStore(in) && candidate_[in.a]) {
          current[in.a] = remap[in.c];
          continue;
        }
        if (op == AOp::Ret) each(out_.at(k), out_.words, [&](uint32_t v) { b.effect(AOp::Store, number[v], kNone32, current[v], origin); });
        const uint32_t traits = kAmirTraits[in.op];
        const ir::OpInfo& oi = kAmirOps[in.op];
        auto operand = [&](uint32_t bit, ir::Operand kind, uint32_t v) { return traits & bit ? remap[std::min(v, n)] : kind == ir::Operand::M && v < vars ? number[v] : v; };
        const uint32_t x = operand(ir::kRefA, oi.a, in.a), y = operand(ir::kRefB, oi.b, in.b), z = operand(ir::kRefC, oi.c, in.c);
        if (op == AOp::Const) {
          remap[i] = b.constant(m.consts[in.a], in.type);
        } else if ((traits & ir::kRoot) || (in.flags & ir::kPinned)) {   // pinned: it may fail at run time, which folding would hide
          const uint32_t id = remap[i] = b.effect(op, x, y, z, origin);
          b.inst(id).type = in.type;
          b.inst(id).flags = in.flags;
        } else {
          remap[i] = b.value(op, in.type, x, y, z, origin, in.flags & ir::kTangent);
        }
      }
      each(out_.at(k), out_.words, [&](uint32_t v) { leaves[k].emplace_back(v, current[v]); });
    }
    ir::removeDeadCode(out.body, kAmirDialect);
    return out;
  }
};

}  // namespace

std::optional<AmirModule> promoteMemory(const AmirModule& m) { return Promoter(m).run(); }

}  // namespace be
}  // namespace vams
