// Yosys RTLIL text for a digital-only design (--emit=rtlil). docs/notes/rtlil.md says
// what is written for each construct and why; tools/rtlil_check.py reads it back.
//
//   signal          wire (a port carries its position in the module header)
//   expression      cells ($and, $not, $mux, $eq, ...) driving generated wires
//   assign          the cells of its value and one `connect`
//   always          one `process`: a `switch` per `if`, then `sync posedge|negedge` rules
//                   (clocked) or `sync always` (combinational), each updating the written
//                   signals from the process's temporaries
//   initial         evaluated here; the result is an `init` attribute on the wire
//   instance        a cell whose type is the child module
//
// Three things in this file are not obvious from the output:
//
// 1. Widths. DMIR computes on 32-bit two's-complement integers and a write keeps bit 0.
//    Emitting every operation 32 bits wide would be correct and unreadable, so each value
//    gets (a) a range, the narrowest signed or unsigned width that holds every value it
//    can take (`Rep`, forwards), and (b) a demand, the number of low bits its users look
//    at (backwards). It is emitted with min(range, demand) bits. Operations whose low
//    bits depend only on the low bits of their operands (+ - * ~ & | ^ and unary -) may be
//    cut to the demand; the others (comparisons, !, &&, ||, /, %, conditions) get their
//    operands at the full range. `q <= ~q` is therefore one 1-bit `$not`.
//
// 2. Processes are single-assignment. An RTLIL `case` runs all its `assign`s before its
//    `switch`es, whatever the order in the text, so statements cannot simply be copied
//    in source order. Instead every `if` gets a fresh temporary for each signal one of
//    its arms changes: the arms assign it, the enclosing case assigns the value from
//    before the `if` when an arm leaves the signal alone, and code after the `if` reads
//    the temporary. A blocking write is a substitution (later reads in the process see
//    the value), a non-blocking write only changes what the signal becomes at the end.
//    Every temporary is assigned in one place, so the text has one meaning in any order.
//
// 3. Nothing is written unless everything can be: refusals are diagnostics.
#include "vams/backend/rtlil.h"

#include <algorithm>
#include <bit>
#include <map>

