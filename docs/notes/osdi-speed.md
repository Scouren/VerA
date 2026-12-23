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

## Tried, and not kept

* Eight tangent lanes (above).
* Scalar math functions in the module with `preserve_allcc`, so that live tangents stay in registers across a
  call: a quarter less stack traffic in BSIM-BULK, but gm_ir.cpp's `pow` and `log` have no branches and execute up
  to twice the instructions of the library's. 5 to 13 % slower on most models. Worth another try with the library's
  own bodies.
* The SLP vectoriser on compact kernels: no model faster, up to 40 % of the compile time.

## Measuring

| Switch | Effect |
|---|---|
| `VAMSC_CFG_CACHE=0` | no set-up cache |
| `VAMSC_TANGENT_LANES=0` | scalar tangents (both kernel families) |
| `VAMSC_DIRECT_FLOWS=0` | every branch keeps its flow unknown |
| `VAMSC_OSDI_GENERAL=1` | OSDI callbacks from vams_osdi.c instead of the emitted ones |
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
