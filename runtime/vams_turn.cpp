// The digital half of a device of --emit=core: the simulator calls it at its accepted points (docs/core-mixed.md says what each
// call promises). The order within a time is that of the mixed-signal runner (src/sim/mixed_runner.cpp), which calls the analog
// half where this one returns to its caller: the time step stands still in the event queue until the next call.
//
// Nothing here is shared between instances, and nothing is printed: text goes into the records of the call.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>

#include "vams/dig/half.h"
#include "vams_core.h"
#include "vams_dig.h"

namespace vams::dig {
namespace {

bool same(double a, double b) {
  return a == b || (std::isnan(a) && std::isnan(b));
}

class Turn final : public KernelHalf {
 public:
  Turn(const vams_core_digital& digital, std::unique_ptr<ProgramKernel> kernel, const char* path)
      : d(digital), k(std::move(kernel)) {
    k->fio.toStdout = [this](std::string_view s) {
      record(VAMS_CORE_TURN_PRINTED, s);
    };
    k->fio.toStderr = [this](std::string_view s) {
      record(VAMS_CORE_TURN_TOLD, s);
    };
    if (path && *path) rename(path);
    k->start();
    attach(k.get(), k->info.linkObjs, k->info.linkWreal);
    k->macroProcess = [this] {
      return stop();
    };
    if (!links().flags.empty())
      k->explicitEvents = [this] {
        return events();
      };
    in.assign(d.in_count, 0.0), before = in;
    counted.assign(links().flags.size(), 0.0), fired.assign(counted.size(), 0), pending = hits = fired;
    atEvent.assign(links().inputs.size(), 0.0);
    happened.assign(links().events.size(), 0.0);
    told.assign(links().outputs.size(), std::numeric_limits<double>::quiet_NaN());
    for (size_t n = 0; n < counted.size(); ++n) counted[n] = read(links().flags[n].sig);
    for (size_t n = 0; n < atEvent.size(); ++n) atEvent[n] = valueOf(links().inputs[n]);
    shown.assign(d.out_count, 0.0);
    text.reserve(kRoom);
    look();
  }

  void turn(vams_core_turn& t) {
    text.clear();
    t.flags = 0;
    k->runsHere();  // (an instance is not always on one thread)
    if (over) {
      t.flags = over;
    } else if (const char* why = refused(t)) {
      record(VAMS_CORE_TURN_TOLD, std::string("error: the digital half was called ") + why + "\n");
      t.flags = over = VAMS_CORE_TURN_FAILED;
    } else {
      t.flags = run(t);
      tellDiagnostics();
      std::copy(shown.begin(), shown.end(), t.out);
      if (t.flags & (VAMS_CORE_TURN_FINISH | VAMS_CORE_TURN_STOP | VAMS_CORE_TURN_FAILED)) {
        over = t.flags & ~uint32_t(VAMS_CORE_TURN_CHANGED | VAMS_CORE_TURN_KEEP);
        record(VAMS_CORE_TURN_TOLD, k->endText);
      }
    }
    uint64_t next;
    t.next = !over && nextTime(next) ? secondsOf(next) : std::numeric_limits<double>::infinity();
    t.text = text.data(), t.text_bytes = static_cast<uint32_t>(text.size());
  }
  static constexpr std::string_view kNoMemory = "error: there is no memory left for the digital half\n",
                                    kFault = "error: the digital half has come to a fault of its own\n";
  // An exception has ended the call. There may be no memory, but `text` has room for this record.
  void fail(vams_core_turn& t, std::string_view why) noexcept {
    append(VAMS_CORE_TURN_TOLD, why);
    t.flags = over = VAMS_CORE_TURN_FAILED;
    t.next = std::numeric_limits<double>::infinity();
    t.text = text.data(), t.text_bytes = static_cast<uint32_t>(text.size());
  }

 private:
  const vams_core_digital& d;
  const bool device = d.in_states || d.out_fields;  // of a mixed design; else pins (or none)
  const std::unique_ptr<ProgramKernel> k;
  const MixedLinks& links() const { return k->info.links; }

