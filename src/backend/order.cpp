// The order of the instructions of a compact model's kernel, after LLVM's passes and before its code
// generation (llvm_compile.cpp). Why: such a kernel waits for results, not for instructions. LLVM keeps
// the order of the source and schedules inside a block between two calls; what could run in parallel
// stands further apart than the processor looks ahead (docs/notes/order.md, with the measurements).
//
// What it does. Whatever has no effect may stand in any block that dominates its uses and is dominated by its
// operands: it moves up over a branch, or down to where it is needed. The blocks are filled one after the
// other, each with what cannot wait any longer, and with what may as well stand here (schedule): first what
// has the longest way to the end, in latencies of the CPU. Three rules, all of them about the machine:
//   * Up over a branch only what is certain to be needed, if every branch that has weights goes where they
//     say. A branch without weights hangs on the bias: work moved up from its arm would be wasted in half
//     of the cases (measured: it loses more than it gains).
//   * Nothing is put in front of something more urgent that stands behind a later branch. The block ends
//     instead, with instructions that still wait for operands, as far as the processor looks ahead (window).
//   * When more numbers are alive than there are registers, first what lets most of them die.
// A batch keeps the order of the source where ours would move many more numbers to the stack and back (stackMoves): its
// numbers are whole vectors. tests/bench/ir/mosp60.va with 16 registers: 260 ns per instance, 390 in our order; one instance
// at a time gains by the order there as elsewhere.
// Every branch stays, and nothing is computed differently: the results are the same bits.
//
// Rules of what may move (classify):
//   * Free: arithmetic, comparisons, shuffles, addresses; calls that touch no memory, return and do not
//     throw; loads from memory that nothing in the function can write (an argument that is noalias and
//     readonly, a constant). Not integer division (it traps).
//   * A free instruction never moves above its own block when that could be undefined there: a load whose
//     place is not known to be readable whatever way is taken (readable), a load with metadata, a call with
//     noundef arguments or result. The flags nsw, exact, inbounds and the fast-math flags give poison at
//     worst, and nobody reads the value on the ways that did not compute it before: they stay as they are.
//   * Everything else stays in its block and keeps its order to what it could clash with (memoryOrder): two
//     accesses are apart when their arrays are (noalias arguments, locals, globals) or their constant
//     offsets are. A call with effects is apart from nothing that touches memory.
//   * Phis, allocas and terminators stay where they are. Nothing goes into a loop or out of one.
//
// LLVM's C API only, as everywhere: dominators, loops and the memory rules are our own, so any LLVM
// since 18 does. The time is n log n: every step is a pass over the instructions or a tree of them.
#include "order.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <queue>
#include <span>
#include <unordered_map>

#include "llvm_unit.h"

namespace vams::be {
namespace {

// A map from LLVM's pointers to numbers, filled once.
class Numbers {
 public:
  explicit Numbers(size_t n) {
    size_t size = 16;
    while (size < n * 2) size *= 2;
    slot_.assign(size, {nullptr, kNone32});
  }
  void add(const void* p, uint32_t v) {
    size_t i = at(p);
    while (slot_[i].first) i = (i + 1) & (slot_.size() - 1);
    slot_[i] = {p, v};
  }
  uint32_t of(const void* p) const {
    for (size_t i = at(p);; i = (i + 1) & (slot_.size() - 1)) {
      if (slot_[i].first == p) return slot_[i].second;
      if (!slot_[i].first) return kNone32;
    }
  }

 private:
  size_t at(const void* p) const {
    return (reinterpret_cast<uintptr_t>(p) >> 4) * 0x9E3779B97F4A7C15ull >> 20 & (slot_.size() - 1);
  }
  std::vector<std::pair<const void*, uint32_t>> slot_;
};

// Lists of numbers, one per key, in one array.
struct Lists {
  std::vector<uint32_t> first, item;
  template <class Each>  // each(add): calls add(key, value), the same both times
  void build(size_t keys, const Each& each) {
    first.assign(keys + 1, 0);
    each([&](uint32_t k, uint32_t) { ++first[k + 1]; });
    for (size_t k = 0; k < keys; ++k) first[k + 1] += first[k];
    item.resize(first[keys]);
    std::vector<uint32_t> next(first.begin(), first.end() - 1);
    each([&](uint32_t k, uint32_t v) { item[next[k]++] = v; });
  }
  std::span<const uint32_t> of(uint32_t k) const { return {item.data() + first[k], item.data() + first[k + 1]}; }
};

// Dominators of a graph whose nodes are numbered so that every node but 0 has a predecessor before it
// (Cooper, Harvey, Kennedy). kNone32: not reached.
std::vector<uint32_t> dominators(size_t n, const Lists& pred) {
  std::vector<uint32_t> idom(n, kNone32);
  if (n == 0) return idom;
  idom[0] = 0;
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t b = 1; b < n; ++b) {
      uint32_t d = kNone32;
      for (uint32_t p : pred.of(b)) {
        if (idom[p] == kNone32) continue;
        if (d == kNone32) {
          d = p;
          continue;
        }
        for (uint32_t q = p; d != q;) {
          while (q > d) q = idom[q];
          while (d > q) d = idom[d];
        }
      }
      if (idom[b] != d) idom[b] = d, changed = true;
    }
  }
  return idom;
}

// The largest key of a range of places, and the first place that has it.
class Best {
 public:
  static constexpr int64_t kOff = INT64_MIN;
  explicit Best(size_t n = 0) {
    while (size_ < n) size_ *= 2;
    key_.assign(2 * size_, kOff);
  }
  void set(uint32_t i, int64_t key) {
    size_t k = i + size_;
    key_[k] = key;
    while (k > 1) {
      k /= 2;
      const int64_t m = std::max(key_[2 * k], key_[2 * k + 1]);
      if (key_[k] == m) break;
      key_[k] = m;
    }
  }
  bool has(uint32_t i) const { return key_[i + size_] != kOff; }
  std::pair<int64_t, uint32_t> top(uint32_t lo, uint32_t hi) const {  // of [lo, hi)
    int64_t best = kOff;
    size_t node = 0;
    std::array<size_t, 64> right;
    size_t rights = 0;
    size_t l = lo + size_, r = hi + size_;
    auto look = [&](size_t k) {
      if (key_[k] > best) best = key_[k], node = k;
    };
    for (; l < r; l /= 2, r /= 2) {
      if (l & 1) look(l++);
      if (r & 1) right[rights++] = --r;
    }
    while (rights > 0) look(right[--rights]);
    if (best == kOff) return {kOff, kNone32};
    while (node < size_) node = key_[2 * node] == best ? 2 * node : 2 * node + 1;
    return {best, static_cast<uint32_t>(node - size_)};
  }

 private:
  size_t size_ = 1;
  std::vector<int64_t> key_;
};

enum class Kind : uint8_t { Pinned, Free, Local };

// A block this long is set-up code, which runs once: a kernel's longest have 700. LLVM's instruction selection takes
// time in the square of such a block when its loads stand between its stores (BSIM-BULK's parameters: 1 s became 7).
constexpr uint32_t kLongBlock = 3000;

class Order {
 public:
  Order(LLVMValueRef f, LLVMTargetDataRef td, const Machine& machine, const OrderOptions& options)
      : f_(f), td_(td), m_(machine), o_(options) {}

