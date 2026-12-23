# The two libraries: the device contract (ABI 5) and OSDI as its client

Notes for the README (branch `backend-p4`), written so that sections can move into
README.md as they are. Builds on docs/notes/abi-osdi.md (node form, CFG kernels, ABI 4).

## What was added

| | |
|---|---|
| `vams_model` ABI 5 | VerA's device contract as C data and function pointers (`runtime/vams_model.h`, "the device contract") |
| `libvamsdev.a` | `runtime/vams_device.c`: the contract's functions, once for every model; linked into every executable, shared library and OSDI library |
| `vamsc-contract-host` | `tests/host/contract_host.c`: a C host that loads a `--emit=shared` library and drives every concept of the contract |
| OSDI as a client | `runtime/vams_osdi.c`: an OSDI model blob holds a contract card, an instance blob a contract instance |
| env modules are OSDI devices | operators, events, system tasks, `$limit`, noise, `$simparam`, `$mfactor` (VA0902 is gone for them) |
| linear `ddt` as node charges | in the CFG node form, as the planned kernels did: no implicit unknown for `I(a,b) <+ ddt(c*V(a,b))` |
| parameter set-up code | `<m>_param_setup`: `AmirModule::setup` compiled; dependent defaults and ranges at run time (contract, OSDI, `--param` of a testbench executable) |
| strings | string parameters and string variables that keep their value, in compiled code |
| language arithmetic | 32-bit integer wrap, integer `**`, saturating real->integer, strings ordered by their characters (as `evalArith`) |

    vamsc model.va --emit=shared -o libmodel.so
    build/vamsc-contract-host libmodel.so x.a=0.7 describe checks eval newton 4 tran 1e-9 10 noise 1e3 ac
    vamsc model.va --emit=osdi && build/vamsc-osdi-host model.osdi a=0.9 --limit 3 --noise 1000

## The device contract (ABI 5)

VerA's contract has no fixed C ABI (research/interfaces.md 4.1); vamsc's is a versioned C
descriptor. Every concept of interfaces.md 4.2, and where it is:

| Concept | In `vams_model` / `vams_contract` |
|---|---|
| version string, exact match | `version` = `VAMS_CONTRACT_VERSION` ("vamsc-contract-0.5.0"); `vams_contract_compatible(m)` is `strcmp == 0` |
| unknowns: ports, internal nodes, flows; kinds, abstol, nodeset | `node_flags` (TERMINAL, FLOW, IMPLICIT), `num_terminals`, `node_abstol` (the nature's, from the interpreter's device), `node_nodeset` (NaN: none) |
| typed parameters, given flags | `param_info` (INTEGER, STRING, RANGE, SHAPE), `param_text_defaults`; `card_set` / `card_set_text` / `card_given`; `$param_given` reads the card's and the instance's flags |
| card checks | `card_prepare`: SHAPE (a parameter the compiled code never reads: its value was used at compile time), TYPE (an integer that is not a 32-bit whole number), RANGE (the set-up code's checks, or the declared range) |
| dependent defaults | `param_setup` (below), run by `card_prepare` and again by `instance_init` with the instance's overrides |
| host fields of the Model | `card_set_host`: temperature, tnom, reltol, abstol, vntol, gmin, source scale, port mask (published as `$simparam`s) |
| Instance | `instance_create`, `instance_set` (overrides, `$mfactor` = id num_params, temperature = num_params + 1), `instance_set_text`, `instance_init`, `instance_free` |
| SimState | `vams_sim_state`, 24 bytes, `iteration` at 20 (static_assert in the host) |
| residual and charge per row, sparse G and C | `eval` -> `eval_nodes` / `eval_nodes_resist`; `jac_entries` with binding times |
| constant entries | `const_jacobian`: every entry whose part is not `VAMS_TIME_BIAS`, for this card |
| charge sites, LTE | `charge_sites`: one per row with a charge, `VAMS_SITE_LTE` |
| limit, seed | `$limit` in the node kernels calls `vams_dev_limit`; `eval` flags `VAMS_EVAL_INIT_LIM` (seeds: pnjlim vcrit, fetlim vto, limvds 0, limitlog 0) and `VAMS_EVAL_LIMIT`; `seed` reads the limited values; `limit_rhs` gives sum of dRES/dlim * (lim - access) per row, resistive and reactive; `limits[]` names the functions |
| collapse | `collapsible[]` (node, into, flow); `collapse(inst, target)`; decided at `instance_init` (below) |
| iteration hooks | `advance_iteration` (the limited point becomes the previous one), `check_convergence` (0 after limiting or a `$discontinuity(-1)` veto) |
| state across accepted points | `init_state`, `update_state` (NaN, or the time to retry at: step rejection), `state_ctl(COMMIT / REVERT / QUERY)`; memory variables, operator sites and the run-time library's context |
| breakpoints | `next_breakpoint`, `bound_step` (`$bound_step`) |
| noise | `noise[]` (name, pos, neg, white/flicker, call), `noise_psd(f)` = coeff^2 * (power, or power / f^exp) * `$mfactor` |
| AC | `ac[]` (analysis, pos, neg), `ac_stim` -> magnitude and phase per source |
| frequency-dependent terms | `ac_dyn[]` (row, col, absdelay call), `ac_dyn(w)`: what to add to G + jwC: coefficient * (e^{-jw td} - the large-signal partial) |
| op-vars | `opvars[]` (name, desc, units, state cell), `op_vars` at the last committed point, without `$mfactor` |
| display, status latch | `display` (what the last evaluation printed), `status(clear)`: FATAL, ERROR, FINISH, STOP, DISCONTINUITY, VETO, LIMITED latched |
| batching | `VAMS_FLAG_BATCH_OK`: `eval_nodes_batch` is SIMD (planned kernels, no env) |

How the kernels produce it. The CFG node kernels (`cfg_kernel.cpp`) give every `$limit`,
noise and `ac_stim` call an **auxiliary column**: the call's result has a unit tangent
along it, so a row's tangent along the column is how the call enters the row. A `$limit`
column times (lim - access) is the limiting right-hand side; a noise or AC column on a
branch is the source's coefficient (per call and branch: a call that reaches two branches
gives two sources). The columns never enter the Jacobian. The outputs go through new
`vams_env` fields (all may be null; a zero-filled env is valid). A kernel that needs the
run-time library and is called with `env == NULL` uses a per-thread scratch environment
(`vams_dev_scratch_env`).