namespace vams {
namespace {

// ---- sigspecs -------------------------------------------------------------------------------
constexpr uint32_t kConst = kNone32;

constexpr uint32_t maskOf(uint32_t width) { return width >= 32 ? 0xFFFFFFFFu : (1u << width) - 1; }

struct Chunk {
  uint32_t wire = kConst;   // index into Module::wires, or kConst
  uint32_t offset = 0;      // first bit of the wire
  uint32_t width = 0;
  uint32_t value = 0;       // the bits of a constant (width <= 32)
  bool operator==(const Chunk&) const = default;
};
struct Sig {
  std::vector<Chunk> chunks;   // least significant first, always merged (see append)
  uint32_t width() const {
    uint32_t w = 0;
    for (const Chunk& c : chunks) w += c.width;
    return w;
  }
  bool operator==(const Sig&) const = default;
};

// Adds `c` on the most significant side, merging it with its neighbour when they form
// one constant or one contiguous slice, so that equal signals compare equal.
void append(Sig& s, Chunk c) {
  if (c.width == 0) return;
  if (c.wire == kConst) c.value &= maskOf(c.width);
  if (!s.chunks.empty()) {
    Chunk& top = s.chunks.back();
    if (c.wire == kConst && top.wire == kConst && top.width + c.width <= 32) {
      top.value |= c.value << top.width;
      top.width += c.width;
      return;
    }
    if (c.wire != kConst && top.wire == c.wire && top.offset + top.width == c.offset) {
      top.width += c.width;
      return;
    }
  }
  s.chunks.push_back(c);
}
Sig constSig(uint32_t value, uint32_t width) {
  Sig s;
  append(s, Chunk{kConst, 0, width, value});
  return s;
}
Sig wireSig(uint32_t wire, uint32_t width) {
  Sig s;
  append(s, Chunk{wire, 0, width, 0});
  return s;
}
Sig lowBits(const Sig& s, uint32_t n) {
  Sig r;
  for (Chunk c : s.chunks) {
    if (n == 0) break;
    c.width = std::min(c.width, n);
    n -= c.width;
    append(r, c);
  }
  return r;
}
// `s` as an n-bit value: cut, or extended with zeros or with copies of its top bit.
Sig resize(const Sig& s, uint32_t n, bool isSigned) {
  uint32_t w = s.width();
  if (n <= w) return lowBits(s, n);
  Sig r = s;
  Chunk top = s.chunks.back();
  if (!isSigned) {
    append(r, Chunk{kConst, 0, n - w, 0});
  } else if (top.wire == kConst) {
    append(r, Chunk{kConst, 0, n - w, (top.value >> (top.width - 1)) & 1 ? 0xFFFFFFFFu : 0u});
  } else {
    for (uint32_t k = w; k < n; ++k) append(r, Chunk{top.wire, top.offset + top.width - 1, 1, 0});
  }
  return r;
}

// ---- the module being written -----------------------------------------------------------------
struct Wire {
  std::string name;               // final for signals and cell outputs; set late for process temporaries
  uint32_t width = 1;
  PortDir dir = PortDir::None;
  uint32_t port = 0;              // 1-based position in the module header
  int init = -1;                  // 0 / 1 from an `initial`, -1 = none
  uint32_t tempOf = kNone32;      // process temporary of this signal ...
  uint32_t slot = 0;              // ... and its place among them (decides its number)
};
struct Cell {
  std::string type, name;
  std::vector<std::pair<const char*, uint32_t>> params;
  std::vector<std::pair<std::string, Sig>> ports;
};
struct Connect {
  Sig lhs, rhs;
};
struct Switch;
struct Case {
  bool isDefault = false;                       // `case` without a value: taken when no other is
  std::vector<std::pair<Sig, Sig>> actions;     // assign lhs rhs
  std::vector<Switch> switches;
  bool empty() const { return actions.empty() && switches.empty(); }
};
struct Switch {
  Sig signal;
  std::vector<Case> cases;
};
struct Process {
  std::string name;
  Case root;
  std::vector<HEvent> syncs;                       // the edges of a clocked process; empty: `sync always`
  std::vector<std::pair<uint32_t, Sig>> updates;   // signal <- temporary, under every sync rule
};

// ---- value ranges (see the file comment, 1.) ---------------------------------------------------
// The values an instruction can take, as the narrowest width that represents all of them:
// [0, 2^w) when unsigned, [-2^(w-1), 2^(w-1)) when signed. {32, signed} is "any".
struct Rep {
  uint8_t w = 32;
  bool isSigned = true;
};
constexpr Rep unsignedRep(uint32_t w) { return w > 31 ? Rep{32, true} : Rep{static_cast<uint8_t>(w), false}; }
constexpr Rep signedRep(uint32_t w) { return Rep{static_cast<uint8_t>(std::min<uint32_t>(w, 32)), true}; }
constexpr uint32_t signedWidth(Rep r) { return r.isSigned ? r.w : r.w + 1u; }   // <= 32: unsigned reps stop at 31
constexpr Rep join(Rep a, Rep b) {   // either value
  return !a.isSigned && !b.isSigned ? unsignedRep(std::max(a.w, b.w)) : signedRep(std::max(signedWidth(a), signedWidth(b)));
}

Rep rangeOf(const ir::Inst& in, const std::vector<Rep>& r) {
  auto both = [&](auto unsignedRule, auto signedRule) {
    Rep a = r[in.a], b = r[in.b];
    return !a.isSigned && !b.isSigned ? unsignedRep(unsignedRule(uint32_t(a.w), uint32_t(b.w))) : signedRep(signedRule(signedWidth(a), signedWidth(b)));
  };
  auto maxOf = [](uint32_t x, uint32_t y) { return std::max(x, y); };
  auto minOf = [](uint32_t x, uint32_t y) { return std::min(x, y); };
  auto maxPlus1 = [](uint32_t x, uint32_t y) { return std::max(x, y) + 1; };
  auto sum = [](uint32_t x, uint32_t y) { return x + y; };
  switch (static_cast<DOp>(in.op)) {
    case DOp::Const: {
      uint32_t k = in.a;
      return static_cast<int32_t>(k) >= 0 ? unsignedRep(std::max(1, static_cast<int>(std::bit_width(k)))) : signedRep(33u - static_cast<uint32_t>(std::countl_one(k)));
    }
    case DOp::ReadSig:
    case DOp::LogNot:
    case DOp::CmpLt:
    case DOp::CmpLe:
    case DOp::CmpGt:
    case DOp::CmpGe:
    case DOp::CmpEq:
    case DOp::CmpNe:
    case DOp::LogAnd:
    case DOp::LogOr: return unsignedRep(1);
    case DOp::Neg: return signedRep(r[in.a].w + 1u);   // unsigned: (-2^w, 0]; signed: (-2^(w-1), 2^(w-1)]
    case DOp::BitNot: return r[in.a].isSigned ? r[in.a] : signedRep(r[in.a].w + 1u);   // ~x = -x - 1
    case DOp::Add: return both(maxPlus1, maxPlus1);
    case DOp::Sub: {
      Rep a = r[in.a], b = r[in.b];   // unsigned - unsigned is in (-2^wb, 2^wa)
      return signedRep((!a.isSigned && !b.isSigned ? std::max<uint32_t>(a.w, b.w) : std::max(signedWidth(a), signedWidth(b))) + 1);
    }
    case DOp::Mul: return both(sum, sum);
    case DOp::Div: return both([](uint32_t x, uint32_t) { return x; }, [](uint32_t x, uint32_t) { return x + 1; });   // -(-2^(w-1)) needs one more bit
    case DOp::Mod: return both(minOf, minOf);   // |a % b| <= |a| and < |b|, with the sign of a
    case DOp::BitAnd: {
      Rep a = r[in.a], b = r[in.b];
      if (!a.isSigned && !b.isSigned) return unsignedRep(std::min(a.w, b.w));
      if (!a.isSigned) return a;   // a non-negative operand bounds the result
      if (!b.isSigned) return b;
      return signedRep(std::max(a.w, b.w));
    }
    case DOp::BitOr:
    case DOp::BitXor: return both(maxOf, maxOf);
    case DOp::Select: return join(r[in.b], r[in.c]);
    default: return Rep{};   // anything else: all 32 bits
  }
}

// What the emitter does with each DMIR op. EXTEND(dmir-op): a new op needs a row here
// (the switch is exhaustive) and its value in `constantValue` below.
enum class Shape : uint8_t { Control, Phi, Const, Read, Local1, Local2, Truth1, Truth2, Compare, DivMod, Select, Write };
struct OpRule {
  Shape shape;
  const char* cell;
};
constexpr OpRule ruleOf(DOp op) {
  switch (op) {
    case DOp::Phi: return {Shape::Phi, nullptr};
    case DOp::Br:
    case DOp::CondBr:
    case DOp::Ret: return {Shape::Control, nullptr};
    case DOp::Const: return {Shape::Const, nullptr};
    case DOp::ReadSig: return {Shape::Read, nullptr};
    case DOp::Neg: return {Shape::Local1, "$neg"};
    case DOp::BitNot: return {Shape::Local1, "$not"};
    case DOp::LogNot: return {Shape::Truth1, "$logic_not"};
    case DOp::Add: return {Shape::Local2, "$add"};
    case DOp::Sub: return {Shape::Local2, "$sub"};
    case DOp::Mul: return {Shape::Local2, "$mul"};
    case DOp::BitAnd: return {Shape::Local2, "$and"};
    case DOp::BitOr: return {Shape::Local2, "$or"};
    case DOp::BitXor: return {Shape::Local2, "$xor"};
    case DOp::Div: return {Shape::DivMod, "$div"};
    case DOp::Mod: return {Shape::DivMod, "$mod"};
    case DOp::CmpLt: return {Shape::Compare, "$lt"};
    case DOp::CmpLe: return {Shape::Compare, "$le"};
    case DOp::CmpGt: return {Shape::Compare, "$gt"};
    case DOp::CmpGe: return {Shape::Compare, "$ge"};
    case DOp::CmpEq: return {Shape::Compare, "$eq"};
    case DOp::CmpNe: return {Shape::Compare, "$ne"};
    case DOp::LogAnd: return {Shape::Truth2, "$logic_and"};
    case DOp::LogOr: return {Shape::Truth2, "$logic_or"};
    case DOp::Select: return {Shape::Select, "$mux"};
    case DOp::WriteBlocking:
    case DOp::WriteNonBlocking: return {Shape::Write, nullptr};
    case DOp::Count_:
    case DOp::None_: break;
  }
  return {Shape::Control, nullptr};
}

// The value of a pure op on constants, with the arithmetic of the compiled model
// (DigitalFn::process in llvm_codegen.cpp): 32-bit wrap-around, division by zero is 0.
int32_t constantValue(DOp op, int32_t a, int32_t b, int32_t c) {
  uint32_t ua = static_cast<uint32_t>(a), ub = static_cast<uint32_t>(b);
  switch (op) {
    case DOp::Neg: return static_cast<int32_t>(0u - ua);
    case DOp::LogNot: return a == 0;
    case DOp::BitNot: return ~a;
    case DOp::Add: return static_cast<int32_t>(ua + ub);
    case DOp::Sub: return static_cast<int32_t>(ua - ub);
    case DOp::Mul: return static_cast<int32_t>(ua * ub);
    case DOp::Div: return b == 0 ? 0 : static_cast<int32_t>(static_cast<int64_t>(a) / static_cast<int64_t>(b));
    case DOp::Mod: return b == 0 ? 0 : static_cast<int32_t>(static_cast<int64_t>(a) % static_cast<int64_t>(b));
    case DOp::CmpLt: return a < b;
    case DOp::CmpLe: return a <= b;
    case DOp::CmpGt: return a > b;
    case DOp::CmpGe: return a >= b;
    case DOp::CmpEq: return a == b;
    case DOp::CmpNe: return a != b;
    case DOp::LogAnd: return a != 0 && b != 0;
    case DOp::LogOr: return a != 0 || b != 0;
    case DOp::BitAnd: return a & b;
    case DOp::BitOr: return a | b;
    case DOp::BitXor: return a ^ b;
    case DOp::Select: return a != 0 ? b : c;
    case DOp::Phi:
    case DOp::Br:
    case DOp::CondBr:
    case DOp::Ret:
    case DOp::Const:
    case DOp::ReadSig:
    case DOp::WriteBlocking:
    case DOp::WriteNonBlocking:
    case DOp::Count_:
    case DOp::None_: break;
  }
  return 0;
}

struct Design {
  const Hir& hir;
  const Ast& ast;
  const StringInterner& strings;
  DiagSink& diags;
  bool refused = false;

