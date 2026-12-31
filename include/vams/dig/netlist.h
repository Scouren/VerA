// The netlist as the event queue runs it: who is told when a net or variable changes, what each continuous assignment
// and gate evaluates, and where its value goes. Made once, before the run, from the kernel's tables (src/dig/netlist.cpp);
// src/dig/elements.cpp runs it.
//
// An *element* is a continuous assignment or a gate. Elements that read the same variable have numbers one behind the
// other, so a change wakes ranges of them, and one event stands for a range: for as many events in a row, one an
// element, as the queue of clause 11 has. An element that is woken by a change of bits it does not read keeps the turn
// that this gives it (nobody can tell from the order that there are ranges) but is not evaluated: the bits `woken` and
// `stale` say the two things.
//
// The units of the static schedule (dig/plan.h) have numbers behind those. One of Plan::queuedUnits has its turn as an
// element has; the others are evaluated by the sweep, in the ways that there are for elements.
#pragma once
#include <array>
#include <cstdint>
#include <vector>

#include "vams/base/config.h"
#include "vams/dig/flat_expr.h"
#include "vams/dig/plan.h"

namespace vams::dig {

extern "C" {
struct vd_hot;
typedef void (*vd_narrow_fn)(vd_hot* h, uint64_t* out);
}

// A set of small numbers.
struct Bits {
  std::vector<uint64_t> words;
  void assign(size_t n) { words.assign(n / 64 + 1, 0); }
  bool test(uint32_t i) const { return words[i / 64] >> i % 64 & 1; }
  void set(uint32_t i) { words[i / 64] |= uint64_t(1) << i % 64; }
  void reset(uint32_t i) { words[i / 64] &= ~(uint64_t(1) << i % 64); }
};

// What is evaluated, and after how long its value arrives.
struct Element {
  enum Form : uint8_t {
    General,   // Kernel::evalAssign or evalGate: strengths, module paths, wide or real values, delays that vary
    Bit,       // one bit by `truth` of one bit of x, or of x and y: most gates and port connections
    Direct,    // `op` of x and y; Load: x alone
    Flat,      // operations of Kernel::flat
    Compiled,  // `fn`, of a program
    Table,     // a user-defined primitive: x.cell is its place in Netlist::primitives
  };
  union {
    vd_narrow_fn fn = nullptr;
    uint32_t truth;  // the planes of the value, by the four planes of x and y: that of a from bit 0 on, of b from 16 on
  };
  uint32_t id = 0;    // the assignment or gate
  Operand x, y;       // Flat: x.cell is its first operation
  uint8_t width = 1;  // of the value
  uint8_t times = 0;  // General, of a unit: how often it has been evaluated, up to Netlist::kOften
  Form form = General;
  FlatOp::Kind op = FlatOp::Load;
  bool invert : 1 = false;  // Direct: ... of that, inverted
  bool two : 1 = false;     // Bit: y counts
  bool gate : 1 = false;
  bool delayed : 1 = false;
  bool vector : 1 = false;  // a delay goes by the vector as a whole (6.1.3)
  // By what the value becomes: 0, 1 (or a vector), z, x. In ticks.
  std::array<uint32_t, 4> delay = {};
};
static_assert(sizeof(Element) == 64);
// The value of a Direct element.
inline Planes combined(const Element& e, Planes x, const Planes& y) {
  if (e.op == FlatOp::And) x = bitAnd(x, y);
  if (e.op == FlatOp::Or) x = bitOr(x, y);
  if (e.op == FlatOp::Xor) x = bitXor(x, y);
  if (e.op == FlatOp::Input) x.a |= x.b;
  if (e.invert) x.a = (~x.a | x.b) & lowBits(e.width);
  return x;
}

// The value on its way, or the last that arrived.
struct Pending {
  Planes value = {};
  uint64_t generation = 0;  // of the event that brings it: any other has been overtaken (inertial delay)
  bool any = false;         // there has been one
};

// Where a driver of at most 64 bits puts its value.
struct Output {
  enum Mode : uint8_t {
    General,  // Driver::value, then Kernel::resolveNet: strengths, net types, forces, net delays
    Alone,    // nobody else drives these bits: they are the driver's
    Shared,   // strong drivers that all have their value here: 0, 1 or x by 4.6.1
    Several,  // of an element: it has no driver, or more than one
  };
  Planes value = {};  // Shared: what this one drives
  uint32_t net = kNone32, elem = 0, cell = 0;
  uint32_t lo = 0;
  uint64_t mask = 0;                    // its bits in the cell; 0: the cell has more than 64
  uint32_t firstOther = 0, others = 0;  // Shared: in Netlist::overlaps
  uint8_t width = 0;
  Mode mode = General;
  Mode free = General;  // ... while no force holds the net
};

struct Overlap {        // another driver with bits of an output's range
  uint32_t output = 0;  // in Netlist::outputs
  int32_t shift = 0;    // where its first bit is in the range
};

// Whom a change of one object concerns, in the order in which they began to watch.
struct Call {
  enum Kind : uint8_t {
    Wake,   // elements [first, first + count)
    Units,  // ... units of the static schedule, which get a turn only when bits have changed that they read, or when an
            // element has changed any
    Input,  // element `first`, a sequential primitive: its state goes from one input change to the next (8.4)
    Timing,
    Path,
    Switch,
  };
  uint32_t first = 0;
  uint32_t count : 28 = 0;
  uint32_t kind : 4 = Wake;
};
// The calls of an object with rows of readers, by words of 64 elements: those of a word that are told one after the
// other in the order of their numbers get their turn together.
struct TurnWord {
  uint64_t some = 0;   // of the word; 0: a call of another kind
  uint32_t word = 0;   // or the place of that call in Netlist::calls
  bool units = false;  // as Call::Units: when only those have a turn that read what has changed
};
struct FanOut {
  Call only;                      // if there is one; with rows: [first, first + count) in Netlist::turns
  uint32_t first = 0, count = 0;  // in Netlist::calls
  uint32_t dynamic = 0;           // the first of Kernel::watchers that is not in `calls`: waiters and their like
  // Which elements read the changed bits: rows of Netlist::readers, one per 2^shift bits of each element of an array,
  // then one of those that read much of it, whatever changes. No rows: all of them do.
  uint32_t row = kNone32;
  uint32_t rowsPerElem = 0;
  uint8_t shift = 0;
  bool one : 1 = false;      // `only` is all there is: a turn for one element, whatever bits have changed
  bool units : 1 = false;    // the static schedule's readers are among the calls, first
  bool planned : 1 = false;  // it wants to hear of it in other ways
  bool marks : 1 = false;    // ... Kernel::markReaders has something to mark
  bool sensed : 1 = false;   // ... a group or an exact process waits for it
  bool waited : 1 = false;   // something waits that is not in `calls`
  // Whether an assignment of the sweep reads it: asked for the first time that an element changes it.
  enum : uint8_t { kNotAsked, kNo, kYes } swept = kNotAsked;
};

// Where the expression of an event control lies, if it is at most 64 bits at a constant place; else width 0.
struct WaitPlace {
  static constexpr uint8_t kNotAsked = 0xFF;
  Operand bits;
  uint8_t width = kNotAsked;
};

// A user-defined primitive (clause 8) with inputs at constant places. Values are two bits each, z as x.
struct Primitive {
  uint32_t firstInput = 0;  // in Netlist::inputs
  uint32_t table = 0;       // in Netlist::tables
  uint32_t seen = 0;        // its inputs when it last looked, the first in the lowest bits
  uint8_t inputs = 0;
  uint8_t state = 3;  // its output
  bool sequential = false;
};
// What a primitive's table has said, by all that it goes by: asked once each.
struct UdpAnswers {
  static constexpr uint32_t kInputs = 5;  // no more: 2 bits each, then of a sequential one state, input and old value
  static constexpr uint8_t kNotAsked = 0xFF;
  uint32_t udp = 0;
  std::vector<uint8_t> next;
};

struct Netlist {
  bool made = false;
  bool exact = true;  // evaluate only what reads a changed bit (not with a VPI application, nor driver access)
  std::vector<Element> elements;
  uint32_t units = 0;            // the element of the static schedule's first unit
  std::vector<Pending> pending;  // per element
  uint64_t generation = 0;       // the last one given
  uint64_t evaluated = 0;        // in this time step: more than Kernel::eventBudget are a loop without time
  Bits woken, stale;             // per element: it has a turn in the queue; it reads what has changed
  // ... its evaluation wakes none of the 64 that share its word of `woken`, and can end nothing: those that have their
  // turn together lose it together.
  Bits calm;
  std::vector<uint32_t> ofAssign, ofGate;  // kNone32: none, or not yet
  // An assignment of the static schedule gets a form when it has been evaluated kOften times, kKernels times if kernels
  // may have it soon: to make one costs about as much as eight evaluations without.
  static constexpr uint8_t kOften = 8, kKernels = 32;
  std::vector<FanOut> fans;  // per object
  std::vector<Call> calls;
  std::vector<TurnWord> turns;
  Rows<uint32_t> readers;
  // Those of the elements with one driver, by the element's number, then the others.
  std::vector<Output> outputs;
  std::vector<uint32_t> placeOf;  // per driver: in `outputs`
  Output& outputOf(uint32_t driver) { return outputs[placeOf[driver]]; }
  std::vector<Overlap> overlaps;
  std::vector<Primitive> primitives;
  std::vector<Operand> inputs;  // of the primitives, one bit each
  std::vector<UdpAnswers> tables;
  Rows<WaitPlace> waitPlaces;  // per event control: of its items (Kernel::placeOf)
};

// Bits of a net or variable that have changed: those of `mask` from `lo` on, in one element.
struct Change {
  uint32_t elem = kNone32;  // kNone32: any of them
  uint32_t lo = 0;
  uint64_t mask = 0;     // 0: any
  bool element = false;  // an element has done it
};

}  // namespace vams::dig
