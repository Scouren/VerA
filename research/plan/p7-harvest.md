# P7 harvest: the old tests' embedded sources, settled

Card P7 (`switch.md`) harvested the 706 `module … endmodule` literals that
the files C3/C4 delete embed. Each one was run through `vera` and through
`vera-next`: `--lint` for a `.va` (with `` `include "disciplines.vams" ``
prepended), `--elab` for a `.v`. 69 differed in exit status or sorted codes.
This file is C3's provenance record for those 69 rows and for the 14 tests
that cite a bug. The inputs were API-test literals, not fixtures, so no list
line names them. Branch `impl-harvest`, 2026-12-04/05.

## The 69 rows by verdict

| Verdict | Count |
|---|---|
| Harness artifact | 8 |
| New-side bug, fixed | 16 |
| New-side gap, not fixed | 3 |
| Old-side bug (provenance record below) | 28 |
| No wrong number: the new verdict's guarded box proves more | 14 |

### Harness artifacts (8)

- **The old tests' `print` placeholders (`{s}`, `{d}`, `{{`).** 4 rows:
  `src/analog/event.zig:256`, `src/elab/clone_decl.zig:310`,
  `src/elab/elaborate.zig:559` and `tests/unit/lower_tests.zig:335`.
  `override.zig:309` and `codegen_tests.zig:4732` hold placeholders too but
  are counted elsewhere: once substituted, `4732` agrees and `override.zig:309`
  is a new-side bug (below). With their own tests' substitutions, the four
  agree on both sides.
- **W0852/W0853 present only on the new side.** 4 rows:
  `tests/unit/codegen_tests.zig:2773`, `:2916`, `:2951`, `:3823`. The old
  `--lint` stops before the old codegen, which is where the old side raises
  these warnings; the old tests at those lines assert that it does.

### New-side gaps, not fixed (3)

- `lib/sim/digital/elab.zig:777` and `src/analog/constfold.zig:463` (lane D):
  "not built in vera-next yet" (exit 126): a generate `case` operand Sema
  does not fold, and a range past 2^32 bits.
- `src/codegen/device/cg_display.zig:830`: a string compare costs a W0650.
  A speed loss only; owner: the W0650/ZL lane.

### New-side bugs, fixed (16)

| Row | The bug | Clause | Commit |
|---|---|---|---|
| `src/elab/override.zig:309` (substituted) | `.$mfactor(2), .$mfactor(3)` accepted | §6.3.3 (E0908) | 650d1dc3 |
| `tests/unit/lower_tests.zig:878` | `@(v)` on a real raised E0706 | §5.10.4 (E0705) | fbdd577e |
| `tests/unit/lower_tests.zig:898` | `-> tock` (undeclared) raised E0235 as if hierarchical | §5.10.4 (E0705) | fbdd577e |
| `tests/unit/lower_tests.zig:920` | absdelta bounds from card parameters refused at their defaults | §5.10.3.4 | fbdd577e |
| `src/elab/elaborate.zig:599` | a domainless discipline overriding `electrical` raised E0375 | §3.11.1 Domainless Discipline Rule | 650d1dc3 |
| `src/elab/elaborate.zig:763` | ports tied to one net (`bridge u(p, p)`) raised E0315 | §4.4 (the rule is about the source spelling `I(p, p)`) | fbdd577e |
| `src/elab/insert.zig:439` (without its directive) | a gate terminal on a continuous net with no `default_discipline` accepted | §3.9 (E0960) | 650d1dc3, 237d4fb5 |
| `tests/unit/parser_tests.zig:104` | E0907 raised for a defparam beneath the instance E0904 refused | cascade | 650d1dc3 |
| `tests/unit/proof_tests.zig:407` | W0651 on an integer `from [0:inf]` | §3.2.1 | 7d3682ba |
| `tests/unit/proof_tests.zig:497` | `10 % d`, `d` a localparam 0, accepted | §4.2.4 (E0601) | 5d0204cb |
| `lib/sim/digital/compile.zig:456` | an upward task call refused | IEEE 1364-2005 §12.7 | impl-dig-c 60254c4a (merged c9c49c67) |
| `lib/sim/digital/compile.zig:514`, `elab.zig:948` | `disable` in a constant function refused | §10.4.5, §11 | impl-dig-c 64f447a4 (merged) |
| `tests/unit/sim_digital_tests.zig:390`, `:394` | an escaped parameter name containing a `.` split by a defparam | §3.7.1 | 07f7f897, kept in c9c49c67 |

### Old-side bugs (28): C3's provenance record

| Row(s) | The old side | Clause |
|---|---|---|
| `src/elab/elaborate.zig:322`, `src/elab/instance.zig:289` | E0235 refuses a module instance in a generate block | §6.6.2, A.4.2 `module_or_generate_item` |
| `src/elab/elaborate.zig:826` | a paramset chain link assigns `.j`, a parameter its referenced paramset does not declare | §6.4.1, §6.4.2 |
| `tests/unit/parser_tests.zig:668` | accepts the undeclared discipline `elec` | §3.6.3 |
| `tests/unit/parser_tests.zig:1537` | E0501 "unknown access function `Pot`", which `access = Pot` declares (both sides refuse with E0360) | §3.6.1.1 |
| `tests/unit/lower_tests.zig:980` | E0327 says an integer variable has no width in `{b, b}` (the new side refuses it too, as E0512 "not lowered yet") | §4.2.13, §3.2 |
| `lib/sim/digital/elab.zig:583` | reports a runaway recursive instantiation as the generic E1100 (the new E0905 names it) | IEEE 1364-2005 §12.1.3 |
| 21 W0650 rows: `src/Compilation.zig:88`; `tests/unit/codegen_tests.zig:29`, `:58`, `:70`, `:283`, `:1039`, `:1070`, `:1102`, `:1142`, `:1160`, `:2546`, `:2632`, `:2661`; `parser_tests.zig:59`, `:827`; `preprocessor_tests.zig:79`, `:1210`; `proof_tests.zig:135`, `:713`; `src/elab/elaborate.zig:499`; `src/elab/override.zig:338` | rates `x / r` or `c · x` finite with `r`, `c` in `(0:inf)`, which IEEE 754 overflows (at `r < x/DBL_MAX`). In the last two, `$mfactor`, which a host can move, is taken as fixed | §4.3.2; IEEE 754 §7.4 |

### No wrong number (14)

The old side warns W0650 where the new verdict proves the unit inside its
guarded box (`src/Air/Float.zig`: `default_unknown_bound` = 10, checked at
the unit's entry; outside the box, the strict body runs) or folds the value
away. Only the speed rating differs. Rows: `src/Compilation.zig:129`, `:484`;
`src/analog/random.zig:268`; `tests/unit/codegen_tests.zig:313`, `:542`,
`:1201`, `:1233`, `:3980`; `lower_tests.zig:1077`; `parser_tests.zig:1087`;
`proof_tests.zig:152`, `:180`, `:680`, `:736`.

## H2: the 14 bug-citing tests

| Issue | Old test | New test | Re-planted bug turns it red |
|---|---|---|---|
| #47 | `tests/unit/verilog_tests.zig:171` | `src/next/Compilation/test.zig` "a transition whose td is inf …"; the NaN case is `src/codegen/behavioural/sample.zig` `test later` | yes for inf: the test aborts on `write.zig`'s assertion. No card text spells NaN |
| #49 #50 #66 #69 | `tests/unit/parser_tests.zig:1746` | `lib/std/vams/Ast/test.zig` "§2.9 an attribute instance before an item list's closer …" | yes |
| #51 | `tests/unit/codegen_tests.zig:3015` | `src/codegen/test.zig` "§9.15 `$simparam(\"shrink\", fallback)` is 1"; `src/next/Compilation/test.zig` "§3.4.1 a default that reads `$simparam(\"dt\")` is W1050" | yes, both |
| #52 | `tests/unit/proof_tests.zig:779` | `src/next/Compilation/test.zig` "§4.5.13 limexp of a probe overflows as exp does" | yes |
| #57 | `tests/unit/lower_tests.zig:1035` | `src/Sema/lower_test.zig` "A.6.2 an `initial` that is no constant shape is a process (#57)"; the behaviour is in the fixtures `ch07_mixed_signal/initial_untimed_process_runs.va` and `digital_initial_accepted.va` | yes for E0313 (the undeclared-target refusal) |
| #59 | `tests/unit/codegen_tests.zig:4355` | `src/codegen/test.zig` "§4.2.12 a checked ln under a condition stays in the arm … (#81, #59)" | not re-plantable, see below |
| #60 | `tests/unit/codegen_tests.zig:4136` | `lib/std/kernels/math.zig` "§4.3 the C-function values hold …"; fixture `ch04_expressions/c_math_values_at_run_time.va` | yes (textbook acosh) |
| #72 | `tests/unit/diag_tests.zig:1295` | `lib/std/vams/Diag/tests.zig` "render: a run-time error is no compile failure (#72)" | yes |
| #76 | `tests/unit/codegen_tests.zig:3099` | `src/codegen/test.zig` "§3.4.7 a card write through an alias …"; fixture `ch03_data_types/alias_card_write_sets_original_given.va` | yes |
| #80 | `tests/unit/codegen_tests.zig:3140` | `src/codegen/test.zig` "§3.4.2 checkRange: several `from` ranges are a union …"; fixtures `ch03_data_types/range_card_value_*.va` | yes |
| #81 | `tests/unit/codegen_tests.zig:1315` | `src/codegen/test.zig`, the #81/#59 test | not re-plantable, see below |
| #29 | `tests/unit/codegen_tests.zig:4721` | `src/codegen/test.zig` "§6.5.2.2 past 256 unknowns …"; fixture `ch06_hierarchy/vector_port_past_256_unknowns.va` | not re-planted |
| #89 | `tests/unit/codegen_tests.zig:4883` | `src/codegen/test.zig` "a scratch array stored a constant and a probe …" | not re-planted |

**Why #81 and #59 cannot be re-planted.** Both bugs lived in a speculation
pass: the old spine ran `ifconv .speculate`, and the old setup tier
speculated `ln(r)`. Each hoisted a checked `ln` out of the `if` that guarded
it, so §4.3.2's domain report fired on an arm the source never took. The new
spine runs neither. `Air.Legalize .speculate` exists but `Compilation` never
calls it, and the new device keeps one body (both float modes) with the `ln`
inside its `if`. There is no pass to put the bug back into. The test instead
guards the property itself: the device's only `M.zLnD(` sits inside the
`if (M.zCmp(S, .gt, …))` arm, with no `}` between them. A future
speculation pass that hoists it turns the test red. At the Air level,
`tests/differential/air_passes/examples.zig` ("Legalize: .pure keeps ln in
an arm, .speculate moves it under a guard"; "Setup: … a varying branch keeps
only what cannot fault") already holds both passes to their guards.

## `Device.Param.local` is sound for the prover

`local` (set in `src/Sema/param.zig`) means "not a card field": a localparam
or specparam, a child instance's parameter, or a root parameter a defparam
sets. A child's value is fixed at elaboration: overrides and defparams fold
into its `default`, and one that reads a root card value gets a `derive`.
The readers are codegen (`checkRange`, `derive`, the `Model` fields),
`Sema/decl.zig`'s shape rows (`local and derive == .none`: cannot move) and
`--param` (a local row is not settable). None of them is `Air.Float`. Its
`Param` is built from the declared ranges alone, so a child parameter is
rated over its whole range, which is conservative. The localparam point
range (7d3682ba, backed out in 237d4fb5) was the one reader that would have
used `local` there. Even that was gated on `derive == .none`, the same
cannot-move test `decl.zig` uses. Its 15 moved W0650 lines were therefore
correct proofs, not churn. It was backed out only to keep W0650 changes out
of this branch; §4.2.4 is now enforced directly in Sema (5d0204cb).
