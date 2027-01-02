# Changelog

## Unreleased

**Wrong results, mended**

- What blocks on clocks of the design's own (gates, dividers) print within one time step came in another order from a compiled program than from `vera --run`, in releases too. The lines were
  the same.
- A bench that writes an input beside a clock edge, in the same time step, has a race with the blocks on that edge. A compiled program took it in the order of `vera --run`, but for single steps in
  which a block read the logic behind that input as the newer value made it, in releases too.
- The last time step in the value change dump of a compiled program, the one that `$finish` ends, could show a variable of an `always @*` block with a value that the block gives it on its way, in
  releases too. What the program printed was right, and so was the dump of `vera --run`.
- A variable that an `always @(a)` block reads without waiting for it (`always @(a) q = b;`) could have an old value for that block in a compiled program: where a bench writes `a` and `b` in one
  time step and a loop of clock edges follows at once. In releases too; `vera --run` was right.
- A compiled program could let a flip-flop that is a primitive (a cell of a library) take the data of behind the clock edge: beside clocked registers with `<= #1` and others without, where something
  waits for the data and the reset comes from a register. In releases too; `vera --run` was right.
- A clock that the design or the bench divides with `<=` took the output of a flip-flop that is a primitive without a delay (a cell of a library) as it was before the edge, over a buffer, and
  where somebody watches that output (`$monitor`, `@(...)`). Such a cell gives it at once, before any `<=`. So did a block that a `<=` wakes and that reads the output without naming it
  (`always @(q) h = p;`). `vera --run` and programs, in releases too.
- A compiled program could pass over a block behind a primitive without a delay (`always @(p) h = r;`, `p` the output of such a flip-flop, `r` a register that the list leaves out): `h` kept its old
  value. In releases too; `vera --run` was right.
- A compiled program never went on behind a `wait (...)` that names a register of the design itself (`wait (u.done);`, `wait (count == 5);`), not over a port or wire, where that register and others
  are written in different `always` blocks. In releases too; `vera --run` was right, and so were `@(...)` and a `wait` for a net.
- A latch behind a flip-flop that is a primitive without a delay, which a register closes at the same clock edge (`always @* if (!en) l = p;`), held the output of before the edge; the cell gives the new one
  while the latch is still open. `vera --run` and programs, in releases too. The cells of such a design stay primitives now, and it runs slower.
- The other way round: a latch that such a flip-flop closes, and whose data a register gives that is written with `<=` at the same edge (`always @* if (!c) h = r;`), took the new data where somebody
  watches it (`$monitor`); it is closed by then, and keeps the old ones. `vera --run` and programs, in releases too. Such a design, too, runs slower now.
- A cell whose timing check is violated (`$setup`, `$hold`, `$setuphold`, `$recovery`, `$removal`, `$width`, `$period` with a notifier) kept a clean value: the violation was reported, and the output
  never became `x`, where the cell is a flip-flop or a latch without a delay of its own. `vera --run` and programs, in releases too. Whoever has timing violations in the log will see `x` now
  where there were clean values.
- A compiled program could lose an edge of a clock that a register makes and a wire passes on (`wire ck = div;`), for all registers on it: where a thread of the bench writes one of them with `<=` at the
  edge of the first clock. In releases too; `vera --run` was right.
- A compiled program could lose a write of a clocked register, and do another twice, at an edge with both `<= #1` and `<=`, if exactly so many writes were due that a list had to make room.
- A compiled program could give a register the data of the edge before: in a large design, whose data move within the `#d` of `<= #d` behind a clock edge, and which has a block that reads something its
  list leaves out. In releases too; `vera --run` was right.
- A compiled program gave a register with `<= #d` on a clock that the design makes itself (divided, gated) its value at the edge in place of `d` later, where something happens within that time: a print
  `#1` behind the edge, another edge, data that change. In releases too; `vera --run` was right.
- `--emit=lib` and `--emit=shared` died on a Verilog design with a user-defined primitive that has a constant at an input with edges in its table, in releases too.
- In a mixed-signal design a crossing could happen twice, where the digital half answers it with something that changes how the voltage goes on (another capacitance, another current, one a thousand times smaller): `vera --run`
  and programs, in releases too.
- The time of a `cross` or `above` with tolerances of its own, in a step in which the value stands still behind the level (a `slew` or a clamp that ends there): a mixed-signal design took it
  nanoseconds too late without a word, an analog one ended with an error. `vera --run` and programs, in releases too.
- A tolerance of `cross` or `above` that no time can meet, because neighbouring doubles are farther apart (`1e-30` at 3 ns): the run ended with "an event ... was located at ..., not inside", or,
  in a mixed-signal design with `//! tolerance`, the event came late. It comes once, as near as a time can tell. `vera --run` and programs, in releases too.
- A crossing that a digital value makes by a jump was missed if the voltage was on the same side of the level at the last time point before (`cross`, `above`): `vera --run` and programs, in
  releases too.
- A device of `--emit=core` with an array that it reads or writes at a computed index could not be compiled by another LLVM than VerA's own (LLVM 22, `zig cc`): a name that LLVM writes in another way since
  then. In releases too.
