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
| 13 libraries, configurations | library maps (13.2: wildcards, `...`, precedence, `-incdir`, nested maps, `include` of maps), the order of clauses (13.3.1, 13.4), liblist inheritance, `use` with and without `:config`, nested configurations, `-L`, `-y`, `-v`, primitives as cells, instances in generate blocks and arrays | `ieee1364_config`, `_config_refused`, `_libsearch`, `_libfiles` | rules by hierarchical name did not reach instances in generate blocks, loops and arrays; a cell clause with a library (`cell lib.cell use`) held for every library; the list of a cell clause was not inherited below the instance (13.3.1.5); `use cell` without a library searched the list and not the parent's library (13.3.1.6); a cell bound to `lib.config` needed `:config` even where no module has that name; a cell without any module of its own name could not be bound; primitives were not searched as cells; `-incdir` was read and ignored; most rules on illegal clauses were not checked (now VA0818); there was no `-L`, `-y`, `-v` |
| 14 module paths | delays by transition, latest source, smallest delay, conditions, ifnone, pulses and their styles | `ieee1364_paths`, `_scopes` | a vector output took one delay for all its bits, that of its lowest changed bit; `=>` did not pair bits; selects of terminals were ignored; an ifnone path was switched off by the condition of a path from *another* input; a path onto an inout port had no effect; `showcancelled` with `pulsestyle_onevent` showed x at once and not from the earlier edge (14.6.4.2); second round: the delay acted on the connection only, so the module itself, a dump, a hierarchical name and an unconnected port saw the output undelayed (14.2.1: the destination is the net); a change before any path source had changed took a path delay (14.3.3: no path is active) |
| 15 timing checks | the ends of every window (Tables 15-1 to 15-12), conditions with x, thresholds, edges with x, vectors, timers | `ieee1364_timing_checks` | an event exactly at the limit of `$timeskew` / `$fullskew` was a violation when the timer ran first |
| 16 SDF | Tables 16-1 to 16-4 | `ieee1364_sdf` | see below |
| 17 system tasks | formats, files, `$fscanf`, `$fread`, `$readmem*`, `$monitor`, `$strobe`, queues, PLA, math, plusargs; `$random` and all distributions against a transcription of the 17.9.3 algorithms (254 values) | `ieee1364_formats`, `_files`, `_scopes` | `$fscanf` with `%v` stopped the scan (17.2.4.3); `$finish` and `$stop` never said the time and the place (Table 17-12: with 1, the default, and 2; now on standard error, in Verilog runs); `%t` of an x showed 0; a program compiled with `-w` still printed run-time warnings |
| 18 VCD | both formats in full: checkpoints, limits, scopes and escaped names, reals and events, hierarchical arguments; `$dumpports` and its companions, state characters by strength and direction (18.4.3), port ranges, named, concatenated and null ports | `ieee1364_vcd`, `_evcd` | four-state: objects listed one by one came before the scopes and under other names, an event in the same step as a checkpoint was lost. Extended: ports that are concatenations or named expressions were left out, bits driven by nothing and weak drivers had the wrong state character (`f` for `F`), a forced port kept its old state |
| 19 directives | macro arguments, nesting, conditional text, `` `line ``, `` `default_nettype ``, `` `unconnected_drive `` (30 cases); `` `begin_keywords ``: every word of Tables 19-2 to 19-4 in every set, across files | `keywords_across_files`, by hand | `` `line `` did not reach `__LINE__`, `vpiLineNo` and `vpiFile`; `` `pragma reset `` did nothing |
| 26, 27 VPI | every diagram of 26.6 and every routine of 27 against the code | `tests/vpi/ieee1364_objects`, `_values`, `_callbacks`, `net_ports`, `reset_task` | (a list of what was added, not a count) missing relations (drivers and loads of nets, bits and ports, primitive arrays, simulated nets, IO declarations of modules, tchk terminals, bits of continuous assignments), properties (`vpiDecompile` by the syntax, strengths, `vpiConstantSelect`, `celldefine`), callbacks (`cbNBASynch`, `cbAtEndOfSimTime`, `cbSignal`, `cbUnresolvedSystf`, value changes of expressions and terminals, statements in loops), values (strength vectors, delayed puts on events, `vpiReleaseFlag`'s value, primitives), delays (append, `time_type`, pulse limits, ports), errors of protected objects |
| 28 envelopes | every pragma expression, encodings, digests, several key blocks, one-line envelopes, licenses | `ieee1364_envelopes`, `_envelopes_refused` | a block keyword on the line of `begin_protected`, or several expressions spread over directives in another way, was refused (28.1); the frame (`begin`, `end`) of uuencode was taken for clear text; one unknown key_block was an error although another key_block had a key; a digest without keys of its own did not take those of the data; no license could be granted (now `--license-library`) |
| A grammar | 115 legal forms and 334 illegal ones, clause by clause | `ieee1364_refused` and the rows above | in the rows above |
| B keywords | with 19.11 | `keywords_across_files` | none |
| C optional tasks (informative) | all twenty | `ieee1364_annex_c`, `_annex_refused`, `_reset`, `_log`, `tests/vpi/reset_task` | none existed. Now: `$countdrivers`, `$getpattern`, `$list`, `$log`, `$nolog`, `$reset`, `$reset_count`, `$reset_value`, `$scale`, `$scope`, `$showscopes`, `$showvars`, `$sreadmemb`, `$sreadmemh`. `$input`, `$key`, `$nokey`, `$save`, `$incsave` are accepted with a warning and do nothing; `$restart` warns, and is an error when it runs |
| D optional directives (informative) | all six | `ieee1364_annex_d`, `_annex_d_refused` | none existed. All work |
| together | gate netlist, SDF, wire delays, checks and notifiers; UDPs with delays; buses with drivers of several strengths over the hierarchy; a 4 M word memory; files of eight processes | `ieee1364_netlist`, `_buses`, `_udp_delays`, `_many_files`, `_path_net` | those of clause 14 above; an array of primitives with an input of a wrong width was accepted |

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

* VPI: delay terminals and devices (26.6.21). No design makes one here, and the suite's own notes call the
  clause unspecified; the delays themselves are read with `vpi_get_delays` and `vpiDelay`.
* `$save`, `$incsave`, `$restart` (Annex C, informative) have no effect, with a warning; the callbacks of save and restart
  never happen. What it would cost: `docs/notes/conf-rest.md`. `$input`, `$key`, `$nokey` have no effect: see C.

Left to the simulator by the standard, and what vamsc does:

* A function that disables a block it was called from (10.3: undefined): the caller goes on, with a run-time error.
* The order in which a module's processes meet a race is one 11.4.2 allows, not the one other simulators choose.
* A bit of a `vectored` net can be read (4.3.2: "may not be permitted").
* `` `timescale `` may stand inside a module; it holds from the next module on (19.8 does not say where it may stand).
* A vector on an input terminal of a primitive: its lowest bit, with a warning. `$finish(7)` counts as 1, with a warning.
* An open `` `begin_keywords `` holds to the end of the compilation; 19.11 also says each "must be paired", but
  gives the open one a meaning across files, and LRM 10.6 does too. A warning if asked for (below).
* `$countdrivers` counts the drivers at 0, 1 or x; it answers 1 when there are two or more of them.
* `$reset` with stop_value 0 would enter interactive mode: a batch run ends there and says so.

Warnings a standard suggests without demanding them are groups that are off by default (`-W<group>`, or `-Wextra` for all):
`keyword-region` (19.11), `truncation` (5.6), `undef` (19.3.2); for Verilog-AMS `predefined-macro` (10.4), `input-contribution`
(a contribution to an input port) and `primitive-shadow` (Annex E). The LRM's suggestion for equal points of a table (9.21) is
not among them: the points are known only when the table is read, in a run.

## Third pass (branch conf-rest)

* **26.6.20** `vpiFrame` (`tests/vpi/frames`): the activations of automatic tasks and functions, their variables one by one, `vpiParent`,
  `vpiActive`, `vpiValid`; a handle keeps its activation until it is freed.
* **26.6.44** **S** a conditional generate block counted as an array of blocks (`vpiGenScopeArray`, `vpiArray`).
* **27.8, 27.29** `mtm_flag` (`tests/vpi/mtm`): minimum and maximum as `min:typ:max` has them or as an application put them; they
  were the delay in use, three times.
* **7.13, 4.6.3** `%v` of a trireg net behind a switch with an unknown control shows the charge that may remain
  (`tests/run/ieee1364_trireg_unknown.v`).
* Integers of an analog block over 64 bits: concatenations up to 64 bits work, more is refused unless an integer takes it.
