# The device output: `--emit=core`

A model for a circuit simulator, as LLVM IR text or, with `--shared`, as a [library](#as-a-library). Numbers in, numbers out: no library to link, no `malloc`, no thread, no file, no global that
is written. It is to replace the contract library ([outputs.md](outputs.md)).

## As a text

For a simulator that has an LLVM of its own, such as the LLVM 22 inside Zig 0.17.1:

    vera --emit=core --name=diode -o diode.ll diode.va
    zig cc -Wno-override-module -target x86_64-linux-gnu.2.17 -mcpu=x86_64_v3 -O3 -c diode.ll

The object has the symbols `vera_v15_<name>__<entry>` and no other. `runtime/vams_core.h` is the interface in C. The text names no machine, no path and no date; the same source
gives the same bytes. Vectors are of 4 doubles at most, which every target splits as it must; `fma` is called by that name, so ask for a processor that has it. So are `memcpy` and `memset`,
which LLVM calls for a few hundred bytes and more.

## As a library

    vera --emit=core --shared --name=diode --values --messages --target-cpu=x86-64-v3 -o diode.so diode.va

One run, one file, and nothing on the machine but VerA: its own LLVM compiles the text, and the `ld.lld` that a release and the Nix packages carry links it (elsewhere: on the `PATH`, or where
`$VERA_LD_LLD` says). With `--values` and `--messages` their entries are in it too, compiled beside the device (`-j3`: at the same time), from the same files with the same macros.

* **It stands alone.** It needs no other library and no symbol of the process that opens it, not even the C library's `memcpy`; nothing runs when it is opened; it lies at any address, and
  calls its own entries even beside another library with the same names. What can be seen of it are the entries that the texts have, and no other symbol.
* **The processor is always named.** A library is kept and opened on other machines, so without `--target-cpu` there is none: an error says so. The name is one of LLVM's (`x86-64-v3`, `znver4`,
  `neoverse-n1`), and features may follow, each with its sign: `x86-64-v3,+avx512f,-fma`. `native` is the processor VerA runs on, with all it has. The library does not ask which processor opens
  it: one that lacks an instruction stops at it (`SIGILL`), so name one that all your machines have.
* **The file is whole at any time.** It is written beside its place and renamed: of two runs that make the same file at once one wins, a program that has the old one open keeps it, and where the
  disk is full the old one stays and the message says why. The link uses the folder for temporary files (`$TMPDIR`).
* **What the processor lacks is refused** (`VA0903`), by name: a model with an exponential needs `fma`, which plain `x86-64` does not have. So is a processor or a feature that
  VerA's LLVM does not know, `x86_64_v3` for instance: that is Zig's spelling. And one that cannot carry the code at all: on x86-64 it takes 64 bits and SSE2, which
  `i686` and `x86-64-v3,-sse2` lack.
* **The arithmetic is the text's.** It allows no contraction of `a * b + c` and no other freedom, so the library has the numbers that any LLVM makes of the text, to the last bit.
* **The optimiser** is LLVM's own at `-O2` (`default<O2>`), not the shorter list of passes that kernels of the other outputs get: the entries give the kernels constants, which only a pass over the
  whole module carries into them. With the short list one element of BSIM4 alone takes a third more instructions.
* **On 64-bit ARM** VerA's tests make a library, open it and run it. Eleven models, BSIM4, PSP103 and HiSIM2 among them, have the numbers of x86-64 there to the last bit, tried under an emulator
  with libraries made by LLVM's own tools the same way.