  // Whether anything moved.
  bool run(OrderStats* stats) {
    if (!read()) return false;
    for (uint32_t b = 0; b < blocks_.size(); ++b)
      if (first_[b + 1] - first_[b] > kLongBlock) return false;
    if (!graph()) return false;
    classify();
    tour();
    if (items_ < 16) return false;
    edges();
    heights();
    places();
    if (!schedule()) return false;
    if (lanes() && stackMoves(true) > stackMoves(false) + n_ / 4) return false;
    if (stats) {
      stats->items += items_, stats->blocks += way_.size();
      for (uint32_t i = 0; i < n_; ++i)
        if (item_[i] && placed_[i] != in_[block_[i]]) (placed_[i] < in_[block_[i]] ? stats->up : stats->down)++;
    }
    apply();
    if (stats) stats->reloads += reloads_;
    return true;
  }
  // What the verifier of LLVM does not see: a pair whose order counts still has it.
  std::string check() const {
    Numbers where(n_ + reloads_);
    uint32_t k = 0;
    for (LLVMBasicBlockRef b : blocks_)
      for (LLVMValueRef i = LLVMGetFirstInstruction(b); i; i = LLVMGetNextInstruction(i)) where.add(i, k++);
    for (uint32_t i = 0; i < n_; ++i) {
      if (!ins_[i]) continue;  // a load whose uses all have one of their own
      if (where.of(ins_[i]) == kNone32) return "an instruction is gone";
      if (kind_[i] != Kind::Free && LLVMGetInstructionParent(ins_[i]) != blocks_[block_[i]])
        return "an instruction with an effect left its block";
      if (kind_[i] == Kind::Free && fixedAbove_[i] && item_[i] && !dominates(block_[i], way_[placed_[i]]))
        return "an instruction moved up that must not";
      for (uint32_t s : memory_.of(i))
        if (where.of(ins_[i]) > where.of(ins_[s])) return "two accesses to memory changed places";
    }
    return {};
  }

 private:
  // --- the function in numbers: blocks in reverse postorder, instructions block by block ---------
  bool read() {
    std::vector<LLVMBasicBlockRef> all;
    size_t count = 0;
    for (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(f_); b; b = LLVMGetNextBasicBlock(b)) {
      all.push_back(b);
      for (LLVMValueRef i = LLVMGetFirstInstruction(b); i; i = LLVMGetNextInstruction(i)) ++count;
    }
    if (count < 32) return false;
    Numbers raw(all.size());
    for (uint32_t b = 0; b < all.size(); ++b) raw.add(all[b], b);
    std::vector<uint8_t> seen(all.size(), 0);
    std::vector<std::pair<uint32_t, unsigned>> stack{{0, 0}};
    std::vector<uint32_t> post;
    seen[0] = 1;
    while (!stack.empty()) {
      auto& [b, k] = stack.back();
      LLVMValueRef t = LLVMGetBasicBlockTerminator(all[b]);
      if (!t) return false;
      if (k < LLVMGetNumSuccessors(t)) {
        const uint32_t s = raw.of(LLVMGetSuccessor(t, k++));
        if (!seen[s]) seen[s] = 1, stack.push_back({s, 0});
      } else {
        post.push_back(b);
        stack.pop_back();
      }
    }
    if (post.size() != all.size()) return false;  // LLVM's passes leave no unreachable block
    for (size_t k = post.size(); k-- > 0;) blocks_.push_back(all[post[k]]);
    Numbers number(blocks_.size());
    for (uint32_t b = 0; b < blocks_.size(); ++b) number.add(blocks_[b], b);

    ins_.reserve(count), op_.reserve(count), block_.reserve(count);
    for (uint32_t b = 0; b < blocks_.size(); ++b) {
      first_.push_back(static_cast<uint32_t>(ins_.size()));
      for (LLVMValueRef i = LLVMGetFirstInstruction(blocks_[b]); i; i = LLVMGetNextInstruction(i))
        ins_.push_back(i), op_.push_back(LLVMGetInstructionOpcode(i)), block_.push_back(b);
    }
    n_ = static_cast<uint32_t>(ins_.size());
    first_.push_back(n_);
    Numbers id(n_);
    for (uint32_t i = 0; i < n_; ++i) id.add(ins_[i], i);
    useFirst_.reserve(n_ + 1);
    for (uint32_t i = 0; i < n_; ++i) {
      useFirst_.push_back(static_cast<uint32_t>(uses_.size()));
      switch (op_[i]) {
        case LLVMInvoke:
        case LLVMCallBr:
        case LLVMIndirectBr:
        case LLVMResume:
        case LLVMLandingPad:
        case LLVMCleanupRet:
        case LLVMCatchRet:
        case LLVMCatchPad:
        case LLVMCleanupPad:
        case LLVMCatchSwitch: return false;
        case LLVMPHI:
          for (unsigned k = 0, e = LLVMCountIncoming(ins_[i]); k < e; ++k)
            if (LLVMValueRef v = LLVMGetIncomingValue(ins_[i], k); LLVMIsAInstruction(v))
              uses_.push_back({id.of(v), number.of(LLVMGetIncomingBlock(ins_[i], k))});
          continue;
        case LLVMCall:
          if (LLVMGetTailCallKind(ins_[i]) == LLVMTailCallKindMustTail) return false;
          break;
        default: break;
      }
      for (int k = 0, e = LLVMGetNumOperands(ins_[i]); k < e; ++k) {
        LLVMValueRef v = LLVMGetOperand(ins_[i], static_cast<unsigned>(k));
        if (!v || !LLVMIsAInstruction(v)) continue;
        const uint32_t o = id.of(v);
        bool twice = false;
        for (size_t u = useFirst_[i]; u < uses_.size() && u < useFirst_[i] + 8; ++u) twice |= uses_[u].def == o;
        if (!twice) uses_.push_back({o, block_[i]});
      }
    }
    useFirst_.push_back(static_cast<uint32_t>(uses_.size()));
    return true;
  }

