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
