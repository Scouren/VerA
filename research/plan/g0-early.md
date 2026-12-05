# G0-early: the suite on both drivers, by name (2026-12-05)

Card G0-early of `rest.md` §3.6, run on `impl-mixed` at a2660a21 (lane-b e298c59c merged).
Every command ran through the implementers' build lock as one full step, with `CONFORM_JOBS=8`:

| Run | Result |
|---|---|
| `conformance-next` | exit 1: 7,908 rows, 6,704 PASS, **128 FAIL**, 1,073 SKIP, 3 XFAIL |
| `conformance` (old) | exit 0: 7,908 rows, 6,832 PASS, 0 FAIL, 1,073 SKIP, 3 XFAIL (the step wants `conform` on `PATH`; the one `conformance-next` builds was used) |
| `doctest-next` | exit 1: 30/91 match; the 61 drifts are all rows of `doctest-next.tsv` already (no new class); 9 of its rows now match (`attributes/retry`, `branches/switch`, `diode/vcrit`, `getting-started/typo`, `noise/flicker`, `noise/partial`, `resistor/resistor_tc`, `resistor/tc0`, `using/undeclared`) |

`comm -3` of the two TSVs' status and name columns gives 256 lines: **128 fixtures PASS on old and
FAIL on new, none the reverse.** The 1,073 SKIPs are the same rows on both sides: `.sp` decks
("tool has no command for netlist": `vera.conf` has no `run.netlist`), so the 965 decks still
never run on either driver. Each failure was rerun alone through `conform -k` to read its output.

## Summary

| Group | Rows | Cause | Owner |
|---|---:|---|---|
| S. suite `tests/` rows | 41 | already in `rest.tsv` | C8 13, C12 11, C12b 6, C18 4, CX1 2, MX2 2, C19 1, C20 1, C9b 1 |
| S1. `mixed_long_net_names` | 1 | comptime branch quota in the runner's `fieldName` | **unowned** (lane C, mixed runner) |
| A1. HiSIM `--check` | 18 | `checkRange` keeps an unused `v` | **unowned** (lane C, codegen) |
| A2. E0371 on an undeclared discipline | 2 | old accepts it silently | **ruling candidate** |
| D1. digital "not built", reject expected | 27 | `Sema/digital` `error.Unsupported` → exit 126 | P11 (lane D) for the code; each shape **unowned** |
| D2. digital "not built", pass expected | 15 | the same, on legal source | **unowned** (digital) |
| D3. Sema/digital panics | 6 | three distinct crashes | **unowned** (digital) |
| D4. wrong refusals | 6 | four distinct checks | **unowned** (digital) |
| D5. wrong output or no rejection | 12 | digital run differs from the gold | **unowned** (digital) |
| **Total** | **128** | | |

`rest.md` §3.6 routes an `external/` digital row to "lane C's implementer after MX1, or the digital
implementer", and an analog-lowering row to lane A. No plan file names any `external/` fixture.

## S. Suite rows already carded (41)

Each is a `comp`/`lower` line of `rest.tsv` with the same first error. By card: C8 (node and
port aliases, E0315) 13; C12 (primitive connect bridges, E0315/E0501, and the two
`*_rejected` that now run cleanly) 11; C12b (connect-module segments) 6; C18
(`array_past_2_20_elements` E1015, `dynamic_multidim_parameter_index`: the device does not
compile, "unused function parameter", `wide_reg_part_select_above_31`,
`clog2_reg_analog_conversion` ok=0) 4; CX1 (`replication_zero_effect` E0512,
`probe_of_a_discrete_net_in_digital_rejected` runs cleanly) 2; MX2 (E0484) 2; C19 (E0514) 1;
C20 (E0823) 1; C9b (`strobe_flow_read_inside_array_pattern_argument` ok=0) 1.

### S1. `verilog-ams/ch07_mixed_signal/mixed_long_net_names.va` (1, unowned)

The testbench does not compile: `lib/std/sim/bench/report.zig:66` `fieldName`, "evaluation
exceeded 1000 backwards branches" on a long net name. The comptime loop is per byte and sets no
quota of its own. In no differential list.

## A. External analog rows (20)

### A1. HiSIM devices fail `--check` (18, unowned)

`va-models/hisim2/{vacode,vacode311}/hisim2.va`, `va-models/hisimhv/{vacode,vacode242,vacode250}/hisimhv{,_n4,_n5}.va`,
`va-models/hisimsotb/{vacode,vacode120}/hisimsotb.va`, `openvaf/integration_tests/HiSIM2/hisim2.va`,
`openvaf/integration_tests/HiSIMHV/hisimhv{,_n4,_n5}.va`, `openvaf/integration_tests/HiSIMSOTB/hisimsotb.va`.

"codegen produced Zig that does not compile: unused local constant", at
`const v: f64 = model.XGL;` followed by `if (!((true and true))) return "XGL";`. HiSIM's
`IPRco(XGL, 0, "m", -L, L, …)` gives a `from` row with no finite bound, so
`src/codegen/zig/DeclGen.zig` `genCheckRange` writes `v` and then a test that never reads it.

### A2. E0371 where old accepts an undeclared discipline (2, ruling candidate)