  std::string text;    // the records of this call
  uint32_t over = 0;   // what every further call answers
  bool begun = false;  // there has been a call
  bool later = false;  // ... and one at an earlier time
  double time = 0.0, timeBefore = 0.0;
  std::vector<double> in, before;  // what the device says now, and at the end of the time before
  std::vector<double> shown;       // `out`, as the caller has it
  // Per digital event of an analog block: its count as seen last; it is in the solution of this time; it is to be in the next
  // one; and explicitEvents' scratch (the names are the runner's).
  std::vector<double> counted;
  std::vector<uint8_t> fired, pending, hits;
  std::vector<double> atEvent;   // per input that the statement of such an event reads: its value in the event's cycle
  std::vector<double> happened;  // per analog event: the count that the digital half has had
  std::vector<double> told;      // per analog variable: the value that it has had
  bool keep = false;             // the states of `kept` are to be copied, with the next answer
  bool resume = false;           // ... once the caller has solved with the events before the one in `hits`
  size_t diagnosed = 0;          // diagnostics told

  // ---- what the caller gives ----
  // In the order of the lists: probes, analog variables, events.
  size_t variableAt() const { return links().probes.size(); }
  size_t eventAt() const { return variableAt() + links().outputs.size(); }
  const char* refused(const vams_core_turn& t) const {
    uint64_t next;
    if (!(t.time >= 0.0)) return "at a time that is none";
    if (begun && t.time < time) return "at a time before that of the last call";
    if (begun && nextTime(next) && next < tickAtOrBefore(t.time)) return "later than it had asked for";
    for (size_t n = 0; n < happened.size(); ++n)
      if (t.in[eventAt() + n] < happened[n]) return "with fewer analog events than in the last call";
    return nullptr;
  }

  // ---- time ----
  // (As the runner: two times that differ by a millionth of a millionth, but never by more than half a tick, are one.)
  uint64_t tickAtOrBefore(double t) const {
    const double ticks = t / d.tick;
    return static_cast<uint64_t>(std::floor(ticks + std::min(1e-12 * ticks + 1e-9, 0.5)));
  }
  double secondsOf(uint64_t ticks) const {
    return d.tick < 1.0 ? static_cast<double>(ticks) / std::round(1.0 / d.tick) : static_cast<double>(ticks) * d.tick;
  }

  // ---- one call ----
  uint32_t run(const vams_core_turn& t) {
    if (!begun || t.time > time) {
      if (begun) before = in, timeBefore = time, later = true;
      std::ranges::fill(fired, uint8_t(0));
      time = t.time;
    }
    const bool first = !std::exchange(begun, true), other = first || !std::equal(in.begin(), in.end(), t.in, same);
    std::copy_n(t.in, in.size(), in.begin());
    if (device) {
      if (std::exchange(resume, false)) keepEvents(), goOn();
      probes(1.0);
      if (!later)
        variables();  // (LRM 8.4.1: analog initial blocks and the operating point come before the initial blocks)
      if (other) touch(tickAtOrBefore(time));
    } else if (other) {
      pins(first);
    }
    analogEvents();
    const uint64_t horizon = tickAtOrBefore(time);
    for (bool final = false;;) {
      uint64_t tick;
      bool between = false;
      while (!k->finished && nextTime(tick) && tick <= horizon) {
        if (!k->sched.paused()) between = lineUp(tick) || between;  // (one that stands still has had them)
        k->runUntil(tick);
        if (k->sched.paused() || (!k->finished && changed())) return answer(VAMS_CORE_TURN_CHANGED);
      }
      if (k->finished) {
        k->checkMonitors();
        const uint32_t how = k->exitCode        ? VAMS_CORE_TURN_FAILED
                             : k->finished == 2 ? VAMS_CORE_TURN_STOP
                                                : VAMS_CORE_TURN_FINISH;
        return answer(changed() ? how | VAMS_CORE_TURN_CHANGED : how);
      }
      if (between) probes(1.0);
      // The analog variables are final when nothing of this time is left (LRM 7.3.6.4).
      if (!std::exchange(final, true)) variables(false);
      if (!nextTime(tick) || tick > horizon) break;
    }
    std::ranges::fill(fired, uint8_t(0));
    look();
    return 0;
  }

  uint32_t answer(uint32_t flags) {
    for (size_t n = 0; n < fired.size(); ++n) fired[n] |= std::exchange(pending[n], uint8_t(0));
    look();
    return std::exchange(keep, false) ? flags | VAMS_CORE_TURN_KEEP : flags;
  }

