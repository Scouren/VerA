# The event queue: where its instructions go, and what to do (branch `event-queue`, Dec 30)

Reference: main c7f145a7, Release, LLVM 23, programs with `--target-cpu=x86-64-v3`. Counts: callgrind (D1 32 kB, 8 ways), the difference of a run of 30 steps and one
of 10, divided by the steps or by the calls of `Kernel::execute` (an "event"). The designs: `tests/bench/events/*.v`, written for this. "Expected" = an estimate, not measured.

## 1. What an event costs (programs, VAMSC_DIG_PLAN=0)

| design | events a step | instr. an event | D1 misses | biggest tasks, instructions an event (only the 16 largest functions are assigned to tasks) |
|---|---:|---:|---:|---|
| toggles (1,000 `#3 ~a`, a net each) | 3,001 | 1,324 | 15.4 | evaluate 619, resolve 127, pop 92, notify 86, schedule 85, drive 47, delay 46 |
| gates_unit (adders, unit delay) | 4,615 | 1,367 | 14.6 | resolve 704, evaluate 176, pop 92, schedule 86, notify 86, drive 62 |
| gates_mixed (own delays, 10 ps) | 2,698 | 4,212 | 38.2 | resolve 2,969, evaluate 581, schedule 96, pop 94, notify 68, delay 55 |
| bus_bits (1,000 drivers of one net) | 2,267 | 12,118 | 220.0 | resolve 8,868, evaluate 2,052, notify 700 |
| tristate (16 drivers, strengths, pull) | 627 | 13,318 | 156.6 | resolve 10,849, memory 903, evaluate 702 |
| cells (UDP, paths, timing checks) | 6,798 | 1,488 | 19.4 | notify 575, evaluate 278, path and check 104, resolve 94 |
| threads (`#`, `@`, `wait`) | 258 | 11,178 | 24.1 | resolve 9,904 (an output bus of 1,024 bits), wake 387 |
| named events | 961 | 33,447 | 25.0 | resolve 31,846 (the same), wake 488 |
| nba_delay (`q <= #1 d`, 512) | 2,564 | 3,535 | 12.9 | notify 2,746 (an array of nets: all 512 readers at each change), wake 200 |
| memory | 242 | 942 | 11.9 | notify 119, wake 105, pop 97, schedule 90, delay 79 |
| wide_net (1,000 bits as a whole) | 82 | 4,111 | 3.4 | evaluate 1,683 and 1,466 in library copies |

A toggle of `toggles` is three events (port connection, `~a` with its delay, arrival): 3,972 instructions. `--run` takes 1.01 to 1.71 times these counts. With the plan allowed the gate designs, the
buses and the toggles stay on the queue ("no clocked process"): toggles 1,277, bus_bits 8,750, tristate 13,246 instructions an event. `cells` goes to the kernels: 9,946 instructions a step, no events.

## 2. What others do

* Verilator 5.054 `--binary --timing` (default options, so g++ with -Os; whole run of 200 steps, start-up included), instructions a step: toggles 1,567,701 (ours 3,972,157), gates_unit 3,090,355 (ours 6,309,770; with
  the plan 2,538,323), nba_delay 834,008 (ours 9,062,826; with the plan 722,353). `named` ends with its error "Active region did not converge". The outputs were not compared (two states).
  Its scheduler (`verilated_timing.h`, read only) keeps suspended coroutines in a `std::multimap` by time and `#0` ones in a vector: a tree node per delay, so it is no model for us.
* Icarus vvp (`vvp/schedule.cc`, read through a summary of it, not run: it is not installed): a linked list of times, each relative to the one before, searched from the front, with a shortcut for the last;
  a circular list per region; an object per event from pools of fixed size; a virtual call to run it. Good: nothing from the general allocator. Bad: a pointer to follow per event, a walk per new time.
* Time wheels: a table by the low bits of the time makes scheduling and finding the next time independent of how many times wait; far times need a second structure. (Textbook knowledge; my search
  for the papers gave patents only, so no source is cited.)

## 3. Findings

**(a) Interpreted expressions: confirmed, and it is not only `--run`.** A program has a function per assignment only where every operand has at most 64 bits: `a[7]` of a 1,000-bit bus
goes through `ExprEval` in programs too, gates always. A constant select costs 306 instructions an event in `evalIndex` (128-bit arithmetic for a constant), a constant delay a `pow` each time.
*Remedy*: a flat list of operations on two planes (`dig/flat_expr.h`): a select at a constant place, of any vector, is one load; delays in ticks beforehand. It serves `--run`, gates, and programs where they have
no function. *Expected*: 619 -> 40 to 60. Work: M, 350 lines. Risk: an operator with another x/z rule than `lv::`; a test compares both on random expressions.

