# The node form, ABI 3 and `--emit=osdi`

Notes for the README (branch `abi-osdi`). Everything here is written so that sections can
be moved into README.md as they are: "Machine code (LLVM)", "Where to change what",
"Tests", "Limits and roadmap".

Contents: [What was added](#what-was-added) ·
[The node form](#the-node-form-abi-3) ·
[OSDI](#osdi-04---emitosdi) ·
[Tests](#tests-what-is-verified-and-how) ·
[Where to change what](#where-to-change-what) ·
[Limits](#limits) ·
[Unconfirmed OSDI facts the code depends on](#unconfirmed-osdi-facts-the-code-depends-on) ·
[After the merge with main: fused tangents, `--fast-math`, the packer](#after-the-merge-with-main-fused-tangents---fast-math-the-packer) ·
[Changes outside the back end](#changes-outside-the-back-end)

## What was added

| | |
|---|---|
| `m_eval_nodes`, `m_eval_nodes_resist`, `m_eval_nodes_batch` | the model in the form a circuit simulator stamps: a residual per node (current, charge) and a sparse Jacobian |
| `vams_model` ABI 3 | the Jacobian pattern with a binding-time flag per entry, node flags, terminal count, parameter types and ranges |
| `--emit=osdi` | an OSDI 0.4 shared library `<name>.osdi`, one descriptor per analog module |
| `vamsc-osdi-host` | a host in C that loads a `.osdi` with `dlopen` and drives it as a simulator does |
| `//@ check: osdi` | test mode: what the host loads from the library against the AMIR interpreter |
| `--dump=kernel` | now ends with the node form: entries and when each is first known |
| `--osdi-calc=flags\|all` | whether an OSDI `eval` looks at the simulator's `CALC_*` flags |
| `--no-node-form` | leave the node kernels out of a library or executable (about half the code to compile) |
| a fix | compile-time values that are not literals (`5.5 % 0.0`, `1.0 / 0.0`) no longer abort code generation |

    vamsc model.va --emit=osdi                 # model.osdi
    vamsc a.va b.va --emit=osdi -o lib.osdi    # every analog module of every input
    build/vamsc-osdi-host model.osdi --describe
    build/vamsc-osdi-host model.osdi a=0.6 c=0 is=2e-14 'inst.$mfactor=2'
    vamsc model.va --emit=exe -o model && ./model a=0.6 c=0 --nodes

## The node form (ABI 3)

Until now a kernel returned one value per *contribution* (`C`), dense `JR`/`JQ` tables
of `num_contribs x num_nets`, and took the time derivative of every `ddt` in (`DDT`) and
gave the quantity under it out (`Q`). That form stays (`eval`, `eval_batch`; nothing
about it changed). A simulator needs something else: per *node*, and sparse.

    void (*eval_nodes)(const double* V, const double* P, const double* cache, double temperature, double abstime,
                       double* RES, double* CHG, double* JR, double* JQ);
    void (*eval_nodes_resist)(V, P, cache, temperature, abstime, double* RES, double* JR);
    void (*eval_nodes_batch)(uint64_t n, uint64_t stride, V, P, cache, temperature, abstime, RES, CHG, JR, JQ);

* A node is a net. The first `num_terminals` nets are the ports, in port-list order
  (`node_flags[i] & VAMS_NODE_TERMINAL`).
* `RES[node]`: the current that flows out of the node into the device. `I(p, n) <+ i`
  adds `+i` to `RES[p]` and `-i` to `RES[n]`; ground has no row.
* `CHG[node]`: the charge behind the node's `ddt` terms, same signs. The simulator
  differentiates: the current out of node k is `RES[k] + d/dt CHG[k]`. No `DDT` goes in.
* `jac_entries[k] = {row, col, flags}`: the `(row, col)` pairs that can be non-zero,
  sorted by row, then column, each listed once. `JR[k] = d RES[row] / d V[col]`,
  `JQ[k] = d CHG[row] / d V[col]`.
* `JR[k]` is written only when the entry has `VAMS_JAC_RESIST`, `JQ[k]` only when it has
  `VAMS_JAC_REACT`. The other elements are never touched.
* Each part carries its binding time: `VAMS_JAC_RESIST_TIME(flags)` and
  `VAMS_JAC_REACT_TIME(flags)` are `VAMS_TIME_CONST`, `_PARAM`, `_TEMP` or `_BIAS`. A part
  that is not `_BIAS` has the same value at every operating point. `node_form_flags`
  says when that holds for all of them (`VAMS_NODES_CONST_RESIST`, `_REACT`): the device
  is a linear conductance or capacitance matrix.
* `eval_nodes_resist` evaluates the resistive slice: only the instructions that `RES`
  and `JR` depend on (a reachability pass from those roots; `ddt` reads as zero, so its
  operand is not needed). It is what a DC iteration asks for.
* `eval_nodes_batch` is the struct-of-arrays form, one instance per SIMD lane, with the
  rules of `eval_batch`.
* `param_info[i]`: `VAMS_PARAM_INTEGER`, and the declared range (`lo`, `hi`, inclusive
  bits). `P` still holds every parameter as a double.

How it is generated. The node kernels are the same instruction stream as `eval`, emitted
by the same `KernelFn` with three differences: `ddt` reads as zero; a flow contribution
is added to the rows of its two nets with opposite signs; a Jacobian instruction is
added to the entries `(pos, col)` and `(neg, col)`. The charge of a contribution is found
by walking its value: `value = R + d/dt(Q)`.

| Value | Its charge Q |
|---|---|
| `ddt(x)`, x free of `ddt` | `x` |
| `u + v`, `u - v`, `-u` | the same combination of the charges |
| `u * k`, `k * u`, `u / k` with k not depending on the bias | `Q(u) * k`, `Q(u) / k` (the factor moves under the derivative) |
| `c ? u : v` with c free of `ddt` (what if-conversion makes of a conditional contribution) | `c ? Q(u) : Q(v)`: the charge of the branch taken |
| anything else that reads a `ddt`-dependent value | none: not linear |

**What has no node form.** `planNodeForm` (`src/ir/codegen_prep.cpp`) classifies every
value as free of `ddt`, linear in it, or not. A module is refused when

* a flow contribution's value is not linear (`ddt(q) * V(a)`, `tanh(ddt(q))`,
  `ddt(ddt(q))`, `ddt(q) / V(a)`): the operator needs an unknown and a row of its own;
* it has a potential contribution (`V(a, b) <+ ...`): that needs a branch-current unknown.

Refused means: `eval_nodes` is null, `node_form_missing` holds the reason, `--dump=kernel`
prints `node form: none (...)`, and `./model --nodes` exits with status 4. `eval` and
`eval_batch` are generated as before, so `--emit=exe|lib|shared` still work for such a
module. `--emit=osdi` reports `VA0902` and writes nothing. Nothing is approximated.

`--dump=kernel` for an RC ladder (`tests/backend/node_form_ladder.va`):

    node form: 10 Jacobian entries (10 resistive, none depends on the bias, 2 reactive, none depends on the bias)
      current into: a b n1 n2
      charge into: n1 n2
      (a, a)  resist:param
      (a, n1)  resist:param
      ...
      (n1, n1)  resist:param  react:param

**Cost.** A module with a node form now gets six analog kernels instead of three
(`setup`, `eval`, `eval_batch`, `eval_nodes`, `eval_nodes_resist`, `eval_nodes_batch`), and
LLVM's time is the compile time (README, "Performance"). Measured as CPU time on 150
diode-like modules, one thread (the machine was shared and busy, so wall-clock numbers of
`vamsc-bench` taken at the same time are not comparable with the README's):

| `--emit=lib` | with the node form | `--no-node-form` |
|---|---|---|
| `-O0` | 0.46 s | 0.28 s |
| `-O2` | 2.94 s | 1.55 s |
| library size | 944 kB | 492 kB |

`--emit=osdi -O2` of the same file took 2.25 s (it has `setup`, `eval_nodes` and
`eval_nodes_resist` only). `--no-node-form` gives the previous compile time back; the
descriptor then has null node kernels and says why. The run-time speed of the node
kernels was not measured.

The executable runtime: `./model a=1 b=0 --nodes` prints the node form (`--raw` for
tests), checks `eval_nodes_resist` against `eval_nodes`, checks that no element outside
the pattern was written, and with `--batch N` checks every instance of `eval_nodes_batch`
against `eval_nodes`.

## OSDI 0.4 (`--emit=osdi`)

### Layers

    runtime/osdi_0_4.h     the OSDI structs and constants (from the research report; see "Unconfirmed")
    runtime/vams_osdi.h    how a vamsc model is laid out behind OSDI: the two blobs, parameter ids
    runtime/vams_osdi.c    the OSDI callbacks, written once in C  ->  libvamsosdi.a
    src/backend/osdi.cpp   per module: the OSDI tables and one small function per callback;
                           per library: the exported symbols
    src/backend/link.cpp   links the objects with libvamsosdi.a into <name>.osdi

An OSDI callback gets no handle that says which descriptor it belongs to. So for every
module the back end emits `<m>_osdi_<callback>`, which passes that module's
`vams_osdi_module` (its `vams_model` and its blob layout) to `vams_osdi_<callback>` in
the C runtime. The kernels the runtime calls (`setup`, `eval_nodes`,
`eval_nodes_resist`) are the ones of every other vamsc library. `eval`, `eval_batch` and
`eval_nodes_batch` are not emitted into an OSDI library.

The blob offsets come from one function, `vams_osdi_layout_of` (`runtime/vams_osdi.h`),
that both the emitter and the runtime include; the descriptor and the callbacks cannot
disagree. The emitter also asks LLVM for the size of the descriptor it built and for the
offset of `access`, and refuses to write a library if they are not the C ones.

### What a library exports

Exactly the six OSDI symbols; everything vamsc adds has hidden visibility.

| Symbol | Value |
|---|---|
| `OSDI_VERSION_MAJOR`, `OSDI_VERSION_MINOR` | 0, 4 |
| `OSDI_NUM_DESCRIPTORS` | the number of analog modules (VerA: always 1; vamsc: all of them) |
| `OSDI_DESCRIPTOR_SIZE` | 360 |
| `OSDI_DESCRIPTORS` | the array of descriptors |
| `osdi_log` | a pointer the simulator sets; NULL until then, and tolerated as NULL |

### The descriptor

| Member | Content |
|---|---|
| nodes | the module's nets in net order: terminals first, then internal nets. Units "V", residual units "A", `is_flow` false. `react_residual_off` and `react_limit_rhs_off` are `UINT32_MAX` for a node no charge reaches |
| Jacobian entries | the node form's entries. `flags` = `JACOBIAN_ENTRY_RESIST` (4) and/or `JACOBIAN_ENTRY_REACT` (8); `react_ptr_off` is `UINT32_MAX` without a reactive part |
| parameters | as VerA numbers them, n = the module's parameter count: ids `0..n-1` every parameter as an instance parameter, id `n` `$mfactor` (description "multiplicity"), ids `n+1..2n` every parameter as a model parameter. `num_params = 2n + 1`, `num_instance_params = n + 1`. Real or integer (`int32_t` slot) |
| `num_collapsible`, `num_noise_src`, `num_states`, `num_opvars` | 0 |
| `bound_step_offset` | `UINT32_MAX` |
| 0.4 members from `num_inputs` on | 0 / NULL, as VerA |

### The callbacks

| Callback | Behaviour |
|---|---|
| `access` | the 8-byte slot of parameter `id`: the instance's with `ACCESS_FLAG_INSTANCE` (and always for `$mfactor`), otherwise the model's. `ACCESS_FLAG_SET` marks it given. NULL past the table or without the blob it needs |
| `setup_model` | `*res = {0, 0, NULL}`; card = defaults overlaid with given slots; defaults written back into slots not given; range check |
| `setup_instance` | `*res` as above; more connected terminals than the device has is fatal; row = card overlaid with given instance slots, written back; range check; `$mfactor` defaults to 1; runs the generated `setup(P, temperature, cache)`; zeroes what `eval` stores. Can be called again |
| `eval` | reads `prev_solve[node_mapping[i]]`, runs a node kernel, scales by `$mfactor`, keeps residuals, charges and Jacobian values in the instance, returns 0; `EVAL_RET_FLAG_FATAL` for an instance that was not set up |
| `load_residual_resist`, `_react` | `dst[node_mapping[i]] += I_i`, `+= Q_i` |
| `load_limit_rhs_resist`, `_react` | subtract the limit right-hand sides, which are zero (no `$limit` yet) |
| `load_spice_rhs_dc`, `_tran` | add `J x - I(x)` (plus `alpha Jq x`) per node, with the x that `eval` used |
| `load_jacobian_resist`, `_react(alpha)`, `_tran(alpha)` | `*jac_ptr[k] += dI/dV`; `*react_ptr[k] += alpha dQ/dV`; `*jac_ptr[k] += dI/dV + alpha dQ/dV`. NULL pointers are skipped |
| `given_flag_model`, `given_flag_instance` | 1 for a model-side (instance-side) id that was set, else 0 |
| `write_jacobian_array_resist`, `_react` | the values of the entries that have the part, in entry order |
| `load_noise` | writes nothing (no noise sources) |

**A parameter outside its range** is reported through `OsdiInitInfo` in both ways the
report describes: as VerA does (a line through `osdi_log` at `LOG_LVL_FATAL` and
`EVAL_RET_FLAG_FATAL` in `flags`), and as an `OsdiInitError`
`{INIT_ERR_OUT_OF_BOUNDS, parameter id}` in `errors` (model-side id from `setup_model`,
instance-side id from `setup_instance`). `errors` is allocated with `malloc`; that the
simulator frees it is an unconfirmed convention (below). An instance whose setup failed
is refused by `eval`.

**`CALC_*` flags.** If the simulator asks for nothing reactive (none of
`CALC_REACT_RESIDUAL`, `CALC_REACT_JACOBIAN`, `CALC_REACT_LIM_RHS`), `eval` runs
`eval_nodes_resist`; the stored charges and dQ/dV then keep the values of the last
evaluation that computed them. Otherwise it runs `eval_nodes`. A call with no `CALC_*`
flag at all computes everything, because VerA's own hosts call `eval` with `flags = 0`.
Within the resistive or reactive part, residual and Jacobian are computed together.
VerA itself ignores the flags; `--osdi-calc=all` builds a library that does the same.

**Refused for `--emit=osdi`** (`VA0902`, nothing is written): a module without a node
form (above); a module with digital processes; a net without an analog discipline; a
parameter that is neither real nor integer. `--freeze-params` with `--emit=osdi` is a
usage error (exit 2): an OSDI model takes its parameters from the netlist.

## Tests: what is verified and how

`./check.sh` on the branch after merging `main`: 111 unit tests, 181 data-driven tests,
fuzz smoke, benchmark: all pass. Of these the branch added 2 unit tests and 33
data-driven tests (30 before the merge, when it stood at 84 and 139 from 82 and 109; 3 after).

| Test | What it shows |
|---|---|
| `check: backend`, all 19 existing revisions and the new ones (`run_options.va` gained `nonodes`) | besides the old comparison, `./model --raw --nodes` and `--nodes --batch 37` are compared with the interpreter: current and charge per node, dI/dV and dQ/dV per entry, and that no non-zero element is missing from the pattern. For a module without a node form the program must exit with 4 |
| `tests/backend/node_form_charge.va` | every linear use of `ddt` (term, negated, subtracted, scaled, divided, under a bias condition through a variable, under a parameter condition), both sides |
| `tests/backend/node_form_ladder.va`, `node_form_refused.va` | goldens of the pattern (tridiagonal, all setup-time) and of the two refusals |
| `tests/backend/osdi_resistor.va` (6 revisions) | OSDI against the interpreter; `$mfactor`; instance overrides model; `--osdi-calc=all`; golden of the descriptor; a transcript with hand-checkable numbers |
| `tests/backend/osdi_diode.va` (5) | internal node, junction charge, another temperature; the transcript reproduces the operating point documented for VerA's example diode: residuals {3.6720e-4, -3.6712e-4, -7.6340e-8} A, dI(ai)/dV(ai) = 1.1419e-1 S |
| `tests/backend/osdi_three_terminal.va` (5) | three terminals, three regions of operation, a conditional charge, an integer parameter |
| `tests/backend/osdi_param_range.va` (5) | out-of-range model, instance and integer parameters: goldens of what setup reports; in-range values against the interpreter |
| `tests/backend/osdi_refused_ddt.va`, `osdi_refused_potential.va` | `VA0902` for `--emit=osdi` |
| `tests/backend/const_div_zero.va` (2) | the code-generation abort; NaN and infinite outputs equal the interpreter's |
| `unittests/test_backend.cpp` | `static_assert`s: `sizeof(OsdiDescriptor) == 360`, every member offset, the other struct sizes, the confirmed flag values. The node form through the ABI of a shared library. A two-module `.osdi` loaded in process: the six symbols and nothing else, the parameter id scheme, `access`, given flags, defaults written back, the too-many-terminals refusal through `osdi_log`. `planNodeForm` on linear and non-linear `ddt` |

**The reference** for the node form is derived from the interpreter
(`nodeReference` in `tools/vamsc-test/main.cpp`): contributions with every `ddt` at zero
are folded into rows; the charge of a `ddt` site is its operand's value times the factor
with which the contribution depends on that `ddt`, measured by a second evaluation with
that `ddt` at 2^40. A value is compared with a tolerance of 1e-9 relative to the sum of
the magnitudes of the terms that make it up, so a charge of 1e-12 C is really checked
(the old `1e-9 * max(1, ...)` rule would accept any small number; that rule is unchanged
for the old per-contribution comparison, which now also treats NaN and infinities
properly).

**The host** (`tests/host/osdi_host.c`, built as `vamsc-osdi-host` by CMake and
`build.sh`) uses only `runtime/osdi_0_4.h`. It follows the order of a simulator: symbols,
descriptor, blobs, `access`, `setup_model`, `setup_instance`, node mapping (ground is
unknown 0), one matrix slot per entry, `eval`, `load_*` into dense matrices. Then it
checks the interface against itself: the descriptor's rules (every offset inside the
instance, entries name existing nodes, counts agree, instance parameters first),
`load_jacobian_tran` and `load_jacobian_react(alpha)`, a NULL matrix pointer,
`write_jacobian_array_*`, both SPICE right-hand sides, the limit right-hand sides, given
flags, a resistive-only `eval`, an `eval` with `flags = 0`, and the Jacobian against
central differences of the residuals (relative 1e-4). `--describe` prints the tables,
`--raw` the numbers for the test runner.

**The checks were themselves checked once**: with the sign of the charge flipped in the
emitter, the `node_form_charge`, `run_options`, `osdi_resistor`, `osdi_diode` and
`osdi_three_terminal` revisions failed (charges of 1e-12 C against the interpreter), and
so did the host's own finite-difference check.

### Not verified

* **That ngspice (or any simulator) loads these libraries.** ngspice is not installed
  where this was built and there is no OSDI header to compare with. The host shows that
  a library is self-consistent, follows the interface as `runtime/osdi_0_4.h` records it,
  and computes the interpreter's numbers. If the report's transcription of the header is
  wrong somewhere, the host is wrong in the same place.
* The values marked UNCONFIRMED below.
* A transient or AC analysis: no solver was written around the library. The pieces such
  an analysis uses (`load_jacobian_tran`, `load_jacobian_react`, `load_spice_rhs_tran`)
  are checked algebraically against the DC stamps.
* Other toolchains, partly. After the merge with `main` only the CMake build with GCC 13
  and LLVM 18 was run (`./check.sh`). Before the merge, on this branch alone: the
  CMake-free `./build.sh` build from scratch, with its 84 unit tests and 139 suite tests;
  and an AddressSanitizer + UBSan build (`build-sanitize`), whose unit tests and suites
  passed once the host released its own allocations (the leak checker flagged them;
  nothing was found in the compiler or in `vams_osdi.c`). Neither was repeated on the
  merged tree. Clang 18 only parsed the changed files (`-fsyntax-only`, no warnings,
  before the merge); nothing was built against LLVM 20 or on a non-x86 machine.

## Where to change what

* **What a node kernel computes**: `KernelFn` in `src/backend/llvm_codegen.cpp`:
  `contributeToNodes`, `stampJacobian`, `charge` (the rules of the table above) and
  `emitNodeForm` (the stores, and the slice of `eval_nodes_resist`).
* **Which uses of `ddt` are linear**: `planNodeForm` in `src/ir/codegen_prep.cpp`. A new
  rule there needs its counterpart in `KernelFn::charge`; the build does not force that,
  the emitter stops with an internal error if they disagree.
* **A potential contribution in the node form**: `planNodeForm` refuses it. It needs an
  extra unknown (the branch current) with its own row: more nodes than nets in
  `NodeForm`, `is_flow` nodes in `emitOsdiModel`.
* **The ABI**: `runtime/vams_model.h` and `emitDescriptor`; change both and bump
  `VAMS_ABI_VERSION` (also the literal in `emitDescriptor`).
* **An OSDI callback**: a row in `kCallbacks` (`src/backend/osdi.cpp`), a function in
  `runtime/vams_osdi.c`, its prototype in `runtime/vams_osdi.h`, and the member in
  `compileOsdiRegistry`.
* **More per-instance or per-model data**: a field of `vams_osdi_layout` and a line in
  `vams_osdi_layout_of` (`runtime/vams_osdi.h`). The emitter copies the struct as words.
* **An OSDI table** (noise sources, collapsible pairs, op-vars): `emitOsdiModel` for the
  table, `OsdiModel` (`backend/codegen.h`) for the count the registry needs,
  `compileOsdiRegistry` for the descriptor member.
* **An LLVM C function**: also declare it in `include/vams/backend/llvm_c.h`
  (`LLVMSetVisibility`, `LLVMIsNull`, `LLVMABISizeOfType`, `LLVMOffsetOfElement` were added).
* **Shared by the back end's files**: `src/backend/llvm_unit.h` (`Unit`, `finish`).
* **A test**: `//@ check: osdi` with `//@ eval:` (node voltages, model parameters,
  `inst.name=value`, `inst.$mfactor=`, `$temperature=`; plain numbers) and/or `//@ run:`
  (the host's arguments; stdout is compared with `<stem>.osdi.golden`, `//@ exit:` is the
  host's status: 3 = a setup call reported an error).

## Limits

* (Superseded, see "Phase 2" below: potential contributions and non-linear `ddt` now get
  their node form, and an OSDI device, from the CFG kernels.)
* Not in the OSDI library because the front end has no construct for them: `$limit` and
  the SPICE limiting functions (`lim_rhs` is zero, `EVAL_RET_FLAG_LIM` is never returned,
  `INIT_LIM` / `ENABLE_LIM` are ignored), noise, node collapsing, `$simparam` (the
  simulator's parameter list is accepted and not read), op-vars, `$bound_step`, string
  parameters, parameter aliases, descriptions and units of parameters, dependent defaults
  evaluated at run time (a default is the constant sema computed).
* Every node has units "V" and residual units "A", whatever its discipline.
* Setup-time Jacobian entries are flagged but still stored by `eval_nodes` at every call
  (a load from the cache and a store each). Writing them once in `setup` into an array of
  their own is the next step (optimizations report, 2.4).
* The OSDI callbacks are table-driven C loops; VerA unrolls its stamping loops per
  device. Per-device load functions generated as LLVM IR would do the same.
* `JACOBIAN_ENTRY_RESIST_CONST` / `_REACT_CONST` are not set, although the information
  exists, because their values are unconfirmed.
* An OSDI library needs `libvamsosdi.a` at link time (found like `libvamsrt.a`:
  `--runtime-dir`, `$VAMSC_RUNTIME_DIR`, or next to the compiler). Like every vamsc
  shared library on x86-64 glibc it is linked against `libmvec` and `libm`, which the
  simulator's machine must have (`--no-vector-math` drops `libmvec`).
* `vamsc-osdi-host` reads plain numbers (`2000`, not `2k`).
* The fused `eval_nodes` is the only kernel with charges; there is no reactive-only one.
* VerA's own "contract" library has no fixed C ABI (interfaces report, 4.1). Of what
  that report recommends for a `vams_model` v3, this branch has the unknown table with
  terminal marking, the sparse entry lists, per-row residual and charge, and the typed
  parameter table with ranges. Not done: given flags and `$mfactor` outside OSDI, a
  `SimState`, and the optional functions (limit, seed, collapse, state, breakpoints,
  noise, AC, op-vars), each of which needs front-end support first.

## Unconfirmed OSDI facts the code depends on

`runtime/osdi_0_4.h` marks every value the research report could not confirm in VerA's
sources. Those a *generated library* depends on:

| Fact | Where it is used | If it is wrong |
|---|---|---|
| U2: the names behind the flag values 1, 4, 8, 64, 128 (`CALC_RESIST_RESIDUAL`, `CALC_RESIST_JACOBIAN`, `CALC_REACT_JACOBIAN`, `CALC_RESIST_LIM_RHS`, `CALC_REACT_LIM_RHS`); `CALC_REACT_RESIDUAL = 2` is confirmed | `vams_osdi_eval`: which requests need the reactive part | `eval` could skip the charges when they are wanted. `--osdi-calc=all` removes the dependency |
| U1: `PARA_KIND_MODEL = 0` (a model parameter has no kind bit) | the parameter table | the simulator would misread which records are model parameters |
| U1: `INIT_ERR_OUT_OF_BOUNDS = 1`, and `OsdiInitError`'s second member being the parameter id | `out_of_range` in `vams_osdi.c` | the simulator would print a wrong reason; the fatal flag and the log line do not depend on it |
| U5: the simulator frees `OsdiInitInfo.errors` with `free` | the same | a small leak per failed setup, or, if a simulator does not expect `errors` to be set, nothing |
| U5: ngspice's behaviour in general: flag combinations per analysis, the reactive pointer being the imaginary matrix slot, when `setup_instance` is repeated | `vams_osdi.c` as a whole | unknown until run |
| U6: the members from `num_inputs` on may be 0 / NULL | `compileOsdiRegistry` | a simulator that calls one of them would crash; VerA makes the same choice |
| U4: OSDI 0.4 defines no further library-level symbol that a host requires | the registry | the library would fail to load |
| U8: that a library built to this description loads and simulates in ngspice | everything | |

Used only by the host and the tests, not by libraries: `PARA_TY_MASK`, `PARA_KIND_MASK`,
`ANALYSIS_DC`, `ANALYSIS_STATIC` (their values are confirmed, the names are not).
Defined and not used anywhere: `ACCESS_FLAG_READ`, `JACOBIAN_ENTRY_*_CONST`,
`CALC_NOISE`, `CALC_OP`, `ANALYSIS_IC`, `ANALYSIS_NODESET`, `EVAL_RET_FLAG_FINISH`,
`EVAL_RET_FLAG_STOP`, `LOG_LVL_DEBUG/DISPLAY/INFO/MASK`, `LOG_FMT_ERR`, `PARA_KIND_OPVAR`,
`OsdiNatureRef`, `OsdiAbsDelayInfo`, and the limit-function table (U3), which is not
declared at all.

## The code-generation abort on constant expressions

`AmirBuilder::value` deliberately does not fold a division or a remainder by a constant
zero. Such an instruction, and anything computed from it, has binding time Const but is
not a literal, so neither `setup` (Param and Temp values) nor `eval` (Bias values)
scheduled it, and the first use stopped with "an AMIR value is used before it was
emitted". `KernelFn::num` now emits such a value where it is first needed, in every
kernel; its operands are compile-time values too, and LLVM folds the result with IEEE
semantics. `tests/backend/const_div_zero.va` covers it guarded and taken. To make
"equal to the interpreter, NaN and infinity included" checkable, the comparisons in the
test runner and in the runtime's `--batch` check now treat NaN as equal to NaN and an
infinity as equal only to itself (before, a NaN on either side passed the runner's
comparison and failed the runtime's).

## After the merge with main: fused tangents, `--fast-math`, the packer

`main` (0863f80: the exact simplifier and tangent flag of the optimizer branch, the
restructured parser) was merged into this branch. Three things it asked of the back end.

### Derivative arithmetic may be contracted, model arithmetic may not

Instructions created by the autodiff pass carry `ir::kTangent`. `runIfConvert` now keeps
the flag (it re-emits every instruction through its own builder and used to drop it),
`reciprocalDivisors` keeps it on the multiply it creates, and `Unit::fp`
(`src/backend/llvm_unit.h`) gives a flagged `fadd`, `fsub`, `fmul` or `fneg` LLVM's
`contract` flag, in every kernel; a pack gets it only if every lane is flagged. LLVM
fuses a multiply with the add it feeds only when both carry the flag, so nothing the
model itself defines is fused. Contributions, node residuals, charges and the sums
that fold Jacobian instructions into entries are emitted without the flag.

    %17 = fmul double %16, %14              ; g * v          (the model's)
    %19 = fadd contract double %17, %17     ; a tangent
    %22 = fmul contract double %21, %14

On `x86-64-v3` and up the object code then has `vfmadd` / `vfmsub` / `vfnmsub`
instructions (25 across the kernels of the model in `tests/backend/llvm_tangent_fma.va`,
which pins the flags with FileCheck). `--fast-math` is unchanged: all flags on everything.

**Does the tolerance of the tests still hold?** Yes. Every `check: backend` and
`check: osdi` test passes unchanged on this machine, whose CPU has FMA, so the kernels
they run are the fused ones. Measured directly, executable against `vamsc --eval`, one
operating point each, with and without `--pack`:

| Model | residuals: differing bits | Jacobian entries: differing | largest difference |
|---|---|---|---|
| `llvm_tangent_fma.va` | 0 of 1 | 2 of 2 | 1 ulp (1.4e-16 relative) |
| `run_options.va` | 0 of 4 | 2 of 11 | 2 ulp (2.5e-16) |
| `osdi_diode.va`, `kernel_plan.va`, a model with three `pow` | 0 of 7 | 0 of 14 | |

Residuals are bit-identical to the interpreter; a fused Jacobian entry differs in the
last one or two bits, against a test tolerance of 1e-9.

### `--fast-math` is also the simplifier's permission

`prepareKernel` sets `PassContext::fp = FpModel::Fast` under `--fast-math`, so the
simplification the back end runs after if-conversion may fold `x * 0` to `0` and `x + 0`
to `x` without a proof (and `runIfConvert`'s own builder and `reciprocalDivisors` use the
same model). The front-end passes still run exact: the driver's pass manager was not
touched, so `--dump=amir --fast-math` shows the exact IR and `--dump=kernel --fast-math`
the folded kernel. `tests/backend/fast_math_folds.va` pins both: `tanh(v) * 0.0` and its
tangents stay in the `exact` kernel (20 instructions) and are gone in the `fast` one (9).

### The packer's cost model

The optimizer branch measured the default scalar kernel slower than `--pack=off` on a
model with guarded power slopes. The cause is in the cost model, not in the slopes:
in default mode the packer chose, across the analog sources under `tests/backend`,
`tests/diff`, `tests/autodiff` and `tests/amir` (each compiled once, default options),
exactly three kinds of pack: 24 two-lane `div`, 2 four-lane `div`, 7 two-lane `pow`. A `div` pack was
kept whenever `8 * (lanes - 1) > inserts + lanes / 2`, that is almost always. But
inside one instance the kernel is a chain of dependent steps, not a throughput-bound
loop. Two scalar divides in different chains overlap in the CPU; packed, each waits for
the other's operands (levels are operand depth, not time), and the inserts and extracts
lengthen both chains.

The change (`planPacks`, `src/ir/codegen_prep.cpp`): a shuffle, an insert and an extract
each cost two adds (`kMoveCost`), and every lane of a pack is assumed to be extracted
again, because its users are on higher levels and not planned yet:

    keep = scalarCost * (lanes - 1) > kMoveCost * inserts + kMoveCost * lanes

With it the default mode keeps the 7 `pow` packs (a libmvec call for two) and none of
the 26 `div` packs; a `div` pack still forms when its operands are already vectors.
`--pack=all` is unchanged. Scalar `eval`, `./model --bench 3000000`, nanoseconds per
instance, old and new cost model built from the same tree, best of 8 and best of 10
alternating runs, machine quiet (load average 0.4 to 1.5):

| Model | packs before | now | old cost model | new | |
|---|---|---|---|---|---|
| `osdi_diode.va` (series resistance, charge) | 2 x `div`, twice | none | 26.0, 25.2 | 13.2, 10.5 | about 2x faster |
| `kernel_plan.va` (`tri`) | 2 x `div` | none | 21.9, 21.1 | 17.3, 16.4 | 21 % faster |
| `node_form_ladder.va` | 2 x `div` | none | 15.2, 15.0 | 13.5, 14.5 | 4 to 11 % faster |
| `run_options.va` (`mix`) | 2 x `div`, twice | none | 58.5, 55.2 | 55.7, 57.1 | within noise |
| three `pow` with parameter exponents | 2 x `pow`, 2 x `div` | 2 x `pow` | 39.8, 36.6 | 38.7, 37.2 | within noise |

(An earlier run on the last model with only the `div` pack removed read 41.4 against
37.2; the two later pairs do not confirm a gain there.) Nothing got slower beyond the
3 % that two runs of the same binary differ by. Not done: making comparisons and
`select` packable so that guarded slopes pack with their powers, and a second planning
pass that knows a pack's real users instead of assuming extracts. The batch kernels do
not use the packer and are unaffected.

Goldens re-blessed after the merge, each diff read: `kernel_plan.{profitable,all}`
(main's version plus this branch's node-form section; then `profitable` lost its `div`
pack), `node_form_ladder` and `node_form_refused` (the optimizer's `x * -1 -> neg x` and
renumbering; `node_form_ladder` then lost its `div` pack).

## Phase 2, step 0: the node form is the form

Decided by the coordinator after the first hand-over: the node form is what VerA's
contract, OSDI and the testbench runner consume, so it is what a library has.

* Always emitted for an analog module: `setup`, `eval_nodes`, `eval_nodes_resist`,
  `eval_nodes_batch` (the last one not in an OSDI library).
* `--branch-form` adds `eval` and `eval_batch`, the per-contribution kernels (`C[]`, dense
  `JR`/`JQ`, `DDT` in, `Q` out). They are kept for the tests that compare
  per-contribution values with the interpreter's trace. A module that has no node form
  yet (a potential contribution, a `ddt` that is not linear) still gets them without the
  flag, so that it has kernels at all; that exception goes away with branch-flow
  unknowns. `--no-node-form` is gone.
* `runtime/vams_main.c`: evaluating, `--batch N` and `--bench N` use the node kernels;
  `--branch` selects the branch form (exit status 4 if the program has none), `--ddt X`
  belongs to it. `--nodes` insists on the node form (exit 4 if the model has none).
* `check: backend` builds its executable with `--branch-form` and compares both forms
  with the interpreter, scalar and batch; `tests/backend/node_form_run.va` pins what a
  default build prints. The LLVM IR tests name the node kernels.

Measured (CPU time of `vamsc many.va --emit=lib -j 1`, 150 diode-like modules, best of
3; the machine's load average was about 2.5 on 2 cores):

| | node form only (default now) | `--branch-form` (the previous default: all six kernels) |
|---|---|---|
| `-O0` | 0.32 s | 0.42 s |
| `-O2` | 1.55 s | 2.50 s |
| library size | 624 kB | 936 kB |

The diode kernels (one `exp`, a conditional, a charge; 256 instances; `./model --bench
3000000`, one executable built with `--branch-form`, both forms alternating, best of 10,
same load), nanoseconds per instance:

| | scalar | batch, 8 lanes |
|---|---|---|
| branch form (`eval`, `eval_batch`) | 7.90 | 1.60 |
| node form (`eval_nodes`, `eval_nodes_batch`) | 8.77 | 1.73 |

The node kernels measured about 10 % slower than the branch ones on this model (they
fold two Jacobian instructions into four entries and write twelve values instead of
eleven); with this load that is at the edge of what the measurement resolves. `./check.sh`
after the change: 141 unit tests, 215 data-driven tests, all pass.

## Changes outside the back end

* `include/vams/driver/compilation.h`: one member, `Compilation::osdiModels` (what the
  OSDI registry needs per module, carried from code generation to the link step).
* `tools/vamsc-test/main.cpp`: `check: osdi`, the node-form comparison in
  `check: backend`, NaN-aware comparison.
* `src/driver/options.cpp`: `--osdi-calc`, `--no-node-form`.
* `CMakeLists.txt`, `build.sh`: `libvamsosdi.a`, `vamsc-osdi-host`, and the host's path
  for `vamsc-test` (`VAMS_OSDI_HOST`; `$VAMSC_OSDI_HOST` overrides it).

README.md was not edited. It needs: the new rows in the symbol table of "Machine code",
`--emit=osdi`, `--osdi-calc` and `--no-node-form` in "Compiler features", the back-end
compile times in "Performance" measured again on a quiet machine, `check: osdi` in the test table
(also `tests/README.md`), the test counts, and in "Limits and roadmap" the removal of
"It is not OSDI, and it does not yet export the Jacobian's sparsity pattern".

## Phase 2: kernels from the control-flow graph, the run-time library, executables that run their testbench

Goal: everything the reference interpreter (`AmirMachine`) runs compiles to machine code
with the same results. State after this phase: of the 673 run fixtures the interpreter
passes (baseline 0da6bdd), the compiled kernels agree with the interpreter on 643
(`tools/conformance/kernels.py --systasks`, below); the rest are listed at the end.

### Two families of kernels

| | planned kernels (`llvm_codegen.cpp`) | CFG kernels (`cfg_kernel.cpp`) |
|---|---|---|
| input | the module if-converted to one block, derivatives from the autodiff pass | the module as lowered: its control-flow graph |
| what | `setup` (cached parameter values), node form, on request the branch form | node form, point form |
| ops | arithmetic, `call`, `ddt` linear in flow contributions | every op of `amir_ops.def`: `flow`, `flow_probe`, `calln`, `callop`, `load`, `store`, `arg`, `systask`, loops |
| derivatives | autodiff (`jac_*` instructions) | forward mode in the emitter, one tangent per unknown a value can depend on |
| batch | one SIMD lane per instance | one instance after the other (`VAMS_NODES_ONE_BY_ONE`) |

A module gets the planned node form when the plan has one (no gap op, one block, `ddt`
linear, no branch flows), otherwise the CFG one. `--dump=kernel` says which, and for a
CFG module prints its node table and "batch: one instance after the other".

**Dependence analysis** (`CfgDeps`): for every value the set of unknowns it can depend
on, a fixpoint over the CFG (phis of loops, memory variables: what any store writes,
probes: what any contribution to the branch adds). It gives the sparse tangents and the
Jacobian pattern of the node form.

**The node form of a CFG module.** Nodes: the nets, then one per branch flow
(`AmirModule::flows`: potential contributions and probe-only branches), then one
*implicit* unknown `ddt<k>` per `ddt` state, the time derivative itself, with the row
`d/dt(x_k) - ddt<k> = 0` (`RES = -ddt<k>`, `CHG = x_k`). Every `ddt` reads its unknown,
so nothing else in the module is reactive; a non-linear `ddt` is no special case. Flow
rows are the interpreter's branch equations (`V(p) - V(n) - v`, `I - i`, `V(p) - V(n)`).
Folding a linear `ddt` into a node charge instead of an extra unknown (as the planned
kernels do) is not done here yet.

**The point form** (`eval_point`): the interpreter's evaluation, for a runner that
integrates itself: unknowns nets + flows, `ddt` as backward Euler against the accepted
point (`dt`, 0 = static), dense residual and Jacobian. Same operations in the same order
as `AmirMachine`, so the results are the same doubles (checked bit for bit). Generated for
executables and with `--point-kernel`.

**Flow probes**: the kernel runs the body again until a pass reproduces the probed sums
(at most 8, else `VAMS_STATUS_UNSETTLED`), as the interpreter does; it starts from zero
where the interpreter starts from its previous evaluation (same result once settled).

**State**: the instance keeps an array of doubles, read as `prev` (accepted) and written
as `next`; accepting copies next to prev. Cells: the memory variables (both forms), then
for the point form each `ddt`'s accepted quantity and an "accepted once" flag.
`state_init` holds the memory variables' initial values (`MemoryVar::init`).

### ABI 4 (`runtime/vams_model.h`)

* node kernels return a status (`VAMS_STATUS_INDEX`, `VAMS_STATUS_UNSETTLED`) and end with
  `const double* prev, double* next, vams_env* env`; planned kernels ignore the three;
* `num_nodes`, `node_names`, `num_flows`, `flows`, `num_implicit`, `num_state`,
  `state_init`, node flags `VAMS_NODE_FLOW`, `VAMS_NODE_IMPLICIT`, `VAMS_NODES_ONE_BY_ONE`;
* `eval_point`, `point_num_state`, `point_form_missing`;
* `vams_env`: what a kernel that calls the run-time library needs (`VAMS_FLAG_NEEDS_ENV`):
  the `vams_step`, the `vams_ctx`, `op_acc`/`op_next` (`num_op_sites` states), given
  flags, port mask; out: `retry_at`, `breakpoint`;
* `vams_testbench` / `vams_top_testbench` (executables, below);
* `eval`/`eval_batch` (branch form) only with `--branch-form`; `setup` is null for a CFG
  module.

### Calls into `vamssim` (P2)

Generated code calls the C functions of `runtime/vams_sim.h` by the names
`ir/runtime_calls.h` gives (`runtimeOp`, `runtimeFn`, `runtimeTask`), exactly where the
interpreter does; no operator is re-implemented. Per call site:

| op | the call | derivative |
|---|---|---|
| `callop` operator/event | `vams_op_X(step, &op_acc[s], &op_next[s], args, n, partials)`; arguments a stack array of doubles (omitted or string: NaN); after it `flags` -> `env.retry_at` / `env.breakpoint` (earliest) | sum of `partials[k] * d(arg k)`, a zero partial skipped (the interpreter's accumulation) |
| `initial_step`, `final_step`, `analysis` | `vams_op_initial_step` etc. with a `vams_str` array | none |
| `ddx(e, V(n))` | the tangent of `e` along unknown n (a constant) | none |
| `callop` Impure, `$simparam` | `vams_sys_X(ctx, cells, n)` with `vams_arg` cells (`argOf`'s rules); string results are `vams_str` values | none |
| `systask` | `vams_sys_display` etc. `(ctx, what, cells, n)` | |
| `$param_given`, `$port_connected` | `env.param_given[i]` / `env.port_connected[i]` (null: none given / all connected) | |

At the start of every pass the kernel copies each site's accepted state to its next one
(`vams_op_state_copy`, flags 0) and calls `vams_ctx_begin`; at the end `vams_ctx_end`.
The caller accepts with `vams_op_state_copy(acc, next)` per site and `vams_ctx_accept`.
Offsets into `vams_op_state`, `vams_arg` and `vams_env` are taken with `offsetof` from the
headers when the emitter is compiled. Strings are `(pointer, length)` values: constants,
results of the library, chosen by `select`/`phi`, compared with `memcmp`.

Executables and shared libraries link `libvamssim.a` (only the members referred to) and
`libstdc++` (as needed). An OSDI library does not take a module that needs the
environment yet (VA0902): OSDI has no place for the operator states and the context.

### `--emit=exe` runs the testbench (P3)

A source with `//!` lines whose testbench module is the executable's top builds a program
that runs that testbench: `./model [--param NAME=VALUE]...` prints what `vamsc --run`
prints (stdout, then stderr; same exit status). The registry embeds `vams_top_testbench`:
the source text (parsed at start-up by vamssim's `parseTestbench`, so a parse error reads
as it does under `--run`), the input name, the title, the unknowns' `abstol` (from
`AmirDevice`), what the compiler printed (its warnings, printed after the transcript as
`vamsc --run` prints them), and "unsupported" for a module hierarchy.
`runtime/vams_tb.cpp` (`libvamstb.a`) is a `Device` over `eval_point` plus `vams_env`,
driven by vamssim's `runDevice`, the runner `vamsc --run` uses. Other arguments (a point,
`--nodes`, ...) give the old behaviour of `vams_main.c`.

Cards: the compiler binds, with the interpreter's device (`AmirDevice::bind`, which
evaluates dependent defaults), every card the runner will ask for without `--param`
(`//! param`, then each combination of `//! psweep`, at most 256) and embeds them; the
program uses a card whose settings are exactly those. Without `--top`, the testbench's module (the last elaborated
root, as for `--run`) is the executable's top. An executable is also built for an
analog block without contributions that prints or opens files (its testbench runs it).
Output: stdout then stderr through stdio as `vamsc` writes them, so a merged stream
interleaves the same way.

Not like `--run`: with `--param` (a card the compiler did not see), a parameter default
that depends on another parameter keeps the value it has on the default card (see "Needs
from the front end"); an index outside an array fails with "an
array index is outside its variable" instead of naming the index and the array; string
parameters are not supported (VA0902).

### Tests

| | |
|---|---|
| `check: backend` | additionally, in process (`kernelVsMachine`, `tools/vamsc-test`): a shared library with `eval_point` is loaded and both forms of every module are driven next to `AmirMachine` through a static point, two transient iterates, a second step and a static point again, with accept between. `eval_point`: every element the same double (NaN in the interpreter and a number in the kernel is counted, see below), what it printed, retry and breakpoint. `eval_nodes`: the implicit unknowns solved and eliminated (`y* = (CHG - CHG_acc)/dt`, `J = A_xx - A_xy A_yy^-1 A_yx`, `A = JR + JQ/dt`), tolerance 1e-9 of the terms. A source with `//!` lines: its executable against `vamsc --run`, byte for byte |
| `vamsc-test --kernel-vs-machine [vamsc options] file` | the same for any file; one line `same ... / gap ... / DIFF ...` |
| `tools/conformance/kernels.py` | that over every run fixture a `run.py --tsv` says the interpreter passes; `--systasks` also compiles and compares the system tasks |
| `run.py --via=exe` | the conformance run through `--emit=exe` and the program it builds |
| `tests/backend/point_{flows,memory,probe,calln}.va`, `cfg_operators.va` | branch flows and switch branches, memory with derivatives, probes read before the contributions, MathN built-ins inside and outside their domains, idt/cross/transition/initial_step/analysis/$strobe with a testbench |
| `osdi_branch_flows.va`, `osdi_nonlinear_ddt.va` | flow nodes (`is_flow`), implicit nodes, states through `prev_state`/`next_state`: what the OSDI host loads against `eval_nodes` of a shared library |

**Values whose definition does not dominate a use.** Lowering can produce them (the
operands of a short-circuit `&&`, found by `run.py`'s `--emit=lib` step as VA0903 on
`short_circuit_*.va`; `--verify-each` rejects that AMIR, VA0901). The interpreter reads
what the last execution left (zero at the start of a pass); the CFG kernels do the same
for exactly those values (`computeSpills`: a stack slot written at the definition, read at
each use, zeroed at the start of each pass).

**Interpreter vs. kernel, three known differences** (both in `AmirMachine`, not changed here):
1. *NaN in unrelated columns*: the interpreter carries a tangent for every unknown and
   multiplies a slope by each, so a NaN or infinite slope (`asin(1.6)`, `sqrt` at 0) times
   a zero tangent puts NaN into columns the value does not depend on, and into every sum
   they reach. The kernels carry only possible dependences.
2. *Tangents that accumulate in loops* (a bug): `case AOp::Potential` adds `+1`/`-1` to
   the instruction's tangent (`+=`) and nothing clears it between executions, so a
   potential read in a loop body three times has tangent 1, 2, 3: `for_loop.va` prints
   `d res[p]/d x[p] = 6` where the derivative of `3 * V(p)` is 3 (`callN` and `callOp`
   accumulate the same way). The kernels compute 3. Fixtures affected (kernels.py `diff`):
   `ch05_analog_behavior/{for,repeat,while}_loop.va`, `ch03_data_types/integer_real_variables.va`,
   `combined/loop_case_system_message.va`, `exhaustive/loop_two_units.va`,
   `ch11_vpi/{assignment_loop_objects,process_statement_objects}.va`. Until it is fixed the
   compiled transcript of these differs in the printed Jacobian.
3. *A `calln` that can fail is Pure* (`amir_ops.def`): `$simparam$str("unknown")` assigned
   to a variable nobody reads is removed by DCE in the optimised AMIR the back end
   compiles, while `--run` interprets the unoptimised AMIR and fails
   (`ch09_system_tasks/simparam_str_unknown_name_rejected.va`). `$simparam` and
   `$simparam$str` need the flag `Value` (or a `callop`), not `Pure`.

### Needs from the front end

* Parameter defaults that depend on other parameters, as code: an AMIR function (or a
  table of dependent expressions) the back end can compile, so that an executable, a
  library and OSDI evaluate them at run time for `--param` / a netlist card.
* String memory variables (12 run fixtures: "a string variable that keeps its value"):
  compiled code has no cell type for a string yet; needs a decision on how a string
  value lives in the instance state (an interned handle in the context would do).
* User analog functions, `for`/`while` in this tree's lowering were not available when the
  CFG kernels were written; they are compiled as whatever CFG lowering produces (loops
  through memory variables, as lang-analog lowers them).

### Where to change what (phase 2)

* An AMIR op in compiled code: `CfgDeps::rule` (its dependence) and `CfgFn::inst` (value
  and tangent), mirroring `AmirMachine::Impl::run`; `cfgKernelGap` while it is missing.
* A run-time function: a row in `ir/runtime_calls.h` (owned by the analog track) is all
  the CFG kernels need for `callop`/`systask`; a context `calln`: `cfgCallN`,
  `callNNeedsEnv` and its case in `CfgFn::callN`.
* What a testbench executable embeds: `TestbenchEmbed` (`codegen.h`), filled by
  `testbenchEmbed` (`src/driver/compilation.cpp`), emitted by `compileRegistry`, read by
  `runtime/vams_tb.cpp`.

### Changes outside the files of this branch's ownership

`src/driver/compilation.cpp` (`printKernelDump` for `--dump=kernel`; `testbenchEmbed`),
`src/driver/options.cpp` (`--point-kernel`, `--skip-systasks`), `CMakeLists.txt` and
`build.sh` (`libvamstb.a`; `build.sh` also archives `libvamssim.a`; the `build.sh` path was
not run), `tools/conformance/kernels.py` (new).

### Scores (main da68536 merged; `run.py --filter <lang>/ --via=run|exe`)

| | interpreter (`--via=run`) | compiled (`--via=exe`) |
|---|---|---|
| Verilog-A (2065) | 869 pass | 855 pass (before the last fix; after it `ch10_directives/compact_modeling_extension_set.va` matches `--run` too, checked alone, the full run not repeated) |
| Verilog-AMS (570) | 46 pass | 47 pass |

Passing on the interpreter and not compiled (Verilog-A, after the last fix: 14):
string variables that keep their value (12: `ch03_data_types/string_variables.va`,
`ch05_analog_behavior/string_written_in_event_body_is_held.va`,
`ch09_system_tasks/{feof,fgets,file_read_scan,fopen_multichannel_descriptor,fscanf_failed_match_leaves_input,ftell,long_record_is_not_truncated,rewind,sscanf_conversion_rules,write_mode_path_65_opens}.va`),
a string parameter (`ch03_data_types/parameter_types.va`), and
`ch09_system_tasks/simparam_str_unknown_name_rejected.va` (the Pure `calln`, above).
Compiled and not interpreted: `ch03_data_types/localparam_override_rejected.va`,
`verilog-ams/ch03_data_types/discrete_domain_with_natures.va` (not examined).
Both runs report the same 6 crashes: VA0901 from lowering (uses not dominated by their
definition), not from the back end.

`kernels.py --systasks` over the 714 run fixtures the baseline interpreter passes: 689
same, 13 gap (the string cases), 7 diff (the loop-tangent bug of the interpreter, above),
5 without contributions.

## ABI 16: an OSDI library's callbacks are made for the module (branch osdi-speed)

Measured first (instructions per dc iterate, a host that publishes 8 simulator parameters): the `$limit` BJT of `tests/bench/ir` took 15,600, of which
its model 390; 10,000 went into hashing the unchanged parameters, the rest into loops over tables, copies and a context nobody used. Now:

| | |
|---|---|
| `load_*`, `write_jacobian_array_*` (`Direct`, src/backend/osdi.cpp) | code of the module: its offsets, rows and flags are constants. A long run of like elements is a loop; more than `kPieces` pieces, or a right-hand side of more than `kEntries` entries, is a loop over a constant table (LLVM's time grows with the square of straight code: ladder200 took 0.59 s for 0.18 s before that rule, 0.19 s with it) |
| `eval` (`Direct::eval`) | for every module; only the parts of `vams_env`, the states and the limits the module has (`cfgEnvUse`). Rare work is called: `vams_osdi_finish` (an evaluation that printed, ended, failed or has operators), `vams_osdi_commit`. `vams_osdi_eval` does an accepted point (`CALC_OP`) of a module with a memory, and whatever is not as it should be, before anything was touched |
| `vams_osdi_publish` | the simulator's parameters go to the instance when they changed: a number made of the names' addresses, the values and the strings' text. A host that puts another name of the same value at the same address would not be noticed |
| `vams_env.ctx_used` | the run-time library's context is begun by the first task that uses it (`vams_dev_ctx_use`); an evaluation without one does not touch it |
| `vams_env.simparam` | `$simparam` of a constant name is a load; `iteration` comes from the step |
| layout | `vams_dev_layout` is in the descriptor; what an evaluation touches stands first in the instance, texts and overrides last; the kernel writes the limiting right-hand sides where the simulator reads them |
| `setup`, `setup_env` | the control-flow kernels have a set-up cache as well (`planSetup`, cfg_kernel.cpp): whatever parameters, temperature, given flags, ports and `$mfactor` determine, through conditions too |
| domain tests | an OSDI library's kernels have none: no OSDI host asks for them |

`unittests/test_osdi.cpp` compares the module's callbacks with the general ones (`VAMSC_OSDI_GENERAL=1`) over three lives of every model; five
faults put in on purpose showed it two holes, one a store that was not needed, one a model that was missing. `tools/gm/ab_osdi.c` compares and times two libraries.

### Zeros of another sign

The numbers are those of the general callbacks bit for bit, but a zero can have another sign in three places:

* A tangent inside a control-flow kernel: `a + c` and `a - c` no longer turn a -0 operand into +0 first. No entry shows it: every residual, charge, entry and
  limiting right-hand side is a sum that starts at +0, and `+0 + -0`, `+0 - +0` and `x - x` are +0.
* The charge entries of an implicit `ddt` row used to be stored as they came, so -0 was possible (`ddt(-x)` at a zero slope); now they are +0. A host sees that in
  `write_jacobian_array_react` and nowhere else.
* `load_*` skips the parts an element does not have, where the general code added +0 (or 0 * x), and adds -0 where it added +0 for a zero residual or a zero
  reactive entry. The target changes only if it holds -0 itself.

A host adds these to a matrix and a right-hand side it cleared to +0. A sum that starts at +0 is never -0 (round to nearest), and adding a zero of either sign leaves
such a sum as it is. So the arrays the host factors are the same bits, and so is its solution. `ab_osdi check` holds it to that: every bit, a zero's sign included, of every array the
callbacks add to; on the bench models no value in the instance had another sign either. What stays different needs an unknown or an `alpha` that is infinite: `0 * inf`
is a NaN the general code added to rows without that part (small devices no longer do; the loops of large ones do for `alpha`).
