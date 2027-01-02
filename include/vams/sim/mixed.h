// The mixed-signal runner: one analog device (sim/device.h) and one digital half on a
// common global time (Verilog-AMS LRM 7.3.6, 8.4, 8.5). `vera --run` of a design with
// both halves drives the AMIR interpreter and the digital reference simulator through
// it (src/mixed/run.cpp); a compiled testbench can drive its own two halves through the
// same code.
//
// Part of `vamssim`: the standard library only.
//
// The halves exchange values through cells of the analog device's memory (variables that
// keep their value from point to point) and handles of the digital half:
//
//   Input    D2A value: before every analog evaluation the cell takes the digital value
//   Flag     D2A event (`@(posedge d)` in an analog block): a digital counter counts the
//            event; the cell is 1 for the analog solution at the time it happened, else 0
//   Output   A2D value: an analog variable a digital process reads; written into the
//            digital half when the solution that assigned it is final (7.3.6.4)
//   Probe    A2D value: `V(a)` in a digital expression; written into the digital half
//            after every solution, final or not (7.3.6.3)
//   Event    A2D event (`@(cross(...))` in a digital event control): an analog counter
//            counts the event; each count triggers a digital named event at the tick
//            nearest the solution's time, never before the digital time (7.3.6.1)
//
// Time: the digital half counts ticks of `DigitalHalf::tick()` seconds. The analog side
// solves at the declared times of the testbench (`//! time`) and at every digital time
// at which a value it reads changed (an implicit D2A point, 8.4.7); when the digital
// half reads analog values it also solves at every digital event time before the
// digital half runs it, so a read sees the solution at its own time.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vams/sim/device.h"
#include "vams/sim/runner.h"
#include "vams/sim/testbench.h"

struct vams_ctx;  // sim/context.h
namespace vams::sim {
class FileTable;  // sim/fileio.h
}

namespace vams {

class DigitalHalf {
 public:
  virtual ~DigitalHalf() = default;
  virtual double tick() const = 0;               // seconds per time unit of the digital half
  virtual bool nextTime(uint64_t& t) const = 0;  // the earliest time with pending events
  virtual uint64_t now() const = 0;
  virtual void runUntil(uint64_t horizon) = 0;  // runs every time slot at times <= horizon
  virtual bool finished() const = 0;            // $finish was called
  virtual int status() const = 0;               // 0, or the exit status of a failed run
  virtual void end() = 0;                       // the run is over: flush files

