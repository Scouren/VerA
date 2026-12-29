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
  to 10 unknowns.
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

- **Loops** (src/lower/live.h, `unrolled` in constant_loops.cpp). A variable a loop assigns lives in
  memory only if it carries a value into a turn or out of the loop; the temporaries of a body stay
  SSA values, with their own derivatives. A small loop whose count follows from constants (also
  through `if`s on constants: the smoothing macros of HiSIM) is its turns one after the other.
  HiSIM2 6.41 -> 5.64 us an evaluation, HiSIMHV 2.83 -> 2.48, HiSIM-SOTB 3.57 -> 3.30, and they
  compile faster.

- **Loops that have settled** (src/lower/settle.h, AMIR `same`). A model's Newton loop has no `break`: HiSIM2 ran 41 turns twice, most of them
  after its flag was set. The loop reads, at the start of a turn, the variables that turns read from each other; if the turn leaves them the same
  bits, derivatives included, the counter goes to the value it ends with. Proved at compile time: the condition compares an integer counter with an
  integer, the counter is counted by 1 on every way and read nowhere else in the body, the body only computes and assigns, and some way through a
  turn assigns none of those variables. No such way (a sum, `x = f(x)`): the loop is as it was. In lowering, so every route has it. HiSIM2 0.42 of
  its time, bit for bit the same. `VAMSC_SETTLED_LOOPS=0`: every turn.
- **Text at the accepted point** (`tasksToldLater`, observers.cpp). `$strobe`, `$display` and `$write` in an OSDI library leave a note in the iterate
  (`vams_env.untold`); the observer makes the lines when they are said (vams_osdi.c `say`), from the point the instance still holds. Not where the order
  could change: a module with a file task, `$monitor` or a task in `analog initial` keeps them all, one with `$warning` or a `$finish` that prints
  moves only `$strobe` (strobes come last anyway); nor where the text needs an operator with a history. BSIM3's default card warns twice:
  0.55 of its time in a circuit. `VAMSC_TOLD_LATER=0`: in the iterate.
- **Constant branches** (src/ir/fold_branches.cpp, before autodiff): what only the other side reaches is gone, with its phi inputs, derivatives and
  matrix entries; blocks that follow each other become one. Alone worth 0 to 3 %.

- **Entries of the matrix that a card makes 0** (`CardPattern`, cfg_kernel.cpp). A model has rows for every resistor, partition and heat network it
  knows. The sets of unknowns that values depend on are followed through the body with the card's branches, choices and factors decided: a small
  program over bit sets, made by the compiler, run once per set-up cache (`vams_dev_narrow`), and by the compiler for the default card. Entries
  that are not 0 for the default card come first in the descriptor; the rest is neither stored by `eval` nor added by the `load_*` where the program
  finds it empty (one bit of the cache, one of the instance's status). First group: BSIM4 46 of 73, BULK 37 of 98, CMG 29 of 77, HiSIM2 28 of 63,
  HICUM 71 of 112, the CMC diode 4 of 22; PSP103 and BSIM3 use all of theirs. 0.92 to 0.98 of the time. `VAMSC_CARD_PATTERN=0`: every entry;
  `1`: also in small models (the unit test).

- **What follows from the temperature of the device** (`SetupPlan::warm`). A model with a heat node computes its temperature scaling from
  `$temperature + V(t)` at every evaluation, also where the card has no self-heating and the node is ground: 1,860 values in BSIM-CMG, 927 in
  BSIM-BULK, 682 in HICUM. What the card, the temperature and one potential V(p) alone determine is a cell of the set-up cache, its derivative
  the next one. Set-up fills them for V(p) = 0 (and tells whether -0 gives the same bits); a kernel reads them there if V(p) is 0, else
  `<m>_warm` computes them, once per evaluation, into a copy. p is the potential most work follows from, taken from 100 additions on (a call
  counts 20) and from 5 a cell on, which leaves MVSG alone (it lost 3 to 12 %). Exact: no bit differs. Against the version before: BULK 0.80 of
  the time for one instance, CMG 0.83, HICUM 0.84, MEXTRAM 0.64, the diode 0.51 (dc). With self-heating on: 1.07 to 1.11 for one, 1.01 to 1.04
  for 1,024. `VAMSC_WARM=0`: none; `1`: also in small models (the unit test).

- **Numbers of the simulator** (`$simparam("gmin", 1e-12)`, `VAMS_DEV_SIMPARAM`). Of the small diode's 63 ns an evaluation, 8 were for this one number:
  the call counted as use of the run-time context, so every evaluation hashed the simulator's list (102 instructions), filled in where it is
  and looked for text (70), and every instance held a context of 2.4 KB. A name that is constant and has a default needs the table
  `vams_env.simparam` only; the list is compared with it (`vams_osdi_publish`). For models whose other tasks are gone or told later nothing changes
  while they keep a context (BSIM, HiSIM2). Diode tran 0.96 -> 0.90 of openvaf-r's time for one instance, HICUM 0.96 of its own, MEXTRAM 0.98.
  What is left of the diode: from about 1,024 instances on its 14 lines (openvaf-r: 7) no longer fit beside the other library's in the second-level cache; one and the same
  library then differs by up to 25 % with the place of its memory.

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
  its initial one for good); what `@(initial_step)` sets from the card (`settledPhis`: a number of the set-up cache, computed as it is at
  that step, when every variable has its initial value; BSIM4 had 290); what every evaluation stores before it loads it (`storedFirst`).
  Cells: PSP103 239 -> 9, BSIM4 322 -> 19, HICUM 87 -> 0, BSIM-CMG 114 -> 0, BSIM-BULK 78 -> 0, HiSIM2 217 -> 0.