  std::string str(Symbol s) const { return std::string(strings.str(s)); }
  // "RTLIL cannot say this": VA0903.
  DiagSink::Builder refuse(DiagSpan where, const std::string& what) {
    refused = true;
    DiagSink::Builder b = diags.report(DiagId::BackendFailed, where);
    b.arg("RTLIL cannot express " + what);
    return b;
  }
  // "RTLIL could, this emitter does not yet": VA0902.
  DiagSink::Builder notYet(DiagSpan where, const std::string& what) {
    refused = true;
    DiagSink::Builder b = diags.report(DiagId::Unimplemented, where);
    b.arg("RTLIL output for " + what);
    return b;
  }
};

class Module {
 public:
  Module(Design& design, const HModule& h, const DmirModule& d) : D(design), h_(h), d_(d) {}

  void build();
  void print(bool top, std::string& out) const;

 private:
  friend class ProcessEmitter;

  uint32_t signalCount() const { return static_cast<uint32_t>(d_.signals.size()); }
  std::string signalName(uint32_t s) const { return D.str(d_.signals[s]); }
  DiagSpan at(NodeId node) const { return tokenSpan(D.ast, node); }
  DiagSpan keyword(NodeId node) const { return DiagSpan::token(D.ast.mainToken(node)); }

  // A process temporary of `signal`. Slots are reserved (reserveSlots) before the code
  // that may need them is translated, so an outer `if` numbers before an inner one;
  // the wire itself is only made when the slot is used.
  uint32_t reserveSlots(uint32_t count) {
    uint32_t first = slots_;
    slots_ += count;
    return first;
  }
  Sig temp(uint32_t signal, uint32_t slot) {
    Wire w;
    w.tempOf = signal;
    w.slot = slot;
    wires_.push_back(std::move(w));
    return wireSig(static_cast<uint32_t>(wires_.size() - 1), 1);
  }

