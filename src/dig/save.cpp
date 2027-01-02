// $save, $incsave and $restart (IEEE 1364-2005 Annex C.8).
//
// A state is what a run has made of the tables of its design: values, threads, what waits for what, the event queue, open
// files. Whoever reads it has the same design, makes the tables anew (Kernel::start) and goes on from there: in the same
// run, in another one of `vera --run`, or in a compiled program. So it is written in the form of the event queue, which
// all of them understand: components leave their kernels first, and the netlist tells the tables what it has on its way.
// What can be made again from the design and the rest (plans, netlists, recipes, kernels) is not in it.
//
// The members of every structure are named one by one below: one that is added does not compile here until somebody has
// decided whether it is a part of the state.
#include <algorithm>
#include <bit>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>

#include "image_io.h"
#include "vams/base/hash.h"
#include "vams/dig/kernel.h"

namespace vams::dig {
namespace bytes {
namespace {

using FrameRefs = std::vector<std::shared_ptr<Frame>>;
struct StateWriter : Writer {
  std::unordered_map<const Frame*, uint32_t> number;  // of the activations that somebody is in, or waits in
};
struct StateReader : Reader {
  FrameRefs frames;
};

// What has a `state` of its own (vams/sim).
template <class A, class T, class Fn>
  requires requires(T& t) { t.state([](auto&...) {}); }
void fields(A&, T& t, Fn&& f) {
  t.state(f);
}

#define F(...) f(__VA_ARGS__)
#define MEMBERS [[maybe_unused]] auto&
template <class A, class Fn>
void fields(A&, Event& e, Fn&& f) {
  MEMBERS[kind, width, a, b, lo, x, y] = e;
  F(kind, width, a, b, lo, x, y);
}
template <class A, class Fn>
void fields(A&, Value& v, Fn&& f) {
  MEMBERS[bits, r, isReal] = v;
  F(bits, r, isReal);
}
template <class A, class Fn>
void fields(A&, Frame& x, Fn&& f) {
  MEMBERS[routine, vals, reals, caller] = x;  // (caller: for an application)
  F(routine, vals, reals);
}
template <class A, class Fn>
void fields(A&, ScopeEntry& s, Fn&& f) {
  MEMBERS[scope, exit, callDepth, loopDepth, tempDepth, frameDepth, code, inherited, isCall] = s;
  F(scope, exit, callDepth, loopDepth, tempDepth, frameDepth, code, inherited, isCall);
}
template <class A, class Fn>
void fields(A&, CallEntry& c, Fn&& f) {
  MEMBERS[code, pc, outputs, routine, pushedFrame] = c;
  F(code, pc, outputs, routine, pushedFrame);
}
template <class A, class Fn>
void fields(A&, Thread::NbaPart& p, Fn&& f) {
  MEMBERS[obj, elem, lo, width, valid, isReal] = p;
  F(obj, elem, lo, width, valid, isReal);
}
template <class A, class Fn>
void fields(A&, Thread& t, Fn&& f) {
  MEMBERS[code, pc, tid, state, gen, parent, joinCount, joinTarget, waitingJoin, detached, calls, scopes, loops, temps,
          frames, waiters, nbaParts, nbaValue, nbaReal, nbaEvent, nbaRepeat] = t;
  F(code, pc, tid, state, gen, parent, joinCount, joinTarget, waitingJoin, detached, calls, scopes, loops, temps,
    frames, waiters, nbaParts, nbaValue, nbaReal, nbaEvent, nbaRepeat);
}
template <class A, class Fn>
void fields(A& a, Waiter& w, Fn&& f) {
  MEMBERS[thread, serial, expr, edge, live, isReal, fn, place, last, lastIndex, lastReal, frames] = w;
  bool placed = place.width != 0;
  F(thread, serial, expr, edge, live, isReal, placed, last, lastIndex, lastReal, frames);
  if constexpr (A::reading) place.width = placed, fn = nullptr;  // (Loader::findPlaces)
}
template <class A, class Fn>
void fields(A&, DisplayCall& c, Fn&& f) {
  MEMBERS[task, args, scope, node] = c;
  F(task, args, scope, node);
}
template <class A, class Fn>
void fields(A&, MonitorState& m, Fn&& f) {
  MEMBERS[active, enabled, call, firstArg, fd, seen, changed, serial, first, frames] = m;
  F(active, enabled, call, firstArg, fd, seen, changed, serial, first, frames);
}
template <class A, class Fn>
void fields(A&, Kernel::PlanRun& r, Fn&& f) {
  MEMBERS[dirty, armed, sweepDirty, ran, unran, memberArmed, queued, armedMembers, serial, last, unarmed, starting,
          sweepQueued, inSweep, cellsMoved, thread] =
      r;  // (nobody is in a sweep where a thread calls $save, and before it ran cells have settled)
  F(dirty, armed, sweepDirty, ran, unran, memberArmed, queued, armedMembers, serial, last, unarmed, starting,
    sweepQueued);
}
template <class A, class Fn>
void fields(A&, Kernel::WideValues& w, Fn&& f) {
  MEMBERS[values, free] = w;
  F(values, free);
}
template <class A, class Fn>
void fields(A&, Kernel::NetPending& p, Fn&& f) {
  MEMBERS[gen, target, active] = p;
  F(gen, target, active);
}
template <class A, class Fn>
void fields(A&, Kernel::DecayState& d, Fn&& f) {
  MEMBERS[gen, storing] = d;
  F(gen, storing);
}
template <class A, class Fn>
void fields(A&, OverrideRt& o, Fn&& f) {
  MEMBERS[obj, elem, lo, width, expr, offset, scope, serial, force, isReal, pending, value, real] = o;
  F(obj, elem, lo, width, expr, offset, scope, serial, force, isReal, pending, value, real);
}
template <class A, class Fn>
void fields(A&, PlaRt& p, Fn&& f) {
  MEMBERS[mem, inputs, outputs, scope, gate, plane, pending] = p;
  F(mem, inputs, outputs, scope, gate, plane, pending);
}
template <class A, class Fn>
void fields(A&, Kernel::DumpVar& v, Fn&& f) {
  MEMBERS[obj, events] = v;
  F(obj, events);
}
template <class A, class Fn>
void fields(A&, Kernel::DumpState& d, Fn&& f) {
  MEMBERS[file, fileText, requested, started, off, time, limit, scopes, objs, vars] = d;
  F(file, fileText, requested, started, off, time, limit, scopes, objs, vars);
}
template <class A, class Fn>
void fields(A&, sim::FileState& s, Fn&& f) {
  MEMBERS[path, size, tail, regular, text] = s;
  F(path, size, tail, regular, text);
}
template <class A, class Fn>
void fields(A&, sim::FileTable::Saved::Open& o, Fn&& f) {
  MEMBERS[id, name, type, isMcd, lastError, file, at, atEnd, pushed] = o;
  F(id, name, type, isMcd, lastError, file, at, atEnd, pushed);
}
template <class A, class Fn>
void fields(A&, sim::FileTable::Saved& s, Fn&& f) {
  MEMBERS[files, written, nextFd, logName, logOpen, logging, log] = s;
  F(files, written, nextFd, logName, logOpen, logging, log);
}
template <class A, class Fn>
void fields(A&, DumpFile::Saved& s, Fn&& f) {
  MEMBERS[isOpen, file, size, limit, pendingTime, lastTime, timePending, stopped, anyTime] = s;
  F(isOpen, file, size, limit, pendingTime, lastTime, timePending, stopped, anyTime);
}
template <class A, class Fn>
void fields(A&, simd::DumpLine& l, Fn&& f) {
  MEMBERS[a, b, tail, width, tailSize] = l;
  F(a, b);
  for (char& c : tail) F(c);
  F(width, tailSize);
}
template <class A, class Fn>
void fields(A&, Kernel::DumpPorts::Port& p, Fn&& f) {
  MEMBERS[obj, lo, width, scope, code, dir] = p;
  F(obj, lo, width, scope, code, dir);
}
// The run-time part of the tables that the design has (image_io.h has them whole).
template <class A, class Fn>
void running(A&, ContAssign& c, Fn&& f) {
  MEMBERS[lval, expr, scope, node, drivers, delay, delays, str0, str1, isReal, generation, last, hasLast, isPort,
          collapsed, srcObj, pathOut, pathInside, sdfDelay, loads, pathBits, driven] = c;
  F(generation, last, hasLast, pathBits, driven);
}
template <class A, class Fn>
void running(A&, Driver& d, Fn&& f) {
  MEMBERS[obj, elem, lo, width, value, str0, str1, strength, scope] = d;
  F(value, strength);
}
template <class A, class Fn>
void running(A&, Gate& g, Fn&& f) {
  MEMBERS[kind, scope, node, outputs, outDrivers, inputs, delay, delays, str0, str1, udp, generation, state, udpState,
          outStrength, lastStrength, lastInputs, hasLast, name, inputPlaces] = g;
  F(generation, state, udpState, outStrength, lastStrength, lastInputs, hasLast);
}
template <class A, class Fn>
void running(A&, SwitchRt& s, Fn&& f) {
  MEMBERS[a, b, ctl, enable, activeHigh, resistive, state, pendingState, hasPending, delay, delays, generation, scope,
          node, isPort] = s;
  F(state, pendingState, hasPending, generation);
}
template <class A, class Fn>
void running(A&, PathRt& p, Fn&& f) {
  MEMBERS[dst, dstLo, dstWidth, full, srcs, srcExprs, srcLo, srcWidth, delay, delayNode, node, condNode, delayExprs,
          cond, ifnone, condText, limits, edge, edgeSensitive, scope, srcTime, srcLast, srcPlaces] = p;
  F(srcTime, srcLast);
}
template <class A, class Fn>
void running(A&, TimingCheckRt& t, Fn&& f) {
  MEMBERS[check, scope, node, name, refExpr, dataExpr, refCond, dataCond, stampCond, checkCond, notifier, lastRef,
          lastData, refPlace, dataPlace, seenRef, seenData, timerAt, timerGen, hasSigned, rawLimit, rawLimit2, refSig,
          dataSig, refDelay, dataDelay] = t;
  F(lastRef, lastData, seenRef, seenData, timerAt, timerGen);
  check.state(f);
}
#undef MEMBERS
#undef F

template <class A>
void io(A& a, FrameRefs& v) {
  uint64_t n = v.size();
  if (!count(a, n)) return;
  if constexpr (A::reading) v.assign(n, nullptr);
  for (std::shared_ptr<Frame>& f : v) {
    uint32_t number = 0;
    if constexpr (!A::reading) number = a.number.at(f.get());
    a.raw(number);
    if constexpr (A::reading) {
      if (number < a.frames.size())
        f = a.frames[number];
      else
        a.ok = false, f = std::make_shared<Frame>();
    }
  }
}
}  // namespace
}  // namespace bytes

namespace {
using bytes::io;
using bytes::StateReader;
using bytes::StateWriter;

constexpr char kMagic[] = "vera-state ";
constexpr uint32_t kFormat = 2;  // raise it when the contents change
// What the structures are whose bytes are written as they are.
constexpr uint64_t kLayout = programLayout() ^ (sizeof(Event) << 8 | sizeof(Watch) << 16 | sizeof(ScopeEntry) << 24 |
                                                sizeof(simd::DumpLine) << 32 | uint64_t(kFormat) << 40);
// Before the state: the magic, the format, kLayout, the design's digest, the size of the state and its hash.
std::string headerOf(uint64_t design, const std::string& state) {
  StateWriter w;
  w.out.append(kMagic, sizeof kMagic - 1);
  w.raw(static_cast<uint8_t>(kFormat)), w.raw(kLayout), w.raw(design), w.raw(uint64_t(state.size())),
      w.raw(hashString(state));
  return std::move(w.out);
}

// Both directions. Reading, the kernel has the tables of its design, as they are before time 0.
template <class A>
struct State {
  A& a;
  Kernel& k;
  sim::FileTable::Saved saved = {};         // the files: read here, and looked at when all the rest is known to be good
  std::vector<DumpFile::Saved> dumps = {};  // ... of `vcd`, then of `dumpPorts`