* **Shared blocks** (vams_device.c, `VAMS_DEV_SHARE`): the set-up cache, given flags, ports, and the parameter row where a kernel reads
  it, are computed into a block, and equal blocks (compared whole, not by hash) are one, counted, under a spin lock held for a few loads.
  OSDI has no call that ends an instance. So the library keeps a record per instance address: a new instance whose place overlaps
  an old one's ends that one. What is held is bounded by what the simulator's memory had room for.
* **Two blocks for a cache of 64 numbers and more** (`SetupPlan::card`): what follows from the model's card and the temperature, and what
  depends on a parameter instances have of their own (`type = "instance"`; without that attribute the usual names, w, l, nf, ...: a guess
  that decides the layout only). Transistors of different geometry share the first. Within a block, what the default card's way
  reads comes first (`usualCells`).
* **Parameters**: every parameter can be given per instance, and was held five times. Now a slot for those `access` was asked for, 8 inside.
* No operator slots for `ddt`; no run-time context where no kernel uses one (2 KB); no limiting arrays without `$limit`; the
  reactive values and pointers without holes; what every evaluation touches of the fixed part first.

How instances share a set-up cache:

| | |
|---|---|
| key | the module and the whole contents of the block, compared byte for byte; the hash only finds the place in the table |
| temperature | not a key of its own: set-up computes the block for the instance's temperature first, then looks for an equal one. Two temperatures share only what comes out the same |
| threads | one spin lock for the table, held for a few loads (a comparison included). A block never changes once it is in the table, so evaluations read it without a lock |
| lifetime | counted. An instance holds its block, a geometry block holds its card block; the last one to go frees it. An instance ends when it is set up again, when another is set up in memory that overlaps it, with vamsc's release call, or when the library is unloaded |
| a parameter of an instance (`access` SET, `setup_instance`) | the instance's block is computed anew and it moves to that one; those it shared with keep theirs. Its state starts afresh, as after any `setup_instance` |
| a temperature step, `.alter` of a card (`setup_model`, `setup_instance` for each) | the same for every instance; the old blocks go with the last one that leaves |
| `access` SET without `setup_instance` | no effect on evaluations until the set-up, as OSDI has it |

Tests: `a_live_device_set_up_again_is_what_the_interpreter_computes` (each of these cases, three threads, one block and two, bit for bit
against the interpreter's device; it fails when card blocks or all blocks are taken for equal, when the temperature is ignored, and when an
instance keeps its old block) and `instances_come_and_go_and_share_their_set_up` (lifetime; against a library that computes everything).
`vams_op_state_copy` (src/sim/analog_ops.cpp) copies an operator inline unless it has a history: the marked histories had made every copy a call.

Bytes held per instance, heap included (512 instances; geometry: another W each; card: a model of its own each):

| | openvaf-r | before | alike | geometry | card |
|---|---|---|---|---|---|
| PSP103 | 7,192 | 59,464 | 2,838 | 6,002 | 8,571 |
| BSIM4 | 4,376 | 56,520 | 5,427 | 10,167 | 12,429 |
| HICUM L2 | 3,592 | 25,968 | 6,259 | 6,259 | 10,472 |
| BSIM-CMG | 5,392 | 73,182 | 5,288 | (no W) | 13,609 |
| BSIM-BULK | 5,384 | 67,806 | 5,781 | 9,693 | 12,012 |
| HiSIM2 | 4,392 | 52,326 | 4,928 | 9,255 | - |