**(b) Resolution: confirmed, the largest cost of six designs.** `resolveNet` goes over all bits of all drivers of the net. *Remedy*: per driver, before the run: nobody else drives its bits (it writes them
into the net), or strong drivers overlap (resolved word by word over its own range), or the net is special (strengths, pulls, wired logic, switches, net delays, forces): the general way, later for the changed bits
only. *Expected*: 700 to 30,000 -> 15 to 30; special nets 10,800 -> 300. Work: M. Risk: strengths handed on through ports; a net that is forced.

**(c) Events: confirmed.** An event is 72 bytes with a `LogicVec`; schedule and pop cost 177 instructions. *Remedy*: 32 bytes of plain data, values of up to 64 bits in it, wider ones in a pool. A
delayed output stays with its element, so its event needs no value. *One event per driver updated in place: refuted.* An overtaken event keeps its place today, and even one that does nothing makes a
time slot exist, which `$monitor`, dumps and the VPI can see; the generation costs one comparison. *Expected*: 177 -> 45. Work: S.

**(d) Time wheel: confirmed, but small.** Heap, hash and search are part of the 85 of `schedule`. A wheel of 4,096 ticks with a bit per place, the heap for later times. *Expected*: -40 an event. Work: S.
Batches: a change that wakes readers one behind the other becomes one event for all of them; that is the same order as an event each.

**(e) Fan-out by bits: confirmed, with a catch.** Every reader of any bit or element is told: 512 evaluations per changed element in `nba_delay`. But today a reader that is told of a bit it does not
read still gets its place in the queue, and if its own bit changes before its turn it runs at that earlier place. Leaving it out would change the order of one time step. *Remedy that keeps the order*: two bits per
reader, "has a turn" (set for all, 64 at a time, because readers of one object have consecutive numbers) and "reads what has changed" (by rows of bits); at its turn only the second kind is evaluated.
*Expected*: notify 86 -> 25; 2,746 -> about 60. Work: M, 200 lines. Risk: the order; the fuzzers compare with main.

**(f) Prefetch: open.** 12 to 38 misses an event come, by function, from the big records (`ContAssign`, `Gate`, `Driver`, `Event`: all more than a line); smaller records come first, then measure again.

**(g) Equal gates as SIMD words: not now.** Runs of equal elements that switch together exist in `toggles` and not in the adders, where the order of arrival mixes them. The range events of (e) are the place to
do it if a real design shows such runs. Not measured beyond that.

**(h) Not on the list.** Threads: `wake` and `registerWait` make and drop a registration at every wait: 390 to 490 an event. `$setuphold`, paths and UDPs: vectors made per evaluation (`evalPath`, `activePaths`,
`udpInputs`). Both after (a) to (e).

## 4. Is 200 instructions a toggle possible?

A toggle is three events. By hand count, for one that is alone: wake 15, evaluate 35, write the net 20, wake 15 again, evaluate and schedule 60, pop and drive 45: about 190. So 200 is just reachable for `toggles`, and
easier for `bus_bits`-like nets without readers. No bound stands in the way, but there is little room. This is an estimate until step 2 has counts.

## 5. Order

1. Plain events and the wheel (c, d). 2. The netlist: flat expressions, drivers, ranges of readers (a, b, e); these share one table and come together. 3. The general way of nets by bits (b, special nets).
4. Threads and their registrations. 5. UDPs, paths, timing checks. 6. Wide values. 7. Prefetch, SIMD: only where a count asks for it.

## 6. Not known

Icarus's counts. Whether the outputs of Verilator agree. Times on a quiet machine (load was 8 to 12: only counts were taken).

## 7. State on 2026-12-30 (branch `event-queue`, worktree /home/claude/wt/event-queue)

**Done and on main** (539303bf + a guard in Kernel::notify): events of 32 bytes, a time wheel, the netlist of elements
(include/vams/dig/netlist.h, src/dig/netlist.cpp, src/dig/elements.cpp), flat expressions, tests/bench/events, the fuzz
kind `events`. Instructions a step on the queue alone (VAMSC_DIG_PLAN=0), before -> after: toggles 3,972 k -> 421 k,
bus_bits 27.5 M -> 280 k, gates_unit 6.31 M -> 0.94 M, gates_mixed 11.4 M -> 0.77 M, tristate 8.35 M -> 0.73 M, named
32.1 M -> 1.29 M, nba_delay 9.06 M -> 2.03 M, threads 2.88 M -> 0.30 M, cells 10.1 M -> 3.65 M.

**On the branch, not on main** (39ab4bb8, WIP):
- writeNarrow: every write of at most 64 bits goes one way and says which bits changed; a loop without time ends with
  status 3 and constant memory (56b87487: goldens 633 of 633, nothing else run on it).