  // A cell with one output `Y`. Identical cells (same type, parameters and inputs) are
  // made once: a cell is a function of its inputs wherever it is used.
  Sig cell(const char* type, std::vector<std::pair<const char*, uint32_t>> params, std::vector<std::pair<std::string, Sig>> inputs, uint32_t width) {
    std::string key = type;
    for (const auto& [name, value] : params) key += std::string(" ") + name + "=" + std::to_string(value);
    for (const auto& [name, sig] : inputs) {
      key += " " + name + ":";
      for (const Chunk& c : sig.chunks) key += std::to_string(c.wire) + "." + std::to_string(c.offset) + "." + std::to_string(c.width) + "." + std::to_string(c.value) + ",";
    }
    if (auto it = known_.find(key); it != known_.end()) return it->second;
    uint32_t id = ++counter_;
    Wire w;
    w.name = "$vamsc$w" + std::to_string(id);
    w.width = width;
    wires_.push_back(std::move(w));
    Sig y = wireSig(static_cast<uint32_t>(wires_.size() - 1), width);
    inputs.emplace_back("Y", y);
    items_.emplace_back(true, static_cast<uint32_t>(cells_.size()));
    cells_.push_back(Cell{type, "$vamsc$c" + std::to_string(id), std::move(params), std::move(inputs)});
    known_.emplace(std::move(key), y);
    return y;
  }
  Sig unary(const char* type, const Sig& a, bool isSigned, uint32_t width) {
    return cell(type, {{"A_SIGNED", isSigned}, {"A_WIDTH", a.width()}, {"Y_WIDTH", width}}, {{"A", a}}, width);
  }
  Sig binary(const char* type, const Sig& a, const Sig& b, bool isSigned, uint32_t width) {
    return cell(type, {{"A_SIGNED", isSigned}, {"A_WIDTH", a.width()}, {"B_SIGNED", isSigned}, {"B_WIDTH", b.width()}, {"Y_WIDTH", width}}, {{"A", a}, {"B", b}}, width);
  }
  Sig mux(const Sig& whenClear, const Sig& whenSet, const Sig& select) {
    return cell("$mux", {{"WIDTH", whenClear.width()}}, {{"A", whenClear}, {"B", whenSet}, {"S", select}}, whenClear.width());
  }
  void connect(Sig lhs, Sig rhs) {
    items_.emplace_back(false, static_cast<uint32_t>(connects_.size()));
    connects_.push_back(Connect{std::move(lhs), std::move(rhs)});
  }

  bool checkContent();
  void initial(const DmirProcess& p, NodeId node);
  void instances();
  void checkDrivers();
  std::vector<uint32_t> nameTemps();

  std::string text(const Chunk& c) const;
  std::string text(const Sig& s) const;
  void print(const Case& c, uint32_t depth, std::string& out) const;

  Design& D;
  const HModule& h_;
  const DmirModule& d_;
  std::vector<Wire> wires_;                              // [0, signalCount()) are the module's signals
  std::vector<Cell> cells_, instances_;
  std::vector<Connect> connects_;
  std::vector<std::pair<bool, uint32_t>> items_;         // cells and connects in the order they were made
  std::vector<Process> processes_;
  std::map<std::string, Sig> known_;
  std::vector<std::vector<std::pair<NodeId, const char*>>> drivers_;   // per signal: who drives it
  uint32_t counter_ = 0;                                 // $vamsc$c<N> drives $vamsc$w<N>
  uint32_t slots_ = 0;
  std::vector<uint32_t> temps_;                          // process temporaries in the order of their names
};

// ---- one assign / always ------------------------------------------------------------------------
class ProcessEmitter {
 public:
  ProcessEmitter(Module& module, const DmirProcess& process, uint32_t index, NodeId node)
      : M(module), P(process), body_(process.body), index_(index), node_(node) {}

  void run() {
    if (!analyse()) return;
    if (written_.empty()) return;   // a process that assigns nothing has no hardware
    const char* role = P.kind == ProcessKind::Assign ? "driven by this `assign`" : "driven by this `always`";
    for (uint32_t s : written_) M.drivers_[s].emplace_back(node_, role);

    // The first slots: per signal, the value it ends up with and its last blocking
    // value. The second is what a signal written both ways keeps on a path without a
    // non-blocking write, so it is where the chain of non-blocking values starts.
    uint32_t firstWire = static_cast<uint32_t>(M.wires_.size());
    uint32_t slots = M.reserveSlots(2 * count());
    std::vector<Sig> blockingEnd(count());
    for (uint32_t k = 0; k < count(); ++k) {
      Sig self = wireSig(written_[k], 1);
      bool both = hasBlocking_[k] && hasNonBlocking_[k];
      if (both) blockingEnd[k] = M.temp(written_[k], slots + 2 * k + 1);
      now_.push_back(self);
      later_.push_back(both ? blockingEnd[k] : self);
    }
    Process proc;
    proc.name = "$proc$" + std::to_string(index_);
    uint32_t end = region(0, proc.root);
    if (failed_) return;
    if (end != kNone32) return unstructured(0);
    if (P.kind == ProcessKind::Assign && proc.root.switches.empty()) {
      for (uint32_t k = 0; k < count(); ++k) M.connect(wireSig(written_[k], 1), now_[k]);
      return;
    }
    for (uint32_t k = 0; k < count(); ++k) {
      bool both = hasBlocking_[k] && hasNonBlocking_[k];
      if (both) proc.root.actions.emplace_back(blockingEnd[k], now_[k]);
      Sig value = hasNonBlocking_[k] ? later_[k] : now_[k];
      // Usually the outermost `if` already made a temporary of this signal for the value.
      bool ownTemp = value.chunks.size() == 1 && value.chunks[0].wire != kConst && value.chunks[0].wire >= firstWire &&
                     M.wires_[value.chunks[0].wire].tempOf == written_[k] && !(both && value == blockingEnd[k]);
      if (!ownTemp) {
        Sig t = M.temp(written_[k], slots + 2 * k);
        proc.root.actions.emplace_back(t, value);
        value = t;
      }
      proc.updates.emplace_back(written_[k], value);
    }
    if (clocked_)
      for (const HEvent& e : P.events)
        if (!std::ranges::any_of(proc.syncs, [&](const HEvent& x) { return x.edge == e.edge && x.net == e.net; })) proc.syncs.push_back(e);
    M.processes_.push_back(std::move(proc));
  }

 private:
  uint32_t count() const { return static_cast<uint32_t>(written_.size()); }
  DiagSpan origin(uint32_t inst) const {
    uint32_t node = inst < body_.origin.size() ? body_.origin[inst] : 0;
    return node != 0 ? M.at(NodeId(node)) : M.keyword(node_);
  }
  void unstructured(uint32_t inst) {
    if (failed_) return;
    failed_ = true;
    M.D.notYet(origin(inst), "control flow that is not nested `if`/`else`").label("in this process");
  }