  // Dominators, what is on every way, and the loops.
  bool graph() {
    const uint32_t nb = static_cast<uint32_t>(blocks_.size());
    Numbers number(nb);
    for (uint32_t b = 0; b < nb; ++b) number.add(blocks_[b], b);
    auto each = [&](const auto& add) {
      for (uint32_t b = 0; b < nb; ++b) {
        LLVMValueRef t = ins_[first_[b + 1] - 1];
        for (unsigned k = 0, e = LLVMGetNumSuccessors(t); k < e; ++k) add(b, number.of(LLVMGetSuccessor(t, k)));
      }
    };
    succ_.build(nb, each);
    pred_.build(nb, [&](const auto& add) { each([&](uint32_t b, uint32_t s) { add(s, b); }); });
    idom_ = dominators(nb, pred_);
    depth_.assign(nb, 0), jump_.assign(nb, 0), in_.assign(nb, 0), out_.assign(nb, 0);
    kids_.build(nb, [&](const auto& add) {
      for (uint32_t b = 1; b < nb; ++b) add(idom_[b], b);
    });
    for (uint32_t b = 1; b < nb; ++b) {
      const uint32_t p = idom_[b];
      depth_[b] = depth_[p] + 1;
      jump_[b] = depth_[p] - depth_[jump_[p]] == depth_[jump_[p]] - depth_[jump_[jump_[p]]] ? jump_[jump_[p]] : p;
    }
    std::vector<uint32_t> size(nb, 1);
    for (uint32_t b = nb; b-- > 1;) size[idom_[b]] += size[b];
    for (uint32_t b = 0; b < nb; ++b) {
      out_[b] = in_[b] + size[b];
      uint32_t at = in_[b] + 1;
      for (uint32_t k : kids_.of(b)) in_[k] = at, at += size[k];
    }
    if (!fromEnd(succ_, pred_, ipdom_)) return false;  // a loop without an end
    always_.assign(nb, 0);
    for (uint32_t b = 0; b != kNone32; b = ipdom_[b]) always_[b] = 1;
    // Loops: the header of the innermost one a block is in. Outer headers come first.
    loop_.assign(nb, kNone32);
    for (uint32_t h = 0; h < nb; ++h) {
      std::vector<uint32_t> body;
      for (uint32_t u : pred_.of(h)) {
        if (u < h) continue;
        if (!dominates(h, u)) return false;  // a cycle that can be entered past its header: none of the models has one
        body.push_back(u);
      }
      if (body.empty()) continue;
      looped_ = true, loop_[h] = h;
      for (uint32_t at = 0; at < body.size(); ++at) {
        if (loop_[body[at]] == h) continue;
        loop_[body[at]] = h;
        for (uint32_t u : pred_.of(body[at])) body.push_back(u);
      }
    }
    return true;
  }
  // The nearest block on every way from a block to the end (kNone32: the end itself). `range`: numbers that say
  // which blocks are on every way: b is for a if a's first number is in b's range.
  static bool fromEnd(const Lists& succ, const Lists& pred, std::vector<uint32_t>& ipdom,
                      std::vector<std::pair<uint32_t, uint32_t>>* range = nullptr) {
    const uint32_t nb = static_cast<uint32_t>(succ.first.size()) - 1;
    // Node 0 is the end of the function; the blocks after it, in postorder of the graph turned round.
    std::vector<uint32_t> post{kNone32}, at(nb, kNone32), order;
    std::vector<std::pair<uint32_t, uint32_t>> stack;
    std::vector<uint8_t> seen(nb, 0);
    for (uint32_t r = nb; r-- > 0;) {
      if (!succ.of(r).empty() || seen[r]) continue;
      seen[r] = 1, stack.push_back({r, 0});
      while (!stack.empty()) {
        auto& [b, k] = stack.back();
        const auto ps = pred.of(b);
        if (k < ps.size()) {
          const uint32_t p = ps[k++];
          if (!seen[p]) seen[p] = 1, stack.push_back({p, 0});
        } else {
          order.push_back(b), stack.pop_back();
        }
      }
    }
    if (order.size() != nb) return false;
    for (size_t k = nb; k-- > 0;) at[order[k]] = static_cast<uint32_t>(post.size()), post.push_back(order[k]);
    Lists turned;
    turned.build(nb + 1, [&](const auto& add) {
      for (uint32_t b = 0; b < nb; ++b) {
        if (succ.of(b).empty()) add(at[b], 0);
        for (uint32_t s : succ.of(b)) add(at[b], at[s]);
      }
    });
    const std::vector<uint32_t> d = dominators(nb + 1, turned);
    ipdom.assign(nb, kNone32);
    for (uint32_t b = 0; b < nb; ++b) ipdom[b] = post[d[at[b]]];
    if (!range) return true;
    std::vector<uint32_t> size(nb + 1, 1), in(nb + 1, 0), next(nb + 1, 1);
    for (uint32_t k = nb + 1; k-- > 1;) size[d[k]] += size[k];
    for (uint32_t k = 1; k <= nb; ++k) in[k] = next[d[k]], next[d[k]] += size[k], next[k] = in[k] + 1;
    range->resize(nb);
    for (uint32_t b = 0; b < nb; ++b) (*range)[b] = {in[at[b]], in[at[b]] + size[at[b]]};
    return true;
  }
  bool dominates(uint32_t a, uint32_t b) const { return in_[a] <= in_[b] && in_[b] < out_[a]; }
  uint32_t common(uint32_t a, uint32_t b) const {
    while (a != b) {
      if (depth_[a] < depth_[b]) std::swap(a, b);
      if (depth_[a] > depth_[b])
        a = depth_[jump_[a]] >= depth_[b] ? jump_[a] : idom_[a];
      else if (jump_[a] != jump_[b])
        a = jump_[a], b = jump_[b];
      else
        a = idom_[a], b = idom_[b];
    }
    return a;
  }

  // --- what an instruction is ----------------------------------------------------------------------
  struct Place {  // an address: offset `at` into `base`
    LLVMValueRef base = nullptr;
    int64_t at = 0;
    bool known = true;  // the offset
  };
  Place placeOf(LLVMValueRef p) const {
    Place r;
    for (int steps = 0; steps < 64; ++steps) {
      const bool inst = LLVMIsAInstruction(p) != nullptr, expr = !inst && LLVMIsAConstantExpr(p) != nullptr;
      if (!inst && !expr) break;
      if ((inst ? LLVMGetInstructionOpcode(p) : LLVMGetConstOpcode(p)) != LLVMGetElementPtr) break;
      LLVMTypeRef ty = LLVMGetGEPSourceElementType(p);
      for (int k = 1, e = LLVMGetNumOperands(p); k < e; ++k) {
        LLVMValueRef x = LLVMGetOperand(p, static_cast<unsigned>(k));
        if (k > 1) {
          const LLVMTypeKind t = LLVMGetTypeKind(ty);
          if (t == LLVMStructTypeKind) {
            const unsigned field = static_cast<unsigned>(LLVMConstIntGetZExtValue(x));
            r.at += static_cast<int64_t>(LLVMOffsetOfElement(td_, ty, field));
            ty = LLVMStructGetTypeAtIndex(ty, field);
            continue;
          }
          if (t != LLVMArrayTypeKind && t != LLVMVectorTypeKind) return {p, 0, false};
          ty = LLVMGetElementType(ty);
        }
        if (LLVMIsAConstantInt(x))
          r.at += LLVMConstIntGetSExtValue(x) * static_cast<int64_t>(LLVMABISizeOfType(td_, ty));
        else
          r.known = false;
      }
      p = LLVMGetOperand(p, 0);
    }
    r.base = p;
    return r;
  }
  // An array of its own: nothing else in the function reaches it.
  enum class Array : uint8_t { Unknown, Own, Fixed };  // Fixed: and nobody writes it while the function runs
  struct Base {
    Array is = Array::Unknown;
    int64_t from = 0, to = 0;  // readable whatever way is taken
    bool any = false;
  };
  Base& baseOf(LLVMValueRef v) {
    auto [it, fresh] = bases_.try_emplace(v);
    Base& b = it->second;
    if (!fresh) return b;
    if (LLVMIsAArgument(v)) {
      static const unsigned noalias = kind("noalias"), readonly = kind("readonly"), readnone = kind("readnone"),
                            readable = kind("dereferenceable");
      unsigned k = 0;
      while (LLVMGetParam(f_, k) != v) ++k;
      auto attribute = [&](unsigned id) {
        return LLVMGetEnumAttributeAtIndex(f_, k + 1, id);
      };
      if (attribute(noalias)) b.is = attribute(readonly) || attribute(readnone) ? Array::Fixed : Array::Own;
      if (LLVMAttributeRef a = attribute(readable))
        b.to = static_cast<int64_t>(LLVMGetEnumAttributeValue(a)), b.any = true;
    } else if (LLVMIsAAllocaInst(v)) {
      b.is = Array::Own;
    } else if (LLVMIsAGlobalVariable(v)) {
      b.is = LLVMIsGlobalConstant(v) ? Array::Fixed : Array::Own;
      if (LLVMGetInitializer(v))
        b.to = static_cast<int64_t>(LLVMABISizeOfType(td_, LLVMGlobalGetValueType(v))), b.any = true;
    }
    return b;
  }
  static unsigned kind(std::string_view name) { return LLVMGetEnumAttributeKindForName(name.data(), name.size()); }

