#include "bits.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <map>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bit_values.h"
#include "llvm_unit.h"

namespace vams::be {
namespace {

using namespace bits;

// A word needs this many bits that come out of flags before it is looked at.
constexpr unsigned kWorthwhile = 5;
// Bounds on the work for one word: the terms of all its bits together, and how deep one looks into them.
constexpr size_t kMostTerms = 4096;
constexpr int kDeepest = 12;

// A bit of some value: a node of the graph, or its opposite (the lowest bit). Equal bits are the same node.
using Bit = uint32_t;
constexpr Bit kZero = 0, kOne = 1;

enum class Kind : uint8_t { Zero, Word, Flag, Or, Xor, Mux };

struct Node {
  Kind kind = Kind::Zero;
  uint8_t at = 0;                // Word: which bit of `value`
  Bit a = 0, b = 0, c = 0;       // Or, Xor: a, b; Mux: c ? a : b
  LLVMValueRef value = nullptr;  // Word, Flag (a flag we do not look into)
  bool operator==(const Node&) const = default;
};
struct HashNode {
  size_t operator()(const Node& n) const {
    uint64_t h = reinterpret_cast<uintptr_t>(n.value) * 0x9E3779B97F4A7C15ull;
    h ^= (uint64_t{n.a} << 32 | n.b) * 0xC2B2AE3D27D4EB4Full;
    h ^= (uint64_t{n.c} << 16 | uint64_t{n.at} << 8 | static_cast<uint8_t>(n.kind)) * 0x165667B19E3779F9ull;
    return h ^ h >> 29;
  }
};

// Bit `at` of a word is `bit`.
struct Item {
  unsigned at;
  Bit bit;
  auto operator<=>(const Item&) const = default;
};

// (key & mask) == same, or (key & mask) < same.
struct Match {
  LLVMValueRef key = nullptr;
  uint64_t mask = 0, same = 0;
  bool less = false, inverted = false;
};

Match matchOf(LLVMValueRef v) {
  Match m;
  uint64_t c = 0;
  if (!is(v, LLVMICmp)) return m;
  LLVMValueRef x = LLVMGetOperand(v, 0);
  if (!widthOf(x) || !constant(LLVMGetOperand(v, 1), c)) return m;
  const uint64_t can = possible(x);
  const bool small = can >> (widthOf(x) - 1) == 0 && c >> (widthOf(x) - 1) == 0;  // signed and unsigned are the same
  switch (LLVMGetICmpPredicate(v)) {
    case LLVMIntEQ: break;
    case LLVMIntNE: m.inverted = true; break;
    case LLVMIntSLT:
      if (!small) return m;
      [[fallthrough]];
    case LLVMIntULT: m.less = true; break;
    case LLVMIntSGT:
      if (!small) return m;
      [[fallthrough]];
    case LLVMIntUGT:
      if (c == ones(widthOf(x))) return m;
      m.less = m.inverted = true, ++c;
      break;
    default: return m;
  }
  m.key = x, m.mask = can, m.same = c;
  if (uint64_t k = 0; !m.less && is(x, LLVMAnd) && constant(LLVMGetOperand(x, 1), k))
    m.key = LLVMGetOperand(x, 0), m.mask = k & can;
  return m;
}

class BlockBits {
 public:
  BlockBits(LLVMModuleRef mod, LLVMBuilderRef builder) : mod_(mod), b_(builder), context_(LLVMGetModuleContext(mod)) {
    nodes_.emplace_back();
  }

  bool run(LLVMBasicBlockRef block);
  unsigned gained() const { return gained_; }

 private:
  void read();
  void sweep();

  // ---- the graph ----
  Bit node(const Node& n) {
    auto [it, fresh] = places_.try_emplace(n, static_cast<uint32_t>(nodes_.size()));
    if (fresh) nodes_.push_back(n);
    return it->second << 1;
  }
  const Node& at(Bit x) const { return nodes_[x >> 1]; }
  Bit wordBit(LLVMValueRef v, unsigned i) {
    return node({.kind = Kind::Word, .at = static_cast<uint8_t>(i), .value = v});
  }
  Bit bitOr(Bit x, Bit y);
  Bit bitAnd(Bit x, Bit y) { return bitOr(x ^ 1, y ^ 1) ^ 1; }
  Bit bitXor(Bit x, Bit y);
  Bit mux(Bit c, Bit x, Bit y);
  Bit flag(LLVMValueRef v);
  const std::vector<Bit>& bits(LLVMValueRef v);
  bool early(LLVMValueRef v) const {  // there when the word is built
    const auto it = order_.find(v);
    return it == order_.end() || it->second < now_;
  }
  // A number for a word, in the order in which they come: maps by addresses would give other code in every run.
  uint32_t idOf(LLVMValueRef v) {
    const auto [it, first] = ids_.try_emplace(v, static_cast<uint32_t>(named_.size()));
    if (first) named_.push_back(v);
    return it->second;
  }
  bool inside(LLVMValueRef v) const { return LLVMIsAInstruction(v) && LLVMGetInstructionParent(v) == block_; }

  // ---- code for it ----
  LLVMValueRef number(uint64_t c) { return LLVMConstInt(type_, c, 0); }
  LLVMValueRef join(Kind op, LLVMValueRef x, LLVMValueRef y) {
    return !x ? y : !y ? x : op == Kind::Or ? LLVMBuildOr(b_, x, y, "") : LLVMBuildXor(b_, x, y, "");
  }
  LLVMValueRef sound(LLVMValueRef v) { return mayBePoison(v) ? LLVMBuildFreeze(b_, v, "") : v; }
  LLVMValueRef to(LLVMTypeRef t, LLVMValueRef v) {
    const unsigned from = LLVMGetIntTypeWidth(LLVMTypeOf(v)), wide = LLVMGetIntTypeWidth(t);
    return from == wide ? v : from < wide ? LLVMBuildZExt(b_, v, t, "") : LLVMBuildTrunc(b_, v, t, "");
  }
  LLVMValueRef asFlag(Bit x, int depth);
  LLVMValueRef lookUp(std::vector<LLVMValueRef>& rows, LLVMValueRef at);
  LLVMValueRef moved(LLVMValueRef word, int up, uint64_t mask);
  LLVMValueRef matches(const std::vector<std::pair<Item, Match>>& all);
  LLVMValueRef combine(Kind op, std::vector<Item> items, int depth);
  LLVMValueRef word(const std::vector<Bit>& want);
  bool choice(LLVMValueRef root);
  bool priorityOf(Bit taken, LLVMValueRef& word, uint64_t& set, uint64_t& clear);

  // ---- what it costs ----
  unsigned weight(LLVMValueRef v) const;
  // A word and what could stand in its place.
  struct Trial {
    LLVMValueRef root = nullptr, by = nullptr;
    std::vector<LLVMValueRef> fresh;  // the code for it, in front of the root
    unsigned cost = 0;
    size_t group = 0;
  };
  unsigned freed(const std::vector<LLVMValueRef>& roots);
  Trial trial(LLVMValueRef root, LLVMValueRef before, LLVMValueRef by);
  void undo(Trial& t);
  bool settle(std::vector<Trial>& trials);

