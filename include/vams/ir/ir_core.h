// The IR core shared by every mid-level dialect (AMIR for analog, DMIR for digital).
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
// dataflow solver below work from that table, so they serve every dialect unchanged.
#pragma once
#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "vams/base/flat_index.h"
#include "vams/base/hash.h"
#include "vams/base/types.h"

namespace vams {
namespace ir {

// How an operand slot is to be interpreted (see defs/amir_ops.def for the legend).
enum class Operand : uint8_t {
  X,   // unused
  V,   // value: id of a value-producing instruction that dominates this use
  O,   // optional value (kNone32 = absent)
  L,   // block
  R,   // reference to another instruction that is not a value use (e.g. a contribution)
  // The rest are dialect-defined immediates; the core only prints and bounds-checks them.
  K, P, N, B, S, G,
  T,   // system task (defs/systasks.def)
  U,   // raw unsigned immediate (flags); kNone32 = absent
  M,   // memory variable slot (AMIR)
  F    // branch-flow unknown (AMIR)
};
// Pure: a value without side effects (may be merged and removed). Value: a value that is
// not pure (a read of something an effect can change): kept, never merged.
enum OpFlag : uint8_t { Pure = 1, Effect = 2, Term = 4, Value = 8 };
struct OpInfo {
  std::string_view name, mnemonic;
  Operand a, b, c;
  uint8_t flags;
};

struct Inst {
  uint8_t op = 0;
  Type type = Type::Void;
  uint16_t flags = 0;
  uint32_t a = kNone32, b = kNone32, c = kNone32;
};
static_assert(sizeof(Inst) == 16, "an IR instruction is 16 bytes");
// Inst::flags.
constexpr uint16_t kPinned = 1;   // never removed (e.g. the canonical zero)
// kTangent: the instruction was created by the autodiff pass and computes nothing but a
// derivative; no value the model itself defines goes through it. Its rounding is
// therefore not pinned by the language: the back end may give exactly these
// instructions LLVM's `contract` flag, so that a tangent `mul` feeding a tangent
// `add`/`sub` becomes one fused multiply-add (one rounding instead of two), while every
// model value keeps strict IEEE arithmetic. The flag means "all requests for this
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

// The control-flow core: the first four ops of every dialect, in this order.
constexpr uint8_t kOpPhi = 0, kOpBr = 1, kOpCondBr = 2, kOpRet = 3;

struct Block {
  uint32_t first = 0, count = 0;
  uint32_t pred[2] = {kNone32, kNone32};   // structured control flow: at most two
};
struct Body {
  std::vector<Inst> insts;
  std::vector<Block> blocks;
  std::vector<uint32_t> origin;   // side table: instruction -> AST node
  size_t bytesUsed() const { return insts.size() * sizeof(Inst) + blocks.size() * sizeof(Block) + origin.size() * 4; }
};
struct Dialect {
  std::string_view name;
  const OpInfo* ops;
  uint8_t numOps;
  const OpInfo& info(uint8_t op) const { return ops[op]; }
  bool isValue(const Inst& i) const { return (ops[i.op].flags & (Pure | Value)) != 0; }
};

// Appends blocks in layout order. With `cse`, structurally identical pure instructions
// in the same block (or leaf instructions of the entry block) are merged on the fly.
// A merge keeps kTangent only if both the existing instruction and the request have it.
class Builder {
 public:
  Builder(Body& body, const Dialect& dialect, bool cse);
  // The value-numbering tables go back to a per-thread pool: every pass rebuilds every
  // module through a new Builder, and growing two tables from nothing each time cost
  // more than the numbering itself.
  ~Builder();
  Builder(Builder&&) = default;
  Builder(const Builder&) = default;
  uint32_t startBlock(uint32_t pred0 = kNone32, uint32_t pred1 = kNone32);
  uint32_t currentBlock() const { return static_cast<uint32_t>(body_.blocks.size() - 1); }
  uint32_t emit(uint8_t op, Type type, uint32_t a = kNone32, uint32_t b = kNone32, uint32_t c = kNone32, uint32_t origin = 0,
                uint16_t flags = 0);
  Body& body() { return body_; }

 private:
  // Value numbering: hash of {op, type, a, b, c} -> instruction id. The instruction
  // array itself is the key storage, so a table entry is one control byte and one id.
  static uint64_t keyHash(uint8_t op, Type type, uint32_t a, uint32_t b, uint32_t c) {
    return mix64((((uint64_t(op) << 40) | (uint64_t(type) << 32) | a) * 0x9e3779b97f4a7c15ull) ^ ((uint64_t(b) << 32) | c));
  }
  uint64_t hashOf(uint32_t id) const {
    const Inst& i = body_.insts[id];
    return keyHash(i.op, i.type, i.a, i.b, i.c);
  }
  Body& body_;
  const Dialect& dialect_;
  bool cse_;
  FlatIndex local_, entry_;   // current block, and entry-block leaves
};

// Successors of a block, read from its terminator. Returns how many (0..2).
int successors(const Body& body, uint32_t block, uint32_t out[2]);
// dom[b] = bit set of the blocks that dominate b (b included). Solved with dataflow.h.
std::vector<std::vector<uint64_t>> dominators(const Body& body);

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
// Removes pure instructions nothing depends on; compacts and renumbers. Returns the count.
uint32_t removeDeadCode(Body& body, const Dialect& dialect);
uint64_t fingerprint(const Body& body);

}  // namespace ir
}  // namespace vams
