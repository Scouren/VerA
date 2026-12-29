# backend-lib: the two libraries run the testbench as `--run` does

Notes of the `backend-lib` branch, written to be merged into README.md.

Executables (`--emit=exe`) print what `vamsc --run` prints on the whole suite. This branch
gives the two library outputs the same guarantee, as far as each interface can carry it:
the device-contract library (`--emit=shared|lib`, `vams_model`) and the OSDI 0.4 library
(`--emit=osdi`). No SPICE simulator is installed, so the checker is ours: one runner,
three device back ends.

## M1: the node form is complete

The node form (`eval_nodes`, `eval_nodes_resist`: what OSDI and the contract evaluate) now
compiles everything the point form compiles. `cfgKernelGap` no longer takes a form: the
three refusals of the node form are gone.

| | node form (cfg_kernel.cpp) |
|---|---|
| port branch flow `I(<p>)` (LRM 5.4.3) | an unknown with row `flow - (what the module sends out of p)`: `RES = x - RES[p]`, `CHG = -CHG[p]`, the entries of p's row negated plus 1 on the diagonal, the limiting right-hand sides negated. `cfgNodeTable` gives the port row p's columns once p's row is complete; `finish` fills it last |
| several branches over one pair of nets (LRM 3.12) | a keyed contribution stamps its nets (no flow unknown) or goes into its flow unknown's equation; its pattern entries and its noise, AC and absdelay rows (`sourceRows`) |
| indirect branch assignment (LRM 5.6.7) | the equation of the branch's flow unknown (as the point form); a branch with one is never collapsible |
| domain errors (LRM 4.2.4, 4.3.2) | also in the node form of a module that has the run-time library anyway (`vams_env.domain_errors`; a contract host asks for them with `VAMS_HOST_DOMAIN_ERRORS`) |

`--dump=kernel` names a port flow node `I(<p>)`.

## M2: library equals run

### One runner, three device back ends

    vamsc model.va --emit=exe -o model                                   # the testbench program
    vamsc model.va --emit=shared --testbench-device -o libmodel.so       # the contract library
    vamsc model.va --emit=osdi --testbench-device -o model.osdi          # the OSDI library
    ./model                                # the program's own model (the point form)
    ./model --device=lib:./libmodel.so     # the same runner over the contract library
    ./model --device=osdi:./model.osdi     # the same runner over the OSDI library

The program built from a source with a `//!` testbench runs it with vamssim's reference
runner (`runtime/vams_tb.cpp`). With `--device` it loads a library built from the same
source with `dlopen` and drives that library's model instead of its own point form
(`runtime/vams_tb_lib.cpp`): `ContractDevice` through the device contract's function
table only, `OsdiDevice` through the OSDI descriptor and callbacks only. The program's
model names the unknowns and parameters (the library's must have the same nets and
flows, checked). So the interpreter (`vamsc --run`), the compiled point form and a library
run under the same runner and their transcripts are compared byte for byte.

`--testbench-device` (driver): a library as the testbench sees the source: the structural
`//! param` values (`addTestbenchOverrides`) and every analog module, contributions or
not (an executable already takes them all).

What the adapters do as a simulator would (the node form gives a residual and a charge
per node and sparse Jacobians):

* `ddt`: backward Euler on the charges against the charges of the last accepted point,
  only when `dt > 0` and a point has been accepted since the reset (as `eval_point` does);
* implicit unknowns (a `ddt` the node form could not fold into a charge): solved inside
  the evaluation (`y = (q - q_accepted) / dt`, evaluated again until `y` stands still,
  which also settles nested `ddt`s) and eliminated from the Jacobian (Schur complement):
  the runner sees the point form's unknowns, nets then branch flows;
* `$mfactor`: both libraries scale every row (LRM 6.3.6), the runner's device does not:
  the rows are divided by it again;
* a parameter the compiled code does not read (`VAMS_PARAM_SHAPE`) is given as its
  default: the libraries refuse a card that changes it, the program's own model ignores
  its value; it still counts as given (`$param_given`);
