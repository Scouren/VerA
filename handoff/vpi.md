# VPI applications in compiled programs and libraries: specification

Frozen compiler: main 7c1f484 (`swarm/bin2`). Everything marked **ran** was run by me; prototypes and sources are in `swarm/specs/vpi/`
(`proto/` = every event, `proto/fast/` = kernels on). No source tree was changed. The machine had a load of 7 to 11: times are the best of 3.

## Result in one paragraph

A program that takes VPI applications should **carry its own source text and command line and elaborate itself again at start, with the
application loaded, through the same `Sim` and the same `VpiHost` as `vamsc --run`; the compiled bodies and kernels are then plugged into
the tables that this gives**, after a hash says they are the tables that the code was made for. Nothing of the object model is written twice and
nothing is described in an image. A prototype (`proto/vpicc.cpp`, `proto/rt.cpp`, 145 lines, linked with the frozen libraries) already gives the standard output of `--run` on all 18 digital programs of
`tests/vpi` that build and run (16 with compiled bodies, the two with statement callbacks once bodies are interpreted; `protected.v` was not tried). With the kernels left on, an application that only reads costs nothing between its reads.

## Items

| item | what | cause today | size | order |
|---|---|---|---|---|
| V0 | say so when `--vpi` cannot be honoured (three silent cases) | nobody checks the option on those routes | S, 40 lines | 1 |
| V1 | the front end as a library without the back end (`libvamsvpi.a`); source files and command line inside the program | `runPipeline`, `resolveTokens` sit in files that drag LLVM and sema in | M, 400 | 2 |
| V2 | digital programs with applications, every event (`--vpi-access=full`, the default); `run.py --vpi-apps --via=exe` | `buildDigitalExecutable` refuses; `ProgramKernel` has no `VpiHost` | M, 600 | 3 |
| V3 | analog and mixed designs the same way, run by the interpreter | the analog host reads `Compilation` and `AmirDevice` | M, 350 | 4 |
| V4 | `--vpi-access=read` and `write`: static schedule and kernels stay on | one flag `vpiOn` turns all of it off | M, 450 | 5 |
| V5 | value changes on named objects beside the kernels (`watch:`) | the plan does not know who listens | S-M, 150 | 6 |
| V6 | the same in the contract library (`--emit=shared`), driven by a host | the `Vpi` state is one per process; no ABI call | M, 250 | 7 |
| V7 | compiled analog models while an application is loaded | no call-out from a kernel to `calltf` | L | later |

Acceptance over all: `run.py --vpi-apps --via=exe` gives 119 of 120, as `--run` does (**ran** `--run`: pli 42/42, ch12 49/49, ch11 28/29; the one
is `vlog_info.c`, which wants the product name "VerA"). V2 gives the applications with a `.v` design (75 `.c` files), V3 the `.va` ones (39). `check.sh`'s speed gates must not move at all.

---

## 1. What a program must carry

### Today (**ran**, `specs/vpi/app.c`, `t.v`)

| command | today | must |
|---|---|---|
| `vamsc --emit=exe t.v --vpi=./app.so` | exit 2, "a compiled program cannot load one" | build; `./t` prints what `--run` prints |
| `vamsc --emit=exe t.v` (calls `$hello`) | VA0800 "not supported by the digital simulator yet" | the same, plus a note: `--vpi=<lib.so>` or `--vpi-systf=` |
| `vamsc --emit=shared t.v --vpi=./app.so` | **the option is dropped**, then VA0800 | V6; until then refuse as exe does |
| `vamsc --emit=exe a.va --vpi=./app.so` | **exit 0, the application is never loaded** | V3; until then refuse |
| `./o --vpi=/nonexistent.so` (a program) | **exit 0, ignored** | "built without `--vpi-access`", exit 2 |

