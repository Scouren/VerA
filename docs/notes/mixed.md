# mixed: Verilog-AMS mixed-signal designs (LRM chapters 7 and 8)

Branch `mixed` owns `src/mixed/`, `src/hier/` (since the analog-hier track finished: docs/notes/analog-hier.md, VA1300-VA1399), `include/vams/mixed/`, `src/sim/mixed_runner.cpp`,
`include/vams/sim/mixed.h`, `tests/mixed/`, diagnostics VA1400-VA1499 and this note.

## Design: split the design in two, run the halves side by side

A Verilog-AMS design with digital behaviour (processes, continuous assignments,
primitives, `wire`/`reg` declarations, connect modules or connect rules) is split right
after parsing (`mixed::split`, `src/mixed/`: splitter.h lists the files) into two programs, both token
streams with the source locations of the original:

    parse -> mixed::split -> analog program  -> hier::flatten -> items -> sema -> AMIR ...
                          -> digital program -> the digital elaborator (compile-time checks)
                                                and, with --run, the digital simulator

* **The analog program** is the design without its digital behaviour: processes,
  continuous assignments, primitives, tasks, digital functions, named events, the
  declarations of discrete variables, and the modules (and their instances) that have
  nothing analog. Everything after parsing sees an ordinary analog design.
* **The digital program** is the design without its analog blocks (and without natures,
  disciplines, connect rules and paramsets at the top). The digital reference simulator
  (`src/run/digital_*`) elaborates it unchanged: its compile-time checks are the digital
  half's, and its diagnostics are rebased onto the source (`appendRebased`).
* **The links** between the two are variables of both programs, by naming convention
  (all names contain `$`, which no user identifier of these files uses in practice):

  | analog program | digital program | what |
  |---|---|---|
  | `d$mxd` (read for `d`) | `d` | D2A value: an analog block reads a discrete variable or net |
  | `mx$f<k>` in `if (mx$f<k>) s` (for `@(posedge d) s`) | `mx$n<k>` and `always @(posedge d) mx$n<k> = mx$n<k> + 1;` | D2A event |
  | `v` (made a memory variable by `v = v;` first) | `v` | A2D value: a digital process reads an analog variable |
  | `mx$p<k> = V(a);` | `mx$v<k>` (a `real`) in place of `V(a)` | A2D probe |
  | `@(cross(...)) mx$c<k> = mx$c<k> + 1;` | `mx$a<k>` (an `event`) in place of `cross(...)` | A2D event |

  New tokens get real text in a source file of their own (`<mixed>`, `Rewriter` in
  `src/mixed/mixed_impl.h`), so every later stage reads them like source tokens. The
  analog cells are memory variables of AMIR (variables read before they are assigned
  keep their value from point to point), which the runner reads and writes through
  `AmirMachine::acceptedMemory` / `evaluatedMemory`.
* A digital `cross`/`above` without a time tolerance gets 1 ps (5.10.3.1 leaves it to
  the tool), so the crossing is located before it is delivered.

`VAMS_MIXED_DUMP=1 vamsc x.vams` prints both programs as text (a debugging aid).

## Discipline resolution and connect module insertion (`src/mixed/connect.cpp`)

Before the split, `insertConnectModules` rewrites the source (LRM 7.4, 7.7, 7.8, Annex F):

1. Connect rules are read and checked (VA1404): an insertion names a `connectmodule`
   with two ports, one per domain (a port without a discipline is the other side), whose
   directions (its own or the statement's overrides) are in Table 7-2; override
   disciplines exist and are compatible with the module's (3.11.1: same domain;
   continuous ones by the units of their natures); parameters exist; resolution lists
   name disciplines. Two `resolveto` rules for one list: a warning (VA1403).
2. The hierarchy is elaborated (`hier::HierElab`, paramsets included) on a cleaned copy
   (`ddiscrete q; reg q;` declares `q` once, defparams and connect rules dropped).