  struct Callee {
    bool pure = false, above = true;  // above: may be executed where it was not
    int latency = 4;
  };
  const Callee& calleeOf(LLVMValueRef call) {
    LLVMValueRef f = LLVMGetCalledValue(call);
    auto [it, fresh] = callees_.try_emplace(f);
    Callee& c = it->second;
    if (!fresh || !LLVMIsAFunction(f)) return c;
    static const unsigned memory = kind("memory"), nounwind = kind("nounwind"), willreturn = kind("willreturn"),
                          convergent = kind("convergent"), noundef = kind("noundef");
    auto has = [&](LLVMAttributeIndex at, unsigned id) {
      return LLVMGetEnumAttributeAtIndex(f, at, id);
    };
    LLVMAttributeRef touches = has(LLVMAttributeFunctionIndex, memory);
    c.pure = touches && LLVMGetEnumAttributeValue(touches) == 0 && has(LLVMAttributeFunctionIndex, nounwind) &&
             has(LLVMAttributeFunctionIndex, willreturn) && !has(LLVMAttributeFunctionIndex, convergent) &&
             LLVMGetTypeKind(LLVMGetReturnType(LLVMGlobalGetValueType(f))) != LLVMVoidTypeKind;
    for (unsigned i = 0, e = LLVMCountParams(f); i <= e; ++i) c.above = c.above && !has(i, noundef);
    size_t len = 0;
    const char* s = LLVMGetValueName2(f, &len);
    c.latency = m_.call({s, len});
    return c;
  }

  bool lanes() const {  // a kernel for a vector of instances (cfg_kernel.cpp)
    LLVMAttributeRef a = LLVMGetStringAttributeAtIndex(f_, LLVMAttributeFunctionIndex, kWholeFunction.data(),
                                                       static_cast<unsigned>(kWholeFunction.size()));
    unsigned len = 0;
    const char* text = a ? LLVMGetStringAttributeValue(a, &len) : "";
    return std::string_view(text, len) == "lanes";
  }
  static bool isReal(LLVMTypeRef t) {
    LLVMTypeKind k = LLVMGetTypeKind(t);
    if (k == LLVMVectorTypeKind) k = LLVMGetTypeKind(LLVMGetElementType(t));
    return k == LLVMDoubleTypeKind || k == LLVMFloatTypeKind;
  }

  void classify() {
    kind_.assign(n_, Kind::Pinned), latency_.assign(n_, 0), fixedAbove_.assign(n_, 0), real_.assign(n_, 0);
    static const unsigned noundef = kind("noundef");
    std::vector<uint32_t> loads;
    for (uint32_t i = 0; i < n_; ++i) {
      LLVMValueRef v = ins_[i];
      const LLVMOpcode op = op_[i];
      if (op == LLVMPHI || op == LLVMAlloca || i + 1 == first_[block_[i] + 1]) {
        real_[i] = op == LLVMPHI && isReal(LLVMTypeOf(v));
        continue;
      }
      kind_[i] = Kind::Free;
      latency_[i] = m_.latency(op);
      switch (op) {
        case LLVMLoad: {
          real_[i] = isReal(LLVMTypeOf(v));
          const Place p = placeOf(LLVMGetOperand(v, 0));
          Base& b = baseOf(p.base);
          const bool plain = !LLVMGetVolatile(v) && LLVMGetOrdering(v) == LLVMAtomicOrderingNotAtomic;
          if (plain && p.known) seen(i, p, b, LLVMTypeOf(v));
          if (!plain || b.is != Array::Fixed)
            kind_[i] = Kind::Local;
          else if (!p.known || LLVMHasMetadata(v))
            fixedAbove_[i] = 1;
          else
            loads.push_back(i);
          break;
        }
        case LLVMStore: {
          kind_[i] = Kind::Local;
          const Place p = placeOf(LLVMGetOperand(v, 1));
          if (p.known) seen(i, p, baseOf(p.base), LLVMTypeOf(LLVMGetOperand(v, 0)));
          break;
        }
        case LLVMCall: {
          const Callee& c = calleeOf(v);
          latency_[i] = c.latency;
          real_[i] = isReal(LLVMTypeOf(v));
          if (!c.pure) {
            kind_[i] = Kind::Local, latency_[i] = 1;
          } else {
            fixedAbove_[i] = !c.above;
            for (unsigned k = 0, e = LLVMGetNumArgOperands(v); k <= e && !fixedAbove_[i]; ++k)
              fixedAbove_[i] = LLVMGetCallSiteEnumAttribute(v, k, noundef) != nullptr;
          }
          break;
        }
        case LLVMAdd:
        case LLVMSub:
        case LLVMMul:
        case LLVMShl:
        case LLVMLShr:
        case LLVMAShr:
        case LLVMAnd:
        case LLVMOr:
        case LLVMXor:
        case LLVMGetElementPtr:
        case LLVMTrunc:
        case LLVMZExt:
        case LLVMSExt:
        case LLVMPtrToInt:
        case LLVMIntToPtr:
        case LLVMAddrSpaceCast:
        case LLVMICmp:
        case LLVMFCmp:
        case LLVMFPToUI:
        case LLVMFPToSI: break;
        case LLVMFNeg:
        case LLVMFAdd:
        case LLVMFSub:
        case LLVMFMul:
        case LLVMFDiv:
        case LLVMFRem:
        case LLVMUIToFP:
        case LLVMSIToFP:
        case LLVMFPTrunc:
        case LLVMFPExt:
        case LLVMBitCast:
        case LLVMSelect:
        case LLVMExtractElement:
        case LLVMInsertElement:
        case LLVMShuffleVector:
        case LLVMExtractValue:
        case LLVMInsertValue:
        case LLVMFreeze: real_[i] = isReal(LLVMTypeOf(v)); break;
        default: kind_[i] = Kind::Local;  // what traps, and what nobody thought of
      }
    }
    for (uint32_t i : loads) {
      const Place p = placeOf(LLVMGetOperand(ins_[i], 0));
      const Base& b = bases_[p.base];
      const int64_t size = static_cast<int64_t>(LLVMStoreSizeOfType(td_, LLVMTypeOf(ins_[i])));
      fixedAbove_[i] = !(b.any && p.at >= b.from && p.at + size <= b.to);
    }
  }
  // Two places of one array that every call of the function touches: what lies between them is readable
  // too. (Our run-time library's functions all return, and so do a kernel's loops.)
  void seen(uint32_t i, const Place& p, Base& b, LLVMTypeRef ty) {
    if (!always_[block_[i]] || b.is == Array::Unknown) return;
    const int64_t end = p.at + static_cast<int64_t>(LLVMStoreSizeOfType(td_, ty));
    if (!b.any)
      b.from = p.at, b.to = end, b.any = true;
    else
      b.from = std::min(b.from, p.at), b.to = std::max(b.to, end);
  }