Cause: `src/run/digital_vpi.cpp` (5,431 lines) asks the syntax tree 166 times (`s.ast`), the tokens 36 times, the source manager 12 times, and binds
expressions while the application asks (`nodeExpr`, `bindSelf`, `constValue`). `dig::ProgramKernel` has `elab::Design` and the kernel's tables only.

### Three designs compared (bytes and times **ran** with `proto/tables.cpp`; O3 library; best of 5)

| | rv32 (659 lines) | soc:16 (256 lines, 243 scopes) | mix:1:60 (3,800) | mix:1:250 (14,867) |
|---|---|---|---|---|
| source text | 28 KB | 11 KB | 221 KB | 870 KB |
| syntax tree 13 B a node + tokens 5 B + token values 4 B + names | 129 KB | 78 KB | 1.60 MB | 6.19 MB |
| today's image (tables of the kernel, with the plan) | 194 KB | 1.95 MB | 2.41 MB | 9.36 MB |
| front end from text | 0.2 ms | 0.2 ms | 2.7 ms | 33 ms |
| elaborate and bind | 0.4 ms | 7.3 ms | 13.3 ms | 77 ms |

| | A. an object-model image | B. front-end tables in the image | **C. source text, elaborated again** |
|---|---|---|---|
| bytes in the program | not built; at least one row per object, statement and expression node, plus text for `vpiDecompile` | 129 KB to 6.2 MB, plus the text (tokens are places in it) | 28 KB to 870 KB |
| code in the program | a new host | host + elaborator + binder | the same + lexer, preprocessor, parser: 4.8 MB stripped in the prototype against 3.1 MB for a program today; 0.7 MB of it is `sema.cpp`, pulled in only for `resolveTokens` |
| start-up | image read | image read + bind (B needs the elaborator too: the host binds expressions on demand) | front end + elaborate: 0.6 ms, 7.5 ms, 16 ms, 110 ms |
| code shared with `--run` | the C entry points only | the host, with a reader for four structures | everything |
| system functions whose width `sizetf` gives | fixed when compiled | fixed when compiled | asked again at start |
| attributes, parameters by scope, `vpiDefParam`, frames, delays as written | each needs a row and a writer | there | there |

**C.** A costs a second implementation of 5,400 lines whose differences the suite would find one by one; B saves 0.2 to 33 ms and costs seven times the bytes.
What an application sees in C is right by construction, because it is the same code on the same text.

What C needs that `--run` does not: (1) the text must be the one that was compiled: it is embedded, the disk is not read; (2) the
tables must be the ones the code was made for: a hash; (3) every directory search must give the same file: the embedded table answers.

### Protected envelopes