  void f(auto&... xs) { (io(a, xs), ...); }

  // A part with its length, so that a part that is not read to its end is seen.
  void part(uint32_t number, auto&& fn) {
    uint32_t is = number;
    uint64_t size = 0;
    f(is, size);
    if constexpr (A::reading) {
      if (!a.ok || is != number || size > uint64_t(a.end - a.p)) return void(a.ok = false);
      const char* const end = std::exchange(a.end, a.p + size);
      fn();
      a.ok = a.ok && a.p == a.end;
      a.end = end;
    } else {
      const size_t at = a.out.size();
      fn();
      size = a.out.size() - at;
      std::memcpy(a.out.data() + at - sizeof size, &size, sizeof size);
    }
  }
  // Every one of a table that has as many here.
  void each(auto& table, auto&& fn) {
    uint64_t n = table.size();
    f(n);
    if (n != table.size()) return void(a.ok = false);
    for (auto& x : table)
      if (a.ok) fn(x);
  }
  void running(auto& table) {
    each(table, [&](auto& x) { bytes::running(a, x, [&](auto&... xs) { (io(a, xs), ...); }); });
  }

  // ---- what the design has, with what the run has made of it ----
  void tables() {
    f(k.annotated);
    if constexpr (A::reading)
      if (k.annotated) k.digest = k.designDigest();
    if (k.annotated) {  // all that $sdf_annotate may have changed
      f(k.assigns, k.drivers, k.gates, k.switches, k.timingChecks, k.paths, k.portPaths, k.netDelays);
      f(k.design.params, k.design.exprs, k.design.consts, k.design.realConsts);
    }
    running(k.assigns), running(k.drivers), running(k.gates), running(k.switches), running(k.paths),
        running(k.timingChecks);
    f(k.overrides, k.freeOverrides, k.overrideSerial, k.objOverrides, k.afterForce_);
    f(k.netStrength, k.netPending, k.decays);
  }
  // Per declaration: of each element its bits, then those that say x and z if there are any.
  void values() {
    for (uint32_t o = 0; o < k.objects.size() && a.ok; ++o) {
      const Object& d = k.objects[o];
      const uint32_t slot = k.ort(o).slot;
      if (d.isAuto || slot == kNone32 || k.rep(o) != o) continue;
      if (d.kind == ObjKind::Real) {
        for (uint32_t e = 0; e < d.count; ++e) a.raw(k.reals[slot + e]);
        continue;
      }
      LogicVec* const cells = k.vals.data() + slot;
      const uint32_t width = d.count ? cells[0].width() : 0;  // (an event's is a count of its triggers)
      uint8_t unknown = 0;
      if constexpr (!A::reading)
        unknown = std::any_of(cells, cells + d.count, [](const LogicVec& v) { return v.hasUnknown(); });
      a.raw(unknown);
      const size_t size = (size_t(width) + 7) / 8;
      auto plane = [&](auto&& of) {
        if constexpr (A::reading) {
          if (size * d.count > size_t(a.end - a.p)) return void(a.ok = false);
          for (uint32_t e = 0; e < d.count; ++e, a.p += size) std::memcpy(of(cells[e]), a.p, size);
        } else {
          for (uint32_t e = 0; e < d.count; ++e) a.out.append(reinterpret_cast<const char*>(of(cells[e])), size);
        }
      };
      if constexpr (A::reading)
        for (uint32_t e = 0; e < d.count; ++e) cells[e] = LogicVec(width);
      plane([](LogicVec& v) { return v.a(); });
      if (unknown) plane([](LogicVec& v) { return v.b(); });
      if constexpr (A::reading)
        for (uint32_t e = 0; e < d.count; ++e) cells[e].normalize();
    }
  }