3. Every net without a discipline takes one from its lower connections, bottom-up: a
   continuous one wins; several of one domain need a `resolveto` rule (the exact list,
   then a list that contains them; `exclude` and no rule are errors); discrete ones join
   without a rule. `//! discipline-resolution detail` (7.4.4.2) also pushes a continuous
   discipline down into the undeclared nets below.
4. A port whose two connections are of different domains gets the connect module of the
   unique matching statement: disciplines exact, else compatible; an output port takes a
   module whose side on the port is an input (input: output; inout: inout/inout).
   Merged (default): one per parent scope, net and statement, named
   `Sig__Module__BottomDiscipline`; split: one per port, `Sig__Inst__Port` (7.8.5).
5. The rewrite: a resolved discipline becomes a declaration in the module; each connect
   module an instance `Module #(params) name (.portSide(name$n), .netSide(Sig));` before
   `endmodule`, on a new net `name$n` of the port's discipline that replaces the actual.
   What a module declares gets its connect module in the module; a net a generate block
   declares gets its resolved discipline and its connect module in the block, right behind
   the net's declaration (`blockPlace`). A connection that names bits (`q[1]`, `q[3:2]`,
   `{q[1], r}`) or, with `split`, one of an instance in a generate block gets a connect
   module per bit beside the instance (`partInserts`). A resolved vector net is declared
   with the range tokens of its own declaration. `wire [1:0] c; ddiscrete [1:0] c;` is one
   net; two different constant ranges are VA0301.

## Digital behaviour and resolution; analog variables as digital events

* Annex F.2.1 step 4.a: an undeclared net that digital behaviour of its module uses
  (processes, continuous assignments) resolves digital: to its discrete children's
  discipline, or with none to the natureless discrete discipline `$discrete` (no
  declaration is written; it is compatible with any discrete side of a connect
  statement). Detail mode does not push a continuous discipline into such a net.
* 7.3.6.1: a digital event control may wait on an analog variable that the analog block
  assigns only under analog event statements; each such assignment is an event (the
  analog program counts it in `v$ev$mxe`, the digital program waits on `event v$ev`).
  Waiting on one assigned outside an event statement is VA1400 (8.5.1).

## Four-state values in analog blocks (LRM 7.3.2)

A constant select of a discrete vector read by an analog block, `r[7:4]` or `r[3]`, is a
cell of its own, `r$mxs7_4` (declared indices), filled with those bits
(`Link::first/last`, `DigitalHalf::readSelect`); so a vector wider than 31 bits can be
read in groupings of at most 31. A bit outside the vector reads as x.

Bits a run-time index names (`d[i]`, `d[i+:4]`) are `$mx$bit(<offset of the lowest bit>,
<count>, <cell>, <xz cell>, ...)`, one pair of cells per 31 bits from the right bound; sema
(`mixedBits`) turns it into selects. A range that depends on parameters has cells by offset,
`d$mxod31` (`u` for a range declared upward): four of them, so bits past 124 read as x.
`mixedLinks` turns offsets into declared indices for each instance and refuses there a whole
read of more than 32 bits, which only the instance's parameters decide.

Every other read of a discrete integer value is `$mx$known(value, xz)` (builtin `KnownBits`):
a *solution* that used a value with x or z bits is an error of the run (LRM 7.3.2); an
iterate that is no solution may use one. A module with such a read carries the run-time
library (`callNNeedsEnv`), in every route.

A digital object read by a hierarchical name (`u1.q`, `g[2].n`, `top.q`) has cells named
`mx$h<k>`; `MixedDesign::hierReads` holds the path and `mixedLinks` resolves it from the
reading scope outward. Analog variables stay unreachable from outside (LRM 6.7.1).

Analog arrays that digital processes read are written element by element (`Link::elem`). A string
variable assigned in one context is read in the other like any variable.

`//! acdyn`, `//! acstim`, `//! noise` and `//! frequencies` work in a mixed design: the
checks are `SmallSignal` (sim/small_signal.h), shared with the analog runner, at the accepted
point with the digital values it has.