* A [kernel by shape](#kernels-by-shape) is a text alone: it links with its model.

`--depfile=diode.d` beside `-o` writes a rule of make with every file the output was made of: the source, what it includes, and the shape of a kernel.

## The entries

| Entry | |
|---|---|
| `layout` | constant data: how many unknowns, rows, charge sites, state cells; the order of `linearize`'s outputs; the noise generators; which unknowns are flows |
| `initialize`, `set`, `set_simparam`, `finish` | a card: doubles without a pointer, copied by `memcpy`. `finish` computes dependent defaults and checks ranges; finished again it is the same |
| `prepare` | what the card, the temperature and what `$simparam` reads decide of the whole model's evaluations, computed once into `card[word_count + 1 ..]`, where a kernel has its table (the word between is the simulator's): `prepared_words` of the layout in all. Before `linearize`, `linearize_static`, `accept` and `limit` of the model. A card that kernels alone read needs neither the call nor the words |
| `value`, `same`, `instance` | a parameter as the model uses it; whether two cards are one, by their values, whichever of them were given (where a model asks that, by what it works out of it); an instance's field by name: `mfactor` and, in a model that reads them, `$abstime`, `$static` and those of [Events](#events) |
| `collapse` | per unknown the lowest one that this card's shorts join it with; a bit for each at ground |
| `dc_pattern` | per row the unknowns its current depends on with this card, and what the card joins them with: a gate without leakage has none |
| `linearize`, `linearize_static` | currents, partials, charges and theirs, times `mfactor`; at an `iterate` the currents carried there. `_static`: the first two |
| `accept` | the state after a point. Nothing else changes it |
| `watch` | of a model that waits for something (`watch_count`): what, as numbers ([Events](#events)) |
| `noise` | per generator its density at 1 Hz, then its exponent, in the order of the source. Of a table over frequency (`noise_table`, `noise_table_log`) the first is the factor of its knots |
| `noise_knots` | of a model with such a table: how many knots it has with this card, and the frequency and the density of each, ascending. A table of a file that cannot be read has no generator: `omitted` names it |
| `names`, `values` | the output variables of the source that state a unit (`(* desc = "...", units = "S" *) real gm;`) and an evaluation that writes them: currents, charges, powers and their slopes are those of all `mfactor` devices. With `--values` alone, an object of its own, so that no evaluation of a run carries them: `vera --emit=core --values -DINSIDE ...`. It links only with a device made of the same files, whatever macros either was made with (`<name>__card_<hash>`) |
| `messages`, `say` | with `--messages` alone, an object like that of `--values`: the text of each `$strobe`, `$display`, `$write`, `$monitor`, `$debug`, `$info`, `$warning`, `$error` and `$fatal` as one format, and, from the inputs of `accept`, the numbers in those that the point reaches, in their order. The simulator prints them. So what a source prints costs an evaluation nothing. `when` has `VAMS_CORE_ONCE`: it stands under an `@(initial_step)` or in an `analog initial` that the device runs at every evaluation, and is to be printed at the first point alone |
| `limit` | from an iterate and the point before, the point that the calls of `$limit` allow |
| `seed` | where a cold start begins, for the unknowns of `seeds` |

`linearize`, `linearize_static`, `limit` and `accept` take the elements of a chunk four at a time and three as four, whatever its `width`, and one or two alone, with the same bits (but where an
evaluation is lost: beside a current that is no number a partial may be 0 in one and no number in the other). An element of many of one card costs about half of one alone.

The evaluating entries return flags: 2 `$fatal` or an evaluation that failed (its outputs are NaN), 4 limited, or an iterate that the model takes for no solution (`$discontinuity(-1)`, LRM 9.17.1), 8 `$finish` or `$stop`. No entry looks whether its outputs are
finite, for that took small devices a fifth of their time; in a kernel one potential that is no number makes all currents no numbers.

* **Unknowns**: the ports, the internal nets, one per branch flow that is an unknown, one per `ddt` that is no charge of a node. The flow of a branch that the card alone
  switches between a short and a current is none (`directBranches`, as in OSDI libraries).
* **A row has a current** only if something but a charge adds to it. **Charge sites** are the rows' charges; one whose charge is another's with the sign turned shares its site.
* **`c * ddt(v)` with a `c` that depends on the bias** has no charge that is a function of the potentials. The charge is kept in the state: `q = q_before + c (v - v_before)`, as SPICE integrates
  such a capacitance (`core_charges.cpp`). Where the derivative enters anything but contributions, it stays an unknown.
* **What `$simparam` reads is a number of the card**, like a parameter: after `set_simparam` (another `gmin`) come `finish` and `prepare` again.
* **`$mfactor` is no number of the card**: instances of one card may differ in it, and what depends on it is computed at every evaluation.
* **A partial is declared where it can be something**: the equation of a branch that only potentials are contributed to, one of them always, has no place for its own flow.
* **`bounding_states`**: the three states that a step is bounded by. A model that adds up a gate's charges from point to point keeps them in its state and gives each to a `ddt`, alone or beside other terms;
  the sum at a node would hide them. Where a model does not have exactly three such states: 255.
* **`constant`**: 1 if one evaluation at 0 says it all while the card and the instance's fields (`mfactor`, `$abstime`, `$static`) stay: each output is that value and the partials times the unknowns, nothing is
  kept from point to point, and the flags are the same at every point. A current that jumps where a voltage passes a limit, or a `$fatal` there, makes it 0. The time and the other fields may enter anything:
  the simulator writes them, and evaluates again. `$strobe` and `$error` do not count. A sum that the source collects over a loop is not seen to be a straight line and gives 0: that costs time, never an answer.
* **`return_row`**: the unknown that most of the source's contributions of a charge name second (`I(g, s) <+ ddt(q)` counts for `s`), whatever the card does with them; 255 where none does or two have the most. A MOS model's
  source: the node whose charge is what the others lack, by which SPICE bounds no step. A kernel says its own number of the unknown that the card joins it with.
* **A slope at the end of a domain is 0**, `sqrt` at 0 V, a power below 1 there, `asin` at 1: a circuit starts at 0 V.
* **State** is what a variable keeps from one point to the next and somebody reads there, not each variable that is assigned.
* **Set by name**, letters of any case: `set` parameters, their aliases and the elements of parameter arrays (`c[3]`, also as `cZ5b3Z5d`); `set_simparam` what `$simparam` reads, also in a parameter's default, and `$temperature` in kelvin. Status 1 there: the
  model does not ask for it. Before the simulator says otherwise: 300.15 K, `gmin` 1e-12, `tnom` 27, `reltol` 1e-3, `abstol` 1e-12, `vntol` 1e-6.
* **`unknown_names`**: a net's name, `flow(a,b)` of a branch whose flow is an unknown, `ddt0` of a derivative that is no charge of a node, `absdelay0` of a delay line.
* **`copies`**: 1 where one device with an `mfactor` of m is m devices side by side, its inner unknowns too: in its currents, charges and noise, in what `accept`, `limit` and `watch` say of it and in its
  flags. Not in what it shows: an output variable or a text of the source that reads `$mfactor` (the noise referred to the input, in PSP) is in `values` and `say` that of all m together, where m devices would
  show one's each. 0 where the model reads `$mfactor` for anything else, or branches by it.
* **`rejects`**: 1 where the source can call `$discontinuity(-1)` (LRM 9.17.1) with some card, by which a model says that this iterate is no solution: `linearize` and `linearize_static` then return the flag 4. A model that
  limits by itself does it, with currents that are not those of the given potentials but, say, of the tangent at a limited one. A simulator that does not look accepts such a point as soon as its steps are small, and nothing
  tells of the wrong answer. The flags are one word for the chunk: evaluate an element alone to know whose it is. With 0 nobody has to read them for that; what `$limit` does is the business of `limit`, not of this byte.
* **`remembers`** says who reads the state: 0 the model has none, 1 no output of `linearize`, 2 charges and their partials alone, 3 a current or a conductance, or what decides whether there are numbers at all (a
  `$fatal`, how often a loop runs). 1 holds for every card: BSIM4 reads a variable wherever `igcmod` is not 0 and assigns it for 1 and 2, but makes 0 of any other number before, and that is seen, for one integer
  parameter at a time. 3 is also the answer where the compiler cannot follow it: a read that only two parameters together rule out, a state that the module reads back through a flow it has contributed itself
  (`core_remembers.cpp`).
* **`idt(x, ic)`** is an unknown y of its own with `y - ic` in its row where the instance field `$static` is not 0, else `-x`; its charge is y in both. The simulator sets the field to 1 where time stands still (an
  operating point, a DC sweep, the start of a transient) and to 0 where it runs, which every small-signal analysis does too. Without an `ic` there is no such field: the row is `-x` with the charge y. The Laplace
  filters are nets in the same way, `idtmod` is refused.
* **Text is the simulator's** (`say`). A card at which the model calls `$fatal` or `$error` with every unknown at 0 is refused by `finish`, which runs that part of the module and nothing else; what the card alone decides of them no evaluation asks again.
* **Refused by name** (`VA0908`): what needs the run-time library, `ac_stim`, string parameters, a string that is computed. An unknown function `$name` is an error here (`VA0636`), also with `-w`: elsewhere it reads 0. An
  unknown task does nothing, with the warning that it has everywhere.

## What a model asks the simulator

Every function whose answer hangs on the analysis or on the simulator. What the device answers by itself it says in a warning.

| In the source | In the device |
|---|---|
| `analysis("noise")` and no other name | needs nobody: 1 in the entry `noise`, 0 in every other, so 0 at the operating point of a noise analysis too. In a model with the field `$analysis` it goes by that, and is 1 there |
| `analysis()` of other names | by two fields of the instance. `$static`: 1 where time stands still. `$analysis`: 3 `dc`, 4 `tran`, 5 `ac`, 6 `noise`, 2 `nodeset` (`enum vams_analysis` in `vams_sim.h`; 3 before anybody says), for the operating point of that analysis as for the analysis itself. So the answers are those of LRM table 4-22: at the first point of a transient `static`, `ic` and `tran`, at each later one `tran` alone. `nodeset` is 1 where the simulator writes 2, and then none but it and, by `$static`, `static`. A name that the table does not have is 0 |
| the same where only output variables hang on it, and no state between | no field. Such a variable holds what it would hold in an operating point at these potentials, whatever the analysis is: HiCUM has its values to be shown under `analysis("static")` |
| `@(initial_step)`, `@(final_step)` | the first `accept`, and the one with the field `$final`; with names, `$analysis` too ([Events](#events)) |
| `$abstime` | the field `$abstime` |
| `$temperature`, `$vt` | `set_simparam`, 300.15 K before |
| `$simparam("name")`, `$simparam("name", x)` | `set_simparam`, any name that the source has. Before the simulator says it: the values above; x; without an x a fault: the card is refused, or, where only an evaluation comes to it, that gives no numbers. In the default of a parameter a name that `vera --run` does not know either (it knows `gmin`, `tnom`, `reltol` ...) is its x for good, with the warning `VA0912` |
| `$simparam("iteration")` | refused (`VA0908`): nothing says which iterate an evaluation is |
| `$param_given` | whether the card has the parameter |
| `$mfactor` | the field `mfactor` |
| `$port_connected` | 1, with the warning `VA0912` |
| `$xposition`, `$yposition`, `$angle`, `$hflip`, `$vflip` | 0, 0, 0, 1, 1, with the warning `VA0912`; a parameter of the card after an `aliasparam` |
| `$simprobe` of another instance | its third argument, with the warning `VA0912` |
| `$limit`, `$bound_step` | [Limits](#limits), [Events](#events) |
| `$discontinuity(-1)` | `rejects` |
| `$discontinuity`, `$discontinuity(0)` and of a higher degree | nothing but what an event sets with it or without, `jumped` ([Events](#events)). A call that runs by no event has the warning `VA0913` |
| `ac_stim`, `$random` and the distributions, `$test$plusargs`, `$value$plusargs`, `$table_model`, files, `$simparam$str` | refused (`VA0908`) |
| `$realtime` | an error in analog code everywhere (`VA0318`) |

A waveform that the operator keeps, `transition` and `slew`, follows its input in a small signal around a point (LRM 4.5.8, 4.5.9). So a model with one of them has the field `$analysis` too: where it says 5 or 6 and `$static` is 0 the
output is the input and its slope 1.

## Events

The simulator has the time and the steps; the device never rejects one. It says what it waits for, and its state changes in `accept` alone: every iterate of a point sees what the last accepted point left. So an event happens at the
accepted point, and what the source does there is seen from the next evaluation on.

**`watch`** has the inputs of `accept` and writes `watch_count` columns, listed in `watches` by kind and site. None is times `mfactor`.

| Kind | |
|---|---|
| `VAMS_CORE_LEVEL` | of a `cross` or `above`: below 0 what is missing, at 0 and above the event is there. The step has to end where it comes to 0 from below. Minus infinity: nothing to come |
| `VAMS_CORE_TIME_TOLERANCE`, `VAMS_CORE_VALUE_TOLERANCE` | how far behind it the step may end, where the source says so; 0 or no column: the simulator's choice |
| `VAMS_CORE_UNTIL` | the next time after `$abstime` at which the model wants a point: a `timer`, a corner of a `transition`. Infinity: none. One column for all |
| `VAMS_CORE_LONGEST` | the longest next step (`$bound_step`), or infinity |
| `VAMS_CORE_DELAYED`, `VAMS_CORE_DELAY` | of an `absdelay`: its input, and by how much it is delayed |

**Fields** that a simulator writes, for the models that have them:

| Field | |
|---|---|
| `$abstime`, `$static` | the time of this point; 1 where time stands still |
| `$landed`, `$landed1` ... | bit k: this point was put where level k is reached, so count it, though the solution may lie a hair short of it. 52 levels a field. The device then stands on no side of the level until a point is accepted away from it |
| `$final` | 1 in the `accept` of the last point of an analysis (`@(final_step)`) |
| `$delayed0`, `$ahead0` ... | of a delay line, below |

**A point, then**: solve; ask `watch`; where a level has come to 0 by more than its tolerance, or `VAMS_CORE_UNTIL` of the point before was passed, take the step back and solve at that time; else `accept`. The state number `jumped` is 1
after an `accept` in which something happened, else 0: the solution goes on from another place, so integrate the next step as the first one, and start it small. A model that only asks for points (a `timer` with nothing to do)
has neither a state nor `jumped`.

* **The first point** has nothing before it: `@(initial_step)` and `analog initial` run, and `above` is there or not, at each of its iterates.
* **`zi_*`** samples its input at the accepted points that end at `t0 + k T`: `VAMS_CORE_UNTIL` asks for them, and for the end of the ramp that `tau` gives. An accepted step over more than one of them is a fault. The coefficients
  have to follow from the card. What such a filter does by frequency is no conductance and no capacitance: `no_small_signal` is 1, and a simulator refuses `.ac`, `.noise` and the periodic analyses of that
  device (`vera --run` has H(z) there).
* **`transition`** keeps up to eight ramps, under way and to come; with a delay that is always 0, one. A ninth is a fault.
* **A fault in an event** (`$fatal`, an index out of range, a ninth ramp) stays in the state: each evaluation from then on gives no numbers and the flag 2.
* **`absdelay`** is an unknown y with the row `y - $delayed - $ahead * input`, one of `delays`. The simulator keeps the input's waveform (`VAMS_CORE_DELAYED` at each accepted point) and says what it was `VAMS_CORE_DELAY` ago, as far as accepted points
  tell, and the share that the present one has where the delay is shorter than the step. At an operating point `$ahead` is 1. In a small-signal analysis the line's gain is `exp(-j omega delay)` in place of `$ahead`.
* **`cross` and `last_crossing` at a point where nothing moves** (two accepted points at one time) see no crossing.

## Limits

The clamps are ngspice's: `pnjlim`, `fetlim`, `limvds`, `steplim`. A call has the algorithm's arguments, then a sign (the clamp runs in its frame, as SPICE's `type`), then the value a cold start
begins at. The arguments are those the model computes at the point before. In the order of the source each call moves the second node of its branch with all that the calls before have tied to
it, or the first one's side where a port hangs on the second. Ports stay, but for the bulk of a MOS transistor. `fetlimds` on both gate legs, `limvds` on the channel and `pnjlimds` on both bulk
legs are one ladder, as in SPICE's loads: the leg that conducted is limited, then the channel, then the leg of the bulk that conducts now. A call that no point can meet beside the ones before it
limits nothing, and is named (`VA0909`); solutions are the same. `linearize` takes `$limit` for its first argument: it is given the limited point.

A cold start: the branches with a value to begin at, and the junctions at their critical voltage, from ground or the lowest port at 0 V.

## Kernels by shape

    vera --emit=core --shape=bsim4va_bench.shape -o bsim4va_bench.ll bsim4va.va

A model asks at every call what its card answered long ago. A *shape* is a few cards that answer alike; for it `--shape` makes a **kernel**: the model as one straight line, without a branch, a table
or a loop, on 1, 2, 4 or 8 elements at a time. BSIM4 with its charges and all partials is 1,555 operations, PSP103 3,941, BSIM-CMG on ASAP7's cards 2,226.

    model bsim4va          the model, as --name gave it
    kernel bsim4va_bench   the kernel's name in the symbols
    reference s            the terminal without a row and a column: minus the others' sum
    units                  numbers of the card that are 0, 1 or -1 on all cards and their neighbours are folded; `flags`: decisions alone,
                           among them that an exponent is a small whole or half number
    card                   then its lines, a card or more
    temperature 300.15     kelvin
    gmin 1e-12             what $simparam answers, by its name
    p toxe 1.8e-9          a parameter

A neighbour is the card with each given number that is not whole 2 to 6 % aside and the temperature by 3 K, two for a card: what is 1 by chance, `0.5 * (1 + (c / l)^e)` where both cards have l = c, stays a
number. The cards are finished by the model's own set-up code. A shape made of one card serves almost nobody: take two that differ in all that varies in a circuit.

The kernel's text has `layout`, `dc_pattern`, `linearize`, `linearize_static`, `accept`, `limit`, `seed` and `noise` under its own name, over the unknowns that the shape leaves, and

| | |
|---|---|
| `example` | writes a card of the shape, finished: the model's words |
| `admit` | from a finished card the kernel's table, and whether the kernel is this card's |

| `window` | on the host: one instance at one step of a window of time steps (`vams_core_window_args`), limited against the point it was last evaluated at, evaluated there, currents and charges carried back to the iterate. For kernels without state whose unknowns are their terminals; in the others it traps |

* **For a graphics card**, `--gpu=nvptx64[:sm_75]` beside `--shape` gives the image as a text of its own: one entry `<kernel>_window`, `vams_core_window_args` by value with pointers into global
  memory, element = `ctaid.x * 128 + tid.x`, everything inlined, no contraction that is not written. It has the bits of the host's `window`.
  `--gpu=amdgcn` gives the same for AMD's cards: an `amdgpu_kernel` with the arguments as its one parameter, a struct; element = `workgroup.id.x * 128 + workitem.id.x`, launched in groups of 128. The image
  says so to the driver (`amdgpu-flat-work-group-size`), which gives each thread the registers for it: with larger groups the behaviour is undefined (LLVM, AMDGPUUsage).
  A test runs both images on a processor, with the bits of the host's; NVIDIA's has run on a card, **AMD's has not yet**. `zig cc -target amdgcn-amdhsa` of Zig 0.17.1 refuses every text
  (it names both wave sizes); its Clang takes it: `zig clang --target=amdgcn-amd-amdhsa -mcpu=gfx1100 -nogpulib -O3 -c`.
* **What `admit` asks**: a decision of the card between two ways to meet the bias, a number that was folded, a turn of a loop. One differs: false. A decision between two numbers (`if (x < 34) y = exp(x);`,
  a clamp, whether a parameter was given) is none of the shape: `admit` works out both and the table gets what this card chooses. It refuses also a card with an entry that is no finite number where the
  shape's cards have one, and one at which the kernel has no number at a fixed point.
* **The table** stands one word behind the model's card (`card[words + 1 ..]`). With `mixed` it has four numbers an entry, a card a lane.
* **It links with its model**: the noise, the cold start and the pattern at DC are the model's own at the merged unknowns' potentials. The symbol `vera_v15_<model>__made_<hash>` stands for the source
  and the compiler; a kernel asks for the one it was made with, so another model's text fails at the link.
* **The numbers are the model's by a tolerance**, not to the bit: 0 times anything is 0, divisors share a reciprocal, products go into sums (`fma`), the exponential and the logarithm are ones
  without a table, within 1.1 ulp. The bits are the same at every width and in every lane. A voltage that is no number makes every current one that is none.
* **Refused by name**: a loop that the bias ends unless 100 turns end it too, an index that depends on the bias, integers that do (a quotient, a remainder, a power, bits), a voltage source, an inductance, a branch that the bias switches between a potential and a flow, a flow that is read before all
  of it is contributed, `$fatal` where the shape reaches it.

How (`src/backend/straight/`): the module's control flow is run on the cards with expressions for values (`walk.cpp`), decisions of the card taken and written down where the
bias is met behind them and else worked out both ways, those of the bias as choices, loops unrolled. The expressions are a graph where equal ones are one (`graph.cpp`). Unknowns that the cards short become one, and potentials are taken against the reference (`kernel.cpp`). The partials come
by eliminating the vertices with the fewest products first (`partials.cpp`); each partial carries the choices it has passed, so that what an arm not taken computes, infinity or no number, meets no
zero. For that every value knows under which choices the source computes it. The clamps of `$limit` are choices too (`limit.cpp`). `emit.cpp` writes the nodes in the order in which a machine with an endless window would begin them: a processor looks some 200
instructions ahead, less than one chain of roots, divisions and exponentials takes, and in the order of the outputs one chain stands behind the other. It is a fifth of the time for the same arithmetic. No name of a
module, a parameter or a node stands in any of it.

## How it is made

`src/backend/core.cpp`. The kernels are those a GPU's thread has (`emitGpuLaneKernels`: no run-time library), made by LLVM's builder and printed, with
derivatives four in a vector, or four elements in a vector (`wfv.cpp`: every branch of the bias under a mask; what the card alone decides, loops and the variables in them too, is one branch and one number for all four; `core_four_entries.h`, `core_limit_four.h`), the noise in a kernel of its own (`linearize` computes none), slices that only ask what a card shorts or refuses, what the `$limit` calls read, what state a point leaves, and one load for an element of a parameter array. The entries are written by hand as IR over
tables (`core_entries.h`, `core_limit_entries.h`), once for every model; which nodes a limit moves is decided in `core_limit.cpp`. `portableIr` (`core_text.cpp`) takes out of the print what names a machine or what LLVM 22 does not read (`f0x...`, `+inf`). The whole is
parsed again, verified, and searched for calls without a body.

## Held to

* `vera-test --exe-vs-run`: every testbench of `tests/` whose module this output takes, driven through it (`./model --device=core:...`), has the numbers of `--run`. The device is the library of `--shared`.
* The library beside `zig cc -shared -nostdlib -fPIC -O3` of Zig 0.17.1 on the three texts, for `x86-64-v3`: 59 models, 30 random cards, 5 points of 64 elements in parts of 1 to 45, every entry:
  no number differs in a bit.
* `unittests/test_core.cpp`: the library and what it asks of its process; limits beside SPICE's rules written out, charges along accepted points, a batch in parts; a kernel beside its model; the same kernel from a device with other names.
* `tools/core_kernel.py LIBRARY.so MODEL KERNEL KERNEL.shape`: a kernel beside `linearize` of its model on 5,000 points, half of them with ties, and on random cards near the shape's that `admit` takes:
  within 1e-12 of the largest number of its plane, or within ten times what the model moves by with the last place of its inputs; each width, `mixed` and parts of a chunk by bits.
* `tools/core_card.py LIBRARY.so MODEL KERNEL KERNEL.shape KERNEL.ptx`: the image on an NVIDIA card beside the host's `window`, bit for bit. On an RTX 3070, 17 of the simulator's shapes, 20 random windows
  each, 1.9 million numbers: none differs.
* `tools/core_shapes.py MODEL.va CARDS OUT --cc "zig cc"`: shapes for cards that no kernel takes. The first card gives one; what the `admit` of its kernel takes is served; and so on, the
  card with the most devices first. Hold each kernel to its model with `tools/core_kernel.py` before it is used.
* `tools/core_compare.py MODEL.va OURS.so THEIRS.so [--idle]`: a device beside another compiler's on random cards, points and iterates, along accepted points. Against VerA 0.23.0, 200 cards of 20 points:
  `resistor`, `capacitor`, `inductor`, `kinduc`, the four controlled sources and the ideal switch have the same bits. On 40 random cards near the defaults (four parameters or so
  by up to a factor of 2) of 8 points, the 52 of the simulator's models that come out and take their default card: currents within 1e-12, but for `hisimsotb` (2e-9), one of 1e-27 A of `hfet1`, and cards of
  `mesa` that move its threshold by tens of volts; charges and partials the same but for the rounding of what cancels; limited points and cold starts the same bits, but for `vdmos`, whose third limit no
  point meets.
