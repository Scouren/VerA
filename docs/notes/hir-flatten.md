# hir-flatten: repeated instances

1. [Emitted code](#emitted-code): instances of one module share one kernel (done).
2. [Front end](#before): one analysis per module and shape, instances by index mapping (design; not merged).

## What is left
* **Templates** (the front end, below): on branch `hir-templates` as work in progress. Written: classes and clone marks in
  the flattener, marks in sema, `src/sema/instantiate.cpp`, the driver with its way back to the token path. Not linked,
  not run; `VAMSC_TEMPLATES=check` has to pass on the suites and the conformance suite first. Every instance is still
  flattened as tokens here.
* **Connect modules** (`insertConnectModules`, `src/mixed/connect.cpp`): still strings in hash tables; to become arrays by
  object id, in the steps read, resolve, choose, write. Not started.
* **Paramsets**: done. `instantiateParamset` undoes its overrides from a log instead of copying them all: the hier stage
  of 500 / 2,000 / 8,000 instances with defparams went from 114 / 1,100 / 22,093 ms to 13.7 / 93 / 850 ms.
* **Emitted code**: modules with a `vams_env` (SPICE `idt`) and `eval_point` are not re-rolled.

## Emitted code
`src/backend/reroll.h`, `reroll.cpp`; the hook is in `compileModels` (llvm_codegen.cpp).

A flattened design is one straight-line body. `planRoll` cuts it into components: contributions that share a value which
depends on an unknown, or that belong to one branch equation, stay together; parameters, temperature, constants and
potential differences are computed again for each. Components with the same structure form a class, whatever their nets,
parameters and constants (a constant that differs goes into a table). A class becomes a small module with one net per
contribution and is compiled by the existing kernels at the target's width: the planned ones where they can, those of the
control-flow graph for a branch flow or a `ddt()` that is an unknown (voltage source, inductor, current probe).

`eval_nodes` is then: per tile (at most 4,096 results), gather the unknowns, call each class for its components, add the
results up row by row. The rows of a kind (same number and signs of terms) are one loop; neighbours are loaded and stored
as slices, the rest by gather and scatter; rows with more than 8 terms and odd ones go through a scalar loop. Terms are
added in the order of the body, so the sums have the bits of the straight-line code. `setup` lays the cache out as struct
of arrays per tile and class. `param_setup` is re-rolled the same way, by levels of dependence.

Same Dev binary, `VAMSC_REROLL=0` / default, -j1, AVX-512, load 4 to 7, least of 100 to 300 runs for the evaluation:

| | instances | emit, s | .so, kB | eval_nodes, us | resist, us |
|---|---|---|---|---|---|
| ladder | 200 | 3.6 / 0.36 | 645 / 437 | 2.0 / 0.75 | 2.0 / 0.68 |
| | 2,000 | 21.7 / 0.68 | 4,190 / 1,328 | 29 / 9.2 | 26 / 7.4 |
| | 10,000 | 78.5 / 1.4 | 19,699 / 5,299 | 510 / 48 | 497 / 37 |
| tree | 216 | 3.9 / 0.35 | 685 / 467 | 2.3 / 1.0 | 2.4 / 0.89 |
| | 2,197 | 24.1 / 0.54 | 4,691 / 1,547 | 33 / 12 | 30 / 9.9 |
| | 10,000 | 100.6 / 1.5 | 20,344 / 5,924 | 513 / 65 | 515 / 47 |
| generate loop with two shorts | 200 | 4.2 / 0.47 | 565 / 460 | 2.3 / 1.1 | 2.1 / 0.89 |
| | 2,000 | 27.0 / 1.1 | 2,911 / 1,432 | 22 / 11 | 22 / 8.4 |
| | 10,000 | 87.5 / 2.9 | 15,609 / 5,852 | not measured | not measured |

* **Small designs** keep the straight-line code: below 640 instructions, or where more than a third of the body is
  not repeated. A ladder breaks even at 32 cells (736 instructions), in time to compile and to run.
* **Tiles**: 1,024 to 4,096 results measure the same at 10,000 cells; one tile for everything is 20 % slower.
* **Cache misses** (cachegrind, 2 MB second level, x86-64-v3): none beyond the second level at 10,000 cells once warm, 2.4
  lines per cell at 40,000, all in sequential streams. The time per cell goes from 4.2 to 7.5 ns. Prefetching the cached
  values one or two tiles ahead made it 13 to 25 % slower at 40,000 cells, so there is none.
* **Not re-rolled**: modules with a `vams_env` (the SPICE capacitor's `idt`), memory variables, keyed or port branches,
  contributions to a branch equation under a condition; `eval_point` and the small-signal and noise kernels; with
  `--branch-form` or `--gpu` nothing.
* **Switches**: `VAMSC_REROLL=0` off, `all` whatever the size (tests); `VAMSC_ROLL_TILE=<results>`.
* **Tests**: `unittests/test_reroll.cpp` (bits of every kernel against `VAMSC_REROLL=0`; widths, targets, tiles),
  `tools/reroll/ab_large.c` (the same and the times, for two libraries), a ladder of 200 cells in the IR gate.
* **Conformance** (commit 22d08be, LLVM 18, `VAMSC_REROLL=all`, `run.py --compare-via --via lib`): `verilog-a/` 1,359 fixtures
  through the library, 0 differ from `--run`; `verilog-ams/` 392, one differs, with and without re-rolling (the digital half
  of a mixed design has no compiled form there, VA0902).

Found on the way: an instance whose branch is isolated (`isolateBranches`) on a bit of a vector net was refused
(`tests/run/isolated_bus_bit.va`).

## Before
Every instance was flattened by copying the tokens of its module, renamed; the copy was parsed and analysed. Dev build,
-j1, ms per stage (load about 5):

| | hier | sema | lower | opt | total |
|---|---|---|---|---|---|
| ladder, 10,000 cells | 250 | 65 | 52 | 57 | 434 |
| generate loop, 10,000 | 457 | 92 | 115 | 101 | 770 |
| SPICE netlist, 10,000 cells | 1,137 | 145 | 174 | 101 | 1,567 |
| tree, 11,111 modules | 351 | 83 | 93 | 89 | 622 |

## Design (not built yet)
A **template** is not a new form of a module. It is the first instance of a class of instances: that instance is copied
as tokens and analysed as before, inside the flat module. Every other instance of the class is a **clone**: the flattener
writes only where it stands, and after sema the rows of the template (`HModule`'s tables) are copied for it with their
indices moved. So the rules of the flattener and of sema exist once, sema does not know about instances, and the flat
`HModule` is equal to the one the token path gives, row for row; only the syntax nodes differ (a clone's rows name the
template's nodes, which are the same source text).

    elaborate -> classes -> flat tokens of templates + clone marks -> parse, sema -> instantiate -> flat HModule

* **Layout.** The flattener walks the hierarchy four times (parameters, nets, declarations, behaviour), and a subtree's
  output is one interval of tokens per walk. The rows sema makes from an interval are an interval of every table. A clone
  is therefore at most four intervals per table and one difference per interval.
* **Indices.** An operand that points into the template's intervals moves by the difference. One that points outside is a
  net the ports connect: looked up in the clone's port map (an array). Anything else outside refuses the class.
* **Names** are the only strings: prefix of the clone + rest of the template's name, interned once per declaration.

## What depends on an instance
| | |
|---|---|
| final parameter values | not in the class. A parameter whose value expression is not the template's own (an override in another place) is a *hole*: written as tokens for this clone, in its place. The values of the others are evaluated again from HIR (`evalConst`) |
| parameters that size vectors, bound analog genvar loops, or are read by a check of sema | sema records every parameter whose *value* it reads outside parameter declarations. A clone whose value differs there is no clone: the class is split by parameter values and the flattening repeated |
| generate branches and loops | in the class: the block scopes of the elaborated instance (definition, genvar value) |
| defparams, named and ordered overrides | in the class: where each value comes from, relative to the instance. A value from above the instance other than its own overrides refuses the class |
| paramsets, SPICE models | the paramset scopes of an instance belong to it: same chain, same sources |
| port connections | in the class: which ports share a net, are open, are ground, are bits; discipline of each net |
| disciplines resolved from neighbours | in the class: the resolved discipline of every net |
| aliases (`$analog_node_alias`), `I(<p>)` in an instance, out-of-context declarations, hierarchical names, `%m`, `$simprobe`, `$simparam$str`, `unconnected_drive` | token path (per module, or the whole design where the construct reaches across instances) |
| branches shared by instances (`isolateBranches`) | the accesses of a clone to nets of its ports are derived from the template's; an instance that needs a net of its own is copied as tokens |
| `$mfactor`, geometry | in the class when constant; else token path |
| connect modules | inserted in the source before flattening: ordinary instances here |
| source locations | the template's nodes: the same text. A diagnostic (error or warning) in a flattened hierarchy with clones makes the compiler start over on the token path, whose text is the reference |
| VPI | token path: its object model reads the flat tokens |

`AmirDevice` numbers `ddt$k` by syntax node and token order: it needs the intervals of `HModule`'s expressions as well.

## Migration
1. The token path stays, whole. The template path is taken when nothing above refuses it, per instance.
2. `VAMSC_TEMPLATES=off|on|check`: `check` runs both in one process and compares every column of every table; a difference
   is an internal error. The suites and the conformance run are done with it.
3. Digital modules keep their elaborator (`src/elab`); this uses its result and adds nothing to it.
