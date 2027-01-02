# Where the standards leave a choice, and what VerA does

IEEE 1364-2005 and the Verilog-AMS reference manual 2023 (the LRM) do not decide everything. This page says what VerA does where they are silent, allow several answers or contradict themselves. A
program that counts on one of these points may give another result with another simulator, and both are right. What VerA does against a rule on purpose is a warning, not on this page.

`--run` and compiled programs make the same choice everywhere.

## Verilog

### Order

| Point | The standard | VerA |
|---|---|---|
| processes at time 0 | any order (1364 11.4.2) | Verilator's: declarations, `always @(...)` begins to wait, `initial`, logic once, the other `always`. [digital.md](digital.md), "Time 0" |
| the first 0 of a variable | x to 0 is a `negedge` (Table 9-1); whether somebody waits already is open | it is seen by every `always @(negedge ...)` |
| processes that wake at one moment | any order (11.4.2) | the order in which their events were scheduled |
| continuous assignments at time 0 | any order | settled before the first process runs |
| an `always` that never lets time go on | "a simulation deadlock condition" (9.9.2) | the run ends with an error (`VA1202`) and exit status 3 |
| a function that disables a block it was called from | undefined (10.3) | the caller goes on, with a run-time error |

### Numbers

| Point | The standard | VerA |
|---|---|---|
| a real beyond the range of the integer it is assigned to | rounded (4.8.2); no word about the range | the low bits of the rounded number, as of any value that is too wide: 3e9 gives -1294967296 in an `integer`, and 1e300, whose low bits are all 0, gives 0 |
| infinity and NaN as an integer | silent | 0 |
| a real as the index of an array | prohibited for the bits of a vector (4.8.1), silent for arrays | rounded |
| a real without a format, `$display(r)` | "the default decimal format" (17.1.1.2), which it defines for integers | `%g`: `1`, `0.3`, `1e+20` |
| `%d` of a real | silent | the rounded number, 0 for infinity and NaN; never `-0` |
| `$countdrivers` | the number of drivers at 0, 1 and x | 1 where there are two or more of a kind |

### Files and output

| Point | The standard | VerA |
|---|---|---|
| `%u`, `%z`: how many bytes | "sufficient data ... to fill the target reg" (17.2.4.3) | written and read in words of 4 bytes, as many as the variable needs; where the file ends after some of them the others are 0; a width, as in `%16u`, says nothing |
| `$fscanf` that ends behind a suppressed item (`%*d`) | "before the first ... conversion" (17.2.4.3): open whether that is one | it is one: 0, not -1 |
| `$sscanf` of `_01` with `%b` | `_` is in the set of characters (17.2.4.3), but no number begins with it (3.5.1) | no number |
| `$sscanf` of `2.ea` with `%f` | silent | no number, as in C |
| `$fread` when the file ends in the middle of a word | "filled with what data are available" (17.2.4.4) | the bytes that came, from the top; the other bits stay as they are |
| a second `$monitor` in the same time step | one list is active at a time (17.1.3) | the later one prints at the end of the step, the earlier one no more |
| a file for `$readmemb` with something else than numbers | "shall contain only" numbers (17.2.9), no word about the consequence | a run-time error; the words before it are loaded; exit status 3 |
| `$q_exam` of a statistic that has no value yet | silent (17.6.5) | 0 |
| what a saved state is, and a `$restart` of it | "the complete state", no word about its form, open files or the command line (Annex C.8) | the file has every value, every thread and what it waits for, the events to come, monitors, seeds, dumps, and where the open files are, so a `$restart` takes as long as reading it. `vera --run` and programs compiled from the same source read each other's files. Of files, one that the new run has itself opened with `"w"` before its `$restart`, and so emptied, gets back what it held (up to 16 MB); any other that was open must still begin as it was then, and is shortened to that, else the restart is refused by name and changes no file. What the run had closed and the new one has not emptied is not looked at. An `$incsave` writes the whole state. From there on the command line is that of the new run. The state of another design or of another version of VerA is refused |
| `$finish(7)`, `$reset` that asks for interaction | silent | `$finish(1)` with a warning; the run ends |

### Names and declarations

| Point | The standard | VerA |
|---|---|---|
| a variable or a parameter used above its declaration | asked for events (9.7.3), genvars (12.4.1) and specify parameters (4.10.3) only | accepted for the others |
| a name with a dot when the nearest `u` of `u` and `v` is not a scope | look for "a scope named" `u`, outwards "until the name is found" (12.6) | a variable or a net `u` is passed over; an instance of a gate or a UDP ends the search, with an error |
| a port that is driven from the wrong side | "may be coerced to inout. If not ..., a warning" (12.3.8) | not coerced, a warning |
| a vector on an input of a gate | silent | its lowest bit, with a warning |
| a bit of a `vectored` net | "may not be permitted" (4.3.2) | permitted |
| `` `timescale `` inside a module | silent (19.8) | accepted; it holds from the next module on |
| a `` `begin_keywords `` that is never closed | "must be paired", and holds across files (19.11) | it holds to the end; a warning with `-Wkeyword-region` |

## Verilog-A and Verilog-AMS

| Point | The standard | VerA |
|---|---|---|
| a real beyond the range of an `integer` | rounded (LRM 4.2.1.1); no word about the range | the nearest integer of 32 bits: 1e300 gives 2147483647; NaN gives 0 |
| ... as the value of an integer parameter | silent | a whole number keeps its low 32 bits, so that 4294967295 is the pattern of -1; from 64 bits on as above |
| `` `begin_keywords "1364-..." `` in a Verilog-AMS file | only the words of that standard are reserved, and the directive does "not affect the semantics ... of the Verilog-AMS language" (10.6) | both: `flow`, `discipline`, `units` or `analog` are names, and an analog block, a nature or `potential(p)` still mean what they say where nothing else can be meant |
| the event control of an analog block at time 0 | silent | it begins to wait after the `initial` blocks: the first value of a digital variable is no event |

## Contradictions

| Point | One place | The other | VerA |
|---|---|---|---|
| the range of a port and its net | "the range specification between the two declarations of a port shall be identical" (1364 12.3.3) | the examples of 12.3.7 and 17.8 declare `output net_r;` and `wire [64:1] net_r` | the rule: refused (`VA0808`). Write `output [64:1] net_r;` |

[conformance/suite.md](conformance/suite.md) names the tests of other projects that ask for another answer.
