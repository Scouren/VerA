# Speed of compiled compact models (branch osdi-speed)

What a compact model (10,000 to 60,000 AMIR instructions, thousands of short blocks) costs to compile
and to evaluate, what was done about it, and how to measure it. The kernels are in
src/backend/cfg_kernel.cpp, the OSDI callbacks in src/backend/osdi.cpp. Interface questions are in
abi-osdi.md, the math library in mathlib.md.

## What the kernels do

* **One body per library.** At -O2 a CFG module of more than `kLongModel` = 2048 AMIR instructions gets one
  large-signal kernel; `eval_nodes_resist` calls it with buffers for the charges. DC iterates therefore
  compute the charges too. -O3 emits both kernels.
* **Whole functions.** A kernel of a compact model is never cut into parts (llvm_split.cpp) and never left
  unoptimised for its length (attribute `vamsc-whole`): it is a graph of short blocks. Cutting took HICUM from
  about 1.0 to 2.9 us per iterate, as the parts pass their values through memory. Modules flattened from a
  hierarchy (`flattened()`) are long runs of code and are still cut.
* **Set-up cache.** What the card and the temperature determine is computed once per instance
  (`<m>_setup_env`, `SetupPlan`), phis included where the card decides the branch.
* **Tangents in vectors.** One instance's derivatives go along the unknowns in vectors of 4 lanes, from the
  probes to the rows, through phis, memory cells and spill slots. Eight lanes were slower: a compact model has 4
  to 10 unknowns. The planned (straight-line) kernels do the same after the fact: tangent_pack.cpp looks for
  the families of isomorphic tangent instructions and packs them where the estimated cost falls.
* **No test for zero tangents except where a slope can be infinite.** The interpreter gives 0 for `slope * 0`
  whatever the slope is. The kernels test only for ln, sqrt, pow and the inverse functions, whose slope can be
  infinite where the value is finite. For products, exp and quotients an infinite slope means an infinite or
  NaN value (or a quotient of about 1e308), so the evaluation is lost with or without the test. Then more
  entries of the Jacobian can be NaN than in the interpreter.
* **Slopes from values.** `d(a/c) = (da - dc v) (1/c)`, as in autodiff.cpp: one more division, however many
  unknowns. `d pow(x,y)/dx = y v / x` (`powSlope`, sema/builtins.h; the interpreter too): one call of pow.
* **`ddt` without an unknown.** A `ddt` that enters contributions linearly, with factors and conditions the
  card decides, is a charge: of the nodes, or of the branch equation where the branch has a flow unknown
  (`V <+ L*ddt(I)` included).
* **Flows without an unknown** (OSDI only, `directBranches`): a branch that the card makes either a short of
  constant 0 V or a source of flow, with nothing reading the flow, has no equation. The number stays in the
  tables; `VAMS_COLLAPSE_FLOW` collapses it into ground in either case. Not where the possible shorts would
  join two terminals (or a terminal and ground): that current has to be solved for.
* **eval_noise** (the probes of the noise generators, never part of an iteration) has no tangents and only the
  contributions a generator reaches; above `kLongModel` it is compiled without optimisation.

* **One pass for flows read back.** A flow probe (`I(d,s)` for an op-var) reads the running sum of the pass when
  every contribution to its branch comes before it and no loop has both (`findLateProbes`). Otherwise the body
  runs again until the value has settled. PSP103 went from 1.84 to 1.00 us.
* **ddx for observers.** A `ddx` whose value only op-vars and system tasks see stays a call
  (`keepObservedDdx`, src/ir/autodiff.cpp) and takes the tangent the Jacobian has made. Expanded, it is a second
  derivative chain through the model. BSIM-CMG went from 2.32 to 1.54 us.

- **Loops** (src/lower/live.h, `unrolled` in lower_amir.cpp). A variable a loop assigns lives in
  memory only if it carries a value into a turn or out of the loop; the temporaries of a body stay
  SSA values, with their own derivatives. A small loop whose count follows from constants (also
  through `if`s on constants: the smoothing macros of HiSIM) is its turns one after the other.
  HiSIM2 6.41 -> 5.64 us an evaluation, HiSIMHV 2.83 -> 2.48, HiSIM-SOTB 3.57 -> 3.30, and they
  compile faster.