  // Ranges forwards, demands backwards, and which signals the process writes.
  bool analyse() {
    size_t n = body_.insts.size();
    bool edges = false, levels = false;
    for (const HEvent& e : P.events) (e.edge == Edge::Any ? levels : edges) = true;
    if (edges && levels) {
      M.D.notYet(M.keyword(node_), "an event list that mixes edges with plain signals").label("this `always`")
          .note("a process is either clocked (`posedge` or `negedge` on every entry) or combinational (no edges)");
      return false;
    }
    clocked_ = edges;
    for (uint32_t b = 0; b < body_.blocks.size(); ++b)
      for (uint32_t pred : body_.blocks[b].pred)
        if (pred != kNone32 && pred >= b) {
          M.D.notYet(M.keyword(node_), "a loop in a digital process").label("this process");
          return false;
        }
    range_.assign(n, Rep{});
    demand_.assign(n, 0);
    value_.resize(n);
    local_.assign(M.signalCount(), kNone32);
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = body_.insts[i];
      DOp op = static_cast<DOp>(in.op);
      const ir::OpInfo& info = kDmirOps[in.op];
      Shape shape = ruleOf(op).shape;
      if (shape == Shape::Phi) {
        M.D.notYet(origin(i), "a phi in a digital process").label("here");
        return false;
      }
      // Values are numbered in the order they are computed; the range pass relies on it.
      if ((info.a == ir::Operand::V && in.a >= i) || (info.b == ir::Operand::V && in.b >= i) || (info.c == ir::Operand::V && in.c >= i)) {
        unstructured(i);
        return false;
      }
      if (shape == Shape::Write) {
        if (local_[in.a] == kNone32) {
          local_[in.a] = count();
          written_.push_back(in.a);
          hasBlocking_.push_back(0);
          hasNonBlocking_.push_back(0);
        }
        (op == DOp::WriteBlocking ? hasBlocking_ : hasNonBlocking_)[local_[in.a]] = 1;
      } else if (shape != Shape::Control) {
        range_[i] = rangeOf(in, range_);
      }
    }
    for (uint32_t i = static_cast<uint32_t>(n); i-- > 0;) {
      const ir::Inst& in = body_.insts[i];
      auto need = [&](uint32_t v, uint32_t bits) { demand_[v] = static_cast<uint8_t>(std::max<uint32_t>(demand_[v], bits)); };
      uint32_t w = width(i);
      switch (ruleOf(static_cast<DOp>(in.op)).shape) {
        case Shape::Write: need(in.b, 1); break;
        case Shape::Control:
          if (in.op == ir::kOpCondBr) need(in.a, 32);
          break;
        case Shape::Local1:
          if (w) need(in.a, w);
          break;
        case Shape::Local2:
          if (w) {
            need(in.a, w);
            need(in.b, w);
          }
          break;
        case Shape::Select:
          if (w) {
            need(in.a, 32);
            need(in.b, w);
            need(in.c, w);
          }
          break;
        case Shape::Truth1:
          if (w) need(in.a, 32);
          break;
        case Shape::Truth2:
        case Shape::Compare:
        case Shape::DivMod:
          if (w) {
            need(in.a, 32);
            need(in.b, 32);
          }
          break;
        case Shape::Phi:
        case Shape::Const:
        case Shape::Read: break;
      }
    }
    seen_.assign(2 * written_.size(), 0);
    return true;
  }

  uint32_t width(uint32_t v) const { return std::min<uint32_t>(range_[v].w, demand_[v]); }   // 0: nobody reads it
  // The low `bits` bits of value v. Asking for more than was emitted is only possible
  // when the emitted bits are the whole range, which extends by its sign.
  Sig fetch(uint32_t v, uint32_t bits) const { return resize(value_[v], bits, range_[v].isSigned); }
  Sig whole(uint32_t v) const { return fetch(v, range_[v].w); }
  Sig truth(uint32_t v) {   // one bit: v != 0
    Sig s = whole(v);
    return s.width() == 1 ? s : M.unary("$reduce_bool", s, false, 1);
  }

  // What each written signal is at the current point of the process: `now_` is what a
  // read sees (the signal itself until a blocking write), `later_` what the signal
  // becomes when the process ends. Changes are journalled so that an `if` can take
  // what each arm did and put the state back, at the cost of the writes in the arm.
  struct Change {
    uint32_t key;   // 2 * index in written_ + (1 for later_)
    Sig old;
  };
  Sig& slot(uint32_t key) { return (key & 1 ? later_ : now_)[key >> 1]; }
  void set(uint32_t key, Sig value) {
    journal_.push_back(Change{key, std::move(slot(key))});
    slot(key) = std::move(value);
  }
  // Undoes every change since `mark`; returns the value each changed entry had reached.
  std::vector<std::pair<uint32_t, Sig>> undo(size_t mark) {
    std::vector<std::pair<uint32_t, Sig>> reached;
    ++stamp_;
    for (size_t j = journal_.size(); j-- > mark;) {
      Change& c = journal_[j];
      if (seen_[c.key] != stamp_) {
        seen_[c.key] = stamp_;
        reached.emplace_back(c.key, std::move(slot(c.key)));
      }
      slot(c.key) = std::move(c.old);
    }
    journal_.resize(mark);
    std::ranges::sort(reached, {}, [](const auto& r) { return r.first; });
    return reached;
  }