  // ---- what is under way ----
  void frames() {
    if constexpr (A::reading) {
      uint64_t n = 0;
      if (!count(a, n)) return;
      a.frames.resize(n);
      for (std::shared_ptr<Frame>& x : a.frames) f(*(x = std::make_shared<Frame>()));
      return;
    } else {
      bytes::FrameRefs all;
      auto take = [&](const bytes::FrameRefs& refs) {
        for (const std::shared_ptr<Frame>& x : refs)
          if (a.number.try_emplace(x.get(), static_cast<uint32_t>(all.size())).second) all.push_back(x);
      };
      for (const Thread& t : k.threads) take(t.frames);
      for (const Waiter& w : k.waiters) take(w.frames);
      take(k.monitor.frames);
      for (const MonitorState& m : k.fmonitors) take(m.frames);
      uint64_t n = all.size();
      f(n);
      for (const std::shared_ptr<Frame>& x : all) f(*x);
    }
  }
  void threads() {
    f(k.threads, k.freeThreads, k.waiters, k.freeWaiters, k.waiterSerial, k.goesOn, k.planRun);
    f(k.netlist.woken.words, k.netlist.stale.words, k.netlist.generation);
    // Who watches since the run began, in its order; those that have ended are left out.
    std::vector<std::pair<uint32_t, Watch>> watches;
    if constexpr (!A::reading)
      for (uint32_t o = 0; o < k.watchers.size(); ++o) {
        k.dropStale(o);
        for (size_t i = k.netlist.fans[o].dynamic; i < k.watchers[o].size(); ++i)
          watches.emplace_back(o, k.watchers[o][i]);
      }
    f(watches);
    if constexpr (A::reading) {
      for (uint32_t o = 0; o < k.watchers.size(); ++o) k.watchers[o].resize(k.netlist.fans[o].dynamic);
      for (const auto& [o, w] : watches) {
        if (o >= k.watchers.size()) return void(a.ok = false);
        k.watchers[o].push_back(w);
      }
      for (uint32_t o = 0; o < k.watchers.size(); ++o) k.noteWatches(o);
    }
  }
  void queue() {
    f(k.now, k.wideValues, k.movedAt_);
    std::vector<Event> events;
    if constexpr (A::reading) {
      k.sched.startAt(k.now);
      uint64_t lists = 0, t = 0;
      uint8_t region = 0;
      if (!count(a, lists)) return;
      for (; lists-- && a.ok;) {
        f(t, region, events);
        if (t < k.now || region > static_cast<uint8_t>(sim::Region::Postponed)) a.ok = false;
        for (const Event& ev : events)
          if (a.ok) k.schedule(t, ev, static_cast<sim::Region>(region));
      }
    } else {
      uint64_t lists = 0;
      k.sched.forEachList([&](uint64_t, sim::Region, const auto&) { ++lists; });
      f(lists);
      k.sched.forEachList([&](uint64_t t, sim::Region r, const auto& list) {
        uint8_t region = static_cast<uint8_t>(r);
        events.assign(list.items + list.head, list.items + list.size);
        // (of a cycle of the components nobody knows here: they have left)
        std::erase_if(events, [](const Event& ev) { return ev.kind == Event::Cycle; });
        f(t, region, events);
      });
    }
  }

