# backend-digital: compiled digital Verilog (and the hooks it needs)

Notes of the `backend-digital` branch, written to be merged into README.md.

## M1: executables are elaborated with the testbench's structural parameters

`vamsc --run` elaborates a source with a `//!` testbench with the values of `//! param`
(the first value of each) as the top module's parameter defaults (`addTestbenchOverrides`,
src/hier/flatten.cpp), so a generate construct or an instance that depends on one is the
one the run sees. `--emit=exe` builds a program that runs the same testbench, so it now
does the same. Fixed: `verilog-a/ch06_hierarchy/{generate_if,generate_case_unsupported,
generate_implicit_region_unsupported,generate_loop_count_parameter_override}.va` via exe.
Limit: a structural parameter is fixed when the program is built; `./model --param` cannot
change which generate arm exists.

## M2: Verilog compiled to a native program (`vamsc --emit=exe design.v`)

The program prints what `vamsc --run design.v` prints: the transcript on standard
output, then the diagnostics (the compiler's warnings and the run's errors, sorted and
rendered as `--run` renders them) on standard error, with the same exit status.

    vamsc design.v --emit=exe -o design && ./design +plusarg=1

### How

    parse -> dig::Sim::elaborate (src/run: every compile-time check; statements bound as
             instructions, lvalues, drivers, primitives, switches, paths, timing checks)
          -> the image (runtime/vams_dig.h `Image`, serialized into the program)
          -> machine code (src/backend/digital_codegen.cpp) -> link with libvamsdig.a, libvamssim.a

| Piece | File | What |
|---|---|---|
| driver | `src/backend/digital_exe.cpp` | `buildDigitalExecutable`: elaboration, the image (dig:: structures copied field by field; what the run reads of the syntax resolved: string literals, `$printtimescale` names, `$dumpfile` text, timing check names; every run-time diagnostic pre-rendered per syntax node with its message left as a mark) |
| code | `src/backend/digital_codegen.cpp` | one state machine per body (process, task, function): a block per instruction, entered through a switch on `Thread::pc`; one function per continuous assignment and per event-control expression |
| run time | `runtime/vams_dig*.cpp` (`libvamsdig.a`) | the reference simulator's kernel, system tasks, assign/force, switches, specify, dumps without the syntax tree (`vd::Rt`, an `elab::ExprEval` over the program's storage) |
| image | `runtime/vams_dig_image.cpp` | one description of every structure serves writing (compiler) and reading (program) |

Storage: one `LogicVec` cell per element of every static vector declaration (`vals`) and
one double per real element (`reals`), at slots the compiler assigns in elaboration order
(an instance's declarations next to each other); automatic declarations live in frames.

Compiled (state machine code, no kernel call): jumps, conditional jumps,
`case`/`casez`/`casex`, blocking assignments (a whole static variable of at most 64 bits
is written by the code: compare, store, `vd_changed`), delays (the value compiled,
`vd_delay` schedules), non-blocking assignments without a timing control (the value
compiled, `vd_nba_bits` schedules), continuous assignments and event-control expressions
(one function each, `vd_program::exprs`). Expressions: of at most 64 bits on two 64-bit
planes, every operator of clause 5 as `lv::` defines it (four-state; a value with no x
or z bit takes the same instructions plus one test), part and indexed part selects with
x outside the vector, memory element reads, `$time`, `$stime`, `$realtime`, `$signed`,
`$unsigned`; reals (`+ - * /`, conversions, comparisons, `?:`). The kernel (`vd_step` =
`Sim::step`, `vd_eval` = `ExprEval`) takes the rest: event controls, `wait`, task calls,
system tasks, fork/join, disable, assign/force, intra-assignment timing; expressions
wider than 64 bits, function calls, system functions, automatic variables. Over the
suite's Verilog fixtures (`VAMSC_DIG_STATS=1` prints the counts per build): 1341 bodies,
11426 instructions compiled, 5086 left to the kernel (3001 system tasks, 1105 thread
ends, 175 event controls, 150 + 135 task returns and calls, 111 + 111 named-block entries
and exits, the rest fork, disable, force, wait, repeat), 1088 expression functions, 313
expressions left to the kernel.

A loop of 3 million iterations of 32-bit xorshift arithmetic plus 200 000 clock edges
(/tmp benchmark, `--run` 1.30 s, the program 0.12 s): about 10x the interpreter.

`--cycle-model` keeps the old two-state cycle model of DMIR (`--emit=exe` with inputs per
step on the command line): `tools/rtlil_check.py` co-simulates RTLIL against it, since
RTLIL follows DMIR's two-state semantics.

### Tests and score

* `tests/backend/digital_*.v` (`//@ check: run`): six designs with testbenches; their
  goldens are `vamsc --run`'s transcripts (checked equal by hand).
* `python3 tools/conformance/run.py --filter verilog/ --via=exe` builds and runs a program
  per fixture. Score: **1074 pass, the interpreter's 1074** (`--via=run`), no fixture
  differs in verdict. Every one of the 783 Verilog fixtures that `--run` runs (status other
  than 1) gives byte-identical stdout, stderr and status through the program.

## M3: split Verilog-AMS designs as executables

`vamsc --emit=exe design.vams` of a design `--run` splits (src/mixed) prints what `--run`
prints: vamssim's mixed-signal runner (`runMixed`, sim/mixed_runner.cpp) over the compiled
analog device (runtime/vams_tb.cpp, as for Verilog-A testbenches) and the compiled digital
half (`RtHalf` in runtime/vams_dig_mixed.cpp: the `DigitalHalf` of src/mixed/run.cpp's
DigitalAdapter over `vd::Rt`).

* The driver splits for `--emit=exe` as for `--run` (`mixed::wantsSplit`), and keeps the
  digital half (`digitalHalfDropped`, `digitalOnly` refuse only libraries now).
* `addMixedDigital` (digital_exe.cpp): the digital program elaborated as DigitalAdapter
  elaborates it, its image (diagnostics rebased onto the source as `appendRebased` does,
  `Image::mixed`), its code as an object defining `vd_mixed_program`, and the links: the
  top model's memory cells by name (`d$mxd`, `mx$f`, `mx$c`, `mx$p`, outputs listed in
  `MixedDesign::outputs`), as `runMixedDesign` finds them.
