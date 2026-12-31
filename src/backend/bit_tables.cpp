// Long computations from few bits as tables: what bits.cpp does last.
#include <algorithm>
#include <bit>
#include <cstdint>
#include <iterator>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bit_values.h"
#include "bits.h"

namespace vams::be {
namespace {

using namespace bits;

// Whether `v` is computed from numbers of at most 64 bits alone, by an operation that `compute` knows.
bool computed(LLVMValueRef v) {
  if (!LLVMIsAInstruction(v) || !widthOf(v)) return false;
  const LLVMOpcode op = LLVMGetInstructionOpcode(v);
  if (!movesBits(v) && op != LLVMAdd && op != LLVMSub && op != LLVMMul) return false;
  for (int i = 0; i < LLVMGetNumOperands(v); ++i) {
    LLVMValueRef x = LLVMGetOperand(v, static_cast<unsigned>(i));
    uint64_t c = 0;
    if (!widthOf(x) || (LLVMIsAConstant(x) && !constant(x, c))) return false;
  }
  return true;
}

// What `v` comes to. Where LLVM says "poison", any number is right.
uint64_t compute(LLVMValueRef v, const uint64_t (&x)[3]) {
  const unsigned w = widthOf(v), from = widthOf(LLVMGetOperand(v, 0));
  auto wide = [&](uint64_t a) {
    return static_cast<int64_t>(a << (64 - from)) >> (64 - from);
  };
  uint64_t r = 0;
  switch (LLVMGetInstructionOpcode(v)) {
    case LLVMAnd: r = x[0] & x[1]; break;
    case LLVMOr: r = x[0] | x[1]; break;
    case LLVMXor: r = x[0] ^ x[1]; break;
    case LLVMAdd: r = x[0] + x[1]; break;
    case LLVMSub: r = x[0] - x[1]; break;
    case LLVMMul: r = x[0] * x[1]; break;
    case LLVMShl: r = x[1] < w ? x[0] << x[1] : 0; break;
    case LLVMLShr: r = x[1] < w ? x[0] >> x[1] : 0; break;
    case LLVMAShr: r = static_cast<uint64_t>(wide(x[0]) >> std::min<uint64_t>(x[1], w - 1)); break;
    case LLVMSExt: r = static_cast<uint64_t>(wide(x[0])); break;
    case LLVMZExt:
    case LLVMTrunc: r = x[0]; break;
    case LLVMSelect: r = x[0] & 1 ? x[1] : x[2]; break;
    case LLVMICmp:
      switch (LLVMGetICmpPredicate(v)) {
        case LLVMIntEQ: r = x[0] == x[1]; break;
        case LLVMIntNE: r = x[0] != x[1]; break;
        case LLVMIntUGT: r = x[0] > x[1]; break;
        case LLVMIntUGE: r = x[0] >= x[1]; break;
        case LLVMIntULT: r = x[0] < x[1]; break;
        case LLVMIntULE: r = x[0] <= x[1]; break;
        case LLVMIntSGT: r = wide(x[0]) > wide(x[1]); break;
        case LLVMIntSGE: r = wide(x[0]) >= wide(x[1]); break;
        case LLVMIntSLT: r = wide(x[0]) < wide(x[1]); break;
        case LLVMIntSLE: r = wide(x[0]) <= wide(x[1]); break;
      }
      break;
    default: break;
  }
  return r & ones(w);
}

// Long computations from few bits (an arbiter, a decoder of an instruction, the next state of a machine): one place of a table.
class Tables {
 public:
  Tables(LLVMModuleRef mod, LLVMBuilderRef builder) : mod_(mod), b_(builder), context_(LLVMGetModuleContext(mod)) {}
  unsigned run(LLVMBasicBlockRef block);