  void instruction(uint32_t i) {
    const ir::Inst& in = body_.insts[i];
    DOp op = static_cast<DOp>(in.op);
    OpRule rule = ruleOf(op);
    uint32_t w = width(i);
    if (rule.shape == Shape::Write) return set(2 * local_[in.a] + (op == DOp::WriteNonBlocking), fetch(in.b, 1));
    if (w == 0) return;
    switch (rule.shape) {
      case Shape::Const: value_[i] = constSig(in.a, w); break;
      case Shape::Read: value_[i] = local_[in.a] != kNone32 ? now_[local_[in.a]] : wireSig(in.a, 1); break;
      case Shape::Local1: value_[i] = M.unary(rule.cell, fetch(in.a, w), false, w); break;
      case Shape::Local2: value_[i] = M.binary(rule.cell, fetch(in.a, w), fetch(in.b, w), false, w); break;
      case Shape::Truth1: value_[i] = M.unary(rule.cell, whole(in.a), false, 1); break;
      case Shape::Truth2: value_[i] = M.binary(rule.cell, whole(in.a), whole(in.b), false, 1); break;
      case Shape::Compare: {
        Rep a = range_[in.a], b = range_[in.b];
        bool isSigned = a.isSigned || b.isSigned;
        uint32_t n = isSigned ? std::max(signedWidth(a), signedWidth(b)) : std::max<uint32_t>(a.w, b.w);
        value_[i] = M.binary(rule.cell, fetch(in.a, n), fetch(in.b, n), isSigned, 1);
        break;
      }
      case Shape::DivMod: {
        // Truncating division, as `/` and `%` in Verilog and `$div` / `$mod` in Yosys.
        // Yosys leaves a zero divisor undefined; the compiled model says 0, so a mux says it here.
        Rep a = range_[in.a], b = range_[in.b];
        bool isSigned = a.isSigned || b.isSigned;
        uint32_t n = isSigned ? std::min(32u, std::max(signedWidth(a), signedWidth(b)) + 1) : std::max<uint32_t>(a.w, b.w);
        Sig result = M.binary(rule.cell, fetch(in.a, n), fetch(in.b, n), isSigned, n);
        const ir::Inst& divisor = body_.insts[in.b];
        if (static_cast<DOp>(divisor.op) != DOp::Const || divisor.a == 0)
          result = M.mux(result, constSig(0, n), M.unary("$logic_not", whole(in.b), false, 1));
        value_[i] = lowBits(result, w);
        break;
      }
      case Shape::Select: value_[i] = M.mux(fetch(in.c, w), fetch(in.b, w), truth(in.a)); break;
      case Shape::Control:
      case Shape::Phi:
      case Shape::Write: break;
    }
  }

  // Writes the code from `block` to the end of its region into `cs`: straight-line code
  // becomes cells and substitutions, an `if` a switch. Returns the block the region
  // jumps to (where the enclosing `if` joins), or kNone32 when it ends the process.
  uint32_t region(uint32_t block, Case& cs) {
    for (;;) {
      const ir::Block& blk = body_.blocks[block];
      uint32_t last = blk.first + blk.count - 1;
      for (uint32_t i = blk.first; i < last; ++i) instruction(i);
      const ir::Inst& term = body_.insts[last];
      if (term.op == ir::kOpRet) return kNone32;
      if (term.op == ir::kOpBr) return term.a;
      if (term.op != ir::kOpCondBr) {
        unstructured(last);
        return kNone32;
      }
      // if (cond) <then> else <else>. Each signal an arm changes gets a temporary: the
      // arm assigns it, and where an arm leaves the signal alone the enclosing case
      // assigns the value from before the `if`.
      Sig cond = truth(term.a);
      uint32_t slots = M.reserveSlots(2 * count());
      Case thenCase, elseCase;
      elseCase.isDefault = true;
      size_t mark = journal_.size();
      uint32_t join = region(term.b, thenCase);
      auto afterThen = undo(mark);
      uint32_t elseJoin = region(term.c, elseCase);
      auto afterElse = undo(mark);
      if (failed_) return kNone32;
      if (join != elseJoin || join == kNone32 || join <= block) {
        unstructured(last);
        return kNone32;
      }
      for (size_t t = 0, e = 0; t < afterThen.size() || e < afterElse.size();) {   // both sorted by key
        uint32_t key = std::min(t < afterThen.size() ? afterThen[t].first : kNone32, e < afterElse.size() ? afterElse[e].first : kNone32);
        const Sig& before = slot(key);
        const Sig* inThen = t < afterThen.size() && afterThen[t].first == key ? &afterThen[t++].second : nullptr;
        const Sig* inElse = e < afterElse.size() && afterElse[e].first == key ? &afterElse[e++].second : nullptr;
        if (inThen && *inThen == before) inThen = nullptr;
        if (inElse && *inElse == before) inElse = nullptr;
        if (!inThen && !inElse) continue;
        Sig temp = M.temp(written_[key >> 1], slots + key);
        if (!inThen || !inElse) cs.actions.emplace_back(temp, before);
        if (inThen) thenCase.actions.emplace_back(temp, *inThen);
        if (inElse) elseCase.actions.emplace_back(temp, *inElse);
        set(key, std::move(temp));
      }
      if (!thenCase.empty() || !elseCase.empty()) {
        Switch sw;
        sw.signal = std::move(cond);
        sw.cases.push_back(std::move(thenCase));
        if (!elseCase.empty()) sw.cases.push_back(std::move(elseCase));
        cs.switches.push_back(std::move(sw));
      }
      block = join;
    }
  }

