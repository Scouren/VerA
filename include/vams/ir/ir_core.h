// The IR core of the mid-level dialects (today one: AMIR, for analog behaviour).
//
// A body is a control-flow graph in SSA form:
//   * Inst is a fixed 16 bytes {op u8, type u8, flags u16, a u32, b u32, c u32}. An
//     instruction is identified by its index; a value use is just that 4-byte index.
//   * A block is a contiguous run of instructions ending in exactly one terminator.
//   * Source locations are not in the instruction: `origin` is a parallel side table,
//     read only when a diagnostic needs it.
//
// A dialect is nothing more than an op table (name, mnemonic, operand schema, flags)
// generated from a .def file. The verifier, printer, dead-code elimination and the
// dominator tree below work from that table, so they serve every dialect unchanged.
#pragma once
#include <array>
#include <bit>
#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "vams/base/hash.h"
#include "vams/base/id_table.h"
#include "vams/base/types.h"

namespace vams {
namespace ir {

// How an operand slot is to be interpreted (see defs/amir_ops.def for the legend).
enum class Operand : uint8_t {
  X,  // unused
  V,  // value: id of a value-producing instruction that dominates this use
  O,  // optional value (kNone32 = absent)
  L,  // block
  R,  // reference to another instruction that is not a value use (e.g. a contribution)
  // The rest are dialect-defined immediates; the core only prints and bounds-checks them.
  K,
  P,
  N,
  B,
  S,
  T,  // system task (defs/systasks.def)
  U,  // raw unsigned immediate (flags); kNone32 = absent
  M,  // memory variable slot (AMIR)
  F   // branch-flow unknown (AMIR)
};
// Pure: a value without side effects (may be merged and removed). Value: a value that is
// not pure (a read of something an effect can change): kept, never merged.
enum OpFlag : uint8_t { Pure = 1, Effect = 2, Term = 4, Value = 8 };
struct OpInfo {
  std::string_view name, mnemonic;
  Operand a, b, c;
  uint8_t flags;
};

// What the passes ask about an op, as one byte per op: computed from the op table by the
// C++ compiler, so that a loop over instructions indexes a table instead of comparing
// operand kinds.
enum OpTrait : uint8_t {
  kRefA = 1,
  kRefB = 2,
  kRefC = 4,      // this slot names an instruction (V, O or R)
  kNumbered = 8,  // takes part in value numbering: pure, and not a phi
  kLeaf = 16,     // has no value operand
  kRoot = 32,     // not pure: dead-code elimination keeps it
};
template <size_t N>
consteval std::array<uint8_t, N> opTraits(const OpInfo (&ops)[N], size_t phi) {
  std::array<uint8_t, N> t{};
  auto ref = [](Operand k) {
    return k == Operand::V || k == Operand::O || k == Operand::R;
  };
  for (size_t i = 0; i < N; ++i) {
    const OpInfo& oi = ops[i];
    bool pure = (oi.flags & Pure) != 0;
    bool leaf =
        oi.a != Operand::V && oi.b != Operand::V && oi.c != Operand::V && oi.b != Operand::O && oi.c != Operand::O;
    t[i] = static_cast<uint8_t>((ref(oi.a) ? kRefA : 0) | (ref(oi.b) ? kRefB : 0) | (ref(oi.c) ? kRefC : 0) |
                                (pure && i != phi ? kNumbered : 0) | (leaf ? kLeaf : 0) | (pure ? 0 : kRoot));
  }
  return t;
}

struct Inst {
  uint8_t op = 0;
  Type type = Type::Void;
  uint16_t flags = 0;
  uint32_t a = kNone32, b = kNone32, c = kNone32;
};
static_assert(sizeof(Inst) == 16, "an IR instruction is 16 bytes");
// Inst::flags.
constexpr uint16_t kPinned = 1;  // never removed (e.g. the canonical zero)
// kTangent: the instruction was created by the autodiff pass and computes nothing but a
// derivative; no value the model itself defines goes through it, so no domain error is
// reported for it. (Its arithmetic is as strict as a value's: Unit::fp.) The flag means "all requests for this
// instruction were tangents": when value numbering merges a tangent with an instruction
// the model also computes, Builder::emit clears it. It takes no part in instruction
// identity (two instructions that differ only in flags are the same value), passes
// that rebuild a body must carry it over (rebuildAmir does), and dead-code elimination
// keeps it.
constexpr uint16_t kTangent = 2;
// kInitialTask (AMIR `systask`): the task is in an analog initial block (LRM 5.2.1), so a
// report names initialization in place of the time (LRM 9.7.1, 9.7.3).
constexpr uint16_t kInitialTask = 4;
// kMonitorEmit (AMIR `systask` of $monitor / $fmonitor): the check at the end of the body
// that reports a changed argument list (LRM 9.4.1); the statement itself only arms it.
constexpr uint16_t kMonitorEmit = 8;
// kDdxKept (AMIR `callop ddx`): expandDdx leaves the call: only observers see its value, or it has no rule for
// what the call differentiates.
constexpr uint16_t kDdxKept = 16;
// kToldLater (AMIR `systask`): an iterate only notes that the statement was reached; the observer of the accepted
// point makes the text (splitObservers).
constexpr uint16_t kToldLater = 32;
// kFirstPointTask (AMIR `systask`, --emit=core): it prints at the first accepted point alone, which the device cannot know (coreModule).
constexpr uint16_t kFirstPointTask = 64;

// The control-flow core: the first four ops of every dialect, in this order.
constexpr uint8_t kOpPhi = 0, kOpBr = 1, kOpCondBr = 2, kOpRet = 3;

struct Block {
  uint32_t first = 0, count = 0;
  uint32_t pred[2] = {kNone32, kNone32};  // structured control flow: at most two
};
struct Body {
  std::vector<Inst> insts;
  std::vector<Block> blocks;
  std::vector<uint32_t> origin;  // side table: instruction -> AST node
  size_t bytesUsed() const { return insts.size() * sizeof(Inst) + blocks.size() * sizeof(Block) + origin.size() * 4; }
};
struct Dialect {
  std::string_view name;
  const OpInfo* ops;
  uint8_t numOps;
  const uint8_t* traits;  // OpTrait bits per op
  const OpInfo& info(uint8_t op) const { return ops[op]; }
  bool isValue(const Inst& i) const { return (ops[i.op].flags & (Pure | Value)) != 0; }
};

// Appends blocks in layout order. With `cse`, structurally identical pure instructions
// are merged on the fly where the first one dominates the second.
// A merge keeps kTangent only if both the existing instruction and the request have it.
//
// Value numbering is one table for the whole body (IdTable: hash of {op, type, a, b, c} ->
// instruction id; the instruction array is the key storage). An entry may be reused if it
// is in the current block or in one that dominates it (blocks are laid out so that only a
// loop's back edge goes backwards: a block's dominators are known when it starts). Any
// other entry is overwritten in place.
class Builder {
 public:
  // `expected`: about how many instructions will be emitted (sizes the table).
  Builder(Body& body, const Dialect& dialect, bool cse, size_t expected = 128);
  Builder(const Builder&) = delete;
  Builder& operator=(const Builder&) = delete;
  ~Builder();
  uint32_t startBlock(uint32_t pred0 = kNone32, uint32_t pred1 = kNone32);
  uint32_t currentBlock() const { return static_cast<uint32_t>(body_.blocks.size() - 1); }
  uint32_t emit(uint8_t op, Type type, uint32_t a = kNone32, uint32_t b = kNone32, uint32_t c = kNone32,
                uint32_t origin = 0, uint16_t flags = 0) {
    const Key key = keyOf(op, type, a, b, c);
    const uint8_t traits = traits_[op];
    const uint32_t id = static_cast<uint32_t>(body_.insts.size());
    if (traits & numbered_) {
      Inst* insts = body_.insts.data();
      uint32_t& slot = table_.probe(hashOf(key), [&](uint32_t i) { return keyOf(insts[i]) == key; });
      const uint32_t found = slot;
      if (found != IdTable::kEmpty && (found >= blockFirst_ || found < entryEnd_ || dominated(found))) {
        // One instruction now serves both requests: it stays a tangent only if both are.
        insts[found].flags &= static_cast<uint16_t>(flags | static_cast<uint16_t>(~kTangent));
        return found;
      }
      slot = id;
      append(key, flags, origin);
      if (found == IdTable::kEmpty) table_.added([this](uint32_t i) { return hashOf(keyOf(body_.insts[i])); });
      return id;
    }
    append(key, flags, origin);
    return id;
  }
  Body& body() { return body_; }

