# Plan: drivers (L16 = TD1 `--display`, L17 = O1 `--emit-osdi`, the CLI delta, three PRs to `main`)

Planner: plan-drivers, tree `cand7` @ 60db6428, 2026-12-03. No build was run. Evidence is the
code, the two ready binaries on text emits (`--emit-zig`, `--lint`, usage errors), and
`git merge-tree` / `git apply --cached --check` against `origin/main` (d26fe7f1, equal to the
remote's `main` today).

Vocabulary used below: OLD is `vera` (`src/main.zig`, `src/cli`, `src/Compilation*`,
`src/codegen/device`, `src/zigbuild`); NEW is `vera-next` (`src/next`, `src/codegen/zig`,
`src/link`, `lib/std`). A `.record` device records §9.4 prints for its host (`say`), an `.emit`
device performs them itself (`display`), a `.drop` device has neither.

## 0. One screen

- **`--display=` is parsed and never read on NEW** (VERIFIED: `vera-next --emit-zig
  --display=record|emit|drop fstrobe.va` writes the same 5,292 bytes three times; OLD writes
  86,753 / 121,184 / 85,030). The NEW testbench is therefore always a `.record` device whose
  records the runner prints. Everything only an `.emit` device does is missing: real §9.5 file
  I/O, `$finish`/`$stop`/`$fatal` ending the run, `$monitor`, the `t=`/`p=` stamp of
  `$warning`/`$info`, strings in prints, the E0601-E0609 run-time reports. That is **72
  comp.xfail lines**, most of them labelled `rw-lower` by the judge's owner heuristic. The
  runner side is already there (`lib/std/sim/bench/step.zig` `sayPoint` calls
  `D.display`/`D.displayPass`, `run.zig` calls `contract.fileIo`, the bench root exports
  `veraDiag`), and so are the kernels (`lib/std/kernels/file.zig`, `str.zig` `ZMon`). Only
  `src/codegen/zig` and the driver are missing. Cards D1, D2, D3.
- **`--emit-osdi` is driver glue, not a backend**: `vera-next --emit-so --dyn
  <tree>/lib/osdi_dyn.zig` already builds (`tools/bench/dv0.py`, `diff-link`), `src/link/File.zig`
  already has `Kind.osdi` and `cache_dir`, and `src/next/main.zig` `contractTree` already points
  `--dyn` at the tree's `osdi_dyn.zig`. Missing: the dispatch, E1099/W1098, the copy to
  `-o`/`<module>.osdi`, the `.v` path. Card O1. "30/30" is the 30 `*! expect` lines of the 3
  decks in `tests/osdi` (diode 8, resistor 10, mixed 12). #136's deck needs the sky130 PDK,
  which is on this machine (`~/.ciel/sky130A`, open_pdks 8afc834, the issue's version) and in
  no pinned shell.
- **`--emit-verilog` exits 126 on NEW and no plan names it.** A switch blocker found here.
  Card V1.
- **Five more flags are parsed and dropped**: `--jac-f32`, `--jac-f32-host` (D1),
  `--zig-backend=`, `--discipline-resolution=` (B1; the Sema half of the last is the lowering
  lane's), `--negative-timing` (N1: the run time already honours a check's delays, only the
  §15.5.1 solve in Sema is missing).
- **The three PRs**: DB1's patch applies to `origin/main` as it is; `eea0677d` applies once
  its new-side file is left out; `d557c6c8` needs two one-line hand fixes (CHANGELOG position,
  one doc-comment line of `lib/contract.zig`). Card PR.

| Card | Title | comp.xfail lines | Size | Depends on |
|---|---|---:|---|---|
| D1 | `display` reaches codegen: W0850, `.drop`, `//! display record`, `--jac-f32` | 1 | M | - |
| D2 | the `.emit` device prints: `display`/`displayPass`, simctl, `$monitor`, E06xx | 24 | L | D1 |
| D3 | the `.emit` device does §9.5 file I/O | 47 | L | D2 |
| O1 | `--emit-osdi` (`.va` and `.v`), the ngspice decks, #136's deck | 0 (F2) | M | - |
| V1 | `--emit-verilog` over Air | 0 (switch) | L | - |
| N1 | `--negative-timing`: §15.5.1's delayed signals in the digital lowering | 0 (switch) | M | - |
| B1 | dropped flags and three driver differences | 0 | S | D1 (shared files) |
| PR | three pull requests to `main` | 0 | S | lead files 2 issues |

D3 holds the wrong numbers (`got=0 want=1 ok=0`) and the most lines, but its statements run
inside the display body D2 adds, and D2 needs D1's option, so the order is D1, D2, D3.

## 1. Coverage

Computed by the script in appendix A (it reads `tests/differential/comp.xfail` and each
fixture's source; `bash drivers_tsv.sh <worktree> | sort -u`). Output: `research/plan/drivers.tsv` (list, path, task), **72 lines, each path once,
all in list `comp`**. No line of `lower`, `digital_exe`, `digital_device`, `sim` or `rtlil`
has a driver root cause; the other 1,320 comp.xfail lines are other categories'. Nothing in
the 72 is left without a card.

| Root cause | Rule that selects the line | Lines | Card | Spot check |
|---|---|---:|---|---|
| W0850 is never reported | old line is `warning[W0850]` | 1 | D1 | `say_device_records.va`: OLD `--emit-zig` prints 3 W0850 on `fstrobe.va`, NEW prints 0 |
| run-time §4.3.2/§4.2.4 report | old `error[E060x]`, new `Illegal instruction` / `thread panic` | 5 | D2 | `src/codegen/bench.zig` `writeRunner` declares no `vera_kernels`, so `K.math.options.report_domain` is false and `zModZero` is `@trap()` |
| `$finish`/`$stop` do not end the run | old line starts `$finish:` / `$stop:`; or `finish_in_analog_initial_skips_simulation.va` | 4 | D2 | `grep -c finish src/codegen/zig/*.zig` finds no task |
| `$fatal`/`$error` do not set the exit status | `exit status old 1 or 2, new 0`, source has `$fatal`/`$error`, not a `_rejected` fixture | 7 | D2 | NEW `--emit-zig fatal_finish_number_2_exit_status.va` latches `vera_status__`; nothing in `lib/std/sim/bench` reads it; OLD emits `_ = zHalt(2)` |
| no `t=`/`p=` stamp after `WARNING:`/`INFO:` | both lines start with the severity word | 5 | D2 | OLD emit text: `std.debug.print("INFO: ", .{}); zWhen(sim.t, 1);` |
| analog `$monitor` never reports | `verilog-a` fixture with `$monitor`, transcript differs | 1 | D2 | `say.zig` `records`: `$monitor` is no site |
| print rendered by the record path | `display_formats.va`, `function_string_output_starts_empty.va` (by name) | 2 | D2 | OLD `--display=record` and NEW write the same 7 `say_sites` formats for `display_formats.va`, so OLD's own `.emit` text differs from OLD's `.record` text |
| §9.5 calls answer zero | source has a §9.5 task and the transcript's first difference is a value (`ok=0`, `got=`, `res[`), or "the runs wrote 1 and 0 files" | 47 | D3 | `calls.zig` `fileZero`; `fstrobe.va`: OLD emit has `zFOpen(zFCtx(&inst.zf__.t), "ch09_041_fstrobe.log", "a", false)` |

HYPOTHESIS per line, VERIFIED per class: no `--run` could be executed here (it spawns `zig`),
so a line's membership is its reason text plus its source. The command that settles each card's
set is its filtered `diff-comp` below; a line that stays red after its card is re-owned by the
rebaseline, not kept here. Three lines are the least certain: `r_format_in_the_digital_context.va`
and `file_descriptor_shared_across_contexts.va` (a digital process shares the instance's table
through `contract.fileIo`, `lib/std/sim/bench/mixed.zig`), and `long_record_is_not_truncated.va`.

Lines D2 may also clear that are NOT counted (the difference is past the first one, or the
record renderer and the emit renderer disagree on a value no rule above names): expect clean
XPASSes in the comp rebaseline after D2 and D3; accept them with the usual `comm -13` check.

## 2. Cards

### D1. `display` reaches codegen: W0850, `.drop`, `//! display record`, `--jac-f32`

- **Clears:** comp 1 (`verilog-a/ch09_system_tasks/say_device_records.va`). **Size:** M.
  **Depends on:** nothing. Unblocks D2, D3.
- **Root cause (VERIFIED):** `src/next/cli/args.zig` `config` copies `cli.display`,
  `cli.jac_f32`, `cli.jac_f32_host` into `Config`; nothing reads them
  (`grep -rn 'jac_f32\|\.display\b' src/next src/Sema src/codegen/zig` hits only `Config.zig`
  and `cli/`). `src/next/Compilation/backend.zig` `codegen` calls
  `codegen_mod.generate(..., .{})`. `bench.Spec.harness.display_record` (`//! display record`,
  `src/codegen/bench/parse.zig`) is parsed and never read. No W0850 exists on NEW
  (`grep -rn W0850 src/Sema src/next src/codegen/zig` hits comments only).
- **Old-side oracle:** `src/Compilation/analyze.zig` `warnDroppedDisplays` (the W0850 rule and
  its three texts); `src/Compilation.zig` `compile` (`if (spec.harness.display_record)
  settings.display = .record`); `src/codegen/device/codegen/unknowns.zig` (the `jac_f32` /
  `jac_f32_host` text, after `vera_version`); `src/codegen/device/codegen/dispatch.zig`
  `emitDisplay` ("Not emitted under `display == .drop`").
- **Edit:**
  1. `src/codegen.zig` `Options` becomes
     ```zig
     pub const Options = struct {
         strict: bool = false,
         /// §9.4 what becomes of the display tasks (`Config.display`).
         display: Display = .record,
         /// `--jac-f32` / `--jac-f32-host`: the two permission declarations.
         jac_f32: bool = false,
         jac_f32_host: bool = false,
     };
     /// §9.4's modes: `say` records, nothing, or the device prints (`display`).
     pub const Display = enum(u8) { record, drop, emit };
     ```
     `src/codegen/zig.zig` `generate` copies the four into `DeclGen.Options` (same fields, same
     defaults; `DeclGen.Options.display` is `codegen.Display`).
  2. `src/codegen/zig/DeclGen.zig` `genFile`: `if (dg.options.display == .drop) dg.say_sites = &.{}`
     in place of `say.plan(dg)` (then `say.genBody` and `say.genEntries` already write nothing).
     Until D2 lands, `.emit` takes the `.record` path here: one `switch` on the mode with an
     `.emit, .record =>` prong, so D2's edit is one prong. After the `vera_version` line of
     `header`, when `jac_f32 or jac_f32_host`, write OLD's text verbatim (the four `///` lines and
     `pub const jac_f32 = true;`), and when `jac_f32_host` the three lines ending
     `pub const jac_f32_host = true;` (copy from `unknowns.zig`).
  3. `src/codegen/zig/say.zig`: `records` becomes `pub fn records(tag: SysFn.Tag) bool`.
  4. `src/next/Compilation/backend.zig`:
     - new private `fn displayMode(comp: *const Compilation) Compilation.Config.Display`:
       `.record` when `comp.bench` is set and `spec.harness.display_record`, else `comp.config.display`.
     - `codegen`: pass `.{ .display = @enumFromInt(@intFromEnum(displayMode(comp))), .jac_f32 = c.jac_f32, .jac_f32_host = c.jac_f32_host }`
       (or make `Config.Display` an alias of `codegen.Display`; `Config.zig` may not import
       `codegen` if that inverts `module_specs`, in which case keep the cast).
     - new private `fn warnDropped(comp: *Compilation) !void`, called from `semaAnalog` right
       after `checkTop` succeeds (OLD reports from `analyze`, so `--lint` gets it too):
       ```zig
       const mode = displayMode(comp);
       if (mode == .emit) return;
       const an = &comp.analysis.?;
       const ip = &comp.zcu.intern_pool;
       for (an.device.displays.items(.name), an.device.displays.items(.call)) |n, call| {
           const name = ip.stringToSlice(n);
           const tag = SysFn.Tag.fromName(name) orelse continue;
           if (tag == .@"$fatal" or tag == .@"$error") continue;      // §9.7.3: the status channel
           if (mode == .record and codegen_mod.zig.say.records(tag)) continue;
           const loc = <the call's location, exactly as `testbench` builds W0750's from `an.srcs`>;
           const fam = SysFn.get(tag).family;
           if (fam == .file_out or fam == .file_func)
               try comp.wip.add(.lower, .W0850, loc, "`{s}` — a device has no host file table, so §9.5.1's zero descriptor is the answer", .{name})
           else if (mode == .record)
               try comp.wip.add(.lower, .W0850, loc, "`{s}` — a device's `say` records the printing tasks, not this one", .{name})
           else
               try comp.wip.add(.lower, .W0850, loc, "`{s}`", .{name});
       }
       ```
       Export `say` from `src/codegen/zig.zig` (`pub const say = @import("zig/say.zig");`) for
       `records`. Factor the W0750 location lines of `testbench` into
       `fn instLoc(comp, i: Air.Inst.Index) vams.Diag.Loc` and use it at both sites.
- **Red first:** a test in `src/next/Compilation/test.zig`, "§9.4 W0850 names each task the
  requested device drops, and no other": the four sources and nine expectations of OLD's test
  of that name (`src/Compilation.zig`, the `strobe`/`monitor`/`severity`/`file` sources;
  counts `.drop`: 1 strobe, 0 "records"; `.record`: 0 strobe, 1 monitor "records the printing
  tasks"; `.emit`: 0 and 0; `$error` 0 in every mode; `$fopen` 1 in `.record` and `.drop` with
  "zero descriptor", 0 in `.emit`). Oracle: OLD's own table, copied, not recomputed. It is red
  today (0 everywhere). Second test: `.drop` text has no `say_sites`, `.record` has it,
  `--jac-f32-host` text has both declarations. Planted fault that must turn it red: skip the
  `mode == .record and records(tag)` line (the strobe count becomes 1).
- **Byte check without a build (run it, it is a text emit):**
  `vera --emit-zig --no-std-defs -I tests/conformance/tests/include -I <dir> <dir>/fstrobe.va 2>old.err >/dev/null`
  and the same with `vera-next`; `grep -A7 W0850` of both must be equal. HYPOTHESIS: the
  location `an.srcs[call]` gives is the task-name token OLD underlines (`$fopen` at 12:10,
  `^^^^^^`). If the column or the caret width differs, the fix is in the location (use the
  `call_sys` token's span), never in the test.
- **Commands:** `tools/build-slot.sh <wt> test-comp > log 2>&1; echo $?`, `test-codegen`,
  `test-vera-next`; `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='say_device_records|ch09_system_tasks/f'`
  (list `comp` loses `say_device_records.va`; the `f*` fixtures run `--run`, mode `.emit`, so
  no W0850 may appear there); `tools/build-slot.sh <wt> diff-codegen -Dcodegen-filter='ch09_system_tasks'`
  (0 failures, rows identical: `.record` text may not move).
- **Traps:** `.record` device text must stay byte-identical (diff-codegen compares it; `dv0.py`
  checksums). `.drop` keeps the operators only a print reads (they stay alive through
  `Liveness.effect`); OLD's lowering drops them (`displays_dropped`). The numbers a host sees
  are the same, the state count may not be; see Q4. `backend.zig` is also edited by O1, V1, B1:
  serialize on it. `--run`/`--emit-exe` set `cli.display = .emit` in `args.zig` `takeSwitch`:
  do not change that, D2 depends on it.

### D2. The `.emit` device prints

- **Clears:** comp 24 (task `D2` in `drivers.tsv`). **Size:** L. **Depends on:** D1.
- **Root cause (VERIFIED):** `src/codegen/zig` has one way to run a display task, a `say`
  record of numbers (`say.zig` `record`). `calls.zig` `genCall`: family `.display, .simctl`
  records or does nothing; nothing spells `$finish`, `$stop`, `$monitor`, a string operand, the
  `zWhen` stamp. `Function.zig` `imod_fn` always traps. `src/codegen/bench.zig` `writeRunner`
  declares no `vera_kernels`, so `lib/std/kernels/math.zig` `zDomain` is empty in a testbench.
- **Old-side oracle (what each task writes; read these, then mirror them):**
  `src/codegen/device/cg_display.zig` `emitDisplayTask` (print, severity word, `$fatal`),
  `emitSimCtl` (`$finish`, `$stop`), `buildArgs`; `src/codegen/device/codegen/call_gate.zig`
  `gateOpen` (the per-pass gate); `cg_file_io.zig` `emitMonitorArm`, `emitMonitorLatch`,
  `monitorValues`, `monitorKey`; `dispatch.zig` `emitDisplay` and `finish_pass_txt`;
  `render_op.zig` `imodFn`. By example, `vera --emit-zig --display=emit` on
  `ch09_system_tasks/{severity_tasks,finish_terminates,display_monitor,fatal_finish_number_2_exit_status}.va`
  shows every shape (the `*__display__tasks` function).
- **Design:** one new file `src/codegen/zig/emit.zig`; the display body is the `say` body
  (`Function{ .phase = .say }` over `mainBody`, under `dg.say_live`), with each task performed
  instead of recorded. No new phase: `f.phase == .say and f.dg.options.display == .emit`.
  Shapes, per call. `P` is OLD's pass gate (`call_gate.zig` `gateOpen`), written only when
  `dg.passes`: `pass != .accepted` for `$debug`, `$fdebug`, `$fatal` (§9.7.3: `$fatal` does not
  wait for acceptance); `pass == .all or (pass == .iteration and sim.iteration == 1)` for one
  of those or a §9.5 call inside `analog initial` (§5.2.1); `pass != .iteration` for every
  other task; no gate at all on a §9.5 reader (`$fgets`, `$fscanf`, `$feof`, ...):
  | Task | Statement written |
  |---|---|
  | `$display`/`$strobe`/`$write`/`$debug` (+ `b/o/h`) | `if (zFinish == 0 and P) std.debug.print("{s}", .{ <text> });` |
  | `$warning`, `$info` | `if (...) { std.debug.print("WARNING: ", .{}); K.str.zWhen(sim.t, 1); std.debug.print("{s}", .{ <" " ++ text> }); }` (`INFO: ` likewise) |
  | `$error` | as `$warning` with `ERROR: `; in `analog initial` see `status.zig`, unchanged |
  | `$fatal(n, ...)` | `{ std.debug.print("FATAL: ", .{}); K.str.zWhen(sim.t, <n, default 1>); std.debug.print("{s}", .{ <" " ++ text> }); K.str.zHalt(<max(n, 1)>); }` (exit status floored at 1) |
  | `$finish(n)` | `if (zFinish == 0) { std.debug.print("$finish: ", .{}); K.str.zWhen(sim.t, <n, default 1>); std.debug.print(" ({s})\n", .{"<module>"}); zFinish = 1; }` |
  | `$stop(n)` | the same with `$stop: ` and `zFinish = 2` |
  | `$monitor` | `if (K.str.zMonitor(&inst.zm__[k], &[_]u64{ <each watched value's bits> }, <text>)) \|zt\| std.debug.print("{s}", .{zt});` and, where the statement stands, `_ = K.str.zMonitorArm(&inst.zm__[k]);` |
  The stamp is OLD's `cg_display.zig` `emitWhen`: a severity task or simulation control
  inside `analog initial` writes `"<WORD>: initialization"` in place of `"<WORD>: "` +
  `zWhen` (§9.7.1/§9.7.3), and `zWhen`'s level is the task's `finish_number` clamped to 0..2.
  `<text>` is the §9.4.1 argument list through the `$swrite` translation that already exists:
  split `strings.zig` `formatLiteral` into
  ```zig
  /// Writes a block expression of type `[]u8`: `args` formatted by §9.4.1's
  /// rules into call site `site`'s row of `cap` bytes, `tail` appended to the format.
  pub fn formatInto(f: *Function, site: u32, cap: u64, args: []const Ref, tail: []const u8) Error!void
  ```
  (`formatLiteral` becomes `K.str.zStringStore(` + `formatInto(f, i, try capOf(f.dg, i), args, "")` + `)`;
  a non-constant first argument takes `formatRt`'s walk the same way). `tail` is `"\n"` for
  every task but `$write`. `cap` for a display site is OLD's `cg_display.siteCap`:
  `@max(fmt.len + Σ textMax(op), Device.str_row)`, `textMax` as `cg_format.zig`
  `PrintArg.textMax` (a number's widest text, a string operand's `capOf`, never below the
  field width). The row is `K.str.zSRow(site, 0, cap)`, thread-local already.
- **Edit:**
  0. `src/Air/Device.zig` `Display` gains `analog_initial: bool = false` (cold, one byte:
     the row was made inside `analog initial`); `src/Sema/syscall.zig` sets it from
     `b.analog_initial` at its four `displays.append` sites (`fileRow` takes the block).
     Nothing reads it but `emit.plan`. This is the lowering lanes' file: a first, separate
     commit; `diff-lower` unfiltered must show no row moved.
  1. `lib/std/kernels/str.zig`: add `pub fn zWhen(t: f64, level: u8) void` (OLD's text:
     `if (comptime @hasDecl(@import("root"), "veraDiag")) return @import("root").veraDiag(t, level); std.debug.print("t={d}", .{t});`)
     and `pub fn zHalt(code: u8) noreturn { std.process.exit(code); }`. Unit test: `zWhen`
     with no root hook prints `t=0`.
  2. `src/codegen/zig/emit.zig` (new): `pub fn plan(dg: *DeclGen) Error!void` (roots =
     every `device.displays` call; `dg.say_live` built as `say.plan` builds it; `dg.passes` =
     any row is `$debug`, `$fdebug`, `$fatal`, `$finish` or `$stop` (OLD's `cg_say.zig`
     `planPasses`: the two controls need the gate so the tasks after them do not run);
     `dg.init_calls` = the rows with `analog_initial` set;
     `dg.monitors` = the `$monitor`/`$fmonitor` calls, index = `zm__` slot);
     `pub fn task(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag, args: []const Ref) Error!void`
     (the table above); `pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer, b: say.Body) Error!void`:
     ```zig
     var zFinish: u8 = 0;   // file scope, OLD's: 1 `$finish`, 2 `$stop`, set during a pass
     pub fn display(comptime S: type, x: *const [n_u]S.V, model: *const Model, inst: InstancePtr, sim: contract.SimState) void { displayPass(S, x, model, inst, sim, .all); }
     pub fn displayPass(comptime S: type, x_in: *const [n_u]S.V, model: *const Model, inst: InstancePtr, sim: contract.SimState, comptime pass: contract.SayPass) void { <body>; zFinishPass(S, x_in, model, inst, sim); }
     fn zFinishPass(...) void   // OLD's `finish_pass_txt`, `zHalt` spelled `K.str.zHalt`
     ```
     Without `dg.passes` write `display` alone with the body in it (OLD's second form):
     `lib/std/sim/bench/step.zig` `sayPoint` treats a device without `displayPass` differently
     (no `.iteration` passes), and that must stay as OLD's.
  3. `DeclGen.zig`: fields `passes: bool = false`, `monitors: []const Air.Inst.Index = &.{}`;
     `genFile`'s D1 switch gets `.emit => { try emit.plan(dg); say_text = try say.genBody(dg); }`
     and later `try emit.genEntries(dg, w, say_text)` in place of `say.genEntries`.
  4. `calls.zig` `genCall`, prong `.display, .simctl`: before the `say.record` line,
     `if (f.phase == .say and f.dg.options.display == .emit) return emit.task(f, inst, tag, args);`.
  5. `state.zig` `genInstanceFields`: when `dg.monitors.len != 0`, the field
     `zm__: [N]K.str.ZMon = @splat(.{}),` (with `dg.layTerm(.instance, ...)`).
  6. `Function.zig`: `imod_fn` becomes a function of the mode; under `.emit` the zero arm is
     `std.debug.print("error[E0601]: LRM 4.2.4: integer modulus divisor is zero\n", .{}); std.process.exit(1);`
     (OLD's `imodFn`, verbatim).
  7. `src/codegen/bench.zig`: `Facts` gains `report_domain: bool = false`; `writeRunner` writes
     `pub const vera_kernels: @import("std_kernels").Options = .{ .report_domain = <b> };`
     into the root. `backend.zig` `testbench` sets it to `displayMode(comp) == .emit`.
  8. `build/devices.zig`: a twin of the host loop for the hosts whose text has
     `//! display emit`, their devices written by `next --emit-zig --display=emit`, the device
     module importing `contract` and `std_kernels` (`byName(g.mods, "std_kernels")`); step
     `test-emit-next`. `tests/host/fmonitor_host.zig` is D2's (it needs `$fmonitor` to a file:
     it goes green with D3); for D2 alone add `tests/host/emit_print_host.zig`: one device with
     `$strobe`, `$warning`, `$monitor`, driven through `D.display` with fd 2 redirected to a
     temp file by `std.posix.dup2`, the text compared with a string written by hand from §9.4.1
     (`$monitor` reports only when its value changed) and §9.7.3 (the severity word).
- **Red first:** `emit_print_host` does not compile today (`D.display` is missing). The five
  E06xx fixtures and `stop_terminates.va` are red in `comp.xfail`. Planted faults that must
  turn it red after: drop the `zFinish == 0` gate (the task after `$finish` prints); arm the
  monitor at every pass (a second report with no change).
- **Commands:** `test-std_kernels`, `test-codegen`, `test-emit-next`;
  `diff-comp -Dcomp-filter='ch09_system_tasks|final_step_on_finish|modulo_|runtime_ln|function_string_output|exhaustive/severity|combined/file_display'`
  (the 24 lines go, none appears); `diff-codegen -Dcodegen-filter='ch09_system_tasks'` (0
  failures, `.record` unchanged); then the gate with `diff-comp -Dcomp-rebaseline=true`.
- **Traps:** `zFinish` is a file-scope `var`: an `.emit` device is a process's only printer
  (OLD's rule); a `.record` device must not get it. `$fatal`/`$error` keep `status.zig`'s
  latch in `core` in every mode (hosts read it); `.emit` adds the print and the halt in the
  display body only. A print's operands that read a branch flow are lowered at the end of the
  analog blocks by Sema (`syscall.zig` `finishDisplays`): order in the body is Sema's, do not
  reorder. `Liveness` phase `.say` drops an operator's `td`: unchanged. The display body may
  not write `Instance` state except `zm__` (and D3's latches). `strings.zig` is shared with D3.
  A host that is not the testbench gets the E06xx reports only if its root declares
  `vera_kernels` (OLD's `.emit` device carried them itself): CHANGELOG line, see Q5.

### D3. The `.emit` device does §9.5 file I/O

- **Clears:** comp 47 (task `D3`). **Size:** L. **Depends on:** D2.
- **Root cause (VERIFIED):** `calls.zig`: family `.file_out` is dropped in `genCall`, family
  `.file_func` is `fileZero`; `strings.zig` `scanItem` answers zero for a file scan;
  `Liveness.zig` `operands` (`.file_out, .file_func => return`) keeps no operand of a file
  call alive. Sema already lowers every §9.5 call into a `call` recorded in
  `device.displays`, in order with the prints (`src/Sema/syscall.zig` `fileRow`, `task`;
  `src/Sema/string.zig` `read`: a reader is an integer `call` of what it reads, each
  destination assigned `scan$item(call, k)` / `scan$str(call, k)`).
- **Old-side oracle:** `src/codegen/device/cg_file_io.zig` `emitFileCall` (every callee),
  `src/codegen/device/codegen/call_gate.zig` `emitFileCallDropped` (what the other units read),
  `instance.zig` `emitFileFields`. By example: `vera --emit-zig --display=emit` on
  `ch09_system_tasks/{fgets,fscanf,fstrobe}.va`.
- **Design (OLD's, on `K.file`):** the display body performs the call and latches its integer
  result in the instance; every other body reads the latch. `ctx` below is
  `K.file.zFCtx(&inst.zf__.t)`; `i` is the call's instruction index.
  | Call | In the display body | In `core`, `noise`, `updateState` |
  |---|---|---|
  | `$fopen(path[, type])` | `K.file.zFKeep(&inst.zf_res__i, K.file.zFOpen(ctx, <path>, <type or "">, <mcd: no type argument>))` | `M.zInstI(S, inst, "zf_res__i")` (the reader held integers already use: each point of a batch reads its own instance) |
  | `$fclose`, `$fflush` | `_ = K.file.zFClose(ctx, <fd>)` / `zFFlush(<fd>)` | nothing |
  | `$fdisplay`/`$fwrite`/`$fstrobe`/`$fdebug` (+ `b/o/h`) | `_ = K.file.zFPut(ctx, <fd>, <D2's formatInto text over the arguments after fd>)`, under D2's pass gate | nothing |
  | `$fmonitor` | D2's `zMonitor` shape with `K.file.zFPut(ctx, fd, zt)` as the sink | nothing |
  | `$fgets(str, fd)` | `zFKeep(&inst.zf_res__i, K.file.zFLatch(ctx, &inst.zf__.line__i, K.file.zFGets(ctx, <fd>), <fd>))` | the latch, as above; `scan$str(call, 0)` is `K.file.zFLineAt(inst.zf__.line__i, <the latch>)` |
  | `$fscanf(fd, fmt, ...)` | `zFKeep(&inst.zf_res__i, K.file.zFLatch(ctx, &inst.zf__.line__i, zk: while (true) { const zw = K.file.zFWindow(ctx, fd); const zr = K.str.zScan(zw, fmt, -1); if (K.file.zFMore(ctx, fd, zr.used)) continue; break :zk K.file.zFTake(ctx, fd, zr.n, @intCast(zr.used)); }, fd))` | the count is the latch; item k is `K.str.zScanI/R/S(K.file.zFLineAt(inst.zf__.line__i, <the latch>), fmt, k)` |
  | `$feof`, `$ftell`, `$fseek`, `$rewind`, `$fgetc`, `$ungetc`, `$ferror(fd[, str])` | `zFKeep(&inst.zf_res__i, K.file.zFEof/zFTell/zFSeek/zFGetc/zFUngetc/zFError(ctx, ...))`; `$ferror`'s string is `K.file.zFErrorStr(...)` | the latch |
  Confirm each kernel's argument order against `lib/std/kernels/file.zig`'s Contents list
  (it is the list above) and against OLD's `emitFileCall` prong of the same callee; the scan
  kernel names are `lib/std/kernels/str.zig`'s (`zScanNul*` are `$sscanf`'s, the file scan
  uses the plain ones OLD names).
- **Edit:**
  1. `src/codegen/zig/files.zig` (new): `pub fn plan(dg: *DeclGen) Error!void` (`dg.file_calls`:
     every `device.displays` call of family `.file_out`/`.file_func`, in order, with
     `has_line: bool` for the readers); `pub fn genInstanceFields(dg, w)`:
     `zf__: struct { t: K.file.ZfTable = .{}, line__<i>: []const u8 = "", ... } = .{},` and one
     `zf_res__<i>: i64 = 0,` per call with a value; `pub fn genEntries(dg, w)`:
     ```zig
     pub fn fileIo(inst: *Instance) contract.FileIo {
         return .{ .ctx = &inst.zf__.t, .open = K.file.zFOpen, .close = K.file.zFClose, .put = K.file.zFPut, .getc = K.file.zFGetc, .ungetc = K.file.zFUngetc, .tell = K.file.zFTell, .seek = K.file.zFSeek, .eof = K.file.zFEof, .err = K.file.zFError, .new_analysis = K.file.zFNewAnalysis };
     }
     pub fn deinitInstance(inst: *Instance) void { K.file.zFFreeAll(&inst.zf__.t); }
     ```
     `pub fn call(f: *Function, inst, tag, args) Error!void` (column 2) and
     `pub fn latched(f: *Function, inst) Error!void` (column 3). All of it only when
     `dg.options.display == .emit and dg.file_calls.len != 0`.
  2. `calls.zig`: `genCall` prong `.file_out` and `gen`'s `.file_func` line: under `.emit`,
     `if (f.phase == .say) files.call(...) else files.latched(...)`; else today's lines.
     `strings.zig` `scanItem`: the same two-way choice for a file scan's items.
  3. `Liveness.zig` `operands`: `.file_out, .file_func => if (phase == .say) o.rest = args else return`
     (the display body reads the operands; `core` reads the latch). The roots of D2's
     `emit.plan` already include these calls. A `.record` or `.drop` device builds no `.say`
     liveness over file calls with these roots, so its text does not move.
  4. `state.zig` `genInstanceFields` calls `files.genInstanceFields`; `DeclGen.genFile` calls
     `files.plan` after `emit.plan` and `files.genEntries` after `emit.genEntries`.
- **Red first:** `test-emit-next` over `tests/host/fileio_threads_host.zig` and
  `tests/host/fmonitor_host.zig` (both `//! display emit`, oracles written by hand in their
  headers: each instance's file holds exactly its own lines; fd 3 is the first descriptor of
  each instance's table): neither compiles against a NEW device today (`D.display`,
  `D.deinitInstance`, `contract.fileIo(D, ...)`). The 47 lines are red in `comp.xfail`. Planted
  faults: make the table a file-scope `var` instead of an `Instance` field (instance b writes
  into a's file: `fileio_threads_host` red); read `inst.zf_res__i` in the display body instead
  of the call's own value (`fgets.va`: the count is the previous point's).
- **Commands:** `test-codegen`, `test-emit-next`;
  `diff-comp -Dcomp-filter='ch09_system_tasks|timer_effectful_file_leaf|combined/file_'`
  (the 47 go; with D2's 24 gone already nothing of `drivers.tsv` is left);
  `diff-codegen -Dcodegen-filter='ch09_system_tasks'` (0 failures); gate with the comp rebaseline.
- **HYPOTHESIS:** `fmonitor_host.zig`'s last test evaluates two instances as one batch
  (`batch_insts = .{ &a.inst, &b.inst }`) and needs each point to read its own instance's
  latch. `M.zInstI` does that when the family has `instLane`; whether a NEW device evaluates
  under that host's `Batch` family at all (it declares no `batch_inst`, `batch_ok`:
  `research/plan/switch.md` §2.1, P13) is settled by building `test-emit-next`. If that one
  test needs P13's declarations, D3 is done when the other tests of the two hosts pass and the
  batch test is named in P13's card as its red-first; it is never deleted or skipped.
- **Traps:** rejected iterations must leave no file effect (`rejected_iterations_leave_no_file_side_effects.va`):
  every call but `$fdebug` sits under `pass != .iteration`. `$fopen("...", "w")` in a second
  analysis appends (`zFNewAnalysis`, §9.5.1.1): the runner calls it, the device does not. The
  latch fields make `Instance` larger only in an `.emit` device: K6's `@sizeOf` assertion must
  count them through `dg.lay`/`layTerm`. `Instance` copies share the table's rows
  (`lib/contract/validate_shape.zig` knows `zf__` by name: keep the name). W0850 is silent in
  `.emit` (D1) and that is now true.

### O1. `--emit-osdi` (`.va` and `.v`), the ngspice decks, #136's deck

- **Clears:** no list line (no differential step passes `--emit-osdi`). F2: 30/30
  `*! expect` lines; the switch (P11 of `research/plan/switch.md` cannot remove the last
  `notBuilt` sites before this). **Size:** M. **Depends on:** nothing for the `.va` half
  (18 of the 30 expectations); the `.v` half (`mixed.sp`, 12) lands after plan-digital's
  DG-C/DG-D (L15b), which change the `.v` device's layout on both pipelines (`Instance` gains
  `bufs: [2][cap]u8`, `lens`, `cur` and becomes O(design), never a stack local; `State`
  becomes `{ work, acc, say: [4096]u8, say_len }`; `std_sim.Device`'s `Spec` gains `cap`).
  `lib/osdi_dyn/eval.zig`'s `inst.inst = .{}` stays valid there (plan-digital, 2026-12-03).
- **Root cause (VERIFIED):** `src/next/Compilation/backend.zig` `analogBackend` maps `.osdi`
  to `.{ .codegen = .osdi }` and `codegen` answers `notBuilt(comp, b, "the OSDI backend
  (--emit-osdi)")` (exit 126; run: `vera-next --emit-osdi module_without_parameters.va`);
  `digitalDevice` answers `notBuilt(... "the digital device backend (a .v --emit-osdi)")`.
  Everything below it exists: `main.zig` `contractTree` writes the tree and sets
  `cli.dyn_path` to `<tree>/lib/osdi_dyn.zig`; `link.File.Kind.osdi` builds the cold pieces
  self-hosted (`File.zig` near "Whether piece `p` builds self-hosted in an `.osdi` flush");
  `File.cache_dir` is the finished-library cache.
- **Old-side oracle:** `src/Compilation/osdi.zig` `check` (E1099, W1098 and their texts),
  `src/Compilation/library.zig` `build` (default work directory, copy, messages),
  `src/cli/digital.zig` `buildLibrary` (the `.v` path), `src/cli/analog.zig` `run`
  (`artifact_cache = globalCache(arena, env, "vera-osdi")`), `build/devices.zig`'s four
  `--emit-osdi` rows.
- **Edit:**
  1. `src/next/Compilation.zig`: delete `osdi` from `Backend`. `backend.zig` `analogBackend`:
     `.zig, .check, .so, .osdi => .{ .codegen = .zig }`; `codegen`: drop the `.osdi` prong and
     `digitalDevice`'s `notBuilt` line; everywhere a `.so` target continues to the link
     (`codegen`, `digitalDevice`, `link`'s `.check` prong) write `c.target == .so or c.target == .osdi`.
  2. `codegen` (analog), before `generate`, when `c.target == .osdi`:
     ```zig
     if (an.device.kernel.reject_step != null)
         try comp.wip.add(.codegen, .E1099, .none, "`$vera_reject_step` asks the host to reject a step, and an OSDI 0.4 library has no slot to carry the request", .{});
     if (comp.wip.failed()) return null;
     ```
     and after it, `var facts: codegen_mod.Facts = .{};` passed as `Options.facts = &facts`;
     `if (c.target == .osdi and facts.shared_noise) try comp.wip.add(.codegen, .W1098, .none, "two noise rows share one generator (§4.6.4.6), and OSDI 0.4 has no slot for their correlation: this library's noise analysis treats them as independent sources", .{}); if (comp.wip.failed()) return null;`
  3. `src/codegen.zig`: `pub const Facts = struct { shared_noise: bool = false };` and
     `Options.facts: ?*Facts = null` (caller-owned, filled on `.ok`). `src/codegen/zig.zig`
     `generate` after `genFile`: `if (options.facts) |x| x.shared_noise = noise.sharesGenerator(dg.noise_rows);`
     `src/codegen/zig/noise.zig`: `pub fn sharesGenerator(rows: []const Row) bool` (two rows
     with one `gen`; `ac_stim` never reaches `noise_rows`). VERIFIED shape:
     `noise_anticorrelated_coefficient.va` writes `.source = 0` in two `noise_gens` rows.
  4. `link`, prong `.so`:
     ```zig
     const osdi = c.target == .osdi;
     const wd = c.work_dir orelse if (osdi) ".zig-cache/vera-tb" else return refuse(comp, 2, "error: --emit-so needs --work-dir DIR\n");
     const dyn = c.dyn orelse return refuse(comp, 2, "error: --emit-so needs --dyn PATH\n");
     const f: link_mod.File = .{ .kind = if (osdi) .osdi else .so, ..., .cache_dir = if (osdi and comp.lowered == null) c.artifact_cache else null };
     ...
     .ok => |p| if (osdi) {
         const dest = c.out_path orelse try a.print("{s}.osdi", .{top});
         Io.Dir.cwd().copyFile(p, Io.Dir.cwd(), dest, comp.io, .{}) catch |e| {
             try comp.outputs.err.print(a, "error: cannot write `{s}`: {t}\n", .{ dest, e });
             comp.outputs.status = 1;
             return null;
         };
         try comp.outputs.out.print(a, "{s}\n", .{dest});
     } else try comp.outputs.out.print(a, "{s}\n", .{p}),
     ```
  5. `src/next/Compilation/Config.zig`: `artifact_cache: ?[]const u8 = null` ("a directory of
     finished `.osdi` libraries shared by every work directory"). `src/next/cli/global_cache.zig`:
     a copy of `src/cli/global_cache.zig` (33 lines, its test with it; the old file goes at C4).
     `main.zig` `drive`, after `args.config`: `var env = try init.environ.createMap(arena);`
     and `if (cli.emit_osdi) config.artifact_cache = try globalCache(arena, &env, "vera-osdi");`
     (`config` becomes `var`).
  6. `build/devices.zig`: run the four `--emit-osdi` rows over `next` as well as `exe` (the
     loop takes the compile step as a parameter). Expected, as OLD: `vera_reject_step_retry.va`
     exit 1 `error[E1099]`; `noise_anticorrelated_coefficient.va` 0 `warning[W1098]`;
     `v_seconds.v` 0 `warning[W1155]`; `module_without_parameters.va` 0.
  7. `tests/osdi/timer136.va` and `tests/osdi/pdk/timer136.sp`: #136's `t.va` and `d.sp`
     verbatim (`.lib "{pdk}/sky130A/libs.tech/ngspice/sky130.lib.spice" tt`), with
     `*! expect last 1e-8 1e-3`; `tools/external_analog.py` gains `--pdk-root DIR`: with it,
     `tests/osdi/pdk/*.sp` join the run (`{pdk}` replaced, the issue's `.spiceinit` written
     into the run directory); without it they are not in the list and the summary line says
     `pdk decks: not requested`. See Q1.
- **Red first:** the four NEW rows of step 6 fail today (exit 126). Planted faults: skip the
  E1099 line (row 1 exits 0); leave `kind = .so` (HYPOTHESIS: the build still passes, so this
  plant proves nothing; the plant that counts is "copy to `dest` removed": row 4's
  `device.osdi` output file is missing and the step fails).
- **Commands:** `test-comp`, `test-link`, `test-vera-next`;
  `tools/build-slot.sh <wt> test > log 2>&1; echo $?` (the rows are in `test`); then, in
  `tools/build-slot.sh <wt> vera-next` (installs `zig-out/bin/vera-next`), and with no corpus
  step running (the script builds 4 libraries through `zig`):
  `nix develop .#external -c python3 tools/external_analog.py --vera zig-out/bin/vera-next --out zig-out/osdi-next > osdi.log 2>&1; echo $?`
  (30 PASS, `fail.txt` empty), then the same with `--pdk-root ~/.ciel` added (`osdi-pdk.log`).
  #136's deck is red-first on the tree before `d557c6c8`/`235e0757` (`Timestep too small` at
  1.245 ns): run it once there with `--vera` pointing at a `vera` built from `8955ce56`.
- **HYPOTHESES, each with its one command:** (a) a `.v` device links under `lib/osdi_dyn.zig`
  with `std_sim` (`deviceModules` + `dyn`): `vera-next --emit-osdi --work-dir w tests/osdi/mixed.v -o m.osdi; echo $?`;
  if it fails to compile, the failure names the `osdi_dyn` declaration that reads something
  `std_sim.Device` lacks, and that is plan-digital's device, not this card. (b) the `.va`
  decks reach 1e-12 on NEW: the deck run above; a miss on `resistor/r` or a range refusal is
  `research/plan/switch.md` P13a (`checkRange`, `u_abstol` are not declared by NEW devices,
  and `lib/osdi_dyn/setup.zig` reads `checkRange`).
- **Traps:** `$vera_reject_step` is not written by `src/codegen/zig` at all
  (`Device.kernel.reject_step` is read nowhere there; `updateState` returns `.ok`); E1099 reads
  Sema's table, so this card is right either way, but the task is nobody's card yet (comp
  `vera_reject_step_retry.va`, `held_sformat_string_survives_rejected_step.va`): tell the lead.
  `backend.zig` is shared with D1, V1, B1. `resolve` already makes `-o` name the `.osdi`
  (`cli.emit_zig = false`): `writeText` must not run for `.osdi`.

### V1. `--emit-verilog` over Air

- **Clears:** no list line. Switch blocker: NEW exits 126 ("the behavioural Verilog backend
  (--emit-verilog)"), `--digital-pins`, `--power-pins`, `--vdd=` are parsed and unread; OLD's
  backend reads `Mir` and `Lowered`, which C4 deletes. **Size:** L. **Depends on:** nothing.
- **Old-side oracle:** `src/codegen/verilog/` (1,390 lines: `root.zig` the spine and its
  header, which is the specification; `ports.zig`, `drive.zig`, `sample.zig`, `Interp.zig`,
  `settle.zig`, `write.zig`, `refusal.zig`), `src/Compilation/verilog.zig` `emit` (the
  `--digital-pins` file-or-list rule, status 2 for an unreadable pin file, status 1 and
  `error: {s}: --emit-verilog: {f}` for a refusal, `cannot write`). Byte oracle: OLD's own
  output. Independent oracles that stay after the switch: `build/external.zig`'s pinned lines
  and `test-external` (verilator, iverilog on `tests/beh_verilog/tb_*.v`).
- **Design:** the algorithm does not change; only where it reads the model. New directory
  `src/codegen/behavioural/` (root `src/codegen/behavioural.zig`, exported from
  `src/codegen.zig` as `pub const behavioural`), renamed to `verilog/` at C5.
  - `refusal.zig`, `settle.zig`, `write.zig`: copied; they read only `Samples`, `Drive`, pins
    and names. `ports.zig`: copied but for `readAttrs`.
  - `Air.Device` gains one cold table, filled by `src/Sema/attr.zig` `check` for the two
    names `--emit-verilog` reads and nothing else:
    ```zig
    /// §2.9 `vera_pin` and `vera_delay` on a net or port declaration, in source order.
    decl_attrs: []const DeclAttr = &.{},
    pub const DeclAttr = struct { decl: String, name: String, value: InternPool.Index }; // `.none`: does not fold
    ```
    `readAttrs` walks it with OLD's two refusals (`bad_vera_pin`, `bad_vera_delay`, payload the
    declared name).
  - `drive.zig` `scan`: `lw.nodes` -> `device.nodes` (`.name`, `.kind == .net`), `lw.num_ports`
    -> `device.num_ports`, `lw.contributions` -> `device.contributions` (`.kind`, `.access`,
    `.hi`, `.lo`), `Lowered.ground` -> `Node.Index.ground`. `staticRetention(mir, c.wrote_val)`
    becomes: the `wrote` slot has no `assign` in the body -> false; every `assign` to it is the
    constant 1 and not under a `cond_br` -> true; else null.
  - `sample.zig` + `Interp.zig` -> one file over `Air.interp.run`
    (`src/Air/interp.zig`: `Inputs.probes` = the node potentials of the mask, `Inputs.observe`
    = an `Observer` that keeps each contribution's last `resist`, `react` and `wrote` `assign`
    and each `ChargeSite.slot`, `Inputs.calls` = a `Calls` that answers `transition`/`absdelay`
    with its first argument and records the `td` argument per call, `$temperature`/`$vt` as
    OLD's `Interp`, and `error.Unsupported` for the rest -> refusal `not_static` naming the
    callee). The row's `delay_s` is the largest recorded `td` among the calls that ran in that
    run and reach the contribution's slots (reachability once, statically, over the `assign`
    operands). `root.zig` `plan`: `lw.held_vars` -> `device.held`, `lw.vectors` -> a port whose
    `Node.name` has an index, `mir.name` -> `device.name`.
- **Driver edit:** `Config.zig`: `verilog: ?Verilog = null`, `Verilog = struct { digital_pins: ?[]const u8 = null, power_pins: bool = false, vdd: f64 = 1.8 }`;
  `args.zig` `config` fills it when `cli.emit_verilog`; `backend.zig` `codegen` prong
  `.verilog` calls `fn behavioural(comp) !?Job` = `src/Compilation/verilog.zig` `emit` moved
  (same messages and statuses, output through `writeText`'s rule: `-o` else stdout).
  `checkTop`'s `--expect-module` line must not run for `.verilog` (OLD returns before it; B1).
- **Red first:** a step `diff-behavioural` in `build/rewrite_comp.zig`: for each
  `tests/beh_verilog/*.va` with the arguments `build/external.zig` gives it, and for every
  `.va` under `tests/conformance/tests` with no arguments, run `vera --emit-verilog` and
  `vera-next --emit-verilog` and compare exit status, stdout and stderr byte for byte (text
  emits, no `zig`; one worker pool, as `diff-comp`'s `fixture`/`judge`; known differences in
  `tests/differential/behavioural.xfail`, expected empty). Red today: every fixture (126).
  Planted fault: swap rise and fall in `write.zig`'s copy (`strongarm` differs). Then
  `nix develop .#external -c zig build test-external` with `exe` replaced by `next` in
  `build/external.zig`'s `--emit-verilog` rows (verilator and iverilog run the testbenches).
- **Commands:** `test-codegen`, `test-sema` (the attribute table), `test-comp`;
  `tools/build-slot.sh <wt> diff-behavioural` (a corpus step: one heavy slot);
  `diff-lower` and `diff-codegen` unfiltered once (the new `Device` field must not move a row).
- **HYPOTHESES:** (a) the delay rule above equals OLD's per-value `Val.d` on the corpus: settled
  by `diff-behavioural` (a differing `vera_rise_*`/`vera_fall_*` line names it); if a fixture
  selects between a delayed and an undelayed value at run time, carry `d` beside each value in
  the observer instead (per `assign`, the max over the operands' `d`). (b) a contribution's `ddt` reaches the interpreter as its `react` slot and `ChargeSite.slot`
  (Sema's §5.6.1.2 split), never as a `call`; a `ddt` or `idt` elsewhere mints an `.op_state`
  unknown, which `drive.scan` refuses as `not_a_net`, OLD's refusal. If `diff-behavioural`
  shows a `ddt` call reaching `Calls`, answer it 0 and read the charge from the slot.
- **Traps:** `src/Air/Device.zig` and `src/Sema/attr.zig` are the lowering lanes' files: land
  the one field and its filler as a first, separate commit. The Device text dumps of
  `diff-lower` print `Device` tables: `decl_attrs` is not printed unless added to that dump;
  do not add it. Nothing here may import `ir` or `vera` (the old modules).

### N1. `--negative-timing`: §15.5.1's delayed signals in the digital lowering

- **Clears:** no list line (no differential step passes the flag; the suite's fixture is the
  conditional `verilog/15_timing_checks/negative_timing_enabled.v.in`, which no tool
  configuration runs). Switch blocker: the option is in `--help` and NEW reads a negative
  limit as 0 with it on, a wrong answer with no crash. **Size:** M. **Depends on:** nothing.
  plan-digital has no card on `tchk.zig` (2026-12-03), so the whole of it is here.
- **Root cause (VERIFIED):** `src/Sema/digital/tchk.zig` `check`, arm `.setuphold, .recrem`:
  `@max(try limitTicks(...), 0)` for both limits, whatever the option; `Program.Check.delay`
  is written `{ 0, 0 }` and nothing else writes it. `sema.digital.Options` has no
  `negative_timing`; `src/next/Compilation/backend.zig` `semaDigital` does not pass
  `comp.config.negative_timing`. The run time is already there: `lib/std/sim/tchk.zig`
  (`const delay = p.checks[i].delay[k]; if (delay != 0) ... s.enqueue(.{ .tchk_event = ... }, delay, false)`,
  then the delivered event is judged), the same shape as OLD's `changed`/`delivered`.
- **Old-side oracle:** `lib/sim/digital/tchk_build.zig` `signedLimit` (with the option the
  signed limit is kept; without it `@max(v, 0)`) and `solveNegative` (the whole rule, 120
  lines: per instance scope with a negative `$setuphold`/`$recrem` limit, one delay per signal,
  Bellman-Ford over `dR - dD >= -S + eps` and `dD - dR >= -H + eps` with `eps = 1` tick, in
  `i128`; when it does not settle, "changing the smallest negative limit value to 0" and W1162,
  then once more with `eps = 0`; adjusted limits `S + dR - dD`, `H - dR + dD`; E1148 when a
  delay or limit leaves `u64`). The explicit delayed nets (arguments 8 and 9) stay zero-delay
  copies on OLD too (its `ponytail:` note), so `delayed` in NEW's `tchk.zig` does not change.
- **Edit:**
  1. `src/Sema/digital.zig` `Options`: `negative_timing: bool = false` ("IEEE 1364-2005
     §15.8's option: `$setuphold`/`$recrem` keep a negative limit"). `Lowered` gains
     `tchk_relaxed: []const u32 = &.{}` (indices into `checks`/`check_sites`: each check whose
     most negative limit the solve set to 0, in the order it did).
  2. `src/Sema/digital/tchk.zig` `check`, arm `.setuphold, .recrem`: with the option, store
     the signed ticks (`@bitCast(@as(i64, v))`, OLD's encoding, turned into a `u64` limit by
     `finish`); without it, today's `@max(v, 0)`.
  3. `tchk.zig` `finish`, first thing when `l.options.negative_timing`: new private
     `fn solveNegative(l: *Lower) Error!void`, OLD's function over `l.checks.items`
     (`Program.Check` has the same `kind`, `scope`, `ev[k].{slot, lo, width}`, `lim`, `delay`
     fields OLD's `Tchk` rows have). Keep: the `i128` arithmetic, the loop bounds
     (`round <= sigs.len`, `tries = 2 * rows.len + 2`), the two assertions after settling, the
     closing assertion that every window check's limits are non-negative. E1148's text is
     OLD's `too_far`; raise it through `l.why_code = .E1148` and `l.rejectFmt` at the check's
     site, as `limitTicks` does. W1162: append the check's index to `l.tchk_relaxed`.
  4. `backend.zig` `semaDigital`: pass `.negative_timing = comp.config.negative_timing`; after
     `lower` returns, for each `i` of `lowered.tchk_relaxed` add W1162 at `check_sites[i]`
     (relocated as `runSites` does) with OLD's text: "the limits of the timing checks on this
     instance's signals cannot all be met by delayed signals; the most negative one is set to
     0 (IEEE 1364-2005 §15.5.1)". The mixed path (`semaAnalog`) passes the option too.
  5. Delete B1 d's interim refusal in `args.zig`; `tchk.zig`'s header comment loses "the
     negative timing option off".
- **Red first** (oracles derived by hand, none recomputes the solve):
  - `src/Sema/digital_test.zig` (or the run-level twin in `lib/std/sim/test.zig`, whichever
    runs a source through `lower` and `std_sim.exe.run`): OLD's test "§15.5.3: with negative
    timing on, a shared delayed reference detects a violation late" (`lib/sim/digital/tchk.zig`),
    source and both expectations copied: option on `101 0 0\n140 0 1\n`, off
    `101 0 1\n140 0 1\n`. Its header derives them: `$setuphold(posedge clk, d, -2, 5, na)`
    needs clk's delayed signal 2 ticks (1 more for the margin) after d's, so the second check
    sees e's change at 99 against clk's edge at 100 only at the delayed edge. Red today: the
    "on" case prints the "off" text.
  - the suite's `negative_timing_enabled.v.in` with `negative_timing_enabled.expected.txt.in`
    (`before=0,0` / `after=1,0`): a `build/devices.zig` row over `next`: `--run
    --negative-timing` on a copy made by the build (`b.addWriteFiles` of the `.v.in` as `.v`),
    `expectStdOutEqual` the `.expected.txt.in` bytes. HYPOTHESIS: OLD prints exactly those two
    lines for it (run the same row over `exe` first; if OLD differs, the fixture's `.in`
    status is the reason and only the copied unit test gates).
  - an infeasible pair in one scope (`$setuphold(posedge clk, d, -5, 2, n)`: S + H < 0):
    W1162 once, and the run equals the same design with the -5 written as 0.
  - planted faults: `eps = 0` from the start (the "on" case prints a violation on the
    reference edge); skip the adjusted limits (the 140 line differs).
- **Commands:** `test-sema`, `test-std_sim`, `test-vera-next`; `tools/build-slot.sh <wt> test`;
  `diff-digital-exe -Dcomp-filter='15_timing_checks'` and `diff-comp -Dcomp-filter='15_timing_checks'`
  (no list changes: without the flag every row is as before).
- **Traps:** without the option nothing may move: the limit clamp and `delay = { 0, 0 }` are
  what `diff-digital-exe`, `diff-sim` and `diff-digital-device` compare today. `Program.Check`
  is serialized into the `--emit-exe` root (`codegen.digital_next.writeExe`): `delay` is
  already a field of it, so the layout does not change. `src/Sema/digital/tchk.zig` and
  `src/Sema/digital.zig` are plan-digital's lanes' files for other cards: this card touches
  `Options`, one arm of `check`, and `finish`'s first lines.

### B1. Dropped flags and three driver differences (one batch: `backend.zig`, `main.zig`, `args.zig`)

- **Clears:** no list line. **Size:** S. **Depends on:** D1 (same files); after O1 and V1 if
  they are in flight.

| # | Difference (VERIFIED) | OLD | Edit on NEW |
|---|---|---|---|
| a | `--zig-backend=llvm\|native` is parsed (`Options.zig_backend`) and never read; the warning is gone | `src/main.zig` `drive`: `backend = cli.zig_backend orelse Backend.auto(opt, arch)`; prints `warning: --zig-backend=native does not optimise; the {t} artifact is unoptimised\n` when a testbench or library is built self-hosted above Debug, before `resolve` | `Config.zig`: `zig_backend: ?link.Backend = null` (the type `link.File.backend` takes); `args.config` maps `.llvm`/`.self_hosted`; every `link_mod.File` literal in `backend.zig` (`link`, `digitalExe`, `testbench`) gets `.backend = c.zig_backend`; `main.zig` `drive` prints OLD's warning at OLD's place (`(cli.exe_flag != null or cli.emit_so) and backend == .self_hosted and opt != .debug`, `backend` = the flag or `link.Backend.auto`) |
| b | `--expect-module=NAME` fails a `--lint` (exit 1); OLD checks it only before codegen (run: `vera --expect-module=zz rs.va` 0, `vera-next` 1) | `src/Compilation.zig` `compile`: `if (req.lints()) return;` and the `--emit-verilog` return both precede the check | `backend.zig` `checkTop`: `if (c.expect_module) \|want\| if (c.target != .lint and c.target != .verilog and ...)` |
| c | `--discipline-resolution=detail` and `//! discipline-resolution detail` are parsed and never read | `src/Compilation.zig` `compile` (`spec.harness.discipline_resolution`), `src/Compilation/analyze.zig` (`.discipline_resolution = settings.discipline_resolution`), `src/elab/segment.zig` (`ctx.discipline_resolution`) | driver half only: `frontend.zig` `semaTop` passes `comp.config.discipline_resolution`, or `.detail` when `comp.bench` has it, into the options it builds for Sema (`sema.Sema.Config`, where it already passes `overrides`): new field `discipline_resolution: enum { basic, detail } = .basic`. The Annex F.2.2 rule itself is the lowering lane's (6 fixtures: 6 `lower.xfail` `tables row` lines and 6 comp lines, see §5 Q2) |
| d | `--negative-timing` is parsed and never read | - | card N1; until N1 lands, `args.zig` `takeSwitch` prong `.negative_timing` refuses as `.two_state` does: ``error: `--negative-timing`: IEEE 1364-2005 §15.5.1's delayed signals are not built yet; without them a negative limit would be read as 0\n``, exit 2 (see §5 Q3). N1 deletes the refusal |
| e | usage text still says "1364-2005 under -Dlanguage=verilog" | `-Dlanguage=verilog` builds a 1364-only `vera` | none here: `research/switchover.md` Q3 drops the option at C2; the line goes with it |
| f | a mixed testbench whose last `//! time` is at or past 2^64 ticks of the finest precision is built, and the runner then prints `FAIL <title>: the digital half did not run: BadTimeline` and exits 1 (`lib/std/sim/mixed.zig` `checkTimeline`, `lib/std/sim/bench/mixed.zig` `runMixed`; plan-digital, VERIFIED in the code) | `src/Compilation/testbench.zig` `build`: refused before the build, exit 2 | `backend.zig` `testbench`, inside `if (an.mixed)` after `low` is bound: `const tick = std_sim.time.secondsAt(1, low.program.finest); const last = spec.bench.times_s[spec.bench.times_s.len - 1]; if (!(last / tick < 0x1p64)) return refuse(comp, 2, try a.print("error: {s}: `//!` directive: the last time, {e} s, is at or past 2^64 ticks of the design's finest time precision, {e} s\n", .{ c.paths[0], last, tick }));` (`writeRunner` asserts `times_s.len != 0`) |

- **Red first:** `src/next/cli/args.zig` test "the old driver's command lines settle to their
  targets" gains rows: `--zig-backend=native --emit-so` gives `cfg.zig_backend == .self_hosted`;
  a `main`-level test (the `TestArgv` shape) that `--zig-backend=native --optimize=ReleaseFast
  --emit-so` prints OLD's warning. For b: a row in `build/devices.zig` over `next`:
  `--expect-module=zz <module_without_parameters.va>` exits 0 with empty stderr, and
  `--emit-zig --expect-module=zz` exits 1. For c: a `test.zig` case that the `//!` directive
  reaches `sema` (a bench spec with `discipline-resolution detail` gives Sema's option
  `.detail`): the plumbing only; the behaviour's tests are the lowering lane's. For c and d's
  interim refusals: two rows in `args.zig`'s test "`--state=2` and `--two-state` are refused"
  (`--negative-timing` and `--discipline-resolution=detail`: exit 2 and the exact line;
  `--discipline-resolution=basic` parses clean). For f: a new fixture
  `tests/host/mixed_time_past_ticks.va` (a module with one `initial` block, so the design is
  mixed, an analog block, `` `timescale 1fs/1fs ``, and `//! time 0, 2e4`: 2e4 s is 2e19
  ticks of 1 fs, above 2^64 = 1.8447e19, the arithmetic written in its header) and a
  `build/devices.zig` row over `exe` and over `next`: `--run`, exit 2, stderr matches
  "is at or past 2^64 ticks". Green on `exe` today, red on `next` (it builds, then exits 1).
- **Commands:** `test-vera-next`, `test-comp`, `tools/build-slot.sh <wt> check`.
- **Traps:** c adds a field to `sema`'s options: agree its name with plan-lower-numbers
  before editing, so that card reads the same field. E0437 (more than 64 explicit D2A terms)
  is NOT ported here: the new mixed runner numbers no explicit D2A term yet
  (`lib/std/sim/bench/mixed.zig`: "no §8.5.3.6 explicit D2A terms yet"), so nothing can pass
  64; the refusal belongs to whoever writes that runner half, before its `@intCast` to
  `watchEvent`'s `u6` (plan-digital has raised it to the lead).

### PR. Three pull requests to `main`

- **Size:** S each. **Depends on:** the lead filing two issues (DB1, zZiEval); #136 exists.
  Method for each: `git worktree add -b <branch> <dir> origin/main` outside this worktree,
  apply, `nix develop -c zig build check` and `test` through the slots, push, open the PR
  (required checks `test`, `cross`, `conformance`, `external`, `nix`). Never `git add -A`.

| PR | What applies (VERIFIED against `origin/main` d26fe7f1) | Files | CHANGELOG line (under `## Unreleased`) |
|---|---|---|---|
| DB1 | `git am research/patches/vera-digital-bridge.patch`: `git apply --cached --check` on an index read from `origin/main` exits 0; two commits | `TESTING.md`, `build/devices.zig`, `lib/sim/rt/device.zig`, `lib/sim/rt/State.zig`, `lib/sim/rt/transcript.zig`, `tests/host/vdev/v_edge_clock.v`, `tests/host/vdev/v_skew.v`, `tests/host/vdev_host.zig` | none in the patch; add: `- **A `.v` contract device synchronizes on visible events only** (IEEE 1364-2005 §11.4): after each saved boundary it runs on with its inputs held to the first tick an output pin changes, `pendingBreakpoint` reports that time, and a crossing more than the time tolerance late returns `request_reject_at` once. A quiet state allocates no stdout buffer: on a 2,000-flip-flop design the per-step arena is 9,358 bytes, was 105,912 (#NNN).` The two numbers are the patch's (ESPice, Debug); `publish` re-measures numbers, so either the lead keeps them out of the line or adds the bench that measures them |
| zZiEval | `git cherry-pick eea0677d` conflicts (modify/delete `lib/std/kernels/filter.zig`, which `main` has not got). Take two files only: `git diff eea0677d^ eea0677d -- lib/kernels/filter_kernels.zig tests/unit/kernel_tests.zig \| git apply --index` (checks clean) | `lib/kernels/filter_kernels.zig`, `tests/unit/kernel_tests.zig` | none in the commit; add: `- **A `zi_*` filter's derivative counts every sample a wide step replays** (VAMS-2023 §4.5.12): when one step owed k > 1 samples only the last carried the input's derivative, so the Jacobian was low by the replayed gain (`zi_ac_response.va`: 1 where the central difference is 1.875). Values are unchanged bit for bit (#NNN).` |
| #136 | `git cherry-pick d557c6c8`: `git merge-tree` reports 2 content conflicts, 13 files clean. `CHANGELOG.md`: keep the commit's entry as the only line under `## Unreleased` (main's section is empty; the context line it expects is the P3 entry `main` has not got). `lib/contract.zig`: the Contents comment on `main` reads `` `AnalysisKind`, `SimState`, `SimReads`, `Constant`, `LimitResult`, `` (no `FieldUse`, that is draft PR #135): insert `` `timeTol`, `` after `` `SimState`, `` there; the `pub const timeTol = sim_state.timeTol;` hunk applies | `CHANGELOG.md`, `docs/host/osdi.md`, `docs/host/state.md`, `lib/contract.zig`, `lib/contract/sim_state.zig`, `lib/kernels/timer_kernels.zig`, `lib/osdi_dyn/eval.zig`, `src/codegen/device/codegen/{accept,breakpoints,call_operator,op_zig}.zig`, `src/codegen/device/codegen/plan/{args,jobs}.zig`, `tests/host/timer_host.zig`, `tests/unit/kernel_tests.zig` | in the commit: "**A `timer()` fires on the point that lands a rounding error short of its deadline, and no step is bounded by what is left** ... (#136)." |

- The three are textually independent in any order (checked: `eea0677d`'s two files then
  `d557c6c8`'s `kernel_tests.zig` hunk apply to one index; DB1 then `d557c6c8`'s
  `timer_host.zig` and `eval.zig` hunks apply). HYPOTHESIS: each compiles on `main`; the PR's
  `test` check settles it. If #135 merges first, `d557c6c8`'s `lib/contract.zig` hunk applies
  as it is.
- #136's PR should attach O1 step 7's deck result when the PDK run is available (the issue's
  table: stock stops at 1.245 ns, fixed reaches 10 ns).

## 3. The CLI, option by option

"same" was checked by running both binaries where no `zig` is spawned (57 command lines, in
`/tmp/claude-1000/-home-omare-Documents-Projects-EDA-Tools-Simulator-VerA/94cd16b9-c4d5-4e00-b4c0-04e34460b492/scratchpad/drivers/cli/cmp.sh`), by diffing
`src/cli/args.zig` against `src/next/cli/args.zig` (the tables and messages are verbatim but
for the rows marked), and by reading the spine for the rest.

| Option or behaviour | NEW against OLD | Card or ruling |
|---|---|---|
| `--help`, `-h`, no input (usage on stderr, exit 2) | same but the `--state` lines | ruled: `research/vbackends.md` Q2 |
| `--version`, `-v`, `-V`; `--explain CODE` | same | - |
| `--lint` (default), `--elab`, `-I`, `-D`, `--no-std-defs`, `--std=`, `--sim=`, `--param`, `--spice`, `--diagnostics=`, `--color=`, `--allow/--warn/--deny/--forbid`, `--unknown-bound=`, `--libmap`, `-L`, `--protect-keys`, `--event-budget=`, `--jobs=`, `--optimize=`, `--debug-info`, `--contract`, `--dyn`, `--work-dir`, `--zig`, `--validate-contract` | same parse, same refusals, same statuses; what differs in their output is diagnostics text (other categories) | - |
| `--emit-zig`, `-o` | same driver path | - |
| `--expect-module=` | fails a `--lint` | B1 b |
| `--display=record\|drop\|emit` | parsed, unread | D1, D2, D3 |
| `--jac-f32`, `--jac-f32-host` | parsed, unread (text identical with and without) | D1 |
| `--emit-verilog`, `--digital-pins`, `--power-pins`, `--vdd=` | exit 126; three flags unread | V1 |
| `--emit-rtlil` | same driver path | (lists: plan-digital) |
| `--check` | same; a `zig` that cannot run prints `type check failed: {t}` where OLD's `.v` path printed `checking the device failed: {t}` | accept NEW (one message for both languages) |
| `--emit-so` | same refusals (`needs --work-dir DIR`, `needs --dyn PATH`); the `.v` library no longer links a prebuilt engine | accept (speed only; `link.File.buildEngine` is dead, `switch.md` C4b) |
| `--emit-osdi` | exit 126 for `.va` and `.v` | O1 |
| `--emit-exe`, `--run` of a `.va` | the device is `.record`, the runner prints its records | D1, D2, D3 |
| `--emit-exe`, `--run` of a `.v` | same driver path; no `note:` build remarks | ruled: `digital_exe.rulings` "build remark" |
| `--state=auto\|4` | accepted; `--emit-zig --state=auto x.v` is accepted where OLD refuses E1103 | ruled by Q2 (auto is 4-state); `build/devices.zig`'s row `--emit-zig --state=auto v_inv.v` goes at C2 |
| `--state=2`, `--two-state` | exit 2, "the .v executable is IEEE 1364 §4.1 4-state; it has no 2-state mode" (OLD: a 2-state build, E1101, a `note:`) | ruled: Q2 |
| `--schedule=static\|fifo` | parsed, unread | ruled: Q2 (the order is fixed) |
| `--negative-timing` | parsed, unread: a negative `$setuphold`/`$recrem` limit is 0 with it on | N1 (B1 d refuses meanwhile) |
| `--discipline-resolution=` | parsed, unread | B1 c (driver half; `=detail` typed refuses meanwhile, §5 Q3) + the lowering lane |
| `--zig-backend=` | parsed, unread; warning missing | B1 a |
| `--lsp` | ported with its fix-its (`src/next/lsp.zig`, `lsp_diagnostics.zig`); the texts differ where the diagnostics do | (diag-text) |
| `--test-check-pause-ms=` | NEW only, a test hook outside `--help` | keep |
| exit status 126 | NEW only (`not_built_status`) | goes with `switch.md` P11 once O1, V1 and the VPI are in |
| a missing input together with a flag its language refuses | OLD reads the file first (`cannot read`), NEW refuses the flag first; both exit 2 | accept NEW |
| `.sv`, `.vhd` inputs | same (E1104; "no enabled compilation path") | - |
| `-Dlanguage=verilog` (build option) | NEW has none | `switchover.md` Q3: dropped at C2 |
| mixed testbench: "`//!` directive: the last time ... 2^64 ticks" | NEW builds, the runner fails with `BadTimeline`, exit 1 (OLD: refused before the build, exit 2) | B1 f |
| mixed testbench: E0437 (more than 64 explicit D2A terms) | NEW has no such refusal and cannot reach the limit: its runner numbers no explicit D2A term yet | not carded; goes with the runner half of explicit D2A (plan-digital raised it) |
| engine-bug texts ("the generated executable does not compile — this is an engine bug[, not a problem with the design]:") | reworded | accept NEW (`judge.zig` `buildFailed` keys on "is an engine bug") |

## 4. File-conflict order

| File | Cards |
|---|---|
| `src/next/Compilation/backend.zig` | D1, D2 (one line in `testbench`), O1, V1, B1 |
| `src/next/Compilation/Config.zig`, `src/next/cli/args.zig`, `src/next/main.zig` | O1, V1, B1 |
| `src/codegen.zig` (`Options`) | D1, O1 (`Facts`) |
| `src/codegen/zig/DeclGen.zig`, `calls.zig`, `state.zig` | D1, D2, D3 |
| `src/codegen/zig/strings.zig` | D2, D3 |
| `build/devices.zig` | D2, D3, O1, B1 |
| `src/Air/Device.zig`, `src/Sema/attr.zig` | V1, D2 (`Display.analog_initial`), and the lowering lanes |
| `src/Sema/digital.zig`, `src/Sema/digital/tchk.zig` | N1 (and plan-digital's lanes) |

- **Serialize:** D1 -> D2 -> D3 (one lane). O1 -> B1 on the driver files. V1's driver edit
  (30 lines in `backend.zig`/`Config.zig`/`args.zig`) lands last of whichever of O1/B1 is open.
- **Parallel today:** {D1} with {O1}: they meet only in `src/codegen.zig` `Options` (two new
  fields each, different lines) and `backend.zig` `codegen` (D1 edits the `generate` call's
  options literal, O1 the lines around it): merge the second by hand. {V1's
  `src/codegen/behavioural/` and its `diff-behavioural` step} runs beside either.
- **N1** meets the others only in `backend.zig` `semaDigital` (two lines) and `args.zig`
  (B1 d's refusal, which it deletes): parallel with D*, O1's `.va` half and V1; after B1.
- **O1's `.v` half** after plan-digital's DG-C/DG-D (the `.v` device layout).
- **PR** touches only `main`: parallel with everything.
- With the other categories: `src/codegen/zig/*` is also `switch.md` P13b/c's (contract
  declarations); `calls.zig` and `Function.zig` are any codegen lane's. D2 and D3 add new
  files and guarded prongs, so a rebase is mechanical.

## 5. Open questions

1. **#136's deck needs the sky130 PDK, which no pinned shell has.** Recommended: keep it out
   of CI (every dependency is pinned; an unpinned PDK is not), in the tree as
   `tests/osdi/pdk/timer136.sp`, run by hand with `--pdk-root` at release time and for the
   #136 PR, and say so in `TESTING.md`'s release tier. Not a skip: a different invocation with
   its own summary line. The gate for #136 stays the two PDK-free oracles `d557c6c8` added.
2. **Who implements Annex F.2.2 detail mode in the new Sema?** It is the root cause of 6
   `lower.xfail` + 6 `comp.xfail` lines that are not in this plan
   (`discipline_resolution_detail_figure_7_4`, `detail_top_down_parent_before_child`,
   `auto_insertion_figure_7_6_{detail_split,detail_merged,case2_detail_merged}`,
   `out_of_context_declaration_detail`). Recommended: plan-lower-numbers (told); B1 c is the
   one-field driver half.
3. **Should a typed flag whose Sema half is missing refuse (exit 2) until it lands?**
   Decided yes, by `research/vbackends.md` Q2's rule ("silently running 4-state when 2-state
   was asked is a wrong answer with no crash; unsupported fails") and plan-digital's
   recommendation: `--negative-timing` (B1 d, until N1) and `--discipline-resolution=detail`
   typed on the command line (same two lines in `args.zig` `takeValued`, until the lowering
   lane's detail mode lands: ``error: `--discipline-resolution=detail`: Annex F.2.2's detail
   mode is not built yet\n``). No gate passes either flag, so no list moves. The `//!
   discipline-resolution detail` directive is NOT refused: its 10 fixtures are judged by the
   lists (6 differ and are listed, 4 agree), and a refusal would turn the 4 red.
4. **`--display=drop`: must the device also lose the operators only a print reads**, as OLD's
   lowering does (`displays_dropped`)? Recommended: no. A print never feeds a residual, so the
   rows are the same; only the state a host allocates differs. If the lead wants parity, it is
   a Sema option (`Zcu` drops display operands), not codegen's.
5. **An `.emit` device's E06xx reports depend on the root declaring `vera_kernels`** (NEW's
   kernels read the option from the root; OLD's device carried the report). The testbench
   declares it (D2). Recommended: accept, with a CHANGELOG line ("a host that prints through
   an `--display=emit` device declares `pub const vera_kernels = .{ .report_domain = true }` to
   get §4.3.2's reports"); ESPice builds `.record` devices and is not affected.
6. **E0437 and the 2^64-tick `//!` refusal on a mixed testbench.** Answered by plan-digital:
   the tick limit is still real (`lib/std/sim/mixed.zig` `checkTimeline`), so the driver
   refusal is ported (B1 f). E0437's limit is in the engine's types (`watchEvent`'s `u6`) but
   the new runner numbers no explicit D2A term, so there is nothing to refuse today; it is not
   carded here and waits for the runner half of explicit D2A, whose owner the lead names.
7. **`$vera_reject_step` is not written by `src/codegen/zig`** (found on the way; not a
   driver matter). Comp lines `vera_reject_step_retry.va` and
   `held_sformat_string_survives_rejected_step.va` (`rw-codegen (run)`, old `--- point 2
   rejected: retry at 1.5e0 ---`). Recommended: the lead assigns it to whoever owns the
   `rw-codegen (run)` lines; old side `src/codegen/device/codegen/accept.zig`
   (`request_reject_at` from the kernel slot), new side `state.zig` `genEntries`
   (`updateState` returns `.ok` always).

## Appendix A. The coverage script (`drivers_tsv.sh`)

```bash
#!/usr/bin/env bash
# Builds research/plan/drivers.tsv: (list, path, task) for every comp.xfail line the drivers plan claims.
W=$1; R=$W/tests/conformance/tests; X=$W/tests/differential/comp.xfail
FILE_RE='\$(fopen|fclose|fwrite|fdisplay|fstrobe|fmonitor|fdebug|fgets|fscanf|feof|ferror|fflush|fseek|ftell|rewind|fgetc|ungetc)\b'
# candidates: analog fixtures whose source has a §9.4/§9.5/§9.7 task that only an `.emit` device performs
grep -v '^\s*\(#\|$\)' "$X" | while read -r p rest; do
  case "$p" in *.va) ;; *) continue;; esac
  src="$R/$p"; [ -f "$src" ] || continue
  t=""
  case "$rest" in
    *"the runs wrote"*) t=D3;;
    *"old \`error[E060"*"new \`Illegal instruction"*|*"old \`error[E060"*"new \`thread panic"*) t=D2;;
    *"old \`\$finish:"*|*"old \`\$stop:"*) t=D2;;
    *"old \`WARNING: "*"new \`WARNING: "*|*"old \`INFO: "*"new \`INFO: "*) t=D2;;
    *"old \`warning[W0850]"*) t=D1;;
  esac
  if [ -z "$t" ]; then
    # a run transcript line that differs (never a diagnostic, a location or a `rejected` fixture's status)
    case "$rest" in *"old \`error["*|*"old \`warning["*|*"new \`error["*|*"new \`warning["*|*"old \`  -->"*|*"old \`   |"*) continue;; esac
    case "$p" in *_rejected.va|*/reject_*) continue;; esac
    if grep -qE "$FILE_RE" "$src"; then
      case "$rest" in *"ok=0"*|*"res["*"new \`  res["*|*"got="*) t=D3;; esac
    fi
    if [ -z "$t" ]; then
      case "$rest" in
        *"exit status old "[12]", new 0"*) grep -qE '\$(fatal|finish|stop|error)\b' "$src" && t=D2;;
        *) grep -qE '\$monitor\b' "$src" && case "$p" in verilog-a/*) t=D2;; esac;;
      esac
    fi
  fi
  [ -n "$t" ] && printf 'comp\t%s\t%s\n' "$p" "$t"
done
# by name: checked by hand (old-record say formats equal the new ones; the difference is emit against record)
for p in verilog-a/ch09_system_tasks/display_formats.va verilog-a/ch04_expressions/function_string_output_starts_empty.va verilog-ams/ch09_system_tasks/finish_in_analog_initial_skips_simulation.va; do
  grep -q "^$p " "$X" && printf 'comp\t%s\tD2\n' "$p"
done
```
