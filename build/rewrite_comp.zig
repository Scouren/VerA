//! The driver's oracles over the corpus (docs/rewrite/comp.md): `golden`
//! (every fixture's runs against a snapshot), `test-exe-native`,
//! `test-float`, `test-format`, `measure` against `tests/baseline/`, the
//! DV0 benches and `doctest`. `build/rewrite.zig` calls `add`.
//! Clauses: none (build wiring).
//!
//! Contents:
//! - `pub fn add(g: Graph, full_oracles: bool) void`

const std = @import("std");
const common = @import("common.zig");
const Build = std.Build;
const Graph = common.Graph;
const byName = common.byName;
const testRun = common.testRun;
const setSuiteEnv = common.setSuiteEnv;

/// Adds the oracles' steps over `g.exe`.
pub fn add(g: Graph, full_oracles: bool) void {
    const b = g.b;
    const vera = g.exe;

    // `fixture_root`/`repo_root` are not compiled in (R5, research/builds.md):
    // `tests/differential/repo_env.zig` reads them from the environment,
    // which `setSuiteEnv` sets on every Run step below that needs them.
    const repo_env = g.m.make("tests/differential/repo_env.zig", &.{});
    // golden and test-exe-native: vera over the corpus, as child processes.
    const o = b.addOptions();
    o.addOptionPath("vera_next", vera.getEmittedBin());
    // tests/differential/comp/device.zig builds hosts over std_kernels, which imports Gompute's math.
    o.addOptionPath("gompute_math", b.dependency("gompute", .{}).module("math").root_source_file.?);
    // A VPI fixture's application links the new pipeline's library
    // (comp/vpi.zig); `zig` comes from `setSuiteEnv`.
    o.addOptionPath("vpi_lib", g.vpi_lib.getEmittedBin());
    o.addOption([]const u8, "filter", b.option([]const u8, "golden-filter", "golden, test-exe-native, test-vdev-run: only the fixtures whose path holds this (`|` between alternatives)") orelse "");
    o.addOption(u32, "jobs", b.option(u32, "golden-jobs", "golden, test-exe-native: fixtures run at once (default 4; the machine is shared)") orelse 4);
    o.addOption(u32, "j1_sample", b.option(u32, "golden-j1", "golden against a snapshot: also run this many of the harness row's fixtures at -j1 and hold the bytes to -jN's (default 200)") orelse 200);
    // rtlil-equiv's judge (tests/differential/comp/yosys.zig): required, never skipped.
    o.addOption([]const u8, "yosys", b.option([]const u8, "yosys", "rtlil-equiv: the Yosys executable (default `yosys` on PATH, as `nix develop .#external` has it)") orelse "yosys");
    // `zig build golden` (research/plan/switch.md P5a): every row below
    // writes or is held to a snapshot of vera's runs.
    const golden_record = b.option([]const u8, "golden-record", "golden: write every fixture's vera runs (the five rows) under DIR (keep it under .zig-cache/vera-golden/)");
    const golden_against = b.option([]const u8, "golden-against", "golden: hold every fixture's vera runs to the snapshot under DIR");
    o.addOption(?[]const u8, "golden_record", golden_record);
    o.addOption(?[]const u8, "golden_against", golden_against);
    // The harness line itself, then the `.v` backends' runs
    // (docs/rewrite/digital.md): the same fixtures with `--run` swapped for
    // the backend's flag, then `--emit-verilog` on the analog fixtures; and
    // list `native` (each `--emit-exe` binary against its interpreter-only
    // run), `test-exe-native`.
    const runs = [_]struct { flag: []const u8, name: []const u8 }{
        .{ .flag = "", .name = "comp" },
        .{ .flag = "--emit-exe", .name = "digital_exe" },
        .{ .flag = "--emit-rtlil", .name = "rtlil" },
        .{ .flag = "--check", .name = "digital_device" },
        .{ .flag = "--emit-verilog", .name = "verilog" },
    };
    const golden = b.step("golden", "Every fixture's vera runs (the harness line; a .v fixture's --emit-exe and its binary, --emit-rtlil, --check; a .va/.vams fixture's --emit-verilog), recorded (-Dgolden-record=DIR) or held to a recording (-Dgolden-against=DIR)");
    const golden_ok = (golden_record == null) != (golden_against == null);
    if (!golden_ok) golden.dependOn(&b.addFail("golden needs exactly one of -Dgolden-record=DIR and -Dgolden-against=DIR").step);
    for (runs ++ [_]@TypeOf(runs[0]){.{ .flag = "--emit-exe", .name = "native" }}) |row| {
        const native = std.mem.eql(u8, row.name, "native");
        const vo = b.addOptions();
        vo.addOption([]const u8, "flag", row.flag);
        vo.addOption([]const u8, "name", row.name);
        vo.addOption(bool, "native", native);
        const mod = g.m.make("tests/differential/comp.zig", &.{});
        mod.addOptions("comp_options", o);
        mod.addOptions("v_options", vo);
        mod.addImport("repo_env", repo_env);
        const r = testRun(b, if (native) "test-exe-native" else b.fmt("golden-{s}", .{row.name}), mod, g.runner, g.results_dir);
        setSuiteEnv(b, r);
        r.has_side_effects = true; // Reads the fixture tree and the snapshot, runs vera.
        if (native) {
            r.addFileInput(b.path("tests/differential/native.xfail"));
            b.step("test-exe-native", "Every .v fixture's (and tests/differential/native/'s) vera --emit-exe binary run with its native step and with the interpreter alone (VERA_INTERPRET=1), byte for byte, against tests/differential/native.xfail").dependOn(&r.step);
        } else if (golden_ok) golden.dependOn(&r.step);
    }

    // measure (research/plan/switch.md P4): F5/F6, vera against the
    // old driver's rows frozen in tests/baseline/measure-old.tsv (B1).
    const mo = b.addOptions();
    mo.addOption([]const u8, "mode", b.option([]const u8, "measure-mode", "measure: text (VerA alone: --emit-zig, a .v's --elab; default) or harness (the harness line, its zig child included)") orelse "text");
    mo.addOption(u32, "jobs", b.option(u32, "measure-jobs", "measure: fixtures measured at once (default 1: timings on an idle core)") orelse 1);
    mo.addOption(u32, "sample", b.option(u32, "measure-sample", "measure: only N fixtures, spread over the baseline's (default every one)") orelse 0);
    mo.addOption(bool, "gate", b.option(bool, "measure-gate", "measure: fail on F5 (new RSS > old + 2 MB, by fixture) or F6 (a language's median or p90 wall ratio > 1.0), and without -Dmeasure-models") orelse false);
    mo.addOption(?[]const u8, "models", b.option([]const u8, "measure-models", "measure: every .va under DIR through vera --emit-zig, held to 64 MB and 300 ms CPU"));
    mo.addOption([]const u8, "baseline", b.option([]const u8, "measure-baseline", "measure: the old driver's rows (default tests/baseline/measure-old.tsv)") orelse "tests/baseline/measure-old.tsv");
    const launcher = b.addExecutable(.{ .name = "measure-spawn", .root_module = g.m.make("tests/differential/measure_spawn.zig", &.{}) });
    mo.addOptionPath("launcher", launcher.getEmittedBin());
    const measure_mod = g.m.make("tests/differential/measure.zig", &.{});
    measure_mod.addOptions("comp_options", o);
    measure_mod.addOptions("measure_options", mo);
    measure_mod.addImport("repo_env", repo_env);
    const measure = testRun(b, "measure", measure_mod, g.runner, g.results_dir);
    setSuiteEnv(b, measure);
    measure.has_side_effects = true; // Reads the baseline and the fixture tree, runs vera.
    b.step("measure", "F5/F6: vera on every fixture of tests/baseline/measure-old.tsv against its old row: wall, CPU and peak RSS, per language (-Doptimize=ReleaseFast)").dependOn(&measure.step);

    // test-float (research/plan/diag-text.md Z3, transition.md R1 (c)):
    // every unit's verdict against its certificate, in process. A sample
    // in `test`; every fixture under -Dfull-oracles (the nightly).
    const fo = b.addOptions();
    fo.addOption([]const u8, "filter", b.option([]const u8, "float-filter", "test-float: only the fixtures whose path holds this (`|` between alternatives)") orelse "");
    fo.addOption(bool, "full", full_oracles);
    var float_imports: [6]Build.Module.Import = undefined;
    for (&float_imports, [_][]const u8{ "comp", "air", "codegen", "intern_pool", "vams", "sema" }) |*i, n| i.* = .{ .name = n, .module = byName(g.mods, n) };
    const float_mod = g.m.make("tests/differential/float.zig", &float_imports);
    float_mod.addOptions("float_options", fo);
    float_mod.addImport("repo_env", repo_env);
    const float_run = testRun(b, "test-float", float_mod, g.runner, g.results_dir);
    setSuiteEnv(b, float_run);
    float_run.has_side_effects = true; // Reads the fixture tree.
    float_run.addFileInput(b.path("tests/differential/float.xfail"));
    b.step("test-float", "Every unit's float verdict against its certificate: a .strict unit has a witness input (or a float.xfail line), a proved one survives 1,000 falsification points in its box (a sample; -Dfull-oracles: every fixture)").dependOn(&float_run.step);
    g.test_step.dependOn(&float_run.step);

    // rtlil-equiv: tests/rtlil's RTLIL held Yosys-equivalent to the recorded text.
    const eq_mod = g.m.make("tests/differential/rtlil_equiv.zig", &.{});
    eq_mod.addOptions("comp_options", o);
    eq_mod.addImport("repo_env", repo_env);
    const eq = testRun(b, "rtlil-equiv", eq_mod, g.runner, g.results_dir);
    setSuiteEnv(b, eq);
    eq.has_side_effects = true; // Runs vera and Yosys.
    b.step("rtlil-equiv", "tests/rtlil through vera --emit-rtlil, held equivalent to tests/rtlil/*.expected.il by Yosys (required: `nix develop .#external`), and planted faults caught").dependOn(&eq.step);
    // Needs Yosys: the README's external gate line runs it.

    // §12: concurrent --check runs of one model in one directory.
    const race_mod = g.m.make("tests/differential/comp_check.zig", &.{});
    race_mod.addOptions("comp_options", o);
    race_mod.addImport("repo_env", repo_env);
    const race = testRun(b, "test-check-race", race_mod, g.runner, g.results_dir);
    setSuiteEnv(b, race); // VERA_REPO_ROOT: the checkout's lib/std/contract.zig
    race.has_side_effects = true; // Spawns vera, which spawns zig.
    b.step("test-check-race", "Eight concurrent `vera --emit-zig --check` runs of one model in one directory all succeed (lib/TODO.md §12)").dependOn(&race.step);

    // bench-run: `vera --run` over hand-derived benches (docs/rewrite/exe.md).
    const bench_mod = g.m.make("tests/differential/bench_run.zig", &.{});
    bench_mod.addOptions("comp_options", o);
    const bench = testRun(b, "bench-run", bench_mod, g.runner, g.results_dir);
    bench.has_side_effects = true; // Spawns vera, which spawns zig.
    b.step("bench-run", "vera --run on a swept and re-carded resistor: every transcript line against Ohm's law").dependOn(&bench.step);

    // test-format: every literal $swrite conversion, generated, through
    // vera --run (tests/differential/format.zig), held to
    // tests/format.sha256. Its own step: 27 devices, minutes.
    const fmt_o = b.addOptions();
    fmt_o.addOption([]const u8, "filter", b.option([]const u8, "format-filter", "test-format: only these modules (`|` between numbers)") orelse "");
    fmt_o.addOption([]const u8, "record", b.option([]const u8, "format-record", "test-format: write each module's digest (status, stdout, stderr, files) to this file instead of holding it to one") orelse "");
    fmt_o.addOption([]const u8, "against", b.option([]const u8, "format-against", "test-format: hold each module's digest to this file (default tests/format.sha256)") orelse "tests/format.sha256");
    const format_mod = g.m.make("tests/differential/format.zig", &.{});
    format_mod.addOptions("comp_options", o);
    format_mod.addOptions("format_options", fmt_o);
    format_mod.addImport("repo_env", repo_env);
    const format_run = testRun(b, "test-format", format_mod, g.runner, g.results_dir);
    setSuiteEnv(b, format_run);
    format_run.has_side_effects = true; // Spawns vera, which spawns zig.
    b.step("test-format", "Every literal $swrite conversion (tests/differential/format_gen.zig) through vera --run, held to tests/format.sha256").dependOn(&format_run.step);

    // DV0 (tools/bench/dv0.py): the gate's logic on planted rows, in `test`
    // (no compiler, well under a second). The gate's oracle on real devices
    // (a planted slow and a planted no-op diode, built and timed interleaved:
    // minutes, a build slot) and perf_tidy over the emitted devices (K3,
    // tools/bench/tidy_devices.py) are steps of their own.
    const dv0_logic = b.addSystemCommand(&.{ "python3", "-I" });
    dv0_logic.addFileArg(b.path("tools/bench/dv0.py"));
    dv0_logic.addArg("gate-selftest");
    dv0_logic.expectExitCode(0);
    g.test_step.dependOn(&dv0_logic.step);
    const dv0_real = b.addSystemCommand(&.{ "python3", "-I" });
    dv0_real.addFileArg(b.path("tools/bench/dv0.py"));
    dv0_real.addArg("selftest");
    dv0_real.addArtifactArg(vera);
    dv0_real.expectExitCode(0);
    dv0_real.has_side_effects = true; // A timing, and it spawns vera, which spawns zig.
    b.step("bench-dv0-selftest", "tools/bench/dv0.py's gate on real devices: a planted slow diode fails by name, a planted no-op passes (minutes; a build slot)").dependOn(&dv0_real.step);
    // transition.md §2 relation 2, part of test-devices: chain N's every
    // cell stamps what chain 1's one cell stamps (`dv0.py cells`).
    const cells = b.addSystemCommand(&.{ "python3", "-I" });
    cells.addFileArg(b.path("tools/bench/dv0.py"));
    cells.addArg("cells");
    cells.addArtifactArg(vera);
    cells.expectExitCode(0);
    cells.has_side_effects = true; // It spawns vera and zig, and osdi_host.
    b.top_level_steps.get("test-devices").?.step.dependOn(&cells.step);
    // CP6: no unit ships versioned slower than its strict build on the OSDI
    // host (`dv0.py versions`: each tests/bench device both ways, interleaved).
    const versions = b.addSystemCommand(&.{ "python3", "-I" });
    versions.addFileArg(b.path("tools/bench/dv0.py"));
    versions.addArg("versions");
    versions.addArtifactArg(vera);
    _ = versions.addOutputFileArg("versions.tsv");
    versions.expectExitCode(0);
    versions.has_side_effects = true; // A timing, and it spawns vera, which spawns zig.
    b.step("bench-versions", "tools/bench/dv0.py versions: every tests/bench device built versioned and --strict-units, timed interleaved on osdi_host; fails naming a device whose versioned eval is slower (minutes; a build slot)").dependOn(&versions.step);
    const tidy = b.addSystemCommand(&.{ "python3", "-I" });
    tidy.addFileArg(b.path("tools/bench/tidy_devices.py"));
    tidy.addArg("selftest");
    tidy.addArtifactArg(vera);
    tidy.expectExitCode(0);
    tidy.has_side_effects = true; // Reads tests/bench/*.va, tools/perf_tidy.py and tools/bench/perf_tidy.allow.
    b.step("tidy-devices", "tools/perf_tidy.py over vera --emit-zig of tests/bench/*.va as hot files, against tools/bench/perf_tidy.allow, and a planted allocation and print caught").dependOn(&tidy.step);

    // doctest: the documentation's transcripts on this build's vera (research/plan/switch.md P15).
    const doctest = b.addSystemCommand(&.{ "python3", "-I" });
    doctest.addFileArg(b.path("tools/doctest.py"));
    doctest.addArg("--vera");
    doctest.addArtifactArg(vera);
    doctest.expectExitCode(0);
    doctest.has_side_effects = true; // Reads docs/**/*.out and runs their commands.
    b.step("doctest", "tools/doctest.py over every docs transcript with this build's vera").dependOn(&doctest.step);

    // exe-run: a `.v --emit-exe` binary against vera's own `--run`.
    const exe_mod = g.m.make("tests/differential/exe_run.zig", &.{});
    exe_mod.addOptions("comp_options", o);
    const exe_run = testRun(b, "exe-run", exe_mod, g.runner, g.results_dir);
    exe_run.has_side_effects = true; // Spawns vera, which spawns zig.
    b.step("exe-run", "A .v --emit-exe binary prints what vera --run prints, byte for byte").dependOn(&exe_run.step);

    // vdev-run: every pinless `.v` device stepped by tests/host/vdev_run.zig
    // against vera --run (research/plan/switch.md P8d). Nightly size.
    const vdev_run_mod = g.m.make("tests/differential/vdev_run.zig", &.{.{ .name = "vams", .module = byName(g.mods, "vams") }});
    vdev_run_mod.addOptions("comp_options", o);
    vdev_run_mod.addImport("repo_env", repo_env);
    const vrun = testRun(b, "test-vdev-run", vdev_run_mod, g.runner, g.results_dir);
    setSuiteEnv(b, vrun);
    vrun.has_side_effects = true; // Reads the fixture tree, spawns vera and zig.
    b.step("test-vdev-run", "Every pinless .v fixture's vera device, stepped by tests/host/vdev_run.zig, prints what vera --run prints").dependOn(&vrun.step);
}