  // ---- the system tasks ----
  void tasks() {
    f(k.monitor, k.fmonitors, k.monitorSerial, k.timeFormatUnit, k.timeFormatPrecision, k.timeFormatSuffix,
      k.timeFormatWidth, k.activeTimeformat, k.curScope, k.interactiveScope, k.exitCode, k.hiddenSeed);
    f(k.reset.count, k.reset.value, k.plas, k.queues);
    uint64_t seeds = k.ownSeeds.size();
    if (!count(a, seeds)) return;
    if constexpr (A::reading) k.ownSeeds.resize(seeds);
    for (std::optional<int32_t>& s : k.ownSeeds) {
      bool drawn = s.has_value();
      int32_t seed = s.value_or(0);
      f(drawn, seed);
      if (drawn) s = seed;
    }
    std::vector<std::string> texts;  // by their numbers
    if constexpr (!A::reading)
      for (const std::string* s : k.stringTable) texts.push_back(*s);
    f(texts);
    if constexpr (A::reading)
      for (size_t i = 0; i < texts.size() && a.ok; ++i) a.ok = k.stringId(texts[i]) == i;
  }
  void files() {
    f(k.dump, k.dumpPortsTime);
    uint64_t n = k.dumpPorts.size();
    if (!count(a, n)) return;
    if constexpr (A::reading) k.dumpPorts.resize(n);
    const auto dump = [&](auto& writer) {
      DumpFile::Saved& s = dumps.emplace_back();
      if constexpr (!A::reading) s = writer.save();  // (and it is on the disk, for FileTable::save)
      f(s);
      writer.state([&](auto&... xs) { (io(a, xs), ...); });
    };
    dump(k.vcd);
    for (Kernel::DumpPorts& d : k.dumpPorts) {
      [[maybe_unused]] auto& [file, scopes, ports, w, started, off, limit] = d;
      f(file, scopes, ports, started, off, limit);
      dump(*w);
    }
    if constexpr (!A::reading) saved = k.fio.save();
    f(saved);
  }
  // Whether a dump that has not begun may empty this file when it does: nobody has it, this run has opened it, or the design
  // itself says the name, and would do so without any state.
  bool mayBegin(const std::string& file) {
    const std::string path = k.fio.resolve(file, false);
    std::error_code none;
    if (!std::filesystem::exists(std::filesystem::symlink_status(path, none)) || k.fio.hasWritten(path) ||
        file == Kernel::DumpState().file || file == "dumpports.vcd")
      return true;
    for (const Code& c : k.codes)
      for (const Instr& in : c.ins) {
        if (in.op != SOp::SysTask ||
            (in.a != static_cast<uint32_t>(Sys::Dumpfile) && in.a != static_cast<uint32_t>(Sys::Dumpports)))
          continue;
        for (uint32_t i = 0; i < k.extra[in.b]; ++i)
          if (const uint32_t arg = k.extra[in.b + 1 + i]; k.exprs[arg].op == EOp::Const && k.stringArg(arg) == file)
            return true;
      }
    return false;
  }
  // Reading: all files as they were, or none is touched and here is why.
  std::string restoreFiles() {
    std::vector<std::string> later;
    if (!k.dump.started) later.push_back(k.dump.file);
    for (const Kernel::DumpPorts& d : k.dumpPorts)
      if (!d.started) later.push_back(d.file);
    for (const std::string& file : later)
      if (!mayBegin(file)) return "`" + file + "` is there already, and the run had written nothing to it";
    std::vector<sim::FileState> open;
    for (const DumpFile::Saved& d : dumps)
      if (d.isOpen) open.push_back(d.file);
    if (const std::string why = k.fio.restore(saved, open); !why.empty()) return why;
    bool all = k.vcd.restore(dumps[0]);
    for (size_t i = 0; i < k.dumpPorts.size(); ++i) all = k.dumpPorts[i].w->restore(dumps[i + 1]) && all;
    return all ? "" : "a dump cannot be opened";
  }