* a refused card is reported in the program's words (`error[VA0403]: value ... is outside
  its declared range ...`).

### Contract ABI 8 (`vamsc-contract-0.8.0`, `VAMS_ABI_VERSION` 8)

What a host needs to run a testbench as the reference runner does, added to
`vams_contract` (runtime/vams_model.h, runtime/vams_device.c):

| | |
|---|---|
| `instance_rebind(inst, card, report, size)` | an initialised instance takes a new card and keeps its state (a parameter sweep inside one analysis); the analog initial blocks run again |
| `set_where(inst, report_at, analysis_name)` | what `$finish`, `$stop` and the severity tasks name (`t = 1e-09`, `vin = 1.5`), and `$simparam$str("analysis_name")` |
| `eval_text(inst, what, index, &len)` | of the last eval: `VAMS_TEXT_DEBUG` ($debug), `VAMS_TEXT_FAILURE` (why it could not be completed, in the runner's words: domain error, index, runaway loop), `VAMS_TEXT_MESSAGE` k (run-time warnings) |
| `retry_at(inst)` | of the last eval: an event inside the step (what `update_state` answers, without evaluating again) |
| `VAMS_HOST_DOMAIN_ERRORS` (card_set_host field 8) | a math function outside its domain fails the evaluation, as in the runner (default 0: NaN, as a SPICE device gives it) |

### OSDI: the accepted point is the evaluation with `CALC_OP`

(Of a host that sets the simparam `vamsc_calc_op_accepts`, as `OsdiDevice` does. ngspice sets
`CALC_OP` in every evaluation, so without the simparam a point is accepted when the time moves on:
`docs/notes/real-models.md`, "When a point is accepted".)

OSDI has no "point accepted" call. vams_osdi.c committed operator state, files and text
as VerA does (a transient point when the time moves on, a static solve at every
iterate), which loses the last point, every static point's text, and commits rejected
static iterates. New rule (runtime/vams_osdi.c): an evaluation with `CALC_OP` (the
simulator asks for the operating-point variables, which it does at an accepted solution;
in ngspice's case not true) is an accepted point: its display text goes to
`osdi_log` at `LOG_LVL_DISPLAY`, its run-time warnings at `LOG_LVL_WARN`, and its state
is committed. An instance that has seen one, or whose `setup_instance` got the simparam
`vamsc_calc_op_accepts` = 1 (so that the first point is not committed iterate by iterate),
commits only there; one that has not keeps VerA's rule. A `CALC_OP` evaluation at the
point of the last evaluation (same unknowns, time, flags and state vectors) is not run
again: that evaluation is the accepted one (a repeat would run `$fopen`, `$random`, file
writes once more). `$simparam("iteration")` is the simulator's `iteration` simparam when
it publishes one (else 1). The simparams are published to every model that has the
run-time library (its `$simparam$str("module")`, `"path"`). Also: `$debug` text goes to `osdi_log` at `LOG_LVL_DEBUG` at every
evaluation; a failed evaluation logs the runner's words for it (`LOG_LVL_FATAL`); until
a point is committed the variables that keep their value start from their declared
initial values (`state_init`), not from the simulator's zeroed state vectors; with
`CALC_OP` commits `$initial_step` holds for every iterate of the first point.

`OsdiDevice` evaluates the runner's points with the analysis flags (`ANALYSIS_DC`, `_IC`,
`_TRAN`, ...), every `CALC_*` residual and Jacobian flag, the runner's simparams plus
`iteration` and `vamsc_calc_op_accepts`, reads the results with
`load_residual_*` and `load_jacobian_*` (one dense matrix slot per entry), keeps the
state vectors (`prev_state`/`next_state`, committed at accept), and at each accepted
point evaluates once more with `CALC_OP`. What the library logs goes into the transcript
as it arrives.

### What OSDI cannot show (the rules of `--device=osdi`)

| Rule | Why |
|---|---|
| a point's text is printed after its numbers (in a `//! print` residual transcript) | it arrives with the `CALC_OP` evaluation at accept time; `vamsc-test --exe-vs-run` compares OSDI transcripts with each point's text moved behind its numbers (`osdiOrder`) |
| no event location (`cross`/`above` with tolerances, `timer` retries: `retryAt`) | OSDI has no way for a device to reject a step and name the time to retry |
| `$final_step` is never true | OSDI does not say which point is the last one |
| no breakpoints (`next_breakpoint`): only `bound_step_offset` | as VerA |
| a new card (a `//! psweep` without a time grid) starts the device afresh | `setup_instance` is the only way to give an instance new values |
| `$simparam$str("analysis_name")`, the `(at t = ...)` of `$finish` and severity tasks | no field in `OsdiSimInfo` |
| no domain errors | no host field (OSDI evaluations give NaN, as SPICE devices do) |
| `$fatal` versus a failed evaluation | both are `EVAL_RET_FLAG_FATAL`; the adapter tells them apart by the log text |
| a `$discontinuity(-1)` veto | `EVAL_RET_FLAG_LIM` (not converged); without limiting the adapter reads it as the veto |
| `$fatal`'s finish number; the `desc` of a net | `EVAL_RET_FLAG_FATAL` is one bit; `OsdiNode` has no description. (A tolerance named in `ddt` is published: the implicit unknown has a nature of its own, `<module>:ddt$k`, with the `abstol`) |
| an OSDI device needs its ports as its first nets, and analog disciplines on every net | VA0902 at `--emit=osdi` (a net declared between two ports; a digital net in a mixed module) |
| `ac_stim` and the noise sources are small-signal sources | as in the contract library (below) |
| an ac analysis sees G + j omega C only: no stimulus, and in a testbench library absdelay, laplace, zi and idt keep their large-signal partials (for simulators: abi-osdi.md, "Small signal of the analog operators") | OSDI's small-signal interface is the reactive Jacobian (M6) |