The *encrypted* text is embedded, as written. Keys are never embedded: the program takes `--protect-key=`, `--protect-keys=`, `--protect-iv=` on its own command line, and without
them says "the design has a protected envelope: give its key". Embedding decrypted text (or option B's tokens) would break 28.3. Without an application no key is needed (the image route).

## 2. V1: the front end as a library, and the files

**Files and functions**
* `src/driver/pipeline.cpp` (new): `runPipeline`'s stages Lex to Lower move here from `compilation.cpp`; stage Emit is called through `Compilation::emitStage`
  (`std::function<void(Compilation&, ThreadPool*, WorkQueue*)>`, set by `runCompiler`; null in a program). `renderCompilationDiagnostics` moves too.
* `src/sema/tokens.cpp` (new): `resolveTokens`, `TokenValues::nameInfo` from `sema.cpp` (then a digital program links no semantic analysis).
* `include/vams/base/file_table.h` (new):
  `struct FileTable { std::vector<std::pair<std::string /*as asked for*/, std::string>> files; bool only = false; };`
  one per `Compilation`, used by `SourceManager::loadFile`, `digital_libmap.cpp:129` (`ifstream`) and `:308` (`is_regular_file`), `protect.cpp:477`, and `run.cpp`'s
  `fopen` of `--vpi-testbench`. Compiling: every file opened (and every search that failed) is recorded. In a program: `only`, the disk is not asked.
* `src/run/program_vpi.cpp` (new): `extern "C" int vams_vpi_main(const vd_program*, const char* blob, uint64_t size, int argc, char** argv)`.
  Blob: magic, compiler version, the command line without `-o`, `--emit`, `-j`, cache options, the absolute directory of the source (as `k.fio.sourceDir` today), the recorded
  applications, the expected system tasks (section 4), the hash, the file table. It parses the command line with `parseOptions` (`src/driver/options.cpp`): the same rules as `--run`, warnings switches included.
* CMake and `build.sh`: an OBJECT library `vamsfront` (all of `VAMS_SOURCES` but `src/backend`, `session.cpp`, `compilation.cpp`), used by `libvams.a` and by the new
  `libvamsvpi.a`. Test: `nm -u libvamsvpi.a | grep LLVM` is empty, as the kernel's include check is one today.
* `link.cpp`, `linkDigitalProgram`: with VPI, `libvamsvpi.a` comes first and the link gets `--dynamic-list=vpi.dynlist` (written to the scratch directory; GNU ld and lld both take it), `-ldl`.

Alternatives: zstd over the text (3 to 4 times smaller; not worth a dependency); reading the source from disk when its hash fits (a program would depend on its source tree).

**Edge cases**: an `` `include `` found in the second of two directories (the failed first search is recorded, so a file that appears later is not taken) · the same file under two
names (by name as asked for) · `-y` libraries and `--libmap` · input from several files (`digitalParseOptions` makes `` `include `` lines with absolute paths: they are the recorded names) · `$readmemh`, SDF
and `$fopen` files are run-time data and still come from the disk · `` `__FILE__ `` and `vpiFile` give the names given at compile time.

Tests: unit test of the table (record, replay, a missing file); `tests/vpi/files.v` with an include, a macro and `` `line ``, compiled, **its source then deleted**, output as `--run`.
Speed: compile time of programs without VPI unchanged (nothing is recorded unless asked for). Size M. Shares `compilation.cpp`, `sema.cpp` with other work: do the two moves as one commit, first.

## 3. V2: digital programs, every event

**Options.** `--vpi-access=none|read|write|full` (none without `--vpi`; `full` with it), `--vpi=lib.so` (repeatable) and `--vpi-systf=FILE` when compiling. The program takes `--vpi=lib.so` (repeatable;
replaces the ones recorded), `+plusargs`, `--protect-key`.
Without `--vpi` when compiling and running, it takes the image route of today, so a program built with access can be used without an application.

**Compile side** (`src/backend/digital_exe.cpp`, `buildDigitalExecutable`)
1. Replace the refusal at line 222: with access, load the applications (`Vpi::load`), their standard output sent to standard error meanwhile (`dup2`): what start-up routines print belongs to the program.
2. `ro.vpi` stays set, `ro.elaborateOnly = true`: `Sim::elaborate` creates the host (so tables have the form an application needs: `Code::starts`, no collapsed input ports, `while`/`repeat`
   jumps of their own) and runs neither `compiletf` nor `cbEndOfCompile`.
3. `imageOf` as today (`vpiOn` keeps the plan off in `plan.cpp:514`); `uint64_t hash = dig::hashTables(sim)`.
4. `compileDigitalProgram(..., vpiBlob)`: `main` calls `vams_vpi_main(prog, blob, size, argc, argv)` instead of `vams_dig_main`. `vd_program` and `programLayout` do not change.

`hashTables` (`src/dig/image.cpp`): a third archive class beside `Writer` and `Reader` whose `raw` feeds a 64-bit hash; `image()` runs on it without `ProgramInfo` and without values. No structure is described again.