  Module& M;
  const DmirProcess& P;
  const ir::Body& body_;
  uint32_t index_;
  NodeId node_;
  bool clocked_ = false, failed_ = false;
  std::vector<Rep> range_;
  std::vector<uint8_t> demand_;
  std::vector<Sig> value_;
  std::vector<uint32_t> written_, local_;             // signals this process writes; signal -> index in written_
  std::vector<uint8_t> hasBlocking_, hasNonBlocking_;
  std::vector<Sig> now_, later_;
  std::vector<Change> journal_;
  std::vector<uint32_t> seen_;
  uint32_t stamp_ = 0;
};

// ---- module level -----------------------------------------------------------------------------
// RTLIL describes digital hardware. A module with anything analog in it is refused as a
// whole rather than written without that part.
bool Module::checkContent() {
  bool ok = true;
  std::string name = D.str(h_.name);
  for (const HProcess& p : h_.processes)
    if (p.kind == ProcessKind::Analog) {
      D.refuse(keyword(p.node), "the analog block of module `" + name + "`").label("analog behaviour has no gate-level meaning")
          .help("keep the digital part in a module of its own and synthesise that one");
      ok = false;
    }
  for (const HNet& n : h_.nets)
    if (n.kind == NetKind::Analog) {
      D.refuse(at(n.node), "net `" + D.str(n.name) + "` of module `" + name + "`: it has an analog discipline").label("declared here");
      ok = false;
    }
  for (const HBranch& b : h_.branches) {
    D.refuse(at(b.node), "branch `" + D.str(b.name) + "` of module `" + name + "`").label("declared here");
    ok = false;
  }
  return ok;
}

// An `initial` runs once, before anything else, on nothing but constants: it is
// evaluated here and its result becomes the `init` attribute of each signal it assigns.
// A value that is not known at that point (any signal the block has not itself assigned
// with `=`) cannot be an initial value.
void Module::initial(const DmirProcess& p, NodeId node) {
  const ir::Body& body = p.body;
  std::vector<int32_t> value(body.insts.size(), 0);
  std::vector<int> now(signalCount(), -1), later(signalCount(), -1);
  auto origin = [&](uint32_t i) { return i < body.origin.size() && body.origin[i] != 0 ? at(NodeId(body.origin[i])) : keyword(node); };
  uint32_t block = 0;
  for (uint32_t steps = 0; steps <= body.blocks.size(); ++steps) {   // each block at most once: no loops
    const ir::Block& blk = body.blocks[block];
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const ir::Inst& in = body.insts[i];
      DOp op = static_cast<DOp>(in.op);
      switch (ruleOf(op).shape) {
        case Shape::Const: value[i] = static_cast<int32_t>(in.a); break;
        case Shape::Read:
          if (now[in.a] < 0) {
            D.refuse(origin(i), "an `initial` block whose values are not constants").label("`" + signalName(in.a) + "` has no known value here")
                .note("an initial value becomes an `init` attribute, which is a constant; only a signal this block has already assigned with `=` may be read");
            return;
          }
          value[i] = now[in.a];
          break;
        case Shape::Write: (op == DOp::WriteBlocking ? now : later)[in.a] = value[in.b] & 1; break;
        case Shape::Phi:
          D.notYet(origin(i), "a phi in a digital process").label("here");
          return;
        case Shape::Control: break;
        case Shape::Local1:
        case Shape::Local2:
        case Shape::Truth1:
        case Shape::Truth2:
        case Shape::Compare:
        case Shape::DivMod:
        case Shape::Select:
          value[i] = constantValue(op, value[in.a], in.b != kNone32 ? value[in.b] : 0, in.c != kNone32 ? value[in.c] : 0);
          break;
      }
    }
    const ir::Inst& term = body.insts[blk.first + blk.count - 1];
    if (term.op == ir::kOpRet) {
      for (uint32_t s = 0; s < signalCount(); ++s) {   // `<=` lands when the block ends, after every `=`
        int v = later[s] >= 0 ? later[s] : now[s];
        if (v >= 0) wires_[s].init = v;
      }
      return;
    }
    uint32_t next = term.op == ir::kOpBr ? term.a : term.op == ir::kOpCondBr ? (value[term.a] != 0 ? term.b : term.c) : kNone32;
    if (next == kNone32 || next <= block || next >= body.blocks.size()) break;
    block = next;
  }
  D.notYet(keyword(node), "a loop in a digital process").label("this `initial`");
}

void Module::instances() {
  for (const HInstance& inst : h_.instances) {
    const HModule* child = D.hir.findModule(inst.module);
    if (!child) continue;   // reported by elaboration
    Cell c;
    c.type = "\\" + D.str(inst.module);
    c.name = "\\" + D.str(inst.name);
    uint32_t k = 0;
    for (const HNet& port : child->nets) {
      if (!port.isPort) continue;
      if (k >= inst.connections.size()) break;
      NetId net = inst.connections[k++];
      if (!net.valid()) continue;
      c.ports.emplace_back(D.str(port.name), wireSig(net.v, 1));
      if (port.dir == PortDir::Output) drivers_[net.v].emplace_back(inst.node, "driven by an output of this instance");
    }
    instances_.push_back(std::move(c));
  }
}

// One driver per signal: RTLIL has no resolution between drivers, and a module does
// not drive what its environment drives (its inputs).
void Module::checkDrivers() {
  for (uint32_t s = 0; s < signalCount(); ++s) {
    const auto& ds = drivers_[s];
    if (ds.empty()) continue;
    if (d_.dir[s] == PortDir::Input) {
      D.refuse(keyword(ds[0].first), "a module that drives its own input `" + signalName(s) + "`").label(ds[0].second)
          .secondary(at(h_.nets[s].node), "the input").help("declare the port `inout`, or drive a separate signal");
    } else if (ds.size() > 1) {
      auto b = D.refuse(keyword(ds[1].first), "signal `" + signalName(s) + "` of module `" + D.str(h_.name) + "`: it has " + std::to_string(ds.size()) + " drivers");
      b.label(ds[1].second).secondary(keyword(ds[0].first), std::string("also ") + ds[0].second);
      b.note("a signal has one driver in RTLIL: one `assign`, one `always` or one instance output");
    }
  }
}

// $<n>\<signal>, numbered per signal in slot order (outer before inner, earlier before
// later), the way Yosys names the temporaries of its own Verilog front end. Returns the
// temporaries in that order.
std::vector<uint32_t> Module::nameTemps() {
  std::vector<uint32_t> temps;
  for (uint32_t w = signalCount(); w < wires_.size(); ++w)
    if (wires_[w].tempOf != kNone32) temps.push_back(w);
  std::ranges::sort(temps, {}, [&](uint32_t w) { return wires_[w].slot; });
  std::vector<uint32_t> next(signalCount(), 0);
  for (uint32_t w : temps) wires_[w].name = "$" + std::to_string(next[wires_[w].tempOf]++) + wires_[wires_[w].tempOf].name;
  return temps;
}

