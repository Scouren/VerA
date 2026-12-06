//! The rewrite's driver and its oracles (docs/rewrite/comp.md): the
//! `vera-next` executable (`src/next/main.zig` over the `comp` module),
//! `golden` (every fixture's runs against a snapshot), `test-exe-native`,
//! `test-float`, `test-format`, `measure` against `tests/baseline/`, and
//! `conformance-next` (the conformance suite's own harness, `conform`
//! built here from the suite's `harness/conform.c`, with `vera-next` as
//! the tool, against `tools/vera.xfail`). `build/rewrite.zig` calls `add`.
//! Clauses: none (build wiring).
//!
//! Contents:
//! - `pub fn add(g: Graph, full_oracles: bool) *Build.Step.Compile`

const std = @import("std");
const common = @import("common.zig");
const vpi_next = @import("vpi_next.zig");
const Build = std.Build;
const Graph = common.Graph;
const byName = common.byName;
const testRun = common.testRun;
const setSuiteEnv = common.setSuiteEnv;

/// Adds `vera-next` and its oracles' steps; returns `vera-next`, which
/// `build/devices.zig` also runs (the `.v` devices of `test-vdev-next`).
pub fn add(g: Graph, full_oracles: bool) *Build.Step.Compile {
    const b = g.b;
    const next = nextExe(g);
    const install = b.addInstallArtifact(next, .{});
    b.step("vera-next", "Build and install vera-next, the rewrite's driver (src/next/main.zig)").dependOn(&install.step);
    // P9: every target compiles the new driver (cross and wasm jobs).
    g.all_step.dependOn(&next.step);
    // The driver's own tests: the flag tables, the LSP session.
    const cli_tests = testRun(b, "vera-next", next.root_module, g.runner, g.results_dir);
    b.step("test-vera-next", "Run vera-next's driver tests (src/next/main.zig, cli/, lsp)").dependOn(&cli_tests.step);

    // `fixture_root`/`repo_root` are not compiled in (R5, research/builds.md):
    // `tests/differential/repo_env.zig` reads them from the environment,
    // which `setSuiteEnv` sets on every Run step below that needs them.
    const repo_env = g.m.make("tests/differential/repo_env.zig", &.{});
    // golden and test-exe-native: vera-next over the corpus, as child processes.
    const o = b.addOptions();
    o.addOptionPath("vera_next", next.getEmittedBin());
    // tests/differential/comp/device.zig builds hosts over std_kernels, which imports Gompute's math.
    o.addOptionPath("gompute_math", b.dependency("gompute", .{}).module("math").root_source_file.?);
    // A VPI fixture's application links the new pipeline's library
    // (comp/vpi.zig); `zig` comes from `setSuiteEnv`.
    o.addOptionPath("vpi_lib", vpi_next.library(g).getEmittedBin());
    o.addOption([]const u8, "filter", b.option([]const u8, "golden-filter", "golden, test-exe-native, test-vdev-run: only the fixtures whose path holds this (`|` between alternatives)") orelse "");
    o.addOption(u32, "jobs", b.option(u32, "golden-jobs", "golden, test-exe-native: fixtures run at once (default 4; the machine is shared)") orelse 4);
    o.addOption(u32, "j1_sample", b.option(u32, "golden-j1", "golden against a snapshot: also run this many of the harness row's fixtures at -j1 and hold the bytes to -jN's (default 200)") orelse 200);
    // rtlil-equiv's judge (tests/differential/comp/yosys.zig): required, never skipped.
    o.addOption([]const u8, "yosys", b.option([]const u8, "yosys", "rtlil-equiv: the Yosys executable (default `yosys` on PATH, as `nix develop .#external` has it)") orelse "yosys");
    // `zig build golden` (research/plan/switch.md P5a): every row below
    // writes or is held to a snapshot of vera-next's runs.
    const golden_record = b.option([]const u8, "golden-record", "golden: write every fixture's vera-next runs (the five rows) under DIR (keep it under .zig-cache/vera-golden/)");
    const golden_against = b.option([]const u8, "golden-against", "golden: hold every fixture's vera-next runs to the snapshot under DIR");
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
    const golden = b.step("golden", "Every fixture's vera-next runs (the harness line; a .v fixture's --emit-exe and its binary, --emit-rtlil, --check; a .va/.vams fixture's --emit-verilog), recorded (-Dgolden-record=DIR) or held to a recording (-Dgolden-against=DIR)");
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
        r.has_side_effects = true; // Reads the fixture tree and the snapshot, runs vera-next.
        if (native) {
            r.addFileInput(b.path("tests/differential/native.xfail"));
            b.step("test-exe-native", "Every .v fixture's (and tests/differential/native/'s) vera-next --emit-exe binary run with its native step and with the interpreter alone (VERA_INTERPRET=1), byte for byte, against tests/differential/native.xfail").dependOn(&r.step);
        } else if (golden_ok) golden.dependOn(&r.step);
    }

    // measure (research/plan/switch.md P4): F5/F6, vera-next against the
    // old driver's rows frozen in tests/baseline/measure-old.tsv (B1).
    const mo = b.addOptions();
    mo.addOption([]const u8, "mode", b.option([]const u8, "measure-mode", "measure: text (VerA alone: --emit-zig, a .v's --elab; default) or harness (the harness line, its zig child included)") orelse "text");
    mo.addOption(u32, "jobs", b.option(u32, "measure-jobs", "measure: fixtures measured at once (default 1: timings on an idle core)") orelse 1);
    mo.addOption(u32, "sample", b.option(u32, "measure-sample", "measure: only N fixtures, spread over the baseline's (default every one)") orelse 0);
    mo.addOption(bool, "gate", b.option(bool, "measure-gate", "measure: fail on F5 (new RSS > old + 2 MB, by fixture) or F6 (a language's median or p90 wall ratio > 1.0), and without -Dmeasure-models") orelse false);
    mo.addOption(?[]const u8, "models", b.option([]const u8, "measure-models", "measure: every .va under DIR through vera-next --emit-zig, held to 64 MB and 300 ms CPU"));
    mo.addOption([]const u8, "baseline", b.option([]const u8, "measure-baseline", "measure: the old driver's rows (default tests/baseline/measure-old.tsv)") orelse "tests/baseline/measure-old.tsv");
    mo.addOption(?[]const u8, "new_exe", b.option([]const u8, "measure-new", "measure: this executable stands in for vera-next (the gate's red test)"));
    const launcher = b.addExecutable(.{ .name = "measure-spawn", .root_module = g.m.make("tests/differential/measure_spawn.zig", &.{}) });
    mo.addOptionPath("launcher", launcher.getEmittedBin());
    const measure_mod = g.m.make("tests/differential/measure.zig", &.{});
    measure_mod.addOptions("comp_options", o);
    measure_mod.addOptions("measure_options", mo);
    measure_mod.addImport("repo_env", repo_env);
    const measure = testRun(b, "measure", measure_mod, g.runner, g.results_dir);
    setSuiteEnv(b, measure);
    measure.has_side_effects = true; // Reads the baseline and the fixture tree, runs vera-next.
    b.step("measure", "F5/F6: vera-next on every fixture of tests/baseline/measure-old.tsv against its old row: wall, CPU and peak RSS, per language (-Doptimize=ReleaseFast)").dependOn(&measure.step);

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
    eq.has_side_effects = true; // Runs vera-next and Yosys.
    b.step("rtlil-equiv", "tests/rtlil through vera-next --emit-rtlil, held equivalent to tests/rtlil/*.expected.il by Yosys (required: `nix develop .#external`), and planted faults caught").dependOn(&eq.step);
    // Needs Yosys: the README's external gate line runs it.

    // §12: concurrent --check runs of one model in one directory.
    const race_mod = g.m.make("tests/differential/comp_check.zig", &.{});
    race_mod.addOptions("comp_options", o);
    race_mod.addImport("repo_env", repo_env);
    const race = testRun(b, "test-check-race", race_mod, g.runner, g.results_dir);
    setSuiteEnv(b, race); // VERA_REPO_ROOT: the checkout's lib/contract.zig
    race.has_side_effects = true; // Spawns vera-next, which spawns zig.
    b.step("test-check-race", "Eight concurrent `vera-next --emit-zig --check` runs of one model in one directory all succeed (lib/TODO.md §12)").dependOn(&race.step);

    // bench-run: `vera-next --run` over hand-derived benches (docs/rewrite/exe.md).
    const bench_mod = g.m.make("tests/differential/bench_run.zig", &.{});
    bench_mod.addOptions("comp_options", o);
    const bench = testRun(b, "bench-run", bench_mod, g.runner, g.results_dir);
    bench.has_side_effects = true; // Spawns vera-next, which spawns zig.
    b.step("bench-run", "vera-next --run on a swept and re-carded resistor: every transcript line against Ohm's law").dependOn(&bench.step);

    // test-format: every literal $swrite conversion, generated, through
    // vera-next --run (tests/differential/format.zig), held to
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
    format_run.has_side_effects = true; // Spawns vera-next, which spawns zig.
    b.step("test-format", "Every literal $swrite conversion (tests/differential/format_gen.zig) through vera-next --run, held to tests/format.sha256").dependOn(&format_run.step);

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
    dv0_real.addArtifactArg(next);
    dv0_real.expectExitCode(0);
    dv0_real.has_side_effects = true; // A timing, and it spawns vera-next, which spawns zig.
    b.step("bench-dv0-selftest", "tools/bench/dv0.py's gate on real devices: a planted slow diode fails by name, a planted no-op passes (minutes; a build slot)").dependOn(&dv0_real.step);
    // transition.md §2 relation 2, part of test-devices: chain N's every
    // cell stamps what chain 1's one cell stamps (`dv0.py cells`).
    const cells = b.addSystemCommand(&.{ "python3", "-I" });
    cells.addFileArg(b.path("tools/bench/dv0.py"));
    cells.addArg("cells");
    cells.addArtifactArg(next);
    cells.expectExitCode(0);
    cells.has_side_effects = true; // It spawns vera-next and zig, and osdi_host.
    b.top_level_steps.get("test-devices").?.step.dependOn(&cells.step);
    // CP6: no unit ships versioned slower than its strict build on the OSDI
    // host (`dv0.py versions`: each tests/bench device both ways, interleaved).
    const versions = b.addSystemCommand(&.{ "python3", "-I" });
    versions.addFileArg(b.path("tools/bench/dv0.py"));
    versions.addArg("versions");
    versions.addArtifactArg(next);
    _ = versions.addOutputFileArg("versions.tsv");
    versions.expectExitCode(0);
    versions.has_side_effects = true; // A timing, and it spawns vera-next, which spawns zig.
    b.step("bench-versions", "tools/bench/dv0.py versions: every tests/bench device built versioned and --strict-units, timed interleaved on osdi_host; fails naming a device whose versioned eval is slower (minutes; a build slot)").dependOn(&versions.step);
    const tidy = b.addSystemCommand(&.{ "python3", "-I" });
    tidy.addFileArg(b.path("tools/bench/tidy_devices.py"));
    tidy.addArg("selftest");
    tidy.addArtifactArg(next);
    tidy.expectExitCode(0);
    tidy.has_side_effects = true; // Reads tests/bench/*.va, tools/perf_tidy.py and tools/bench/perf_tidy.allow.
    b.step("tidy-devices", "tools/perf_tidy.py over vera-next --emit-zig of tests/bench/*.va as hot files, against tools/bench/perf_tidy.allow, and a planted allocation and print caught").dependOn(&tidy.step);

    // doctest-next: the documentation's transcripts on vera-next (research/plan/switch.md P15).
    const doctest = b.addSystemCommand(&.{ "python3", "-I" });
    doctest.addFileArg(b.path("tools/doctest.py"));
    doctest.addArg("--vera");
    doctest.addArtifactArg(next);
    doctest.expectExitCode(0);
    doctest.has_side_effects = true; // Reads docs/**/*.out and runs their commands.
    b.step("doctest-next", "tools/doctest.py over every docs transcript with vera-next as `vera` (not in `test` before C2)").dependOn(&doctest.step);

    // exe-run: a `.v --emit-exe` binary against vera-next's own `--run`.
    const exe_mod = g.m.make("tests/differential/exe_run.zig", &.{});
    exe_mod.addOptions("comp_options", o);
    const exe_run = testRun(b, "exe-run", exe_mod, g.runner, g.results_dir);
    exe_run.has_side_effects = true; // Spawns vera-next, which spawns zig.
    b.step("exe-run", "A .v --emit-exe binary prints what vera-next --run prints, byte for byte").dependOn(&exe_run.step);

    // vdev-run: every pinless `.v` device stepped by tests/host/vdev_run.zig
    // against vera-next --run (research/plan/switch.md P8d). Nightly size.
    const vdev_run_mod = g.m.make("tests/differential/vdev_run.zig", &.{.{ .name = "vams", .module = byName(g.mods, "vams") }});
    vdev_run_mod.addOptions("comp_options", o);
    vdev_run_mod.addImport("repo_env", repo_env);
    const vrun = testRun(b, "test-vdev-run", vdev_run_mod, g.runner, g.results_dir);
    setSuiteEnv(b, vrun);
    vrun.has_side_effects = true; // Reads the fixture tree, spawns vera-next and zig.
    b.step("test-vdev-run", "Every pinless .v fixture's vera-next device, stepped by tests/host/vdev_run.zig, prints what vera-next --run prints").dependOn(&vrun.step);

    // vdev-next: tests/host/vdev_host.zig's hand-derived host oracles over
    // the `.v` devices vera-next writes (`std_sim.Device`), as `devices`
    // runs them over the old ones (build/devices.zig).
    const vdev = g.m.make("tests/host/vdev_host.zig", &.{.{ .name = "contract", .module = byName(g.mods, "contract") }});
    for ([_][]const u8{ "v_inv", "v_buf", "v_count", "v_a2d", "v_edge", "v_any", "v_wide", "v_huge", "v_say" }) |name| {
        const gen = b.addRunArtifact(next);
        gen.addArg("--emit-zig");
        gen.addFileArg(b.path(b.fmt("tests/conformance/tests/verilog-ams/ch07_mixed_signal/{s}.v", .{name})));
        gen.addArg("-o");
        vdev.addImport(name, b.createModule(.{
            .root_source_file = gen.addOutputFileArg2(b.fmt("{s}.zig", .{name}), .{}),
            .target = g.m.target,
            .optimize = g.m.optimize,
            .imports = &.{ .{ .name = "contract", .module = byName(g.mods, "contract") }, .{ .name = "std_sim", .module = byName(g.mods, "std_sim") } },
        }));
    }
    const vdev_run = testRun(b, "vdev-next", vdev, g.runner, g.results_dir);
    const vdev_step = b.step("vdev-next", "tests/host/vdev_host.zig over the .v devices vera-next writes (std_sim.Device), and the old device's refusals");
    vdev_step.dependOn(&vdev_run.step);
    // The old device's refusals, byte for byte (build/devices.zig's rows).
    for ([_]struct { []const u8, u8, []const u8 }{
        .{ "v_inout", 1, "error[E1103]: design cannot be a contract device: module `v_inout`: an inout port" },
        .{ "v_integer", 1, "error[E1103]: design cannot be a contract device: module `v_integer`: an integer or time port" },
        .{ "v_pins", 1, "error[E1103]: design cannot be a contract device: module `v_pins`: more than 65535 pins" },
        .{ "v_tran", 1, "error[E1103]: design cannot be a contract device: module `v_tran`: a §7.6 pass switch" },
        .{ "v_seconds", 0, "warning[W1155]: device digital tick is 1 s" },
    }) |r| {
        const run = b.addRunArtifact(next);
        run.addArg("--emit-zig");
        run.addFileArg(b.path(b.fmt("tests/conformance/tests/verilog-ams/ch07_mixed_signal/{s}.v", .{r[0]})));
        run.addArg("-o");
        _ = run.addOutputFileArg2("device.zig", .{});
        run.expectExitCode(r[1]);
        run.addCheck(.{ .expect_stderr_match = r[2] });
        vdev_step.dependOn(&run.step);
    }

    // conformance-next: the suite's harness with vera-next as the tool.
    const conform = b.addExecutable(.{ .name = "conform", .root_module = b.createModule(.{ .target = g.m.target, .optimize = .ReleaseSafe, .link_libc = true }) });
    conform.root_module.addCSourceFile(.{ .file = b.path("tests/conformance/harness/conform.c"), .flags = &.{ "-std=gnu11", "-D_GNU_SOURCE" } });
    const run = b.addSystemCommand(&.{
        "sh", "-c",
        \\mkdir -p zig-out && VERA="$1" VERA_VPI_LIB="$3" VERA_VPI_INCLUDE="$4" "$2" -t tests/conformance/tools/vera.conf -x tools/vera.xfail -j "${CONFORM_JOBS:-4}" -T 300 \
        \\  -o zig-out/conformance-next.tsv tests/conformance/tests tests/conformance/external/*.manifest
        ,
        "sh",
    });
    run.addArtifactArg2(next, .{ .make_absolute = true });
    run.addArtifactArg2(conform, .{ .make_absolute = true });
    // V10: the `.c` applications link the new pipeline's VPI library.
    run.addArtifactArg2(vpi_next.library(g), .{ .make_absolute = true });
    run.addDirectoryArg2(b.path("lib/vpi/include"), .{ .make_absolute = true });
    run.has_side_effects = true;
    b.step("conformance-next", "The conformance suite through its own harness with vera-next as the tool, against tools/vera.xfail: the switch-over gate").dependOn(&run.step);
    return next;
}

// ---- private ----

/// `vera-next`: `src/next/main.zig` over `comp`, with the embedded `lib/`
/// tree and Gompute's math (written beside a build that needs the
/// contract), on a `Config.stack_size` main stack.
fn nextExe(g: Graph) *Build.Step.Compile {
    const b = g.b;
    const mod = g.m.make("src/next/main.zig", &.{
        .{ .name = "comp", .module = byName(g.mods, "comp") },
        .{ .name = "vams", .module = byName(g.mods, "vams") },
        .{ .name = "contract", .module = byName(g.mods, "contract") },
        .{ .name = "sim_sources", .module = common.simSources(b) },
        .{ .name = "gompute_sources", .module = common.gomputeSources(b) },
    });
    const exe = b.addExecutable(.{ .name = "vera-next", .root_module = mod });
    exe.stack_size = 256 << 20;
    return exe;
}