**Run side** (`simulateDigital`, `src/run/digital_run.cpp`; `DigitalRunOptions` gets `const dig::vd_program* program; uint64_t programHash;`). The order matters:

    elaborate (options.elaborateOnly held true)     sizetf runs here
    allocateStorage(); buildPlan(); allocateStorage();
    if (hashTables(sim) == programHash) sim.program = program;   else one warning, and the interpreter runs
    vpiEndOfCompile();                              compiletf, cbEndOfCompile
    run();

* **`allocateStorage` before `vpiEndOfCompile`.** In the prototype a callback that read a value there gave cells out in the order of reading (`objValSlow` -> `initObject`), compiled code
  then read other cells, and value changes were lost without any message. `Sim::elaborate` therefore no longer calls `vpiEndOfCompile` when `program` is set.
* `Kernel::start` builds the plan only `if (!program)`: with a `Sim` and a program it has been built above.
* `vpiReset` and `$reset`: the loop of `simulateDigital` stays, each new run attaches the program again.
* `vpi_get_vlog_info` gives the program's real `argv`.

**Statement callbacks.** Compiled bodies do not call `vpiStatement`. `Kernel::watchStatements()` (instead of `s.vpiStmtWatching = true`, twice in `VpiHost::addCallback`) sets the flag and
points `program` at a copy of itself with `numCodes = 0` (`vd_program stepped_`): `runCode` then interprets bodies; expression functions stay. No test is added to any path.
A body that is running when its own `calltf` registers one must come back to the dispatcher: in `digital_codegen.cpp`, `stepNow` for `SOp::SysTask` with `kUserSys` returns 1 after `vd_step` (only with access `full`).
**Ran**: with bodies interpreted from the start all 18 programs equal `--run`; with bodies compiled 16 of 18 (`behaviour`, `ieee1364_callbacks` use `cbStmt`).

**What "every event" costs** (**ran**, null application, user time): rv32 20,000 cycles: `--run` 0.345 s, program 0.137 s, a program without VPI 0.003 s for 1,000 and 0.037 s for 1,000,000 cycles. soc:16 20,000 cycles: 6.9 s, 2.8 s, 0.006 s. Hence V4.

**`tools/conformance/run.py`**: `_run_vpi` with `self.via == "exe"`: the same `argv` with `--emit=exe -o <work>/prog` for `--run`, then `[prog, "--vpi=" + so] +` the plusargs of `at_options`, both through
`self.isolate` and `self.spawn`; compiling must end with 0 unless the fixture wants a refusal (then its text is judged). `--compare-via` includes language `vpi` when `--vpi-apps` is given.
**`vamsc-test`**: `runVpi` runs every `check: vpi` test a second time as a program (`//@ no-exe: reason` to skip), same golden file.

**Edge cases**

| case | result |
|---|---|
| no application at start, but the design calls `$hello` | exit 2: "`$hello` is registered by an application: --vpi=<lib.so>" |
| another application than the one compiled with, the same tasks | works, hash equal (the numbers of tasks are fixed, section 4) |
| `sizetf` answers another width | hash differs: warning, interpreted, right |
| the application registers another task that no call names | kept, as today |
| application missing or without `vlog_startup_routines` | the words of `Vpi::load`, with the program's name for `vamsc`; exit 1 |
| `exit()` inside a callback | the process ends; files are flushed by the C library, as in `--run` |
| automatic frames, `vpiFrame` | `f->caller` is kept under `vpiOn`; compiled bodies call through the kernel (**ran**: `frames`) |
| `$finish` in the same slot as a read-only callback | as `--run` (one kernel) |

Tests: `tests/vpi/*` twice (above); `systf_width` (compiled with one library, run with one whose `sizetf` differs: warning and right answer); `no_app` (image route); `early_read` (a value read in `cbEndOfCompile`,
then value changes on objects declared before it: the lost-cell bug). Fuzz: `tools/digital_fuzz.py --vpi`: an application that hashes every net, variable and memory word (`specs/vpi/all.c`) at a random region and period, program against `--run`.
Risk to exactness: the hash carries it. Size M; shares `digital_exe.cpp`, `digital_codegen.cpp`, `kernel.h` with digital-cover (merge after its delivery).