- **The set-up cache** (`SetupPlan`). A cached value that is only tested against 0 is one bit (BSIM4: 2,024 of
  2,405 values, PSP103: 1,036 of 1,602), at the front; then the numbers, by how many decisions stand before their
  first use; the parameters a long kernel reads are among them, so that the card's row is not touched. The set-up
  packs the bits with one vector comparison per word. The layout is the library's own: `num_cache` still counts
  doubles, and no host reads them.
- **Set-up kernels are cut** (`kSetupFunction`, llvm_split.cpp) into parts of 1,000 instructions from 3,000 on: LLVM's
  time for BSIM4's one block of 19,000 grew faster than its length, and the parts compile next to each other.
- **exp, log and pow in the module** (`keptMath`, gm_ir.cpp), for kernels whose tangents are vectors: the library's own
  body, with its branches, in LLVM's `preserve_all` convention, so that live vectors stay in registers. The rare
  arguments go to the library through a function that saves everything. With AVX-512 only: its upper sixteen registers
  are the callee's; for x86-64-v3 it has to save what it uses, and PSP103 ran 7 % more instructions. LLVM 18 and 23 put a `vzeroupper` after the
  registers are restored, which clears their upper halves: `-vzeroupper` on these functions (the test `krare` finds it).

- **An instance's own lines** (osdi.cpp `prefetchInstance`). In a circuit an evaluation waits for its instance. Once
  the instances set up so far take more than 1 MiB (`vams_osdi_hot`), `eval` asks for their head, the carried state, the arrays
  of the resistive part and those numbers of the set-up cache that every evaluation can read (512 at most).
- **Branch weights** (`defaultCard`): where a branch goes with every parameter at its default. BSIM4 dc 1,196 -> 1,026 ns,
  BSIM-CMG 1,206 -> 1,166 (tran 1,232 -> 1,142), the CMC diode 1 to 2 %, PSP103, HICUM and MEXTRAM the same.

## Bytes per instance

A large circuit is bound by the memory an evaluation touches. What an OSDI instance holds, and why:

* **Op-vars and noise arguments when asked for** (src/ir/observers.cpp `splitObservers`). Three modules of one: `lean`, what an iterate
  computes; `observer`, the op-vars and noise arguments (`<m>_observe`, compiled without optimisation); `whole` for the tables. The first
  `access` to an op-var, or `load_noise`, runs the observer at the point of the last evaluation: its unknowns, time, analysis and the state it
  started from are still in the instance. The simulator may keep an op-var's address, so from then on every evaluation of that instance is
  observed. A host whose accepted points commit within `eval` (CALC_OP, vamsc's own runner) is observed from the start. Not split: a
  module whose observers need an operator with a history or a function with an effect, or that keeps strings.
* **State: only what is carried.** Not carried: a variable that the card decides to assign or not (`withoutIdleState`: the old value is
  its initial one for good); what `@(initial_step)` sets from the card (`settledPhis`: a number of the set-up cache; BSIM4 had 280); what
  every evaluation stores before it loads it (`storedFirst`). Cells: PSP103 239 -> 9, BSIM4 322 -> 32, HICUM 87 -> 0, BSIM-CMG 114 -> 0.
* **Shared blocks** (vams_device.c, `VAMS_DEV_SHARE`): the set-up cache, given flags, ports, and the parameter row where a kernel reads
  it, are computed into a block, and equal blocks (compared whole, not by hash) are one, counted, under a spin lock held for a few loads.
  OSDI has no call that ends an instance. So the library keeps a record per instance address: a new instance whose place overlaps
  an old one's ends that one. What is held is bounded by what the simulator's memory had room for.
* **Parameters**: every parameter can be given per instance, and was held five times. Now a slot for those `access` was asked for, 8 inside.
* No operator slots for `ddt`; no run-time context where no kernel uses one (2 KB); no limiting arrays without `$limit`; the
  reactive values and pointers without holes; what every evaluation touches of the fixed part first.

Bytes held, heap included, openvaf-r / before / after with like instances / with a card of its own each:
PSP103 7,192 / 59,464 / 2,834 / 8,462; BSIM4 4,376 / 56,520 / 5,631 / 12,356; HICUM 3,592 / 25,968 / 6,259 / 10,472; BSIM-CMG 5,392 /
73,182 / 5,289 / 13,507; BSIM-BULK 5,384 / 67,806 / 5,781 / 11,921; HiSIM2 4,392 / 52,326 / 4,933 / -. Where it says 2 KB more than the
instance, that is the context of a model that prints or asks `$simparam`; it is not touched by an evaluation that does not print.

Lines of 64 B an evaluation touches in the instance, dc, openvaf-r / before / after (+ lines of the block, which like instances
share): PSP103 79 / 129 / 27 + 46, BSIM4 63 / 172 / 41 + 67, HICUM 45 / 92 / 44 + 18.

`tools/osdi_compare.c --time --instances N,.. [--unlike w,l | card]` times circuits of both compilers in turns.

## Batches (`eval_nodes_batch`)

A lane kernel ran every path of a model, in parts that passed 512-bit values through memory. Now:
* regions (wfv.cpp `plan`): what one side of a branch dominates is laid out together and skipped if no lane goes there,
  from a cost of 100 on; a counter that is the same for all lanes stays one number (both from the audit of Dec 23);
* the vector kernel stays one function, as the scalar one does (a quarter to a third fewer instructions);
* what has no lanes (operators with a history, strings) goes through `emitLaneLoop` in groups of a vector: a column's line
  is touched once per group, and the card is gathered again only if a group has another one;
* prefetch: one group ahead into the second-level cache, and only columns that every evaluation touches (the CMC diode
  took 1.5 times as long with the columns of its other modes).

ns per instance, one card, CPU time, best of 5 interleaved, load 6 (`--bench`; the scalar column has its one card, state and
output in the first-level cache, which a batch does not):

| | scalar | batch of 8, before -> after | 64 | 1,024 |
|---|---|---|---|---|
| EKV | 370 | 159 -> 161 | 158 -> 148 | 287 -> 244 |
| CMC diode | 260 | 194 -> 121 | 230 -> 153 | 401 -> 275 |
| HICUM L2 | 510 | 508 -> 304 | 587 -> 418 | 1669 -> 1165 |
| BSIM4 | 446 | 932 -> 526 | 881 -> 580 | 2275 -> 1730 |
| PSP103 | 810 | 910 -> 557 | 1065 -> 664 | 2689 -> 1867 |

("before" already has the regions and the packed cache; without them BSIM4 took 7,800 and PSP103 9,800, measured by the audit.)

## Tried, and not kept

* State whose old value reaches only uses behind the opposite branch (path conditions by SSA number): none in PSP103, BSIM4, BSIM-BULK, HiSIM2;
  the models guard assignment and use by different expressions.
* Packing equal math calls of one block into one vector call: 80 to 97 % of the calls of twelve models have no partner.

* Eight tangent lanes (above).
* The SLP vectoriser on compact kernels: no model faster, up to 40 % of the compile time.

## Measuring

| Switch | Effect |
|---|---|
| `VAMSC_CFG_CACHE=0` | no set-up cache |
| `VAMSC_TANGENT_LANES=0` | scalar tangents (both kernel families) |
| `VAMSC_DIRECT_FLOWS=0` | every branch keeps its flow unknown |
| `VAMSC_OSDI_GENERAL=1` | OSDI callbacks from vams_osdi.c instead of the emitted ones |
| `VAMSC_KEPT_MATH=0`, `VAMSC_PACKED_CACHE=0` | the library's math; a double per cached value |
| `VAMSC_CARD_WEIGHTS=0`, `VAMSC_OSDI_PREFETCH=<KiB>[,<cells>[,<state>]]` (0: none) | the two above |
| `VAMSC_OSDI_EAGER=1` | op-vars, noise arguments and all state at every evaluation |
| `VAMSC_OBSERVER_STATS=1` | the variables an instance still carries |
| `VAMSC_CFG_LANES=0` | batches one instance after the other |
| `VAMSC_TIME_MODULES=1` | seconds, passes and functions of each LLVM module of a library |
| `VAMSC_TANGENT_STATS=1` or `2` | what tangent_pack.cpp found |

* tools/gm/ab_osdi.c: two libraries of one source, bit for bit (`check`) and in turns (`time`).
  tools/osdi_compare.c: libraries of two compilers (values with tolerances).
* Compare CPU seconds for compile time and medians of several processes for evaluation time: on a loaded
  machine single runs were off by 20 %.
* The speed gate counts instructions per OSDI iterate by single-stepping a child
  (tools/vamsc-bench/osdi_iterate.cpp): baseline `tests/bench/osdi-<build>-llvm<version>.txt`.

## LLVM versions

The C declarations are LLVM's own headers when they have the library's major version, else those of
include/vams/backend/llvm_c.h; tools/llvm_decls.py compares the two. Checked with LLVM 23's headers and,
without headers, LLVM 18's library. Not checked: a build with LLVM 18's own headers.
