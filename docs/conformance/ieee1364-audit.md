# IEEE 1364-2005, clause by clause: what is checked and what is open

The suite of `README.md` passes, so its score finds no more bugs. This audit asks what it does not test. For
each clause: the rules looked at, the tests that hold them now, the deviations found, and what is open.
Expected values are worked out from the rules, never taken from vamsc's output.

## The means

| what | where | covers |
|---|---|---|
| benches that check themselves | `tests/run/ieee1364_*.v` | one line per rule, "`N good 0 bad`" |
| refusals | `tests/run/ieee1364_refused.v` | illegal programs that were accepted |
| expressions against an evaluator of its own | `tools/digital_fuzz.py --kind exprs` | clause 5, 6.1, 9.2 to 9.6, 10.4, the constant evaluator |
| clocked designs against a simulator of its own | `--kind clocks` | clause 9 and 11 without races |
| races against the set of legal orders | `--kind races` | 11.4.2 |
| the static schedule against the event queue | every kind (`VAMSC_DIG_PLAN=0`) | `src/dig/plan.cpp`, the kernels |

`tools/verilog_model.py` is the evaluator: it is written from the tables of clause 5 and shares nothing with
vamsc. A value is a list of the characters 0, 1, x and z; widths run to 200 bits, ranges go up and down and below
zero, indexes are x, negative and out of range.

### Is the static schedule one the standard allows?

`dig/plan.h` runs clocked blocks as groups and lets a thread see combinational logic settled. 11.4.2 allows
it: a process may be suspended between any two statements, and active events run in any order, so "all nets
first" is one of the orders. `--kind races` checks this rather than argues it: a block or the bench writes
inputs with `=` at the edge that others read them at, and each printed state must be reachable from the one
before by some interleaving, statement by statement, with every wire updated at any moment after its inputs.

## Clauses

"Deviations" are what vamsc did against the standard before this audit; all in the table are fixed.