## 4. Applications' own system tasks, start-up, command line

* **`vlog_startup_routines`** runs twice: in the compiler (to learn the names, types and `sizetf`) and at every start of the program. An application must allow that; one that opens a socket there
  should be compiled without `--vpi`, by `--vpi-systf=FILE`: a line per name, `$name task | int | real | time | sized N | sizedsigned N`.
* **Numbers.** Bound tables name a task by its index in `Vpi::systfs()`. The compiler records the list; `Vpi::expect(list)` (new) fills `systfs_` before the applications load, and `registerSystf` takes the entry of its name if there is one. So indices do not hang on the order of registration.
  An entry nobody claimed is the "registered by an application" error.
* **When what runs**: `sizetf` in the compiler and once per function while the program elaborates; `compiletf` once per call before `cbEndOfCompile`, only in the program; `calltf` through `vd_step` (tasks) and `vd_eval` (functions), both exist.
* An application linked into a host (no shared object): `Vpi::loadTable(void (**)())`, the second half of `Vpi::load`. `--vpi=lib.so:entry` calls `entry` instead of the array (S; several tools that generate applications need it; not in the standard).
* **PLI 1.0 is not required.** In 1364-2005 clauses 21 to 25 (TF, ACC) and Annexes E and F (`acc_user.h`, `veriuser.h`) are deprecated (1.6); the suite's list of headings marks them non-normative and has no fixture for them. Do not build it.

## 5. V3: analog and mixed designs

The analog host reads `Compilation` (`hir`, `sm`, `strings`, `flatInstances`, `sourceAst`, `sourceTokens`) and the traced interpreter (`AmirDevice::machine`, `lastResult`). The program does the same as in V2, with
`runTestbench` (`src/run/run.cpp`) after `runPipeline` up to Lower: the interpreter solves. Its numbers are the compiled program's already (`vamsc-test --exe-vs-run` holds the two equal).
* `compilation.cpp`, the exe branch at line 885: with access and an analog or mixed design, `compileRegistry`'s `main` calls `vams_vpi_main` with a null `vd_program`; without an application it calls today's `main`.
  `loadVpiApplications` must run for `--emit=exe` too (line 770: only `options.run` today), so that sema knows `$name`; the compiled models skip a module with a `VpiSystf` call (`src/backend` does not know this built-in), and such a program always needs its application.
* `--vpi-testbench=app.c` is recorded in the file table, with its `*! library` designs.
* The digital half of a mixed design: `mixed/run.cpp:98`, `DigitalAdapter`, sets `ro.program` to `vd_mixed_program` and gets V2's bodies.
* Mixed runs print the transcript on standard error, as `--run` does with an application.
* Start-up: 0.8 ms for `tests/bench/ir/compact.va` (65 lines; **ran** `--time`). Size of the program: with sema, flattening, lowering and the interpreter about 7 MB (the text of `libvams.a` outside the back end is 6.9 MB; not linked, not checked).
* Not faster than `--run`: say so in the README. V7 would make it so: Newton on the compiled point form, the interpreter evaluated once per accepted point for contributions and variables, and a call from the kernel to `callAnalogSystf`. Only when somebody needs it.

Edge cases: an application but no `//!` testbench and no banner: `--run`'s words · several analyses in a banner · `*! external`: no solve · a `.vams` design without analog blocks: the digital route.
Tests: the `.va` and `.vams` files of `tests/vpi` as programs; acceptance the 39 `.va` applications.

## 6. V4: reading beside the kernels

**Levels.** What each allows, and what an access beyond it gets: `vpiError`, code `VPI-ACCESS`, "the program was compiled with --vpi-access=read", null or false; never a wrong value.

