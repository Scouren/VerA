// What waits in the event queue: 32 bytes of plain data. A value of up to 64 bits lies in the event, a wider one in
// Kernel::wideValues; a new output of an assignment or a gate stays with it, and the event only says that it is due.
#pragma once
#include <bit>
#include <cstdint>

namespace vams::dig {

struct Event {
  enum Kind : uint8_t {
    Resume,        // a = thread; x = its generation
    Evaluate,      // elements [a, a + b) of the netlist, one after the other (dig/netlist.h)
    EvaluateSome,  // ... of the 64 from a on, a multiple of 64, those whose bit is set in x, from the lowest on
    Drive,         // elements [a, a + b), x = generation: their last values reach the nets
    DriveAssign,   // a = continuous assignment, x = generation: likewise, of one that is evaluated the general way
    DriveGate,     // a = gate, x = generation: likewise
    DrivePath,    // a = continuous assignment behind module paths; x = generation; y: value and changed bits (PathMove)
    Nba,          // a = object, b = element, lo; the value of `width` bits in x and y (0: a wide one, number x)
    NbaReal,      // a = object, b = element; x = the bits of the real value
    Strobe,       // a = system task, b = extra -> its arguments; lo = scope; x = syntax node
    TimingTimer,  // a = timing check; x = generation; b = 1: the updates of its moment have been made
    TimingDelayed,  // a = timing check; b = 0 reference, 1 data; lo = from * 4 + to; x = condition: a delayed
                    // signal's transition (15.5.1)
    SwitchState,    // a = switch; b = its new conduction state; x = generation
    PlaEval,        // a = asynchronous logic array
    OverrideEval,   // a = procedural continuous assignment or force; b = its serial
    NetUpdate,      // a = net, b = element; x = generation: the net gets its value after its net delay
    NetDecay,       // a = trireg net, b = element; x = generation: its stored charge decays to x (7.14.2)
    VpiPut,         // a = scheduled vpi_put_value (digital_vpi.cpp)
    VpiMarker,      // nothing: makes a time slot exist for a VPI time callback
    // the static schedule (dig/plan.h, planrun.cpp)
    Sweep,      // the marked units of the combinational logic
    RunGroup,   // a = group: the clocked processes one edge woke
    Cycle,      // the components' cycle: what the groups that ran write (a compiled program); b = the wait it is for
    RunMember,  // a = index in Plan::members: one of them, while the others have not started yet; b = group
    RunExact,   // a = index in Plan::exact
    Arm,        // a = process: it starts, and waits for its event control
    RunFirst,  // a = process, an `always @*` that waits since `Arm`, or b = its thread: it runs if what it names has a value
  };
  Kind kind = Resume;
  uint8_t width = 0;
  uint32_t a = 0, b = 0;
  int32_t lo = 0;
  uint64_t x = 0, y = 0;

  static Event resume(uint32_t thread, uint64_t generation) { return {.a = thread, .x = generation}; }
  static Event writeReal(uint32_t obj, uint32_t elem, double value) {
    return {.kind = NbaReal, .a = obj, .b = elem, .x = std::bit_cast<uint64_t>(value)};
  }
  bool evaluates() const { return kind == Evaluate || kind == EvaluateSome; }
  double real() const { return std::bit_cast<double>(x); }
};
static_assert(sizeof(Event) == 32);

}  // namespace vams::dig