### What both libraries do differently from the runner (rules of `--device=lib` too)

| Rule | Why |
|---|---|
| `ac_stim(...)` is 0 in every large-signal evaluation (OSDI); in the contract library the bias point of an `analysis ac`/`noise` run takes its residual and text from the small-signal evaluation (M6), but its Jacobian has no derivative along ac_stim's magnitude | in a library it is a small-signal source (`ac_stim()` of the contract, an auxiliary column of the node form); the reference runner evaluates it as a value in a small-signal analysis |
| an integer `%` by zero whose result nobody reads is not an error | the optimised AMIR has dropped it (dead code); the same for the executable (`modulo_integer_unused_zero.va`): the AMIR passes must keep an operation that can fail |

### Comparing

* `run.py --compare-via --via=lib` / `--via=osdi`: every fixture through `--run`, then every
  accepted one through the program and a library (`--emit=shared|osdi --testbench-device`,
  `./model --device=...`); a Verilog design and a split mixed-signal design have no library
  route and are run as `--via=exe` and not compared. `--known FILE` lists fixtures known to
  differ.
* `vamsc-test --exe-vs-run` (check.sh): every analog testbench of tests/run, tests/backend,
  tests/mixed, tests/vpi also through `--device=lib` and `--device=osdi`;
  `tests/exe_vs_run.known` lists known differences as `lib:<source>` / `osdi:<source>`.

### Scores

`run.py --compare-via --via=lib|osdi --no-emit` (build of 0ab0dac + the OSDI and parameter
fixes of c611418; Verilog-A and Verilog-AMS; pass counts of the fixtures run again):

| | `--via=run` | rerun through the library | pass there | no library route | differ | all listed in |
|---|---|---|---|---|---|---|
| Verilog-A, lib | 1506 / 2065 | 1181 | 1084 | 0 | 4 | `tools/conformance/known_via_lib.txt` |
| Verilog-AMS, lib | 415 / 648 | 336 | 303 | 237 | 0 | |
| Verilog-A, osdi | 1506 / 2065 | 1181 | 1059 | 0 | 29 | `tools/conformance/known_via_osdi.txt` |
| Verilog-AMS, osdi | 415 / 648 | 336 | 294 | 229 | 9 | same |

Every difference is a rule above: the contract library differs only by `ac_stim` (3) and
the dead `%` shared with the executable (1); OSDI adds domain errors (12), event location
(3), `$final_step` (3), the analysis name (4), the `(at ...)` of `$finish` and the
severity tasks (4), and VA0902 for modules with digital nets (8, one `.v`). Before this
branch a library could not be compared at all. `vamsc-test --exe-vs-run`: 118 same, 3
known (all OSDI rules), 0 differ.

## M3: `--vpi` with `--emit=exe`: not supported (why)

`vamsc --emit=exe --vpi=app.so` is refused ("a compiled program cannot load one"). The VPI
core (`src/vpi/vpi.cpp`) could be linked into a program, but both object-model hosts are
built on compiler structures that a compiled program does not have:

* the digital host (`Sim::VpiHost`, src/run/digital_vpi.cpp) answers from the syntax tree:
  statements and expressions are bound on demand from the AST (26.6.27-26.6.38,
  `vpiDecompile` is source text, `vpiLineNo`/`vpiFile`, call sites per syntax node), and
  `cbStmt` uses the statement starts of the bound code. The program's image
  (`dig::ProgramKernel`, src/dig/image.cpp) holds the kernel's tables and `elab::Design`,
  not the AST, and its compiled bodies are state machines without statement boundaries;