  LLVMModuleRef mod_;
  std::unordered_map<LLVMValueRef, LLVMValueRef> tables_;  // the rows -> the variable
  LLVMBuilderRef b_;
  LLVMContextRef context_;
  LLVMBasicBlockRef block_ = nullptr;
  LLVMTypeRef type_ = nullptr;  // of the word being built
  unsigned width_ = 0;
  std::unordered_map<LLVMValueRef, uint32_t> ids_;
  std::vector<LLVMValueRef> named_;
  bool failed_ = false;
  size_t terms_ = 0;
  std::vector<Node> nodes_;
  std::unordered_map<Node, uint32_t, HashNode> places_;
  std::unordered_map<LLVMValueRef, std::vector<Bit>> bits_;
  std::unordered_map<LLVMValueRef, Bit> flags_;
  std::unordered_set<LLVMValueRef> closed_, chosen_;  // values we do not look into; those that `choice` made
  std::unordered_map<uint32_t, std::pair<LLVMValueRef, bool>>
      made_;  // node -> a flag of the block that is it, or its opposite
  std::unordered_map<uint32_t, std::pair<LLVMValueRef, unsigned>> stands_;  // node -> a word that has it, and where
  std::unordered_map<uint32_t, std::pair<LLVMValueRef, bool>>
      compared_;                                      // node -> a comparison that it is, or that is its opposite
  std::unordered_map<LLVMValueRef, uint32_t> order_;  // the place in the block
  unsigned gained_ = 0;                               // instructions, by `weight`
  uint32_t now_ = 0;                                  // the place of the word being built
};

Bit BlockBits::bitOr(Bit x, Bit y) {
  if (x > y) std::swap(x, y);
  if (x == kZero || x == y) return y;
  if (x == kOne || x == (y ^ 1)) return kOne;
  // x | !(x | z) = x | !z, and x | (x | z) = x | z
  for (int turn = 0; turn < 2; ++turn, std::swap(x, y))
    if (const Node n = at(y); n.kind == Kind::Or)
      for (const Bit p : {n.a, n.b}) {
        const Bit other = p == n.a ? n.b : n.a;
        if (p == x) return y & 1 ? bitOr(x, other ^ 1) : y;
        if (p == (x ^ 1)) return y & 1 ? x : kOne;
      }
  if (x > y) std::swap(x, y);
  return node({.kind = Kind::Or, .a = x, .b = y});
}

Bit BlockBits::bitXor(Bit x, Bit y) {
  const Bit inverted = (x ^ y) & 1;
  x &= ~1u, y &= ~1u;
  if (x > y) std::swap(x, y);
  if (x == y) return inverted;
  if (x == kZero) return y | inverted;
  return node({.kind = Kind::Xor, .a = x, .b = y}) | inverted;
}

Bit BlockBits::mux(Bit c, Bit x, Bit y) {
  if (x == y) return x;
  if (c <= kOne) return c == kOne ? x : y;
  if (c & 1) c ^= 1, std::swap(x, y);
  if (x == (y ^ 1)) return bitXor(c, y);
  if (x == kOne || x == c) return bitOr(c, y);
  if (y == kZero || y == c) return bitAnd(c, x);
  if (x == kZero || x == (c ^ 1)) return bitAnd(c ^ 1, y);
  if (y == kOne || y == (c ^ 1)) return bitOr(c ^ 1, x);
  return node({.kind = Kind::Mux, .a = x, .b = y, .c = c});
}

// What the flag `v` is.
Bit BlockBits::flag(LLVMValueRef v) {
  uint64_t c = 0;
  if (constant(v, c)) return c & 1;
  if (const auto it = flags_.find(v); it != flags_.end()) return it->second;
  Bit r = kZero;
  bool open = false;
  if (inside(v)) {
    open = true;
    switch (LLVMGetInstructionOpcode(v)) {
      case LLVMAnd: r = bitAnd(flag(LLVMGetOperand(v, 0)), flag(LLVMGetOperand(v, 1))); break;
      case LLVMOr: r = bitOr(flag(LLVMGetOperand(v, 0)), flag(LLVMGetOperand(v, 1))); break;
      case LLVMXor: r = bitXor(flag(LLVMGetOperand(v, 0)), flag(LLVMGetOperand(v, 1))); break;
      case LLVMSelect:
        r = mux(flag(LLVMGetOperand(v, 0)), flag(LLVMGetOperand(v, 1)), flag(LLVMGetOperand(v, 2)));
        break;
      case LLVMTrunc:
        open = widthOf(LLVMGetOperand(v, 0)) != 0;
        if (open) r = bits(LLVMGetOperand(v, 0))[0];
        break;
      case LLVMICmp: {
        LLVMValueRef x = LLVMGetOperand(v, 0);
        const LLVMIntPredicate p = LLVMGetICmpPredicate(v);
        open = widthOf(x) && constant(LLVMGetOperand(v, 1), c);
        if (!open) break;
        const unsigned w = widthOf(x);
        if ((p == LLVMIntSLT && c == 0) || (p == LLVMIntSGT && c == ones(w))) {
          r = bits(x)[w - 1] ^ (p == LLVMIntSGT);
          break;
        }
        open = p == LLVMIntEQ || p == LLVMIntNE;
        if (!open) break;
        Bit differs = kZero;
        unsigned unknown =
            0;  // bits of x that are not known: one is the flag, two or three may still be the order of a choice
        for (unsigned i = 0; const Bit x_i : bits(x)) {
          const Bit wrong = c >> i++ & 1 ? kOne : kZero;
          if (x_i == wrong) continue;
          if (x_i == (wrong ^ 1)) {
            differs = kOne;  // never equal
            break;
          }
          if (++unknown > 3) break;
          differs = bitOr(differs, x_i ^ wrong);
        }
        if (differs != kOne && unknown > 3) open = false;
        r = differs ^ (p == LLVMIntEQ);
        if (open && differs != kOne && unknown > 1) compared_.try_emplace(differs >> 1, v, (r & 1) != 0);
        break;
      }
      default: open = false;
    }
  }
  if (!open) r = node({.kind = Kind::Flag, .value = v}), closed_.insert(v);
  flags_.emplace(v, r);
  if (r > kOne) made_.try_emplace(r >> 1, v, (r & 1) != 0);
  return r;
}

// What the bits of the number `v` are.
const std::vector<Bit>& BlockBits::bits(LLVMValueRef v) {
  if (const auto it = bits_.find(v); it != bits_.end()) return it->second;
  const unsigned w = widthOf(v);
  std::vector<Bit> r(w);
  uint64_t c = 0;
  bool open = true;
  auto shift = [&] {
    return constant(LLVMGetOperand(v, 1), c) && c < w;
  };
  if (constant(v, c)) {
    for (unsigned i = 0; i < w; ++i) r[i] = c >> i & 1;
  } else if (!inside(v) || chosen_.contains(v) || nodes_.size() > 4'000'000) {
    open = false;
  } else {
    LLVMValueRef x = LLVMGetNumOperands(v) > 0 ? LLVMGetOperand(v, 0) : nullptr;
    switch (LLVMGetInstructionOpcode(v)) {
      case LLVMAnd:
      case LLVMOr:
      case LLVMXor: {
        const std::vector<Bit> a = bits(x), b = bits(LLVMGetOperand(v, 1));
        const LLVMOpcode op = LLVMGetInstructionOpcode(v);
        for (unsigned i = 0; i < w; ++i)
          r[i] = op == LLVMAnd ? bitAnd(a[i], b[i]) : op == LLVMOr ? bitOr(a[i], b[i]) : bitXor(a[i], b[i]);
        break;
      }
      case LLVMShl:
        open = shift();
        if (open) {
          const std::vector<Bit>& a = bits(x);
          for (unsigned i = static_cast<unsigned>(c); i < w; ++i) r[i] = a[i - c];
        }
        break;
      case LLVMLShr:
      case LLVMAShr:
        open = shift();
        if (open) {
          const std::vector<Bit>& a = bits(x);
          for (unsigned i = 0; i < w; ++i)
            r[i] = i + c < w ? a[i + c] : LLVMGetInstructionOpcode(v) == LLVMAShr ? a[w - 1] : kZero;
        }
        break;
      case LLVMZExt:
      case LLVMSExt: {
        const unsigned from = widthOf(x);
        const std::vector<Bit> a = from == 1 ? std::vector<Bit>{flag(x)} : bits(x);
        for (unsigned i = 0; i < w; ++i)
          r[i] = i < from ? a[i] : LLVMGetInstructionOpcode(v) == LLVMSExt ? a[from - 1] : kZero;
        break;
      }
      case LLVMTrunc:
        open = widthOf(x) != 0;
        if (open) std::copy_n(bits(x).begin(), w, r.begin());
        break;
      case LLVMSelect: {
        const Bit when = flag(x);
        const std::vector<Bit> a = bits(LLVMGetOperand(v, 1)), b = bits(LLVMGetOperand(v, 2));
        for (unsigned i = 0; i < w; ++i) r[i] = mux(when, a[i], b[i]);
        break;
      }
      default: open = false;
    }
  }
  if (!open) {
    closed_.insert(v);
    for (unsigned i = 0; i < w; ++i) r[i] = wordBit(v, i);
  }
  return bits_.emplace(v, std::move(r)).first->second;
}

// ---- code ----

// `x` as a flag: one that is there, or anew.
LLVMValueRef BlockBits::asFlag(Bit x, int depth) {
  LLVMTypeRef flag = LLVMInt1TypeInContext(context_);
  if (x <= kOne) return LLVMConstInt(flag, x, 0);
  LLVMValueRef r = nullptr;
  bool opposite = (x & 1) != 0;
  if (const auto it = made_.find(x >> 1); it != made_.end() && early(it->second.first)) {
    r = sound(it->second.first), opposite ^= it->second.second;
  } else if (const auto s = stands_.find(x >> 1); s != stands_.end()) {
    r = LLVMBuildTrunc(
        b_, LLVMBuildLShr(b_, s->second.first, LLVMConstInt(LLVMTypeOf(s->second.first), s->second.second, 0), ""),
        flag, "");
  } else {
    const Node n = at(x);
    if (depth > kDeepest || ++terms_ > kMostTerms) return failed_ = true, LLVMConstInt(flag, 0, 0);
    switch (n.kind) {
      case Kind::Word: {
        LLVMValueRef w = sound(n.value);
        r = LLVMBuildTrunc(b_, n.at ? LLVMBuildLShr(b_, w, LLVMConstInt(LLVMTypeOf(w), n.at, 0), "") : w, flag, "");
        break;
      }
      case Kind::Flag: r = sound(n.value); break;
      case Kind::Or:
      case Kind::Xor:
      case Kind::Mux: {
        LLVMValueRef x1 = asFlag(n.a, depth + 1),
                     y1 = asFlag(n.b, depth + 1);  // (one after the other: the order is that of the code)
        r = n.kind == Kind::Or    ? LLVMBuildOr(b_, x1, y1, "")
            : n.kind == Kind::Xor ? LLVMBuildXor(b_, x1, y1, "")
                                  : LLVMBuildSelect(b_, asFlag(n.c, depth + 1), x1, y1, "");
        break;
      }
      case Kind::Zero: break;
    }
  }
  return opposite ? LLVMBuildNot(b_, r, "") : r;
}

// The bits `mask` of `word`, moved up by `up` places.
LLVMValueRef BlockBits::moved(LLVMValueRef word, int up, uint64_t mask) {
  LLVMTypeRef from = LLVMTypeOf(word);
  const unsigned w = LLVMGetIntTypeWidth(from);
  word = sound(word);
  if (up < 0) word = LLVMBuildLShr(b_, word, LLVMConstInt(from, static_cast<unsigned>(-up), 0), "");
  word = to(type_, word);
  if (up > 0) word = LLVMBuildShl(b_, word, number(static_cast<unsigned>(up)), "");
  const uint64_t there = up < 0 ? ones(w) >> -up : ones(w) << up;
  return (there & ones(width_) & ~mask) == 0 ? word : LLVMBuildAnd(b_, word, number(mask), "");
}

// Row `at` of a table of constants.
LLVMValueRef BlockBits::lookUp(std::vector<LLVMValueRef>& rows, LLVMValueRef at) {
  LLVMTypeRef array = LLVMArrayType2(type_, rows.size()), i64 = LLVMInt64TypeInContext(context_);
  LLVMValueRef init = LLVMConstArray2(type_, rows.data(), rows.size()),
               &g = tables_[init];  // (equal constants are one)
  if (!g) {
    g = LLVMAddGlobal(mod_, array, "vamsc.bits");
    LLVMSetInitializer(g, init);
    LLVMSetGlobalConstant(g, 1);
    LLVMSetLinkage(g, LLVMPrivateLinkage);
    LLVMSetUnnamedAddress(g, LLVMGlobalUnnamedAddr);
  }
  LLVMValueRef place[] = {LLVMConstInt(i64, 0, 0), to(i64, at)};
  return LLVMBuildLoad2(b_, type_, LLVMBuildInBoundsGEP2(b_, array, g, place, 2, ""), "");
}

// A word with a bit for each comparison of one value, all of the same kind (inverted ones are the caller's).
// In the order of their places.
LLVMValueRef BlockBits::matches(const std::vector<std::pair<Item, Match>>& all) {
  LLVMValueRef key = all[0].second.key;
  const uint64_t part = all[0].second.mask, can = possible(key) & part;
  const unsigned low = all.front().first.at, places = all.back().first.at - low + 1;
  const bool less = all[0].second.less;
  uint64_t where = 0, bitsUsed = 0, most = 0;
  bool whole = true, step = !less;
  const uint64_t first = all[0].second.same - low;  // the value that would be bit 0
  for (const auto& [x, m] : all) {
    const unsigned p = x.at;
    where |= 1ull << p, bitsUsed |= m.mask | m.same, most = std::max(most, m.same);
    whole &= (m.mask & possible(all[0].second.key)) == can;
    step &= m.same - p == first;
  }
  if (whole && can != possible(key)) key = LLVMBuildAnd(b_, key, LLVMConstInt(LLVMTypeOf(key), can, 0), "");
  key = sound(key);
  LLVMTypeRef t = LLVMTypeOf(key);
  if (step && whole) {  // 1 << (key - first)
    LLVMValueRef by = first ? LLVMBuildSub(b_, key, LLVMConstInt(t, first, 0), "") : key;
    const uint64_t reach = first ? ones(widthOf(key)) : can;
    LLVMValueRef in = reach < width_ ? nullptr : LLVMBuildICmp(b_, LLVMIntULT, by, LLVMConstInt(t, width_, 0), "");
    if (in && widthOf(key) < 8 && width_ > ones(widthOf(key))) in = nullptr;
    by = to(type_, by);
    if (in && std::has_single_bit(width_)) by = LLVMBuildAnd(b_, by, number(width_ - 1), "");
    LLVMValueRef r = LLVMBuildShl(b_, number(1), by, "");
    if (in) r = LLVMBuildSelect(b_, in, r, number(0), "");
    return where == ones(width_) ? r : LLVMBuildAnd(b_, r, number(where), "");
  }
  const unsigned lanes = std::max(8u, std::bit_ceil(places));
  unsigned e = std::max(8u, std::bit_ceil(static_cast<unsigned>(std::bit_width(bitsUsed))));
  if (e > 8 && whole && most < 255) {  // too large is as good as 255
    if (widthOf(key) > 8) {
      LLVMValueRef top = LLVMConstInt(t, 255, 0);
      key = LLVMBuildSelect(b_, LLVMBuildICmp(b_, LLVMIntULT, key, top, ""), key, top, "");
    }
    e = 8;
  }
  LLVMTypeRef element = LLVMIntTypeInContext(context_, e), vector = LLVMVectorType(element, lanes);
  key = to(element, key);
  std::vector<LLVMValueRef> masks(lanes, LLVMConstInt(element, 0, 0)),
      values(lanes, LLVMConstInt(element, less ? 0 : 1, 0)),
      zeros(lanes, LLVMConstInt(LLVMInt32TypeInContext(context_), 0, 0));
  for (const auto& [x, m] : all) {
    const unsigned p = x.at;
    masks[p - low] = LLVMConstInt(element, whole ? ones(e) : m.mask, 0);
    values[p - low] = LLVMConstInt(element, m.same, 0);
  }
  LLVMValueRef v = LLVMBuildInsertElement(b_, LLVMGetPoison(vector), key, zeros[0], "");
  v = LLVMBuildShuffleVector(b_, v, LLVMGetPoison(vector), LLVMConstVector(zeros.data(), lanes), "");
  if (!whole) v = LLVMBuildAnd(b_, v, LLVMConstVector(masks.data(), lanes), "");
  v = LLVMBuildICmp(b_, less ? LLVMIntULT : LLVMIntEQ, v, LLVMConstVector(values.data(), lanes), "");
  v = to(type_, LLVMBuildBitCast(b_, v, LLVMIntTypeInContext(context_, lanes), ""));
  if (low) v = LLVMBuildShl(b_, v, number(low), "");
  const uint64_t made = ones(lanes) << low & ones(width_);
  return whole && !less && (made & ~where) != 0 ? LLVMBuildAnd(b_, v, number(where), "") : v;
}

// The word whose bits are the items at their places, several of one place joined by `op` (Or, Xor), all others 0.
LLVMValueRef BlockBits::combine(Kind op, std::vector<Item> items, int depth) {
  if (depth > kDeepest) return failed_ = true, number(0);
  uint64_t set = 0;  // the constant part: joined with `op`
  auto source = [&](Bit x) -> std::pair<LLVMValueRef, unsigned> {
    if (const auto s = stands_.find(x >> 1); s != stands_.end()) return s->second;
    const Node& n = at(x);
    return {n.kind == Kind::Word ? n.value : nullptr, n.at};
  };
  // Open what is of the same operation.
  std::vector<Item> flat;
  while (!items.empty()) {
    Item x = items.back();
    items.pop_back();
    if (++terms_ > kMostTerms) return failed_ = true, number(0);
    if (op == Kind::Xor && (x.bit & 1)) set ^= 1ull << x.at, x.bit ^= 1;
    if (x.bit == kZero) continue;
    if (x.bit == kOne) {
      set |= 1ull << x.at;
      continue;
    }
    const Node n = at(x.bit);
    if (n.kind == op && !(x.bit & 1) && !stands_.contains(x.bit >> 1) && !compared_.contains(x.bit >> 1)) {
      items.push_back({x.at, n.a}), items.push_back({x.at, n.b});
      continue;
    }
    flat.push_back(x);
  }
  std::ranges::sort(flat);
  if (op == Kind::Or) {
    flat.erase(std::ranges::unique(flat).begin(), flat.end());
    std::erase_if(flat, [&](const Item& x) { return set >> x.at & 1; });
  } else {  // two equal terms are none
    std::vector<Item> odd;
    for (const Item& x : flat) {
      if (!odd.empty() && odd.back() == x)
        odd.pop_back();
      else
        odd.push_back(x);
    }
    flat = std::move(odd);
  }
  LLVMValueRef r = nullptr;
  if (op == Kind::Xor) {  // many bits of one word for few places: a count of bits for each place
    struct Use {
      std::set<unsigned> distances;
      std::map<unsigned, uint64_t> taken;  // place -> bits
      uint64_t bits = 0;
    };
    std::map<uint32_t, Use> uses;
    for (const Item& x : flat)
      if (const auto [value, i] = source(x.bit); value) {
        Use& u = uses[idOf(value)];
        u.distances.insert(x.at - i), u.taken[x.at] |= 1ull << i, u.bits |= 1ull << i;
      }
    for (const auto& [id, u] : uses) {
      LLVMValueRef value = named_[id];
      if (std::min<size_t>(u.distances.size(), static_cast<size_t>(std::popcount(u.bits))) * 3 <= u.taken.size() * 5)
        continue;
      std::erase_if(flat, [&](const Item& x) { return source(x.bit).first == value; });
      LLVMValueRef v = sound(value);
      LLVMTypeRef t = LLVMTypeOf(v);
      LLVMValueRef count = LLVMGetIntrinsicDeclaration(mod_, LLVMLookupIntrinsicID("llvm.ctpop", 10), &t, 1);
      for (const auto& [place, mask] : u.taken) {
        LLVMValueRef one = LLVMBuildAnd(b_, v, LLVMConstInt(t, mask, 0), "");
        one = LLVMBuildAnd(b_, LLVMBuildCall2(b_, LLVMFunctionType(t, &t, 1, 0), count, &one, 1, ""),
                           LLVMConstInt(t, 1, 0), "");
        one = to(type_, one);
        r = join(op, r, place ? LLVMBuildShl(b_, one, number(place), "") : one);
      }
    }
  }
  // A word that is read in the other direction (`o[i] = s[57 - i]`): turned round once.
  std::map<uint32_t, std::pair<std::set<unsigned>, std::set<unsigned>>> ways;
  std::unordered_map<LLVMValueRef, LLVMValueRef> turned;
  for (const Item& x : flat)
    if (const auto [value, i] = source(x.bit); value)
      ways[idOf(value)].first.insert(x.at - i), ways[idOf(value)].second.insert(x.at + i);
  for (const auto& [id, way] : ways)
    if (way.second.size() * 3 + 14 < way.first.size() * 3) {
      LLVMValueRef value = named_[id];
      LLVMValueRef v = sound(value);
      LLVMTypeRef t = LLVMTypeOf(v);
      if (widthOf(v) < 8 || !std::has_single_bit(widthOf(v))) continue;
      LLVMValueRef turn = LLVMGetIntrinsicDeclaration(mod_, LLVMLookupIntrinsicID("llvm.bitreverse", 15), &t, 1);
      turned[value] = LLVMBuildCall2(b_, LLVMFunctionType(t, &t, 1, 0), turn, &v, 1, "");
    }
  std::unordered_map<Bit, uint64_t> places;  // of each term
  for (const Item& x : flat) places[x.bit] |= 1ull << x.at;

  std::map<std::tuple<uint32_t, int, bool>, uint64_t> words;  // a word, the distance, inverted
  std::map<std::tuple<uint32_t, bool, bool, unsigned>, std::vector<std::pair<Item, Match>>>
      compared;  // a key, less, inverted, which one of its place
  std::map<std::tuple<Kind, bool, unsigned, Bit>, std::vector<Item>>
      nested;  // kind, inverted, which one of its place, the condition
  std::map<std::tuple<unsigned, Kind, bool, Bit>, unsigned> count;
  std::vector<std::pair<Bit, uint64_t>> same;
  std::vector<Item> single;
  for (const Item& x : flat) {
    const bool inverted = (x.bit & 1) != 0;
    const auto [value, i] = source(x.bit);
    const Node n = at(x.bit);
    const uint64_t all = places[x.bit];
    if (std::popcount(all) >= 3 || (std::popcount(all) == 2 && !value)) {
      if (std::countr_zero(all) == static_cast<int>(x.at)) same.emplace_back(x.bit, all);
    } else if (value) {
      const auto t = turned.find(value);
      if (t == turned.end())
        words[{idOf(value), static_cast<int>(x.at) - static_cast<int>(i), inverted}] |= 1ull << x.at;
      else
        words[{idOf(t->second), static_cast<int>(x.at + i + 1) - static_cast<int>(widthOf(value)), inverted}] |=
            1ull << x.at;
    } else if (const auto comparison = compared_.find(x.bit >> 1);
               n.kind == Kind::Flag || (comparison != compared_.end() && early(comparison->second.first))) {
      const Match m = matchOf(n.kind == Kind::Flag ? n.value : comparison->second.first);
      const bool opposite = (inverted != m.inverted) != (n.kind != Kind::Flag && comparison->second.second);
      unsigned turn = 0;
      const uint32_t key = m.key ? idOf(m.key) : 0;
      while (m.key && turn < 8 && compared.contains({key, m.less, opposite, turn}) &&
             compared[{key, m.less, opposite, turn}].back().first.at == x.at)
        ++turn;
      if (m.key && turn < 8)
        compared[{key, m.less, opposite, turn}].emplace_back(x, m);
      else
        single.push_back(x);
    } else {
      const Bit condition = n.kind == Kind::Mux ? n.c : 0;
      nested[{n.kind, inverted, count[{x.at, n.kind, inverted, condition}]++, condition}].push_back(x);
    }
  }

  for (const auto& [key, mask] : words) {
    const auto [id, up, inverted] = key;
    LLVMValueRef v = moved(named_[id], up, mask);
    if (inverted) v = LLVMBuildXor(b_, v, number(mask), "");
    r = join(op, r, v);
  }
  std::ranges::sort(same, {}, [&](const auto& x) { return std::pair(source(x.first).second, x.first); });
  // Bits of one byte that each stand for a pattern (a CRC, a multiplication by a constant without carries): a table of what they come to.
  for (size_t i = 0; i < same.size(); ++i) {
    const auto [value, low] = source(same[i].first);
    if (!value) continue;
    std::vector<std::pair<unsigned, uint64_t>> byte;  // the bit in it, its pattern
    uint64_t flips = 0;                               // of inverted ones
    for (const auto& [bit, mask] : same)
      if (const auto [v, n] = source(bit); v == value && n >= low && n < low + 8)
        byte.emplace_back(n - low, mask), flips |= uint64_t{bit & 1} << (n - low);
    if (byte.size() < kWorthwhile) continue;
    std::erase_if(same, [&](const auto& x) {
      const auto [v, n] = source(x.first);
      return v == value && n >= low && n < low + 8;
    });
    std::vector<LLVMValueRef> rows;
    for (uint64_t row = 0; row < 256; ++row) {
      uint64_t sum = 0;
      for (const auto& [n, mask] : byte)
        if ((row ^ flips) >> n & 1) sum = op == Kind::Or ? sum | mask : sum ^ mask;
      rows.push_back(number(sum));
    }
    r = join(op, r, lookUp(rows, moved(value, -static_cast<int>(low), 255)));
    i = ~size_t{0};  // from the front again
  }
  for (const auto& [bit, mask] : same)
    r = join(op, r, LLVMBuildSelect(b_, asFlag(bit, depth), number(mask), number(0), ""));
  for (auto& [key, list] : compared) {
    if (list.size() < 4) {
      for (const auto& [x, m] : list) single.push_back(x);
      continue;
    }
    uint64_t mask = 0;
    for (const auto& [x, m] : list) mask |= 1ull << x.at;
    LLVMValueRef v = matches(list);
    if (std::get<2>(key)) v = LLVMBuildXor(b_, v, number(mask), "");
    r = join(op, r, v);
  }
  for (const Item& x : single) {
    LLVMValueRef v = to(type_, asFlag(x.bit, depth));
    r = join(op, r, x.at ? LLVMBuildShl(b_, v, number(x.at), "") : v);
  }
  for (const auto& [key, list] : nested) {
    const auto [kind, inverted, which, condition] = key;
    LLVMValueRef v = nullptr;
    uint64_t mask = 0;
    std::vector<Item> a, b;
    for (const Item& x : list) {
      const Node n = at(x.bit);
      mask |= 1ull << x.at;
      a.push_back({x.at, n.a});
      (kind == Kind::Mux ? b : a).push_back({x.at, n.b});
    }
    if (list.size() == 1) {
      v = to(type_, asFlag(list[0].bit & ~1u, depth));
      if (list[0].at) v = LLVMBuildShl(b_, v, number(list[0].at), "");
    } else if (kind == Kind::Mux) {
      LLVMValueRef when = asFlag(condition, depth), yes = combine(Kind::Or, a, depth + 1),
                   no = combine(Kind::Or, b, depth + 1);
      v = LLVMBuildSelect(b_, when, yes, no, "");
    } else {
      v = combine(kind, a, depth + 1);
    }
    if (inverted) v = LLVMBuildXor(b_, v, number(mask), "");
    if (failed_) return number(0);
    r = join(op, r, v);
  }
  if (!r) return number(set);
  return set ? join(op, r, number(set)) : r;
}

// A word of these bits. Some may be computed from others of the same word (a scrambler, a chain of flip-flops written with `=`): those come later.
LLVMValueRef BlockBits::word(const std::vector<Bit>& want) {
  std::unordered_map<uint32_t, unsigned> own;  // node -> its place
  for (unsigned i = 0; i < want.size(); ++i)
    if (const Node& n = at(want[i]); n.kind >= Kind::Or && !stands_.contains(want[i] >> 1))
      own.try_emplace(want[i] >> 1, i);
  std::unordered_map<uint32_t, unsigned> levels;  // of the own nodes, and of all between them
  unsigned deepest = 0;
  size_t seen = 0;
  auto level = [&](auto& self, uint32_t n, int depth) -> unsigned {
    if (const auto it = levels.find(n); it != levels.end()) return it->second;
    const Node x = nodes_[n];
    unsigned r = 0;
    if (x.kind >= Kind::Or && !stands_.contains(n)) {
      if (depth > 200 || ++seen > kMostTerms) return failed_ = true, 0u;
      for (const Bit y : {x.a, x.b, x.c})
        if (y > kOne) r = std::max(r, self(self, y >> 1, depth + 1) + (own.contains(y >> 1) ? 1 : 0));
    }
    levels.emplace(n, r);
    return r;
  };
  for (const auto& [n, i] : own) deepest = std::max(deepest, level(level, n, 0));
  if (failed_ || deepest > 6) return failed_ = true, number(0);
  LLVMValueRef r = nullptr;
  std::vector<uint32_t> early;
  for (unsigned l = 0; l <= deepest; ++l) {
    std::vector<Item> items;
    for (unsigned i = 0; i < want.size(); ++i) {
      const auto it = own.find(want[i] >> 1);
      if ((it == own.end() ? 0 : levels[it->first]) == l) items.push_back({i, want[i]});
    }
    r = join(Kind::Or, r, combine(Kind::Or, items, 0));
    if (failed_) break;
    if (l < deepest)
      for (const Item& x : items)
        if (own.contains(x.bit >> 1) && !(x.bit & 1) && stands_.try_emplace(x.bit >> 1, r, x.at).second)
          early.push_back(x.bit >> 1);
  }
  for (const uint32_t n : early) stands_.erase(n);
  return r ? r : number(0);
}

// ---- a choice by the first or the last bit that is set ----

// `taken` as "these bits of the word are set, those are clear".
bool BlockBits::priorityOf(Bit taken, LLVMValueRef& word, uint64_t& set, uint64_t& clear) {
  std::vector<Bit> todo;
  size_t steps = 0;
  set = clear = 0;
  todo.push_back(taken);
  while (!todo.empty()) {
    const Bit x = todo.back();
    todo.pop_back();
    if (++steps > 200 || x <= kOne) return false;
    const Node n = at(x);
    if (n.kind == Kind::Or && (x & 1)) {
      todo.push_back(n.a ^ 1), todo.push_back(n.b ^ 1);
      continue;
    }
    LLVMValueRef of = nullptr;
    if (n.kind == Kind::Word) {
      of = n.value;
      (x & 1 ? clear : set) |= 1ull << n.at;
    } else if (n.kind == Kind::Flag) {
      const Match m = matchOf(n.value);
      if (!m.key || m.less || m.inverted != ((x & 1) != 0)) return false;
      of = m.key, set |= m.same, clear |= m.mask & ~m.same;
    } else {
      return false;
    }
    if (word && word != of) return false;
    word = of;
  }
  return (set & clear) == 0;
}

// select(c_n, C_n, ... select(c_1, C_1, otherwise)), where the c are bits of one word, or "this is the first of them".
bool BlockBits::choice(LLVMValueRef root) {
  struct Step {
    uint64_t set, clear, value;
  };
  std::vector<Step> steps;  // the last one first
  LLVMValueRef word = nullptr, v = root;
  while (is(v, LLVMSelect) && LLVMGetInstructionParent(v) == block_ && widthOf(LLVMGetOperand(v, 0)) == 1) {
    uint64_t c = 0;
    LLVMValueRef x = LLVMGetOperand(v, 1), y = LLVMGetOperand(v, 2), next = nullptr;
    Bit taken = flag(LLVMGetOperand(v, 0));
    Step s{};
    LLVMValueRef same = word;
    if (constant(y, c) && !constant(x, s.value) && priorityOf(taken ^ 1, same, s.set, s.clear)) {
      s.value = c, next = x;
    } else if (same = word; constant(x, c) && priorityOf(taken, same, s.set, s.clear)) {
      s.value = c, next = y;
    } else {
      break;
    }
    if (!std::has_single_bit(s.set)) break;
    word = same;
    steps.push_back(s);
    v = next;
    if (steps.size() > 64) return false;
  }
  if (steps.size() < kWorthwhile) return false;
  // The first one of a chain of "none before" may have been folded into its base: `first ? 0 : 32`. Otherwise all as they are.
  std::ranges::reverse(steps);
  const bool first = steps.back().clear != 0;  // the first in the order of the source wins, or the last
  uint64_t before = steps[0].clear, all = 0;
  if (before) return false;
  for (const Step& s : steps) {
    if (all & s.set) return false;
    if (first ? s.clear != all : s.clear != 0) return false;
    all |= s.set;
  }
  const bool up = steps[1].set > steps[0].set;
  for (size_t i = 1; i < steps.size(); ++i)
    if ((steps[i].set > steps[i - 1].set) != up) return false;
  const bool highest = up != first;
  type_ = LLVMTypeOf(root), width_ = widthOf(root);
  LLVMValueRef prior = LLVMGetPreviousInstruction(root);
  LLVMPositionBuilderBefore(b_, root);
  word = sound(word);
  LLVMTypeRef t = LLVMTypeOf(word);
  LLVMValueRef some = (possible(word) & ~all) == 0 ? word : LLVMBuildAnd(b_, word, LLVMConstInt(t, all, 0), "");
  // The value as a function of the zeros before that bit.
  const unsigned w = widthOf(word);
  auto countOf = [&](const Step& s) {
    const auto p = static_cast<unsigned>(std::countr_zero(s.set));
    return highest ? w - 1 - p : p;
  };
  std::ranges::sort(steps, {}, countOf);
  const uint64_t mask = ones(width_);
  const unsigned n0 = countOf(steps[0]), n1 = countOf(steps[1]);
  const uint64_t rise = (steps[1].value - steps[0].value) & mask;
  const uint64_t slope = (n1 - n0) == 1 ? rise : rise % (n1 - n0) == 0 ? rise / (n1 - n0) : 0;
  bool line = true;
  for (const Step& s : steps) line &= ((steps[0].value + slope * (countOf(s) - n0)) & mask) == (s.value & mask);
  std::string_view name = highest ? "llvm.ctlz" : "llvm.cttz";
  LLVMValueRef zeros = LLVMGetIntrinsicDeclaration(mod_, LLVMLookupIntrinsicID(name.data(), name.size()), &t, 1);
  LLVMTypeRef flagType = LLVMInt1TypeInContext(context_), parameters[] = {t, flagType};
  LLVMValueRef arguments[] = {some, LLVMConstInt(flagType, line, 0)} /* a table is read for a word without bits, too */;
  LLVMValueRef n = LLVMBuildCall2(b_, LLVMFunctionType(t, parameters, 2, 0), zeros, arguments, 2, "");
  LLVMValueRef value = nullptr;
  if (line) {
    n = to(type_, n);
    const uint64_t start = (steps[0].value - slope * n0) & mask;
    if (slope == mask) {
      value = LLVMBuildSub(b_, number(start), n, "");
    } else {
      value = slope == 1 ? n : LLVMBuildMul(b_, n, number(slope), "");
      if (start) value = LLVMBuildAdd(b_, value, number(start), "");
    }
  } else {
    std::vector<LLVMValueRef> table(w + 1, number(0));
    for (const Step& s : steps) table[countOf(s)] = number(s.value);
    value = lookUp(table, n);
  }
  value = LLVMBuildSelect(b_, LLVMBuildICmp(b_, LLVMIntEQ, some, LLVMConstInt(t, 0, 0), ""), v, value, "");
  std::vector<Trial> one{trial(root, prior, value)};
  if (!settle(one)) return false;
  chosen_.insert(value);
  return true;
}

// ---- the balance ----

unsigned BlockBits::weight(LLVMValueRef v) const {
  LLVMTypeRef t = LLVMTypeOf(v);
  const bool vector = LLVMGetTypeKind(t) == LLVMVectorTypeKind;
  switch (LLVMGetInstructionOpcode(v)) {
    case LLVMFreeze:
    case LLVMInsertElement: return 0;
    case LLVMTrunc:
    case LLVMZExt: return 0;
    case LLVMBitCast: return 1;
    case LLVMLoad: return 3;  // (one of our tables: it takes room in the cache)
    case LLVMCall: return calls(v, "llvm.bitreverse") ? 14 : 1;
    case LLVMICmp:
      if (vector)
        return std::max(1u, LLVMGetVectorSize(t) *
                                LLVMGetIntTypeWidth(LLVMGetElementType(LLVMTypeOf(LLVMGetOperand(v, 0)))) / 256) *
               2;
      return 1;
    case LLVMShuffleVector: return 2;
    case LLVMAnd:
      if (vector) return std::max(1u, LLVMGetVectorSize(t) * LLVMGetIntTypeWidth(LLVMGetElementType(t)) / 256);
      return 1;
    default: return 1;
  }
}

// The weight of what only `roots` are computed for.
unsigned BlockBits::freed(const std::vector<LLVMValueRef>& roots) {
  std::unordered_map<LLVMValueRef, unsigned> left;  // uses by others than these
  std::vector<LLVMValueRef> todo = roots;
  for (LLVMValueRef v : roots) left[v] = 0;
  unsigned sum = 0;
  while (!todo.empty()) {
    LLVMValueRef x = todo.back();
    todo.pop_back();
    sum += weight(x);
    for (int i = 0; i < LLVMGetNumOperands(x); ++i) {
      LLVMValueRef y = LLVMGetOperand(x, static_cast<unsigned>(i));
      if (!inside(y) || !movesBits(y)) continue;
      auto [it, first] = left.try_emplace(y, 0);
      if (first)
        for (LLVMUseRef u = LLVMGetFirstUse(y); u; u = LLVMGetNextUse(u)) ++it->second;
      if (it->second != 0 && --it->second == 0) todo.push_back(y);
    }
  }
  return sum;
}

// `by`, computed between `before` and `root`.
BlockBits::Trial BlockBits::trial(LLVMValueRef root, LLVMValueRef before, LLVMValueRef by) {
  Trial t{.root = root, .by = by, .fresh = {}};
  for (LLVMValueRef v = before ? LLVMGetNextInstruction(before) : LLVMGetFirstInstruction(block_); v != root;
       v = LLVMGetNextInstruction(v))
    t.fresh.push_back(v), t.cost += weight(v);
  return t;
}

// Later code may have taken `by` for `root` already.
void BlockBits::undo(Trial& t) {
  if (std::ranges::find(t.fresh, t.by) != t.fresh.end()) LLVMReplaceAllUsesWith(t.by, t.root);
  for (size_t i = t.fresh.size(); i-- > 0;) LLVMInstructionEraseFromParent(t.fresh[i]);
  t.fresh.clear(), t.by = nullptr;
}

// Takes the trials that are cheaper than what they replace, those whose words share parts together or one by one; nothing stays of the others.
bool BlockBits::settle(std::vector<Trial>& trials) {
  auto cheaper = [](unsigned cost, unsigned gain) {
    return cost + 3 <= gain - gain / 4;
  };
  std::vector<size_t> group(trials.size());
  for (size_t i = 0; i < group.size(); ++i) group[i] = i;
  auto find = [&](size_t i) {
    while (group[i] != i) i = group[i] = group[group[i]];
    return i;
  };
  std::unordered_map<LLVMValueRef, size_t> seen;
  for (size_t i = 0; i < trials.size(); ++i) {
    std::vector<LLVMValueRef> todo{trials[i].root};
    while (!todo.empty()) {
      LLVMValueRef x = todo.back();
      todo.pop_back();
      if (const auto [it, first] = seen.try_emplace(x, i); !first) {
        group[find(i)] = find(it->second);
        continue;
      }
      for (int k = 0; k < LLVMGetNumOperands(x); ++k)
        if (LLVMValueRef y = LLVMGetOperand(x, static_cast<unsigned>(k)); inside(y) && movesBits(y)) todo.push_back(y);
    }
  }
  std::map<size_t, std::vector<size_t>> groups;
  for (size_t i = 0; i < trials.size(); ++i) groups[find(i)].push_back(i);
  std::vector<uint8_t> take(trials.size(), 0);
  for (const auto& [_, members] : groups) {
    std::vector<LLVMValueRef> roots;
    unsigned cost = 0;
    for (const size_t i : members) roots.push_back(trials[i].root), cost += trials[i].cost;
    const bool all = cheaper(cost, freed(roots));
    if (all) gained_ += freed(roots) - cost;
    for (const size_t i : members) {
      take[i] = all;
      if (all || members.size() == 1) continue;
      const unsigned gain = freed({trials[i].root});
      if (cheaper(trials[i].cost, gain)) take[i] = 1, gained_ += gain - trials[i].cost;
    }
  }
  bool changed = false;
  for (size_t i = trials.size(); i-- > 0;)
    if (!take[i]) undo(trials[i]);
  for (size_t i = 0; i < trials.size(); ++i)
    if (take[i]) LLVMReplaceAllUsesWith(trials[i].root, trials[i].by), changed = true;
  return changed;
}

// What each value of the block is, in its order, so that no step has to look far back.
void BlockBits::read() {
  ids_.clear(), named_.clear();
  nodes_.resize(1), places_.clear(), bits_.clear(), flags_.clear(), made_.clear(), stands_.clear(), order_.clear(),
      closed_.clear(), compared_.clear();
  for (LLVMValueRef v = LLVMGetFirstInstruction(block_); v; v = LLVMGetNextInstruction(v)) {
    order_.emplace(v, static_cast<uint32_t>(order_.size()));
    if (const unsigned w = widthOf(v); w == 1)
      flag(v);
    else if (w)
      bits(v);
  }
}

// Removes what nobody reads any more.
void BlockBits::sweep() {
  for (LLVMValueRef v = LLVMGetLastInstruction(block_), before; v; v = before) {
    before = LLVMGetPreviousInstruction(v);
    if (!LLVMGetFirstUse(v) && movesBits(v)) LLVMInstructionEraseFromParent(v);
  }
}

bool BlockBits::run(LLVMBasicBlockRef block) {
  block_ = block;
  chosen_.clear();
  unsigned steps = 0;  // that turn a flag into a bit, or a choice into a number
  for (LLVMValueRef v = LLVMGetFirstInstruction(block); v && steps < kWorthwhile; v = LLVMGetNextInstruction(v)) {
    uint64_t c = 0;
    if (widthOf(v) < 8) continue;
    if (is(v, LLVMZExt)) steps += widthOf(LLVMGetOperand(v, 0)) == 1;
    if (is(v, LLVMSelect)) steps += constant(LLVMGetOperand(v, 1), c) || constant(LLVMGetOperand(v, 2), c);
    if (is(v, LLVMOr)) steps += constant(LLVMGetOperand(v, 1), c) && std::has_single_bit(c);
    if (is(v, LLVMAnd)) steps += constant(LLVMGetOperand(v, 1), c) && std::has_single_bit(~c & ones(widthOf(v)));
  }
  if (steps < kWorthwhile) return false;
  read();
  bool changed = false;
  for (LLVMValueRef v = LLVMGetLastInstruction(block); v; v = LLVMGetPreviousInstruction(v))
    if (is(v, LLVMSelect) && widthOf(v) >= 8 && LLVMGetFirstUse(v)) changed |= choice(v);
  if (changed) sweep(), read();
  // The words that somebody reads who does more than move bits, and how many flags become bits on the way to them.
  std::unordered_map<LLVMValueRef, unsigned> flagsIn;
  std::vector<LLVMValueRef> roots;
  for (LLVMValueRef v = LLVMGetFirstInstruction(block); v; v = LLVMGetNextInstruction(v)) {
    const unsigned w = widthOf(v);
    if (!w || closed_.contains(v)) continue;
    unsigned n = w > 1 && (is(v, LLVMSelect) || (is(v, LLVMZExt) && widthOf(LLVMGetOperand(v, 0)) == 1));
    for (int i = 0; i < LLVMGetNumOperands(v); ++i)
      if (const auto it = flagsIn.find(LLVMGetOperand(v, static_cast<unsigned>(i))); it != flagsIn.end())
        n += it->second;
    if (!n) continue;
    flagsIn.emplace(v, std::min(n, 1000u));
    if (w < 8 || n < kWorthwhile) continue;
    for (LLVMUseRef u = LLVMGetFirstUse(v); u; u = LLVMGetNextUse(u))
      if (LLVMValueRef by = LLVMGetUser(u); !inside(by) || !widthOf(by) || closed_.contains(by)) {
        roots.push_back(v);
        break;
      }
  }
  std::vector<Trial> trials;
  for (LLVMValueRef root : roots) {
    const std::vector<Bit> want = bits(root);
    type_ = LLVMTypeOf(root), width_ = widthOf(root), terms_ = 0, failed_ = false;
    LLVMValueRef before = LLVMGetPreviousInstruction(root);
    LLVMPositionBuilderBefore(b_, root);
    now_ = order_.at(root);
    LLVMValueRef by = word(want);
    Trial t = trial(root, before, by);
    if (failed_) undo(t), by = root;
    if (!LLVMIsAConstant(by))
      for (unsigned i = 0; i < want.size(); ++i)
        if (at(want[i]).kind >= Kind::Flag && !(want[i] & 1)) stands_.try_emplace(want[i] >> 1, by, i);
    if (!failed_) trials.push_back(std::move(t));
  }
  if (settle(trials)) sweep(), changed = true;
  return changed;
}

}  // namespace

unsigned foldBits(LLVMModuleRef mod) {
  LLVMBuilderRef b = LLVMCreateBuilderInContext(LLVMGetModuleContext(mod));
  BlockBits work(mod, b);
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f))
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(f); block; block = LLVMGetNextBasicBlock(block))
      work.run(block);
  const unsigned saved = work.gained() + foldTables(mod, b);
  LLVMDisposeBuilder(b);
  return saved;
}