  // ---- into the digital half ----
  // The probes, `share` of the way from the last point to this one.
  bool probes(double share) {
    for (size_t n = 0; n < links().probes.size(); ++n) {
      const double v = share >= 1.0 ? in[n] : before[n] + (in[n] - before[n]) * share;
      writeNow(links().probes[n].sig, v, links().probes[n].elem);
    }
    return share < 1.0;
  }
  // What a digital step at `tick` reads: the probes as they were then, on the straight line from the last point to this one (LRM
  // 7.3.6.3); one at the time of the point sees its solution, the analog variables too (7.3.3). Whether the probes are others than now.
  bool lineUp(uint64_t tick) {
    const double t = secondsOf(tick);
    if (!later || t < timeBefore) return false;
    if (std::fabs(t - time) <= std::min(1e-12 * time, 0.5 * d.tick)) return variables(), false;
    return t < time && !links().probes.empty() && probes((t - timeBefore) / (time - timeBefore));
  }
  void variables(bool now = true) {
    for (size_t n = 0; n < told.size(); ++n) {
      const MixedLinks::Link& l = links().outputs[n];
      const double v = in[variableAt() + n];
      if (same(v, std::exchange(told[n], v))) continue;
      now ? writeNow(l.sig, v, l.elem) : write(l.sig, v, tickAtOrBefore(time), l.elem);
    }
  }
  void analogEvents() {
    for (size_t n = 0; n < happened.size(); ++n) {
      const double count = in[eventAt() + n];
      for (double c = happened[n]; c < count && c < happened[n] + 64; ++c)
        trigger(links().events[n].sig, static_cast<uint64_t>(std::round(time / d.tick)), links().events[n].elem);
      happened[n] = count;
    }
  }
  // Pure Verilog: the bits of a port together, for a bus changes at once. At the start they are there before any block runs, so
  // that a 1 is no edge.
  void pins(bool first) {
    const uint64_t at = std::max(tickAtOrBefore(time), k->now);
    for (uint32_t n = 0; n < d.in_count;) {
      const uint32_t obj = k->rep(d.places[2 * n]), port = n;
      if (d.in_kinds[n] == VAMS_CORE_TURN_NUMBER) {
        const double x = in[n++];
        first ? k->writeReal(obj, 0, x) : k->schedule(at, Event::writeReal(obj, 0, x));
        continue;
      }
      LogicVec v = k->objVal(obj, 0);
      for (; n < d.in_count && d.places[2 * n] == d.places[2 * port]; ++n) {
        const int code = static_cast<int>(in[n]);
        v.setBit(d.places[2 * n + 1], code == 0 ? Bit::Zero : code == 1 ? Bit::One : code == 2 ? Bit::Z : Bit::X);
      }
      first ? k->writeBits(obj, 0, 0, v) : k->scheduleWrite(at, obj, 0, 0, v, sim::Region::Active);
    }
  }

  // ---- out of it ----
  double valueOf(const MixedLinks::Link& l) { return vams::valueOf(*this, l); }
  double pin(uint32_t n) {
    const uint32_t obj = k->rep(d.places[2 * (d.in_count + n)]);
    if (d.out_kinds[n] == VAMS_CORE_TURN_NUMBER) return k->objReal(obj, 0);
    switch (k->objVal(obj, 0).bit(d.places[2 * (d.in_count + n) + 1])) {
      case Bit::Zero: return 0.0;
      case Bit::One: return 1.0;
      case Bit::Z: return 2.0;
      default: return 3.0;
    }
  }
  // `shown` as it is now.
  void look() {
    if (!device) {
      for (uint32_t n = 0; n < d.out_count; ++n) shown[n] = pin(n);
      return;
    }
    const size_t values = links().inputs.size();
    const bool any = std::ranges::contains(fired, uint8_t(1));
    for (size_t n = 0; n < values; ++n)
      shown[n] = links().inputs[n].atEvent && any ? atEvent[n] : valueOf(links().inputs[n]);
    for (size_t n = 0; n < fired.size(); ++n) shown[values + n] = fired[n];
  }
  // Whether the analog half would see something else than in its last solution.
  bool changed() {
    if (!device) {
      for (uint32_t n = 0; n < d.out_count; ++n)
        if (!same(pin(n), shown[n])) return true;
      return false;
    }
    bool any = std::ranges::contains(pending, uint8_t(1));
    for (size_t n = 0; n < links().inputs.size() && !any; ++n)
      any = !links().inputs[n].atEvent && !same(valueOf(links().inputs[n]), shown[n]);  // (LRM 8.4.3.2)
    for (size_t n = 0; n < counted.size(); ++n)
      if (const double c = read(links().flags[n].sig); c != std::exchange(counted[n], c)) pending[n] = 1, any = true;
    return any;
  }