  // --- blocks: their order, and what is sure to run ---------------------------------------------------
  // Blocks are filled in the order of the dominator tree, a block before those it dominates, among those with
  // the same parent as in the graph. So a block comes after all that lead to it, and what it dominates is one
  // stretch, [k, to_[k]).
  void tour() {
    const uint32_t nb = static_cast<uint32_t>(blocks_.size());
    way_.assign(nb, 0), to_.assign(nb, 0), up_.assign(nb, 0);
    for (uint32_t b = 0; b < nb; ++b) way_[in_[b]] = b, to_[in_[b]] = out_[b];
    for (uint32_t b = 1; b < nb; ++b) up_[b] = loop_[b] != kNone32 ? up_[idom_[b]] : in_[b];
    likely_.assign(nb, kNone32);
    for (uint32_t b = 0; b < nb; ++b)
      if (succ_.of(b).size() > 1) likely_[b] = weighed(b);
    auto taken = [&](uint32_t b, uint32_t s) {
      return likely_[b] == kNone32 || likely_[b] == s;
    };
    rare_.assign(nb, 1), rare_[0] = 0;
    for (uint32_t b = 0; b < nb; ++b)
      for (uint32_t s : succ_.of(b))
        if (!rare_[b] && taken(b, s)) rare_[s] = 0;
    // sure_[k]: the first block from where on block k is certain to be reached, if every branch that has weights
    // goes where they say.
    Lists succ, pred;
    auto each = [&](const auto& add) {
      for (uint32_t b = 0; b < nb; ++b)
        for (uint32_t s : succ_.of(b))
          if (taken(b, s)) add(b, s);
    };
    succ.build(nb, each);
    pred.build(nb, [&](const auto& add) { each([&](uint32_t b, uint32_t s) { add(s, b); }); });
    std::vector<uint32_t> after;
    std::vector<std::pair<uint32_t, uint32_t>> range;
    const bool ends = fromEnd(succ, pred, after, &range);
    sure_.assign(nb, 0);
    for (uint32_t k = 1; k < nb; ++k) {
      const uint32_t above = idom_[way_[k]];
      sure_[k] = ends && range[way_[k]].first <= range[above].first && range[above].first < range[way_[k]].second
                     ? sure_[in_[above]]
                     : k;
    }
    item_.assign(n_, 0);
    for (uint32_t i = 0; i < n_; ++i) item_[i] = kind_[i] != Kind::Pinned, items_ += item_[i];
  }
  // Where the weights of a branch say it goes (kNone32: it has none, or they are equal).
  uint32_t weighed(uint32_t b) const {
    const auto ss = succ_.of(b);
    static constexpr std::string_view kProf = "prof";
    LLVMValueRef md = LLVMGetMetadata(
        ins_[first_[b + 1] - 1],
        LLVMGetMDKindIDInContext(LLVMGetModuleContext(LLVMGetGlobalParent(f_)), kProf.data(), kProf.size()));
    if (!md) return kNone32;
    std::vector<LLVMValueRef> x(LLVMGetMDNodeNumOperands(md));
    LLVMGetMDNodeOperands(md, x.data());
    if (x.size() <= ss.size()) return kNone32;  // the name, perhaps "expected", then a number for each
    unsigned long long total = 0, most = 0;
    uint32_t best = kNone32;
    for (size_t k = 0; k < ss.size(); ++k) {
      LLVMValueRef w = x[x.size() - ss.size() + k];
      if (!w || !LLVMIsAConstantInt(w)) return kNone32;
      const unsigned long long u = LLVMConstIntGetZExtValue(w);
      total += u;
      if (u > most) best = ss[k], most = u;
    }
    return most * kOdds > total * (kOdds - 1) ? best : kNone32;
  }
  static constexpr unsigned kOdds = 10;  // one in so many goes elsewhere: still certain enough

  // --- what waits for what ---------------------------------------------------------------------------
  // Accesses of one block that must keep their order: `add(before, after)`.
  template <class Add>
  void memoryOrder(uint32_t b, const Add& add) {
    struct Cell {
      uint32_t store = kNone32;
      std::vector<uint32_t> loads;
    };
    struct KeyHash {
      size_t operator()(const std::pair<LLVMValueRef, int64_t>& k) const {
        return std::hash<const void*>()(k.first) * 31 + static_cast<size_t>(k.second) * 0x9E3779B97F4A7C15ull;
      }
    };
    std::unordered_map<std::pair<LLVMValueRef, int64_t>, Cell, KeyHash> cells;
    std::vector<uint32_t> since;  // the last access that is apart from nothing
    uint32_t wall = kNone32;
    for (uint32_t i = first_[b]; i < first_[b + 1]; ++i) {
      if (kind_[i] != Kind::Local) continue;
      LLVMValueRef v = ins_[i];
      const bool load = op_[i] == LLVMLoad, store = op_[i] == LLVMStore;
      bool apart = (load || store) && !LLVMGetVolatile(v) && LLVMGetOrdering(v) == LLVMAtomicOrderingNotAtomic;
      Place p;
      int64_t size = 0;
      if (apart) {
        p = placeOf(LLVMGetOperand(v, load ? 0 : 1));
        size = static_cast<int64_t>(LLVMStoreSizeOfType(td_, LLVMTypeOf(load ? v : LLVMGetOperand(v, 0))));
        apart = p.known && size > 0 && size <= 256 && baseOf(p.base).is != Array::Unknown;
      }
      if (!apart) {
        for (uint32_t s : since) add(s, i);
        if (since.empty() && wall != kNone32) add(wall, i);
        since.clear(), cells.clear(), wall = i;
        continue;
      }
      if (wall != kNone32) add(wall, i);
      since.push_back(i);
      for (int64_t c = p.at >> 3; c <= (p.at + size - 1) >> 3; ++c) {
        Cell& cell = cells[{p.base, c}];
        if (cell.store != kNone32) add(cell.store, i);
        if (load) {
          cell.loads.push_back(i);
        } else {
          for (uint32_t l : cell.loads) add(l, i);
          cell.loads.clear(), cell.store = i;
        }
      }
    }
  }
  void edges() {
    std::vector<std::pair<uint32_t, uint32_t>> order;
    for (uint32_t b : way_) memoryOrder(b, [&](uint32_t s, uint32_t i) { order.push_back({s, i}); });
    std::ranges::sort(order);
    order.erase(std::unique(order.begin(), order.end()), order.end());
    memory_.build(n_, [&](const auto& add) {
      for (auto [s, i] : order) add(s, i);
    });
    users_.build(n_, [&](const auto& add) {
      for (uint32_t i = 0; i < n_; ++i)
        for (uint32_t u = useFirst_[i]; u < useFirst_[i + 1]; ++u) add(uses_[u].def, i);
    });
  }
  // The longest way from the start of an instruction to the end of the function. A phi passes on what its users
  // need; what only a rare block needs is not urgent for the others.
  void heights() {
    height_.assign(n_, 0);
    for (int turn = looped_ ? 2 : 1; turn-- > 0;) {  // the second time with what the next turn of a loop needs
      for (uint32_t i = n_; i-- > 0;) {
        int64_t h = 0;
        for (uint32_t u : users_.of(i))
          if ((u > i || height_[u] > 0) && rare_[block_[u]] <= rare_[block_[i]]) h = std::max(h, height_[u]);
        for (uint32_t u : memory_.of(i)) h = std::max(h, height_[u]);
        height_[i] = h + latency_[i];
      }
    }
  }
  // The last block of a loop (kNone32: of none) that dominates b, as a place. An instruction stays in its loop.
  uint32_t within(uint32_t b, uint32_t loop) const {
    if (loop == kNone32) return up_[b];
    for (int steps = 0; steps < 64 && b != 0; ++steps, b = idom_[b])
      if (loop_[b] == loop) return in_[b];
    return 0;
  }
  // The first and the last block an instruction may stand in.
  void places() {
    earliest_.assign(n_, 0), latest_.assign(n_, 0);
    std::vector<uint32_t> last(n_, kNone32);  // the block that dominates every use
    for (const Use& u : uses_)
      if (item_[u.def]) last[u.def] = last[u.def] == kNone32 ? u.block : common(last[u.def], u.block);
    for (uint32_t i = 0; i < n_; ++i) {
      if (!item_[i]) continue;
      const uint32_t home = in_[block_[i]];
      earliest_[i] = latest_[i] = home;
      if (kind_[i] != Kind::Free) continue;
      if (last[i] != kNone32) latest_[i] = std::max(home, within(last[i], loop_[block_[i]]));
      if (fixedAbove_[i]) continue;
      earliest_[i] = sure_[home];
      if (const uint32_t header = loop_[block_[i]]; header != kNone32)
        earliest_[i] = std::max(earliest_[i], in_[header]);
      for (uint32_t u = useFirst_[i]; u < useFirst_[i + 1]; ++u)
        if (const uint32_t d = uses_[u].def; !item_[d]) earliest_[i] = std::max(earliest_[i], in_[block_[d]]);
    }
  }