  // Handles are indices the caller gave in MixedLinks.
  virtual double read(uint32_t sig) = 0;  // the value as a double (Table 7-1)
  // A plane of the four-state value (bits 0..31): 1 = a (1 or x), 2 = b (x or z).
  virtual double readPlane(uint32_t sig, int plane, uint32_t elem = 0) {
    return plane == 1 ? readElement(sig, elem) : 0.0;
  }
  // The bits [first:last] (declared indices, first the most significant) as an unsigned value.
  // `plane` as in readPlane; 0: the value.
  virtual double readSelect(uint32_t sig, int64_t first, int64_t last, int plane = 0, uint32_t elem = 0) {
    (void)first, (void)last;
    return plane ? readPlane(sig, plane, elem) : readElement(sig, elem);
  }
  // Element `elem` (from the left bound) of an array, as read() reads a whole object.
  virtual double readElement(uint32_t sig, uint32_t elem) { return elem == 0 ? read(sig) : 0.0; }
  // A variable of type string (LRM 3.3) is read and written as a number: textOf its characters.
  virtual std::string textOf(double v) const { return (void)v, std::string(); }
  virtual double textNumber(std::string_view text) { return (void)text, 0.0; }
  // assign at time `at` (>= now()), as an event
  virtual void write(uint32_t sig, double v, uint64_t at, uint32_t elem = 0) = 0;
  // assign at once, waking what waits on it
  virtual void writeNow(uint32_t sig, double v, uint32_t elem = 0) = 0;
  // a named event at time `at` (>= now())
  virtual void trigger(uint32_t sig, uint64_t at, uint32_t elem = 0) = 0;
  // LRM 8.5.1 region 3b: called in every time slot once the active, inactive and
  // non-blocking update events are done and before the monitor events ($strobe,
  // $monitor); true when it may have scheduled events of this slot.
  virtual void setMacroProcess(std::function<bool()> fn) { (void)fn; }
  // Region 1b (LRM 8.5.3.6): called each time the active events of a slot are done, before
  // its inactive and non-blocking update events; true when it may have scheduled events.
  virtual void setExplicitEvents(std::function<bool()> fn) { (void)fn; }
  // A time slot at `at` (>= now()) with nothing in it: its monitor events see what the
  // analog half published (LRM 8.4.3.2: $monitor at an analog-only solution).
  virtual void touch(uint64_t at) { (void)at; }
  // Its files: the one table of a mixed design (LRM 9.5.1, 9.5.1.2; vams_ctx::shared). Null: it has none.
  virtual sim::FileTable* files() { return nullptr; }
};

struct MixedLinks {
  static constexpr uint8_t kLeftBound = 4, kRightBound = 5;  // Link::plane: a bound of the object's range, in `first`
  struct Link {
    uint32_t cell = 0;            // analog memory cell
    uint32_t sig = 0;             // digital handle
    uint8_t plane = 0;            // Input: 0 the value; 1, 2 the a and b planes of a four-state value (LRM 7.3.2)
    int64_t first = 0, last = 0;  // Input: a constant select [first:last] of a vector (declared indices)
    bool select = false;          // ... else the whole value
    // in the plan only: first and last are offsets from the right bound of a range declared downward (1) or upward (-1)
    int8_t offsets = 0;
    // Event: also delivered from a solution again at the same time (absdelta's enable, LRM 5.10.3.4)
    bool sameTime = false;
    uint32_t elem = 0;  // Event: the element of a named event array, counted from the left bound
    // a string variable (LRM 3.3): its cell is the analog half's own form of one, its value the digital half's number
    bool text = false;
    uint32_t length = 0;  // ... in compiled code: the cell with the string's length
    // Input: read by the statement of an explicit D2A event: the value after region 1 of the event's cycle (LRM
    // 8.5.3.6)
    bool atEvent = false;
  };
  std::vector<Link> inputs, flags, outputs, probes, events;
  std::vector<uint32_t> latched;  // cells the statements of explicit D2A events assign
};

// What an input is now.
inline double valueOf(DigitalHalf& d, const MixedLinks::Link& l) {
  if (l.plane == MixedLinks::kLeftBound || l.plane == MixedLinks::kRightBound) return static_cast<double>(l.first);
  if (l.select) return d.readSelect(l.sig, l.first, l.last, l.plane, l.elem);
  if (l.plane == 3) return d.readElement(l.sig, l.elem);  // an element of an array (src/mixed/run.cpp)
  return l.plane ? d.readPlane(l.sig, l.plane, l.elem) : d.read(l.sig);
}

// The analog device's memory cells (the AMIR interpreter: AmirMachine::acceptedMemory).
class AnalogCells {
 public:
  virtual ~AnalogCells() = default;
  virtual std::span<double> accepted() = 0;                                    // what the next evaluation starts from
  virtual std::span<const double> evaluated() = 0;                             // what the last evaluation left
  virtual std::string text(const MixedLinks::Link& l, bool accepted) = 0;      // the string of a `text` link's cell
  virtual void setText(const MixedLinks::Link& l, std::string_view text) = 0;  // ... for the next evaluation
  virtual vams_ctx* context() = 0;  // what the analog half's system tasks act on; null: it has none
};
// Cells of compiled code: the bits of a pointer, and the length in a cell of its own.
std::string compiledText(std::span<const double> cells, const MixedLinks::Link& l);
void setCompiledText(std::span<double> cells, const MixedLinks::Link& l, std::string_view text);

struct MixedOptions : RunOptions {
  // A fresh digital half for each analysis (a sweep point is an analysis of its own).
  std::function<std::unique_ptr<DigitalHalf>()> makeDigital;
};

// Runs `tb` on the two halves; the transcript (both halves' output, in the order it was
// produced) goes to `out`. Returns the exit status (kRunOk, kRunFailed, ...).
int runMixed(Device& device, AnalogCells& cells, const MixedLinks& links, const Testbench& tb,
             const MixedOptions& options, std::string& out, std::string& err);

}  // namespace vams