A discrete read compared with `===`/`!==` or used as a case selector (or a case with x/z
labels) is read through two more cells, `d$mxa` and `d$mxb`: the a plane (1 or x) and
the b plane (x or z) of bits 0..31 (`Link::plane`, `DigitalHalf::readPlane`). `x === y`
becomes `((xa == ya) && (xb == yb))`; a case becomes `case (1)` with one condition per
label, masked for casez (z on either side) and casex (x or z). Literals give their planes
as numbers. An x or z literal anywhere else in an analog block is VA1400.

A paramset instance is, in the digital program, an instance of the module the paramset
leads to (without its overrides); a module a paramset leads to stays in the analog
program.

## Real-valued nets (`wreal`, LRM 3.7, 6.5.3)

`wreal` is no discipline of the design: such a net is a 64-bit net of the digital
program (`wire [63:0]`, a port declaration takes the range too) that carries the bits of
the real: every continuous assignment to it gets `$realtobits(...)`, every digital read
becomes `((^w) === 1'bx ? 0.0 : $bitstoreal(w))` (undriven: 0.0). The analog program
drops its declaration and reads it through a real cell (`MixedDesign::wreals`: the
runner reads the bits as a double). Not done: `wreal x = 2.5;` (the parser), a `wire`
or `tri` joined to a `wreal` taking it over (3.7:1001).

## The mixed-signal runner (`src/sim/mixed_runner.cpp`, part of `vamssim`)

`runMixed(Device&, AnalogCells&, MixedLinks, Testbench, MixedOptions)` knows the analog
half as a `Device` (sim/device.h) plus its memory cells, and the digital half as a
`DigitalHalf` (time slots, reads, writes, named events). `src/mixed/run.cpp` adapts the
AMIR interpreter and `dig::Sim`; a compiled testbench can adapt its own halves.