- A device of `--emit=core` answered `analysis()` as in a DC analysis, whatever the simulator ran. Where a current, a state, a text or what `watch` says (`if (analysis("tran")) $bound_step(1n);`)
  hangs on the answer it now has the fields `$analysis` and `$static`, which the simulator writes, and answers as LRM table 4-22 says ([docs/core.md](docs/core.md#what-a-model-asks-the-simulator)).
- `analysis("static")` is 1 at the operating point of a noise analysis (`vera --run` and the programs, with `//! frequencies`).

**Verilog designs for a circuit simulator**

- `--emit=core --digital` writes a Verilog design as LLVM IR text, with a record of its pins and three entries: `open`, `turn`, `close`. The simulator calls `turn` at its accepted points and
  learns what the pins are and when something digital happens next. It links with `libvamscore.a`, one object with the digital kernel, by any C compiler ([docs/core-mixed.md](docs/core-mixed.md)).
- A Verilog-AMS design is a device and a digital file: `--emit=core` gives the analog half, whose digital values are fields and whose probes and events for the digital half are states, and `--digital` the
  other one with the lists that say which. Such a device has the interface version 16; all others are what they were.

**`--emit=core` has interface version 15**

- Events: `cross`, `above`, `timer`, `last_crossing`, `@(initial_step)`, `@(final_step)`, `analog initial` and `$bound_step`. An entry `watch` says what the model waits for, the simulator
  finds the time, and `accept` lets it happen ([docs/core.md](docs/core.md#events)). `jumped` is the state that says whether something did.
- `transition`, `slew`, `absdelay` and the `zi_*` filters. The waveform that a delay needs is the simulator's: the layout lists the lines (`delays`). A device with a `zi_*` says that it has no
  small signal (`no_small_signal`).
- `noise_table` and `noise_table_log`: generators of a kind of their own, and the entry `noise_knots`. A table that is not known while the model is compiled is named (`omitted`, VA0911).
- `--messages` writes what the source prints, as an object of its own: a format for each `$strobe` and its kind, and an entry that gives the numbers. Before, text was dropped.
- The layout says what each unknown is called, whether one device with a multiplier is many side by side (`copies`, in place of `limits_by_card`), and who reads the state (`remembers`).
  `copies` is 1 as well where only output variables and printed texts read `$mfactor` (PSP103, HiSIM2, HiSIM_HV). `remembers` is 1 as well where the numbers that a switch of the card can have
  rule out that a state is read before it is assigned (BSIM4), and 3 where a state decides about a `$fatal`.
- Mended: `$discontinuity(-1)`, by which a model says that an iterate is no solution (LRM 9.17.1), was dropped without a word. The evaluation returns the flag 4 now, as where a
  point was limited, and the layout says which devices can (`rejects`).
- A task that nobody registered (`$name;`) is a warning, as elsewhere. A function still is an error.
- `$discontinuity(0)` and those of a higher degree have a warning (VA0913) where they run by no event: nothing tells the simulator of them. What an event does it learns by `jumped`.
- What a device answers by itself has a warning (VA0912): `$port_connected`, `$xposition` and its like, `$simprobe`, a `$simparam` in the default of a parameter. `$simparam("iteration")`
  is refused.
- `transition` and `slew` let a small signal pass as it is (LRM 4.5.8, 4.5.9). Such a device has the field `$analysis`.
- `--shared`: the device as a shared library instead of a text, in one run, with `--values` and `--messages` in the same file. Before, a simulator needed a compiler for LLVM IR on
  its users' machines. VerA compiles and links with what it brings along, and the library needs no other and no symbol of the process. Its processor has to be named
  (`--target-cpu=x86-64-v3`): without one there is an error, never this machine's without a word ([docs/core.md](docs/core.md#as-a-library)).
- The text, the library and the rule of `--depfile` are written beside their place and renamed. Two runs that make the same file at once leave a whole one, and a full disk leaves the old one.
- A folder for temporary files (`$TMPDIR`) that is not there ended the compiler with an uncaught exception, for `--emit=exe`, `osdi`, `shared` and `core --shared`. It is named now, with the
  reason. A link without room, in that folder or on the disk of the output, says so; before, it was "failed with status 135" and a trace of the linker's.
- `--target-cpu` takes features behind the processor, `x86-64-v3,+avx512f,-fma`, for every output. A processor or a feature that LLVM does not know is an error: before, a wrong feature was left
  out with a warning, and a wrong processor ended the compiler in the middle. So is one that cannot carry the code, `i686` or `x86-64-v3,-sse2`.
- The package `core` of the flake has the linker for it.

**Verilog**

- `$save`, `$incsave` and `$restart` (IEEE 1364-2005 Annex C.8), for `vera --run` and for compiled programs, which read each other's files. A restart goes on from
  there at once, and the files that were open as they were then. Before, they were accepted with a warning and did nothing.

- A VPI application that nothing calls in a run, because it has left no callback and the design uses none of its system tasks (a library for wave files that a project always loads), costs
  the run nothing any more, in `vera --run` and in programs compiled for applications. Such a program was up to a hundred times as slow as one without.

- `vera --emit=exe` did not come back from some designs that have one byte or half-word in several places of a word and combine it with itself shifted, as in
  `((w << 20) ^ w) >> 27` with `w = {b, b, b, b}`, with `b | b << 8 | ...`, or with bytes that a loop writes. In releases too: a loop without end in LLVM 22 and 23, which no longer sees such words.
- Designs with much logic of single bits, as array multipliers and netlists of cells, compile in four fifths of the instructions.
- Designs with a value change dump compile faster, and many of their programs run faster: what the dump looks at is compiled once for equal instances, and a net is computed once, not again for
  every other net that hangs on it. 40 instances of a block of 60 lines and a net that is one of theirs, chosen at run time (`q[sel]`): 5 s for 85, and the program executes half the
  instructions. A mesh of 16 routers takes a quarter of what it took to compile.

**Installing**

- Version 0.30.3 did not build where LLVM's library is installed without its headers, nor with `./build.sh` unless told where they are: one of our own declarations was missing.
- A release needs no C compiler and no linker on the machine any more: it brings what links programs (`--emit=exe`) and libraries (`--emit=osdi`, `--emit=shared`), and uses it where there is a
  compiler too. What it makes needs the C library alone, of the system it was made on or a later one. A VerA built from source still links with `cc`.
- The libraries have the C++ library in them that they are made with: a small one is 0.3 MB larger than with 0.30.3, one of a mixed design 1.4 MB, and they load in less than half the time.

## v0.30.3 — 2027-01-01

**Wrong results, mended**

- Mixed designs lost analog events. Where a digital process answered an event at the time of the event and took its cause away (`@(cross(V(v) - 1, 1))` in both halves, and the digital one
  resets the integrator), the analog block never saw the event: of 5 crossings it counted 1, or none. So with `above`, and with a crossing in the last step before the digital half changes a
  voltage by its own clock. What has happened at a time stays happened now, and is there once in each half. A host that drives a device itself says `VAMS_STATE_KEEP_EVENTS`, which is new
  ([docs/user/host/state.md](docs/user/host/state.md#events-inside-a-step)).
- `last_crossing` of a value that a digital change throws over the threshold named a time within the step before the change: 16 ns for a jump at 20 ns after a step of 8 ns. It is the time of the
  jump now.
- The value change dump of a compiled program could show changes of a variable too late, or not at all: a variable of an `always @*` block that had not run yet when the clocked logic ran for the
  first time, and that nothing else reads; and a variable that a clocked block writes with `=` beside others with `<= #d`, which changed `d` too late. What the program printed was right, and so
  was the dump of `vera --run`. A dump that shows a variable of the second kind takes longer now (16 such blocks: 0.155 s for 0.050 s).
- Mixed designs in long runs with a fine precision: from 1e12 ticks on (1 ms at 1 fs) the digital half ran up to a few ticks ahead of the analog one, so what it does a few fs after the last
  point still happened.
- A compiled program could take a race otherwise than `vera --run` does, where a block on a clock that the design divides itself reads what a test bench writes in the same time step. The
  standard leaves that order open, but a program is to do what `vera --run` does.

## v0.30.2 — 2027-01-01

**Wrong results, mended**

- `idt(x, ic, reset)` in a device (`--emit=osdi`, `--emit=core`): while the reset holds, the value is `ic` at once, and it goes on from there afterwards (LRM 4.5.4). Before, it only
  drew near `ic` with a time constant of 1 s: wrong in every transient with a reset, in ngspice too. `vera --run` and compiled programs were right, and so was `idt` without a reset.
  A reset that hangs directly on the voltage the integral drives (`V(o) <+ idt(x, 0, V(o) > 1)`) has no solution where it switches: ngspice stops there now, as `vera --run` always did.
  Let it hang on a variable (`y = idt(x, 0, y > 1)`) or on an event, or use `idtmod`.
- A compiled Verilog program could leave out the first run of an `always @*` block whose inputs had been x since the beginning. Its variables then stayed x until an input changed again. It
  took two clocks, a block that no kernel evaluates (because of a `force`, a `$monitor`, a `$strobe` or a thread that waits for what it reads; a value change dump beside them), and its first
  known input in the same cycle as the kernel's first. `vera --run` was right.

## v0.30.1 — 2027-01-01

**Wrong results, mended**

- A compiled Verilog program read and wrote the wrong words of a memory whose words have 129 to 192, 257 to 320, ... bits (an odd number of 64-bit words
  from three on). `vera --run` was right.

**Faster**

- A design of many equal instances that are wired to each other (a network on a chip, an array of processing elements) is compiled once for all equal ones. A network of 16x16
  routers, 232 s of processor time before, takes 9 s, and the program runs faster too.
- One part of a design with more than 100,000 instructions took the whole design out of the fast form. Such a part is cut: an 8x8 network runs 40 times as fast.
- `VERA_DIG_THREADS=8 ./design` shares out independent parts of a design in their usual form, too: sixteen processors run 8 times as fast on 16 threads.

**Else**

- `--emit=core --top=NAME` chooses the device of a source that has several, as the message says.

## v0.30.0 — 2026-12-31

VerA is a new program: written again in C++ with LLVM behind it, with one front end for Verilog, Verilog-A and Verilog-AMS. It replaces the VerA in Zig
(versions to 0.23, below; they stay installable: `tools/install.sh` with their number), and shares no code with it.

**What it makes**

- **Programs**: `--emit=exe` compiles a design or a testbench to a native program that prints what `vera --run` prints. The two are compared byte for byte on every
  test.
- **Devices for circuit simulators**: `--emit=osdi` for ngspice, VACASK and others (OSDI 0.3, 0.4, 0.5); `--emit=shared` and `--emit=lib` with a C interface of its own;
  `--emit=core`, LLVM IR text that a simulator compiles into itself. Kernels for SIMD lanes, and for NVIDIA and AMD graphics cards.
- **Netlists**: `--emit=rtlil` for Yosys.

**Coming from 0.23**

- There is no Zig output: `--emit-zig`, `lib/contract.zig` and the Zig compiler at run time are gone. A simulator takes one of the three device outputs above.
- Options have other names: `vera model.va` checks (`--lint`), `--emit=osdi` was `--emit-osdi`, `--emit=rtlil` was `--emit-rtlil`. `vera --help` lists all.
- Diagnostics are numbered anew (`VA0310`); `vera --explain VA0310` says more.
- Testbench lines (`//! bias`, `sweep`, `solve`, `time`, ...) are the same language.
- The releases are for Linux, x86-64 and 64-bit ARM. There are none for macOS, Windows and WebAssembly.

**Conformance**

Of the [VAMS Conformance Suite](https://github.com/Scouren/Conformance-Suite), by its own harness, with the tests of six other projects: 6,700 of 6,733 pass. 13 are decks for a circuit
simulator. Each of the other 20 wants one of several answers that the standards allow, or breaks a rule of them
([docs/conformance/suite.md](docs/conformance/suite.md)).

## v0.23.0 — 2026-11-02

On Suite VAMS-CONFORMANCE, we score Verilog-A 2452/2452, Verilog 3611/3611, Verilog-AMS 755/755, Cumulative: 6818/6818.

- **Without `connectrules`, a mixed port is found where Annex F.2.1 puts it
  when the net below it reaches a paramset instance, an instance array or a
  generate instance** (F.2.1 step 1, §6.4.2, §6.6): such a design is now
  walked once first, as one with `connectrules` already was, so these
  children count as child segments at any depth. The E0927 then names the
  port joining the two domains, not a port further down
  (Scouren/Conformance-Suite#5).
- **A `$clog2` operand folds in time linear in its depth** (IEEE
  §§5.4–5.5): `foldSized` sizes each row once, bottom-up, instead of
  re-walking every operator's whole operand, so a 100,000-level sized chain
  folds in 0.65 s in Debug, where the old fold ran 17 minutes without
  finishing.
- **A non-constant `$clog2` operand lowers in time linear in its depth**
  (§9.14; IEEE §5.5): lowering sizes the operand once instead of planning
  every operator over its whole operand, so a 10,000-operator operand lowers
  in 0.24 s in Debug where it took 65 s.
- **A deep port chain without `connectrules` also climbs once** (§7.8.4,
  Annex F.2.1): `segment.up` keeps its answers from level to level unless a
  level adds an out-of-context declaration or the climb cut a cycle, so a
  1200-level chain elaborates in 0.11 s where it took 7.1 s and 2.9 GB.
- **Nested macro uses take memory linear in their depth**: each level's
  expanded actual and substituted body are freed once substituted, so
  10,000 nested `` `M( `` uses preprocess in under 4 MB of working memory
  where they kept 200 MB of copies (a 347 MB peak, now 118 MB, most of it
  stack). `preprocessor.Options.scratch` takes the allocator that working
  memory comes from, so a caller can bound it.
- **`--emit-rtlil` writes a deep else-if chain in linear space**: a process
  line is indented at most 32 levels, so 10,000 arms are 3.9 MB of RTLIL
  where they were 977 MB, and emitting them takes under 60 MB of memory
  where it took 4.4 GB. A process nested 15 `if`s deep or less is
  byte-identical.
- **A deep connect-module chain with `connectrules` elaborates in linear
  time** (§7.8.4, Annex F.2.1): `segment.up` climbs the chain once, not once
  per level above it, so a 1500-level chain takes 0.26 s where it took
  19.5 s and 2.7 GB.
- **Constant folding no longer recurses**: a 100,000-level expression folds
  on a 1 MiB stack, and a fold that runs out of memory fails with out of
  memory instead of treating the expression as not constant.
- **`diag.Code` has no `name()` method** (the `vera` Zig module's API): use
  `@tagName(code)`. The code catalogue moved to `lib/diag/codes/`, one file
  per class, and `Code` is built from one ordered list of names, so every
  code keeps its tag and its number; diagnostics and `--explain` text are
  byte-identical.
- **No expected conformance failures again**: the twelve fixtures v0.21.0
  listed in `tools/vera.xfail` now expect what the LRM says
  (Scouren/Conformance-Suite#2). An instance's own port flow and a
  run-time `$simprobe` name are run tests with hand-derived values (§5.4.3,
  §9.16). An analog assignment to a `reg` is a refusal (§5.7, §7.3), and the
  fixtures that set a `reg` that way now set it from a declaration or an
  `initial` block. The two wider copies of `wide_reg_matches_digital` left
  the suite, so Verilog-AMS has 752 tests instead of 754.
- **A printing device's `$monitor` and `$fmonitor` keep one latch per
  instance** (§9.4.1): two instances of one model each compare against their
  own last report, where before one instance's report could repeat or hide
  the other's (`tests/host/fmonitor_host.zig`). In a batch, each point now
  reads the `$fopen`/`$ftell`/... result its own instance latched, not the
  first point's. For `--display=emit` devices only, `Instance` gains `zm__`
  (the monitor latches) and the latched §9.5 results move from
  `zf__.res__<site>` to top-level `zf_res__<site>`; `--display=drop` and
  `record` devices change only in unused kernel text (#123).
- **A named block nested in one of the same name runs** (`begin : b begin :
  b … end end`, and cousins `x.c` and `y.c`): every named block is a scope of
  its own (IEEE 1364-2005 §12.5), where it was refused as "duplicate named
  block" unless it declared something; `disable b` inside the inner block
  ends the inner one (§10.3, §12.7). Two sibling blocks of one name are still
  refused (#124).
- **An analog write to a bit, part or element of a `reg` is E0316 alone**
  (§5.7): `r[38:8] = 1` no longer adds E0311, nor `m[1][3:0] = 1` E0356, and
  `m[1] = 1` on a constant-indexed `reg [7:0] m[0:3]`, which compiled with no
  diagnostic, is now E0316 (#126).

## v0.22.0 — 2026-11-02

On Suite VAMS-CONFORMANCE, we score Verilog-A 2448/2452, Verilog 3611/3611, Verilog-AMS 746/754, Cumulative: 6805/6817.

- **Contract: a printing device keeps one §9.5 descriptor table per
  instance.** `contract.FileIo` gains `ctx`, which every function takes
  first; a device declares `fileIo(inst)` in place of `file_io`, and
  `deinitInstance(inst)` closes the instance's files; `contract.fileIo(D,
  inst)` reads it. Two instances share no descriptor, latched `$fopen`
  result or formatting row, so two instances on two threads each write
  their own file (`tests/host/fileio_threads_host.zig`: 10000 lines each,
  byte-exact to a single-threaded run). A digital run owns its own table
  too. A host that never touches the table changes nothing; this changes the
  device ABI, so a host that reads `file_io` must move to `fileIo(inst)` (#116).
- **An instance whose two ports share a net is legal** (`res r1(a, a)`):
  E0315 is IEEE 1364-2005 §4.4's rule on a module's own text, so it fires only
  when one contribution names the same terminal twice (`I(p, p)`); a shorted
  named branch `branch (a, a)` no longer crashes `vera --check` (#116).
- **New refusals for inputs VerA accepted or crashed on**, each a coded
  diagnostic: a genvar sharing a name with a parameter, variable or net
  (E0362, §4.11), a one-port UDP (E0207, A.5.1), a 2^24th `$fatal`/`$error`
  site (E1022, which spilled into the severity byte), a call of 2^24
  operands (E1021), `{}` as a port connection (E0906), an empty library-map
  file spec such as `library a "";` (E0244), and `ac_stim` or
  `flicker_noise` with a fourth argument at lowering (E0506) (#116).
- **`\\$x ` and `\$x ` are two names**: an escaped identifier's name is the
  text after its `\`, so `\\$x ` is `\$x`, and `--emit-rtlil`, `--run` and
  the VPI keep them apart (#116).
- **A chain of defparams that double each other elaborates at once**: each
  parameter's value is built once, in post-order with a counted bound; 40
  levels of `p_i = p_{i-1} + p_{i-1}` ran past 240 s (#116).

## v0.21.0 — 2026-11-01

On Suite VAMS-CONFORMANCE, we score Verilog-A 2448/2452, Verilog 3611/3611, Verilog-AMS 746/754, Cumulative: 6805/6817.

- **`-D NAME[=TEXT]` reaches a `.v` design** under `--run`, `--elab`,
  `--emit-rtlil`, `--emit-exe` (the interpreted executable keeps them) and
  the contract device; it was refused.
- **The conformance suite is tool-neutral**: VerA runs it through its
  `conform` harness like any other tool (`zig build conformance`,
  `tools/vera.xfail`). VerA's own test inputs moved from the suite's `vera/`
  into `tests/` (`host/`, `canary/`, `rtlil/`, `beh_verilog/`, `osdi/`, and
  `suite.xfail`). The ledgers and clause tables are gone, and with them
  `conformance.py run` and its ratchet, metric, steps, grammar, mutate,
  adversarial, verilator, icarus, comments, lint-cites and ledger-apply
  subcommands, `suite -- ieee1364 --coverage`, the suite's `--verdicts` and
  `--list`, the diagnostic-citation unit test, the external QA suites
  (va-models, cmcqa, hicum-qa, xyce) and the VAMPyRE run.
- **Operating-point variables:** a device whose module-scope variables carry
  a `desc` or `units` (LRM §3.2.1's output variables) declares
  `op_vars`, their names, and `opVars(S, x, ...)`, their values when the
  analog block runs at `x`, read off a slice of the core as `noisePsd` is
  (Scouren/ESpice#236). Not yet in `--emit-osdi`.
- **`--run` accepts the conformance harness's `//! stdout`, `//! expect`,
  `//! diagnostic` and `//! exit any` lines** instead of refusing them as an
  unknown directive; the harness reads them, `--run` drops them. Seven ch09
  report tests ran into it. `//! lrm-reject` and `//! inherited-reject` are
  checked as `lrm` and `inherited` are.
- **The VPI analog host runs a mixed-signal design** (VAMS §8.4): its
  digital half is elaborated beside the analog library and stepped by the
  mixed kernel, VPI reads its variables, and a tentative solution an
  application rejects through acbConvergenceTest is solved again halfway
  back, so a `cross` or `absdelta` event of the rejected solution is never
  delivered (§8.4.7). A design whose analog block reads a digital value, or
  with an explicit D2A event, a connect module or a digital read of an analog
  variable, is refused by name (`reject_step_cross_event.c`,
  `reject_step_absdelta_events.c`).
- **The analog block reads an element of a digital array** (§7.3.1 Table
  7-1, `reg [0:9] r[0:7]`): each element of a one-dimensional array the
  digital context owns is its own host-set input, read at a constant index
  or selected at a run-time one. Was E0309 (`clog2_reg_analog_conversion.va`).
- **`--negative-timing`**, IEEE 1364-2005 §15.5.4's option: `$setuphold`
  and `$recrem` take negative limits. Each instance's signals get the least
  delays that keep every adjusted limit a tick or more (§15.5.1), the
  checks see their changes that much later, and so their notifiers toggle
  at the delayed detection (§15.5.3); limits no delays can meet zero the
  most negative one (W1162). Off, a negative limit is still 0
  (`negative_setuphold_window_shifts.v`, `negative_recrem_window_shifts.v`,
  `negative_timing_notifier_toggles_at_delayed_detection.v`).
- **The flow into an instance's port is read exactly** (§5.4.3, §3.12.1,
  §6.7.1): a port whose flow the instance itself reads (`I(<a>)`, `I(pb)`),
  or the module instantiating it reads (`I(<u.a>)`, `I(u.branch(<a>))`),
  keeps a net of its own hung from the connected net by a flow probe, so the
  read is that probe's current, through a potential source too. Was E0997
  (`port_access_own_port_inside_instance.va`,
  `port_branch_own_port_inside_instance.va`,
  `port_access_hierarchical_potential_source.va`).
- **A named block's local hides the module's variable of that name** in
  the checks that run before lowering (IEEE 1364-2005 §12.6): an analog
  `begin : b integer value; value = ...; end` beside a digital `reg value`
  is neither E0432 (assigned in both contexts) nor E0316
  (`clog2_reg_analog_conversion.va`).
- **`$simprobe` takes a name known only at run time** (§9.16: "or a string
  variable"): the probe compares it with every sibling parameter or output
  variable it could name and returns the fallback when none matches. With
  no fallback such a probe is still E0823 (VD-030)
  (`simprobe_runtime_name_resolves.va`).
- **A protected envelope's `digest_decrypt_key` is read** (IEEE 1364-2005
  §28.4.20): the digest key and method come from the key_block's cleartext,
  and each `digest_block` checks the key_block or data_block just before it
  (§28.4.22.2), not always the data (`protected_digest_decrypt_key.v`).
- **An analog assignment to a `reg` is refused** (E0316, §5.7: the
  left-hand side "shall be ... an integer, real, or string identifier or an
  element of an integer, real or string array"), of any width and for a
  bit or part of one. This revises VD-116, which sized such an assignment
  to a `reg` wider than 32 bits; `wide_host` and `wide_gpu` go with it
  (`analog_assignment_to_reg_vector_rejected.va`).
- **The VPI analog host places a time point at each timer instant**
  (§5.10.3.3), as `--run` does, instead of stepping on its fixed grid past
  it: the library exports `vera_vpi_breakpoint`
  (`reject_step_table_capture.c`, `reject_step_held_sformat_string.c`).
- **A protected model that needs a license is refused** (E0146,
  IEEE 1364-2005 §28.4.28.2/§28.4.29.2): VerA loads no license library, so
  a `decrypt_license` or `runtime_license` pragma in the cleartext means
  it is not licensed. Before, VerA decrypted and ran the model anyway.
- **A terminated `$readmem` load fires VPI's `cbError`** (VAMS 12.31.4,
  IEEE 1364-2005 §17.2.9 "an error message is issued"), with
  `vpi_chk_error` reporting it inside the callback; the run still goes on
  (VD-134). The VPI host now prints the warnings a run survives, W1157
  among them (`cb_error_chk_error.c`).
- **`//! print none` leaves only the model's own output**: the title, each
  point's `--- point N ---` header with its bias and `t`/`dt`, and the
  reject and crossing notes go too, so a report test such as
  `info_in_transient_reports_time.va` sees only what the model printed.
  The gates' `FAIL` lines and `next_bp` stay.
- **`$fatal` runs on every Newton iterate** (§9.7.3: it "terminates the
  simulation without checking whether the iteration would be rejected"),
  not only at the accepted point; a `$fatal` with no `$debug` or `$fdebug`
  beside it was skipped on a vetoed iterate
  (`fatal_on_vetoed_iterate_terminates.va`).
- **The nix package's analog VPI apps no longer segfault.** The sandbox has
  no `/usr/bin/env`, so Zig built `libvera-vpi.a` for static musl, where
  `std.DynLib` is `ElfDynLib`: it applies no relocations, and
  `vera_vpi_open` stored through an unrelocated pointer (33 suite tests).
  `flake.nix` now names the glibc target, and `src/dynlib.zig` refuses to
  compile on Linux without glibc.
- **Installing without Nix:** `tools/install.sh` installs a release from
  `sources.json` on Linux and macOS, checks the tarball's sha256, caches it
  and keeps versions side by side. Each release also ships a `.deb`, an
  `.rpm` and an Arch package (each installed and run by its own package
  manager before upload), the AUR `PKGBUILD` (`vera-bin`) and a Homebrew
  formula; the AUR and the `OmarSiwy/homebrew-vera` tap are updated when
  their secrets are set.

- **The `vera` Zig module's API changed** (#110), for a package that imports
  it: `compileSourceOpts(gpa, src, target, opts)` is
  `analyze(gpa, src, settings, bag)` (no `target`; the bag is a parameter),
  `Options` is `Settings`, `CompileResult` is `Result` with `deinit(gpa)`, and
  `generateDevice()`/`generateOutput()` are `Result.generate(gpa, codegen, bag)`,
  returning a `Device` whose `refused` replaces `device_has_compile_error`.
  `vera.tb`, `orchestrator`, `Preprocessor`, `libmap`, `codegen` and
  `Elaborate` are no longer re-exported. (Added after the release: the v0.21.0
  notes covered the CLI and the device contract only.)
- **The device contract is a directory** (#98): `lib/contract.zig` is a
  root importing `lib/contract/`, one transformation per file. A host that
  copies the single file must ship `share/vera/contract/` beside it; the
  ABI, `SimState` and every public name are unchanged. The flake, AUR,
  Homebrew, `.deb`/`.rpm` and `tools/install.sh` install the tree.
- **`%e` with a precision of 59 or more prints the number** instead of `?`,
  and **`acosh(x)` for x ≤ -2 is NaN** (C99), not a finite value (#98).
- **Every module is rewritten** to one transformation per file, with typed
  handles, named error sets, bounded loops and asserted contracts (#95-#113).
  On the 23121 golden files, the only differences are the kernel text each
  device embeds (now its kernel files' own bytes), the ten kernel helpers a
  split device no longer re-exports, and the runner text that names the
  regrouped digital `Run`.
- **`--emit-rtlil` refusals are coded** (E1200-E1278, one per construct, at
  its line), and four fixtures that panicked emit RTLIL or a refusal: null
  ports, a connection to no port (E1100), a range past RTLIL's 32-bit offset,
  and a port-header select, which was emitted full width (#113, #114).
  Constants fold by IEEE 1364-2005 rules (`HI-7` was folded to -8), an
  ascending range's offset is its lower bound, and an escaped name keeps its
  `.` and `\`.
- **Inputs that aborted `vera` are refused or accepted**: `vera ""`, an empty
  path to `--spice`/`--protect-keys`/`--digital-pins`, a path whose name is
  longer than a file name can be (Windows panicked on it), a defparam through an
  escaped name holding `[` or `.` (`\a__g[1]__in1`), a display-only device's
  noise and AC tables, `ac_stim` with four arguments (E0506), a NaN noise-table
  knot, and a 5000-statement chain, 5000-arm `case` or 5000-deep else-if or
  `begin` nest on a 1 MiB thread (#114).
- **Device codegen is linear on long select chains**: a 5000-arm `case` takes
  2.05 s in Debug, from 68.2 s (#114).
- **VPI**: the analog library's runner reports the device's `mem_bytes` as
  `--emit-exe` does (it said 0); ports answer `vpiLowConn` and `vpiHighConn`;
  `vpiName` keeps a `.` inside an escaped name; a derivtf with NULL partials
  (BADPARTIALS), a callback with no context (NOCTX), a non-`$` call name and a
  zero-length transient window are refused (#114).
- **E0154**: more than 65535 source files through an include tree is a coded
  error, not a crash; a design nested past the reserved stack while
  elaborating is E0241 (#114).
- **`--emit-exe`** refuses a negative `//! time`, a time at or past 2^64
  ticks, more than 64 explicit D2A event ports (E0437, which the emitted Zig
  failed to compile) and `//! checks N` past 2^32-1 (#108, #114).
- **A cached `--emit-osdi` or `--emit-so` rebuilds when a file of its module
  changes**: the artifact key hashed only the root file (#100).
- **The suite compares names, never counts**: `suite -- ams` printed its first
  FAIL lines under zig build's summary, where they were lost; it now prints
  its FAIL and XFAIL names after the summary and holds them to
  `tests/suite.xfail`. A skipped test fails, and the suite's work directories
  moved out of the shared `.zig-cache` to `.vera-work/` (#101, #114).
- **New oracles under `zig build test`**: a degenerate-argv table, wide-input
  and escaped-identifier generators through every pass, a VPI negative-input
  table, an `--emit-so` golden with VPI contributions, `--emit-verilog` and
  `--emit-rtlil` goldens, a compile of every runner template and an assembly
  probe of the branchless limit kernels (#114).
- **Twelve conformance fixtures are expected failures** (`tools/vera.xfail`):
  they still expect what this release's own changes above revise (an analog
  assignment to a `reg` is E0316, an instance port's flow is read exactly, a
  run-time `$simprobe` name is accepted). The suite's fixtures follow in
  Scouren/Conformance-Suite.

## v0.20.0 — 2026-10-25

On Suite VAMS-CONFORMANCE, we score Verilog-A 2452/2452, Verilog 3611/3611, Verilog-AMS 754/754, Cumulative: 6817/6817.

- **No expected failures.** Every Verilog-A, Verilog and Verilog-AMS test in
  the VAMS Conformance Suite passes: `tools/vera.xfail` and the suite's
  `vera/xfail` are empty. Where a test expected what the LRM forbids, the
  suite now expects a refusal citing the clause
  (Scouren/Conformance-Suite#1); VerA accepts nothing the LRM forbids.
- **Output to a file is no longer overwritten.** `vera`, the `.v` runtime and
  the VPI host wrote stdout and stderr at fixed offsets, so a warning printed
  after a testbench ran overwrote its output when both went to one file.
  They stream now; a test checks that output to a file equals output to a
  pipe.
- **`vera --run`** honours `//! spice`, `//! discipline-resolution` and
  `//! plusargs`, as the fixture runner did.
- **New options:** `-D NAME[=TEXT]` defines a macro for a Verilog-A/AMS
  source; `--elab` elaborates a `.v` design and runs nothing;
  `--protect-keys FILE` decrypts IEEE 1364 §28 envelopes (VD-127).
- **VPI:** `zig build install` ships `lib/libvera-vpi.a` and
  `include/vpi_user.h`; a C application links them and runs on its design.
  `vpiIsProtected` is TRUE for what a decrypted envelope declares (§26.3.5).
- **Preprocessor:** `` `" `` and `` `\`" `` macro stringification (IEEE 1800
  §22.5.1) under every standard, with W0151 under 1364; `pragma protect`
  metadata; `expm1`/`ln1p` are identifiers before VAMS-2023; an undefined
  macro stays an error (VD-126).
- **Analog:** an access name two disciplines bind resolves on the net's
  discipline, not on declaration order; `cross`/`last_crossing` take a
  run-time direction; a string output formal starts at `""`; analog operators
  check their argument count; a discipline naming an undeclared nature is
  E0378; a continuous assignment may drive an output port with no net type.
- **Paramset ranges** are checked at the declaration (E0347), not only when an
  instance selects the paramset.
- **Digital simulation:**
  - A net behind a delayed driver reads x until its first update (VD-128).
  - `$sdf_annotate` reads SDF 3.0; specify-block pulse limits filter pulses.
  - `%x`, `%t` at any width, `%s` with zero bytes (VD-129) and `$fscanf`
    follow iverilog where the LRM is silent.
  - Time-0 process order follows iverilog (VD-081).
  - A zero-delay `always` runs until the per-time-step event budget ends it
    (VD-133).
  - A failed `$readmem` load is warning W1157 and the run goes on (VD-134).
  - `$finish` ends the run once its time step has drained: other processes,
    nonblocking updates and `$monitor` still run in that step (§17.4.1, as
    iverilog reads it).
  - Task and function names are searched in enclosing instances (§12.7).
  - A MOS switch whose data input is an undriven supply net, a `%d` of a real
    above 2^63, and a vector wider than 64 bits converted to real gave wrong
    values; they are fixed.
- **A SPICE deck scores as SPICE**, not Verilog-AMS, wherever it is filed.
- **Tests:** VPI runs and the file-kernel test no longer share fixed file
  names in `.zig-cache`, which raced between worktrees.

## v0.15.0 — 2026-10-24

On Suite VAMS-CONFORMANCE, we score Verilog-A 1844/2466, Verilog 3106/3607, Verilog-AMS 521/744, Cumulative: 5471/6817.

- **`vera.wasm`**: `zig build -Dtarget=wasm32-wasi` builds VerA as
  WebAssembly, and each release ships `vera-<tag>.wasm`. Checking, linting
  and every `--emit-*` that writes text run in a browser or any WASI host;
  modes that run `zig` (`--run`, `--emit-so`, `--emit-exe`) do not.
- **Noise and `ac_stim` in a potential contribution** are sources in series
  with the branch (§4.6.4.1), on its branch current. They were placed as a
  current between the branch's nodes, a thousandfold error.
- **A module that instantiates itself** without a terminating generate
  (IEEE 1364 §12.1.3) is refused at 256 levels or 2^18 instances instead of
  elaborating without end.
- **Testbenches drive one device.** The `//! tran` and `//! onoise`
  directives are gone; a circuit is a SPICE deck run by ESPice.
- **Device layout** (host-facing):
  - The §9.19 given flags are one bitset, `Model.given__`: set one with
    `model.setGiven(name)`; the `<name>__given` fields are gone.
  - `Setup` copies the card values `eval` reads, so call `setup` before
    `say` as before `eval`. `Setup.b` is a `std.StaticBitSet`.
  - An `integer` parameter that only the card writes gets the narrowest of
    i8/u8/i16/u16 its range allows; write it with a checked cast.
  - `Instance.systf` exists only in a device that declares `systf_calls`.
- An `absdelay` history on a GPU thins silently; W1051 is host-only.
- **`zig build test-spice -Despice=PATH`** runs the `.sp` decks on an ESPice
  release, CPU or GPU, and grades its CSV against each deck's oracle. VerA
  does not depend on ESPice: `build.zig.zon` has no dependencies, and
  nothing in the merge gate fetches or builds ESPice. `lib/sim/spice/`, the in-tree copy of its solver, is
  gone.
- **The fixtures live in the VAMS Conformance Suite** (`tests/conformance`,
  a submodule: `git submodule update --init tests/conformance` after
  cloning), by language and chapter under its `tests/`; what only VerA uses
  is its `vera/`. `zig build conformance` runs the suite's own `conform`
  harness against this build, with the known failures in `tools/vera.xfail`.
  Fixtures compile with no prelude: a source includes `disciplines.vams`
  itself (or `check.vh`, which does), and E0371 names a missing include.
- `--param` sets a string parameter and reaches a `.v` design's top-level
  parameters (a misspelt name is refused); `-v` and `-V` print the version;
  the VS Code extension colors comments and strings.

## v0.12.1 — 2026-10-22

- Building from source needs Zig 0.18.0-dev.349+d924f83bf
  (`minimum_zig_version`); the flake pins it. Auto-Vectorized LLVM is on :)

## v0.12.0 — 2026-10-22

- **`--sim=verilogAMS|verilogA|verilog`** picks the language family.
  `verilogA` is annex C's subset (a digital or mixed-signal construct is
  E0250); `verilog` is IEEE 1364-2005 alone and refuses a `.va` model.
- **`--emit-rtlil`** writes a `.v` design as Yosys RTLIL for synthesis; a
  construct outside the synthesizable subset is refused by name and line.
- **Timing checks** (§15.3): `$skew`, `$timeskew`, `$fullskew` and
  `$nochange` are evaluated (were E1149). A negative `$setuphold`/`$recrem`
  limit is 0, with the delayed signals as copies (§15.5.4).
- **VPI**: an instance's `vpiLineNo` is its instantiation line;
  `vpi_handle_by_index` on a net returns its `vpiNetBit`;
  `vpi_iterate(vpiPort, net)` of an internal net is empty, not an error.
- **`$finish`/`$info`** (§9.7) report the time, or the dc sweep variable and
  value; `$finish(2)` adds memory and CPU use.
- **Nested module definitions** (§6.2.2) are one E0240; the outer module no
  longer ends early.
- The manual documents the predefined `__VERA__` macro (§10.5).
- Fixes: integer/real default initialization, size truncation, zero
  replication, derived natures and domainless disciplines,
  `default_discipline` qualifiers and primitive bridges, runtime `case`
  items, `cross` tolerances and event lists, timing checks in a
  mixed-signal design's digital half, hierarchical analog probes read from
  digital.

## v0.11.5 — 2026-10-20

- Known bug: duplicate or inconsistent non-ANSI task-port declarations are
  not diagnosed.

[Earlier releases](docs/CHANGELOG-HISTORY.md).