void Module::build() {
  uint32_t port = 0;
  for (uint32_t s = 0; s < signalCount(); ++s) {
    Wire w;
    w.name = "\\" + signalName(s);
    w.dir = d_.dir[s];
    if (w.dir != PortDir::None) w.port = ++port;
    wires_.push_back(std::move(w));
  }
  drivers_.resize(signalCount());
  if (!checkContent()) return;
  // DMIR has the digital processes of the module, in source order.
  std::vector<NodeId> nodes;
  for (const HProcess& p : h_.processes)
    if (p.kind != ProcessKind::Analog) nodes.push_back(p.node);
  for (uint32_t i = 0; i < d_.processes.size(); ++i) {
    const DmirProcess& p = d_.processes[i];
    NodeId node = i < nodes.size() ? nodes[i] : h_.node;
    if (p.kind == ProcessKind::Initial) initial(p, node);
    else ProcessEmitter(*this, p, i, node).run();
  }
  instances();
  checkDrivers();
  temps_ = nameTemps();
}

// ---- text ---------------------------------------------------------------------------------------
std::string Module::text(const Chunk& c) const {
  if (c.wire == kConst) {
    std::string s = std::to_string(c.width) + "'";
    for (uint32_t bit = c.width; bit-- > 0;) s += (c.value >> bit) & 1 ? '1' : '0';
    return s;
  }
  const Wire& w = wires_[c.wire];
  if (c.offset == 0 && c.width == w.width) return w.name;
  if (c.width == 1) return w.name + " [" + std::to_string(c.offset) + "]";
  return w.name + " [" + std::to_string(c.offset + c.width - 1) + ":" + std::to_string(c.offset) + "]";
}
std::string Module::text(const Sig& s) const {
  if (s.chunks.size() == 1) return text(s.chunks[0]);
  std::string out = "{";
  for (size_t i = s.chunks.size(); i-- > 0;) out += " " + text(s.chunks[i]);   // most significant first
  return out + " }";
}

// Assigns before switches: that is the order in which RTLIL applies them.
void Module::print(const Case& c, uint32_t depth, std::string& out) const {
  std::string pad(2 * std::min<size_t>(depth, 40), ' ');   // a long else-if chain must not make the text quadratic
  for (const auto& [lhs, rhs] : c.actions) out += pad + "assign " + text(lhs) + " " + text(rhs) + "\n";
  for (const Switch& sw : c.switches) {
    out += pad + "switch " + text(sw.signal) + "\n";
    for (const Case& arm : sw.cases) {
      out += pad + (arm.isDefault ? "  case\n" : "  case 1'1\n");
      print(arm, depth + 2, out);
    }
    out += pad + "end\n";
  }
}

void Module::print(bool top, std::string& out) const {
  if (top) out += "attribute \\top 1\n";
  out += "module \\" + D.str(h_.name) + "\n";
  auto printWire = [&](const Wire& w) {
    if (w.init >= 0) out += std::string("  attribute \\init 1'") + (w.init ? "1" : "0") + "\n";
    out += "  wire width " + std::to_string(w.width);
    if (w.dir != PortDir::None) out += std::string(w.dir == PortDir::Input ? " input " : w.dir == PortDir::Output ? " output " : " inout ") + std::to_string(w.port);
    out += " " + w.name + "\n";
  };
  for (const Wire& w : wires_)   // the signals, then the cell outputs
    if (w.tempOf == kNone32) printWire(w);
  for (uint32_t w : temps_) printWire(wires_[w]);
  auto printCell = [&](const Cell& c) {
    out += "  cell " + c.type + " " + c.name + "\n";
    for (const auto& [name, value] : c.params) out += std::string("    parameter \\") + name + " " + std::to_string(value) + "\n";
    for (const auto& [name, sig] : c.ports) out += "    connect \\" + name + " " + text(sig) + "\n";
    out += "  end\n";
  };
  for (const auto& [isCell, index] : items_) {
    if (isCell) printCell(cells_[index]);
    else out += "  connect " + text(connects_[index].lhs) + " " + text(connects_[index].rhs) + "\n";
  }
  for (const Cell& c : instances_) printCell(c);
  for (const Process& p : processes_) {
    out += "  process " + p.name + "\n";
    print(p.root, 2, out);
    auto updates = [&] {
      for (const auto& [target, value] : p.updates) out += "      update " + wires_[target].name + " " + text(value) + "\n";
    };
    for (const HEvent& e : p.syncs) {
      out += std::string("    sync ") + (e.edge == Edge::Pos ? "posedge " : "negedge ") + wires_[e.net.v].name + "\n";
      updates();
    }
    if (p.syncs.empty()) {
      out += "    sync always\n";
      updates();
    }
    out += "  end\n";
  }
  out += "end\n";
}

}  // namespace

void emitRtlil(const Hir& hir, const Dmir& dmir, const Elaboration& elab, const Ast& ast, const StringInterner& strings,
               DiagSink& diags, std::string& out) {
  Design design{hir, ast, strings, diags};
  if (dmir.modules.size() != hir.modules.size()) {   // a Verilog-A input is lowered to AMIR only
    design.refuse(DiagSpan{}, "a Verilog-A input: it has no digital part").note("RTLIL is the hand-off to digital synthesis; use a `.v` or `.vams` source");
    return;
  }
  // The top module, if the design has exactly one, is marked for `hierarchy -auto-top`.
  Symbol top;
  uint32_t roots = 0;
  for (const InstanceNode& node : elab.nodes)
    if (node.parent == kNone32) {
      top = node.moduleName;
      ++roots;
    }
  std::string text = "# Generated by vamsc --emit=rtlil\nautoidx 1\n";
  for (size_t i = 0; i < hir.modules.size(); ++i) {
    Module module(design, hir.modules[i], dmir.modules[i]);
    module.build();
    if (!design.refused) module.print(roots == 1 && hir.modules[i].name == top, text);
  }
  if (!design.refused) out += text;
}

}  // namespace vams
