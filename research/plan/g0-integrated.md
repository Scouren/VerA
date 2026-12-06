# G0 integrated run: conformance-next and doctest-next on ad23acc4

Tree: `ad23acc4`, which folds lane-b with every digital, C8, C20, C14bc, TX2, ZL, CX1 and
rulings branch. Run in worktree `impl-harvest` on 2026-12-05. The suite pin is
`c055db4c` (tests/conformance is a symlink).

| Step | Command | Result |
|---|---|---|
| conformance-next | `build.sh W conformance-next` | exit 1: 7908 tests, 6808 passed, **24 failed**, 1073 skipped, 3 xfail, 0 xpass |
| doctest-next | `build.sh W doctest-next` | exit 1 (rerun in `nix develop -c python3 -I tools/doctest.py --vera zig-out/bin/vera-next`): **60 of 91 transcripts drift**, 31 match |

No log of either run reports "no space left".

## conformance-next: the 24 failing rows

### C-1. A connect module's own ports: lane A, card C12b (15)

The connect module's discrete port is no row, so reading it is E0315 "`cm`" (E0369 on `===`).
Where the port's discipline comes from the wrong end, `V(el)`/`I(el)` is E0501. The supply
one fails because the testbench does not compile (its E0315 is `vdd`). `rest.md` C12b has the
root cause (`discrete.zig` `discreteDecl`'s connectmodule early return) and the edit.

`verilog-ams/ch03_data_types/mixed_port_with_connect_statement`,
`ch07_mixed_signal/{analog_signal_is_never_segmented, connect_module_manually_inserted,
merged_groups_per_connect_module, split_segments_keep_own_state,
supply_sensitive_bridge_via_connect_rule, gate_connect_bridge_drives_gate_input,
prim_connect_enable_gate, prim_connect_gate_array, prim_connect_mos_switch,
prim_connect_noutput_gate, prim_connect_pass_switch, prim_connect_pull, prim_connect_unnamed}`,
`ch08_scheduling/default_discipline_primitive_bridge`.

### C-2. A flow read inside an assignment pattern: impl-say-int, card C9b (1)

`verilog-a/ch09_system_tasks/strobe_flow_read_inside_array_pattern_argument`: 1 of 2 assertions
ok=0 (`rest.md` C9b row 5).

### C-3. E0371 where the old side accepts an undeclared discipline: the lead's A2 (2)

`gnucap-modelgen/dump_disciplines.0.vams` (`voltage n;`) and
`openvaf/openvaf/test_data/syn_ui/begin_keywords.va` (`electrical a;` under `--no-std-defs`).
This is a suite question about the two manifests' kind (`g0-early.md` A2).

### C-4. A2D event on an analog variable assigned only in an analog event: unowned (2)

`verilog-ams/ch07_mixed_signal/{changed_analog_assignment_fires, same_value_analog_assignment_fires}`:
E0484 "an A2D event must be an analog event control: `smpl`, which the analog block assigns
outside any event statement". But `smpl` is assigned only inside an analog `@(timer(...))`, so
this is a wrong refusal (`rest.md` §1 item 5, card MX2, which landed without clearing these).
The site is `src/Sema/discrete_check.zig` `probeOutside` and the analog block's `free` set:
an assignment inside an analog event statement must not put the variable in `free`.
LRM: VAMS §7.3.6.1. Also listed in `lower.xfail:10,21` and `comp.xfail`.

### C-5. Integer and wide-reg analog reads (C18 residue): unowned (3)

- `verilog-a/ch03_data_types/array_past_2_20_elements`: E1015 "the array has 1048577 elements,
  past 65536". This is a cap the old side lacks. `lower.md`'s decision is `u32` cells with E1016
  past them (`lower.xfail:1`).
- `verilog-ams/ch07_mixed_signal/wide_reg_part_select_above_31`: the run reports "FAIL §7.3.2:
  the discrete input `r` holds an x or z bit when the analog block reads it". A part-select
  above bit 31 of a wide `reg` is read before (or without) its value.
- `verilog-ams/ch09_system_tasks/clog2_reg_analog_conversion`: "scalarized reg array element"
  and "runtime indexed reg array element" read 0, want 4. An element of a digital `reg` array
  read from the analog block gets no value.

### C-6. A switch terminal that is a variable: unowned (1)

`verilog-ams/ch08_scheduling/switch_terminal_is_a_variable_rejected`: runs cleanly, but the
old side refuses with E0483 (IEEE 1364 §7.6 / VAMS §7.8.5: a switch terminal is a net).
`rest.md` C12 notes "no E0960 or E0483 in `src/Sema`"; P7 added E0960 (`connect.zig`), and
E0483 is still missing (`src/Sema/discrete.zig` `switchTerminals` raises nothing).
`lower.xfail:26`.

## doctest-next: the 60 drifting transcripts

The transcripts in `docs/examples/**/*.out` record the old `vera`. A transcript that changed
because the new side is right needs regenerating, not a compiler fix. Groups:

### D-1. A W0650 the new side prints and the transcript does not: unowned (29)

The new verdict does not take `x / r` with `r` in `(0:inf)` (or a host-movable value) as
finite (`p7-harvest.md`, the 21 old-side rows). So every resistor, capacitor and branch
example now warns. The new side is right; the transcripts need regenerating (the docs owner).
`analog-block/{clip,clip2}`, `attributes/lte`, `branches/{ammeter,divider,implicit}`,
`compact-model/{check,hot,nmos1,rs}`, `ddt-idt/{cap,cap_step,inductor,qsite}`,
`diode/pnjlim`, `getting-started/{emit,hello,lint}`, `parameters/{alias,instance,psweep}`,
`resistor/{check,conductor,resistor,thermal}`, `testbenches/{param,rc,residual,selfcheck}`.

### D-2. A W0650 both sides print, with a different culprit label or unit: unowned (17)

The label names a different leaf: probe ↔ parameter ↔ "a computed expression". This is ZL's
class, but ZL's certificate covers the comp diff, not the docs transcripts.
`analog-block/{ladder,ladder_initial,ladder_while}`, `ddt-idt/{integrator,integrator_neg}`,
`diode/{diode,diode_hot,limexp,series_big,series_r}`, `events/smooth`, `limit/pnjlim`,
`parameters/{params,params_cli}`, `testbenches/sweep`, `using/proof`, `using/json`.
Two of these differ in more than the label:
- `series_*` and `limit/pnjlim`: unit 0 `I(a,ai)` instead of unit 1 `I(k,ai)`.
- `using/json`: `byte_start` 161 instead of 13621. The new offset is in the user's file, not
  the prelude-expanded text, and the label's `byte_end` equals its start.

### D-3. A W0650 the transcript shows and the new side does not: unowned (3)

`events/{first_sample,sample_fall,sample_hold}`: `V(out,gnd)` under a sample-and-hold is now
proven (the guarded box).

### D-4. Generated-code and host-API transcripts: unowned (5)

- `host/device`, `host/charges`, `host/tables`, `noise/emit`: the device text changed. Reals
  print as `1e0` instead of `1.0`. Noise rows print as `.row = 0, .col = 1, …, .table = null`
  instead of `@intFromEnum(U.p)`. `Instance` comes before `u_abstol`.
- `host/host`: **the host no longer compiles**: `host.zig:36: root source file struct 'diode'
  has no member named 'setup'`. The documented host calls `D.setup(Val, &model)`, which the new
  device does not export. This is a host-API break, not a transcript refresh: either the new
  device exports `setup` or the docs' host changes.

### D-5. Digital and CLI transcripts: unowned (4)

- `digital/{counter,mod10}`: `$finish at tick 60, counter.v byte 716` instead of `byte 271`.
  The byte offset counts a different text: the new side counts preprocessed text, the old
  side the source file.
- `digital/xstate2`, `using/help`: `--two-state` / `--state=2` were removed (the .v executable is
  4-state only). The transcripts document the removed flag.

### D-6. A connect module's port: lane A, card C12b (2)

`mixed-signal/{connect,connect33}`: E0315 "net must be read through an access function: `d`",
C-1's class.

## Owners and the unowned split

| Group | Rows | Owner |
|---|---|---|
| C-1, D-6 | 15 + 2 | lane A, C12b |
| C-2 | 1 | impl-say-int, C9b |
| C-3 | 2 | the lead (A2) |
| C-4, C-6, D-5 | 2 + 1 + 4 | **unowned → impl-dig-b** (`src/Sema/discrete_check.zig`, `discrete.zig`, the digital route and its docs) |
| C-5, D-4 | 3 + 5 | **unowned → impl-dig-c** (analog reads of digital values, codegen device text, the host API) |
| D-1, D-2, D-3 | 29 + 17 + 3 | **unowned → impl-p13** (`Air.Float` verdicts and W0650 text in docs transcripts) |

No row of this run belongs to impl-dig-a's drawn-param ruling or to P11's four not-built
`--emit-rtlil` rows: neither class appears among these failures.
