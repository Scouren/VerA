//! The rewrite's driver and its oracles (docs/rewrite/comp.md): the
//! `vera-next` executable (`src/next/main.zig` over the `comp` module),
//! `diff-comp` (every fixture through `vera` and `vera-next`, compared)
//! and `conformance-next` (the conformance suite's own harness, `conform`
//! built here from the suite's `harness/conform.c`, with `vera-next` as
//! the tool, against `tools/vera.xfail`). `build/rewrite.zig` calls `add`.
//! Clauses: none (build wiring).
//!
//! Contents:
//! - `pub fn add(g: Graph, all: *Build.Step) *Build.Step.Compile`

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
pub fn add(g: Graph, all: *Build.Step) *Build.Step.Compile {
    const b = g.b;
    const next = nextExe(g);
    const install = b.addInstallArtifact(next, .{});
    b.step("vera-next", "Build and install vera-next, the rewrite's driver (src/next/main.zig)").dependOn(&install.step);
    all.dependOn(&next.step);
    // P9: every target compiles the new driver (cross and wasm jobs).
    g.all_step.dependOn(&next.step);
    // The driver's own tests: the flag tables, the LSP session.
    const cli_tests = testRun(b, "vera-next", next.root_module, g.runner, g.results_dir);
    b.step("test-vera-next", "Run vera-next's driver tests (src/next/main.zig, cli/, lsp)").dependOn(&cli_tests.step);
    all.dependOn(&cli_tests.step);

    // `fixture_root`/`repo_root` are not compiled in (R5, research/builds.md):
    // `tests/differential/repo_env.zig` reads them from the environment,
    // which `setSuiteEnv` sets on every Run step below that needs them.
    const repo_env = g.m.make("tests/differential/repo_env.zig", &.{});
    // diff-comp: both drivers over the corpus, as child processes.
    const o = b.addOptions();
    o.addOptionPath("vera", g.exe.getEmittedBin());
    o.addOptionPath("vera_next", next.getEmittedBin());
    // tests/differential/comp/device.zig builds hosts over std_kernels, which imports Gompute's math.
    o.addOptionPath("gompute_math", b.dependency("gompute", .{}).module("math").root_source_file.?);
    // A VPI fixture's application links each library in turn (comp/vpi.zig);
    // the include directories and `zig` come from `setSuiteEnv`.
    o.addOptionPath("vpi_old_lib", g.vpi_host.getEmittedBin());
    o.addOptionPath("vpi_new_lib", vpi_next.library(g).getEmittedBin());
    o.addOption([]const u8, "filter", b.option([]const u8, "comp-filter", "diff-comp: only the fixtures whose path holds this (`|` between alternatives)") orelse "");
    o.addOption(u32, "jobs", b.option(u32, "comp-jobs", "diff-comp: fixtures compared at once (default 4; the machine is shared)") orelse 4);
    o.addOption(u32, "j1_sample", b.option(u32, "comp-j1", "diff-comp: also run this many fixtures' new side at -j1 and compare the bytes with -jN (default 200)") orelse 200);
    // diff-rtlil's tiebreaker (tests/differential/comp/yosys.zig): required, never skipped.
    o.addOption([]const u8, "yosys", b.option([]const u8, "yosys", "diff-rtlil, rtlil-equiv: the Yosys executable (default `yosys` on PATH, as `nix develop .#external` has it)") orelse "yosys");
    o.addOption(bool, "rebaseline", b.option(bool, "comp-rebaseline", "diff-comp: write every disagreement to zig-out/comp.xfail.new instead of failing on it") orelse false);
    // The old-side memo's key names the old driver's build (comp.zig `oldRun`).
    o.addOption([]const u8, "vera_optimize", if (g.exe.root_module.optimize) |m| @tagName(m) else "default");
    // `zig build golden` (research/plan/switch.md P5a): the four runs below
    // write or are held to a snapshot of vera-next's runs instead of `vera`.
    const golden_record = b.option([]const u8, "golden-record", "golden: write every fixture's vera-next run (the four diff-* command lines) under DIR (keep it under .zig-cache/vera-golden/)");
    const golden_against = b.option([]const u8, "golden-against", "golden: hold every fixture's vera-next run to the snapshot under DIR");
    o.addOption(?[]const u8, "golden_record", golden_record);
    o.addOption(?[]const u8, "golden_against", golden_against);
    o.addOption(bool, "memo", b.option(bool, "comp-memo", "diff-comp and its .v runs: serve results whose inputs did not change from the memos under the global Zig cache (default true; VERA_COMP_MEMO=0 also turns them off)") orelse true);
    // diff-comp itself, then the `.v` backends' runs (docs/rewrite/digital.md):
    // the same fixtures with `--run` swapped for the backend's flag, each
    // against its own xfail list. diff-digital-exe also grades list `native`
    // (each binary as built against its interpreter-only run) from the same
    // builds: `diff-native` is its alias.
    const runs = [_]struct { step: []const u8, flag: []const u8, list: []const u8, what: []const u8, native: bool = false }{
        .{ .step = "diff-comp", .flag = "", .list = "comp", .what = "vera-next against vera on every fixture's harness command line: exit code, diagnostics, stdout, emitted files" },
        .{ .step = "diff-digital-exe", .flag = "--emit-exe", .list = "digital_exe", .native = true, .what = "every .v fixture through --emit-exe and the binary it built, vera-next against vera; and (list native) that binary with its native step against the interpreter alone (VERA_INTERPRET=1), byte for byte" },
        .{ .step = "diff-rtlil", .flag = "--emit-rtlil", .list = "rtlil", .what = "every .v fixture through --emit-rtlil, vera-next against vera" },
        .{ .step = "diff-digital-device", .flag = "--check", .list = "digital_device", .what = "every .v fixture through --check (a .v top as a contract device), vera-next against vera" },
    };
    const golden = b.step("golden", "Every fixture's vera-next run on the four diff-* command lines, recorded (-Dgolden-record=DIR) or held to a recording (-Dgolden-against=DIR); `vera` is not run");
    const golden_ok = (golden_record == null) != (golden_against == null);
    if (!golden_ok) golden.dependOn(&b.addFail("golden needs exactly one of -Dgolden-record=DIR and -Dgolden-against=DIR").step);
    for (runs) |run_row| {
        const vo = b.addOptions();
        vo.addOption([]const u8, "flag", run_row.flag);
        vo.addOption([]const u8, "name", run_row.list);
        vo.addOption(bool, "native", run_row.native);
        const mod = g.m.make("tests/differential/comp.zig", &.{ .{ .name = "vams", .module = byName(g.mods, "vams") }, .{ .name = "air", .module = byName(g.mods, "air") } });
        mod.addOptions("comp_options", o);
        mod.addOptions("v_options", vo);
        mod.addImport("repo_env", repo_env);
        mod.addImport("vera_build", g.exe.root_module.import_table.get("build_options").?);
        const r = testRun(b, run_row.step, mod, g.runner, g.results_dir);
        setSuiteEnv(b, r);
        r.has_side_effects = true; // Reads the fixture tree and runs both drivers.
        b.step(run_row.step, run_row.what).dependOn(&r.step);
        if (golden_ok) golden.dependOn(&r.step);
        if (run_row.native) b.step("diff-native", "Alias of diff-digital-exe, whose one pass also grades list native: every .v fixture's --emit-exe binary run with its native step and with the interpreter alone (VERA_INTERPRET=1), byte for byte").dependOn(&r.step);
        // diff-rtlil's tiebreaker needs Yosys (`nix develop .#external`):
        // it runs in the README's external gate line, not in `rewrite`.
        if (!std.mem.eql(u8, run_row.list, "rtlil")) all.dependOn(&r.step);
    }

    // measure (research/plan/switch.md P4): F5/F6, vera-next against vera
    // on every fixture diff-comp found agreeing (zig-out/comp.agree).
    const mo = b.addOptions();
    mo.addOption([]const u8, "mode", b.option([]const u8, "measure-mode", "measure: text (VerA alone: --emit-zig, a .v's --elab; default) or harness (the harness line, its zig child included)") orelse "text");
    mo.addOption(u32, "jobs", b.option(u32, "measure-jobs", "measure: fixtures measured at once (default 1: timings on an idle core)") orelse 1);
    mo.addOption(u32, "sample", b.option(u32, "measure-sample", "measure: only N fixtures, spread over comp.agree (default every one)") orelse 0);
    mo.addOption(bool, "gate", b.option(bool, "measure-gate", "measure: fail on F5 (new RSS > old + 2 MB, by fixture) or F6 (a language's median or p90 wall ratio > 1.0), and without -Dmeasure-models") orelse false);
    mo.addOption(?[]const u8, "models", b.option([]const u8, "measure-models", "measure: every .va under DIR through vera-next --emit-zig, held to 64 MB and 300 ms CPU"));
    mo.addOption(?[]const u8, "record", b.option([]const u8, "measure-record", "measure: also write the old side's rows to FILE (the baseline that outlives vera)"));
    mo.addOption(?[]const u8, "new_exe", b.option([]const u8, "measure-new", "measure: this executable stands in for vera-next (the gate's red test)"));
    const launcher = b.addExecutable(.{ .name = "measure-spawn", .root_module = g.m.make("tests/differential/measure_spawn.zig", &.{}) });
    mo.addOptionPath("launcher", launcher.getEmittedBin());
    const measure_mod = g.m.make("tests/differential/measure.zig", &.{});
    measure_mod.addOptions("comp_options", o);
    measure_mod.addOptions("measure_options", mo);
    measure_mod.addImport("repo_env", repo_env);
    const measure = testRun(b, "measure", measure_mod, g.runner, g.results_dir);
    setSuiteEnv(b, measure);
    measure.has_side_effects = true; // Reads zig-out/comp.agree and the fixture tree, runs both drivers.
    b.step("measure", "F5/F6: vera-next against vera on every fixture in zig-out/comp.agree (diff-comp writes it): wall, CPU and peak RSS, per language (-Doptimize=ReleaseFast)").dependOn(&measure.step);

    // diff-float (research/plan/diag-text.md Z3): every float.certs line
    // checked against the new compiler in process (and, rebaselining, the
    // old driver's W0650s). In `rewrite`, so in the merge gate.
    const fo = b.addOptions();
    fo.addOption([]const u8, "filter", b.option([]const u8, "float-filter", "diff-float: only the fixtures whose path holds this (`|` between alternatives)") orelse "");
    fo.addOption(bool, "rebaseline", b.option(bool, "float-rebaseline", "diff-float: write every unit vera and vera-next rate differently, whose certificate holds, to zig-out/float.certs.new") orelse false);
    var float_imports: [6]Build.Module.Import = undefined;
    for (&float_imports, [_][]const u8{ "comp", "air", "codegen", "intern_pool", "vams", "sema" }) |*i, n| i.* = .{ .name = n, .module = byName(g.mods, n) };
    const float_mod = g.m.make("tests/differential/float.zig", &float_imports);
    float_mod.addOptions("float_options", fo);
    float_mod.addOptions("comp_options", o);
    float_mod.addImport("repo_env", repo_env);
    const float_run = testRun(b, "diff-float", float_mod, g.runner, g.results_dir);
    setSuiteEnv(b, float_run);
    float_run.has_side_effects = true; // Reads the fixture tree and float.certs; rebaselining runs vera.
    b.step("diff-float", "every tests/differential/float.certs line: a new-only W0650 has a witness input, an old-only one survives falsification in its guard box (Z3)").dependOn(&float_run.step);
    all.dependOn(&float_run.step);

    // rtlil-equiv: diff-rtlil's Yosys tiebreaker on its canary and on tests/rtlil.
    const eq_mod = g.m.make("tests/differential/rtlil_equiv.zig", &.{});
    eq_mod.addOptions("comp_options", o);
    eq_mod.addImport("repo_env", repo_env);
    const eq = testRun(b, "rtlil-equiv", eq_mod, g.runner, g.results_dir);
    setSuiteEnv(b, eq);
    eq.has_side_effects = true; // Runs both drivers and Yosys.
    b.step("rtlil-equiv", "tests/rtlil through vera and vera-next --emit-rtlil, held equivalent by Yosys (required: `nix develop .#external`), and a planted fault caught").dependOn(&eq.step);
    // Needs Yosys: the README's external gate line runs it, not `rewrite`.

    // diff-behavioural: --emit-verilog on vera and vera-next, byte for byte.
    const beh_mod = g.m.make("tests/differential/behavioural.zig", &.{.{ .name = "vams", .module = byName(g.mods, "vams") }});
    beh_mod.addOptions("comp_options", o);
    beh_mod.addImport("repo_env", repo_env);
    const beh = testRun(b, "diff-behavioural", beh_mod, g.runner, g.results_dir);
    setSuiteEnv(b, beh);
    beh.has_side_effects = true; // Reads the fixture tree and runs both drivers.
    b.step("diff-behavioural", "vera-next --emit-verilog against vera on every .va/.vams fixture and tests/beh_verilog: exit status, stdout, stderr").dependOn(&beh.step);

    // §12: concurrent --check runs of one model in one directory.
    const race_mod = g.m.make("tests/differential/comp_check.zig", &.{});
    race_mod.addOptions("comp_options", o);
    race_mod.addImport("repo_env", repo_env);
    const race = testRun(b, "comp-check-race", race_mod, g.runner, g.results_dir);
    setSuiteEnv(b, race); // VERA_REPO_ROOT: the checkout's lib/contract.zig
    race.has_side_effects = true; // Spawns vera-next, which spawns zig.
    b.step("comp-check-race", "Eight concurrent `vera-next --emit-zig --check` runs of one model in one directory all succeed (lib/TODO.md §12)").dependOn(&race.step);
    all.dependOn(&race.step);

    // bench-run: `vera-next --run` over hand-derived benches (docs/rewrite/exe.md).
    const bench_mod = g.m.make("tests/differential/bench_run.zig", &.{});
    bench_mod.addOptions("comp_options", o);
    const bench = testRun(b, "bench-run", bench_mod, g.runner, g.results_dir);
    bench.has_side_effects = true; // Spawns vera-next, which spawns zig.
    b.step("bench-run", "vera-next --run on a swept and re-carded resistor: every transcript line against Ohm's law").dependOn(&bench.step);
    all.dependOn(&bench.step);

    // diff-format: every literal $swrite conversion, generated, through
    // both drivers' --run (tests/differential/format.zig). Its own step:
    // 27 devices each side, minutes.
    const fmt_o = b.addOptions();
    fmt_o.addOption([]const u8, "filter", b.option([]const u8, "format-filter", "diff-format: only these modules (`|` between numbers)") orelse "");
    fmt_o.addOption([]const u8, "record", b.option([]const u8, "format-record", "diff-format: write each module's new-side digest (status, stdout, stderr, files) to this file") orelse "");
    fmt_o.addOption([]const u8, "against", b.option([]const u8, "format-against", "diff-format: fail each module whose new-side digest differs from this file") orelse "");
    const format_mod = g.m.make("tests/differential/format.zig", &.{ .{ .name = "vams", .module = byName(g.mods, "vams") }, .{ .name = "air", .module = byName(g.mods, "air") } });
    format_mod.addOptions("comp_options", o);
    format_mod.addOptions("format_options", fmt_o);
    format_mod.addImport("repo_env", repo_env);
    const format_run = testRun(b, "diff-format", format_mod, g.runner, g.results_dir);
    setSuiteEnv(b, format_run);
    format_run.has_side_effects = true; // Spawns both drivers, which spawn zig.
    b.step("diff-format", "Every literal $swrite conversion (tests/differential/format_gen.zig) through vera --run and vera-next --run: stdout and files byte for byte").dependOn(&format_run.step);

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
    all.dependOn(&exe_run.step);

    // vdev-run: every pinless `.v` device stepped by tests/host/vdev_run.zig
    // against vera-next --run (research/plan/switch.md P8d). Nightly size.
    const vdev_run_mod = g.m.make("tests/differential/vdev_run.zig", &.{.{ .name = "vams", .module = byName(g.mods, "vams") }});
    vdev_run_mod.addOptions("comp_options", o);
    vdev_run_mod.addImport("repo_env", repo_env);
    const vrun = testRun(b, "test-vdev-run", vdev_run_mod, g.runner, g.results_dir);
    setSuiteEnv(b, vrun);
    vrun.has_side_effects = true; // Reads the fixture tree, spawns vera-next and zig.
    b.step("test-vdev-run", "Every pinless .v fixture's vera-next device, stepped by tests/host/vdev_run.zig, prints what vera-next --run prints").dependOn(&vrun.step);
    all.dependOn(&vrun.step);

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
    all.dependOn(&vdev_run.step);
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
        all.dependOn(&run.step);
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