* the analog host (src/vpi/analog_host.cpp) maps VPI objects onto `Compilation`, the AMIR
  module and `AmirDevice` (nets, branches, analog system functions through the machine).

What it would take: an image of the object model (scopes, declarations, ports,
primitives, statements and expressions as VPI sees them, with their text and lines)
written by the compiler, a `VpiHost` over `dig::Kernel` + that image (the kernel's VPI
hooks are already virtual and guarded by `Kernel::vpiOn`), statement boundaries kept in
compiled bodies (`runCode` would stop at them when `cbStmt` is armed), the analog host
over vams_model tables (names, unknowns) instead of AMIR, and the program exporting the
`vpi_*` entry points (`--dynamic-list`, as vamsc does). That is src/vpi and
digital_vpi.cpp (vpi2's) plus the image (here); not done.

## M4: build.sh, Clang, sanitizers

* `build.sh` compiled an object again only when its `.cpp` was newer: a changed header
  (a new member of `dig::Sim`) left stale objects and an undefined reference at link time.
  It now recompiles the library when any header is newer than its last complete build
  (`build-plain/stamp`).
* Clang 18: `-Werror=return-type` includes `-Wreturn-type-c-linkage`, which refused the C++
  helpers inside `extern "C"` in src/sim/sys_tasks.cpp; CMakeLists.txt turns that one off
  for Clang.
* `VAMS_BUILD_DIR=build-clang CC=clang CXX=clang++ ./check.sh`: another compiler without
  disturbing `build/`.

### `./check.sh --sanitize` (AddressSanitizer + UndefinedBehaviorSanitizer)

What the first full run found, and the fixes:

| Finding | Fix |
|---|---|
| every generated program and library failed to link (`undefined reference to __asan_*`): the C++ run-time libraries (vamssim, vamsdig, vamstb) are built sanitized, `cc` links them plain | a sanitizer build of vamsc links what it generates with `-fsanitize=address,undefined` (src/backend/link.cpp, `VAMS_SANITIZE_LINK` set on link.cpp by CMakeLists.txt): the run time of generated code is checked too |
| leaks in the model runner (`./model` without a testbench): its buffers were never freed | runtime/vams_main.c: every `xcalloc` buffer, and the contexts and operator states of `make_env`, are freed at exit |
| an OSDI device's run-time context (`vams_ctx`) leaked: OSDI 0.4 has no call that ends an instance | runtime/vams_device.c keeps the contexts it creates and frees the ones no host freed when the library is unloaded (a destructor); vamsc's extension `access(inst, model, VAMS_OSDI_RELEASE_ID, VAMS_OSDI_ACCESS_RELEASE)` (runtime/vams_osdi.h) frees an instance's context and operator histories; the testbench's `OsdiDevice` calls it and unloads the library when it ends |
| the scratch environment of a kernel called with `env == NULL` (one per thread, `_Thread_local`) leaked when its thread ended | it is freed at thread end (a pthread key) or at the library's unload (which deletes the key, so no thread calls into an unloaded library) |
| `memset(nullptr, 0, 0)` (UB) in vamsc-test's kernel environment of a module without operator sites | guarded |
| vamsc-test's kernel-vs-interpreter check loaded every library under one name; a library dlclose leaves loaded (a sanitizer build's) was found again | a new name per library |

Result (snapshot of this branch at the M4 commit, `./check.sh --sanitize`): all checks
passed: 158 unit tests, 316 suite tests, exe/lib/osdi vs `--run` 129 same, 0 differ, 3
known; RTLIL, fuzz smoke, benchmark.

### Clang 18

`VAMS_BUILD_DIR=build-clang CC=clang CXX=clang++ ./check.sh` (Release, a snapshot of commit
896e7ce): all checks passed (158 unit tests, 316 suite tests, exe/lib/osdi vs `--run` 129
same, 0 differ, 3 known). Clang's warnings: `-Wduplicate-decl-specifier` in
runtime/vams_device.c (`CAT(const char*, ...)`; fixed with a typedef) and, in other
branches' files, `-Wunused-private-field` (include/vams/sim/fileio.h `stdinError_`,
include/vams/ir/amir_machine.h `names_`), `-Wmissing-field-initializers`
(src/lower/lower_amir.cpp, src/mixed/connect.cpp), `-Wunused-parameter` and
`-Wdangling-else` (src/sema/sema.cpp).