  // ---- within a time step ----
  // LRM 8.5.1, region 3b: what the step writes is written, and nobody has printed it yet.
  bool stop() {
    if (!changed()) return false;
    k->sched.pause();
    return true;
  }
  // Region 1b: the active events of a cycle are done, and with them the digital events of analog blocks. If the statement of
  // one before in this time would be lost (the same event again, or other values), it gets its solution first.
  bool events() {
    bool any = false, again = false;
    std::ranges::fill(hits, uint8_t(0));
    for (size_t n = 0; n < counted.size(); ++n)
      if (const double c = read(links().flags[n].sig); c != std::exchange(counted[n], c)) hits[n] = 1, any = true;
    if (!any) return false;
    const bool waiting = std::ranges::contains(pending, uint8_t(1)), solved = std::ranges::contains(fired, uint8_t(1));
    if (waiting || solved) {
      for (size_t n = 0; n < hits.size(); ++n) again = again || (hits[n] && (pending[n] || fired[n]));
      for (size_t n = 0; n < atEvent.size(); ++n)
        again = again || (links().inputs[n].atEvent && !same(atEvent[n], valueOf(links().inputs[n])));
    }
    if (again && waiting) {
      resume = true;
      k->sched.pause();
      return true;
    }
    if (again) keepEvents();
    goOn();
    return false;
  }
  void keepEvents() {
    keep = true;
    std::ranges::fill(fired, uint8_t(0));
  }
  void goOn() {
    for (size_t n = 0; n < hits.size(); ++n) pending[n] |= std::exchange(hits[n], uint8_t(0));
    for (size_t n = 0; n < atEvent.size(); ++n)
      if (links().inputs[n].atEvent) atEvent[n] = valueOf(links().inputs[n]);
  }

  // ---- text ----
  void record(uint32_t kind, std::string_view s) {
    if (s.empty()) return;
    const size_t size = text.size() + kHead + s.size() + kRoom;
    if (text.capacity() < size) text.reserve(size);  // a whole record or none, and always room for that of `fail`
    append(kind, s);
  }
  static constexpr size_t kHead = 2 * sizeof(uint32_t), kRoom = kHead + std::max(kNoMemory.size(), kFault.size());
  void append(uint32_t kind, std::string_view s) {
    const uint32_t head[2] = {kind, static_cast<uint32_t>(s.size())};
    text.append(reinterpret_cast<const char*>(head), kHead);
    text += s;
  }
  void tellDiagnostics() {
    std::vector<CompiledDiag>& all = k->diagList->diags;
    if (all.size() == diagnosed) return;
    record(VAMS_CORE_TURN_TOLD, renderSorted({all.begin() + static_cast<ptrdiff_t>(diagnosed), all.end()}));
    diagnosed = all.size();
  }
  // The name that %m says: the instance's in place of the module's.
  void rename(std::string_view path) {
    for (elab::Scope& s : k->scopes)
      if (const size_t end = s.path.find('.'); !s.path.empty()) s.path.replace(0, std::min(end, s.path.size()), path);
  }
};

}  // namespace
}  // namespace vams::dig

using vams::dig::Turn;

extern "C" {
void* vams_turn_open(const vams_core_digital* digital, const char* path) try {
  std::unique_ptr<vams::dig::ProgramKernel> k(
      vams::dig::makeKernel(static_cast<const vams::dig::vd_program*>(digital->program)));
  return k ? new Turn(*digital, std::move(k), path) : nullptr;
} catch (...) {  // the caller may be in C
  return nullptr;
}
void vams_turn(void* instance, vams_core_turn* t) try {
  static_cast<Turn*>(instance)->turn(*t);
} catch (const std::bad_alloc&) {
  static_cast<Turn*>(instance)->fail(*t, Turn::kNoMemory);
} catch (...) {
  static_cast<Turn*>(instance)->fail(*t, Turn::kFault);
}
void vams_turn_close(void* instance) {
  delete static_cast<Turn*>(instance);
}
}