  // --- the schedule --------------------------------------------------------------------------------------
  bool schedule() {
    const uint32_t len = static_cast<uint32_t>(way_.size());
    // Places in the trees: by the loop, the last block, then as in the source; the arithmetic of real numbers
    // apart. What may stand in block k are the places from start[k] to stop[k], what must are those to own[k].
    auto unit = [&](uint32_t i) {
      return real_[i] && op_[i] != LLVMLoad ? 1u : 0u;
    };
    Lists byLast, byLoop;
    byLast.build(len, [&](const auto& add) {
      for (uint32_t b : way_)
        for (uint32_t i = first_[b]; i < first_[b + 1]; ++i)
          if (item_[i]) add(latest_[i], i);
    });
    byLoop.build(len + 1, [&](const auto& add) {
      for (uint32_t k = 0; k < len; ++k) add(loop_[way_[k]] == kNone32 ? len : loop_[way_[k]], k);
    });
    using Pair = std::array<uint32_t, 2>;
    std::vector<uint32_t> spot(n_, 0), own(len, 0);
    std::array<std::vector<uint32_t>, 2> of;
    std::vector<Pair> start(len), must(len), stop(len);
    for (uint32_t z = 0; z <= len; ++z) {
      const auto blocks = byLoop.of(z);
      for (uint32_t k : blocks) {
        own[k] = static_cast<uint32_t>(byLast.of(k).size());
        for (unsigned c : {0u, 1u}) start[k][c] = static_cast<uint32_t>(of[c].size());
        for (uint32_t i : byLast.of(k)) spot[i] = static_cast<uint32_t>(of[unit(i)].size()), of[unit(i)].push_back(i);
        for (unsigned c : {0u, 1u}) must[k][c] = static_cast<uint32_t>(of[c].size());
      }
      for (uint32_t k : blocks) {
        const auto next = std::ranges::lower_bound(blocks, to_[k]);
        for (unsigned c : {0u, 1u})
          stop[k][c] = next == blocks.end() ? static_cast<uint32_t>(of[c].size()) : start[*next][c];
      }
    }
    std::array<Best, 2> urgent{Best(of[0].size()), Best(of[1].size())}, sparing{Best(of[0].size()), Best(of[1].size())},
        waiting{Best(of[0].size()), Best(of[1].size())};
    // The longest way of what comes after a block and cannot stand in it.
    std::vector<int64_t> anchored(len, 0), beyond(len, 0);
    for (uint32_t i = 0; i < n_; ++i)
      if (item_[i]) anchored[earliest_[i]] = std::max(anchored[earliest_[i]], height_[i]);
    for (uint32_t b = len; b-- > 0;)
      for (uint32_t s : succ_.of(b))
        if (s > b && rare_[s] <= rare_[b])
          beyond[in_[b]] = std::max({beyond[in_[b]], anchored[in_[s]], beyond[in_[s]]});
    std::vector<int64_t> ends(len, 0);  // the clock at the end of a block
    // Numbers alive: uses left, by what is scheduled and at the end of a block (terminators, phis, loops).
    std::vector<uint32_t> usesLeft(n_, 0), left(n_, 0);
    std::vector<int32_t> frees(n_, 0);  // operands that die with it
    Lists atEnd;
    atEnd.build(len, [&](const auto& add) {
      for (uint32_t i = 0; i < n_; ++i)
        for (uint32_t u = useFirst_[i]; u < useFirst_[i + 1]; ++u)
          if (!item_[i]) add(in_[uses_[u].block], uses_[u].def);
    });
    for (const Use& u : uses_) ++usesLeft[u.def];
    for (uint32_t i = 0; i < n_; ++i) {
      if (!item_[i]) continue;
      for (uint32_t u = useFirst_[i]; u < useFirst_[i + 1]; ++u) left[i] += item_[uses_[u].def];
      for (uint32_t s : memory_.of(i)) ++left[s];
    }
    std::vector<uint8_t> alive(n_, 0), done(n_, 0);
    int live = 0;
    const int limit = o_.live > 0 ? o_.live : m_.registers;
    auto key = [&](uint32_t i) {  // for few numbers alive: first what frees most, then the longest way
      const int64_t grows = (real_[i] && usesLeft[i] ? 1 : 0) - frees[i];
      return (int64_t{64} - grows) * (int64_t{1} << 40) + height_[i];
    };
    auto lastUse = [&](uint32_t d) {  // one use of d is left
      if (!real_[d]) return;
      for (uint32_t u : users_.of(d))
        if (item_[u] && !done[u]) {
          ++frees[u];
          if (sparing[unit(u)].has(spot[u])) sparing[unit(u)].set(spot[u], key(u));
          return;
        }
    };
    auto used = [&](uint32_t d) {
      if (--usesLeft[d] == 1)
        lastUse(d);
      else if (usesLeft[d] == 0 && alive[d])
        alive[d] = 0, --live;
    };
    for (uint32_t d = 0; d < n_; ++d)
      if (usesLeft[d] == 1) lastUse(d);

    placed_.assign(n_, 0);
    std::vector<int64_t> ready(n_, 0);
    using Wait = std::pair<int64_t, uint32_t>;
    std::priority_queue<Wait, std::vector<Wait>, std::greater<>> wait;
    std::vector<std::vector<uint32_t>> from(len);  // what may stand from a block on
    int64_t now = 0;
    auto offer = [&](uint32_t i) {
      if (ready[i] > now) return waiting[unit(i)].set(spot[i], height_[i]), wait.push({ready[i], i});
      waiting[unit(i)].set(spot[i], Best::kOff);
      urgent[unit(i)].set(spot[i], height_[i]), sparing[unit(i)].set(spot[i], key(i));
    };
    for (uint32_t i = 0; i < n_; ++i)
      if (item_[i] && left[i] == 0) from[earliest_[i]].push_back(i);
    result_.assign(len, {});
    size_t total = 0;
    for (uint32_t k = 0; k < len; ++k) {
      now = 0;
      for (uint32_t b : pred_.of(way_[k])) now = std::max(now, ends[in_[b]]);
      for (uint32_t i = first_[way_[k]]; i < first_[way_[k] + 1] && op_[i] == LLVMPHI; ++i)
        if (real_[i] && usesLeft[i]) alive[i] = 1, ++live;
      for (uint32_t i : from[k]) offer(i);
      while (own[k] > 0) {
        for (; !wait.empty() && wait.top().first <= now; wait.pop())
          if (!done[wait.top().second]) offer(wait.top().second);
        int slots = m_.issue, reals = m_.reals;
        bool any = false;
        while (slots > 0) {
          const bool tight = live >= limit;
          const auto& by = tight ? sparing : urgent;
          auto pick = [&](const Pair& to) {
            const auto a = by[0].top(start[k][0], to[0]);
            const auto r = reals > 0 ? by[1].top(start[k][1], to[1]) : std::pair{Best::kOff, kNone32};
            if (a.second == kNone32 && r.second == kNone32) return kNone32;
            return a.first >= r.first ? of[0][a.second] : of[1][r.second];
          };
          uint32_t i = pick(stop[k]);
          // Too many numbers alive: ahead of its time only what adds none.
          if (tight && i != kNone32 && latest_[i] != k && (real_[i] && usesLeft[i] ? 1 : 0) > frees[i])
            i = pick(must[k]);
          if (i == kNone32 || (latest_[i] != k && height_[i] < beyond[k])) {
            // Nothing that is worth holding up what stands behind this block. So its own, waiting for operands or
            // not: the processor looks ahead. But not further than it does: then that filling after all.
            const uint32_t fill = i;
            if (i != kNone32) i = pick(must[k]);
            if (i == kNone32) {
              const auto a = waiting[0].top(start[k][0], must[k][0]), r = waiting[1].top(start[k][1], must[k][1]);
              if (a.second != kNone32 || r.second != kNone32)
                i = a.first >= r.first ? of[0][a.second] : of[1][r.second];
              if (i != kNone32 && ready[i] > now + m_.window && fill != kNone32)
                i = fill;
              else if (i != kNone32)
                now = std::max(now, ready[i] - m_.window);
            }
          }
          if (i == kNone32) break;
          any = true, done[i] = 1, placed_[i] = k, ++total;
          for (auto* tree : {&urgent, &sparing, &waiting}) (*tree)[unit(i)].set(spot[i], Best::kOff);
          result_[k].push_back(i);
          if (real_[i] && usesLeft[i]) alive[i] = 1, ++live;
          for (uint32_t u = useFirst_[i]; u < useFirst_[i + 1]; ++u) used(uses_[u].def);
          if (op_[i] != LLVMGetElementPtr) --slots;
          reals -= static_cast<int>(unit(i));
          auto tell = [&](uint32_t s) {
            if (!item_[s]) return;
            ready[s] = std::max(ready[s], std::max(now, ready[i]) + latency_[i]);
            if (--left[s] == 0) {
              if (earliest_[s] > k)
                from[earliest_[s]].push_back(s);
              else
                offer(s);
            }
          };
          for (uint32_t s : users_.of(i)) tell(s);
          for (uint32_t s : memory_.of(i)) tell(s);
          if (--own[latest_[i]] == 0 && latest_[i] == k) break;
        }
        ++now;
        if (any || own[k] == 0) continue;
        if (wait.empty()) return false;  // a cycle: there is none, and if there were nothing has moved yet
        now = std::max(now, wait.top().first);
      }
      ends[k] = now;
      for (uint32_t d : atEnd.of(k)) used(d);
    }
    return total == items_;
  }