## M5: Verilog-AMS through the contract library (ABI 9)

A split Verilog-AMS design (src/mixed) now has a library route: `--via=lib` runs every
Verilog-AMS fixture through the contract library (before: 237 had none).

    vamsc design.vams --emit=shared --testbench-device -o libdesign.so
    ./design --device=lib:./libdesign.so

| Design | What the library holds | How `./design --device=lib:` runs it |
|---|---|---|
| analog modules and a digital half | the analog models, as before, plus the digital half: `vams_library_mixed` (a `vams_mixed`: its program, libvamsdig's session and half entries, and `model`, the analog model whose memory cells the links name) | vamssim's mixed runner over the library's analog model (through the contract, `ContractDevice`) and the library's digital half; the memory cells through `vams_contract.state` (`ContractCells`) |
| no analog modules | one digital model (`vams_digital`, ABI 6) named as the design's first top module; an instance starts with the half's elaboration diagnostics (`ProgramInfo::elaborationDiags`) | the digital program creates an instance and drives it as a host does (`next_time` / `run_until` until nothing is pending or `$finish`), then prints its transcript, what the compiler printed (`prefix`, from its own image) and the instance's diagnostics (runtime/vams_dig_main.cpp `runThroughLibrary`); exit 3 when a run-time error ended the run |

ABI 9 (`VAMS_ABI_VERSION` 9, `vamsc-contract-0.9.0`):

* `vams_contract.state(inst, which)`: the instance state (memory variables first): 0 what
  the next evaluation starts from (a host may write it between evaluations), 1 what the
  last evaluation left;
* `vams_mixed.model`; the exported `vams_library_mixed` of a shared library of a split design.

`--emit=shared --testbench-device` splits a design whenever the executable does (before,
a library was split only when the design did not compile whole), so the program and the
library have the same halves. A plain `--emit=shared` keeps the old rule.

What stays without a route: a Verilog design (`.v`: its library reports the run's
diagnostics apart from the compiler's, which the program merges by place; `--device` is
refused), and OSDI for any split design (an OSDI device is analog only: `--emit=osdi`
refuses the digital half, and a program of a split design refuses `--device=osdi:` with
"a split mixed-signal design has no OSDI route").

`run.py --compare-via --via=lib --filter verilog-ams/` (dev build of this milestone):
648 fixtures, 436 pass through `--run`; 350 run again through the library, 321 pass
there, 0 differ, 1 with no route (a `.v` fixture). `--via=osdi`: 350 run again, 312 pass,
0 differ beyond the 9 of `known_via_osdi.txt`, 230 with no OSDI route.
`vamsc-test --exe-vs-run` now runs tests/mixed through `--device=lib` too: 129 same, 3 known (OSDI rules), 0 differ.

## M6: the small-signal mode of the compiled devices (ac analysis, ABI 10)

vamssim's runner solves an ac analysis (`//! frequencies`, `//! acdyn`, `//! acstim`; analog3
M18) by asking the device for its small-signal admittance (`DevicePoint::smallSignal`). The
compiled devices now answer it.

