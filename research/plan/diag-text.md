# Plan: diag-text (TODO L13) and the leftovers of `comp.xfail`

Planner: plan-diag-text, 2026-12-03, tree `cand7` @ 60db6428 (coverage re-read against the
other plans' sidecars at 5efcb83a). No build was run. "Measured" means: the two ready binaries
(`vera`, `vera-next`), one fixture at a time, `--lint` and `--emit-zig -o` (neither spawns
zig) over the 1278 compared fixtures of `comp.xfail` and, for card Z1, over the 1493 analog
fixtures that agree today; stderr split into diagnostic blocks the way
`tests/differential/comp/judge.zig` does; the old side's `--run` text read from the old-side
memo (`~/.cache/zig-*/vera-comp-memo/old`). A `--run` of a `.va` builds a testbench with zig,
so no new-side `--run` was made: a card whose root cause needs one says HYPOTHESIS and gives
the command that settles it.

Scope: all 1392 lines of `tests/differential/comp.xfail`. This plan owns the lines whose
difference is diagnostic text, label, note or location, and every line no other plan owns.
Sidecar: `research/plan/diag-text.tsv`, one row per line (`list, path, plan, task,
also_needs, judge_owner, first_difference`).

Three facts every card relies on:

- **A `--run` stream is the transcript first, the diagnostics last** (memo entry of
  `spice/limit_fet.va`: `=== limit_fet ===`, the points, then `warning[W0650]`). A comp line
  whose first difference is inside a diagnostic therefore has an equal transcript; a line
  whose first difference is a transcript line may hide diagnostic differences behind it.
- `--emit-zig` prints the diagnostics `--run` prints for a `.va`, the codegen-stage ones
  included, so the block comparison stands for the `--run` line. Not so for `spice/*.va`
  (the run compiles the deck's instances): those are routed by the line's own text.
- The new Sema reports through `Sema.fail(code, file, src, fmt, args)` (`src/Sema.zig`): one
  `Zcu.Failure` row holding a code, a Vir instruction and one message; `Sema.failRule(why,
  ...)` adds `why.part` (a `Zcu.Part`: which part of the instruction the report is about),
  `why.note` and `why.help`. The driver locates a row with `sema.locate.part(tree, vir, src,
  part)` (`src/Sema/locate.zig`) and renders it in `src/next/Compilation/errors.zig` `bundle`.
  Cards T1, T2 and T3 each change one of these three things.

## 1. Coverage

Computed by script from `comp.xfail`, the other plans' sidecars (`drivers.tsv`,
`lower-codes.tsv`, `lower-numbers.tsv`, `digital.tsv`, `vpi.tsv`) and the measured blocks:
1392 lines, none left over, none in two plans. A line has one task (the first it needs, in
the order of this table) and, in the sidecar's `also_needs`, every other task its measured
differences need.

| plan | task | lines | alone | root cause |
|---|---|---|---|---|
| lower-codes | its cards | 278 | | 269 comp rows of `lower-codes.tsv` with a card, 2 `lower-numbers` paths it cards, and 7 comp lines whose `lower.xfail` line it cards (C15 x3, C18 x2, C20 x2) but whose comp row its sidecar omits: they clear with that card |
| vpi | its cards | 114 | | `not built: backend vpi` |
| drivers | D1-D3 | 72 | | `drivers.tsv`, final: the `.emit` display device, §9.5 file I/O, run-time E06xx |
| lower-numbers | its cards | 47 | | the path is in `lower-numbers.tsv`; the comp line follows its `lower.xfail` line |
| digital | its cards | 12 | | `digital.tsv`: the 11 `verilog/*.v` lines and `verilog-ams/digital/scaled_delay_udp_rejected.v` |
| **diag-text** | D1 | 24 | 19 | `deriv_reads` omits unknowns read only through a comparison; the bench gate exits 1 |
| | D2 | 14 | 13 | the device text has no `u_abstol`, `u_nodeset`, `decl_meta`; a q site's `lte` flag |
| | D4 | 7 | 1 | no `ac_dyn_slots`: a filter's small-signal transfer is 0 |
| | D5 | 4 | 1 | `$limit` history and seed at run (HYPOTHESIS) |
| | D6 | 3 | 3 | `$vera_reject_step` never becomes `UpdateResult.request_reject_at` |
| | D7 | 9 | 6 | `Model`: no field for a §3.4.7 `aliasparam` (6); no range check of a card value (3) |
| | D8 | 14 | 13 | mixed-signal runs: timers, D2A events, drivers (HYPOTHESIS, six questions) |
| | D9 | 17 | 10 | singles, one cause each |
| | R | 11 | 10 | no card here: lines another plan's card clears but its sidecar does not list (drivers D2 x10, D3 x1) |
| | C1 | 14 | 2 | `$limit` declines and dropped seeds are silent (W0853, W0854) |
| | C2 | 15 | 2 | a codegen refusal carries no code (E0540 x9, E0519 x3, E0527 x2, E0531 x1) |
| | C3 | 6 | 0 | W0852 for an unregistered `$name` is never raised |
| | F1 | 36 | 36 | the front end has no notices (W0252 x27 fixtures, W0251, W0253, W0259, W0149); 3 parse/astgen code lines |
| | T1 | 118 | 118 | locations: an argument, a body item, an event, an lvalue |
| | T2 | 109 | 107 | message words |
| | T3 | 57 | 57 | notes and helps (and a second E0337) |
| | Z1 | 411 | 175 | W0650 only: the two sides run with different probe bounds |
| | Z2 | (0) | | behind Z1 on 93 of those 411, and on 18 lines of other cards: the culprit named in a block both sides print |
| | Z3 | (0) | | behind Z1 on 146 of those 411, and on 9 lines of other cards: a unit only one side rates `.strict` |
| | **sum** | **869** | | |

278 + 114 + 72 + 47 + 12 + 869 = 1392.

"alone" = lines that agree once this one task lands, by the measured blocks. Z1 is also
needed behind another task on 58 lines of this plan (and on about 80 of the lowering plans').

## 2. Task cards

Order: refused runs and wrong numbers first (D1-D9), then the three W0650 cards (Z1 clears
the most lines of any card and makes every later rebaseline readable: do it right after
D1), then missing diagnostics (C1-C3, F1), then text (T1-T3).

Commands, for every card: `W` is the card's worktree. `tools/build-slot.sh W check` and
`tools/build-slot.sh W test-<module>` run at once; a filtered corpus step
(`diff-comp -Dcomp-filter='a|b'`) takes a small lock; gate on `$?`
(`tools/build-slot.sh ... > log 2>&1; echo $?`). No card edits `comp.xfail` by hand: each ends
with `tools/build-slot.sh W diff-comp -Dcomp-rebaseline=true`, then
`comm -13 <(grep -v '^#' tests/differential/comp.xfail | awk '{print $1}' | sort -u) <(grep -v '^#' zig-out/comp.xfail.new | awk '{print $1}' | sort -u)`
must print nothing before `zig-out/comp.xfail.new` replaces the list (the file is
space-separated: never `cut -f1`). A filtered `diff-comp` run fails on a listed fixture that
now agrees: that failure is a card's red-to-green signal, and names the lines to drop.

### D1. `deriv_reads` keeps the lane of every probe `core` reads

- Clears: comp 24 (19 alone; 5 also need a Z card). Size S. Depends on: nothing.
- Lines: `greater_equal`, `greater_than`, `less_equal`, `less_than`, `logical_and`,
  `logical_equal`, `logical_not`, `logical_unequal`, `relational_logical`,
  `conditional_operator`, `laplace_zp_dynamic_pole_sampled`, `idt_assert_release_resumes`,
  `modulo_integer_dynamic_nonzero`, `modulo_integer_dynamic_zero`, `transition` (ch04);
  `conditional_no_else`, `conditional_potential_open`, `double_throw_switch_topology`,
  `switch_branch_solved`, `unassigned_switch_arm`, `event_cross_fires_on_a_time_grid`,
  `spice_cross_latch_device` (ch05); `dynamic_array_index` (ch03); `behavioral_statements`
  (annex A). All `exit status old 0, new 1` but `modulo_integer_dynamic_zero`, whose line
  shows the message.
- Root cause, VERIFIED (`--emit-zig` of all 24, old against new): `src/codegen/zig/DeclGen.zig`
  `genTables` builds `deriv_reads` as the union of the row patterns, the charge-site masks and
  `ddx_reads`. `Liveness` masks are derivative lanes: a comparison or an integer carries none
  (`src/codegen/zig/Liveness.zig` `propagate`: "an integer, a derivative stop and a latch carry
  none"). So `I(p,n) <+ (V(p,n) >= 1.0)` gives `deriv_reads = 0x0` (old: `0x3`);
  `conditional_no_else.va` `0x0` (old `0x2`); `switch_branch_solved.va` `0xb` (old `0xf`).
  The testbench's gate `lib/std/sim/bench/gates.zig` `narrowAssert` steps every unknown
  outside `deriv_reads` by one and requires each row to move by its `jac_const` entry (0 when
  there is none); the row moves by 1, so it prints `narrow_check FAIL: dres[p]/dx[p]: a unit
  step moves the row by 1e0, jac_const says 0e0` and exits 1.
- Old-side oracle: `src/codegen/device/codegen/render.zig` `renderValue`, `.block_param`:
  "Every probe read needs its lane; `deriv_reads` is this sound superset"
  (`gen_mask.set(self.jac.deriv_reads, u)`). `lib/contract/masks.zig` `derivReads`: an
  unknown outside the mask is one the rows are affine in, with `jacConst` its exact partials.
  The new backend emits no `jac_const`, so outside the mask a row may not move at all.
- The edit, `src/codegen/zig/DeclGen.zig` `genTables`, after the two loops that fill `all`
  and before the `dg.print` of `deriv_reads`:

  ```zig
  // Every probe `core` reads keeps its lane, as the old backend's
  // `renderValue` did: outside `deriv_reads` a row may move only by its
  // `jac_const` entry (bench/gates.zig `narrowAssert`), and a comparison or
  // an integer conversion moves a row with no derivative lane.
  for (dg.air.instructions.items(.tag), dg.air.instructions.items(.data), dg.live.used) |tag, data, used| {
      if (tag != .probe or !used) continue;
      const u = data.ty_index.index;
      assert(u < dg.nU());
      all[u / 64] |= @as(u64, 1) << @intCast(u % 64);
  }
  ```

  `dg.live` is the `core` phase's `Liveness` (`used[i]`: something `core` runs reads
  instruction `i`); a probe only `say` reads stays out. `jac_pattern` is not touched: its bit
  means "the derivative may be nonzero", which is false here, and `patAssert` agrees.
- Red first: new test in `src/codegen/test.zig` (helper `emit`), "D1 a probe read through a
  comparison keeps its lane": body `module d(p, n); inout p, n; electrical p, n; analog I(p, n)
  <+ (V(p, n) >= 1.0); endmodule`; expect `std.mem.find(u8, r.ok.text, "pub const deriv_reads:
  u64 = 0x3;") != null`. Red before the edit (`0x0`). Planted fault after: drop the `!used`
  test's negation (skip every probe): red again. The corpus oracle is the gate itself:
  `narrowAssert` is what failed.
- Commands: `test-codegen`; `diff-comp -Dcomp-filter='ch04_expressions/greater_equal|ch04_expressions/logical_not|ch05_analog_behavior/conditional_no_else|ch05_analog_behavior/switch_branch_solved|ch04_expressions/transition.va|annex_a_syntax/behavioral_statements'`
  (6 stale lines expected); then `diff-codegen` (device text changes: the family widens; every
  row must stay bit for bit) and the comp rebaseline. Lists: `comp.xfail` -19 at least; 5 of
  the 24 keep a line for the Z cards (`modulo_integer_dynamic_*`, `transition`,
  `event_cross_fires_on_a_time_grid`, `spice_cross_latch_device`).
- Traps: `DeclGen.zig` is shared with D2 and D7 (serialize D1, D2, D7). A wider
  `deriv_reads` widens `K.Family(n_u, deriv_reads)`: DV0 eval time can move on devices whose
  conditions read probes; that is the old device's width, not a regression to chase.
  `HYPOTHESIS` only in this: that all 24 exits are the gate (23 are inferred from the same
  `deriv_reads` signature); one `vera-next --run` of `greater_equal.va` shows the line.

### D2. The device tables a host reads: `u_abstol`, `u_nodeset`, `decl_meta`, a q site's `lte`

- Clears: comp 14 (13 alone). Size M. Depends on: D1 (same file).
- Lines: `abstol[...] got=1e-6` x7 (`annex_d_access_v_without_include`, `ddt_output_abstol`,
  `nature_as_ddt_abstol_argument`, `inherited_flow_tolerance_minimum`,
  `mixed_signal_smallest_abstol`, `node_abstol_resolved_segment`, `node_abstol_vector_ports`);
  nodeset `got=1 want=3` x3 (`nodeset_01_*`, `nodeset_02_*`, `spice_nodeset_cubic`);
  `meta count got=0 want=3` x2 (`desc_net_rows`, `desc_units_output_variable_rows`;
  `desc_units_parameter_rows` shows the same line and is lower-codes' C15 first);
  `qsite[1] got=... lte want=... nolte` x2
  (`idt_is_a_charge_site`, `charge_sites_lte_attribute`).
- Root cause, VERIFIED for the first three (`--emit-zig`: the old text declares
  `pub const u_abstol = [n_u]f64{...}` ("§3.6.1.2 `abstol` per unknown"), `pub const u_nodeset
  = [n_u]?f64{...}` ("§3.6.3.2 nodeset"), `pub const decl_meta = [_]contract.DeclMeta{ .{ .kind
  = .net, .name = "p", .desc = "input terminal" }, ...}`; the new text declares none, and the
  host falls back to the contract's defaults: abstol 1e-6, no nodeset, no rows). The `lte` flag,
  VERIFIED the same way on `ch04_expressions/idt_is_a_charge_site.va`: the old text declares
  `pub const q_lte = [n_q]bool{ true, false };` ("Which charge sites join the host's
  local-truncation-error check (VerA's `vera_lte` attribute; all of them unless a model says
  so)"), the new text has no `q_lte`, and the contract's default is every site.
- Old-side oracle: the text above is written by `src/codegen/device/codegen/` (grep the three
  doc comments: `§3.6.1.2 \`abstol\` per unknown`, `§3.6.3.2 nodeset`, `§2.9.2 \`desc\`/\`units\``);
  the values come from `src/ir/Lowered.zig` (`nodesets: std.ArrayList(Nodeset)`, "the
  optional `u_nodeset` table only when this is non-empty"; `potential_abstol` and the
  per-node abstol its node rows carry; the `desc`/`units` rows). The contract reads them by name: `lib/contract` (`u_abstol`,
  `u_nodeset`, `decl_meta`, `contract.DeclMeta`).
- The edit:
  - `src/Air/Device.zig` has none of this today (`grep -n 'abstol\|nodeset\|desc'`: no
    line). Add the column `abstol: f64` to `Node` (the six questions: one per unknown, read
    once by `genTables`, 8 bytes, written by Sema's net pass). Add two cold existence tables,
    sized by what the source declares, never a field per node:
    `nodesets: std.MultiArrayList(struct { node: Node.Index, value: f64 })` and
    `decl_meta: std.MultiArrayList(struct { kind: enum(u8) { net, branch, variable, parameter }, name: InternPool.String, desc: InternPool.String, units: InternPool.String })`
    (`.empty` string = absent). Assert `@sizeOf` of both row structs (16 and 16 bytes).
  - `src/Sema/net.zig` (where a node row is appended) fills `abstol` from the node's
    discipline (potential nature's `abstol` for a net, flow nature's for a flow unknown, the
    `ddt`/`idt` nature's for an operator unknown: old `Lowered.zig` node rows are the
    reference, and the 8 fixtures name every case); `src/Sema/nature.zig` already resolves
    natures. Nodeset: the `nodeset` statement / attribute lowers to a `nodesets` row.
    `desc`/`units`: `src/Sema/attr.zig` appends a `decl_meta` row per declaration that
    carries either attribute, in declaration order.
  - `Device.charge_sites` gains the column `lte: bool` (an `idt` site is `false`; a `ddt`
    site is `true` unless its statement carries `(* vera_lte = 0 *)`: the two fixtures name
    both cases); `genTables` prints `pub const q_lte = [n_q]bool{ ... };` when any is false.
  - `src/codegen/zig/DeclGen.zig` `genTables`: print the three tables in the old spelling
    (`pub const u_abstol = [n_u]f64{ ... };`, `pub const u_nodeset = [n_u]?f64{ ... };` with
    `null` for an absent row, `pub const decl_meta = [_]contract.DeclMeta{ .{ .kind = .net,
    .name = "p", .desc = "...", .units = "..." }, ... };`), each only when it has a
    non-default row, as the old text does.
- Red first: `src/codegen/test.zig`: a module with `nature ... abstol = 1e-3` on its port
  expects `pub const u_abstol` with `1e-3`; planted fault: write the potential nature's abstol
  for a flow unknown, and `inherited_flow_tolerance_minimum.va` (filter below) goes red.
- Commands: `test-sema`, `test-codegen`,
  `diff-comp -Dcomp-filter='abstol|nodeset|desc_net_rows|desc_units|idt_is_a_charge_site|charge_sites_lte'`,
  `diff-lower` (the `Device` tables it prints must not move: add the new tables to its printer
  only if the old side's table has them), `diff-codegen`.
- Traps: `Air.Device` is read by `diff-lower`'s table printer; a new column there is a new
  compared column. Lowering's plans (lower-numbers) also add `Device` tables: rebase on them.

### D4. Small-signal rows of filters (`ac_dyn_slots`) and `ac_stim`

- Clears: comp 7 (1 alone, 6 also need a Z card). Size M. Depends on: nothing.
- Lines: `acdyn[(a,in) f=0].re got=0e0 want=1e0` on `laplace_ac_response`,
  `laplace_np_real_pole_zero_imaginary`, `laplace_zp_parameter_roots_ac`, `zi_ac_response`;
  `absdelay_ac_phase` (exit 0 -> 1, a `//! acdyn` fixture); `ac_stim_dynamic_magnitude` (a
  `d res[p]/d x[ctrl]` row the old side lacks), `ac_stim_quadrature` (`res[q] = 1.923132e-17`
  old, `6.123234e-17` new: cos(pi/2) through another route).
- Root cause, VERIFIED for the four `acdyn` lines (`--emit-zig` of
  `ch04_expressions/laplace_ac_response.va`: `ac_dyn` occurs 4 times in the old text, 0 in
  the new): `acdyn` is the host's small-signal transfer through an operator's internal
  unknowns, which the device declares as `ac_dyn_slots`; `src/codegen/zig/host.zig` says the
  new device has none ("`jac_const`, `ac_dyn_slots` or `collapse`, so no extra entry"), so
  the transfer is 0. The edit: the filter and delay sites of `src/codegen/zig/ops/filter.zig`
  (and the absdelay site in `src/codegen/zig/ops.zig`) each declare their slot, and
  `DeclGen` prints `pub const ac_dyn_slots`, in the old text's spelling: copy the
  declaration and its doc comment from the old `--emit-zig` text of the fixture
  (`grep -n ac_dyn -B3 -A8`), which is the spec. HYPOTHESIS for the other three lines:
  `absdelay_ac_phase` fails for the same missing slot; the two `ac_stim` rows are separate
  (see Traps).
- Old-side oracle: `src/codegen/device/codegen` (`ac_dyn_slots`), `src/codegen/exe/text/body.zig.txt`
  (the `acdyn[...]` check).
- Red first: the four `acdyn` fixtures; planted fault: a slot with the wrong sign flips
  `re=1` to `-1`.
- Commands: `test-codegen`, `diff-comp -Dcomp-filter='ac_response|laplace_np_real_pole|laplace_zp_parameter_roots_ac|absdelay_ac_phase|ac_stim_'`, `diff-codegen`.
- Traps: `ac_stim_quadrature`'s 1e-17 is a wrong number only if the old value is the
  reference; `cos(pi/2)*1` is 6.123234e-17 in double, so check which side computes the phase
  in degrees first (old `lib/kernels`, new `lib/std/kernels`: `diff-kernels` covers neither
  at this argument). If the new value is the IEEE one, it is a `comp.rulings` line, not a fix.

### D5. `$limit` at run: the previous return is read a step off (HYPOTHESIS)

- Clears: comp 4 (1 alone). Size S or none. Depends on: drivers D2 (check first).
- Lines: `limit_initialize_limiting` (`the SEEDED bias is what the next evaluation limits
  against got=-0.7 want=0`), `limit_user_function_multiple_sites` (`got=-1`),
  `limit_user_function_previous_iterate` (`got=-0.5`), `limit_constant_history` (`constant
  return persists without a contribution got=-3`).
- Root cause: HYPOTHESIS, two candidates. All four read "the previous evaluation's return"
  of a `$limit` (§9.17.3). Ruled out by `--emit-zig` of
  `limit_user_function_previous_iterate.va`: both texts keep the field (old
  `limiter_previous: [1]f64`, written `inst.limiter_previous[0] = m.f0.val()` at the accepted
  point; new `limiter_previous__0`, written `inst.limiter_previous__0 = m.l0.val()` in
  `updateState`). So the value is kept and read one step late or early:
  (1) the check prints from `say` at the accepted point, after `updateState` wrote the new
  return, where the old `.emit` device printed inside the evaluation, before it: then drivers
  D2 (the `.emit` display path) clears these lines and this card is empty. Check first:
  rerun the filter below after drivers D2 lands.
  (2) if still listed: the order of `D.updateState` and the display pass in
  `lib/std/sim/bench/step.zig` against `src/codegen/exe/text/body.zig.txt` (grep
  `updateState` and `displayPass` in both; the old order is the spec), and for
  `limit_initialize_limiting` the seed: `src/codegen/zig/limit.zig` `genSeed` must initialise
  `limiter_previous__k` to the seeded value as the old `seed` does (grep `limiter_previous`
  in the old text of that fixture).
- Old-side oracle: `src/codegen/device/cg_limit.zig` `emit`, `src/codegen/device/codegen/state.zig`.
- Red first: the four fixtures. If (2): `diff-codegen` did not see it because no sequence
  of `tests/differential/codegen/dyn.zig` accepts a point and then evaluates a `$limit`
  site again; add that two-point sequence, which must go red before the fix.
- Commands: `test-codegen`, `diff-comp -Dcomp-filter='limit_initialize_limiting|limit_user_function|limit_constant_history'`, `diff-codegen -Dcodegen-filter='limit_'`.

### D6. `$vera_reject_step` reaches the host

- Clears: comp 3 (3 alone: 2 `rw-codegen (run)`, 1 `rw-codegen (display phase)`). Size S.
  Depends on: nothing. Found independently by plan-drivers (its §4 item 7); it is this plan's.
- Lines: `vera_reject_step_retry`, `table_capture_rejected_step_recaptures`,
  `held_sformat_string_survives_rejected_step` (`--- point 2 rejected: retry at 1.5e0 ---`
  old, `--- point 3 ---` new).
- Root cause, VERIFIED by reading: Sema lowers the call (`src/Sema/kernel.zig` `rejectStep`:
  a device slot holding the earliest retry time, `+inf` when no call ran;
  `src/Air/Device.zig` documents the slot), the new runner honours a request
  (`lib/std/sim/bench/step.zig`: prints `--- point {d} rejected: retry at {e} ---`), and
  nothing in `src/codegen/zig` writes `request_reject_at` (`grep -rn request_reject_at
  src/codegen/zig`: no line). The device's `updateState` always returns `.ok`.
- Old-side oracle: `src/codegen/device/codegen/accept.zig` and `state.zig` (grep
  `request_reject_at`): at the accepted point, `if (retry < +inf) return .{ .request_reject_at
  = retry };` after the state is staged and before it is committed; `lib/contract/sim_state.zig`
  `UpdateResult`.
- The edit, beside `$bound_step`, whose slot takes the same road
  (`dg.device.kernel.bound_step`):
  - `src/codegen/zig/ops.zig`: where `Core(S)` gets ` bound_step: F.zOf(S, 0x..),` and
    `core`'s return gets ` .bound_step = s<slot>,` (the two `if
    (dg.device.kernel.bound_step) |a|` lines), add the same two lines for
    `dg.device.kernel.reject_step` (field `reject_step`).
  - `src/codegen/zig/state.zig`, the function that prints `pub fn updateState` (it reads
    `dg.device.kernel.bound_step != null` and ends the body with `return .ok;`): when
    `dg.device.kernel.reject_step != null`, print, after the held values are staged and
    before they are committed to `inst`,
    `if (m.reject_step.val() < std.math.inf(f64)) return .{ .request_reject_at = m.reject_step.val() };`
    so a rejected step keeps the previous state (the three fixtures test exactly that: a
    table capture and a held `$sformat` string must survive the retry). `updateState` must
    be emitted when the slot exists even if the device holds no other state
    (`state.zig`'s "when" condition gains `or reject_step != null`).
- Red first: `src/codegen/test.zig`: a module with `$vera_reject_step(1.5)` under a condition
  expects `request_reject_at` in the text. Planted fault: return it after the commit:
  `table_capture_rejected_step_recaptures.va` goes red.
- Commands: `test-codegen`, `diff-comp -Dcomp-filter='reject_step|rejected_step'`, `diff-codegen`.
- Traps: `state.zig` is L11c's file (timer re-arm, in progress on `l11c-timer-rearm`):
  land after it.

### D7. `Model`: a field for each §3.4.7 `aliasparam`, and the range check of a card value

- Clears: comp 9 (6 alone). Size M. Depends on: D2 (same file). Two parts, (a) VERIFIED, (b) HYPOTHESIS.
- (a), 6 lines: `annex_a_syntax/declarations`, `annex_a_syntax/parameter_declarations`,
  `ch03_data_types/alias_card_write_sets_original_given`, `ch03_data_types/parameter_alias`,
  `exhaustive/parameters`, `combined/macro_alias_parameter_ranges` (all `rw-codegen
  (codegen): exit status old 0, new 1`; each has an `aliasparam` and a `//! param <alias> =
  <value>` card).
- Root cause, VERIFIED (`--emit-zig` of `parameter_alias.va`): the old `Model` has
  `trise: f64 = 0.0, // §3.4.7 alias of \`dtemp\`` and its `derive` "raises an alias's
  original" (when the alias is given and the original is not, the original takes the alias's
  value; `setGiven` marks it); the new `Model` has no `trise` field, so the testbench's card
  write `model.trise = 25` does not compile ("does not compile" is why the judge says
  `rw-codegen (codegen)`).
- Old-side oracle: `src/codegen/device/codegen/` (grep `§3.4.7 alias of`), the `Model`
  struct and `derive`.
- The edit: `src/Air/Device.zig` has no alias table (`grep -n alias`: no line; Sema knows
  them, `src/Sema/param.zig` tests `.aliasparam`): add `aliases: std.MultiArrayList(struct { name: InternPool.String, param: Param.Index })`
  filled in `src/Sema/param.zig` where `aliasparam` is declared (E0373's site knows an alias
  from a parameter). `src/codegen/zig/DeclGen.zig`: one `Model` field per alias, typed as its
  original, default the original's; in `derive`, before the dependent defaults:
  `if (given(alias) and !given(original)) model.original = model.alias;` and mark the
  original given (the old `derive`'s order: aliases first, then `derive` proper); the host
  literal tables (`src/codegen/zig/host.zig`) list the alias as a card name of the original.
- Red first: `src/codegen/test.zig`: `parameter real dtemp = 0; aliasparam trise = dtemp;`
  expects `trise: f64` in the text. Planted fault: skip the copy in `derive`:
  `parameter_alias.va`'s check `an override through the alias reaches the original
  parameter` prints `ok=0`.
- Commands: `test-sema`, `test-codegen`, `diff-comp -Dcomp-filter='parameter_alias|alias_card_write|parameter_declarations|annex_a_syntax/declarations|exhaustive/parameters|macro_alias'`, `diff-codegen`.
- (b), 3 lines: `range_card_value_below_from_rejected`, `range_card_value_excluded_rejected`,
  `geometry_card_mfactor_outside_domain_is_fatal` (exit 1 old, 0 new; two also need Z1 and Z3).
  Root cause, VERIFIED for the first two (`--emit-zig` of
  `ch03_data_types/range_card_value_below_from_rejected.va`): the old text has

  ```zig
  /// §3.4.2 the declared `from`/`exclude` ranges: the first parameter the
  /// card (after `derive`) puts outside its range, or null.
  pub fn checkRange(model: *const Model) ?[]const u8 {
      {
          const v: f64 = model.r;
          if (!((v > 0.0 and v < @as(f64, @bitCast(@as(u64, 0x7ff0000000000000))))) or (v >= 2.0 and v <= 2.0)) return "r";
      }
      return null;
  }
  ```

  and the new text has no `checkRange`. The new bench already calls it when declared
  (`lib/std/sim/bench.zig`: `if (comptime @hasDecl(D, "checkRange")) if (D.checkRange(m)) |name|`)
  and `lib/contract/validate.zig` lists the hook. The edit: `DeclGen` emits `checkRange` in
  that shape, one block per parameter that has ranges (`Device.paramRanges(k)`: each row
  `{ lo, hi, lo_closed, hi_closed, exclude }`): out of range when no `from` row admits the
  value or an `exclude` row does; an integer parameter compares as `f64` of its `i64`; a
  string parameter's ranges compare with `std.mem.eql`. Emit nothing when no parameter has a
  range. `geometry_card_mfactor_outside_domain_is_fatal`: HYPOTHESIS, the sibling hook
  `checkCard` (§9.18 Table 9-29, also in `validate.zig`'s list); `grep -n 'pub fn checkCard' -A12`
  on the old `--emit-zig` text of that fixture is the spec.
  Red first: `src/codegen/test.zig`: `parameter real r = 1.0 from (0:inf) exclude 2.0;`
  expects `pub fn checkRange` and `return "r";` in the text; planted fault: drop the
  `exclude` half, and `range_card_value_excluded_rejected.va` stays listed.
  Filter: `diff-comp -Dcomp-filter='range_card_value|geometry_card_mfactor'`.

### D8. Mixed-signal runs (HYPOTHESIS, six causes)

- Clears: comp 14 (13 alone). Size L. Depends on: the digital plan's bridge work; do not
  start before its cards for `lib/std/sim/mixed*` are named.
- Lines and the question each asks (`vera-next --run <fixture>` beside the memo's old text
  is the first step of each; the fixtures are `verilog-ams/ch07_mixed_signal/` unless said):
  1. `timer_runtime_body_period`, `timer_runtime_controls`, `timer_runtime_drift`,
     `timer_runtime_enable` (`t = 2e-9` old, `7e-9` new; `4.096` for drift): a `timer()`
     whose arguments are run-time values takes the wrong next time. This is L11c's class
     (controls read before the event body); check after `l11c-timer-rearm` lands, before
     anything else.
  2. `mixed_event_parameters_override`, `mixed_event_parameters_sweep` (`x[p] = 0.6`
     old, `0.375` new): a parameter override does not reach the D2A element's event.
  3. `driver_state_histogram`, `driver_update_without_resolved_change` (the check line
     prints before `--- point 0 ---`): the order of the digital initial transcript and the
     first analog point.
  4. `named_event_from_analog_reaches_digital` (`t = 5e-9` old, `1e-8` new): a breakpoint
     the analog side owes the digital event is missing.
  5. `receiver_value_set_by_connectmodule`, `analog_initial_before_digital_initial`,
     `digital_value_has_zero_derivative`, `annex_a_syntax/drive_strength_unsupported`
     (`x[w] = 1` old, `0` new): a digital value read by the analog block is its initial
     value, not the settled one.
  6. `probe_in_continuous_assign_refused` (exit 1 old, 0 new): a refusal at run the new
     side lacks.
- Old-side oracle: `src/codegen/exe/mixed.zig`, `lib/sim/rt`. New: `lib/std/sim/mixed.zig`,
  `lib/std/sim/bench/mixed.zig`.
- This card is a list of six questions, not six designs: each answered question becomes a
  card of the digital plan or of this one. It is here so the 14 lines have an owner.

### D9. Singles (one cause each; a row is its own small task)

| fixture | line says | cause / the question | where |
|---|---|---|---|
| `spice/cccs_inside_a_spice_subcircuit`, `spice/mfactor_on_a_netlist_subckt` | exit 0 -> 1 | HYPOTHESIS: a probe of a subcircuit-internal node from the deck (lower.md C-G18). `vera-next --run` prints the refusal | `src/Sema/netlist.zig` |
| `spice/spice_subcircuit` | `x[vcc]` old, `x[osc1Z2evcc]` new | the unknown of a subcircuit port merged with a top net keeps the inner name; old names the top net | `src/Sema/netlist.zig`, the net merge; `Device.nodeName` |
| `spice/spice_fet_card_instantiates_model_module` | the `$strobe` line is missing | HYPOTHESIS: a display task of a module instantiated from a deck card is not in `say_sites` | `src/codegen/zig/say.zig` `plan` |
| `spice/spice_binned_model_selects_by_l_and_w` | exit 0 -> 1 (codegen) | HYPOTHESIS: `.model` binning (`lmin/lmax/wmin/wmax`) selects no bin; `vera-next --run` prints why | `src/Sema/netlist.zig` |
| `ch06_hierarchy/vector_port_past_256_unknowns` | exit 0 -> 1 (codegen) | the new text has `pub const U = enum(u32)` (old `enum(u9)`); HYPOTHESIS: a `[n_u]` table or `@intFromEnum` in the bench assumes the narrowest tag. `vera-next --check` prints the zig error | `src/codegen/zig/DeclGen.zig`, the `U` enum |
| `ch06_hierarchy/paramset_outer_defparam_selection_parameter`, `paramset_outer_defparam_wide_card` | `got=14 want=21`, `got=0 want=4.29497e+09` | a `defparam` from outside a paramset-selected instance is applied before selection (wrong member) and a wide (> 2^32) card value is truncated | `src/Sema/param_paramset.zig`, `src/Sema/defparam.zig` |
| `ch09_system_tasks/simparam_str_analysis_name_host_table` | `got=0 want=2.5` | `$simparam$str("analysis_name")` compared with a host label: the host's table of names is not consulted | `src/codegen/zig/calls.zig` (`simparam$str`), `lib/std/sim/bench` |
| `ch03_data_types/string_replication_parameter_multiplier` | `got=0 want=1` | `{n{"ab"}}` with `n` a parameter set by a card: folded at the default | `src/Sema/string.zig` |
| `ch03_data_types/vera_scratch_uninit_reads_nan_when_safe` | `got=0 want=1` | an unwritten `(* vera_scratch *)` slot reads 0, old NaN | `src/codegen/zig/Function.zig`, slot initialisers |
| `ch03_data_types/integer_parameter_precision_conditional` | `...289928` old, `...290112` new | a 64-bit integer goes through a double in a `?:`; offered to lower-numbers (conversion C2's class) | `src/Sema/expr.zig`, the conditional's common type |
| `ch04_expressions/pow_parameter_derivative` | `got=-0` old, `got=0` new | sign of zero of `pow(0, y)`'s value: codegen.md §10 Q2's class; rule it with `abs.va` or fix `fold` | `lib/std/kernels/fold.zig` |
| `ch04_expressions/partially_correlated_noise` | `thermal(b,c)` new, `thermal(flow(a,cb),flow(a,cb))` old | a noise source on a flow branch is named by its nodes, not by the flow unknown | `src/codegen/zig/noise.zig`, the source's pair |
| `ch04_expressions/absdelay_history_past_capacity` | W1051 text | the run-time warning names the instance `absdelay_history_past_capacity.absdelay_history_past_capacity__analog_op__absdelay` on the old side | `lib/std/kernels/ops.zig`, the absdelay overflow print |
| `ch05_analog_behavior/event_timer_enable` | a check line missing before `next_bp = none` | HYPOTHESIS: a `$strobe` inside a `timer` body whose enable is 0 at t=0; L11c's class | `src/codegen/zig/state.zig` |
| `ch12_vpi_routines/square_law` | `x[q] = 1` old, `0` new | a user `$systf` output argument is not written back; also needs C3 | `src/codegen/zig/systf.zig` `$systf$out` |

Commands for each row: `diff-comp -Dcomp-filter='<fixture>'` red (listed) before, stale after.


### R. Lines that ride on another plan's card (no work here; listed so they have an owner)

- Clears: comp 11 (10 alone). No implementer: the lead checks each after the named card's
  rebaseline; a line that stays is re-owned then (to D9's table if its cause is new).

| fixture | first difference | cleared by | why |
|---|---|---|---|
| `ch04_expressions/runtime_log_domain_rejected`, `runtime_pow_constant_exponent_rejected`, `runtime_pow_domain_rejected`, `runtime_sqrt_domain_rejected`, `transcendental_domain_runtime_error` | exit status old 1, new 0 | drivers D2 (its step 7: the testbench root declares `vera_kernels.report_domain`) | VERIFIED by reading: `lib/std/kernels/math.zig` `zDomain` is compiled out unless the program's root declares `pub const vera_kernels: kernels.Options = .{ .report_domain = true }`, and the root `src/codegen/bench.zig` writes declares none. drivers.tsv lists the 5 siblings whose line shows the message (`modulo_*`, `runtime_ln*`); these 5 show only the exit status |
| `exhaustive/display_formats` | `int   %h  -> 0000002a` old, `2a` new | drivers D2 (prints by the `.emit` path) | the same cause as `ch09_system_tasks/display_formats.va`, which drivers.tsv lists |
| `verilog-ams/ch08_scheduling/monitor_after_macro_process`, `monitor_at_analog_only_solutions` | `monitor t=4 v=7 ok=1` old, missing new | drivers D2 (`$monitor` becomes a site) | HYPOTHESIS: drivers' rule counts `verilog-a` fixtures only; these are the mixed bench |
| `ch09_system_tasks/sformat_variable_format_mismatch_continues` | old prints `warning: $sformat: LRM 9.5.3: the format string "<%d>" has fewer specifications than its 2 argument(s)` at run | drivers D2 (the `.emit` device's run-time `$sformat` warning) | HYPOTHESIS |
| `ch09_system_tasks/severity_in_rejected_iteration_has_no_effect` | `x[p] = 1.000000e-10` old, `0` new | drivers D2 (severity tasks run at the accepted point only) | HYPOTHESIS |
| `ch09_system_tasks/file_read_scan` | new prints a W0650 the old lacks; a §9.5 read behind it | Z1/Z3 here, then drivers D3 | the old `--lint` warns W0850 on it |

### The three W0650 cards (Z1, Z2, Z3): what is compared, and why nothing wrong can pass

W0650 ("unit N is not provably finite, so it compiles `.strict`") is VerA's own lint about a
unit's float mode. Its rule changed on purpose (lib/TODO.md §11.9, settled): the new prover's
intervals are sound IEEE 754 (the old one assumed finite op finite is finite), and the new
compiler bounds every probe by a default box, `Air.Float.default_unknown_bound = 10`, where
the old one leaves a probe unbounded unless `--unknown-bound=B` is given. Measured over the
1278 listed fixtures, matching W0650 blocks by their `unit N`:

| what differs | units | fixtures | card |
|---|---|---|---|
| nothing but the probe bound: with `--unknown-bound=10` on the old side the streams are byte-equal | | 213 (175 of this plan's W0650-only lines) | Z1 |
| with equal bounds, a block both sides print for the same unit: headline and `-->` line always equal (0 of 381 differ), the culprit label differs | 131 | 112 | Z2 |
| with equal bounds, a unit only the old side rates `.strict` | 145 | 137 | Z3 |
| with equal bounds, a unit only the new side rates `.strict` | 107 | 97 | Z3 |

No card stops comparing W0650. After the three: every W0650 block is compared byte for byte
against the old compiler run at the same probe bound, except a block for a unit only one
side rates `.strict`, and that block leaves the comparison only when a machine-checked
certificate names the fixture, the unit and the side (Z3). The proof that a wrong diagnostic
cannot pass is in each card under "Cannot hide".

### Z1. diff-comp runs the old compiler at the new compiler's probe bound

- Clears: comp 175 alone (measured); it is also the first step of the other 236 W0650-only
  lines and of 58 lines of other cards. Size S. Depends on: nothing. Do it right after D1.
- Root cause, VERIFIED by measurement: `src/Air/Float.zig` `analyze` rates a root with every
  probe in `[-B, B]`, `B = in.unknown_bound orelse default_unknown_bound` (10); the old
  `src/prove/seed.zig` bounds a probe only when `proof.Options.unknown_bound` is set
  (`--unknown-bound=`, `src/cli/args.zig`). diff-comp hands both drivers the harness's
  command line, which has no `--unknown-bound`, so it compares the old prover at "probes
  unbounded" with the new one at "probes in [-10, 10]": the old culprit is "an expression
  of a probe of node `p`" where the new one, with the probe bounded, is the next unbounded
  thing. Measured, `--lint`, all 2771 analog fixtures:
  - listed fixtures (1278): 145 agree byte for byte today, 358 with `--unknown-bound=10`
    given to the old side; no diagnostic of the old side other than W0650 changes on any of
    them (blocks compared after removing W0650: 0 differences).
  - fixtures that agree today (1493): all 1493 still agree (82 of them print W0650 on both
    sides); none breaks.
  - the old device text (`--emit-zig`, a sample of 50 of the 175): changes in 2, each by one
    line, `@setFloatMode(.strict)` to `@setFloatMode(.optimized)`.
- The edit:
  - `build/rewrite_comp.zig`, where the diff-comp module is made
    (`g.m.make("tests/differential/comp.zig", &.{.{ .name = "vams", ... }})`): add the import
    `.{ .name = "air", .module = byName(g.mods, "air") }`.
  - `tests/differential/comp.zig`: a file-scope constant and its use in `compared`.

    ```zig
    /// The probe bound the old driver runs at: the new compiler's default box
    /// (`Air.Float.default_unknown_bound`, lib/TODO.md §11.9). `vera` leaves a
    /// probe unbounded unless told, so without it the two W0650 rules read
    /// different inputs (research/plan/diag-text.md Z1).
    const old_bound_flag = std.fmt.comptimePrint("--unknown-bound={d}", .{@import("air").Float.default_unknown_bound});
    ```

    In `compared`, before `oldRun`:

    ```zig
    // A fixture that sets its own bound keeps it (none does today).
    const own_bound = for (args) |a| {
        if (std.mem.startsWith(u8, a, "--unknown-bound=")) break true;
    } else false;
    const old_args = if (f.lang == .verilog or own_bound) args else try std.mem.concat(arena, []const u8, &.{ &.{old_bound_flag}, args });
    var old = try oldRun(arena, s, old_args, w_old, exec);
    ```

    `frontEndTiebreak` and the `--jobs=1` rerun keep `args` (the new side's). Add one
    sentence to the file header ("the old driver also gets `--unknown-bound=` the new
    compiler's default box") and to TESTING.md's diff-comp row.
- Cannot hide: nothing is removed from the comparison; every byte of both streams is still
  compared. The old side's input changes to the configuration the new default is defined
  as, and the measurement above shows the change touches no old diagnostic but W0650.
- Old-side oracle: `src/prove/seed.zig` (`if (p.unknown_bound) |b| p.iv[i] = .{ .lo = -@abs(b), .hi = @abs(b) }`).
- Red first: unit test in `comp.zig` beside the `fixture.argv` test: "the old side runs at
  the new default bound": `old_bound_flag` equals `"--unknown-bound=10"` (red when
  `default_unknown_bound` moves without the differential following: the reader then knows
  the old memo is stale). The corpus signal: the filter below lists 4 stale lines.
  Planted fault: pass `old_args` to the new side too (an explicit bound also narrows the new
  diagnostics' walk): `air_passes/examples.zig`'s "an error never rests on the default
  bound" class shows as new differences in the rebaseline.
- Commands: `tools/build-slot.sh W check`;
  `tools/build-slot.sh W diff-comp -Dcomp-filter='spice/limit_fet|ch03_data_types/integer_parameter_precision_control|ch06_hierarchy/defparam.va|spice/spice_paramset_primitive_shadow'`
  (4 stale lines = green); then the full `diff-comp -Dcomp-rebaseline=true`. The old-side
  memo's key holds the arguments, so this one run rebuilds every analog old side (about the
  time of a cold diff-comp); later runs hit the memo again. Lists: `comp.xfail` -175, and
  about 236 + 58 + 80 lines change their reason (the next difference shows).
- Traps: HYPOTHESIS, the one thing not measurable here: a transcript line of the old side
  moving because a unit now compiles `.optimized`. The `comm -13` check of the rebaseline
  shows it as a new path; each such path is a finding (the old device's fast-math body
  against the new versioned unit), reported to the lead, never accepted silently. Do not
  give the new side the flag.

### Z2. The culprit of a W0650 both sides print: the unit's own value first, the leaf through a variable

- Clears: up to 93 W0650-only lines and 18 behind other cards (131 units in 112 fixtures;
  the sidecar's `also_needs` has `Z2`). HYPOTHESIS on how many reach byte equality: the two
  edits below are the two measured causes; the acceptance is a count (Commands). Size M.
  Depends on: Z1.
- Root cause, VERIFIED by reading both walks, the count measured with equal bounds:
  1. Which value is named (46 units, "the label is in another place"). The old
     `src/prove/verdict.zig` `rateUnits` starts its stack with the unit's two values
     (`c.resist_val`, `c.react_val`) and `firstNotFinite` returns the first one popped that
     has no finite bit: nearly always the unit's own value, so the label sits on the
     contribution (`^ a computed expression is not provably finite`). The new
     `src/Air/Float/verdict.zig` `Slice.firstNotFinite` pushes a member's operands and then,
     in the same turn, the condition of every `cond_br` around it; the stack is LIFO, so a
     condition is examined before the value. `spice/primitive_ipulse.va`: old labels the
     `<+` at 107:10, new labels `tp <= 0.0` on line 108.
  2. How it is described (85 units, "same place, other words": 64 old `an expression of
     parameter `x``, new `a computed expression`; 28 another parameter). Both sides search
     the culprit's operands for the first unbounded leaf (old `src/prove/message.zig`
     `unboundedLeaf`, new `verdict.zig` `unboundedLeaf`). The old IR is SSA, so a variable is
     its value and the search walks through it, and through a call's operands; the new
     search stops at a `load` and at a `call`. `annex_a_syntax/expressions.va`
     (`value = (coefficients[0] + coefficients[1]) * 2.0 ** 3.0; ... I(p, n) <+ value;`):
     old `an expression of parameter `coefficients[1]``, new `a computed expression`.
- The edit, `src/Air/Float/verdict.zig`:
  - `Slice.firstNotFinite`: move the block that climbs the control around `i` (the
    `var p = s.tree.parent[i]; while (...)` loop) from after the `switch (tag)` to before
    it. Operands are then pushed last and popped first: a member's value is examined before
    the conditions around it, as the old walk does. The verdict cannot change: `culprit ==
    null` iff every member is finite, whatever the order (`diff-air-passes` holds it).
  - `unboundedLeaf(air, f, root)` gains the tree: `fn unboundedLeaf(air: Air, f: *const
    Float, tree: Tree, root: Inst.Index) ?Inst.Index` (`Who` gets a `tree: Tree` field;
    `rate` already builds it and passes it to `warnNotFinite`, `report` builds its own with
    `buildTree`). Two arms change:
    - `load`: follow the slot's reaching assignment when it is unique, the old IR's SSA
      value: of `tree.users[tree.off[slot]..tree.off[slot + 1]]` (the slot's `assign`s,
      ascending) take the last one whose index is below the load's; follow its `rhs` if
      that assign's parent (`tree.parent`) is the load's parent or one of its ancestors;
      otherwise stop (a write under a branch or a loop the load is outside of is the old
      IR's phi, where the old search stops too).
    - `call`: push its first three arguments (the old `p.operands(inst, &buf)` holds three).
    The budget (`leaf_visits_max`) already bounds a cycle; keep it.
  - `src/next/Compilation/air_passes.zig` `paramsOf`: an element of an array parameter is
    named `name[k]` as the old `Lowered.params[..].name` is (`coefficients[1]`, `tbl[5]`,
    `data[2]`, `denominator[1]`: 5 lines). HYPOTHESIS that the new row's name lacks the
    index: `vera-next --lint --unknown-bound=inf` on
    `verilog-a/ch04_expressions/assignment_pattern.va` shows the name it prints.
  - `warnNotFinite`: add the old side's contract, `if (culprit.toIndex()) |i| assert(!f.finite(@backingInt(i)));`
    (`src/prove/verdict.zig`: `assert(!p.finite[p.idxOf(culprit)])`).
- Cannot hide: nothing leaves the comparison. The edits change which true statement the
  compiler prints; the new assert makes a culprit that is provably finite a crash.
- Old-side oracle: `src/prove/verdict.zig` `rateUnits`, `firstNotFinite`;
  `src/prove/message.zig` `describe`, `unboundedLeaf`.
- Red first, `src/next/Compilation/test.zig` (helper `compileText`, beside "W0650's culprit
  inside an idt names its parameter"):
  1. "W0650 names the parameter behind a variable": `parameter real r = 1.0; real v;
     analog begin v = V(p, n) / r; I(p, n) <+ v; end` expects the label `an expression of
     parameter `r``. Red today (`a computed expression`).
  2. "W0650 points at the contribution, not at the condition around it": the same body
     under `if (V(p, n) > 0.0)`; expects the label's location on the `<+` line.
  Planted faults: follow every assign of a slot instead of the reaching one (a test with
  `if (c) v = a; else v = b;` must keep `a computed expression`); leave the climb after the
  switch (test 2).
- Commands: `test-air`, `test-comp`, `diff-air-passes`; then the acceptance count over the
  111 fixtures with `Z2` in the sidecar, both binaries from `zig-out/bin`:
  `for f in $(awk -F'\t' '$3=="diag-text" && ($4=="Z2" || $5 ~ /Z2/){print $2}' research/plan/diag-text.tsv); do d=tests/conformance/tests; cmp -s <(vera --lint --unknown-bound=10 --sim=verilogA --no-std-defs -I $d/include -I $d/$(dirname $f) $d/$f 2>&1 | grep -A6 'W0650') <(vera-next --lint --sim=verilogA --no-std-defs -I $d/include -I $d/$(dirname $f) $d/$f 2>&1 | grep -A6 'W0650') || echo $f; done | wc -l`
  (drop `--sim=verilogA` for `verilog-ams/` and `spice/` paths). Today: 112. Report the
  number after; then `diff-comp -Dcomp-rebaseline=true`.
- Traps: `verdict.zig` is this card's alone; `air_passes.zig` is shared with C2. A unit
  whose label still differs after this card stays a `comp.xfail` line: see §4 Q2.

### Z3. A unit only one side rates `.strict`: certified by `diff-float`, and only then out of diff-comp

- Clears: up to 146 W0650-only lines and 9 behind other cards (252 units in 234 fixtures:
  145 old-only, 107 new-only). Size L. Depends on: Z1, Z2 (the certificate list is taken
  after them). This is the decided design of research/airpasses.md Q1 ("W0650 presence
  leaves diff-comp for a certificate"), restated whole.
- Root cause: by design, both ways. Old-only: the new prover proves more (arrays are
  slots, Sema folds constants). New-only: the old prover's overflow contract; `V(p,n)/r`
  with `r from (0:inf)` reaches inf at `r = 5e-324` (IEEE 754), the old side called it
  finite.
- Data: one new list, `tests/differential/float.certs`, one line per certified unit:
  `<path> <unit> old|new` (the side that prints the W0650), sorted. About 250 lines. Read
  by two steps, written by neither by hand.
- The edit:
  1. `tests/differential/comp/judge.zig`:

     ```zig
     /// One W0650 block of a stream: the unit its headline names, and its
     /// bytes (headline through the line before its blank line).
     pub const W0650 = struct { unit: u32, text: []const u8 };
     /// Every W0650 block of `text`, in order (`unit N —` in the headline).
     pub fn w0650Blocks(arena: Allocator, text: []const u8) ![]const W0650
     /// `old` and `new` without each W0650 block whose unit the other
     /// stream has no W0650 for, when `certs` holds that (unit, side); and,
     /// when a block went, without the warning count of either summary
     /// (`warning: N warning(s) emitted`, the `; N warning(s) emitted` tail).
     /// `used[k]` is set for each line of `certs` that dropped a block.
     pub fn dropCertified(arena: Allocator, old: *[]const u8, new: *[]const u8, certs: []const Cert, used: []bool) !void
     pub const Cert = struct { unit: u32, side: enum(u8) { old, new } };
     ```

     A lone block with no certificate stays, so the fixture differs and is listed. A block
     for a unit both streams have is never touched.
  2. `tests/differential/comp.zig`: read `float.certs` once (`readList`'s shape, into a
     map path to `[]Cert`); in `compared`, after the fixture root is stripped and before
     `judge.compare`, `try judge.dropCertified(...)` for an analog fixture with certs.
     `report`: a `float.certs` line no run used fails the step ("stale certificate"), as a
     stale `comp.xfail` line does.
  3. New step `diff-float`, `tests/differential/float.zig`, a row of `build/rewrite.zig`
     with diff-lower's imports plus `air`: per analog fixture, in process, the new side's
     `Sema.Analysis` (move the new-side half of `tests/differential/lower.zig`
     `checkFixture`, from `zcu.addFile` to `Sema.analyze`, into
     `tests/differential/lower/sides.zig` `pub fn newSide(arena, io, rel) !?New`; diff-lower
     calls it and its report stays byte-identical), `codegen.floatRoots`, `Air.Float.analyze`
     with the names `air_passes.run` gives. For each line of `float.certs` of that fixture:
     - `new` (the new side is `.strict`, the old was not): the unit must be `.strict` in
       `verdict.modes`, and a witness must exist: a point inside the model's legal inputs
       (each parameter's declared range, each probe in `[-B, B]`) at which `Air.interp`,
       with an observer, sees ±inf or NaN on the unit's slice. Candidates per input: a
       closed end, `nextAfter` of an open end, `floatTrueMin` when 0 is an open lower end,
       ±`floatMax` for an unranged real, the default, `{-B, -1, 0, 1, B}` for a probe; the
       full product up to 4,096 points, else 4,096 seeded picks (`falsify.seed`). No
       witness: the line fails the step and must leave `float.certs` (the fixture's
       `comp.xfail` line comes back, owner `rw-zero`: an imprecision to fix in
       `src/Air/Interval.zig`, or a missed witness whose point joins the candidates).
     - `old` (the new side is `.optimized`, the old was `.strict`): the unit must be
       `.optimized`, and falsification must pass: 1,000 seeded points inside the unit's
       guard box (`f.verdict.box(r)`, `Guard.admits`), every value on the unit's slice
       finite. A non-finite value fails the step and is never listed: it is a soundness
       bug of `Air.Float`.
     The slice is `tests/differential/air_passes/falsify.zig` `oracleSlice` (make it `pub`;
     "a plain fixpoint over the instruction table, sharing nothing with
     `Float/verdict.zig`"), run from each of the unit's root refs.
     `-Dfloat-rebaseline=true` writes `zig-out/float.certs.new`: for every fixture and unit
     where the old `prove.proof.prove(..., .{ .unknown_bound = default_unknown_bound })`
     mode (diff-lower's old side has `Lowered` and `Mir`) and the new mode differ, the line
     if its certificate holds.
  4. `src/next/Compilation/air_passes.zig` `run`, after `Float.analyze`: when W0650 is
     enabled and `comp.float.?.error_count == 0`, assert the number of W0650 rows the call
     added to `comp.wip` equals the number of `.strict` entries of `verdict.modes`.
  5. `tools/gate.sh` and TESTING.md: `diff-float` is a merge-tier step (budget 3 minutes).
- Cannot hide, in three parts. (a) diff-comp drops a W0650 block only for a (fixture, unit,
  side) that `float.certs` names; every line of `float.certs` is checked by `diff-float` on
  every gate, and a line diff-comp did not need fails diff-comp. (b) A certified `old` line
  says the new side prints no W0650 for a unit it compiles `.optimized`: the certificate is
  that no input in the box makes the unit non-finite, found by an interpreter and a slice
  that share no code with the prover; the wrong case (a missing warning on an unsound unit)
  fails the step. A certified `new` line says the new side warns where the old did not: the
  certificate is a concrete input at which the unit is non-finite, so the old side's
  silence was the wrong one. (c) The block and the device agree by the assert of step 4,
  and a unit both sides rate `.strict` keeps its whole block in the byte comparison.
- Red first: `judge.zig` tests ("dropCertified: a lone block with a certificate goes, with
  the count", "without one it stays", "a block both streams have stays, bytes equal");
  `diff-float` planted faults, each red before the step is trusted: the old overflow
  contract reinstated in `Interval`'s `fdiv` (an `old` certificate fails on
  `ch05_analog_behavior/resistor.va`); the witness search returning none (every `new` line
  fails); a `float.certs` line for a unit both sides rate `.strict` (stale in diff-comp).
- Commands: `test-air`, `diff-lower` (byte-identical report), `diff-float
  -Dfloat-rebaseline=true`, then `diff-float`, then `diff-comp -Dcomp-rebaseline=true`.
- Traps: `judge.zig` and `comp.zig` are shared with Z1 (land after it); `lower.zig` is the
  lowering plans' file: the move to `lower/sides.zig` is mechanical, do it in one commit
  they can rebase over. A `new` line with no witness is debt with a name, never a pass.

### C1. A `$limit` the device does not honour says so: W0853, W0854

- Clears: comp 14 (2 alone; 12 also need Z1, 2 of them Z2). Size M. Depends on: nothing.
- Lines: `spice/limit_pnjlimds_dangling_returns_probe`, `spice/limit_seed_explicit_beats_default`
  (W0854), `spice/limit_vds`, and in `ch09_system_tasks/`: `kernel_control_tasks_together`,
  `limit`, `limit_flow_probe_returns_probe`, `limit_named`,
  `limit_omitted_algorithm_neighbour`, `limit_too_few_arguments_returns_probe`,
  `limit_too_many_arguments_returns_probe`, `limit_under_if_returns_probe`,
  `limit_unknown_algorithm_returns_probe`; `combined/limit_and_discontinuity`,
  `combined/named_limiter_nonlinear`. Measured: 13 W0853 and 1 W0854 the new side lacks.
- Root cause, VERIFIED by reading: `src/Sema/limit.zig` `site` returns without a word at
  each reason it cannot honour a call, `finish` drops sites the same way, and `planSeed`
  drops seeds; `grep -rn 'W0853\|W0854' src/Sema src/codegen/zig src/next`: no line.
- Old-side oracle: `src/codegen/device/codegen/plan/limit.zig` `plan` (`Site.decline`,
  `dangling`, `spell`) and its seed pass; reported by `src/codegen/device/cg_limit.zig`
  `emit` at the call's token, `msg`, then `help` when there is one. §9.17.3 lets a simulator
  ignore a limiting request; VerA's rule is to say when it does.
- The edit, `src/Sema/limit.zig` (and one field of `src/Sema.zig`):
  - `Sema` gains `limit_srcs: std.ArrayList(Sema.Analysis.Src) = .empty` (arena), one entry
    per row `site` appends to `device.limit_sites`, same index (`finish` and `planSeed`
    need the call to point at; a `LimitSite` row holds no source).
  - One private helper, the old `Site.decline` and `spell` in one:

    ```zig
    /// W0853 at the call: `$limit(V(hi,lo), "alg"): why`, `$limit(…, "alg")`
    /// when the first argument is no potential probe of nets (`pair` null),
    /// `"?"` for no algorithm string; `help` under it.
    fn decline(s: *Sema, file: Zcu.File.Index, src: Inst.Ref, pair: ?[2]Node.Index, alg: []const u8, why: []const u8, help: []const u8) Allocator.Error!void
    ```

    It formats with `Device.nodeName` (ground is `gnd`) and calls
    `s.failRule(.{ .help = help }, .W0853, file, src, "{s}: {s}", .{ spelled, why })`; with
    an empty `help` it calls `s.fail`.
  - `site`: each early `return` becomes a `decline` then `return`, in the old order and
    words (the table). The order matters: the old side tests the algorithm name first.

    | test in `site` (in this order) | why | help |
    |---|---|---|
    | fewer than 2 arguments, or the 2nd is empty | `names no algorithm, and VerA's own choice is no limiting` | `name one of ` + the algorithm names (copy the old `alg_names` constant) |
    | the 2nd is no constant string, or names no `Alg` | `names no algorithm VerA implements, so VerA applies none` | the same |
    | `access.target` fails, the access is not `.potential`, a node is no net, `hi` is ground, or an argument is a port branch (`pair` null for all of these) | `its first argument is not a §4.4 potential probe of one or two nets` | ``limit the potential `V(a,b)` the flow depends on: the host corrects node voltages`` |
    | `b.conditional != 0 or b.function != null or b.loop != null` | ``it is under an `if`, and the clamp list carries no control flow`` | ``move the call out of the `if`; a polarity guard such as `if (type > 0)` is the trailing sign argument: `$limit(V(a,b), "pnjlim", vte, vcrit, type)` `` |
    | `vals.len < 2 + n` / `> 4 + n` | `too few arguments for the algorithm named` / `too many arguments for the algorithm named` | `` `{alg}` takes {n} argument(s) after its name, then an optional sign, then an optional seed`` |
    | an algorithm argument folds to a string | `an algorithm argument is not real-valued` | none |

    The condition test moves below the algorithm and probe tests (today it is first).
  - `finish`: where a row is skipped: both nets ports (`alg != .pnjlimds and !writable(hi)
    and !writable(lo)`): `both nets are §6.5 ports, which the host masks — there is nothing
    private to correct`, help `limit across an internal node, such as the one behind a
    series resistance`; a `fetlimds` leg with no ladder: `no complete mode ladder`, help
    `write a second fetlimds site on the same gate node and a limvds site across the two
    channel nodes, both channel nodes internal`; a `pnjlimds` leg with no rung: `no complete
    bulk rung`, help `write a second pnjlimds site on the same bulk node and a limvds site
    across the two channel nodes`.
  - `planSeed`: W0854 where a seed is not applied, message only, at the call:
    `V({hi},{lo}) is already seeded by an earlier site`; `V({hi},{lo}) is derived through
    vds, so it is not seeded on its own` (help `seed the leg on the channel's source side
    instead`); `V({hi},{lo}) closes a loop of seeded branches` (help `the other branches of
    the loop already fix it; drop this seed or one of theirs`).
- Red first: `src/Sema/lower_test.zig` (it has the E0361 cases): a module with
  `$limit(V(a, n), "nosuchlim", 1.0)` expects one W0853 whose message ends `names no
  algorithm VerA implements, so VerA applies none`; one under `if` expects the `if` text.
  Planted fault: test the condition before the algorithm (today's order): the
  `limit_unknown_algorithm_returns_probe` words change when the call is also under an `if`.
- Commands: `test-sema`; `diff-comp -Dcomp-filter='limit_under_if_returns_probe|limit_flow_probe_returns_probe|limit_vds|limit_seed_explicit_beats_default|limit_named'`;
  `diff-lower` (the codes column gains W0853/W0854 on the new side: the old side raises
  them at codegen, so `lower.zig`'s code filter must drop the two codes as it drops other
  codegen-stage codes; check `lowerCodes`).
- Traps: `src/Sema/limit.zig` is this card's alone today; `tests/differential/stages.zig`
  puts W0853/W0854 at `.codegen`: leave it, the judge's attribution reads that table.

### C2. A refusal the old backend reports with a code keeps its code and its place

- Clears: comp 15 (2 alone; 13 also need Z1, one of them Z3). Size M. Depends on: nothing.
- Lines: E0540 x9 (`laplace_unpaired_complex_root_rejected`, `laplace_zd_unpaired_zero_rejected`,
  `reject_4_5_11_1_laplace_zp_parameter_roots`, `reject_4_5_11_3_laplace_np_unpaired_pole`,
  `reject_4_5_12_1_zi_zp_unpaired_zero`, `reject_4_5_12_2_zi_zd_unpaired_zero`,
  `reject_4_5_12_3_zi_np_unpaired_pole`, `z_filter_period_rejected`,
  `zi_negative_transition_time_rejected`); E0519 x3 (`noise_table_duplicate_frequency_rejected`,
  `reject_4_6_4_4_noise_table_log_duplicate_frequency`: exit 1 old, 0 new, an unusable table
  accepted; `noise_table_file_name_variable_rejected`); E0527 x2
  (`spice/reject_limit_seed_reads_solution`, `..._through_conditional`: exit 1 old, 0 new);
  E0531 x1 (`reject_vera_timepoint_reads_iterate`: exit 1 old, 0 new).
- Root cause, VERIFIED (`--emit-zig` of `laplace_unpaired_complex_root_rejected.va`): both
  sides print `error: <path>: codegen refused a construct; generated output is not usable`
  and exit 1; the old side then prints `error[E0540]: ...: LRM 4.5.11/4.5.12: a complex
  filter root has no conjugate partner ("If a root is complex, its conjugate shall also be
  present")` at 33:13, the new side nothing: `src/next/Compilation/backend.zig` `codegen`
  drops the reason (`.fail => |why| { ...; _ = why; ...`), and `codegen.Result.fail` is a
  bare string with no code and no place. The words exist: `src/Sema/filter.zig` `Plan.refuse`
  keeps the old text and `src/codegen/zig/ops/filter.zig` `genEval` passes it to `dg.fail`.
  The other three codes are checks the new side has not got at all.
- The edit:
  - `src/codegen.zig`: `Result.fail` becomes a struct.

    ```zig
    pub const Failure = struct {
        /// Why; the `gpa`'s passed to `generate`.
        msg: []u8,
        /// The catalogue code the refusal is reported under, or null for a
        /// construct this backend does not spell yet.
        code: ?vams.Diag.Code = null,
        /// The instruction it is about (`Sema.Analysis.srcs` locates it).
        inst: ?Air.Inst.Index = null,
    };
    pub const Result = union(enum) { ok: link.Output, fail: Failure, ... };
    ```

    `deinit` frees `fail.msg`. Callers that print `fail` (`src/codegen/test.zig`,
    `tests/differential/codegen*.zig`: grep `\.fail`) read `.msg`.
  - `src/codegen/zig/DeclGen.zig`: fields `failure_code: ?Diag.Code = null`,
    `failure_inst: ?Air.Inst.Index = null`; `pub fn failCode(dg: *DeclGen, code: Diag.Code,
    inst: Air.Inst.Index, comptime fmt: []const u8, args: anytype) Error` (as `fail`, plus
    the two fields; same single-failure assert). `src/codegen/zig.zig` `generate` copies
    them into `Result.fail`.
  - `src/next/Compilation/backend.zig` `codegen`, the `.fail` arm, before the existing
    `codegen refused` line (keep that line and the status):

    ```zig
    if (why.code) |code| {
        const loc: vams.Diag.Loc = if (why.inst) |i| blk: {
            const at = an.srcs[@backingInt(i)];
            break :blk if (at.src == .none) .none else errors.instLoc(comp.pp.output(), &comp.units.items[@backingInt(at.file)], at.src);
        } else .none;
        var d = comp.wip.build(.codegen, code, loc);
        d.msg("{s}", .{why.msg});
        try d.emit();
    }
    ```

    (`air_passes.zig` `run` builds the same `locs`; one helper in `errors.zig`,
    `pub fn airLoc(comp, an, i) Diag.Loc`, serves both.)
  - The four sites:

    | code | new site | becomes | old site (the words) |
    |---|---|---|---|
    | E0540 | `ops/filter.zig` `genEval`: `dg.fail("{s}", .{sema_filter.refusal(...) orelse ...})` | `dg.failCode(.E0540, dg.op_sites[k].call, "{s}", ...)` when `refusal` is non-null | `src/codegen/device/codegen/call_operator.zig` (`gen_call.abort(self, .E0540, "{s}", .{m})`) |
    | E0519 | `src/codegen/zig/noise.zig`, where a `noise_table`'s constant knots are collected (before `noiseTablePoints` is printed) | two knots with one frequency: `failCode(.E0519, call, "frequency {d} Hz appears twice, and LRM 4.6.4.3 requires each frequency value to be unique", .{f})`; an argument that is no vector of pairs: `failCode(.E0519, call, "the argument is not a vector of (frequency, power) pairs", .{})` | `src/codegen/device/codegen/plan/noise.zig` (`refuseNoise`) |
    | E0527 | `src/codegen/zig/limit.zig` `genSeed`, per site with a seed (`seedValue(r) != .none`) | the seed depends on the solution: `failCode(.E0527, <the site's call>, "", .{})` | `src/codegen/device/cg_limit.zig` `emit` (`g.an.xDep(lc.seed)`) |
    | E0531 | `src/next/Compilation/air_passes.zig` `run` | per `vera_timepoint` region, `Air.Setup.timepoint(gpa, air, ip, &sema.call_facts.table, region)` returning a value: `comp.wip.build(.codegen, .E0531, locs[region])`, a label `this value can change between iterations` at `locs[v]`, and `run` returns false | `src/codegen/device/prepare.zig` `reportTimepoints` |

    E0527's "depends on the solution" is not a `Liveness` mask (a seed that reads `V`
    through a comparison carries no lane: the `..._through_conditional` fixture): use
    `Air.Setup.invariance(gpa, air, ip, calls)` (`src/Air/Setup.zig`: "with the parameters
    fixed and only the probes moving") and refuse a seed that is not invariant. E0531 needs
    its regions: `Air.Device` gains `timepoints: std.ArrayList(Air.Inst.Index)` (the `block`
    a `(* vera_timepoint *)` statement lowers into; a handful per device, read once), and
    `src/Sema/timepoint.zig` `enter`'s caller wraps the statement in a `block` and appends
    it (with `s.setSrc(block, file, statement)`).
- Old-side oracle: the four old sites of the table; LRM §4.5.11/§4.5.12, §4.6.4.3, §9.17.3.
- Red first: `src/codegen/test.zig`: `laplace_zp(V(p, n), '{-1.0, 0.0}, '{-1.0, 1.0})`
  expects `r.fail.code == .E0540`; a `noise_table('{1.0, 1e-18, 1.0, 1e-24})` expects
  `.E0519` (red today: it generates). `src/next/Compilation/test.zig`: the E0540 module
  expects one E0540 row at the call. Planted faults: pass `null` for the instruction (the
  location test fails); drop the duplicate-frequency test (the fixture exits 0 again).
- Commands: `test-codegen`, `test-comp`, `test-air`;
  `diff-comp -Dcomp-filter='unpaired|z_filter_period|zi_negative_transition|noise_table_duplicate|noise_table_log_duplicate|noise_table_file_name|reject_limit_seed_reads|reject_vera_timepoint_reads'`;
  `diff-codegen` (a refusal's reason is compared there: `codegen.zig`'s reading of `.fail`).
- Traps: `backend.zig` and `air_passes.zig` are shared with Z2/Z3 (small, separate hunks).
  `vera_timepoint_cache.va` is the legal neighbour of E0531: it must stay green.

### C3. W0852: a `$name` the compiler does not define is left to a VPI host, and says so

- Clears: comp 6 (0 alone: all need Z1, 5 also Z2), and it is `square_law`'s second step
  (D9). Size S. Depends on: nothing.
- Lines: `verilog-ams/ch11_vpi/analog_system_task_registration`, `ch12_vpi_routines/`
  `analog_systf_resistor_call`, `analog_systf_sampler_call`, `env_probe`, `sampnhold`,
  `systf_devices` (7 W0852 the new side lacks).
- Root cause, VERIFIED by reading: `src/Sema/syscall.zig` lowers a user system function or
  task to a `call` of `expr.user_callee` and appends its `device.systf` row (the two sites
  that call `s.device.systf.append`), with no diagnostic.
- Old-side oracle: `src/codegen/device/codegen/call_systf.zig` `emitUnregistered`: W0852 at
  the call, message `` `{name}` is not a system function this compiler defines, so it is
  exported in `systf_calls` for a VPI application to supply; a host that binds none will
  not build`` (LRM §12.32.3: `$name` is grammatical and the VPI may define it).
- The edit: at both `device.systf.append` sites of `src/Sema/syscall.zig`, after the
  append: `try s.fail(.W0852, b.unit.file, src, "`{s}` is not a system function this
  compiler defines, so it is exported in `systf_calls` for a VPI application to supply; a
  host that binds none will not build", .{name});` (`name` includes its `$`, as the old
  message prints `$p02_resistor`). One report per call site, as the old side.
- Red first: `src/Sema/lower_test.zig`: a module calling `$my_task(x)` expects one W0852
  with the name. Planted fault: report once per name instead of per call
  (`analog_system_task_registration.va` has two calls of `$p02_resistor`, two W0852).
- Commands: `test-sema`; `diff-comp -Dcomp-filter='ch11_vpi/analog_system_task_registration|ch12_vpi_routines/env_probe'`
  (their lines change reason: the W0852 difference is gone, the W0650 one shows until Z1);
  `diff-lower` (drop W0852 from the compared codes with W0853/W0854, C1).
- Traps: `src/Sema/syscall.zig` is among lower-codes' most-shared files: a two-line hunk,
  rebase on their order. The VPI plan's cards build these fixtures' hosts; W0852 text is
  not theirs.

### F1. The front end's notices (W0252, W0251, W0253, W0259, W0149), and three code lines

- Clears: comp 36 (36 alone). Size M. Depends on: T1 for part (c) only (`Zcu.Part`).
- Lines: (a) 33 that lack a notice: W0252 x27 fixtures (9 accepted designs, tagged
  `rw-codegen (run)`: `gate_instantiation_*`, `pull_gate_strength_resolves`,
  `primitive_strengths_unsupported`, `concatenation_as_switch_terminal`, `udp_*`,
  `generate_block_gate`, `gate_ordered_terminals`; 18 rejected ones, tagged `rw-lower`:
  `reject_A_*` and four `ch07_mixed_signal/*_rejected`/`_unsupported`, where the old side
  warns about a gate and then reports the error both sides report), W0251 x3
  (`specify_block_unsupported`, `timing_checks_unsupported`,
  `reject_A_7_1_pulsestyle_parenthesized`), W0253 (`configuration_source_text`), W0259
  (`own_expm1_function_warns`), W0149 (`undefined_escape_keeps_character`).
  (b) 2 rulings: `annex_b_keywords/keyword_function_name_rejected`,
  `ch04_expressions/reject_4_7_2_1_analog_function_with_range`.
  (c) 1: `ch04_expressions/access_three_nets_rejected`.
- Root cause (a), VERIFIED by reading: the old parser warns while it parses
  (`lib/frontend/parser/inst.zig` `gateNotModelled`, `specify.zig`, `source.zig`,
  `parser.zig` `warnOwnMathFn`, `source.zig` `checkEscapes`), so a notice survives a later
  parse error. The new `lib/std/vams/Parse.zig` has one list, `errors`, and any entry in it
  stops AstGen (`src/next/Compilation/frontend.zig`: `if (u.tree.errors.len != 0) return
  null`); its only W0252 is Sema's, for a named UDP instance (`src/Sema/walk.zig`
  `instance`), which never runs on a tree that did not parse and never sees a gate keyword.
- The edit (a):
  - `lib/std/vams/Ast.zig`: a second list beside `errors`.

    ```zig
    /// What the parser read and an analog compile models with nothing: a
    /// warning each (`parse_errors.reportNotices`), never an error, so a
    /// tree with notices still reaches AstGen.
    notices: []const Notice,
    pub const Notice = struct {
        tag: Tag,
        token: TokenIndex,
        /// `string_escape`: the escape's byte offset inside the string token.
        extra: u32 = 0,
        pub const Tag = enum(u8) { gate, specify, config, own_math_fn, string_escape };
    };
    comptime { assert(@sizeOf(Notice) == 12); }
    ```

    One per noticed statement (a handful per file); written by `Parse`, read once by the
    errors job; freed in `deinit` with `errors`.
  - `lib/std/vams/Parse.zig`: `notices: std.ArrayList(Ast.Notice)`, `pub fn notice(p: *Parse,
    tag: Ast.Notice.Tag, tok: TokenIndex) Allocator.Error!void` (cold, as `warnAt`). Calls:
    `Parse/prim.zig` `parseGates`, first line: `try p.notice(.gate, kw)` (a gate keyword);
    `Parse/udp.zig`, the function that returns `p.addNode(.udp_instantiation, name_tok,
    ...)`: `try p.notice(.gate, name_tok)` (an unnamed UDP instance);
    `parseSpecify`: `.specify` at the `specify` keyword; `Parse/design.zig`, the config
    declaration: `.config` at `config`; `Parse/function.zig` `parseFunction`: `.own_math_fn`
    at the name when it is `expm1` or `ln1p` and the active keyword set reserves it (the
    condition of the old `warnOwnMathFn`).
  - `lib/std/vams/Ast/errors.zig`: `pub fn reportNotices(tree: *const Ast, w: *Diag.Wip)
    Allocator.Error!void`, each at its token (`loc` as `one` builds it), stage `.parse`:

    | tag | code | message (the old words) |
    |---|---|---|
    | `gate` | W0252 | `{found} primitive`, `found` = `sites.found(tree, tok)` (it quotes as the old `found` did: `` `and` primitive``, `pullup primitive`, `b8_udp_mux primitive`) |
    | `specify` | W0251 | the block's timing-check names joined with `, ` then ` never evaluated by the analog solver` (`$setup, $hold, $width, $period never evaluated by the analog solver`); empty when it has none. The names are the main tokens of the block's timing-check items |
    | `config` | W0253 | empty |
    | `own_math_fn` | W0259 | `` `{name}` is a built-in under "{set}"; calls in this file reach the declared function``, `set` the keyword set's specifier (`VAMS-2023`) |

  - W0149 is not a notice of the tree: `Parse.zig` `checkStrings` walks every string token
    with `number_literal.badEscape`; the old `checkEscapes` reports each escape Table 2-2
    lacks, at the escape's own bytes, message `` `\q` ``, as W0149, and one above `\377` as
    E0148. Keep E0148 as it is; for each other escape append a `.string_escape` notice
    (`token` the string, `extra` the escape's offset in it), which `reportNotices` reports
    as W0149 over the escape's two bytes, message the escape in backticks.
    `undefined_escape_keeps_character.va` has three.
  - `src/next/Compilation/errors.zig` `bundle`, per unit, before the parse errors:
    `if (!comp.config.digital()) { ...reportNotices(&u.tree, &pw) ... copy(&w, ..., out) }`
    (the same private `Wip` and `copy` the parse errors use). The IEEE 1364 route reports
    none, as the old `if (self.digital) return`.
- (b) The two rulings. The old parser reports `E0206 identifier is not a port of this
  module: `x`` for the function's own `input x;` after it failed on the function header: a
  cascade on recovered text. Both sides reject with the fixture's own `//! reject E0208`.
  The decision is recorded (research/zero.md row 13; plan-digital rules the `.v` sibling
  `verilog/08_udp/definition_inside_module_rejected.v` in its card DG-R). Two lines of
  `tests/differential/comp.rulings`:
  `verilog-a/annex_b_keywords/keyword_function_name_rejected.va VAMS-2023 §2.8, annex B: a keyword is no function name (E0208); the old parser then reports E0206 for the function's own `input x` on text it recovered, a cascade`
  and the same for `verilog-a/ch04_expressions/reject_4_7_2_1_analog_function_with_range.va`
  citing `§4.7.2.1, A.2.6`. The tiebreak is diff-comp's own (`comp.zig` `tiebreak`: a `//!
  reject` fixture the new side refuses with status 1..125). Red first: a wrong path in the
  ruling line fails the run (a ruling that settles nothing).
- (c) `access_three_nets_rejected.va`: old `E0207 unexpected token: found `,`` at the
  second comma of `V(a, b, c)` (A.8.9: a branch has at most two terminals); new `E0512
  unknown function: `V` with 3 arguments`. `src/Sema/access.zig`, the site that prints
  `` `{s}` with {d} arguments`` under E0512: for an access function
  with more than two, `s.failRule(.{ .part = .{ .before_arg = 2 } }, .E0207, file, src,
  "found `,`", .{})`; `Zcu.Part.before_arg: u32` is the token before argument `k` (T1 adds
  `arg`; this is `arg`'s token minus one).
- Old-side oracle: the five old functions named above; IEEE 1364-2005 §7 (gates), §14
  (specify), §13 (config) for what the analog compile does not model.
- Red first: `lib/std/vams` parser test (beside the `parse_errors` tests): `module m; and
  g(o, a, b); endmodule` gives no error and one notice `.gate` at `and`; the same with a
  syntax error after it keeps the notice. `src/next/Compilation/test.zig`: the module
  compiled for analog prints one W0252 `` `and` primitive``, and none with the 1364 config.
  Planted fault: push the notice into `errors` (AstGen stops: the accepted fixtures fail).
- Commands: `test-vams`, `test-comp`, `diff-parse` (the tree gains a list; its error
  comparison must not move), `diff-diag`;
  `diff-comp -Dcomp-filter='annex_a_syntax/gate_instantiation|annex_a_syntax/reject_A_3|specify_block_unsupported|configuration_source_text|own_expm1|undefined_escape|keyword_function_name|analog_function_with_range|access_three_nets'`.
- Traps: `Parse/prim.zig` and `Ast.zig` are the digital plan's too (its parser cards):
  separate hunks, rebase. `udp_declared_and_instantiated.va` expects four W0252 in source
  order: two from Sema (named instances, quoted) and two notices (unnamed, bare).

### T1. Locations: a report points at the part the old one pointed at

- Clears: comp 118 (118 alone). Size L (one mechanism, about 60 call sites). Depends on:
  nothing. Lower-codes' cards add `fail` sites in the same files: this card changes the
  argument of existing ones.
- Root cause, VERIFIED on every row of the table (old and new `-->` lines, measured):
  `Sema.fail(code, file, src, ...)` is handed the statement or the call, and
  `sema.locate.inst` (`src/Sema/locate.zig`) places a call at its callee's name, a `<+` at
  its target's first byte and anything else at its main token. The old lowering points at
  the offending part: the argument (`mainTok(arg)`), the attribute inside a nature body,
  the event inside `@( )`, the first token of an assignment's target, the `(* *)`
  attribute's name. Ten reports have no location at all (`src = .none`: E0816 x7, E0524,
  E0525, E0532).
- The edit, the mechanism (three files), then the sites.
  - `src/Zcu.zig` `Part` gains five members (the union stays `union(enum)` over `u32`):
    `arg: u32` (argument `k` of the call the instruction is, or of the event function of an
    `@( )` statement), `before_arg: u32` (the token before it: F1), `event` (the first token
    inside an event control's parentheses), `item: u32` (statement `k` of a nature or
    discipline body), `first` (the first token of the instruction's syntax node). Update
    its doc comment.
  - `src/Sema/locate.zig` `part`, new prongs:
    - `.arg => |k|`: `open` = the `(` after the first identifier or system identifier at or
      after `instToken(src)` (a call's main token is its `(`, so `instToken` is the name; an
      event statement's is `@`, and the scan passes `@ (` to the event function's name);
      then `itemStart(tree, open, k)` (it exists: the first token of item `k` of a comma
      list). Null falls back to `inst`.
    - `.before_arg => |k|`: the same token minus one.
    - `.event`: `t = instToken(src)`; if `t` is `@` and `t + 1` is `(`, token `t + 2`; else
      `inst`.
    - `.item => |k|`: from `instToken(src)` (the `nature`/`discipline` keyword) scan to the
      `k + 1`-th `;` at depth 0 before `endnature`/`enddiscipline`: the token after it
      starts item `k` (`rule` in the same file counts `;` the same way); if that token is
      `potential` or `flow` followed by `.`, the item's name is two tokens on
      (`flow.abstol = ...` points at `abstol`).
    - `.first`: `tree.firstToken(node)` of the instruction's `src_node` (add `pub fn
      firstToken(tree: *const Ast, n: Node.Index) TokenIndex` to `lib/std/vams/Ast.zig` if
      it has none: the leftmost leaf's main token, by the node's first child; bounded by the
      nesting depth).
  - `src/Sema.zig`, one helper beside `failRule`:

    ```zig
    /// `fail` about argument `k` of call `call`, whose written arguments are
    /// `args`: at the argument's own instruction when it has one (its main
    /// token, the old `mainTok(arg)`), else at the call with `Part.arg` (a
    /// literal has no instruction; `locate.part` finds its token).
    pub fn failArg(s: *Sema, code: Diag.Code, file: Zcu.File.Index, call: Inst.Ref, args: []const Inst.Ref, k: usize, comptime fmt: []const u8, fmt_args: anytype) Allocator.Error!void {
        if (k < args.len and args[k].toIndex() != null) return s.fail(code, file, args[k], fmt, fmt_args);
        return s.failRule(.{ .part = .{ .arg = @intCast(k) } }, code, file, call, fmt, fmt_args);
    }
    ```

  - The sites, by rule. Each row of the table below names the fixture, the token the old
    side points at and the new site; the rule column of this list says what to pass.
    - **A, an argument** (`failArg`, `k` = the argument the check reads): E0516
      (`Sema/op.zig` `checkBounds`: `r.i`; the `last_crossing` direction: 1), E0517 where
      an argument's value is wrong (`Sema/control.zig` `eventArgs`: the `k` each test
      folds: enable, tolerance, direction), E0819 (`Sema/format.zig` `operands`: `k`),
      E0813 (`Sema/string.zig` `write`/`read`: the destination or source argument), E0822
      (`Sema/syscall.zig` `portConnected`: 0), E0891 (`Sema/kernel.zig` `limit`: 1), E0803
      (`boundStep`: 0), E0805 and E0820 (`discontinuity`: 0), E0504 (`Sema/op.zig` `ddx`:
      1), E0515 (`abstolArg`: the abstol argument), E0521 and E0573 (`noise`: the name or
      label argument), E0321 in a math function (`Sema/syscall.zig` `math`: 0), E0316 for
      a function's `inout`/`output` actual (the call's argument), and the seven E0816 of
      `Sema/dist.zig` `fold`, which pass `.none` today: pass the call and the argument index
      (old: 31:21 is the type string, 35:28 the seed).
    - **B, an item of a nature or discipline body** (`failRule(.{ .part = .{ .item = k } }, ...)`,
      `k` the loop index over `vir.list(Inst.Attr, n.attrs)` or the discipline's items):
      E0340, E0343 (`Sema/nature.zig` `natures`, `disciplines`), E0333, E0334 (`natures`),
      E0341, E0374 (`derivNature`: the index of the `idt_nature`/`ddt_nature` attribute),
      E0370 (`disciplines`). HYPOTHESIS: the Vir lists hold one entry per statement in
      source order; `lib/std/vams/AstGen` (the nature and discipline arms) settles it. If a
      list skips statements, carry the statement index in the Vir entry instead.
    - **C, the first token of a target or a name** (`failRule(.{ .part = .first }, code,
      file, <that ref>, ...)`): E0316, E0317 (`Sema/control.zig` `assignTo`: `lhs_ref`),
      E0435, E0438 (`Sema/discrete.zig` `item`, `Sema/discrete_check.zig` `inst`: the
      assignment's target), E0359 (`Sema/hier.zig` `natureAttr`: the hierarchical name),
      E0901 (`Sema/hier.zig` `resolve`: the name).
    - **D, the event** (`failRule(.{ .part = .event }, ...)` on the `@` statement): E0703,
      E0707 (`Sema/control.zig` `eventWait`), E0704 (`eventExpr`), and E0517 where an
      argument is missing or the list is malformed (`eventArgs`: "requires its ...
      argument", "has a comma before its enable", "takes at most", "a tolerance is given
      but", "expr_tol is given but": the old side points at the event function's name).
    - **E, an attribute's name** (`Part.attr`, which exists: `failRule(.{ .part = .{ .attr
      = k } }, code, file, <the declaration or statement>, ...)`, `k` the attribute's
      index among the item's `(* *)` specs): E0534, E0535, E0538 (`Sema/attr.zig` `check`,
      `scratch`), E0524 (`Sema/op.zig` `interp`), E0525 (`Sema/control.zig` `block`), E0532
      and E0529 (`Sema/timepoint.zig` `enter`: it passes `.none` today; give it the
      statement's ref from its caller).
    - **F, one site each**: E0501 (`Sema/access.zig` `target`: pass the access call, not
      the `<+` statement: the caret becomes the name's width, `^^^`); E0414
      (`Sema/indirect.zig` `lower`: the offending left operand's ref); E0418
      (`Sema/genfor.zig` `unroll`: the loop condition's ref, not the initial assignment);
      E0436 (`Sema/discrete_check.zig` `digitalCalls`: the function's declaration, where
      the old side points, not the call); E0349 (`Sema/param.zig` `declareArray`:
      `.part = .first` on the initializer's ref); E0350 (`Sema/net.zig` `vectorRange`: the
      port declaration, the first of the two); E0351, E0352, E0925 (`Sema/portbind.zig`:
      `.part = .{ .conn = k }`, the connection's index, which exists).

| code | n | fixture | old points at | new points at | new site (`fn`) |
|---|---|---|---|---|---|
| E0316 | 9 | `function_inout_nonvariable` | 8:165 `V` | 8:163 `f` | Sema/control.zig:134 `assignTo`; Sema/control.zig:139 `assignTo` (+1) |
| E0316 |  | `assignment_hierarchical_invalid` | 35:5 `top` | 35:17 `=` |  |
| E0316 |  | `named_block_local_assigned_from_outside_rejected` | 33:5 `myscope` | 33:22 `=` |  |
| E0317 | 1 | `assignment_concatenation_invalid` | 24:5 `{` | 24:12 `=` | Sema/control.zig:141 `assignTo` |
| E0321 | 2 | `ln_string_operand_rejected` | 25:16 `s` | 25:13 `ln` | Sema/syscall.zig:536 `math`; Sema/expr.zig:308 `binary` |
| E0321 |  | `sin_string_operand_rejected` | 23:17 `s` | 23:13 `sin` |  |
| E0333 | 1 | `derived_units_immutable` | 14:42 `units` | 14:1 `nature` | Sema/nature.zig:272 `natures` |
| E0334 | 1 | `derived_access_immutable` | 16:44 `access` | 16:1 `nature` | Sema/nature.zig:273 `natures` |
| E0340 | 6 | `ddt_nature_string_rejected` | 30:5 `ddt_nature` | 26:1 `nature` | Sema/nature.zig:231 `disciplines`; Sema/nature.zig:255 `natures` (+2) |
| E0340 |  | `discipline_nonconstant_user_attribute_rejected` | 34:5 `max_voltage` | 31:1 `discipline` |  |
| E0340 |  | `idt_nature_string_rejected` | 20:5 `idt_nature` | 16:1 `nature` |  |
| E0341 | 4 | `idt_nature_not_a_nature` | 16:66 `idt_nature` | 16:1 `nature` | Sema/nature.zig:285 `derivNature` |
| E0343 | 2 | `discipline_duplicate_user_attribute_rejected` | 38:5 `max_voltage` | 34:1 `discipline` | Sema/nature.zig:228 `disciplines`; Sema/nature.zig:249 `natures` |
| E0343 |  | `duplicate_user_attribute` | 18:74 `maxval` | 18:1 `nature` |  |
| E0349 | 2 | `brace_array_initialiser_rejected` | 44:32 `{` | 44:18 `coeffs` | Sema/param.zig:190 `declareArray` |
| E0350 | 1 | `vector_ports` | 40:19 `p` | 41:35 `p` | Sema/net.zig:278 `vectorRange`; Sema/net.zig:280 `vectorRange` |
| E0351 | 1 | `port_select_of_a_scalar_net_rejected` | 17:18 `.` | 17:22 `[` | Sema/portbind.zig:328 `vectorBase`; Sema/access.zig:311 `nodeOf` |
| E0352 | 2 | `port_part_select_reversed_rejected` | 18:20 `.` | 18:24 `[` | Sema/portbind.zig:277 `memberNodes`; Sema/portbind.zig:297 `memberNodes` (+4) |
| E0359 | 2 | `nature_attribute_nonconstant_invalid` | 34:31 `a` | 34:42 `.` | Sema/hier.zig:216 `natureAttr` |
| E0359 |  | `node_abstol_local_attribute_rejected` | 20:18 `p` | 20:29 `.` |  |
| E0370 | 1 | `reject_3_6_2_5_flow_override_without_flow_nature` | 30:8 `abstol` | 28:1 `discipline` | Sema/nature.zig:218 `disciplines`; Sema/nature.zig:220 `disciplines` |
| E0374 | 3 | `ddt_nature_undeclared_rejected` | 30:5 `ddt_nature` | 26:1 `nature` | Sema/nature.zig:285 `derivNature` |
| E0414 | 1 | `indirect_equation_lhs_invalid` | 20:12 `x` | 20:5 `V` | Sema/indirect.zig:39 `lower` |
| E0418 | 1 | `genvar_loop_condition_reads_a_probe_rejected` | 32:19 `<` | 32:12 `=` | Sema/genfor.zig:55 `unroll`; Sema/genfor.zig:73 `unroll` |
| E0435 | 1 | `continuous_net_continuously_assigned_rejected` | 26:10 `e` | 26:12 `=` | Sema/discrete_check.zig:57 `inst`; Sema/discrete.zig:51 `item` |
| E0436 | 2 | `digital_function_from_analog_rejected` | 59 \|   function real dig_helper(input real x); | 66 \|     y = dig_helper(V(p)); | Sema/discrete_check.zig:325 `digitalCalls`; Sema/func.zig:44 `call` |
| E0436 |  | `digital_function_from_analog_unsupported` | 30 \|   function real digital_scale; | 34 \|   analog I(p) <+ digital_scale(V(p)); |  |
| E0438 | 2 | `reject_A_6_1_assign_to_variable` | 35:10 `r` | 35:12 `=` | Sema/discrete.zig:50 `item` |
| E0501 | 1 | `flow_on_potential_only_net` | \|         ^^^ | \|         ^ | Sema/access.zig:154 `target`; Sema/access.zig:387 `portFlow` (+1) |
| E0504 | 1 | `ddx_two_node_probe_rejected` | 33:36 `V` | 33:17 `ddx` | Sema/op.zig:329 `ddx`; Sema/op.zig:336 `ddx` |
| E0515 | 2 | `ddt_abstol_dynamic_rejected` | 23:33 `V` | 23:23 `ddt` | Sema/op.zig:154 `abstolArg` |
| E0515 |  | `idt_abstol_dynamic_rejected` | 26:38 `V` | 26:20 `idt` |  |
| E0516 | 10 | `absdelay_negative_delay_rejected` | 29:37 `-` | 29:19 `absdelay` | Sema/op.zig:467 `checkBounds` |
| E0516 |  | `absdelay_zero_delay_rejected` | 13:39 `0.0` | 13:22 `absdelay` |  |
| E0516 |  | `idtmod_modulus_rejected` | 28:49 `-` | 28:28 `idtmod` |  |
| E0517 | 18 | `above_noninteger_enable_rejected` | 21:33 `0.5` | 21:5 `@` | Sema/control.zig:178 `eventArgs`; Sema/control.zig:183 `eventArgs` (+13) |
| E0517 |  | `cross_null_expr_rejected` | 29:7 `cross` | 29:5 `@` |  |
| E0517 |  | `reject_5_10_3_cross_string_operand` | 24:13 `s` | 24:5 `@` |  |
| E0521 | 1 | `ac_stim_name_not_literal_rejected` | 43:50 `nm` | 43:42 `ac_stim` | Sema/op.zig:181 `noise` |
| E0524 | 2 | `reject_absdelay_vera_interp_value` | 11:21 `vera_interp` | 11:37 `*` | Sema/op.zig:121 `interp`; Sema/op.zig:125 `interp` (+1) |
| E0524 |  | `reject_absdelay_vera_interp_parameter` | 15:8 `vera_interp` | (no location) |  |
| E0525 | 1 | `reject_vera_nodiff_parameter` | 15:8 `vera_nodiff` | (no location) | Sema/control.zig:326 `block` |
| E0532 | 1 | `reject_vera_timepoint_in_loop` | 18:10 `vera_timepoint` | (no location) | Sema/timepoint.zig:37 `enter`; Sema/timepoint.zig:38 `enter` |
| E0534 | 1 | `reject_vera_scratch_parameter_value` | 17:6 `vera_scratch` | 17:32 `st` | Sema/attr.zig:74 `scratch` |
| E0535 | 2 | `reject_vera_scratch_on_net` | 13:6 `vera_scratch` | 13:33 `m` | Sema/attr.zig:46 `check` |
| E0535 |  | `reject_vera_scratch_on_parameter` | 14:6 `vera_scratch` | 14:37 `g` |  |
| E0538 | 1 | `reject_vera_scratch_unknown_string` | 16:6 `vera_scratch` | 16:45 `st` | Sema/attr.zig:79 `scratch` |
| E0573 | 1 | `white_noise_numeric_label_rejected` | 24:79 `5` | 24:38 `white_noise` | Sema/op.zig:199 `noise` |
| E0703 | 2 | `nested_event_control_rejected` | 21:41 `cross` | 21:39 `@` | Sema/control.zig:385 `eventWait` |
| E0703 |  | `nested_event_control_invalid` | 22:23 `final_step` | 22:21 `@` |  |
| E0704 | 2 | `digital_event_control_rejected` | 51:11 `posedge` | 51:9 `@` | Sema/control.zig:455 `eventExpr` |
| E0704 |  | `digital_event_control_rejected` | 52:11 `negedge` | 52:9 `@` |  |
| E0707 | 5 | `conditional_event_control_invalid` | 32:23 `initial_step` | 32:21 `@` | Sema/control.zig:386 `eventWait` |
| E0707 |  | `cross_in_repeat_rejected` | 24:18 `cross` | 24:16 `@` |  |
| E0803 | 1 | `bound_step_negative_rejected` | 22:17 `-` | 22:5 `$bound_step` | Sema/kernel.zig:167 `boundStep` |
| E0805 | 1 | `discontinuity_nonconstant_rejected` | 26:33 `?` | 26:5 `$discontinuity` | Sema/kernel.zig:191 `discontinuity` |
| E0813 | 4 | `ferror_into_real_rejected` | 35:26 `r` | 35:14 `$ferror` | Sema/string.zig:324 `write`; Sema/string.zig:325 `write` (+5) |
| E0813 |  | `fgets_into_real_rejected` | 33:21 `r` | 33:14 `$fgets` |  |
| E0813 |  | `reject_9_5_3_swrite_into_real` | 24:13 `r` | 24:5 `$swrite` |  |
| E0816 | 7 | `arandom_type_string_outside_paramset_rejected` | 31:21 `"instance"` | (no location) | Sema/dist.zig:94 `fold`; Sema/dist.zig:108 `fold` (+9) |
| E0816 |  | `dist_type_string_misspelled_rejected` | 30:35 `"local"` | (no location) |  |
| E0816 |  | `rdist_real_seed_rejected` | 35:28 `0.5` | (no location) |  |
| E0819 | 10 | `format_conversion_type_mismatch_rejected` | 36:32 `r` | 36:9 `$strobe` | Sema/format.zig:86 `operands`; Sema/format.zig:97 `operands` (+1) |
| E0819 |  | `format_conversion_type_mismatch_rejected` | 37:32 `s` | 37:9 `$strobe` |  |
| E0819 |  | `numeric_string_arithmetic_width_rejected` | 9:47 `+` | 9:5 `$sformat` |  |
| E0820 | 1 | `discontinuity_string_degree_rejected` | 44:20 `deg` | 44:5 `$discontinuity` | Sema/kernel.zig:196 `discontinuity`; Sema/kernel.zig:198 `discontinuity` (+1) |
| E0822 | 2 | `port_connected_of_an_internal_net_rejected` | 39:29 `q` | 39:13 `$port_connected` | Sema/syscall.zig:425 `portConnected` |
| E0822 |  | `port_connected_internal_net_rejected` | 13:33 `internal_net` | 13:17 `$port_connected` |  |
| E0891 | 1 | `limit_numeric_algorithm_rejected` | 22:25 `0.025` | 22:10 `$limit` | Sema/kernel.zig:67 `limit`; Sema/kernel.zig:89 `limit` |
| E0901 | 1 | `upward_reference_by_module_name_rejected` | 44:10 `b4_mname_mid` | 44:22 `.` | Sema/hier.zig:65 `resolve`; Sema/defparam.zig:195 `collect` (+3) |
| E0925 | 2 | `port_part_select_on_a_scalar_port_rejected` | 15:18 `.` | 15:22 `[` | Sema/portbind.zig:137 `bindChild`; Sema/portbind.zig:155 `bindChild` (+3) |

- Old-side oracle: `src/analog` reports through `self.err(tok, code, ...)` with
  `self.file.exprs.mainTok(e)` of the offending expression; the table's "old points at"
  column is its output on the fixture.
- Red first: `src/Sema/test.zig` (or `lower_test.zig`), one test per new `Part` member over
  `locate.part`: `absdelay(V(p, n), -2n)` with `.arg = 1` gives the `-`; a `0.0` literal
  argument gives the literal (the case `instToken` returns null for today); `@(cross(V(p),
  0.5))` with `.event` gives `cross`, with `.arg = 1` gives `0.5`; a nature body with
  `.item = 2`; `top.x = 1;` with `.first` gives `top`. Planted fault: `itemStart` off by
  one (`k + 1`): the argument tests fail.
- Commands: `test-sema`, `test-vams`, `test-comp`;
  `diff-comp -Dcomp-filter='negative_delay_rejected|noninteger_enable_rejected|format_conversion_type_mismatch|nature_string_rejected|assignment_hierarchical_invalid|nested_event_control|reject_vera_scratch|type_string_outside_paramset'`
  (one or two fixtures per rule), then the rebaseline. `diff-lower` and `diff-elab` compare
  codes, not places: they must not move.
- Traps: every file here is one lower-codes also edits (`control.zig`, `op.zig`,
  `syscall.zig`, `nature.zig`, `access.zig`): land after its cards for the same file (§3),
  and never change a message here (T2 does). `locate.zig` and `Zcu.zig` `Part` are also
  the digital plan's (its run-diagnostic sites): add members, change none.

### T2. Message words

- Clears: comp 109 (107 alone). Size M (61 strings). Depends on: lower-codes for the files
  it shares; nothing else.
- Root cause, VERIFIED on every row: the text after the catalogue title is the `fmt` of one
  `s.fail` call, and it was written anew. The old text is the specification: the row's
  first column is what the old side prints on the fixture, the second what the new side
  prints, the third the function that prints it.
- The edit: at each site make the message the old text. Five rows need more than a string:
  - E0512 (38 reports in 4 fixtures): `Sema/syscall.zig` `lower` and `Sema/expr.zig` print
    `` `{s}` is not lowered by Sema yet`` for a name that is simply unknown (`vpi_get`,
    `delay`): for a name that is no system function, no analog operator and no declared
    function, the message is `` `{s}` `` alone (the old `src/analog/math.zig` unknown-call
    report). Keep the "not lowered yet" words only where the construct is known and Sema
    lacks it.
  - E0361 (11): the parameter is named by its path from the root's children: `u.r`,
    `upper.gain` (old `src/analog/param.zig`: the instance prefix it carries). In
    `Sema/param.zig` `checkRange` the unit knows its instance: print
    `zcu.fmtPathBelowRoot(instance)` then `.` then the name when the unit is not the root.
  - E0130 (10): the literal's spelling and width: `` `{text}`: the analog backend cannot
    execute this {d}-bit four-state literal`` (an `x`/`z`/`?` digit) or `... this {d}-bit
    wide literal` (wider than 64 bits). `Sema/expr.zig` `bigInt`: the token's text is
    `vir`'s literal spelling, the width its size.
  - E0901, E0373, E0910 (hierarchy): the name as written (`u.gain`, not `$root.u.gain`);
    `` `a1.nosuch` names no net in the elaborated design`` when the path's prefix resolves
    and the last name is no net; `` `gb` is a generate block its scheme does not select
    (§6.6.2)`` (`Sema/hier.zig` `resolve` knows which step failed).
  - E0816, E0815, E0516, E0517, E0887, E0506 (argument names and counts): the old side
    names the argument (`k_stage`, `degree_of_freedom`, `time_tol`), prints `non-negative`
    (the new prints the enum tag `non_negative`: format the words, not `{t}`), and counts
    as `takes 2 arguments`, `takes at most 1 argument`, `takes 1 argument` (singular at 1;
    `takes N to N` only when the two bounds differ).

| code | n | old text (the spec) | new text today | new site (`fn`) |
|---|---|---|---|---|
| E0130 | 11 | `128'h8000000000000000`: the analog backend cannot execute this 128-bit wide literal | the analog backend cannot execute this four-state or wide literal | Sema/expr.zig:201 `bigInt` |
| E0130 |  | `4'b0x1z`: the analog backend cannot execute this 4-bit four-state literal | the analog backend cannot execute this four-state or wide literal |  |
| E0313 | 1 | `index` | `index` is a genvar: only an analog `for` assigns it | Sema/control.zig:153 `assignTo`; Sema/genfor.zig:47 `unroll` |
| E0314 | 5 | `\$vt` | `$vt` is not declared here | Sema/expr.zig:173 `inst` |
| E0315 | 3 | `p` | a net or branch is not a value; read it through an access function | Sema/expr.zig:255 `bindValue`; Sema/access.zig:172 `target` |
| E0315 |  | `I(p, p)` names one signal twice | `I` names one signal twice |  |
| E0321 | 3 | a string variable or parameter is not a number; §3.3 Table 3-3 gives it no arithmetic | a string is not a number; §3.3 Table 3-3 gives it no arithmetic | Sema/syscall.zig:536 `math`; Sema/expr.zig:308 `binary` |
| E0321 |  | §3.3 Table 3-3 compares a string only with a string or a string literal; the other operand is integer | a string is not a number; §3.3 Table 3-3 gives it no arithmetic |  |
| E0327 | 3 | a nonconstant replication multiplier shall be of integral type, got real | a nonconstant replication multiplier shall be of integral type | Sema/string.zig:552 `fail` |
| E0327 |  | a replication constant shall be non-negative, got -1 | a replication constant shall be non-negative |  |
| E0332 | 3 | `ch3_no_access` has no `access` | `ch3_no_access` has no `access`; or derive it from a base nature: `nature ch3_no_access : <parent>;` | Sema/nature.zig:269 `natures` |
| E0352 | 1 | `bus` is [3:0], so [5:2] is not a part of it | `o` is [3:0], so [5:2] is not a part of it | Sema/portbind.zig:277 `memberNodes`; Sema/portbind.zig:297 `memberNodes` (+4) |
| E0354 | 3 | assigning a string to integer | a string value assigned to a integer; only a string literal converts (§3.3) | Sema/control.zig:228 `notIntegral` |
| E0360 | 5 | `p` is an `inout` port of discipline `voltage`, which binds a potential nature only | `p` is an `inout` port of discipline `voltage`, which binds one nature only | Sema/net.zig:149 `signalFlowPorts` |
| E0360 |  | `p` is an `inout` port of discipline `current`, which binds a flow nature only | `p` is an `inout` port of discipline `current`, which binds one nature only |  |
| E0361 | 11 | `u.cnt` is 9, outside the declared range | `cnt` is 9, outside the declared range | Sema/param.zig:275 `checkRange`; Sema/param.zig:281 `checkRange` (+2) |
| E0361 |  | `below.val3` is -1, outside the declared range | `val3` is -1, outside the declared range |  |
| E0361 |  | `endpoint.val3` is 40, which the declared range excludes | `val3` is 40, which the declared range excludes |  |
| E0361 |  | `u.filename` is "", which the declared range excludes | `filename` is "", which the declared range excludes |  |
| E0373 | 2 | `child.alternate` is an alias; reference the original parameter `child.gain` | `$root.aliasparam_hierarchical_top.child.alternate` is an alias; reference the original parameter | Sema/hier.zig:60 `resolve`; lib/std/vams/AstGen/expr.zig:145 `reportAlias` |
| E0407 | 3 | port access function cannot be a contribution target | port access function cannot be a contribution target: a contribution to a port access | Sema/contrib.zig:64 `contribute` |
| E0409 | 3 | `V(g,drv.x)` | `(g,drv.x)` | Sema/contrib.zig:72 `contribute` |
| E0419 | 1 | genvar loop step is not a constant expression | genvar loop step is not a constant expression: the iteration of `index` | Sema/genfor.zig:53 `unroll`; Sema/genfor.zig:81 `unroll` (+1) |
| E0425 | 2 | `inp` is an `input` port of discipline `current` | `inp` is an `input` port of a signal-flow discipline | Sema/contrib.zig:69 `contribute` |
| E0427 | 1 | more than one `default` arm in a case statement: 2 `default` arms | more than one `default` arm in a case statement | Sema/case.zig:36 `lower` |
| E0430 | 2 | `scale` | `scale`: an analog function shall only be called from an analog block or from another analog function | Sema/discrete_check.zig:56 `inst` |
| E0431 | 1 | `digital_value` | `digital_value` is assigned in the discrete context | Sema/discrete_check.zig:174 `inst` |
| E0432 | 2 | `sampled` | `sampled` is also assigned in the discrete context | Sema/discrete_check.zig:205 `write` |
| E0436 | 1 | `dbl`, in the arguments of an analog event, which §7.3.5 puts in the continuous context | `dbl` | Sema/discrete_check.zig:325 `digitalCalls`; Sema/func.zig:44 `call` |
| E0482 | 3 | `w` is a net, and a blocking assignment (§8.5.3.3) updates a variable | `w` is a net, and a procedural assignment writes a variable | Sema/discrete_check.zig:256 `netWrite` |
| E0482 |  | `w` is a net, and a nonblocking assignment (§8.5.3.4) updates a variable | `w` is a net, and a procedural assignment writes a variable |  |
| E0482 |  | `w` is a net, and a procedural `assign` (§8.5.3.2) writes a variable | `w` is a net, and a procedural assignment writes a variable |  |
| E0484 | 2 | `smpl`, which the analog block assigns outside any event statement, in the event control of an always block | a probe, or a variable the analog block assigns outside any event statement, in the event control of an always block | Sema/discrete_check.zig:67 `inst` |
| E0484 |  | `V(...)` in the event control of an always block | a probe, or a variable the analog block assigns outside any event statement, in the event control of an always block |  |
| E0501 | 1 | `V` is not an access function of `p` | `V` | Sema/access.zig:154 `target`; Sema/access.zig:387 `portFlow` (+1) |
| E0506 | 3 | `hypot()` takes 2 | `hypot` takes 2 to 2, given 1 | Sema/syscall.zig:348 `arity`; Sema/kernel.zig:62 `limit` (+2) |
| E0506 |  | `transition()` takes at most 5 argument(s), got 6 (A.8.2) | `transition` takes 1 to 5, given 6 |  |
| E0510 | 3 | `recurse` | `recurse` calls itself | Sema/func.zig:41 `call`; Sema/func.zig:117 `checkRecursion` |
| E0512 | 38 | `delay` | `delay` is not lowered by Sema yet | Sema/syscall.zig:88 `lower`; Sema/syscall.zig:93 `lower` (+31) |
| E0516 | 4 | `transition()` argument `td` shall be non-negative, got -0.000000001 | `transition()` argument `td` shall be non_negative, got -0.000000001 | Sema/op.zig:467 `checkBounds` |
| E0517 | 2 | `cross()` time_tol shall be non-negative, got -0.000000001 | `cross()` tolerance shall be non-negative, got -0.000000001 | Sema/control.zig:178 `eventArgs`; Sema/control.zig:183 `eventArgs` (+13) |
| E0529 | 1 | vera_timepoint needs a constant value | vera_timepoint needs a constant value: the value reads a parameter | Sema/timepoint.zig:33 `enter`; Sema/timepoint.zig:34 `enter` |
| E0530 | 1 | the analog operator `idt` (§4.5) | an analog operator (§4.5) | Sema/timepoint.zig:47 `refuse` |
| E0811 | 3 | `"chgtol"` | `"chgtol"` is not a §9.15 simulation parameter VerA knows | Sema/syscall.zig:318 `unknownSimparam` |
| E0811 |  | `"working_directory"` is not a Table 9-28 string parameter | `"working_directory"` is not a §9.15 simulation parameter VerA knows |  |
| E0813 | 1 | $sscanf does not support the conversion `%D` | `$sscanf` does not support the conversion `%D`; §9.5.4.2's codes are %d %o %h %x %b %c %f %e %g %s %r %m | Sema/string.zig:324 `write`; Sema/string.zig:325 `write` (+5) |
| E0815 | 3 | `1LLL`: a control sub-string carries at most 2 extrapolation characters | a control sub-string carries at most 2 extrapolation characters | Sema/table.zig:163 `refuse`; Sema/table.zig:287 `fail` |
| E0815 |  | the arrays of a `$table_model` data source are columns of one table and must be the same length; got 4 and 3 | the arrays of a `$table_model` data source are columns of one table and must be the same length |  |
| E0815 |  | dependent selector 3 names no dependent column: the data source has 4 column(s) and 3 leading column(s) | the dependent selector names no dependent column |  |
| E0816 | 5 | `$rdist_erlang`'s `k_stage` shall be greater than zero, got 0 | `$rdist_erlang`'s parameter 1 shall be greater than zero, got 0 | Sema/dist.zig:94 `fold`; Sema/dist.zig:108 `fold` (+9) |
| E0816 |  | `$rdist_chi_square`'s `degree_of_freedom` shall be greater than zero, got -2 | `$rdist_chi_square`'s parameter 1 shall be greater than zero, got -2 |  |
| E0816 |  | `$rdist_t`'s fractional or out-of-range `degree_of_freedom` is unsupported; the reference count domain is 1..2147483647 | `$rdist_t`'s fractional or out-of-range count is unsupported; the reference count domain is 1..2147483647 |  |
| E0887 | 6 | `$fclose` takes 1 argument, got 2 | `$fclose` takes 1 to 1 arguments, got 2 | Sema/syscall.zig:349 `arity` |
| E0887 |  | `$fflush` takes at most 1 argument, got 2 | `$fflush` takes 0 to 1 arguments, got 2 |  |
| E0887 |  | `$fseek` takes 3 arguments, got 2 | `$fseek` takes 3 to 3 arguments, got 2 |  |
| E0901 | 4 | `a1.nosuch` names no net in the elaborated design | `top_hier_missing.a1.nosuch` names nothing in the elaborated design | Sema/hier.zig:65 `resolve`; Sema/defparam.zig:195 `collect` (+3) |
| E0901 |  | `gb` is a generate block its scheme does not select (§6.6.2) | `gb.k` names nothing in the elaborated design |  |
| E0901 |  | `u.gain` names nothing in the elaborated design | `$root.u.gain` names nothing in the elaborated design |  |
| E0907 | 1 | `u.g` is applied before its declaring instance is elaborated, and its value reads the cycle `w.y` → `w.x` → `w.y`, which no replacement ends (IEEE 1364-2005 12.8.1) | `u.g` is applied before its declaring instance is elaborated, and its value reads the cycle `y` → `x` → `y`, which no replacement ends (IEEE 1364-2005 12.8.1) | Sema/defparam.zig:67 `reportUnused`; Sema/defparam.zig:95 `applyDefparams` (+8) |
| E0910 | 1 | `device.local_value` | a variable read through a hierarchical name | Sema/expr.zig:228 `hierRead` |
| E0912 | 1 | this flow contribution multiplies by `$mfactor` | this flow contribution multiplies by `$mfactor`, which every flow contribution is already scaled by (§6.3.6) | Sema/contrib.zig:156 `checkMfactorDoubleScaling` |
| W0252 | 1 | b8_udp_mux primitive | `b8_udp_dff` primitive | Sema/walk.zig:545 `instance` |

- Old-side oracle: the old text, from `src/analog/*.zig` (grep the code in `src/analog` to
  read the format string and its arguments; the table's first column is its output).
- Red first: for each of the five mechanisms a test in `src/Sema/lower_test.zig` that
  compiles the fixture's own offending line and compares the whole message
  (`expectCode` checks the code only: add `expectMessage(body, code, text)` beside it).
  Planted fault: a changed word in any table row turns the fixture's diff-comp line back.
- Commands: `test-sema`; `diff-comp -Dcomp-filter='<the fixtures of the rows touched>'`;
  `diff-lower` (it compares codes and, for E-codes in `lower.xfail`, the message in the
  line's reason: a reworded message changes those reasons, so rebaseline `lower.xfail` in
  the same change and check no path was added).
- Traps: a message is also a `lower.xfail` reason text (see Commands). Do not touch
  `lib/std/vams/Diag/codes.zon` titles: they agree already (`diff-diag`).

### T3. Notes and helps under a report

- Clears: comp 57 (57 alone). Size S (21 strings, one mechanism that exists). Depends on:
  T2's file order (same sites).
- Root cause, VERIFIED on every row: the old report carries a `= note:` or `= help:` line
  under its message; the new site calls `s.fail`, which has neither. `Sema.failRule(.{ .note
  = ..., .help = ... }, code, file, src, fmt, args)` exists and `errors.zig` `bundle`
  renders both (`b.note`, `b.help`).
- The edit: at each site of the table, `s.fail(...)` becomes `s.failRule(.{ .note = "..." },
  ...)` or `.help`, with the old line's text after `= note: ` / `= help: `. Where the text
  has a name in it, format it into the arena first (`try std.fmt.allocPrint(s.arena, ...)`):
  E0501 (`` `q` is of discipline `voltage`, which binds no flow nature, so `q` has no flow
  to access``; and the help `` did you mean `SFV`? `` when the discipline has an access
  function of the other nature), E0514 (`` hoist `transition(...)` onto the spine and make
  only its USE conditional``, the operator's name), E0337 (`... declare one, e.g.
  `electrical p;` ``, the net's name), E0818 (`... This is a `module` ``, the design
  element's keyword). Two reports get a note only on one route: E0818 from
  `Sema/syscall.zig` `refuseIn` (the analog route; `Sema/digital/drivers.zig` stays).
  Also here, same file and fixtures: the second E0337. `no_discipline_rejected.va` and the
  two `default_discipline` fixtures have `I(p) <+ V(p)` on a net with no discipline; the old
  side reports both accesses, the new one stops after the first (`Sema/access.zig`
  `accessMatches`): report and continue lowering the right side, so the `V` is reached.

| code | n | old line (the spec) | new site (`fn`) |
|---|---|---|---|
| E0324 | 2 | = help: use `<<` and `>>` | Sema/expr.zig:362 `binary` |
| E0337 | 4 | = note: §3.6.2.4 treats a net with no discipline that is referenced in behavioral code as discrete; declare one, e.g. `electrical p;` | Sema/access.zig:425 `accessMatches` |
| E0362 | 6 | = note: §6.8: one identifier declares one item in a scope — the earlier declaration is unreachable | Sema/variable.zig:137 `checkRedeclared` |
| E0369 | 3 | = help: use `==`; for reals prefer `abs(a - b) < tol` | Sema/expr.zig:330 `binary` |
| E0369 |  | = help: use `==`; for reals prefer `abs(a - b) < tol` |  |
| E0401 | 2 | = help: only `@(<event>) disable <block>;` is legal | Sema/control.zig:364 `disable` |
| E0402 | 1 | = help: `disable` takes the label of an enclosing named block | Sema/control.zig:370 `disable`; Sema/control.zig:379 `disable` |
| E0415 | 1 | = note: a branch is defined either by accumulated `<+` or by one indirect assignment, never both | Sema/indirect.zig:45 `lower` |
| E0423 | 2 | = note: nothing is contributed to that branch, so §1.3.1 makes it a probe; contribute to it to make it a source, or read only one quantity | Sema/probe.zig:39 `checkProbes` |
| E0434 | 2 | = help: only `@(<event>) -> ev;` is legal | Sema/control.zig:356 `trigger` |
| E0501 | 10 | = note: `q` is of discipline `voltage`, which binds no flow nature, so `q` has no flow to access | Sema/access.zig:154 `target`; Sema/access.zig:387 `portFlow` (+1) |
| E0501 |  | = note: `p` is of discipline `current`, which binds no potential nature, so `p` has no potential to access |  |
| E0501 |  | = help: did you mean `V`? |  |
| E0514 | 14 | = help: hoist `transition(...)` onto the spine and make only its USE conditional | Sema/op.zig:251 `checkPlace` |
| E0514 |  | = help: hoist `transition(...)` onto the spine and make only its USE conditional |  |
| E0517 | 1 | = help: specify time_tol before expr_tol, or omit both tolerances | Sema/control.zig:178 `eventArgs`; Sema/control.zig:183 `eventArgs` (+13) |
| E0806 | 1 | = note: §9.2 Tables 9-19/9-20: "Supported in analog context of connectmodule: No"; call it from an `always` or `initial` block of the connect module | Sema/syscall.zig:454 `refuseIn`; Sema/syscall.zig:458 `refuseIn` |
| E0817 | 2 | = note: §9.16: with no third argument, an unresolvable probe "shall generate an error" | Sema/simprobe.zig:97 `lower` |
| E0818 | 11 | = note: §9.22: "Driver access functions can only be called from connect modules." This is a `module` | Sema/syscall.zig:460 `refuseIn`; Sema/digital/drivers.zig:41 `check` (+1) |
| E0891 | 1 | = help: scale the result, not the probe: `type * $limit(V(a,b), ...)`, or pass the polarity as the trailing sign argument | Sema/kernel.zig:67 `limit`; Sema/kernel.zig:89 `limit` |

- Old-side oracle: `src/analog` (`b.note(...)`, `b.help(...)` on the builder of the same
  code); the table's line is its output.
- Red first: `src/next/Compilation/test.zig`: the E0514 module (`if (c) x =
  transition(...)`) renders with the help line; planted fault: `.note` where the old has
  `.help` (the rendered line starts `= note:`: the fixture's line comes back).
- Commands: `test-sema`, `test-comp`;
  `diff-comp -Dcomp-filter='operator_in_case_rejected|driver_access|duplicate_identifier_rejected|signal_flow_flow_access_rejected|no_discipline_rejected|probe_branch_both_quantities'`.
- Traps: `failRule` asserts that `why` is not empty: a site that formats an optional help
  must call `fail` when it has none. The `help: run `vera --explain`` line is the
  renderer's; never write it at a site.

## 3. File-conflict order

Cards that edit one file serialize in the order given. `C<n>`/`LN<n>` with the word
"lower" are the lowering plans' cards (`lower-codes.md` §3, `lower-numbers.md` §4 give
their own order; this table only says where this plan's cards go relative to them).

| file | order |
|---|---|
| `src/codegen/zig/DeclGen.zig` | D1 (`genTables`: `deriv_reads`) -> D2 (`genTables`: the host tables) -> D7 (`Model`, `derive`, `checkRange`) -> C2 (`failCode`, two fields). drivers D1-D3 edit `genFile` and the display entries: separate functions, rebase |
| `src/codegen/zig/state.zig` | L11c (`l11c-timer-rearm`, in progress) -> D6 |
| `src/codegen/zig/ops/filter.zig`, `host.zig` | D4 (`ac_dyn_slots`) -> C2 (`genEval`'s `failCode`) |
| `src/codegen/zig/limit.zig` | C2 (`genSeed`: E0527) -> D5 if its candidate (2) holds |
| `src/Air/Device.zig` | D2 (`Node.abstol`, `nodesets`, `decl_meta`, `charge_sites.lte`), D7 (`aliases`), C2 (`timepoints`): three appended tables, any order, rebase; the lowering plans append theirs the same way |
| `tests/differential/comp.zig`, `comp/judge.zig` | Z1 -> Z3. drivers and digital touch neither |
| `src/Air/Float/verdict.zig` | Z2 only |
| `src/next/Compilation/air_passes.zig` | Z2 (`paramsOf`) -> Z3 (the count assert) -> C2 (E0531) |
| `src/next/Compilation/backend.zig` | C2 (the `.fail` arm); drivers D1 edits the `generate` call's options in the same function: drivers D1 -> C2 |
| `src/next/Compilation/errors.zig` | F1 (`bundle`: notices) and C2 (`airLoc`): separate functions |
| `src/Zcu.zig` (`Part`), `src/Sema/locate.zig` | T1 -> F1 part (c). Digital's run-diagnostic cards add members too: append only |
| `src/Sema.zig` | T1 (`failArg`), C1 (`limit_srcs`): appended, rebase |
| `src/Sema/limit.zig` | C1 only |
| `src/Sema/syscall.zig` | lower C1 -> C2 -> C3 -> C7 -> C8, then this plan's C3 (two lines), then T1 -> T2 -> T3 |
| `src/Sema/control.zig`, `expr.zig`, `access.zig`, `op.zig`, `param.zig`, `net.zig`, `portbind.zig`, `discrete.zig`, `string.zig`, `hier.zig`, `kernel.zig`, `indirect.zig`, `genfor.zig`, `discrete_check.zig` | every lower card of that file (their table) -> T1 -> T2 -> T3. T1 changes only the `src`/`part` argument of a `fail`, T2 only its format string, T3 only `fail` to `failRule`: a rebase conflict with a lower card is resolved by keeping the lower card's logic and re-applying the one-argument change |
| `src/Sema/nature.zig`, `attr.zig`, `timepoint.zig`, `dist.zig`, `format.zig`, `table.zig`, `variable.zig`, `probe.zig`, `simprobe.zig` | no lower card names them: T1 -> T2 -> T3 |
| `lib/std/vams/Ast.zig`, `Parse.zig`, `Parse/prim.zig`, `Parse/udp.zig`, `Parse/function.zig`, `Parse/design.zig`, `Ast/errors.zig` | F1; digital's parser cards and lower C3 (`AstGen`) touch other functions: rebase |
| `tests/differential/lower.zig` | lower-numbers' implementer first; then Z3 (the `lower/sides.zig` move, one mechanical commit), then C1/C3's three codes in `lowerCodes` |
| `tests/differential/comp.xfail`, `comp.rulings` | one rebaseline at a time, by the lead, after each merge; F1 adds two `comp.rulings` lines |

Parallel lanes (one worktree each, file-disjoint):

- Lane A, device text: D1 -> D2 -> D7 -> D4 -> D6 (after L11c). `src/codegen/zig` only.
- Lane B, the judge and the prover: Z1 -> Z2 -> Z3. `tests/differential/comp*`,
  `src/Air/Float/verdict.zig`, later `tests/differential/float.zig`.
- Lane C, the front end: F1 (a) and (b). `lib/std/vams` and `errors.zig`.
- Lane D, Sema reports: C1, C3, then T1 -> T2 -> T3 behind the lowering lanes.
- C2 crosses A and B (`DeclGen.zig`, `air_passes.zig`, `backend.zig`): after D7 and Z2.

Two cards that can always run side by side: **D1 with Z1** (codegen text against the
differential harness: no shared file, and they are the two first cards). Also Lane C with
any other lane. The pair to keep apart: **T1 and any lower-codes card of the same file**
(both rewrite `fail` calls).

Start order: D1 and Z1 at once; then D2, Z2, F1, C1; then the rest by lane.

## 4. Open questions, each with the recommended decision

1. **Z1 changes the old driver's command line (one flag).** diff-comp's rule is "both
   drivers get the harness's command line". Recommended: yes, add `--unknown-bound=` the new
   default to the old side only. It is the old compiler's own knob for the box the new one
   has by default (§11.9, settled); it removes nothing from the comparison; measured, it
   moves no old diagnostic but W0650 on any of 2771 analog fixtures and breaks none of the
   1493 that agree. The alternative (leave 175 lines listed for ever, or stop comparing
   W0650) is worse on both counts.
2. **Z2 will not reach byte equality on every culprit label.** The two IRs differ (SSA
   values against slots), and "the first value with no finite bit" depends on the order.
   Recommended: land Z2's two edits, count; for a unit whose label still differs, do not
   chase the old walk further and do not rule it by hand: extend Z3's certificate to it
   (a third kind of `float.certs` line, `<path> <unit> label`, checked by `diff-float`:
   the new culprit is a member of the unit's independent slice (`oracleSlice`) and is
   non-finite at the unit's witness point or unproven by the old side as well; then
   `dropCertified` drops the label lines of that unit's block on both sides, and nothing
   else of it). Decide after Z2's count: if under about ten units remain, fix them one by
   one instead.
3. **Z3 is the largest card here (a new gate step) for a lint about speed.** Recommended:
   keep it, as decided in research/airpasses.md Q1: the alternative to a certificate is a
   list that never empties (about 234 fixtures) or a comparison that looks away. Its cost is
   bounded: the interpreter, the falsifier and the independent slice exist
   (`tests/differential/air_passes/`).
4. **Stage of W0853, W0854 and W0852.** The old side raises them in codegen; C1 and C3
   raise them in Sema (the only stage that has the call's source and the reason).
   `tests/differential/stages.zig` keeps them at `.codegen` (it describes the old side's
   attribution) and `diff-lower` drops the three codes from its comparison. Recommended:
   accept; the text and place are byte-equal, which is what diff-comp holds.
5. **`ac_stim_quadrature` (`res[q] = 1.923132e-17` old, `6.123234e-17` new) and
   `pow_parameter_derivative` (`-0` old, `0` new)** are last-digit and sign-of-zero
   differences of kernels. Recommended: treat each as codegen.md §10 Q2/Q3 treated `abs`
   and `cosh`: the f128 reference decides; if it sides with the new value, a `comp.rulings`
   line citing IEEE 754, else a kernel fix with the draw added to `diff-kernels`.
6. **D8's fourteen mixed-signal lines have no verified cause.** Recommended: the lead runs
   the six `vera-next --run` commands of D8 once a build slot is free and hands each answer
   to the digital plan (its bridge cards) or back to D9; do not start an implementer on D8
   as written.
7. **The seven comp lines lower-codes' sidecar omits** (`attribute_block_item_and_function_port`,
   `desc_units_parameter_rows`, `named_block_locals`: C15; `function_return`,
   `clog2_nested_contexts`: C20; `discrete_bus_over31_rejected`, `reject_clog2_reg_width`:
   C18). Counted here under lower-codes because their `lower.xfail` lines are carded there.
   `desc_units_parameter_rows` will then show D2's `meta count` line. Recommended: no
   action; the rebaseline after C15/C18/C20 re-owns whatever stays.