  void all() {
    // The kernel's own members cannot be named like the others (it has a base class). Whoever makes it larger decides here,
    // too: is it a part of the state?
    // Not in it, and why:
    // * made from the design, or from what is in it: plan, codes, netlist (but for its turns), flat, slots, tables of drivers, `shown_`.
    // * empty while a thread is at a statement: direct_, quiet_, loop_, notify*, shownValues_; `curThread` is `goesOn`.
    // * a program's alone: `cycle`, `fuse_`, `settled_`. The components have left, so their variables are in `values`. How long they wait
    //   before they try to enter again costs time, never an answer.
    // * of this run: the options, `plusargs`, the transcript. Of mixed designs (`paused_`) and applications: they are refused.
    // A program must find in a state of --run what it asks before a component enters (enterCycles), though --run never asks: that a
    // variable of an `always @*` block is a function of what the block reads, but for planRun.dirty, planRun.ran, overrides, afterForce_.
#if defined(__GLIBCXX__) && defined(__x86_64__) && !defined(_GLIBCXX_DEBUG)
    static_assert(sizeof(Kernel) == 41128);
#endif
    part(1, [&] { tables(); });
    part(2, [&] { values(); });
    if constexpr (A::reading) {
      if (!a.ok) return;
      k.makeNetlist();
    }
    part(3, [&] { frames(), threads(); });
    part(4, [&] { queue(); });
    part(5, [&] { tasks(); });
    part(6, [&] { files(); });
  }
};
}  // namespace

// The design, by what a state goes by: the numbers of everything and what the statements say.
uint64_t Kernel::designDigest() const {
  uint64_t h = hashString("design");
  auto add = [&](uint64_t v) {
    h = hashCombine(h, v);
  };
  for (const Scope& s : scopes) h = hashString(s.path, h);
  for (const Object& o : objects) {
    h = hashString(symText(o.name), h);
    add(uint64_t(o.width) << 32 | o.count), add(uint64_t(o.kind) << 32 | uint64_t(o.isAuto) << 40 | o.scope);
  }
  for (const Expr& e : exprs)
    add(uint64_t(e.op) << 32 | uint64_t(e.flags) << 40 | e.width), add(uint64_t(e.a) << 32 | e.b), add(e.c);
  for (size_t i = 0; i < consts.size(); ++i)
    for (uint32_t w = 0; w < consts[i].words(); ++w) add(consts[i].a()[w]), add(~consts[i].b()[w]);
  for (size_t i = 0; i < realConsts.size(); ++i) add(std::bit_cast<uint64_t>(realConsts[i]));
  for (const Code& c : codes)
    for (const Instr& in : c.ins)
      add(uint64_t(in.op) << 32 | uint64_t(in.flags) << 40 | in.a), add(uint64_t(in.b) << 32 | in.c);
  for (uint64_t n :
       {extra.size(), lvals.size(), eventControls.size(), assigns.size(), drivers.size(), gates.size(), switches.size(),
        processes.size(), paths.size(), timingChecks.size(), plan.units.size(), plan.groups.size(), plan.exact.size()})
    add(n);
  for (const Plan::Unit& u : plan.units) add(uint64_t(u.proc) << 32 | u.id);
  for (uint32_t m : plan.members) add(m);
  for (Plan::Mode m : plan.mode) add(static_cast<uint64_t>(m));
  return h;
}

void Kernel::saveState(uint32_t node, const std::string& name) {
  const char* why = !restartable                        ? "only a digital design that runs on its own can be restarted"
                    : vpiOn                             ? "what a VPI application holds is not known here"
                    : callDepth || curThread == kNone32 ? "a function has no place at which the run could go on"
                                                        : nullptr;
  if (why) return runTimeWarning(node, "`$save` saves nothing: " + std::string(why) + " (IEEE 1364-2005 Annex C.8)");
  endQuiet();
  flushDirect();
  leaveAll();
  mayReturn();
  tellTables();
  // The thread goes on behind this statement, before anything else that waits.
  Thread& th = threads[curThread];
  const ThreadState state = std::exchange(th.state, ThreadState::Waiting);
  ++th.pc, goesOn = curThread;
  StateWriter w;
  State<StateWriter>{w, *this}.all();
  --th.pc, goesOn = kNone32, th.state = state;
  std::ofstream to(fio.resolve(name, false), std::ios::binary);
  to << headerOf(annotated ? digest : designDigest(), w.out) << w.out;
  to.close();
  if (!to) runTimeWarning(node, "`$save`: cannot write `" + name + "`");
}

void Kernel::restartFrom(uint32_t node, const std::string& name) {
  finished = true;
  auto fail = [&](const std::string& why) {
    runTimeError(node, "`$restart`: " + why + " (IEEE 1364-2005 Annex C.8)");
  };
  if (!restartable || vpiOn)
    return fail("only a digital design that runs on its own, without a VPI application, can be restarted");
  std::ifstream from(fio.resolve(name, true), std::ios::binary);
  auto state = std::make_unique<std::string>(std::istreambuf_iterator<char>(from), std::istreambuf_iterator<char>());
  const std::string mine = headerOf(annotated ? digest : designDigest(), "");
  const size_t design = sizeof kMagic + 8, size = design + 8;
  if (!state->starts_with(kMagic)) return fail("`" + name + "` has no state that `$save` has written");
  if (state->compare(0, design, mine, 0, design) != 0)
    return fail("`" + name + "` has the state of another version of VerA");
  if (state->compare(design, 8, mine, design, 8) != 0) return fail("`" + name + "` has the state of another design");
  uint64_t is[2] = {};
  if (state->size() >= mine.size()) std::memcpy(is, state->data() + size, sizeof is);
  *state = state->size() >= mine.size() ? state->substr(mine.size()) : std::string();
  if (is[0] != state->size() || is[1] != hashString(*state)) return fail("`" + name + "` is damaged");
  restart = std::move(state), restartNode = node;
  reset.requested = true;
}

// A run that begins where another one was saved: the tables of the design are there, and nothing has happened.
void Kernel::loadState() {
  const std::unique_ptr<std::string> state = std::move(restart);
  elaborating = false;
  startPlan();
  StateReader r{{state->data(), state->data() + state->size()}, {}};
  State<StateReader> s{r, *this};
  s.all();
  const std::string why = !r.ok || r.p != r.end || !stateFits() ? "the state is damaged" : s.restoreFiles();
  if (why.empty()) {
    findPlaces();
    if (dump.started && vcd.isOpen()) startDumpWatch();
    return;
  }
  // (The run ends here, and the end of its time step is not to do anything for what it has read: a dump would begin.)
  sched.clear();
  monitor = {}, fmonitors.clear(), dump = {}, dumpPorts.clear();
  goesOn = kNone32, finished = true;
  runTimeError(restartNode, "`$restart`: " + why + " (IEEE 1364-2005 Annex C.8)");
}

// (A file is whole: its hash has been looked at. This is for one that somebody has made, or that a fault has.)
bool Kernel::stateFits() const {
  bool ok = true;
  const auto in = [&](uint64_t i, const auto& table) {
    return i < table.size();
  };
  const auto none = [&](uint32_t i, const auto& table) {
    return i == kNone32 || i < table.size();
  };
  const auto listOf = [&](uint32_t at) {
    return at < extra.size() && extra[at] < extra.size() - at;
  };
  const auto cell = [&](uint32_t obj, uint32_t elem) {
    return obj < objects.size() && elem < objects[obj].count;
  };
  const auto place = [&](uint32_t code, uint32_t pc) {
    return code < codes.size() && pc <= codes[code].ins.size();
  };
  const auto need = [&](bool good) {
    ok = ok && good;
  };
  const auto frames = [&](const std::vector<std::shared_ptr<Frame>>& all) {
    for (const std::shared_ptr<Frame>& x : all)
      need(x && in(x->routine, routineRt) && x->vals.size() == routineRt[x->routine].frameVals &&
           x->reals.size() == routineRt[x->routine].frameReals);
  };
  const auto shown = [&](const DisplayCall& c) {  // its task is one that prints, or it prints nothing: displayKind
    need(in(c.scope, scopes) && listOf(c.args));
    for (uint32_t i = 0; ok && i < extra[c.args]; ++i) need(in(extra[c.args + 1 + i], exprs));
  };
  // ---- what the design has ----
  for (const ContAssign& a : assigns) {
    need(in(a.lval, lvals) && in(a.expr, exprs));
    const uint32_t width = ok ? lvals[a.lval].width : 0;
    need((!a.last.width() || a.last.width() == width) && (!a.driven.width() || a.driven.width() == width) &&
         (a.pathBits.empty() || a.pathBits.size() == width));
  }
  for (const Driver& d : drivers)
    need(d.value.width() == d.width && (d.strength.empty() || d.strength.size() == d.width));
  for (const Gate& g : gates) need(g.lastInputs.empty() || g.lastInputs.size() == g.inputs.size());
  for (const PathRt& p : paths)
    need(p.srcLast.size() == p.srcs.size() && p.srcExprs.size() == p.srcs.size() &&
         (p.srcTime.size() == 1 || p.srcTime.size() == p.dstWidth));
  for (const OverrideRt& o : overrides)
    need(!o.serial || (cell(o.obj, o.elem) && none(o.expr, exprs) && in(o.scope, scopes)));
  for (const auto& [o, ids] : objOverrides) {
    need(in(o, objects));
    for (uint32_t id : ids) need(in(id, overrides));
  }
  for (uint32_t id : freeOverrides) need(in(id, overrides));
  for (uint32_t u : afterForce_) need(in(u, plan.units));
  const auto ofNet = [&](uint64_t key, size_t width) {
    const uint32_t o = static_cast<uint32_t>(key >> 32);
    need(cell(o, static_cast<uint32_t>(key)) && (!width || width == objects[o].width));
  };
  for (const auto& [key, s] : netStrength) ofNet(key, s.size());
  for (const auto& [key, p] : netPending) ofNet(key, p.target.width());
  for (const auto& [key, d] : decays) ofNet(key, 0);
  // ---- threads and who waits ----
  for (const Thread& t : threads) {
    need(place(t.code, t.pc) && none(t.parent, threads) && t.state <= ThreadState::Done);
    for (const CallEntry& c : t.calls) need(place(c.code, c.pc) && none(c.outputs, extra) && in(c.routine, routines));
    for (const ScopeEntry& s : t.scopes) need(in(s.scope, scopes) && place(s.code, s.exit));
    for (uint32_t w : t.waiters) need(in(w, waiters));
    for (const Thread::NbaPart& p : t.nbaParts) need(!p.valid || cell(p.obj, p.elem));
    need(!t.detached || in(t.nbaEvent, eventControls));
    frames(t.frames);
  }
  for (const Waiter& w : waiters) need(!w.live || (in(w.thread, threads) && in(w.expr, exprs) && w.edge <= 4));
  for (const Waiter& w : waiters) frames(w.frames);
  for (uint32_t t : freeThreads) need(in(t, threads));
  for (uint32_t w : freeWaiters) need(in(w, waiters));
  need(in(goesOn, threads));
  for (uint32_t o = 0; o < watchers.size(); ++o)
    for (size_t i = netlist.fans[o].dynamic; i < watchers[o].size(); ++i)
      switch (const Watch& w = watchers[o][i]; w.kind) {
        case Watch::Waiter: need(in(w.id, waiters)); break;
        case Watch::Monitor: need(w.id <= fmonitors.size()); break;
        case Watch::Override: need(in(w.id, overrides)); break;
        case Watch::Pla: need(in(w.id, plas)); break;
        case Watch::PathSource: need(in(w.id, paths)); break;
        default: need(false);
      }
  const PlanRun& r = planRun;
  const auto sized = [&](const auto& table, size_t n) {
    need(table.size() == (plan.on ? n : 0));
  };
  const size_t targets = plan.groups.size() + plan.exact.size();
  sized(r.dirty, plan.units.size() / 64 + 2), sized(r.armed, plan.units.size() / 64 + 2),
      sized(r.ran, plan.units.size());
  sized(r.memberArmed, plan.members.size()), sized(r.queued, targets), sized(r.armedMembers, plan.groups.size());
  sized(r.serial, targets), sized(r.last, objects.size());
  for (const Bits* b : {&netlist.woken, &netlist.stale}) need(b->words.size() == netlist.elements.size() / 64 + 1);
  // ---- the queue ----
  const auto element = [&](uint64_t i) {
    return in(i, netlist.elements) &&
           (netlist.elements[i].id != kNone32 || (i >= netlist.units && plan.units[i - netlist.units].id != kNone32));
  };
  for (uint32_t i : wideValues.free) need(in(i, wideValues.values));
  sched.forEachPending([&](uint64_t, const Event& ev) {
    switch (ev.kind) {
      case Event::Resume: return need(in(ev.a, threads));
      case Event::Evaluate:
      case Event::Drive:
        need(ev.b <= netlist.elements.size());
        for (uint64_t i = 0; ok && i < ev.b; ++i) need(element(ev.a + i));
        return;
      case Event::EvaluateSome:
        need(ev.a % 64 == 0);
        for (uint64_t left = ev.x; ok && left; left &= left - 1)
          need(element(ev.a + static_cast<uint64_t>(std::countr_zero(left))));
        return;
      case Event::DriveAssign: return need(in(ev.a, assigns));
      case Event::DriveGate: return need(in(ev.a, gates));
      case Event::DrivePath:
        return need(in(ev.a, assigns) &&
                    (ev.width ? ev.width <= 21 && ev.width == assigns[ev.a].driven.width()
                              : in(ev.y & 0xffffffff, wideValues.values) && in(ev.y >> 32, wideValues.values)));
      case Event::Nba: return need(cell(ev.a, ev.b) && ev.width <= 64 && (ev.width || in(ev.x, wideValues.values)));
      case Event::NbaReal: return need(cell(ev.a, ev.b) && objects[ev.a].kind == ObjKind::Real);
      case Event::Strobe: return shown({ev.a, ev.b, static_cast<uint32_t>(ev.lo), static_cast<uint32_t>(ev.x)});
      case Event::TimingTimer: return need(in(ev.a, timingChecks));
      case Event::TimingDelayed: return need(in(ev.a, timingChecks) && ev.lo >= 0 && ev.lo < 16);
      case Event::SwitchState: return need(in(ev.a, switches));
      case Event::PlaEval: return need(in(ev.a, plas));
      case Event::OverrideEval: return need(in(ev.a, overrides));
      case Event::NetUpdate:
      case Event::NetDecay: return need(cell(ev.a, ev.b));
      case Event::Sweep: return need(plan.on);
      case Event::RunGroup: return need(in(ev.a, plan.groups));
      case Event::RunMember: return need(in(ev.a, plan.members) && in(ev.b, plan.groups));
      case Event::RunExact: return need(in(ev.a, plan.exact));
      case Event::Arm: return need(in(ev.a, processes) && in(ev.a, plan.mode));
      case Event::RunFirst: return need(in(ev.a, processes) && none(ev.b, threads));
      default: return need(false);
    }
  });
  // ---- the system tasks ----
  if (monitor.active) shown(monitor.call), frames(monitor.frames);
  for (const MonitorState& m : fmonitors) shown(m.call), frames(m.frames);
  for (const PlaRt& p : plas)
    need(in(p.mem, objects) && in(p.inputs, exprs) && in(p.outputs, exprs) && in(p.scope, scopes));
  need(in(curScope, scopes) && none(interactiveScope, scopes));
  for (const auto& [s, levels] : dump.scopes) need(in(s, scopes));
  for (uint32_t o : dump.objs) need(in(o, objects));
  for (const DumpVar& v : dump.vars) need(in(v.obj, objects));
  need(vcd.has(dump.vars.size()));
  for (const DumpPorts& d : dumpPorts) {
    for (uint32_t s : d.scopes) need(in(s, scopes));
    for (const DumpPorts::Port& p : d.ports)
      need(in(p.obj, objects) && p.lo <= objects[p.obj].width && p.width <= objects[p.obj].width - p.lo &&
           in(p.scope, scopes));
  }
  return ok;
}

void Kernel::findPlaces() {
  for (Waiter& w : waiters) {
    const bool placed = std::exchange(w.place.width, 0) != 0;
    if (!w.live || w.edge > 2 || w.isReal || w.lastIndex.width()) continue;
    if (WaitPlace p; placed && (findPlace(w.expr, p), p.width == w.last.width()))
      w.place = p;
    else if (program && w.expr < program->numExprs)
      w.fn = program->exprs[w.expr];
  }
}

// The run after a $reset, or after a $restart.
void Kernel::continueFrom(Kernel& old) {
  if (old.restart) {
    restart = std::move(old.restart), restartNode = old.restartNode;
    fio.takeWritten(old.fio);
    return;
  }
  reset.count = old.reset.count + 1;
  reset.value = old.reset.next;
  fio.takeLog(old.fio);
}

}  // namespace vams::dig