- The units of Plan::queuedUnits (assignments somebody waits for) are elements behind the others (Netlist::units), with
  the same events, and Event::EvalUnit is gone. The order is the plan's, so no part of a design has to change sides.
  A net whose only readers in the plan are such units has them among its calls (FanOut::units).
- One-bit gates and connections of one or two operands: a table of 32 bits (Element::Bit). Consecutive elements that
  wake or send are collected in registers (ElementRun::woken, sent). Netlist::calm: elements that lose their turn 64 at
  a time.
- Counted with the new library, programs, with the plan, 56b87487 -> branch: toggles 1,212 k -> 290 k (the same as
  without the plan), bus_bits 989 k -> 519 k, gates_mixed 1,506 k -> 1,034 k, ev3.v whole 119.6 M -> 54.9 M.
  Worse: gates_unit 1,458 k -> 1,742 k (without the plan 962 k -> 987 k): see "next", 2.
- **Verified**: programs with the new library against main's, plan on and off, dumps: events, delays, races, designs
  1..12, and eight designs of tests/bench/events: 0 differ. **Not verified**: the whole tree was never built at this
  hash. `vamsc --run`, goldens, unit tests, --exe-vs-run, the other fuzz kinds, rtlil_check --fuzz 60, conformance.

**Next, in this order**
1. Build and verify 39ab4bb8 (list above). Suspects if the order differs: Kernel::markReaders (units woken together),
   NetlistMaker::onlyTurns and addUnitUses, ElementRun::flush before anything else is scheduled.
2. gates_unit: with the plan, ElementRun::wakeRange and wakeAll take 22 % (90,592 calls for 30 steps, one element each):
   a change of the 32-bit `r` has rows of readers, so every call of its list goes through wakeRange. For these, go
   through the stale words, not the calls, or number the readers so that they follow each other. notify, markReaders
   and driveUnit take another 11 %: that is 3.
3. The rest of the sweep (units behind Plan::queuedUnits that no kernel takes): notify, markReaders, evalSwept and
   eventsAt cost about as much as the evaluation. Mark and evaluate words of units as elements are, in the same order.
   This is instead of taking such logic out of the plan, which would change the order in which races come out.
4. `cycles fifo:16` and `start obs-cells:24`, 5.5 and 4.4 % worse than before the queue: the rewritten writeNarrow,
   scheduleWrite, evalUnit and driveUnit are meant to win them back; not measured yet.
5. ev3 to 200 a toggle: an estimate by the instructions of each step says 140 to 180 (port copy 55, cell 42, arrival 44).
   If it stops short, ports that only rename bits (`.a(a[g])`) can be made part of the net by rewriting the reads in
   src/run/digital_ports.cpp; whole nets are already collapsed there. That moves the turn of the readers: ask first.
6. nba_delay (process, registerWait, wake), paths and timing checks (evalPath allocates), values over 64 bits.
7. Native code for elements: only if a profile still shows evaluation, not memory or the queue, as the largest part.

**Tried and refuted**
- Waking only the elements that read a changed bit: the order of races changes. Hence `woken` and `stale` apart.
- Rebuilding the netlist while waiters hold pointers into it (SDF annotation): crash; places are kept by value.
- Making flat code or elements at once for everything: the start got 4 to 20 % slower; hence kOften.
- Scheduling for a time that has passed as if it were to come: a dump's time went back; it counts as now.

**How it is checked**: tools/digital_kinds.sh OLD NEW FROM TO --dump [--exe] compares two builds on every kind, with the
plan and without (tools/digital_against.py is one kind). The old build is a copy of main's vamsc with its libraries,
`gen`, `lto` and `llvm_version*` beside it. tools/digital_count.py says where the instructions of a step go.

## 8. After the pass over the kernel on Dec 30 (44fa6f32 to cbe2e913)

- `notify` asks `FanOut` (marks, sensed) once; `markSwept` marks the sweep's units in one loop; `markReaders` collects units with events of their own in `ElementRun`.
  `Sweeps` is a template parameter of `ElementRunOf`: tested at run time it cost toggles 3 to 4 %.
- What is read again and again has its place kept (`Kernel::placeOf`): event controls, named events, module path sources, signals of timing checks, inputs of general gates.
  By `evalNarrow` instead, cells got 5 % worse: for a plain read the flat code costs more than the tree.
- Instructions a step, 32112e83 -> now: queue alone: named 1,192 k -> 956 k, cells 3,618 k -> 3,192 k, tristate 728 k -> 510 k, nba_delay 1,830 k -> 1,599 k; with the plan:
  gates_unit 1,195 k -> 1,100 k, nba_delay 745 k -> 670 k.
- Left: `timingEvent` and `pathSourceChanged` (cells: 170 to 190 instructions a call), a registration made and dropped at every wait, `std::deque<Thread>` (a node per thread: an
  out-of-line index at each access), the image reader (a check per scalar: a tenth to a sixth of the start of large designs).
