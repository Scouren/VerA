# backend-perf: speed of the compiled outputs and of the back end

Notes of the `backend-perf` branch, written to be merged into README.md ("Performance").
Every number below says what was measured, how, and under which load: the machine has 2
cores shared with another agent's builds, so times are best of N interleaved runs and the
load average is given; instruction counts (callgrind) are given where the load made times
unreliable.

## M0: 64-bit integers in the compiled kernels (Type::Long)

The CFG kernels (point, node, set-up forms) compile `Type::Long`: the slot holds the 64
bits (`std::bit_cast`), every Long op is an i64 operation on them (`CfgFn::longArith`:
wrapping add/sub/mul, div/mod by 0 and by -1 without a trap, `powInt64` as an internal
function `vamsc_pow_i64`, shifts with a count of 64 or more, comparisons and logic as Long
0/1), `cvt` and `bitcast` as `evalConvert`. A Long value's truth is "any bit set" (a Long
-0.0 pattern is true). A Long argument of a system task is a `vams_arg` integer with the
bits (`assemble`'s `reserved` 3: `num[k]` holds the bits).

Parameters: `VAMS_PARAM_LONG` (`param_info[i].flags`): `P[i]` and `param_defaults[i]`
hold the bits; a card is given the number (`realToInt64`: rounded, saturating, NaN 0) and
`card_get` reports the number. OSDI declares such a parameter real (OSDI's integers have
32 bits). The exe runner (`vams_tb.cpp`), the contract (`vams_device.c`), the bench
(`vams_main.c` `name=value`) convert at their boundary.

## M1: the digital kernel's hot paths; LLVM's time on huge functions

### Digital (src/dig, include/vams/dig)

Profile first (callgrind, 512 instances of a 32-bit LFSR on one clock into a 512-element
wire array, 500 cycles): 2.52 G instructions, 64 % under `evalAssign` (port connections
and `assign q = r`: four continuous-assignment evaluations per instance per cycle),
`notify`, `resolveNet`, `malloc`/`free` (deque blocks, vectors per update), and the
expression functions the compiler generates for continuous assignments and event
controls were never called (the kernel interpreted them with `evalVec`).

| change | where |
|---|---|
| event queue: per time slot four flat vectors read from a head index, slots recycled with their capacity, pending times in a min-heap with an open-addressing time -> slot table (no allocation per event or per slot) | `include/vams/dig/event_queue.h` (replaces `sim::Scheduler` in the kernel; same client interface) |
| `Event` without the unused `shared_ptr<Frame>` | kernel.h |
| drivers by element: a counting sort into flat arrays (was a hash map of vectors) | `Kernel::driversOf` |
| a net with one strong full-width driver, nothing forced, no net delay: its value is the driver's (no resolved vector built) | `resolveNet` |
| a plain continuous assignment (compiled expression <= 64 bits, no delay, no module path, one strong driver of a net element nothing else drives): planes straight into the driver and the net (`FastAssign`, built by `start()`; off after `$sdf_annotate`, with a force, a net delay, strengths, the VPI, a new driver) | `Kernel::fastAssign` |
| event-control items with a compiled expression: the function pointer in the waiter, edges from bit 0 of the planes; waiter fields notify reads in its first cache line (`alignas(64)`) | `checkWaiter`, `registerWait` |
| `lval <= value` to a whole variable: one NBA event without resolving the lvalue | `src/dig/compiled.cpp` `nba` |
| continuous-assignment `pending` flags in a byte array; static declarations' cells through `staticSlot_` (inline `objVal`) | kernel.h |
| `LogicVec ==` of inline values without `memcmp` | `include/vams/base/logic.h` (outside this branch's files) |

Result (same LFSR, 2000 cycles, `./program`, user time, best of 5 interleaved, load 3.2):
0.697 s before (compiler of 2b9b368), 0.524 s after: 1.33x. Instructions (callgrind, 500
cycles): 2.52 G -> 1.11 G. Time fell less than instructions: what is left is cache misses
(cachegrind: 26 M L1 data misses for 500 cycles, about 50 per instance per cycle), each
instance's state spread over a dozen structures (objects, assignments, drivers, waiters,
threads). The next step is the port connections: each input and output port of an
instance is a continuous assignment (two events and two net resolutions per change);
collapsing a plain port onto its net (IEEE 1364-2005 12.3.10) is the binder's decision
(`src/run/digital_stmt.cpp`, not this branch's) and changes event order, so it was not done.

### LLVM's time on a flattened hierarchy (src/backend/llvm_split.cpp)

Measured with `VAMSC_TIME_FINISH=1` (phases of `finish()`) and `llc -time-passes` on the
dumped IR: the machine scheduler and instruction selection are superlinear in the size of
a basic block, and a flattened hierarchy is one huge block.

* **Functions cut into parts.** A function of more than 8000 instructions has its long
  blocks cut into runs of 128 instructions, each moved into a function of its own
  (`<f>.part<k>`, internal, noinline) that the block calls. A value crossing a cut has a
  slot of its own in a frame (written once by its definition, read where it is used), so
  the result and the order of evaluation are unchanged; a frame over 64 KiB comes from the
  heap. Measurement switches: `VAMSC_SPLIT_LIMIT` (0: off), `VAMSC_SPLIT_CHUNK`.
  The chunk size was measured (1000-instance ladder, `--emit=shared`): 4000 -> 27.6 s,
  1000 -> 15.5 s, 500 -> 9.5 s, 250 -> 6.8 s, 128 -> 5.4 s; eval_nodes of the 600-instance
  ladder ran within the noise of the unsplit kernel at 128.
* **Parts compiled in parallel.** The parts become up to 8 modules of their own (bitcode
  round trip into fresh contexts; local symbols made hidden globals with unit-unique names;
  each module keeps only its own bodies), returned as `ObjectCode::deferred` and compiled
  by the driver's thread pool after the units (`src/driver/compilation.cpp`, outside this
  branch's files). The count depends on the module only: the objects are byte-identical
  with `-j 1` and `-j 2` (checked: `cmp` of the 1000-instance library).
* **One copy of a huge body.** Above 4096 AMIR instructions eval_nodes_resist calls
  eval_nodes (planned and CFG kernels) and a CFG module's batch takes instances one after
  the other; the optnone / O0 path for bodies over 16384 instructions is gone when
  splitting is on (those kernels are now optimised).

RC-diode ladder (`build-dev/vamsc-bench --source ladder:N > l.va`; each cell a resistor,
a diode and a capacitor), `vamsc l.va --emit=shared`, wall time, load 1.0 to 1.2 (14:10,
after M3; before = the dev compiler of 2b9b368, best of 2 at -j 1):

| N | before | after, -j 1 | after, -j 2 |
|---|---|---|---|
| 200 | 2.66 s | 1.40 s | 0.98 s |
| 600 | 13.1 s | 6.54 s | 4.16 s |
| 800 | 22.4 s | | 4.93 s |
| 1000 | 3.49 s (bodies over 16384 AMIR instructions: optnone, machine code at -O0) | 8.72 s | 4.94 s |
| 2000 | 10.6 s (the same O0 path) | | 8.92 s |

The before column jumps down at 1000 because the old compiler stopped optimising such a
body. The kernels the new compiler makes of it are optimised: `./model --bench 3000`, best
of 3 (load 1.2), eval_nodes of the 1000-cell ladder 25.0 us before, 21.5 us after;
eval_nodes_batch (one instance after the other) 23.9 / 23.7 us. At 600 cells eval_nodes
7.35 / 6.69 us, eval_nodes_batch 11.8 / 13.1 us (the batch about 10 % slower: the frame
traffic of the parts in the vectorised batch). A body of thousands of small blocks (no long
run to cut, `sequential_ifs_10000.va`) keeps the old treatment: optnone, the unit's
machine code at -O0 (37 s before and after under load 5). The 1000-cell ladder of
backend-lib M7 (56.7 s) was a smaller cell that stayed under the O0 threshold.

Digital, on the same quiet machine: the LFSR above, 2000 cycles, user time, best of 5
interleaved: 0.765 s before, 0.503 s after (1.52x).

## M2: noise generators of the compiled devices (Device::noise)

`//! noise` claims (analog3 M30) are checked against `Device::noise`; the compiled
adapters now implement it as the interpreter does (AmirDevice::noise): the structure is
fixed at compile time (`cfgNoisePlan`, the same walk: contributions in body order, the
noise calls their values depend on, sources by first appearance, keys by branch), the
values come from `<m>_eval_noise`, the point form with noise call k probed (1) and the
contributions summed per key; each call's arguments are written out (strings as pointer
and length). `tb::compiledNoise` (libvamstb) assembles `NoiseGen`s (tables from cells or
from a file, points sorted, densities times coeff^2).

* ABI 11 (`vamsc-contract-0.11.0`): `vams_model.noise_gens`, `noise_sites`,
  `num_noise_keys`, `num_noise_cells`, `eval_noise`; contract `noise_probe`.
* exe: `CompiledDevice::noise` (point form, the operator sites restored after).
  `--device=lib`: through `noise_probe`. `--device=osdi`: OSDI's `load_noise` gives
  densities only, so vamsc's access extension `access(inst, model, VAMS_OSDI_NOISE_ID,
  VAMS_OSDI_ACCESS_NOISE)` returns the contract instance inside (vams_osdi.h).
* eval_noise reads no ddt history (the runner's point is a static one: dt 0).

## M3: threads at run time; lanes for loops

* `vams_contract.batch_parallel` (ABI 11): `eval_nodes_batch` over a pool of threads
  (`runtime/vams_device.c`: started on first use, chunks of whole vectors of at least 64
  instances through one atomic counter, the caller takes part, the workers end before the
  library is unloaded; `VAMS_THREADS`; a model that needs the run-time library runs on one
  thread unless the host gives one env per instance). `./model --bench N --instances K
  --threads T` times it. Diode (tests/backend/osdi_diode.va), 8192 instances, 2 threads
  (the second core shared with another agent): 15.0 -> 11.1 ns and 15.3 -> 12.9 ns per
  instance in two runs; a module with a loop (4096 instances): 18.5 -> 15.9, 18.4 -> 14.8.
  `tests/host/contract_{rc,diode}.cva [threads]`: the threaded batch equals one thread, bit
  for bit.
* `vamsc-test --exe-vs-run` runs its sources on one thread per core (`VAMSC_TEST_JOBS`),
  each in a scratch directory of its own, the report in source order: 16.0 s -> 8.9 s.
  `./check.sh --dev` with nothing to build: 45 s.
* CFG batch kernels of modules with loops or flow probes use the lane kernel too (the
  struct of arrays read in place instead of the lane loop's copies). LLVM's vectoriser does
  not vectorise such an instance loop (not even for a constant trip count: the induction
  variable is a double), so they still take one instance after the other:
  callgrind, AVX2 build, `--bench 20000`, eval_nodes_batch: a Newton loop (whiledev) 2.11 M
  -> 1.40 M instructions; a 4-term sum loop (loopdev) 6.01 M -> 6.20 M (+3 %).
  `VAMSC_CFG_LANES_LOOPS=0` is the old rule.
* `vamsc-bench --source ladder:N | lfsr:N:CYCLES` prints the sources of these measurements.

## M4: input ports collapsed onto their actuals (IEEE 1364-2005 12.3.10)

An input port connected to a whole net or vector variable of its own width is one object
with it (`Sim::collapseInputPorts`, src/run/digital_stmt.cpp, after binding): no
continuous assignment between the two, so a change reaches the module's processes in the
event that made it (an assignment per port cost an event, an evaluation and a net
resolution per change). Output and inout ports on whole nets were already collapsed. The
port stays an assignment (`ContAssign::collapsed` false) where it must stay a net of its
own: other drivers on it (port coercion), a pass switch, force/assign on either side, a
port type other than wire/tri, a net delay, specify paths in the module, `$sdf_annotate`
(PORT/INTERCONNECT delays) or `$dumpports` (drivers inside vs outside, 18.4.3.2) in the
design, a VPI application. `VAMSC_PORT_COLLAPSE=0` turns it off (measurement switch).

Event order: a process woken by the actual's change now runs in the same pass of the
active region as the module's own reaction to it (11.4.2 leaves that order open); two
goldens of tests/backend lost a duplicate `$strobe` line (same values, one wake-up less).
Verilog suite: `--via=run` and `--via=exe`, collapse on vs off: 0 verdicts changed,
`--compare-via` 0 differ (1274 fixtures, 1141 pass; 781 run again via exe); verilog-ams/
the same (648, 446 pass; 0 changed, 0 differ).

LFSR (`vamsc-bench --source lfsr:512:2000`, dev build, `./program` user time, best of 3,
load 1.9): 0.434 s -> 0.318 s (1.36x). callgrind, 200 cycles: 412.8 M -> 340.4 M
instructions.

## M5: one compiled body per module, shared by its instances

The binder gives every instance codes and expressions of its own, identical up to the ids
they use. `Canon` (src/backend/digital_codegen.cpp) writes everything the generator reads
of a body or of an expression function as a key, every id renamed by its first appearance
(objects after port aliases), and lists the actual ids in that order. Bodies (and
continuous-assignment / event-control expression functions) with equal keys are one
function, which reads the ids it needs from a table per member: storage slots, object ids
(`vd_changed`), lvalue ids (`vd_assign_bits`, `vd_nba_bits`), expression ids (`vd_eval`
fallbacks), scope ids. The tables are one constant array `vd_rel_data`; a body finds its
own through `vd_rel_code[th->code]`, an expression function through
`vd_rel_expr[vd_hot::xid]` (the kernel sets `xid` before each call: checkWaiter,
compiledVec, fastAssign). A group of one keeps the constants (no table loads). The kernel's
interpreter still reads each instance's own Code (vd_step), so the stepped instructions
are unchanged. `VAMSC_DIG_SHARE=0`: one function per body (measurement switch).

LFSR 512 x 2000: 1026 bodies and 2560 expression functions -> 4 bodies and 515 functions
(the 512 left are the `.seed(32'h1234567 + i)` connections: a constant per instance);
`vamsc --emit=exe` 6.0 s (Release, before) -> 0.62 s (dev build); `./program` user time,
dev build, best of 3, load 1.9: 0.331 s -> 0.205 s (1.6x; 2.1x since M3).
Verilog suite via exe: 0 verdicts changed against M4, `--compare-via` 0 differ (verilog/
and verilog-ams/); 47 of the first 260 Verilog fixtures that build use shared functions.

## M6: output ports on the fast path; instance state as structure of arrays

* An output port connection (`assign actual = port`, `pathOut` set) is a plain fast
  assignment while the design has no module path (`Kernel::buildFastAssigns`): the LFSR's
  `.q(q[i])` into a net array element no longer resolves the net. The count of an element's
  drivers goes through `driversOf` (it was a walk of all the array's drivers per
  assignment: quadratic in the elements).
* `vd_nba_bits` converts to real only for a real target; `registerWait` builds the
  named-event index only for `@(ev[i])`.
* Storage (`Kernel::allocateStorage`, programs only): the k-th declaration of every
  instance of a module takes consecutive slots (structure of arrays); `VAMSC_DIG_SOA=0` is
  the old declaration order. On the LFSR it is within the noise in time (4 % fewer L1 data
  misses: 6.75 M -> 6.48 M, cachegrind, 200 cycles): the event kernel processes one instance
  after the other and its misses are in its own per-instance records (waiters, threads,
  events, assignments), not in the values.

LFSR 512 x 2000, dev build, user time, best of 3, load 1.6: 0.220 s (M5) -> 0.161 s.
All `verilog*` fixtures (4016): `--compare-via` 0 differ; verilog/ and verilog-ams/
verdicts via run and via exe unchanged against M5.

## M7: the two-state batch of a digital library model (ABI 12)

`vamsc --emit=shared design.v`: `vams_digital` gains `batch_lanes`, `batch_words`,
`batch_port_word`, `batch_init`, `batch_eval`, `batch_refused` (runtime/vams_model.h; ABI 12,
`vamsc-contract-0.12.0`). n copies of the design, one per SIMD lane (8 x i64 with AVX-512):
word k of copy i at `state[k * stride + i]`. `BatchGen` (src/backend/digital_codegen.cpp)
generates it from the same bound design the event-driven model runs, with the expression
generator of the compiled processes on `<W x i64>` values (`Gen::lanes`, `cv`: the four-state
operators on two planes; the unknown plane is a constant 0, so LLVM folds it away):

* settle: continuous assignments and `always @*` blocks in dependency order (one pass
  without a cycle, else passes until nothing changes, at most 1000);
* edges: bit 0 of every event-control item against its previous value (a private word),
  all found before any process runs; a process no lane triggered is skipped;
* bodies: straight-line code in pc order, each instruction under the mask of the lanes that
  reach it (`if` and `case` split it, both sides run); blocking writes go to the state under
  the mask, non-blocking writes to a value and a written-bits mask per target, committed
  after every triggered process ran; then settle and look for edges again (a divided clock).

Taken only when the result cannot depend on process order or on re-running an `@*` block:
vectors of at most 64 bits (no memories, reals, wider values), one writer per signal, no
blocking write of a clocked process read elsewhere, no mixing of `=` and `<=` on one
variable, `@*` blocks that read their outputs only after assigning them whole; continuous
assignments without delay or strength; always constructs with edges or `@*`, initial
constructs, assignments, `if`, `case` (no delays, loops, tasks, system tasks, primitives,
specify). Else `batch_refused` says what. Two-state: a bit that would be x or z is 0.
Division and modulus are now compiled (`lv::divmod`, by 0: x) in the event-driven code too.

Checked: `tests/host/digital_batch.cv` (asynchronous reset, case, part and concatenation
non-blocking writes, a blocking temporary, `@*`, a divided clock, a submodule): 300 copies x
200 cycles against the event-driven model (first 16 copies, inputs start at 0, data and
clock in separate steps): 38400 output values compared, 0 differ; 13 copies (padding
lanes). The random designs of tools/rtlil_check.py (seeds 1..900, every register
initialised, `/` `%` replaced): 233 taken, 64 copies x 40 cycles each, 0 differ, all settled;
the rest refused (mostly `=` and `<=` on one register). Verilog suite: 0 verdicts changed
via run and via exe, `--compare-via` 0 differ.

Speed (`vamsc-contract-host lib batch 4096 500 bench`, dev build, load 3.4, best of 3): the
test design, 4096 copies, two evaluations per cycle: 20.1 ns per copy-cycle in the batch,
1080 ns through the event-driven model (64 instances, `set` + `run_until`): 54x.

## M8: eval_nodes_batch under masks for modules with loops and flow probes

The lane kernel of a CFG module (CfgFn with `lanes`) is vectorised loop-free by LLVM's loop
vectoriser; with a loop in its graph (or the passes of a flow probe, a loop too) the
vectoriser gives up and the batch ran one instance after the other, reading the struct of
arrays with a stride (M3). `vectorizeLaneKernel` (src/backend/wfv.cpp) now reads the lane
kernel's LLVM IR and writes `<m>_eval_nodes_simt`, W consecutive instances per call
(`emitSimtLoop` calls it per group, the last group with only its instances' lanes):

* every value a vector of W lanes; integer address arithmetic stays scalar (uniform, or
  `first lane + lane`), so an array of the contract is read and written W elements at a
  time, a local variable (alloca) has W copies (LLVM's SROA turns them into registers), an
  element at a lane-dependent index is a masked gather / scatter;
* the graph in an order where every edge but a back edge goes forward, each block under
  the mask of the lanes whose path reaches it, a phi a select on its edges' masks; a loop
  runs while some lane is in it, with its exit masks and the values used after it carried
  from turn to turn (each lane keeps what it had when it left); a write blends the mask's
  lanes into memory; a return ends its lanes and sets their status (the statuses are or'ed);
* calls: LLVM's simple float intrinsics on vectors; other math functions once per lane
  (not libmvec: its last bits differ from the C library's, and a Newton loop turned that
  into 122 values off by more than 1e-9 in `--batch`); code marked unreachable sends the
  group through the scalar kernel lane by lane.

Bit for bit: a harness calling eval_nodes_batch and eval_nodes on 29, 37 and 64 instances of
random biases compares every output (RES, CHG, JR, next state) with memcmp: 0 differ for a
Newton `while` loop, a `for` loop with `pow`, a flow probe, a module with nested loops of
lane-dependent turns, a local array at lane-dependent elements, `case`, ddt and a probe
(tests/backend/simt_loops.va), and `repeat` + `while` (tests/backend/simt_while.va),
tests/backend/point_probe.va. `VAMSC_WFV=0`: the previous batch; `VAMSC_BATCH_STATS=1` prints
which batch each CFG module gets and why.

`./model a=0.7 --bench 400000` (256 instances, in cache), dev build, load 2.2, ns per
instance, best of 3 (scalar eval_nodes / batch before / batch now): Newton loop 428 / 298 /
129; flow probe 19 / 16 / 7.7; nested loops 674 / 643 / 417; the `for` loop of `pow` calls
89 / 97 / 139 (slower: eight scalar `pow` calls per lane spill the vector registers around
each call; libmvec would be faster and inexact).

## Release measurements after M8 (load 2.1 to 2.6, 2 cores shared)

| what | before | after |
|---|---|---|
| LFSR 512 x 2000, `./program` user time, best of 5 interleaved | 0.446 s (Release of 1696b35) | 0.154 s (2.9x) |
| LFSR `vamsc --emit=exe`, wall | 6.0 s | 0.35 s |
| digital batch (tests/host/digital_batch.cv, 4096 copies x 500 cycles, two evaluations per cycle), ns per copy-cycle, best of 3 | 1202 (event-driven model, 64 instances) | 15.95 (batch) |
| `./model a=0.7 --bench 400000`, eval_nodes_batch ns per instance, best of 3, `VAMSC_WFV=0` vs default: Newton loop | 324 | 121 |
| flow probe | 17.2 | 7.8 |
| nested loops (simt_loops.va) | 648 | 420 |
| `for` loop of `pow` | 151 | 156 (noise; dev build 97 vs 139) |

Release `./check.sh`: all checks passed (unit tests, 336 tests, exe/lib/osdi vs --run 150
same 0 differ, RTLIL, fuzz smoke).

## Limits / not done

* Digital: the event-driven kernel still processes one instance after the other (an event,
  a waiter and a thread record per instance per edge); grouping the instances woken by one
  change into one batched resumption is the next step. The batch (M7) is per copy of a
  whole design, for library models only (not `--emit=exe` testbenches).
* Analog batch kernels of modules that need the run-time library (`env`: $limit, noise,
  ac stimuli, analysis(), $simparam, operator state such as idt/absdelay ...) still take
  one instance after the other (`emitLaneLoop`): the lane kernel has no env, and wfv.cpp
  would need a vector of env pointers and per-lane calls with side effects under the mask.
  In the suite that is 44 of the 53 modules compiled from the control-flow graph
  (`VAMSC_BATCH_STATS=1` over tests/backend and verilog-a/); 5 more (branch flows as
  unknowns, limits) are in the same case; 4 now run under masks.

## Changes outside the files of this branch's ownership

| File | Change |
|---|---|
| `include/vams/base/logic.h` | `LogicVec::operator==`: an inline value (64 bits or fewer) compares its two words without `memcmp` |
| `src/driver/compilation.cpp` | after the codegen units: `ObjectCode::deferred` (the part modules) compiled on the pool, their objects after their unit's; `VAMSC_TIME_FINISH` prints their time |
| `include/vams/backend/codegen.h`, `include/vams/backend/llvm_c.h` | `ObjectCode::deferred`; the C API declarations the splitter, the partitioner and Type::Long use |
| `tests/host/*.expected` | `abi 12  version vamsc-contract-0.12.0` |
| `include/vams/backend/llvm_c.h` | `LLVMBuildUDiv`, `LLVMBuildURem`; for wfv.cpp: `LLVMOpcode`, `LLVMTypeKind` and the functions that read instructions (opcode, predicates, operands of phis, branches and calls, allocated and GEP types), `LLVMBuildBinOp`, `LLVMBuildCast`, `LLVMGetFastMathFlags`, `LLVMDeleteFunction` |
| `include/vams/dig/kernel.h` | `ContAssign::collapsed`, `vd_hot::xid`, `FastAssign::expr` |

## Measurement switches (not for normal use)

`VAMSC_SPLIT_LIMIT` (0: no cut), `VAMSC_SPLIT_CHUNK`, `VAMSC_SPLIT_MODULES` (0: the parts
stay in their unit), `VAMSC_SPLIT_DEBUG`, `VAMSC_TIME_FINISH`, `VAMSC_CFG_LANES_LOOPS=0`,
`VAMSC_TEST_JOBS`, `VAMS_THREADS`, `VAMSC_PORT_COLLAPSE=0`, `VAMSC_DIG_SHARE=0`,
`VAMSC_DIG_SOA=0`, `VAMSC_DIG_BATCH=0`, `VAMSC_DIG_STATS` (also prints the batch's verdict), `VAMSC_WFV=0`,
`VAMSC_BATCH_STATS`.