| | read | write | full |
|---|---|---|---|
| object model, names, attributes, expressions, drivers, loads, delays (get) | yes | yes | yes |
| `vpi_get_value` of anything, at any time | yes | yes | yes |
| `cbAtStartOfSimTime`, `cbAfterDelay`, `cbNBASynch`, `cbReadWriteSynch`, `cbAtEndOfSimTime`, `cbReadOnlySynch`, `cbNextSimTime`, actions, `$tasks` | yes | yes | yes |
| `vpi_put_value` on a variable, a memory word, an event, now or delayed | - | yes | yes |
| ... on a net that logic drives (it would hold until a driver changes, 27.32) | - | - | yes |
| `cbValueChange` | with `watch:` (V5) | with `watch:` | yes |
| `cbStmt`, `cbForce`, `cbRelease`, `cbAssign`, `cbDeassign`, `cbDisable`; `vpiForceFlag`, `vpiReleaseFlag`; `vpi_put_delays` | - | - | yes |
| static schedule and kernels | on | on | off |

Why levels by option and not automatic: which plan and which kernels exist is decided when compiling; what an application asks is known only while it runs, and may come at any time. `full` stays the default because it is always right.
Marks in the source (Verilator's way) are not needed for reading, since any cell can be computed when it is asked for (`Kernel::touch`); only `watch` names objects.

**Proof** (**ran**, `proto/fast`: copies of `kernel.cpp`, `ondemand.cpp`, `fuse.cpp`, `plan.cpp`, `digital_stmt.cpp` with the flag split as below):

| user time | program without VPI | read, null application | read `q` every 1,000 cycles | every 10 | every cycle | full |
|---|---|---|---|---|---|---|
| rv32, 1 M cycles | 0.037 s | 0.040 s | 0.042 s | 0.043 s (200 k) | 0.30 s (200 k: 1.5 us a cycle) | 6.9 s (extrapolated from 0.137 s for 20 k) |
| soc:16, 20 k cycles | 0.006 s | 0.016 s (with start-up) | - | 0.011 s | 0.034 s | 2.8 s |

Equal to `full`: every net, variable and memory word (5,092 of rv32, 7,274 of soc:16) hashed at the start of a time step, after a delay, at read-write, before the non-blocking updates, at the end and read-only, at several periods; mix:1:60 (1,845 objects) against `--run`.

**Changes.** `Kernel::vpiOn` means two things: hooks are wanted, and nothing may be skipped. Split it:
* `vpiOn`: as today for the hooks. `vpiEvents`: access `full`. `vpiHold`: a callback or a put is due in the running slot.

| place | today | new |
|---|---|---|
| `kernel.cpp:866` | `segment_ = !vpiOn` | `segment_ = !vpiHold` (true all the time under `vpiEvents`): one load for one load |
| `kernel.cpp:1157`, `fuse.cpp:28`, `ondemand.cpp:575`, `kernel.cpp:1667` | `vpiOn` | `vpiHold` for `fuse` and `beginQuiet`; `vpiEvents` for the other two |
| `Kernel::skipAhead` | - | false while `vpiHold`: **else the thread leaves the slot and its read-only callbacks run at a later time, or never** (the prototype lost all but 65 of 20,004) |
| `plan.cpp:514` | `k.vpiOn` | `k.vpiEvents` |
| `digital_stmt.cpp:1006` (`collapseInputPorts`) | `vpi` | `vpiEvents`. Without this soc:16 is 250 times slower: its lanes are not found |
| `digital_stmt.cpp:309, 342, 360` (statement starts) | `vpi` | `vpiEvents` |
| `digital_cycle.cpp:2069` (`idle`) | `!k.vpiOn` | no access `write` |

* `VpiHost::vpiBeginSlot` sets `vpiHold` from the due times it has (`atStart`, `readWrite`, `nbaSynch`, `atEnd`, `readOnly`, `puts`; keep them in one ordered multiset `due`), or while `nextTime` is not empty; registering for the current slot sets it at once. Set it at the beginning of the slot, not when the marker event runs, so that it does not hang on the order in the slot (by reasoning: both gave the same results here).
  Without a hold on `segment_` a clock edge ran the kernel at once and `cbReadWriteSynch` saw registers after their update.
* **Gates.** `lowerGates` turns gates into assignments and renumbers `gates`: `vpiGate` handles then name nothing (3 checks of `tests/vpi/objects` fail). With `vpiOn` keep `gatesWritten` (a copy) and `gateNow` (old index -> new or none); the host goes through `gate(id)` (31 uses), and its loops over
  `assigns` and `objects` end at the counts from before the plan (`assignsWritten`, `plan.madeObjects`).
* Refusals: in `VpiHost::addCallback` and `putValue`, one function `bool allowed(Need)`. "A net that logic drives": `cycle.derived[rep(id)]`, or a driver whose assignment is `plan.swept`.
* An optimisation that removes state nobody reads (digital-cover, item 7) must be off for access `read` and above.

Edge cases: reading a net between a thread's write and the settling (a `calltf` in the middle of a statement list): as `$display` there, `CycleRun::before` · x and z in a kernel's state: `cellPlace` has the unknown plane · a put into a register that a kernel holds:
`capturedWrite` takes the component out and back (**ran**, `puts.sh`: 93 of 96 cases as `full`; next paragraph) · a put to a memory word · a callback that registers another for the same slot · `vpi_control(vpiFinish)` in a read-only callback · time 0.

**A known difference of `write`.** The other 3 cases (and period 7 in a run of 500 cycles): a put with a delay into the register `d_ir` that comes due at the time of a clock edge which also reads or writes it. The static schedule alone gives the same (`VAMSC_DIG_CYCLES=0`), so it is not the kernels: the
plan runs the clocked processes at another place among the active events than the event queue. By reading, this is a race that 11.4.2 leaves open (not proven case by case). Accept and document it: `write` promises one of the orders the standard allows, `full` the order of `--run`; the fuzzer must not let delayed puts meet a clock edge.

Tests: `tests/vpi/access_read`, `access_write`, `access_refused` (each refused call: code and that the run goes on); the V2 fuzz with `--vpi-access=read|write` against `full`, and with `specs/vpi/put.c`; the `lead` case above as `hold.v` (a clock of period 10, a read-only callback every 10 and every 1,000).
A speed gate: `digital_speed.py`, "rv32 read every 1,000 cycles", within 10 % of the program without VPI. Programs without VPI: the same loads and tests, so the digital counts must be equal. Size M; it touches the files of digital-cover.

## 7. V5: value changes beside the kernels

`--vpi-access=write,watch:top.dut.q,watch:top.bus.*`: patterns over full names. In `plan.cpp` `observe()`: `observed[rep(o)] = 1` for each, exactly what an `always @(o)` would do; the plan then tells the kernel of every change in order, and `Kernel::changed` calls `vpiChanged` (`vpiWatching`).
`notifyPlain` must answer false for a watched object. An object that is not marked: `VPI-ACCESS`, naming the option. The time and number of the changes: as an `always @` block sees them; `tests/vpi/net_ports` shows a port reported at another time once ports collapse, so `watch` also keeps the object from collapsing.
Cost: as a bench with `always @(q)` (not measured with VPI). Rejected: comparing marked objects at the end of each slot; it loses changes inside a slot, which 27.33.1 wants.
Tests: `callbacks.v`, `values.v` with `watch:` patterns against `full`; fuzz kind `watch`.

## 8. V6: the library

A host that drives the design through `vams_digital` gets two calls at the end of the structure (contract ABI 19, after whoever has 19 now):
`int32_t (*vpi_load)(void* inst, int32_t n, const char* const* libs)` before the first `run_until` (null: built without access) and `void (*vpi_select)(void* inst)`.
* The instance is then a `Sim` made from the library's blob, as in V2; ports stay `port_decl` (declaration numbers are the same: the hash says so). The library exports `vpi_*` (its own dynamic list) and links `libvamsvpi.a`.
* An application finds `vpi_*` only in the global scope: `vpi_load` first does `dlopen(own path, RTLD_NOW | RTLD_GLOBAL | RTLD_NOLOAD)` (path by `dladdr`), since hosts load libraries with `RTLD_LOCAL`.
* One `Vpi` state per process: one instance at a time has applications; a second `vpi_load` answers 0. A host may also call `vpi_handle_by_name` and the rest itself; `vpi_select` attaches the instance they are about.
* OSDI has no digital part: `--vpi` stays refused there. A static library works too if the host exports `vpi_*` itself.
Test: `tests/host/contract_host.c --vpi`. Size M; low priority: nobody has asked for it, and programs cover the same use.

## 9. Others (ideas only)

| | how | what it leaves out | taken or not |
|---|---|---|---|
| Verilator 5.054 (`docs/guide/connecting.rst`, `include/verilated_vpi.cpp`) | a table of names for signals marked `public`, or all with `--public-flat-rw`; the user's main loop calls `callValueCbs()` after `eval()`, which compares; a put needs another `eval()` | statements, expressions, drivers; `vpi_register_systf`, `vpi_compare_objects`, `vpi_get_delays`, `vpi_put_delays`, `vpi_get_cb_info`, `vpi_handle_multi`, user data; most callback reasons; changes inside a step | marking what is watched: V5. Not its compare after the step |
| Icarus, `vvp` ([VPI within VVP](https://steveicarus.github.io/iverilog/developer/guide/vvp/vpi.html)) | the compiled text declares scopes, variables and the arguments of each call; modules load before it is read, so an unknown task is an error at once | only object kinds with a pseudo-instruction exist; no source statements | loading applications before the design is bound |

## 10. Order and cost for everybody else

V0 at once (three refusals; `runCompiler` for `.va`, `.vams`, `--emit=shared|lib|osdi`; `vams_dig_program.cpp` `runProgram` and `vams_tb.cpp`'s argument loop refuse `--vpi=`).
V1 and V2 together are the first useful delivery: any digital application works in a program. V3 completes the suite. V4 makes it fast. V5 to V7 on demand.

A program without VPI pays nothing: `libvamsvpi.a` is not linked, `main` calls `vams_dig_main`, the image and `vd_program` are the same bytes; the kernel's tests change their operand, not their number (but one in `skipAhead`, which is outside the kernels' loops: fold it into the test of `finished`).
Check: `cmp` of the objects of rv32, soc:16 and mix:1:60 before and after V1 to V3; `digital_speed.py` and the OSDI counts of `check.sh` for V4.

| start-up of a program with an application (**ran**, loaded machine) | |
|---|---|
| rv32 | 1.3 ms (full), 1.8 ms (kernels on) |
| soc:16 | 29 ms, 37 ms |
| mix:1:60 | 39 ms without the plan, 87 ms with it (best of 5) |

If the plan's share hurts: `Plan` has its own row in `fields()`, so it can be read from the image after the hash of the tables *before* the plan has been checked. Not in the first delivery.

USER: nothing is open. Two defaults to know of: `full` (right, slow) unless `--vpi-access=read|write` is given; and applications given with `--vpi` are loaded by the compiler as well, which runs their start-up routines there.

## Not checked

* The suite's applications in programs (approved through `run.py` only, which cannot do it before V2).
* `protected.v` in a program; analog and mixed programs; libraries; GNU ld (lld was used); a design of 15,000 lines as a program (its tables only: the heavy lock was taken).
* `hashTables`: the prototype compared the numbers of bodies and expressions only. That this is not enough was seen: code made with the plan on tables made without it (`VAMSC_DIG_PLAN=0` at start) ran to the end with wrong values and no message.