`gnucap-modelgen/dump_disciplines.0.vams` (`voltage n;`, where `voltage` is a nature) and
`openvaf/openvaf/test_data/syn_ui/begin_keywords.va` (`electrical a;` with no discipline
declared under `--no-std-defs`). Both manifests say `compile`. The old driver prints nothing even
for `module m(a); inout a; electrical a; analog I(a) <+ V(a); endmodule` under `--no-std-defs`.
New's E0371 (`src/Sema/checks.zig`) is the suite's own verdict in
`annex_a_syntax/reg_undeclared_discipline_rejected.va` (VAMS §3.6.2, §3.6.3). These two rows
are a suite question (the two manifests' kind) for the lead, not a new-side fix.

## D. External digital rows (66: ivtest 64, ispras-1364 2)

### D1 and D2. `Sema/digital` refuses a shape as "not built" (42)

`src/next/Compilation/backend.zig` `semaDigital` turns `error.Unsupported` into
`frontend.notBuilt(.digital_lowering, …)`, exit 126. P11 replaces the exit with the old driver's
code. That fixes a row whose manifest kind is `reject` **only if** the code matches the
manifest's `STDERR=`, and fixes no row that must pass. By shape (`kind fixture`):

| Shape (message) | reject (D1) | pass/ok/compile (D2) |
|---|---|---|
| the slots `@*` reads in `call`/`delay`/`store_timed` | br924 | br_gh277a, pr1934744, pr2470181a, pr2470181b, pr1008 (ok), ispras test_09_07_05_1 (compile) |
| a constant expression `Sema/eval.zig` does not fold | br961a, br_gh1140a, br_gh1140b, pr1971662a, pr1971662b | |
| a generate case operand `Sema/eval.zig` does not fold | | br_gh345, ispras test_12_04_02_4 (compile) |
| a name declared by `instance` that has no slot | gate_instance_array_shadow_fail, gate_instance_shadow_fail, switch_instance_shadow_fail, udp_instance_shadow_fail | gate_instance_reference_order, udp_instance_reference_order |
| a name declared by `param` that has no slot | pr3061015a, pr3061015b | specparam_specify_reference_order |
| a hierarchical name its scope does not declare | hier_ref_error, pr1988302b | pr1421777 |
| a hierarchical name of a scope its parent does not hold | pr1701855b | |
| a concatenation of zero width | concat_zero_wid_fail, zero_repl_fail | |
| a negative or huge replication count | pr1925363a, pr1925363b | |
| an lvalue form | | pr1752823b (ok), real_unary_minus_inf |
| `$signed` of a real | br1029c | |
| a `$dumpvars` argument its instance does not declare | vcd-dup | |
| a `$readmem` of no memory name | readmemh5 | |
| a named event read as a value | pr2848986 | |
| a part-select of a bit | br_gh62 | |
| a real concatenation operand | real_concat_invalid2 | |
| a real with a range | task_nonansi_real_fail | |
| a task or function its walk did not declare | gate_instance_function_shadow_fail | |
| an inout port of an instance array element | | pr2219441 |
| **rows** | **27** | **15** |

### D3. Panics in the new compiler (6, unowned)

| Crash | Site | Fixtures |
|---|---|---|
| "attempt to use null value" | `src/Sema/digital/sub.zig:323` `storage` ← `:98` `declare` ← `decl.zig:367` `items` | task_nonansi_real2 (passed), task_nonansi_fail1, task_nonansi_fail10 (reject) |
| "reached unreachable code" (an assert) | `src/Sema/defparam.zig:547` `outsideScope` ← `:235` `collect` | pr2909414 (passed), pr3527694 (ok) |
| "incorrect alignment" in `SmpAllocator.free` | `src/InternPool.zig:249` `deinit` ← `src/Zcu.zig:455` ← `src/next/Compilation.zig:210` `destroy` | pr2913927 (passed) |

The third is a free with the wrong allocator or a corrupted list at teardown, after the run.

### D4. Wrong refusals (6, unowned)

| Message | Fixtures |
|---|---|
| E1100 "§10.4.5: a function called during elaboration is a constant function, and it reads a name…" | constfunc9, constfunc10, constfunc_repeat_unknown |
| E1100 "§10.2.3: a nonblocking assignment's event control cannot name a variable…" (after a W0151) | nb_ec_repeat_auto |
| E1100 "undeclared task `set_value`" | sv_task_call_instance_lookup |
| E0907 "`sub.my_block.p` names no parameter of the elaborated design" (a defparam into a named block) | scoped_events |

### D5. Wrong output, or a rejection missing (12, unowned)

Gold differs: automatic_task3, br_gh127c, br_gh127f (ok). Prints FAILED, no PASSED:
br_gh199b, br_gh674, br_ml20190806a, ga_mod2 (`out=0x, in=10`), pr1353345 and pr1353345b
(`d=1111, q=0001`), pr1581580 ("Latch follow failed"). Runs cleanly where `reject` is expected:
gate_instance_hierarchy_shadow_fail, pr3061015c. Each is a wrong number with no crash. Most likely
the class `digital_exe` already compares old against new on the suite's own `tests/` tree, here on
inputs that tree does not have.

## What I fix (lane C, unowned)

S1 (`report.zig` `fieldName` quota) and A1 (`genCheckRange`), red first, one commit each. D1-D5
are digital: 66 rows, about twenty distinct causes, for the lead to split.