* `vams_testbench.mixed` (vams_model.h, `vams_mixed`): the program, the links, the memory
  cell count, and libvamsdig's entries (session, half, the session's diagnostics). Every
  analysis gets a fresh half; their diagnostics (each half's elaboration warnings, then
  the run's) are printed sorted after the runner's, as `flushDiags` prints them.
* A split design without analog modules: a digital program (`buildMixedDigitalOnly`) that
  prints the compiler's diagnostics (as `--run` does before running) then the half's.
* vams_tb.cpp: `env.retry_at`/`breakpoint` are reset before every `eval_point` (a kernel
  without analog operators never writes them; the mixed runner read a stale 0 as an event).

Score (`run.py --filter verilog-ams/`): `--via=run` 249, `--via=exe` 250 (was 137); no
fixture passing on `--run` fails via exe. Compiled and not interpreted:
`verilog-ams/ch03_data_types/discrete_domain_with_natures.va` (not examined).

## M4: digital models in the device contract library (ABI 6)

`vamsc --emit=shared design.v` (and `--emit=lib`) builds one model per top-level module:
`vams_model_<top>` with nothing analog and `digital` set (`vams_digital`,
runtime/vams_model.h): the design elaborated under that module, simulated as `--run`
simulates it (four-state, event-driven), driven by a host through the top module's ports:
`create`, `set(port, a, b, at)` (two bit planes; at once or as an event), `run_until`,
`next_time`, `get`, `transcript`, `diagnostics` (runtime/vams_dig_lib.cpp). ABI 6,
`VAMS_CONTRACT_VERSION` "vamsc-contract-0.6.0" (the descriptor grew by one member).
`vamsc-contract-host` drives it (`ports`, `set`, `run`, `next`, `get`, `transcript`,
`diagnostics`); `tests/host/digital_counter.cv` (`.cv`: Verilog, built with `-x verilog`
by the unit test). The two-state cycle model of DMIR (`digital_init`/`digital_eval`)
stays for `--cycle-model`.

## Hooks in other tracks' files

| File | Hook |
|---|---|
| `src/hier/flatten.cpp` | `addTestbenchOverrides` also for `--emit=exe` |
| `src/driver/compilation.cpp` | `--emit=exe` of Verilog -> `buildDigitalExecutable` (unless `--cycle-model`) |
| `src/driver/options.cpp` | `--cycle-model` (sets `CodegenOptions::cycleModel`) |
| `src/driver/compilation.cpp` | `--emit=shared/lib` of Verilog -> `buildDigitalLibrary`; split design without analog modules -> `buildMixedDigitalOnly`; `addMixedDigital` after `testbenchEmbed` |
| `src/mixed/split.cpp` | `wantsSplit` splits for `--emit=exe`; `digitalOnly` / `digitalHalfDropped` do not refuse an executable |
| `src/mixed/mixed_impl.h`, `src/mixed/run.cpp` (read only) | the back end reads `MixedDesign` and repeats `runMixedDesign`'s link naming (`addMixedDigital`): a change there needs the same change here |
| `CMakeLists.txt` | `vamsdig` library; `runtime/vams_dig_image.cpp` also in `vams` |
| `tools/rtlil_check.py` | builds the co-simulation model with `--cycle-model` |
| `src/run/digital_sim.h` (read only) | the back end reads `dig::Sim`'s bound structures after `elaborate()`: a change there needs the copy in `runtime/vams_dig.h` and `conv` in `digital_exe.cpp` |