 private:
  static constexpr unsigned kBits = 9;                 // of an index
  static constexpr unsigned kInputs = 10, kOpen = 40;  // while looking: so many values, of so many bits
  static constexpr size_t kInside = 400;
  static constexpr unsigned kLeast = 14;  // instructions that a table must save
  static constexpr size_t kRoom = 8192;   // bytes of all tables of a module: they share the cache with the state
  // Everything in the block that hangs on `inputs` alone.
  struct Cone {
    std::vector<LLVMValueRef> inputs;
    std::vector<LLVMValueRef> inside;   // in the order of the block
    std::vector<LLVMValueRef> outputs;  // those of `inside` that others read
    unsigned gain = 0, cost = 0;
  };
  static unsigned low(LLVMValueRef v) { return static_cast<unsigned>(std::countr_zero(possible(v) | 1ull << 63)); }
  static unsigned span(LLVMValueRef v) {
    const uint64_t can = possible(v);
    return can ? static_cast<unsigned>(std::bit_width(can)) - low(v) : 0;
  }
  bool grow(LLVMValueRef root, Cone& best);
  bool fill(Cone& c);
  bool replace(const Cone& c);
  void order();
  void look();
  void erase(LLVMValueRef v);

  LLVMModuleRef mod_;
  LLVMBuilderRef b_;
  LLVMContextRef context_;
  LLVMBasicBlockRef block_ = nullptr;
  std::unordered_map<LLVMValueRef, uint32_t> order_, wanted_;
  std::map<std::vector<uint64_t>, LLVMValueRef> made_;
  size_t room_ = kRoom;
};

// Looks behind `root` for few bits that much hangs on.
bool Tables::grow(LLVMValueRef root, Cone& best) {
  std::map<uint32_t, LLVMValueRef> open{{order_.at(root), root}};  // to look into, by place
  std::vector<LLVMValueRef> closed;
  std::unordered_set<LLVMValueRef> known{root};
  std::unordered_map<LLVMValueRef, unsigned> spans;
  std::vector<std::vector<LLVMValueRef>> cuts;
  unsigned bits = 0;  // of all inputs but the root
  size_t inside = 0;
  while (!open.empty() && inside < kInside) {
    LLVMValueRef v = std::prev(open.end())->second;
    open.erase(std::prev(open.end()));
    if (v != root) bits -= spans[v];
    ++inside;
    for (int i = 0; i < LLVMGetNumOperands(v); ++i) {
      LLVMValueRef x = LLVMGetOperand(v, static_cast<unsigned>(i));
      if (LLVMIsAConstant(x) || !known.insert(x).second) continue;
      bits += spans[x] = span(x);
      if (const auto it = order_.find(x); it != order_.end() && computed(x))
        open.emplace(it->second, x);
      else
        closed.push_back(x);
    }
    if (bits > kOpen || open.size() + closed.size() > kInputs) break;
    if (bits > kBits || bits == 0 || inside < kLeast) continue;
    if (cuts.size() == 3) cuts.erase(cuts.begin() + 1);
    cuts.push_back(closed);
    for (const auto& [_, x] : open) cuts.back().push_back(x);
  }
  for (std::vector<LLVMValueRef>& cut : cuts) {
    Cone c{.inputs = std::move(cut), .inside = {}, .outputs = {}};
    if (fill(c) && c.gain >= kLeast + c.cost && c.gain >= 2 * c.cost && c.gain - c.cost > best.gain - best.cost)
      best = std::move(c);
  }
  return best.gain != 0;
}

// What hangs on the inputs of `c`, and what a table for it costs and saves.
bool Tables::fill(Cone& c) {
  std::unordered_set<LLVMValueRef> in(c.inputs.begin(), c.inputs.end());
  std::map<uint32_t, LLVMValueRef> inside;
  std::vector<LLVMValueRef> todo = c.inputs;
  while (!todo.empty()) {
    LLVMValueRef v = todo.back();
    todo.pop_back();
    for (LLVMUseRef u = LLVMGetFirstUse(v); u; u = LLVMGetNextUse(u)) {
      LLVMValueRef by = LLVMGetUser(u);
      const auto it = order_.find(by);
      if (it == order_.end() || in.contains(by) || !computed(by)) continue;
      bool all = true;
      for (int i = 0; i < LLVMGetNumOperands(by) && all; ++i)
        if (LLVMValueRef x = LLVMGetOperand(by, static_cast<unsigned>(i)); !LLVMIsAConstant(x)) all = in.contains(x);
      if (!all) continue;
      in.insert(by), inside.emplace(it->second, by), todo.push_back(by);
      if (inside.size() > kInside) return false;
    }
  }
  for (const auto& [_, v] : inside) c.inside.push_back(v);
  // What the inputs hang on, and the last of it that cannot move.
  std::unordered_set<LLVMValueRef> before;
  uint32_t anchor = 0;
  todo = c.inputs;
  while (!todo.empty()) {
    LLVMValueRef v = todo.back();
    todo.pop_back();
    const auto it = order_.find(v);
    if (it == order_.end() || !before.insert(v).second) continue;
    if (!computed(v))
      anchor = std::max(anchor, it->second + 1);
    else
      for (int i = 0; i < LLVMGetNumOperands(v); ++i) todo.push_back(LLVMGetOperand(v, static_cast<unsigned>(i)));
  }
  // From the last one back: gone is what only the table and those gone would read.
  std::unordered_set<LLVMValueRef> gone;
  for (size_t i = c.inside.size(); i-- > 0;) {
    LLVMValueRef v = c.inside[i];
    bool read = false, stays = false;
    for (LLVMUseRef u = LLVMGetFirstUse(v); u; u = LLVMGetNextUse(u)) {
      LLVMValueRef by = LLVMGetUser(u);
      if (gone.contains(by)) continue;
      read = true;
      const auto it =
          order_.find(by);  // (a computation can stand behind the table, if nothing that cannot move wants it before)
      stays |=
          in.contains(by) ||
          (it != order_.end() && (computed(by) ? before.contains(by) || wanted_.at(by) < anchor : it->second < anchor));
    }
    if (stays) continue;  // (read before the table can be there, or by one that stays for that reason)
    const LLVMOpcode op = LLVMGetInstructionOpcode(v);
    gone.insert(v);
    c.gain += op != LLVMZExt && op != LLVMTrunc;
    if (read) c.outputs.push_back(v);
  }
  c.cost = 2 * static_cast<unsigned>(c.inputs.size()) + 3 +
           (c.outputs.size() > 1 ? 2 * static_cast<unsigned>(c.outputs.size()) : 0);
  unsigned bits = 0;
  for (LLVMValueRef v : c.inputs) bits += span(v);
  c.cost += (1u << bits) / 128;  // the room in the cache
  return !c.outputs.empty() && c.outputs.size() <= 16;
}

// The places of the block, and for each value the first instruction that cannot move and hangs on it.
void Tables::look() {
  order_.clear(), wanted_.clear();
  std::vector<LLVMValueRef> all;
  for (LLVMValueRef v = LLVMGetFirstInstruction(block_); v; v = LLVMGetNextInstruction(v))
    order_.emplace(v, static_cast<uint32_t>(all.size())), all.push_back(v);
  for (size_t i = all.size(); i-- > 0;) {
    auto first = static_cast<uint32_t>(all.size());
    for (LLVMUseRef u = LLVMGetFirstUse(all[i]); u; u = LLVMGetNextUse(u)) {
      LLVMValueRef by = LLVMGetUser(u);
      if (const auto it = order_.find(by); it != order_.end() && it->second > i)
        first = std::min(first, computed(by) ? wanted_.at(by) : it->second);
    }
    wanted_.emplace(all[i], first);
  }
}

// Every computation right before the first one that needs it; what cannot move keeps its order. Then the places anew.
void Tables::order() {
  std::vector<LLVMValueRef> old, now;
  std::unordered_set<LLVMValueRef> done;
  for (LLVMValueRef v = LLVMGetFirstInstruction(block_); v; v = LLVMGetNextInstruction(v)) old.push_back(v);
  auto need = [&](LLVMValueRef root) {
    std::vector<std::pair<LLVMValueRef, int>> todo{{root, 0}};
    while (!todo.empty()) {
      auto& [v, i] = todo.back();
      if (i == LLVMGetNumOperands(v)) {
        if (done.insert(v).second) now.push_back(v);
        todo.pop_back();
        continue;
      }
      LLVMValueRef x = LLVMGetOperand(v, static_cast<unsigned>(i++));
      if (LLVMIsAInstruction(x) && LLVMGetInstructionParent(x) == block_ && !done.contains(x) && !LLVMIsAPHINode(v))
        todo.emplace_back(x, 0);
    }
  };
  for (LLVMValueRef v : old)
    if (LLVMIsATerminatorInst(v)) {
      for (LLVMValueRef x : old)
        if (x != v && !done.contains(x)) need(x);
      need(v);
    } else if (!computed(v)) {
      need(v);
    }
  LLVMBasicBlockRef block = block_;
  for (LLVMValueRef v : now)
    if (!LLVMIsAPHINode(v)) LLVMInstructionRemoveFromParent(v);
  LLVMPositionBuilderAtEnd(b_, block);
  for (LLVMValueRef v : now)
    if (!LLVMIsAPHINode(v)) LLVMInsertIntoBuilder(b_, v);
  look();
}

bool Tables::replace(const Cone& c) {
  std::vector<LLVMValueRef> inputs = c.inputs;
  std::erase_if(inputs, [](LLVMValueRef v) { return span(v) == 0; });
  std::ranges::sort(inputs, {}, [&](LLVMValueRef v) {
    return std::tuple(widthOf(v), span(v), order_.contains(v) ? order_.at(v) : 0);
  });
  unsigned bits = 0;
  for (LLVMValueRef v : inputs) bits += span(v);
  // The rows: the outputs one above the other.
  std::unordered_map<LLVMValueRef, size_t> slot;
  std::vector<uint64_t> values(c.inputs.size() + c.inside.size());
  for (LLVMValueRef v : c.inputs) slot.emplace(v, slot.size());
  struct Step {
    LLVMValueRef v;
    size_t to;
    int count;
    size_t from[3];  // or kNone, a constant
    uint64_t fixed[3];
  };
  constexpr size_t kNone = ~size_t{0};
  std::vector<Step> steps;
  for (LLVMValueRef v : c.inside) {
    Step s{v, slot.size(), LLVMGetNumOperands(v), {}, {}};
    for (int k = 0; k < s.count; ++k) {
      LLVMValueRef x = LLVMGetOperand(v, static_cast<unsigned>(k));
      s.from[k] = constant(x, s.fixed[k]) ? kNone : slot.at(x);
    }
    slot.emplace(v, s.to), steps.push_back(s);
  }
  std::vector<uint64_t> rows(size_t{1} << bits);
  std::vector<uint64_t> results(rows.size() * c.outputs.size()), any(c.outputs.size());
  for (size_t row = 0; row < rows.size(); ++row) {
    unsigned at = 0;
    for (LLVMValueRef v : c.inputs) values[slot[v]] = 0;
    for (LLVMValueRef v : inputs) values[slot[v]] = (row >> at & ones(span(v))) << low(v), at += span(v);
    for (const Step& s : steps) {
      uint64_t x[3] = {};
      for (int k = 0; k < s.count; ++k) x[k] = s.from[k] == kNone ? s.fixed[k] : values[s.from[k]];
      values[s.to] = compute(s.v, x);
    }
    for (size_t i = 0; i < c.outputs.size(); ++i)
      any[i] |= results[row * c.outputs.size() + i] = values[slot[c.outputs[i]]];
  }
  unsigned wide = 0;  // the outputs one above the other, each as wide as it comes to be
  for (size_t i = 0; i < c.outputs.size(); ++i) {
    if (wide < 64)
      for (size_t row = 0; row < rows.size(); ++row) rows[row] |= results[row * c.outputs.size() + i] << wide;
    wide += static_cast<unsigned>(std::bit_width(any[i]));
  }
  if (wide > 64) return false;
  const unsigned e = std::max(8u, std::bit_ceil(wide));
  LLVMTypeRef element = LLVMIntTypeInContext(context_, e), array = LLVMArrayType2(element, rows.size()),
              i64 = LLVMInt64TypeInContext(context_);
  std::vector<uint64_t> key = rows;
  key.push_back(e);
  LLVMValueRef& g = made_[key];
  if (!g) {
    if (rows.size() * e / 8 > room_) {
      made_.erase(key);
      return false;
    }
    room_ -= rows.size() * e / 8;
    std::vector<LLVMValueRef> init;
    for (const uint64_t r : rows) init.push_back(LLVMConstInt(element, r, 0));
    g = LLVMAddGlobal(mod_, array, "vamsc.table");
    LLVMSetInitializer(g, LLVMConstArray2(element, init.data(), init.size()));
    LLVMSetGlobalConstant(g, 1);
    LLVMSetLinkage(g, LLVMPrivateLinkage);
    LLVMSetUnnamedAddress(g, LLVMGlobalUnnamedAddr);
  }
  // The index.
  LLVMPositionBuilderBefore(b_, LLVMGetBasicBlockTerminator(block_));  // (`order` puts it where it is needed)
  LLVMValueRef index = nullptr;
  unsigned at = 0;
  for (LLVMValueRef v : inputs) {
    LLVMValueRef x = mayBePoison(v) ? LLVMBuildFreeze(b_, v, "") : v;
    if (low(v)) x = LLVMBuildLShr(b_, x, LLVMConstInt(LLVMTypeOf(v), low(v), 0), "");
    x = widthOf(v) == 64 ? x : LLVMBuildZExt(b_, x, i64, "");
    if (at) x = LLVMBuildShl(b_, x, LLVMConstInt(i64, at, 0), "");
    index = index ? LLVMBuildOr(b_, index, x, "") : x;
    at += span(v);
  }
  LLVMValueRef place[] = {LLVMConstInt(i64, 0, 0), index};
  LLVMValueRef all = LLVMBuildLoad2(b_, element, LLVMBuildInBoundsGEP2(b_, array, g, place, 2, ""), "");
  unsigned up = 0;
  std::vector<LLVMValueRef> parts;
  for (size_t i = 0; i < c.outputs.size(); ++i) {
    LLVMTypeRef t = LLVMTypeOf(c.outputs[i]);
    const unsigned w = LLVMGetIntTypeWidth(t), its = static_cast<unsigned>(std::bit_width(any[i]));
    if (its == 0) {
      parts.push_back(LLVMConstInt(t, 0, 0));
      continue;
    }
    LLVMValueRef r = up ? LLVMBuildLShr(b_, all, LLVMConstInt(element, up, 0), "") : all;
    if (w > e) r = LLVMBuildZExt(b_, r, t, "");
    if (w < e) r = LLVMBuildTrunc(b_, r, t, "");
    if (up + its < wide && its < w) r = LLVMBuildAnd(b_, r, LLVMConstInt(t, ones(its), 0), "");
    parts.push_back(r), up += its;
  }
  for (size_t i = 0; i < parts.size(); ++i) LLVMReplaceAllUsesWith(c.outputs[i], parts[i]);
  for (LLVMValueRef v : c.outputs) erase(v);
  order();
  return true;
}

// `v`, which nobody reads, and what is only there for it.
void Tables::erase(LLVMValueRef v) {
  std::vector<LLVMValueRef> todo{v};
  while (!todo.empty()) {
    v = todo.back();
    todo.pop_back();
    if (!order_.contains(v) || LLVMGetFirstUse(v) || !computed(v)) continue;
    std::vector<LLVMValueRef> operands;
    for (int i = 0; i < LLVMGetNumOperands(v); ++i) operands.push_back(LLVMGetOperand(v, static_cast<unsigned>(i)));
    order_.erase(v);
    LLVMInstructionEraseFromParent(v);
    for (LLVMValueRef x : operands)
      if (std::ranges::find(todo, x) == todo.end()) todo.push_back(x);
  }
}

unsigned Tables::run(LLVMBasicBlockRef block) {
  block_ = block;
  std::vector<LLVMValueRef> all;
  for (LLVMValueRef v = LLVMGetFirstInstruction(block); v; v = LLVMGetNextInstruction(v)) all.push_back(v);
  if (all.size() < kLeast) return 0;
  look();
  unsigned saved = 0;
  for (const unsigned least : {40u, kLeast})  // the large ones first: a small one inside would hide them
    for (size_t i = all.size(); i-- > 0;) {
      LLVMValueRef v = all[i];
      if (!order_.contains(v) || !LLVMGetFirstUse(v) || !computed(v) || LLVMGetInstructionOpcode(v) == LLVMZExt ||
          LLVMGetInstructionOpcode(v) == LLVMTrunc)
        continue;
      Cone c;
      if (!grow(v, c)) continue;
      if (c.gain - c.cost < least) continue;
      if (replace(c)) saved += c.gain - c.cost;
    }
  return saved;
}

}  // namespace

unsigned foldTables(LLVMModuleRef mod, LLVMBuilderRef b) {
  Tables tables(mod, b);
  unsigned saved = 0;
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f))
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(f); block; block = LLVMGetNextBasicBlock(block))
      saved += tables.run(block);
  return saved;
}

}  // namespace vams::be
