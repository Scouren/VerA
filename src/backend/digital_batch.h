// The two-state batch: N copies of the design, one per SIMD lane:
// vams_digital.batch_init / batch_eval (runtime/vams_model.h): word k of copy i at
// state[k * stride + i], one uint64 per signal. The design is run the way a cycle-based
// simulator runs it, as straight-line vector code with masks: the continuous assignments
// and `always @*` blocks settle in dependency order; then every clock edge since the last
// call is found (bit 0 of each event-control item against the previous value), the
// processes it triggers run under the mask of the lanes where it occurred (an `if` or `case`
// splits the mask, both sides run), the non-blocking writes are committed, and again until
// no edge is left. Values are two-state: a bit that would be x or z is stored as 0. Only a
// design whose result cannot depend on the order of processes is taken (one writer per
// signal, blocking writes of a clocked process read by that process only); anything else
// (delays, system tasks, memories, reals, primitives, loops, ...) leaves the batch out and
// `why` says what.
#pragma once
#include <array>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "digital_code.h"

namespace vams::be::digital {

struct BatchGen {
  Unit& x;
  const dig::Kernel& img;
  Gen g;
  unsigned W;
  std::string why;
  std::vector<uint32_t> word;  // per object: its state word, or kNone32
  uint32_t words = 0;
  struct Trig {
    uint32_t expr, prevWord;
    uint8_t edge;
  };
  struct Proc {
    uint32_t code = 0, first = 0, last = 0;  // body pcs [first, last)
    enum Kind { Edge, Comb, Init } kind = Edge;
    std::vector<Trig> trigs;
  };
  std::vector<Proc> procs;
  struct Ent {  // something that settles: a continuous assignment or an `always @*`
    bool assign;
    uint32_t id;
  };
  std::vector<Ent> combs;
  std::vector<uint32_t> combWritten;  // what they write
  bool acyclic = true;
  LLVMValueRef state = nullptr, stride = nullptr, idx = nullptr;

  BatchGen(Unit& u, const dig::Kernel& k) : x(u), img(k), g(u, k), W(std::max(1u, u.target.vectorWidth)) {
    g.lanes = W;
    g.vt = LLVMVectorType(x.i64, W);
    g.batchWord = [this](uint32_t o) {
      return o < word.size() ? word[o] : kNone32;
    };
    g.batchLoad = [this](uint32_t o) {
      return Val{loadWord(word[g.rep(o)]), g.cv(0)};
    };
  }
  bool refuse(std::string w);

  // ---- which designs ----
  // An object the batch can hold, given a word on first use.
  bool hold(uint32_t o);
  bool exprOk(uint32_t e, std::vector<uint32_t>& reads);
  bool lvalOk(uint32_t l, std::vector<uint32_t>& writes);
  // The body of a process, pcs [first, last): forward jumps only.
  bool bodyOk(uint32_t k, uint32_t first, uint32_t last, std::vector<uint32_t>& reads, std::vector<uint32_t>& blocking,
              std::vector<uint32_t>& nba);
  bool analyse(const DigitalModelSpec& model);

  // ---- code ----
  LLVMBuilderRef B() const { return x.b; }
  LLVMValueRef wordPtr(uint32_t w);
  LLVMValueRef loadWord(uint32_t w);
  void storeWord(uint32_t w, LLVMValueRef v);
  LLVMValueRef ones();
  LLVMValueRef orMask(LLVMValueRef a, LLVMValueRef b) { return !a ? b : !b ? a : LLVMBuildOr(B(), a, b, ""); }
  LLVMValueRef any(LLVMValueRef m);  // some lane of an i1 vector is set
  // Two-state: the bits of a value that are a known 1.
  LLVMValueRef bits(Val v, uint32_t w) { return g.And(g.And(v.a, g.Not(v.b)), g.cv(Gen::maskOf(w))); }
  // The lanes of `mask` (null: all) take `nv`.
  void put(uint32_t o, LLVMValueRef nv, LLVMValueRef mask);
  // The parts of an lvalue, least significant first: (object, low bit, width).
  void parts(uint32_t l, std::vector<std::array<uint32_t, 3>>& out);
  struct Shadow {
    LLVMValueRef val, bits;
  };
  std::unordered_map<uint32_t, Shadow> shadows;
  std::vector<uint32_t> shadowOrder;
  void write(uint32_t l, LLVMValueRef v, LLVMValueRef mask, bool nba);
  void commit();
  // A body under `entry` (null: every lane): forward jumps in pc order, each pc under the
  // lanes that reach it.
  void body(const Proc& p, LLVMValueRef entry);
  void settleOnce();
  // Settles in the current block; leaves the builder at its end.
  void settle(LLVMValueRef fnv, LLVMValueRef errSlot);
  // Bit 0 of an event-control item, two-state.
  LLVMValueRef bit0(uint32_t e) { return bits(g.ex(e), 1); }

  // init (eval false) or eval: `uint32_t f(uint64_t n, uint64_t stride, uint64_t* state)`.
  LLVMValueRef function(const std::string& name, bool eval);
  // Non-blocking writes of the processes of one edge: per target, value and written bits in
  // allocas (a process may be skipped), committed together after all of them ran.
  std::unordered_map<uint32_t, std::pair<LLVMValueRef, LLVMValueRef>> slots;
  std::vector<uint32_t> slotOrder;
  LLVMValueRef entryAlloca(LLVMValueRef fnv, const char* name);
  void stash(LLVMValueRef fnv);
  // The allocas are cleared before the processes run (stores at the start of each pass).
  void flush();
};

}  // namespace vams::be::digital