bool hasBits(LLVMModuleRef mod) {
  const auto marked = [](LLVMValueRef f, std::string_view name) {
    return LLVMGetStringAttributeAtIndex(f, LLVMAttributeFunctionIndex, name.data(),
                                         static_cast<unsigned>(name.size())) != nullptr;
  };
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) {
    if (!marked(f, kCycleFunction) && !marked(f, kSlowCycleFunction)) continue;
    unsigned n = 0;
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(f); block; block = LLVMGetNextBasicBlock(block))
      for (LLVMValueRef v = LLVMGetFirstInstruction(block); v; v = LLVMGetNextInstruction(v)) {
        uint64_t c = 0;
        if (is(v, LLVMZExt) && widthOf(LLVMGetOperand(v, 0)) == 1)
          ++n;
        else if (is(v, LLVMSelect) && widthOf(v) >= 8)
          ++n;
        else if (is(v, LLVMStore) && widthOf(LLVMGetOperand(v, 0)) >= 8 && constant(LLVMGetOperand(v, 0), c) &&
                 LLVMGetNextInstruction(v) && LLVMIsATerminatorInst(LLVMGetNextInstruction(v)))
          ++n;
      }
    if (n >= kWorthwhile) return true;
  }
  return false;
}

}  // namespace vams::be