2,050 of it, in all but PSP103, is the context of a model that prints or asks `$simparam`; an evaluation that does not print leaves it alone.
OSDI fixes 8 bytes per Jacobian entry and one more per reactive one (the simulator's pointers) and 4 per node.

Lines of 64 B touched per dc evaluation (lackey, default card). The blocks' lines are shared by like instances:

| | openvaf-r | before | instance | + geometry block | + card block |
|---|---|---|---|---|---|
| PSP103 | 79 | 129 | 27 | 21 | 30 |
| BSIM4 | 65 | 172 | 38 | 39 | 23 |
| HICUM L2 | 60 | 92 | 44 | 18 | 0 |
| BSIM-CMG | 80 | 119 | 32 | 43 | 11 |
| BSIM-BULK | 91 | 114 | 40 | 31 | 20 |
| HiSIM2 | 72 | 131 | 28 | 32 | 14 |

Time against openvaf-r (`--time --instances`, ours / theirs in turns, median ratio, dc / tran, load 5 to 6):

| | alike 1 | 64 | 1,024 | 4,096 | w,l 1,024 | 4,096 | card 1,024 | 4,096 |
|---|---|---|---|---|---|---|---|---|
| PSP103 | 0.77 / 0.75 | 0.75 / 0.73 | 0.61 / 0.58 | 0.57 / 0.59 | 0.65 / 0.64 | 0.65 / 0.66 | 0.90 / 0.88 | 0.92 / 0.92 |
| BSIM4 | 0.81 / 0.81 | 0.82 / 0.82 | 1.02 / 1.07 | 1.02 / 0.99 | 1.07 / 1.12 | 1.28 / 1.25 | 1.15 / 1.22 | 1.28 / 1.37 |
| HICUM L2 | 0.88 / 0.85 | 0.87 / 0.87 | 0.90 / 0.99 | 0.91 / 0.98 | 0.90 / 0.97 | 0.99 / 1.14 | 0.93 / 0.99 | 0.92 / 1.00 |
| BSIM-CMG | 0.77 / 0.76 | 0.81 / 0.78 | 0.79 / 0.82 | 0.84 / 0.85 | 0.91 / 0.88 | 0.95 / 0.96 | 0.84 / 0.85 | 0.86 / 0.86 |
| BSIM-BULK | 0.90 / 0.86 | 0.89 / 0.85 | 0.96 / 0.95 | 0.86 / 0.80 | 1.10 / 1.07 | 1.09 / 1.06 | 0.83 / 0.82 | 0.84 / 0.82 |
| HiSIM2 | 0.97 / 0.97 | 1.08 / 1.07 | 1.06 / 1.04 | 1.08 / 1.06 | 1.18 / 1.15 | 1.17 / 1.17 | - | - |

Before (dc, alike, 1,024): PSP103 1.27, BSIM4 2.01, HICUM 1.58, BSIM-CMG 1.38, BSIM-BULK 1.20, HiSIM2 1.42. Single runs of a cell moved by up to
0.1. What is left: BSIM4 with unlike instances reads 100 lines against 65 (its cache has 262 numbers and most of 2,148 bits only for noise or
other cards; 19 cells of state). HiSIM2 runs 30 % more instructions than openvaf-r's.

`tools/osdi_compare.c --time --instances N,.. [--unlike w,l | card]` times circuits of both compilers in turns.

## The two small diodes with cards of their own (December 28)
Alone in the first-level cache both are faster than openvaf-r's (DIODE 0.44 / 0.78 in dc / tran, DIODE_CMC 0.85). What lost in a large circuit was lines: an instance and its set-up numbers did not fit
the second-level cache while openvaf-r's 448 bytes did. Counted, not timed: cachegrind with a cache of 1 MiB, 4,096 instances (CMC 2,048), each its own card, misses per evaluation with its loads (4 or more are the matrix):

| | DIODE dc | tran | DIODE_CMC dc | tran |
|---|---|---|---|---|
| before | 21.0 | 23.3 | 36.0 | 38.3 |
| fields side by side | 17.5 | 19.8 | 33.8 | 36.0 |
| ... and entries that are 0 | 14.5 | | (had it) | |

* **What every evaluation touches stands side by side**: the few fields of `vams_env` that most kernels look at (ABI 20: another order, at its end), behind them what the callbacks read of `vams_dev_instance`, the first
  arrays, the status, the unknowns and the matrix. In front are the slots of parameters, the step, operators, limits, texts. The prefetch had asked for the whole head. 2 to 3 lines less.
* Timed at 1,024 instances against openvaf-r, both orders, median of 3 runs, load 5 (a processor with 1 MiB of second-level cache; the older figures, 1.12 / 1.49, are of one with 2): DIODE 0.71 / 0.93 -> 0.61 / 0.87.
  **DIODE_CMC gained nothing that can be timed** (1.00 / 1.02 of its own time before) and stays at 1.1 of openvaf-r's: some 22 of its lines are the numbers of its own set-up cache. At 4,096 instances DIODE took 1.12 / 1.24 before;
  with the new layout no quiet run was had.
* **Entries that the card makes 0** (`CardPattern`) are left out in small models too, if that saves a line of 8 (DIODE: 0.87 of the time of one instance in dc).

## Batches (`eval_nodes_batch`)

A lane kernel ran every path of a model, in parts that passed 512-bit values through memory. Now:
* regions (wfv.cpp `plan`): what one side of a branch dominates is laid out together and skipped if no lane goes there,
  from a cost of 50 on; a counter that is the same for all lanes stays one number (both from the audit of Dec 23);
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

* The column of a reference node as minus the sum of the others (one unknown less in every tangent). BULK went from 2,400 values in a second
  tangent vector to 505, CMG from 1,661 to 145, but the time only to 0.95 to 0.96: that vector was not what the time went to (the values of the
  heat node were, above). And it is not exact: the sum cancels. HiSIM2's op-vars were off by up to 1.3 of their value, an admittance of PSP103
  by 0.02.
* Fewer numbers in the set-up cache: what one product or sum of a kept number with a constant gives again is computed by the kernel instead (81 of
  BSIM4's 708 numbers, 57 of BSIM3's 441, 39 of PSP103's 571; bit for bit the same). At 1,024 unlike instances (w,l; dc / tran): BSIM4 1.06 / 1.03 of the time,
  BSIM3 0.99 / 0.99, PSP103 0.99 / 1.03; with sums and products of two kept numbers too (124, 66, 57): 1.08 / 1.05, 1.01 / 0.98, 1.01 / 1.02. The threshold
  for going on (min-cut, merging equal numbers, of which BSIM4 has 29) was 3 %. The numbers of the usual way come first already.
* Eight tangent lanes (above).
* The SLP vectoriser on compact kernels: no model faster, up to 40 % of the compile time.

## Measuring

| Switch | Effect |
|---|---|
| `VAMSC_CFG_CACHE=0` | no set-up cache |
| `VAMSC_TANGENT_LANES=0` | scalar tangents |
| `VAMSC_DIRECT_FLOWS=0` | every branch keeps its flow unknown |
| `VAMSC_OSDI_GENERAL=1` | OSDI callbacks from vams_osdi.c instead of the emitted ones |
| `VAMSC_KEPT_MATH=0`, `VAMSC_PACKED_CACHE=0` | the library's math; a double per cached value |
| `VAMSC_CARD_WEIGHTS=0`, `VAMSC_OSDI_PREFETCH=<KiB>[,<cells>[,<state>]]` (0: none) | the two above |
| `VAMSC_OSDI_EAGER=1` | op-vars, noise arguments and all state at every evaluation |
| `VAMSC_OBSERVER_STATS=1` | the variables an instance still carries |
| `VAMSC_CFG_LANES=0` | batches one instance after the other |
| `VAMSC_TIME_MODULES=1` | seconds, passes and functions of each LLVM module of a library |

* tools/gm/ab_osdi.c: two libraries of one source, bit for bit (`check`) and in turns (`time`).
  tools/osdi_compare.c: libraries of two compilers (values with tolerances).
* `--time` at 1,024 instances: the circuit that is allocated first is slower, by up to 15 % for one and the same library. Run both orders and take
  the geometric mean.
* Compare CPU seconds for compile time and medians of several processes for evaluation time: on a loaded
  machine single runs were off by 20 %.
* The speed gate counts instructions per OSDI iterate by single-stepping a child
  (tools/vamsc-bench/osdi_iterate.cpp): baseline `tests/bench/osdi-<build>-llvm<version>.txt`.

## LLVM versions

The C declarations are LLVM's own headers when they have the library's major version, else those of
include/vams/backend/llvm_c.h; tools/llvm_decls.py compares the two. Checked with LLVM 23's headers and,
without headers, LLVM 18's library. Not checked: a build with LLVM 18's own headers.