  // How many numbers go to the stack and come back in the order found (`ours`), or in the source's: along the blocks as one
  // line, with the machine's registers, of which the one goes whose next use is furthest.
  size_t stackMoves(bool ours) const {
    std::vector<uint32_t> line;
    line.reserve(n_);
    for (uint32_t k = 0; k < way_.size(); ++k) {
      const uint32_t from = first_[way_[k]], to = first_[way_[k] + 1];
      if (!ours) {
        for (uint32_t i = from; i < to; ++i) line.push_back(i);
        continue;
      }
      for (uint32_t i = from; i < to && op_[i] == LLVMPHI; ++i) line.push_back(i);
      line.insert(line.end(), result_[k].begin(), result_[k].end());
      for (uint32_t i = from; i < to; ++i)
        if (!item_[i] && op_[i] != LLVMPHI) line.push_back(i);
    }
    Lists at;  // per number, where along the line it is used
    at.build(n_, [&](const auto& add) {
      for (uint32_t t = 0; t < line.size(); ++t)
        for (uint32_t u = useFirst_[line[t]]; u < useFirst_[line[t] + 1]; ++u)
          if (real_[uses_[u].def]) add(uses_[u].def, t);
    });
    std::vector<uint32_t> next(n_, 0), held;
    std::vector<uint8_t> stored(n_, 0), in(n_, 0);
    size_t moves = 0;
    auto after = [&](uint32_t d) {
      return next[d] < at.of(d).size() ? at.of(d)[next[d]] : kNone32;
    };
    auto hold = [&](uint32_t d) {
      if (static_cast<int>(held.size()) >= m_.registers) {
        const auto out = std::ranges::max_element(held, {}, after);
        if (after(*out) != kNone32 && !stored[*out]) stored[*out] = 1, moves += !again(*out);
        in[*out] = 0, *out = held.back(), held.pop_back();
      }
      in[d] = 1, held.push_back(d);
    };
    for (uint32_t t = 0; t < line.size(); ++t) {
      const uint32_t i = line[t];
      for (uint32_t u = useFirst_[i]; u < useFirst_[i + 1]; ++u) {
        const uint32_t d = uses_[u].def;
        if (!real_[d]) continue;
        if (!in[d] && stored[d]) ++moves, hold(d);
        while (after(d) <= t) ++next[d];
      }
      std::erase_if(held, [&](uint32_t d) { return after(d) == kNone32 ? in[d] = 0, true : false; });
      if (real_[i] && !at.of(i).empty()) hold(i);
    }
    return moves;
  }