 private:
  // An instruction as two machine words without its flags, which are not part of its identity.
  struct Key {
    uint64_t lo, hi;
    bool operator==(const Key& o) const { return ((lo ^ o.lo) | (hi ^ o.hi)) == 0; }
  };
  using Words = std::array<uint64_t, 2>;
  // Built with shifts, not by writing the fields and reading them back as words: a load
  // that spans several smaller stores still in flight waits for all of them.
  static Key keyOf(uint8_t op, Type type, uint32_t a, uint32_t b, uint32_t c) {
    if constexpr (std::endian::native == std::endian::little)
      return Key{uint64_t(op) | (uint64_t(static_cast<uint8_t>(type)) << 8) | (uint64_t(a) << 32),
                 uint64_t(b) | (uint64_t(c) << 32)};
    else
      return keyOf(Inst{.op = op, .type = type, .flags = 0, .a = a, .b = b, .c = c});
  }
  static constexpr uint64_t flagWord(uint16_t flags) {
    return std::bit_cast<Words>(Inst{.op = 0, .type = Type{}, .flags = flags, .a = 0, .b = 0, .c = 0})[0];
  }
  static Key keyOf(const Inst& i) {
    static constexpr uint64_t kIdentity = ~flagWord(0xFFFF);
    Words w;
    std::memcpy(&w, &i, sizeof(w));
    return Key{w[0] & kIdentity, w[1]};
  }
  static uint64_t hashOf(const Key& k) { return ((k.lo * 0x9e3779b97f4a7c15ull) ^ k.hi) * 0xd6e8feb86659fd93ull; }
  void append(const Key& key, uint16_t flags, uint32_t origin) {
    uint64_t extra = 0;
    if constexpr (std::endian::native == std::endian::little)
      extra = uint64_t(flags) << 16;
    else
      extra = flagWord(flags);
    body_.insts.push_back(std::bit_cast<Inst>(Words{key.lo | extra, key.hi}));
    body_.origin.push_back(origin);
    ++body_.blocks.back().count;
  }
  Body& body_;
  const uint8_t* traits_;
  uint8_t numbered_;         // kNumbered, or 0 without cse
  uint32_t blockFirst_ = 0;  // first instruction of the current block
  uint32_t entryEnd_ = 0;    // end of the entry block, which dominates every other, once it has ended
  // Is the block of instruction `id`, one of an earlier block, a dominator of the current block?
  bool dominated(uint32_t id) const;
  static constexpr uint32_t kDominates = 1u << 31;
  std::vector<uint32_t>
      above_;  // per block its immediate dominator (the entry: itself), and kDominates if it dominates the current one; empty while there is only the entry
  static constexpr uint32_t kStride = 16;
  std::vector<uint32_t> blockAt_;  // the block of every kStride-th instruction
  IdTable table_;
};

// Successors of a block, read from its terminator. Returns how many (0..2).
int successors(const Body& body, uint32_t block, uint32_t out[2]);
// The dominator tree of a body's blocks (Cooper, Harvey, Kennedy: "A simple, fast dominance algorithm") or, with
// `reverse`, of the postdominators: its root is block blocks.size(), a virtual exit after every block without successors.
// Linear in practice: a module flattened from a large hierarchy has a hundred thousand blocks.
struct Dominators {
  std::vector<uint32_t>
      idom;  // per block its immediate dominator; the root: itself; not reached from the root: kNone32
  std::vector<uint32_t> in, out;  // a block's subtree is what has its `in` in [in, out)
  explicit Dominators(const Body& body, bool reverse = false);
  bool reached(uint32_t v) const { return idom[v] != kNone32; }
  bool dominates(uint32_t a, uint32_t b) const {
    return a == b || (reached(a) && reached(b) && in[a] <= in[b] && in[b] < out[a]);
  }
};

// Dialect hooks for the generic algorithms.
struct DialectHooks {
  // Upper bound (exclusive) for an immediate operand of this kind, or kNone32 = unchecked.
  std::function<uint32_t(Operand)> limit;
  // Appends the textual form of an immediate operand.
  std::function<void(Operand, uint32_t, const Inst&, std::string&)> print;
};

// Structural verification: block layout, terminators, phi placement, operand kinds,
// SSA dominance. The error names the offending instruction and the rule it breaks.
std::expected<void, std::string> verify(const Body& body, const Dialect& dialect, const DialectHooks& hooks);
void print(const Body& body, const Dialect& dialect, const DialectHooks& hooks, int indent, std::string& out);
// Removes pure instructions nothing depends on (kPinned ones stay); compacts and
// renumbers. Returns the count.
uint32_t removeDeadCode(Body& body, const Dialect& dialect);
// The same from `body` into `out`, another body, whose tables get exactly the size they need.
uint32_t removeDeadCode(const Body& body, const Dialect& dialect, Body& out);
uint64_t fingerprint(const Body& body);

}  // namespace ir
}  // namespace vams