| clause | rules checked | tests | deviations found and fixed |
|---|---|---|---|
| 3 lexical | numbers with sizes, bases, signs, `_`, x/z/? fill, truncation; reals; strings and escapes; escaped names; attributes in every place of A.9.1 | `ieee1364_literals`, `_operators` | `1e-1_0`: an exponent is an unsigned number and may have `_` (A.8.7), it was refused |
| 4 data types | every declaration form of A.2; initial values; net types and arrays; parameter types and ranges; what each construct may not be applied to | `ieee1364_refused`, `_hierarchy`, `_strengths` | accepted: `reg #5 r`, `reg vectored r`, a declaration assignment in a named block (A.2.8) |
| 5 expressions | all operators, contexts, signs, x and z, selects out of range or with x, wide values, reals; every expression also as a constant | `ieee1364_operators`; 1,300 random programs (`exprs`) | none |
| 6 assignments | net, assignment and vector delays (6.1.3), concatenated targets, `=` in declarations | `ieee1364_delays`, `exprs` | none |
| 7 gates, switches | truth tables, delays by transition, drive strengths, ambiguous strengths, wired nets, switch networks, charge | `ieee1364_strengths`, `_port_strengths`, `_arrays` | an array of gates or primitives whose output is a select, a concatenation or a word of a net array was refused (7.1.6), and a concatenation on a pass switch; `%v` of a bit of a vector net or an element of a net array said "strong"; a port connection to a select, a concatenation or a delayed output lost the strength (12.3.9.2) |
| 8 primitives | tables, edges, level before edge, initial values, delays, arrays | `ieee1364_delays` | a sequential primitive whose inputs change at one time took them in terminal order, not in the order of the changes: `c = 0; d = 1;` let `d` through a latch that `c` had closed |
| 9 behaviour, 11 scheduling | intra-assignment controls, order of non-blocking updates, event controls on expressions, `case` in all kinds, loops, `assign`/`force`/`release` with drivers, `disable`, races | `ieee1364_behaviour`; 870 random clocked designs, 890 race designs (73,000 states judged) | a function that disables a block of another process did nothing (9.6.2) |
| 10 tasks, functions | static and automatic storage, recursion, arguments by copy, constant functions, 10.4.4 | `ieee1364_routines`, `_refused_functions` | accepted: `assign`, `deassign`, `force`, `release` in a function; an argument with the function's own name |
| 12 hierarchy | overrides and their types, `defparam` order, scopes and upward names, generate naming, port expressions, size mismatches, arrays | `ieee1364_hierarchy`, `_scopes`, `_refused` | `defparam b.X` set an instance `b` of an *enclosing* module, or was refused, when the module's own `b` was not yet elaborated; `module m(a[P:0])` was refused; an array of instances with an output on a select or a concatenation lost its delay annotation; accepted: `input a; reg a;`, a port expression over an undeclared or non-constant name, `m s[0:1](), s[2:3]()` in two statements, a specparam in a generate block |
| 13 configurations | the suite's 46 fixtures; nothing new | - | none looked for beyond the suite |
| 14 module paths | delays by transition, latest source, smallest delay, conditions, ifnone, pulses and their styles | `ieee1364_paths`, `_scopes` | a vector output took one delay for all its bits, that of its lowest changed bit; `=>` did not pair bits; selects of terminals were ignored; an ifnone path was switched off by the condition of a path from *another* input; a path onto an inout port had no effect; `showcancelled` with `pulsestyle_onevent` showed x at once and not from the earlier edge (14.6.4.2) |
| 15 timing checks | the ends of every window (Tables 15-1 to 15-12), conditions with x, thresholds, edges with x, vectors, timers | `ieee1364_timing_checks` | an event exactly at the limit of `$timeskew` / `$fullskew` was a violation when the timer ran first |
| 16 SDF | Tables 16-1 to 16-4 | `ieee1364_sdf` | see below |
| 17 system tasks | formats, files, `$fscanf`, `$fread`, `$readmem*`, `$monitor`, `$strobe`, queues, PLA, math, plusargs; `$random` and all distributions against a transcription of the 17.9.3 algorithms (254 values) | `ieee1364_formats`, `_files`, `_scopes` | `$fscanf` with `%v` stopped the scan (17.2.4.3); `$finish` and `$stop` never said the time and the place (Table 17-12: with 1, the default, and 2; now on standard error, in Verilog runs); `%t` of an x showed 0; a program compiled with `-w` still printed run-time warnings |
| 18 VCD | four-state dump by hand | - | none; the extended format was not looked at beyond the suite |
| 19 directives | macro arguments, nesting, conditional text, `` `line ``, `` `default_nettype ``, `` `unconnected_drive `` (30 cases) | - (by hand) | none |
| 26, 27 VPI | the object relations of 26.6 against the code; no re-check of each routine | `tests/vpi/net_ports` | missing: `vpiPorts` and `vpiPortInst` of a net, `vpiDefLineNo`; delays put on an inter-module path had no effect |
| 28 envelopes | the suite's 20 fixtures; nothing new | - | none looked for beyond the suite |
| A grammar | 115 legal forms and 334 illegal ones, clause by clause | `ieee1364_refused` and the rows above | in the rows above |
| B keywords | the suite's 3 fixtures; nothing new | - | none looked for beyond the suite |
| C optional tasks | which exist | - | none of them does (`$countdrivers`, `$scale`, `$list`, `$showscopes`, `$sreadmemb`, `$reset`, `$save`, ...): refused with VA0800. The annex is informative |

### SDF before and now

Before: IOPATH, PORT, INTERCONNECT, PATHPULSE, SETUP and the like, by port name only. Now also:

* bits of ports (`a[3:2]`): a path of vectors is split where an entry names some of its bits;
* edges (`(posedge clk)`), `COND` (compared as text without blanks and parentheses), `CONDELSE` (ifnone);
* `RETAIN` is skipped (it was read as a delay), `DEVICE`, `NETDELAY`, one bit of a `PORT`;
* delays with pulse limits, `((delay) (reject) (error))`, kept for each transition;
* INTERCONNECT delays by source, chosen by the output port whose value moved;
* checks by Table 16-2: `SETUP` also sets `$setuphold`, `SETUPHOLD` also `$setup` and `$hold`, and so on;
  `BIDIRECTSKEW`, `NOCHANGE`; negative limits move the delayed signals again;
* `$sdf_annotate`'s log file and scale type; `INCREMENT` adds to each transition;
* a LABEL no longer undoes an IOPATH of the same cell.

## Open

* **13, 28, B** were not audited beyond the suite, 18 (extended VCD), 26 and 27 only in part.
* The optional tasks of Annex C are refused.
* A function that disables a block it was itself called from: the caller goes on, with a run-time error.
* The order in which a module's processes meet a race is one the standard allows, but it is not the order
  other simulators choose.
* A trireg net driven through a switch with an unknown control shows the driver's range in `%v`, without
  the charge that may remain. Its value (x) is right.
* SDF: a condition has to be written with the operators and literals of the source (`1'b1`, not `1`).
* Accepted although doubtful: a specparam in a range (4.10.3 says only what a parameter may not take), a
  vector connected to a scalar terminal of a primitive (its lowest bit counts), `` `timescale `` in a module,
  a bit of a `vectored` net (4.3.2: "may not be permitted"), `$finish(7)`, unknown conversions such as `%q`.
* VPI applications of the suite were not run in this branch (its code is not to be executed here).