  // The instructions into their places. And a number loaded from memory that nobody writes is loaded again for a
  // use far from the last one, instead of holding a register, or a place on the stack, all the way (reloads_).
  void apply() {
    for (uint32_t b : way_)
      for (uint32_t i = first_[b]; i < first_[b + 1]; ++i)
        if (item_[i]) LLVMInstructionRemoveFromParent(ins_[i]);
    LLVMBuilderRef b = LLVMCreateBuilderInContext(LLVMGetModuleContext(LLVMGetGlobalParent(f_)));
    struct Copy {
      LLVMValueRef load = nullptr;  // the last one, and where it was last used
      uint32_t block = kNone32;
      size_t at = 0;
    };
    std::vector<Copy> copy(o_.reload > 0 ? n_ : 0);
    size_t at = 0;
    for (uint32_t k = 0; k < way_.size(); ++k) {
      if (result_[k].empty()) continue;
      LLVMPositionBuilderBefore(b, LLVMGetBasicBlockTerminator(blocks_[way_[k]]));
      // The builder would give an instruction the terminator's line. In another block than its own it has none, as
      // after LLVM's own code motion: a debugger would jump, a profile would blame the wrong arm.
      auto put = [&](LLVMValueRef v, uint32_t of) {
        LLVMMetadataRef line = LLVMInstructionGetDebugLoc(v);
        LLVMInsertIntoBuilder(b, v);
        LLVMInstructionSetDebugLoc(v, block_[of] == way_[k] ? line : nullptr);
      };
      for (uint32_t i : result_[k]) {
        ++at;
        for (uint32_t u = useFirst_[i]; o_.reload > 0 && u < useFirst_[i + 1]; ++u) {
          const uint32_t d = uses_[u].def;
          if (!again(d)) continue;
          Copy& c = copy[d];
          if (c.block != k || at - c.at > static_cast<size_t>(o_.reload))
            c.load = LLVMInstructionClone(ins_[d]), put(c.load, d), ++reloads_;
          c.block = k, c.at = at;
          if (c.load == ins_[d]) continue;
          for (unsigned x = 0, e = static_cast<unsigned>(LLVMGetNumOperands(ins_[i])); x < e; ++x)
            if (LLVMGetOperand(ins_[i], x) == ins_[d]) LLVMSetOperand(ins_[i], x, c.load);
        }
        put(ins_[i], i);
        if (o_.reload > 0 && again(i)) copy[i] = {ins_[i], k, at};
      }
    }
    LLVMDisposeBuilder(b);
    for (uint32_t i = 0; o_.reload > 0 && i < n_; ++i)
      if (item_[i] && again(i) && !LLVMGetFirstUse(ins_[i])) LLVMInstructionEraseFromParent(ins_[i]), ins_[i] = nullptr;
  }
  bool again(uint32_t i) const { return op_[i] == LLVMLoad && kind_[i] == Kind::Free && real_[i]; }

  struct Use {
    uint32_t def, block;  // where the value has to be there: a phi's at the end of the block it comes from
  };
  LLVMValueRef f_;
  LLVMTargetDataRef td_;
  const Machine& m_;
  const OrderOptions& o_;
  uint32_t n_ = 0;
  std::vector<LLVMBasicBlockRef> blocks_;
  std::vector<uint32_t> first_, block_, useFirst_;  // first_[b]: b's first instruction
  std::vector<LLVMValueRef> ins_;
  std::vector<LLVMOpcode> op_;
  std::vector<Use> uses_;
  Lists succ_, pred_, kids_, users_, memory_;
  std::vector<uint32_t> idom_, depth_, jump_, in_, out_, ipdom_, loop_;  // loop_[b]: the header of its innermost loop
  std::vector<uint8_t> always_, rare_;
  std::unordered_map<LLVMValueRef, Base> bases_;
  std::unordered_map<LLVMValueRef, Callee> callees_;
  std::vector<Kind> kind_;
  std::vector<int> latency_;
  std::vector<uint8_t> fixedAbove_, real_, item_;
  std::vector<uint32_t> way_, up_, to_, sure_, likely_;  // way_[k]: the block filled as number k (tour)
  size_t items_ = 0, reloads_ = 0;
  bool looped_ = false;
  std::vector<int64_t> height_;
  std::vector<uint32_t> earliest_, latest_, placed_;
  std::vector<std::vector<uint32_t>> result_;
};

}  // namespace

int Machine::call(std::string_view name) const {
  auto is = [&](std::string_view s) {
    return name.find(s) != std::string_view::npos;
  };
  if (name.starts_with("llvm.")) {
    if (is(".sqrt")) return sqrt;
    if (is(".fma") || is(".fmuladd")) return fma;
    if (is(".fabs") || is(".copysign")) return 1;
    return 4;
  }
  return is("exp") ? 25 : is("log") ? 30 : is("pow") ? 60 : 40;
}
int Machine::latency(LLVMOpcode op) const {
  switch (op) {
    case LLVMFAdd:
    case LLVMFSub: return add;
    case LLVMFMul: return mul;
    case LLVMFDiv: return div;
    case LLVMFRem: return 40;
    case LLVMFCmp: return compare;
    case LLVMLoad: return load;
    case LLVMMul: return 3;
    case LLVMUDiv:
    case LLVMSDiv:
    case LLVMURem:
    case LLVMSRem: return 14;
    case LLVMUIToFP:
    case LLVMSIToFP:
    case LLVMFPToUI:
    case LLVMFPToSI: return 5;
    case LLVMInsertElement:
    case LLVMExtractElement:
    case LLVMShuffleVector: return 2;
    case LLVMStore:
    case LLVMGetElementPtr:
    case LLVMBitCast: return 0;
    default: return 1;
  }
}

Machine machineOf(const TargetInfo& t) {
  Machine m;
  const std::string_view cpu = t.cpu;
  auto any = [&](std::initializer_list<std::string_view> names) {
    for (std::string_view n : names)
      if (cpu.starts_with(n)) return true;
    return false;
  };
  // uops.info and the vendors' optimisation manuals; 256-bit vectors and scalars.
  if (any({"alderlake", "raptorlake", "meteorlake", "arrowlake", "lunarlake", "pantherlake", "sapphirerapids",
           "emeraldrapids", "graniterapids", "diamondrapids", "novalake"}))
    m = {.add = 3, .mul = 4, .fma = 4, .div = 14, .sqrt = 18, .compare = 4, .load = 6, .issue = 6, .reals = 3};
  else if (any({"znver"}))
    m = {.add = 3, .mul = 3, .fma = 4, .div = 13, .sqrt = 20, .compare = 4, .load = 7, .issue = 6, .reals = 4};
  else if (t.triple.starts_with("aarch64") || t.triple.starts_with("arm64"))
    m = {.add = 2,
         .mul = 3,
         .fma = 4,
         .div = 13,
         .sqrt = 16,
         .compare = 3,
         .load = 5,
         .issue = 6,
         .reals = 4,
         .registers = 32};
  if (t.avx512) m.registers = 32;
  return m;
}

std::string OrderOptions::text() const {
  return on ? std::format("order-2 {} {}", live, reload) : "order0";
}

std::string orderModule(LLVMModuleRef mod, const TargetInfo& target, const OrderOptions& options, OrderStats* stats) {
  if (!options.on) return {};
  LLVMTargetDataRef td = LLVMGetModuleDataLayout(mod);
  const Machine machine = machineOf(target);
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) {
    if (!LLVMGetFirstBasicBlock(f) || !wholeFunction(f)) continue;
    Order order(f, td, machine, options);
    if (!order.run(stats)) continue;
    if (options.check)
      if (std::string wrong = order.check(); !wrong.empty())
        return "the order of a kernel's instructions: " + wrong + " (a compiler bug)";
  }
  if (options.check) {
    char* message = nullptr;
    if (LLVMVerifyModule(mod, LLVMReturnStatusAction, &message))
      return "the LLVM IR of a kernel in its new order is invalid (a compiler bug): " + takeMessage(message);
    LLVMDisposeMessage(message);
  }
  return {};
}

}  // namespace vams::be