Semantics (VerA's, `research/interfaces.md` 5.1; LRM 7.3.6, 8.4, 8.5):

* A solution is tentative until the analog time moves on: digital activity at the same
  time solves the point again from the same accepted state. It becomes final (printed,
  accepted, its A2D values written into the digital half at its tick) when the next
  solve is at a later time, and at the end.
* Points: the declared `//! time`s, plus a point at every digital time at which a value
  the analog block reads changed (an implicit D2A point, 8.4.7). Digital activity at or
  before the first time settles into the DC point (8.4.2). A `wave` is piecewise linear
  between the declared times.
* When the digital half reads analog values (probes, analog variables, analog events),
  the analog half also solves at every digital event time before the digital half runs
  it (Figure 8-7's conservative half), and at device breakpoints.
* A2D events (a digital `cross`): an analog counter above the last final solution's is
  delivered as a named event at the tick nearest the solution, never before the digital
  time, once per step. A located crossing (`retryAt`) cuts the step (16 cuts at most).
* D2A events (`@(posedge d)` in an analog block): the flag is 1 for the solution(s) at the
  first time after the event, else 0.
* A `psweep` point is an analysis of its own with a fresh digital half; `//! sweep` is
  refused (77).
* Region 3b (8.5.1, analog3): the solve a slot's digital activity causes runs inside the
  slot, after its active, inactive and non-blocking update events and before its
  `$strobe`s and `$monitor`s (`DigitalHalf::setMacroProcess`, `Kernel::macroProcess`,
  called by `EventQueue::runUntil`), so they see that solution. A solution whose probes
  (a digital read of `V(...)`) changed makes an empty slot at its time
  (`DigitalHalf::touch`), so `$monitor` also reports at analog-only solutions (8.4.3.2).
* `%r` (9.4.7) is a conversion of the digital formats of a Verilog-AMS design
  (`LogicFormatContext::engineering`, `Kernel::vamsFormats`).

A design is split only when it has digital content (processes, continuous assignments,
primitives, `wire`/`reg`, named events, connect modules or rules). An analog hierarchy
without any still goes through discipline resolution (which may insert connect modules,
and then it is split); otherwise it continues unsplit, so SPICE primitives and `//! spice`
netlists stay with the flattener.

## Legality rules (VA14xx, `Splitter::checkModule`)

VA1401 a variable assigned in both contexts; an `output` or `inout` argument of an analog
function or a task, the seed of a random function and the target of `$fgets`, `$sscanf`, ...
are assignments (LRM 4.7.2.3). VA1400: a contribution, an analog operator
(`ddt`, ...), an analog function or an analog-only system task in a digital process; a
digital event control that waits on a continuous net, a continuous variable or a probe;
a contribution under a digital event in an analog block; a discrete bit grouping wider
than 31 bits read by an analog block; a continuous assignment to a continuous net; a
primitive terminal on a continuous net; an expression as the actual of a continuous
port; a number with a scale factor in a digital delay; a source with only connect
modules; a `wreal` with two continuous drivers (6.5.3) or on a port whose actual is not a
`wreal`, `wire` or `tri` (3.7); a digital format with `%r` and too few arguments (9.4.7).
In an analog block: a named-event trigger outside an analog event control (5.10.4);
a digital statement (fork, wait, forever, delay, procedural assign/force, disable); a call
of a digital function; an analog assignment to a reg, time variable or net; an input or
inout port of a variable type. These rules also run for a Verilog-AMS design that is not
split (`mixed::check`).
`-> ev;` under an analog event is counted in `ev$mxe` and triggers the digital `ev` (A2D).
Primitive terminals get connect modules like ports: their discipline is the
`default_discipline` in force (3.9), their names and directions those of 7.8.5.1
(`out`, `in1`.., `out1`.., `source`/`drain`/`gate`, ...; enable gates `out`, `in`, `en`);
an unnamed primitive is `prim<k>`. Gate arrays are not bridged per element yet.
In the analog program a net declaration is `wire names;` (no type, strength, delay or
range: what the analog half reads of a discrete net goes through its cell), and
specparams go.
`hier::Flattener::compatible` (VA1301) now follows the Units Value Rule (3.11.1):
continuous disciplines whose natures have equal units are compatible. Three IEEE 1364 rules the digital elaborator does not check yet are checked
here until it does (`checkPullStrength`, `checkSpecify`: pullup strength side, parallel
path with several terminals, a path delay of 4, 5, 7.. values).

## Hooks in other tracks' files

| File | Hook |
|---|---|
| `defs/tokens.def` | keywords `connect`, `resolveto`, `merged`, `split` |
| `defs/ast_nodes.def` | `ConnectRules`, `ConnectInsert`, `ConnectPort`, `ConnectResolve` |
| `defs/diagnostics.def` | VA1400-VA1404 (docs in `docs/diag/VA14xx.md`) |
| `src/parser/parser.cpp`, `parser_impl.h` | `connectmodule` parsed as a module; `connectrules` -> `parseConnectRules` (in `src/mixed/parse_connect.cpp`) |
| `src/driver/compilation.cpp` | `mixed::wantsSplit` / `mixed::split` after parsing; `mixed::digitalOnly`; the emit refusal `mixed::digitalHalfDropped` |
| `include/vams/driver/compilation.h` | `Compilation::mixed`, `Compilation::mixedWhole` |
| `src/run/run.cpp` | `runTestbench` hands a split design to `mixed::runMixedDesign` |
| `include/vams/ir/amir_machine.h` | `acceptedMemory()`, `evaluatedMemory()` |
| `include/vams/sim/scheduler.h` | `nextTime`, `runUntil` (`run` is `runUntil(UINT64_MAX)`) |
| `src/run/digital_kernel.cpp`, `digital_sim.h` | `Sim::start()` split out of `Sim::run()` |

The compiled path keeps a design whole when an IR dump or `--emit` is asked for and the
whole design gets through it (`wantsSplit` probes it); otherwise the back end refuses the
digital half with VA0902.

## Tests

`tests/mixed/` (rules, a sampler run, connect module insertion with a generated-name defparam). `tests/sema/parsed_not_analyzed` became a `.v`
file (the compiled path's "not implemented" list is Verilog's now), and the digital half
of `tests/sema/mixed_signal.vams` moved to `tests/mixed/rules.vams`.