| Device | How |
|---|---|
| executable (`CompiledDevice`) | `<m>_eval_small_signal` (cfg_kernel.cpp, `Variant::SmallSignal`): the point form's evaluation with the interpreter's complex tangents. The tangent columns are the real parts of d/dx[u] and of d/d stimulus, then their imaginary parts (`CfgDeps::ss`: an operator with a complex gain spreads a value's columns to their partners); ddt is j omega, ac_stim puts `vams_op_ac_phasor` in the stimulus column, idt/idtmod/absdelay/laplace_*/zi_* their `vams_op_ac_gain` where it has one (else their large-signal partials), mode 2 the static part. The same operations in the same order as amir_eval.cpp, so the numbers are the interpreter's. The state is read only (the memory cells go to a scratch copy, the operator sites are restored) |
| contract library (`ContractDevice`) | `vams_contract.small_signal(inst, x, sim, freq, mode, residual, jac)` runs the model's `eval_small_signal` (emitted in every library but OSDI) on the instance's card, state and context, `$mfactor` applied as to every row. The bias point of an `analysis ac` (or noise) run without frequencies takes its residual and text from a small-signal evaluation in mode 2, where ac_stim has its value (the node form's ac_stim is a source of its own, 0) |
| OSDI (`OsdiDevice`) | what OSDI has: Y = JR + j omega JQ from `load_jacobian_resist` / `_react` at the point, implicit unknowns eliminated (complex Schur complement), no stimulus. OSDI rule: no small-signal sources and no frequency response but a charge's (absdelay, laplace, zi, idt keep their large-signal partials, ac_stim is 0) |

ABI 10 (`vamsc-contract-0.10.0`): `vams_model.eval_small_signal` (eval_point's signature:
`dt` is the angular frequency, `flags` the mode), `vams_contract.small_signal`.

The kernel is about as large as the node kernels together (complex tangents: 2 (U + 1)
columns): generating it for every model doubled the back end's time on vamsc-bench (O2: 2.3
s to 4.3 s). It is generated when asked for (`--small-signal`, CodegenOptions::smallSignal)
and for an executable or a `--testbench-device` library whose `//!` lines have an ac or
noise analysis, `frequencies`, `acdyn` or `acstim` (src/driver/compilation.cpp); without it
`small_signal` returns VAMS_STATUS_FATAL and the testbench devices fall back to what the
node form has (G + j omega C, as for OSDI).

`run.py --compare-via --no-emit` (dev build): Verilog-A via exe 1252 run again, 0 differ;
via lib 1252, 0 differ (`known_via_lib.txt` now empty: the dead-`%` entry agreed again
after the merge of main); via osdi 0 differ beyond `known_via_osdi.txt` (one more ac_stim
entry, `ac_stim_ac_analysis.va`). `vamsc-test --exe-vs-run`: 135 same, 4 known, 0 differ.

Known lists: `known_via_exe.txt` is empty; `known_via_lib.txt` keeps
`ac_stim_dynamic_magnitude.va` (the bias point's Jacobian has no derivative along ac_stim's
magnitude) and the dead `%`; the 7 small-signal fixtures in `known_via_osdi.txt` carry the
OSDI rule. tests/run/ac_sweep.va: exe and lib equal to `--run`, osdi listed.

## M7: performance (measured first)

Conditions: the 2-core machine shared with other agents' builds (`uptime` load 1.4 to 4.5
during the runs, given per row); the compiler is the dev build (-O1) of this branch; times
of generated code are best of 3 to 4 runs of `./model --bench N` (`runtime/vams_main.c`:
eval_nodes and eval_nodes_batch over 256 instances, AVX-512, 8 doubles per vector). The
"before" of a row is the same build with the change switched off (`VAMSC_CFG_LANES=0`,
`VAMSC_BIG_FUNCTION=1000000000`; measurement switches, not for normal use) or the earlier
build where no switch exists.

| What | Before | After | Load |
|---|---|---|---|
| (b) eval_nodes_batch of a CFG module without loops (/tmp nlcap.va: diode, `if`, `exp`, `tanh`, a nonlinear `ddt`), ns per instance | 15.8 (one instance after the other; scalar kernel 12.4) | 7.9 (8 per vector) | 3.3-3.7 |
| (c) `--emit=shared` of a flattened RC-diode ladder, 600 instances (one module, ~60 000 LLVM instructions in its largest function) | 23.8 s | 15.5 s | 1.4-2.4 |
| (c) the same, 1000 instances | 84.2 s | 56.7 s | 0.9-1.6 |
| (c) the same, 200 instances (below the threshold) | 3.6 s | 3.6 s | 1.4 |
| (c) `--emit=exe` of the 600-instance ladder; its model's eval_nodes | 24.9 s; 19.4 us | 18.0 s; 17.7 us | 1-2 |
| (a) Verilog, 512 instances of a 32-bit LFSR on one clock, outputs into a 512-element wire array, 20 000 cycles: program / `--run` | 11.6 s / 17.1 s | 5.4 s / 10.8 s | 3.5 / 4.5 |
| (a) the same with 64 instances | 0.73 s / 1.37 s | 0.60 s / 1.29 s | 3.5 / 4.5 |

What changed:

* (b) `cfgLanes` (cfg_kernel.cpp): a CFG module without loops in its control-flow graph,
  without flow probes, run-time library, limits, noise, AC sources, absdelay or branch flows
  gets eval_nodes_batch as a loop over the instances that calls the node form compiled for
  one lane of the struct of arrays (`CfgFn(..., lanes)`: element k of instance i at
  k * stride + i, alwaysinline), marked for the loop vectoriser at the target's width. The
  vectoriser if-converts the branches. Math calls carry `vector-function-abi-variant`
  (libmvec's `_ZGV<isa>N<w>v_<f>`) and a masked variant (`vamsc_masked_...`, weak_odr hidden:
  the unmasked one, as the functions have no effect), which a call inside a branch needs.
  `VAMS_NODES_ONE_BY_ONE` is cleared and `VAMS_FLAG_BATCH_OK` set for such a module;
  `--dump=kernel` says "one instance per SIMD lane". LLVM's diagnostics other than errors
  are no longer printed (a forced loop the vectoriser declines would warn on stderr).
* (c) Measured with `VAMSC_LLVM_ARGS=-time-passes` and stack samples: at O2 the SLP vectoriser
  took 68 % of the middle end on a large flattened function (and
  `LLVMPassBuilderOptionsSetSLPVectorization` does not turn it off in LLVM 18's
  `LLVMRunPasses`), the rest is instruction selection (DAG combine), the machine scheduler
  (chain dependencies) and register allocation on one huge function. A unit whose largest
  function has over 40 000 instructions (`kBigFunction`) now gets the O1 pipeline and the
  `less` code generation level. Cutting the straight-line body into blocks did not help
  (SimplifyCFG merges them again) and was removed. Still superlinear (600 -> 1000
  instances: 15.5 s -> 56.7 s): what remains is in LLVM's code generation of one function;
  splitting a flattened module's kernel into several functions is the next step.
* (a) Profile of the program: most time in `Kernel::resolveNet`, which walked every driver of
  a net to find the element's (512 drivers of the wire array for each of 512 updates per
  edge). `Kernel::driversOf` (src/dig/kernel.cpp) indexes the drivers of an object with
  more than 8 by element, built when first needed. Also `--run` (the same kernel).

Not done (with the reason): (a) one compiled body per module shared by its instances, instance
state in contiguous arrays and a batch entry over instances: the profile above put the
time in the kernel's event and net machinery, not in the per-instance code (the process
bodies are compiled already); sharing bodies needs the instance-relative addressing of
storage slots and expression indices in digital_codegen.cpp and was not started. (b) CFG
modules with loops, flow probes or the run-time library keep the one-by-one batch.

Checks of the milestone: `./check.sh --dev` all passed (exe/lib/osdi vs `--run` 141 same, 4
known); `run.py --compare-via --via=exe --filter verilog/`: 1142 pass through `--run` (the
baseline's), 780 run again, 0 differ.

## Changes outside the files of this branch's ownership

| File | Change |
|---|---|
| `src/driver/options.cpp`, `include/vams/backend/codegen.h` | `--testbench-device` (`CodegenOptions::testbenchDevice`) |
| `src/hier/testbench_params.cpp` | `addTestbenchOverrides` also for `--testbench-device` |
| `src/driver/compilation.cpp` | `--testbench-device` takes every analog module |
| `CMakeLists.txt`, `build.sh` | `runtime/vams_tb_lib.cpp` in libvamstb; Clang: `-Wno-return-type-c-linkage`; build.sh: headers make objects stale |
| `check.sh` | `VAMS_BUILD_DIR` (another compiler in a build directory of its own); the exe-vs-run step names the libraries |
| `src/mixed/split.cpp` | `digitalOnly`, `digitalHalfDropped`: `--emit=shared` keeps the digital half; `wantsSplit`: `--emit=shared --testbench-device` splits as an executable does |
| `src/driver/compilation.cpp` | `--emit=shared` of a split design: `buildMixedDigitalLibrary` (no analog modules), `addMixedDigital` + `vams_library_mixed` (with) |
| `include/vams/dig/image.h` | `ProgramInfo::elaborationDiags` |
| `CMakeLists.txt` | `VAMS_SANITIZE_LINK` on src/backend/link.cpp in a sanitizer build |
| `src/driver/options.cpp`, `include/vams/backend/codegen.h` | `--small-signal` (`CodegenOptions::smallSignal`) |
| `src/driver/compilation.cpp` | the small-signal kernels for a testbench with an ac analysis |
| `include/vams/backend/llvm_c.h` | LLVM C declarations: call-site attributes, loop metadata, IR iteration, diagnostic handler, weak_odr linkage |
