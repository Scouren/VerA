// What a program's code and its kernel share of the threads of a bench as one function: made by
// src/backend/digital_fuse.h, run by src/dig/fuse.cpp. (kernel.h's programLayout() has a version to raise.)
#pragma once
#include "vams/dig/kernel.h"

namespace vams::dig {
// The `repeat` loops around statement `pc`, of those that begin at `from` or later.
inline uint32_t loopsAround(const Code& c, uint32_t pc, uint32_t from) {
  uint32_t n = 0;
  for (uint32_t i = from; i <= pc; ++i) n += c.ins[i].op == SOp::RepeatTest && pc < c.ins[i].a;
  return n;
}
extern "C" {
// The threads of a bench as one function (src/backend/digital_fuse.h), and what waits while it
// does not run: as the event queue would hold it (src/dig/fuse.cpp).
struct vd_fuse {
  static constexpr uint32_t kTasks = 24, kLoops = 8, kRing = 128, kMember = 0x80000000u, kCond = 0x40000000u,
                            kJoin = 0x20000000u;
  vd_loop loop;  // first: Kernel::loopEnter's
  struct Item {
    uint32_t code;  // below 32: a task; 32 the sweep; 33 the cycle; 34 the nets that somebody waits for; 64 + n: a
                    // non-blocking write of variable n; 128 + n: group n
    uint32_t pad;
    uint64_t a, b;
  };
  struct Task {             // a thread, a branch of a `fork` in one, or a process of Plan::exact
    uint32_t pc, waits;     // pc: all ones: no thread is at work there; waits: the statement after the event control it
                            // waits at; + kCond: the `wait` it stands at; or 0
    uint32_t queued, join;  // queued: (exact); join: it stands at a `fork`, this many branches of which are at work
    uint64_t time, seq, serial;  // time: when it goes on, or all ones; seq, serial: the order of two of them
    int64_t loops[kLoops];
  };
  uint32_t running;  // the task that runs, or all ones
  uint32_t sweepQueued, cycleQueued, netLater, groupQueued;
  uint32_t passed;  // (Plan::delays) the logic was to settle at this time, and the groups of loop.pending to run
  uint32_t head, tail, nbaTail;
  uint64_t serial, seq;
  uint64_t groupSerial[32];
  Item *active, *nba;  // the rings: active[head .. tail), nba[0 .. nbaTail)
  Task tasks[kTasks];
  Item rings[2][kRing];
};
struct vd_fusion {
  void (*run)(vd_hot* h, vd_fuse* f);
  uint32_t numTasks, count, inputs, numNba;
  const uint32_t* tasks;  // seven per task: its process, its Sense target (all ones: a thread; kMember + g: of group g,
                          // in no component), its points [from, to), for a branch of a `fork` the task that has the
                          // fork, else all ones, and its statements [from, to)
  const uint32_t* points;  // (statement it can go on at, loops around it, event control, or kCond + the condition of a
                           // `wait`, or kJoin: a `fork`, or all ones: a delay)
  const uint32_t* objs;    // the variables it writes, `count`: first the `inputs`
  const uint32_t* nba;     // those of the codes 64 + n
  const uint32_t* looks;   // Plan::units: assignments of nets that somebody waits for
  uint32_t numLooks, pad;
};
}
}  // namespace vams::dig