Collapsing: a branch whose flow is an unknown and whose only potential contributions are
the constant 0, contributed under conditions the card decides (parameters, temperature,
given flags: a control-dependence walk, `CardOnly`), is collapsible. `instance_init`
evaluates once at x = 0 and collapses it if it is a potential source there.

`$mfactor` multiplies every row (VerA leaves flow and implicit rows unscaled; the
solution is the same, and vamsc's tests compare all rows scaled).

**Parameter set-up code.** `<m>_param_setup(in, in_text, given, P, text, refused)` is
`AmirModule::setup` compiled by the CFG emitter (`Variant::Setup`). It is in the
descriptor (`param_setup`) when the set-up code needs nothing but the card; else the
defaults are the constants they were.

## OSDI 0.4 as a client of the contract

| | |
|---|---|
| blobs | model: slots, given flags, a contract card; instance: slots, given flags, a contract instance, then OSDI's arrays (`vams_osdi_layout_of`) |
| `setup_model` / `setup_instance` | slots -> `card_set` / `instance_set`; `card_prepare`, `instance_init`; refusals logged line by line at LOG_LVL_FATAL, out-of-range ids as `OsdiInitError` |
| state vectors | `num_states` = the memory cells, then one cell per `$limit` (its value at the previous iterate, as SPICE devices keep it) |
| operator state, files | committed as VerA does: in a transient when time moves forward, in a static solve at every iterate; what a committed transient point printed goes to `osdi_log` at LOG_LVL_DISPLAY |
| `$limit` | `OSDI_LIM_TABLE` / `OSDI_LIM_TABLE_LEN` exported when a module limits (`{name, args after (vnew, vold), func_ptr}`); the simulator's function is used if it filled `func_ptr`, else the built-in one; `INIT_LIM` / `ENABLE_LIM`; `EVAL_RET_FLAG_LIM`; limiting right-hand sides; `load_spice_rhs_*` add them |
| noise | `noise_sources`, `load_noise` = `noise_psd` |
| collapsing | two `OsdiNodePair`s per collapsible branch: (node, into), (flow, ground); `collapsed` written by `setup_instance` |
| op-vars | after the parameters, `PARA_KIND_OPVAR`, read through `access` (read only) |
| `$simparam` | `OsdiSimParas` published to the context at setup and every eval (models that read `$simparam`) |
| step bound | `bound_step_offset` (models that need the run-time library): min(`$bound_step`, next breakpoint - t) |
| exported symbols | the six, plus the two limit-table symbols when needed; the run-time archives are linked with `--exclude-libs` |

Values this depends on (all confirmed since, see real-models.md) (runtime/osdi_0_4.h): the limit table's layout and the
limiting functions' signature (U3), `PARA_KIND_OPVAR`, `EVAL_RET_FLAG_FINISH/STOP`,
`LOG_LVL_DISPLAY`, `ANALYSIS_IC` (U1), and as before U2/U5. Not run in ngspice.

## Tests

| | |
|---|---|
| `tests/host/*.cva` + `*.expected` | unit test `the_device_contract_serves_a_c_host`: each `//@ host[NAME]: ARGS` line runs `vamsc-contract-host` on the file's `--emit=shared` library. The host checks the contract against itself (`checks`: version rule, Jacobian against central differences, resistive-only evaluation, constant entries, `$mfactor`, revert) and prints what goldens pin: tables, limiting iterates, rejected and retried steps, breakpoints, op-vars, display, status, noise, AC, collapse, card refusals, dependent defaults, string parameters. Extension `.cva` (Verilog-A, `-x verilog-a`) so that vamsc-test does not take them |
| `tests/backend/osdi_device.va` | an env module ($limit, noise, AC, collapse, junction charge) as an OSDI device: against the interpreter (3 points, `$mfactor`), the descriptor, and with `--limit 3 --noise 1000`: the host's own pnjlim through `OSDI_LIM_TABLE`, called once per iterate; `load_spice_rhs_dc` = J x - I + lim_rhs |
| `tests/backend/point_strings.va` | string variables held across points, `$sformat` results held, string ordering, 32-bit integer wrap; [index]: the interpreter's "index N is outside array `x`"; executable == `vamsc --run` |
| the 13 fixtures of phase 2 (12 string variables, `parameter_types.va`) | executable output == `vamsc --run` output, each (run by hand; also in `run.py --via=exe`) |
| `tests/run/dependent_params.va` | `./model --param a=3` and `a=6` == `vamsc --run --param ...` (by hand) |

## Where to change what

* A contract concept: a member of `vams_model` or `vams_contract` (`runtime/vams_model.h`),
  its function in `runtime/vams_device.c`, the table in `emitDescriptor` (llvm_codegen.cpp),
  the per-instance data in `vams_dev_layout_of` (`runtime/vams_device.h`), and a line in the
  host (`describe` or an action).
* A kernel output for the host: a `vams_env` field (null allowed), a local buffer in
  `CfgFn::allocate`, `CfgFn::copyOut`.
* A new auxiliary column kind: `CfgDeps::Aux`, `CfgDeps` constructor, `CfgFn::auxRow`.
* Which `ddt` folds into node charges: `CfgDeps::classifyDdt`; the charge itself:
  `CfgFn::charge`.
* OSDI: `vams_osdi.c` over the contract; tables in `emitOsdiModel`, descriptor members in
  `compileOsdiRegistry`.

## Limits

* Frequency-dependent small-signal terms come from `absdelay` only (the front end has no
  `laplace_*`/`zi_*`); a `ddt` under an absdelay or a noise source under a `ddt` is not
  modelled in the small-signal tables.
* A CFG kernel whose body has more than 16384 AMIR instructions (a module flattened from
  thousands of instances) is compiled `optnone`, and its codegen unit's machine code at
  -O0: LLVM's jump threading, SimplifyCFG, GVN and the register allocator are
  superlinear in the size of one function. Its `eval_nodes_resist` calls `eval_nodes`.
* Op-vars are the variables the compiled model keeps in its state (memory variables);
  descriptions and units are empty. See "Needs from the front end".
* Parameter descriptions and units: empty tables (front end).
* `--emit=lib` (static): the host links `libvamsdev.a` and `libvamssim.a` itself.
* Interpreter-only parts of a module's set-up code (a `$simparam` in a default): the
  module keeps constant defaults.
* The planned kernels send a module with integer `**` to the CFG kernels (no SIMD).

## Needs from the front end

* Attributes: `(* desc="...", units="..." *)` on parameters and variables, and
  `type="instance"`, in the HIR; the parser rejects `units` as an attribute name today
  (`(* units="V" *)`: VA0201).
* Op-vars: a variable with `desc` or `units` kept observable after the evaluation (as a
  memory variable, or a table of its final values), so that the contract and OSDI can
  report it.

## Needs from tools/vamsc-test (not this branch's file)

* `kernelVsMachine` gives the interpreter no string parameter defaults (`paramText`
  empty), so a module that prints a string parameter differs there although the
  executable and `vamsc --run` agree.

## Compile time of a flattened hierarchy

`ch06_hierarchy/generate_loop_4097_instances.va` (4097 instances, 24 583 blocks in one
module) took about 3 minutes in the back end. Measured with `VAMSC_LLVM_ARGS=-time-passes`
(an environment variable that hands LLVM its own options) at 256 / 512 / 1024 / 2048
instances: superlinear. Three causes, three changes:

| | before | after |
|---|---|---|
| dominators in `computeSpills` and the control dependence of collapsing: a blocks x blocks matrix | O(blocks^2) | dominator trees (Cooper, Harvey, Kennedy), O(1) dominance queries |
| every system-task call site built its `vams_arg` cells in code (tens of stores each; InstCombine was 94 % of the time, quadratic over the stores into shared buffers) | ~40 instructions per site | a constant template of the cells, the computed values in the site's own entry-block buffer, one call (`vams_dev_task`, `vams_dev_call`) |
| one function of hundreds of thousands of instructions through -O2 | superlinear passes | `optnone` + machine code at -O0 above 16384 AMIR instructions |

`--emit=exe` of the fixture: 7.2 s user (load average 3 on 2 cores); 1024 / 2048
instances: 1.6 / 3.8 s. Its output is `vamsc --run`'s.

## Changes outside the files of this branch's ownership

`CMakeLists.txt`, `build.sh` (libvamsdev, vamsc-contract-host, the unit test's host
path), `src/driver/compilation.cpp` (ModelInput's abstol and nodeset from the
interpreter's device), `include/vams/backend/codegen.h` (ModelInput, OsdiModel),
`include/vams/backend/llvm_c.h` (declarations). `$VAMSC_LLVM_ARGS` is read in
`initLlvm` (llvm_codegen.cpp).
