# Implementation-defined choices

The standards leave some things to the tool: the order of processes that
wake at one moment, what an infinity becomes in an integer, what `idt` is
without an initial condition. A model that relies on one of them behaves as
its tool chose, and another conforming tool may choose differently. This page
is what VerA chooses, so you can tell a portable model from one that works
only here. `--run` and compiled programs make the same choice everywhere.

Clauses marked § are the Verilog-AMS LRM's; those of IEEE 1364-2005 say so.
The project's own record, which the tests hold the program to, is
[`docs/standard.md`](https://github.com/Scouren/VerA/blob/main/docs/standard.md),
and [`docs/conformance/`](https://github.com/Scouren/VerA/tree/main/docs/conformance)
audits both standards clause by clause. What VerA accepts although a standard
forbids it is a warning instead ([Diagnostics](diagnostics.md#the-groups)).

## Analog models

### Numbers

| Point | The standard | VerA |
|---|---|---|
| a real beyond the range of an `integer` | rounded (§4.2.1.1); no word about the range | the nearest integer of 32 bits: 1e300 gives 2147483647, NaN gives 0 |
| ... as the value of an integer parameter | silent | a whole number keeps its low 32 bits, so that 4294967295 is the pattern of −1; from 64 bits on as above |
| a comparison as a number | 0 or 1 (§4.2.1) | an integer with a sign: `-5 * (a > b)` is −5 |
| `` `P_Q `` and `` `P_K `` of `constants.vams` | the values of 1998 unless a macro asks for others (Annex D.2) | the same; `$vt` uses the exact values of 2018. The two differ by 10⁻⁶. With `-D PHYSICAL_CONSTANTS_NIST2018` they agree |

### Operators and functions

| Point | The standard | VerA |
|---|---|---|
| `limexp(x)` | the algorithm is open, the value at convergence is not (§4.5.13) | the exponential, at every argument |
| `$limit` | the simulator decides (§9.17.3) | see [`$limit`](limit.md) |
| `idt(x)` without an initial condition; a `laplace_*` with a pole at s = 0, a `zi_*` with one at z = 1 | a feedback loop must force `x` to 0 at DC (§4.5.4) | its value is an unknown whose equation at DC is `x = 0`. Outside a loop a run under `//! solve` refuses an `idt` whose `x` is not 0, and starts a filter at 0 |
| a filter whose poles depend on a parameter | silent | has such an unknown too, because a card may move a pole to DC |
| `$table_model` between two points at equal distance | "closest" (§9.21) | the one away from zero |
| `$table_model`'s data | silent | read once per call, when it is first evaluated |
| `$random` without a seed | silent | the sequence of IEEE 1364-2005 §17.9.3 that begins at seed 0. An evaluation that is not accepted gives its numbers back |
| `$arandom` and `$rdist_*` with a constant seed | §9.13.1 | the state belongs to the call as it is written, per instance |
| a `$name` that no standard defines | a task or function of the user's (§2.8.3) | warning VA0636; a function is 0, a task does nothing, unless a VPI application registers it |

### The run

| Point | The standard | VerA |
|---|---|---|
| `$fatal(n)` | n is used "in an implementation-specific manner" (§9.7.3) | exit status 2 for n = 2, else 1 |
| `$simparam` | which names exist (§9.15) | `gdev`, `gmin`, `imax`, `imelt`, `scale`, `shrink`, `reltol`, `simulatorVersion`, `simulatorSubversion`, `sourceScaleFactor`, `tnom`, `timeUnit`, `timePrecision`, `iteration`; `//! param NAME__ = v` sets one or adds one. For another name the second argument counts, and without one the call is an error |
| `analog initial` | before the analysis (§5.2.1) | runs again until the first point is accepted; what it assigns stays |
| an output variable that the present bias does not assign | keeps its value (§3.2) | its last one |
| sources of two instances over the same nets | | parallel branches: a probe from outside reads the sum |
| the event control of an analog block at time 0, in a mixed design | silent | it begins to wait after the `initial` blocks: the first value of a digital variable is no event |
| `` `begin_keywords "1364-..." `` in a Verilog-AMS file | only the words of that standard are reserved, and the directive does "not affect the semantics" of the language (§10.6) | both: `flow`, `discipline` or `analog` are names, and an analog block still means what it says where nothing else can be meant |

## Digital Verilog

Clauses in this part are those of IEEE 1364-2005.

### Order

Time 0 is the order that matters most, and the standard leaves it open
(§11.4.2). VerA's is Verilator's:

1. nets, continuous assignments and primitives settle;
2. the values of declarations (`reg a = 1;`), which nobody sees as a change;
3. every `always @(...)` begins to wait, wherever it stands in the source, so
   that it sees what an `initial` sets;
4. the `initial` blocks, in the order of the source;
5. logic runs once, if something that it reads has a value by then: `always
   @*`, and an `always @(list)` without edges that names all that it reads;
6. every other `always`, such as `always #5 clk = ~clk;`.

| Point | The standard | VerA |
|---|---|---|
| the first 0 of a variable | x to 0 is a `negedge` (Table 9-2); whether somebody waits already is open | it is seen by every `always @(negedge ...)` |
| processes that wake at one moment | any order (§11.4.2) | the order in which their events were scheduled |
| an `always` that never lets time go on | "a simulation deadlock condition" (§9.9.2) | the run ends with an error (VA1202) and exit status 3 |
| a function that disables a block it was called from | undefined (§10.3) | the caller goes on, with a run-time error |

### Numbers

| Point | The standard | VerA |
|---|---|---|
| a real beyond the range of the integer it is assigned to | rounded (§4.8.2); no word about the range | the low bits of the rounded number, as of any value that is too wide: 3e9 gives −1294967296 in an `integer`, and 1e300, whose low bits are all 0, gives 0 |
| infinity and NaN as an integer | silent | 0 |
| a real as the index of an array | prohibited for the bits of a vector (§4.8.1), silent for arrays | rounded |
| a real without a format, `$display(r)` | "the default decimal format" (§17.1.1.2), which it defines for integers | `%g`: `1`, `0.3`, `1e+20` |
| `%d` of a real | silent | the rounded number, 0 for infinity and NaN; never `-0` |
| `$countdrivers` | the number of drivers at 0, 1 and x | 1 where there are two or more of a kind |

### Files and output

| Point | The standard | VerA |
|---|---|---|
| `%u`, `%z`: how many bytes | "sufficient data ... to fill the target reg" (§17.2.4.3) | written and read in words of 4 bytes, as many as the variable needs; a width, as in `%16u`, says nothing |
| `$fscanf` that ends behind a suppressed item (`%*d`) | "before the first ... conversion" (§17.2.4.3): open whether that is one | it is one: 0, not −1 |
| `$sscanf` of `_01` with `%b`; of `2.ea` with `%f` | no number begins with `_` (§3.5.1); silent | no number |
| `$fread` when the file ends in the middle of a word | "filled with what data are available" (§17.2.4.4) | the bytes that came, from the top; the other bits stay as they are |
| a second `$monitor` in the same time step | one list is active at a time (§17.1.3) | the later one prints at the end of the step, the earlier one no more |
| a file for `$readmemb` with something else than numbers | "shall contain only" numbers (§17.2.9) | a run-time error; the words before it are loaded; exit status 3 |
| `$q_exam` of a statistic that has no value yet | silent (§17.6.5) | 0 |
| what a saved state is, and a `$restart` of it | "the complete state", no word about its form, open files or the command line (§Annex C.8) | the file has every value, every thread and what it waits for, the events to come, monitors, seeds, dumps, and where the open files are, so a `$restart` takes as long as reading it. `vera --run` and programs compiled from the same source read each other's files. Of files, one that the new run has itself opened with `"w"` before its `$restart`, and so emptied, gets back what it held (up to 16 MB); any other that was open must still begin as it was then, and is shortened to that, else the restart is refused by name and changes no file. What the run had closed and the new one has not emptied is not looked at. An `$incsave` writes the whole state. From there on the command line is that of the new run. The state of another design or of another version of VerA is refused |
| `$finish(7)`, `$reset` that asks for interaction | silent | `$finish(1)` with a warning; the run ends |

### Names and declarations

| Point | The standard | VerA |
|---|---|---|
| a variable or a parameter used above its declaration | asked for events (§9.7.3), genvars (§12.4.1) and specify parameters (§4.10.3) only | accepted for the others |
| a name with a dot when the nearest `u` is not a scope | look for "a scope named" `u`, outwards "until the name is found" (§12.6) | a variable or a net `u` is passed over; an instance of a gate or a UDP ends the search, with an error |
| a port that is driven from the wrong side | "may be coerced to inout. If not ..., a warning" (§12.3.8) | not coerced, a warning |
| a vector on an input of a gate | silent | its lowest bit, with a warning |
| a bit of a `vectored` net | "may not be permitted" (§4.3.2) | permitted |
| `` `timescale `` inside a module | silent (§19.8) | accepted; it holds from the next module on |
| a `` `begin_keywords `` that is never closed | "must be paired", and holds across files (§19.11) | it holds to the end; a warning with `-Wkeyword-region` |

In one place the standard contradicts itself: "the range specification
between the two declarations of a port shall be identical" (§12.3.3), while
the examples of §12.3.7 and §17.8 declare `output net_r;` beside `wire [64:1]
net_r`. VerA keeps the rule and refuses them (VA0808). Write `output [64:1]
net_r;`.

## Resource limits

| What | Limit | Beyond it |
|---|---|---|
| nesting of expressions and statements | 16,000 levels | VA0206 |
| nesting of `` `include `` | 1,024 files | VA0106 |
| tokens that all macros of a source make | 16,777,216 | VA0115 |
| steps of one constant expression | 100,000 | VA0404 |
| an integer value of an analog block | 65,535 bits | VA0902 |
| turns of a `genvar` loop in an analog block | 65,536 | VA0632 |
| instructions of one evaluation of a model, loops included | 200,000,000 | the run ends with an error |
| statements of a Verilog design in one time step | 50,000,000, or `--event-budget=N` | VA1202 |
| points that the sweeps of a testbench make | 4,096 | a usage error |
| structures that a `//! psweep` makes (one per value of a parameter that sizes an array or selects a generate arm) | 64 | an error |
| errors that are kept | 500, or `--error-limit=N` | the count goes on |

An operation on wide analog integers that would take more than 16,777,216
instructions, such as the division of 3,000 bits by a value known only at run
time, is refused (VA0902).

## Known limits

- An improper `laplace_*` (more zeros than poles) answers a jump of its input
  with a finite spike over one step.
- `//! noisesol` and the small-signal lines are of one instance: `$mfactor`
  scales nothing there.
- In a mixed design, an out-of-context declaration that asks for a connect
  module in one instance of a module and not in another is refused (VA1402),
  and the elements of a gate array get no connect module each.
- OSDI has no event location, no `$final_step`, no domain errors and, for
  some operators, no small signal; [OSDI interoperability](../host/osdi.md)
  lists them.
- SystemVerilog is not read.
