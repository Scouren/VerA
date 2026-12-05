//! The merge tier's compiled tests: every module's tests (`test-<module>`),
//! the CLI's, the cross-module claims (`test-unit`), the references, the
//! codegen probe, the generators and the fixture runner's own tests, and
//! the pre-commit `check` step that type-checks every root. `build.zig`
//! calls `add` once.
//!
//! Contents:
//! - `pub const Added = struct { suite_exe, check }`
//! - `pub fn add(g: Graph, ams: bool) Added`
//! - `pub fn addDeviceProbe(g: Graph, next: *Build.Step.Compile) void`

const std = @import("std");
const common = @import("common.zig");
const Build = std.Build;
const Module = Build.Module;
const Import = Module.Import;
const Run = Build.Step.Run;
const Graph = common.Graph;
const byName = common.byName;
const globFiles = common.globFiles;
const pathFromRoot = common.pathFromRoot;
const testRun = common.testRun;
const testRoot = common.testRoot;
const cliExe = common.cliExe;
const defineModules = common.defineModules;
const dropNixTmpKeys = common.dropNixTmpKeys;

/// How many processes run `tests/unit.zig`'s artifact (`test_all`).
const unit_shards = 8;

/// What later phases build on: the fixture runner and the `check` step.
pub const Added = struct { suite_exe: *Build.Step.Compile, check: *Build.Step };

pub fn add(g: Graph, ams: bool) Added {
    const b = g.b;
    const m = g.m;
    const target = g.m.target;
    const optimize = g.m.optimize;
    const mods = g.mods;
    const exe = g.exe;
    const test_step = g.test_step;
    const all_step = g.all_step;
    const runner = g.runner;
    const results_dir = g.results_dir;
    const contract = byName(g.mods, "contract");
    const std_kernels = byName(g.mods, "std_kernels");
    const vera = byName(g.mods, "vera");
    const sim = byName(g.mods, "sim");

    const fmt = b.addFmt(.{ .paths = b.pathList(&.{ "lib", "src", "tests", "tools", "build.zig", "build" }), .check = true });
    test_step.dependOn(&fmt.step);

    for (mods) |mod| {
        const r = testRun(b, mod.name, testRoot(b, mod), runner, results_dir);
        test_step.dependOn(&r.step);
        b.step(b.fmt("test-{s}", .{mod.name}), b.fmt("Run the {s} module tests only", .{mod.name})).dependOn(&r.step);
    }
    test_step.dependOn(&exe.step);
    const cli_run = testRun(b, "cli", exe.root_module, runner, results_dir);
    // src/cli/lsp.zig's tests walk tests/conformance/tests; globFiles re-runs configure, so a new fixture counts.
    for (globFiles(b, "tests/conformance/tests", "")) |f| cli_run.addFileInput(b.path(f));
    test_step.dependOn(&cli_run.step);
    b.step("test-cli", "Run the CLI's tests (src/main.zig, src/cli/) only").dependOn(&cli_run.step);

    const osdi_mod = m.make("lib/osdi_dyn.zig", &.{.{ .name = "contract", .module = contract }});
    const osdi_run = testRun(b, "osdi_dyn", osdi_mod, runner, results_dir);
    test_step.dependOn(&osdi_run.step);
    b.step("test-osdi_dyn", "Run lib/osdi_dyn.zig's tests (the OSDI 0.4 wrapper) only").dependOn(&osdi_run.step);
    // zrunner cannot be its own runner's root: stock runner.
    const zrunner_test = b.addTest(.{ .name = "zrunner", .root_module = m.make("tools/zrunner.zig", &.{}) });
    all_step.dependOn(&zrunner_test.step);
    test_step.dependOn(&b.addRunArtifact(zrunner_test).step);
    const other_exe = cliExe(b, target, optimize, mods, if (ams) "vera-verilog" else "vera-ams", !ams);
    test_step.dependOn(&other_exe.step);
    all_step.dependOn(&other_exe.step);

    // Not `vpi_rt`: its C half needs the library's Zig, which only its own tests and host link.
    var unit_mods: std.ArrayList(Import) = .empty;
    for (mods) |mod| if (!std.mem.eql(u8, mod.name, "vpi_rt")) unit_mods.append(b.allocator, mod) catch @panic("OOM");
    const all_mod = m.make("tests/unit.zig", unit_mods.items);
    // `repo_options.repoRoot()` reads the environment instead of a compiled-in
    // option (R5, research/builds.md): a baked-in absolute path made this
    // root's compile worktree-specific (F6), missing the shared `.zig-cache`
    // even at the same commit. `VERA_REPO_ROOT` is this Run step's own, not
    // cloned from `nix develop`'s, so dropNixTmpKeys keeps it cacheable.
    all_mod.addImport("repo_options", m.make("tests/repo_options.zig", &.{}));
    // One artifact, run as `unit_shards` processes side by side (zrunner's
    // `--shard`): its tests are serial within a process, and the whole was
    // the slowest run in `test` (60 s of 150 s, 2026-12-04).
    const all_test = b.addTest(.{ .name = "test_all", .root_module = all_mod, .test_runner = runner });
    all_step.dependOn(&all_test.step);
    // Reads the tree at test time: every file it can reach is an input, so a
    // no-op build reuses the result (globFiles re-runs configure for new files).
    var tree: std.ArrayList([]const u8) = .empty;
    for ([_][]const u8{ "lib", "src", "tools", "tests", "docs" }) |dir| tree.appendSlice(b.allocator, globFiles(b, dir, "")) catch @panic("OOM");
    tree.appendSlice(b.allocator, &.{ "build.zig", "build.zig.zon" }) catch @panic("OOM");
    const unit_step = b.step("test-unit", "Run tests/unit.zig, the cross-module claims, only");
    for (0..unit_shards) |k| {
        const all_run = b.addRunArtifact(all_test);
        all_run.addArgs(&.{ "--color=on", b.fmt("--shard={d}/{d}", .{ k, unit_shards }) });
        all_run.expectExitCode(0);
        if (results_dir) |dir| {
            all_run.addArg(b.fmt("--results={s}/test_all-{d}.tsv", .{ pathFromRoot(b, dir), k }));
            all_run.has_side_effects = true;
        }
        all_run.setEnvironmentVariable("VERA_REPO_ROOT", pathFromRoot(b, "."));
        dropNixTmpKeys(all_run);
        for (tree.items) |f| all_run.addFileInput(b.path(f));
        test_step.dependOn(&all_run.step);
        unit_step.dependOn(&all_run.step);
    }

    // LLVM: the self-hosted backend emits no coverage, so the fuzzer sees no PCs.
    const fuzz_test = b.addTest(.{ .name = "fuzz", .root_module = m.make("tests/fuzz.zig", &.{ .{ .name = "vera", .module = vera }, .{ .name = "exe", .module = byName(mods, "exe") }, .{ .name = "sim", .module = sim } }), .use_llvm = true });
    b.step("fuzz", "The in-process fuzz targets on the stock runner (`zig build fuzz --fuzz[=N]`: coverage-guided)").dependOn(&b.addRunArtifact(fuzz_test).step);

    const rng_ref = m.make("tests/rng_reference.zig", &.{.{ .name = "std_kernels", .module = std_kernels }});
    rng_ref.link_libc = true;
    rng_ref.addCSourceFile(.{ .file = b.path("tests/rng_reference.c"), .flags = &.{"-ffp-contract=off"} });
    const rng_run = testRun(b, "rng_reference", rng_ref, runner, results_dir);
    test_step.dependOn(&rng_run.step);
    b.step("test-rng", "Hold std_kernels.rng to the IEEE 1364 §17.9.3 C listing (tests/rng_reference.zig) only").dependOn(&rng_run.step);
    const rng_domains = b.addExecutable(.{ .name = "rng-domains", .root_module = m.make("tests/rng_reference.zig", &.{.{ .name = "std_kernels", .module = std_kernels }}) });
    for (0..46) |case| {
        const r = b.addRunArtifact(rng_domains);
        r.addArg(b.fmt("{d}", .{case}));
        r.expectExitCode(1);
        r.expectStdErrMatch(switch (case / 2) {
            6, 7, 9, 10, 12, 13, 21 => "error[E0816]: LRM 9.13.2: fractional or out-of-range",
            17, 18, 19, 22 => "error[E0816]: LRM 9.13.2: random uniform start shall be smaller than end",
            else => "error[E0816]: LRM 9.13.2: random distribution mean/df/stages shall be greater than zero",
        });
        test_step.dependOn(&r.step);
    }
    const probe = codegenProbe(b);
    test_step.dependOn(&probe.step);
    b.step("test-probe", "Hold tests/codegen_probe.zig's x86_64_v3 assembly to its `expect:` lines (tools/asm_probe.py)").dependOn(&probe.step);
    // ReleaseSafe: 10^5 exact expansions take minutes in Debug. glibc: the oracle must conform.
    if (target.result.isGnuLibC()) {
        const printf_ref = b.createModule(.{
            .root_source_file = b.path("tests/printf_reference.zig"),
            .target = target,
            .optimize = .ReleaseSafe,
            .link_libc = true,
            .imports = &.{.{ .name = "contract", .module = contract }},
        });
        const printf_run = testRun(b, "printf_reference", printf_ref, runner, results_dir);
        test_step.dependOn(&printf_run.step);
        b.step("test-printf", "Hold zCReal and the contract's formatC to glibc's snprintf (tests/printf_reference.zig) only").dependOn(&printf_run.step);
    }

    // VerA as ESPice calls it (research/plan/switch.md P12): the API, a
    // device linked under a dyn, loaded and evaluated.
    const ds_opts = b.addOptions();
    ds_opts.addOptionPath("gompute_math", b.dependency("gompute", .{}).module("math").root_source_file.?);
    const ds_mod = m.make("tests/downstream/espice.zig", &.{
        .{ .name = "comp", .module = byName(mods, "comp") },
        .{ .name = "link", .module = byName(mods, "link") },
        .{ .name = "dynlib", .module = byName(mods, "dynlib") },
        .{ .name = "repo_options", .module = m.make("tests/repo_options.zig", &.{}) },
    });
    ds_mod.addOptions("downstream_options", ds_opts);
    ds_mod.link_libc = target.result.os.tag == .linux; // `dynlib` needs glibc's loader.
    const ds_run = testRun(b, "downstream", ds_mod, runner, results_dir);
    ds_run.setEnvironmentVariable("VERA_REPO_ROOT", pathFromRoot(b, "."));
    dropNixTmpKeys(ds_run);
    ds_run.has_side_effects = true; // Reads lib/ and tests/ at run time and spawns zig.
    test_step.dependOn(&ds_run.step);
    b.step("test-downstream", "VerA as ESPice calls it: tests/downstream/espice.zig only").dependOn(&ds_run.step);

    const suite_mod = m.make("tests/suite.zig", &.{
        .{ .name = "vera", .module = vera },
        .{ .name = "frontend", .module = byName(mods, "frontend") },
        .{ .name = "exe", .module = byName(mods, "exe") },
        .{ .name = "zigbuild", .module = byName(mods, "zigbuild") },
    });
    // `suite_options`'s paths are read from the environment at run time,
    // not compiled in (R5, research/builds.md: see tests/suite_options.zig
    // and common.setSuiteEnv); the import stays the same name.
    suite_mod.addImport("suite_options", m.make("tests/suite_options.zig", &.{}));
    const suite_exe = b.addExecutable(.{ .name = "vera-suite", .root_module = suite_mod });
    // Generated inputs through every pass (tests/generators.zig).
    const gen_mod = m.make("tests/generators.zig", &.{
        .{ .name = "vera", .module = vera },
        .{ .name = "zigbuild", .module = byName(mods, "zigbuild") },
        .{ .name = "sim", .module = sim },
        .{ .name = "digital", .module = byName(mods, "digital") },
    });
    const gen_tests = testRun(b, "generators", gen_mod, runner, results_dir);
    test_step.dependOn(&gen_tests.step);
    const generators = b.addExecutable(.{ .name = "vera-generators", .root_module = gen_mod });
    all_step.dependOn(&generators.step);
    const gen_run = b.addRunArtifact(generators);
    _ = gen_run.addOutputDirectoryArg("generators");
    gen_run.expectExitCode(0);
    test_step.dependOn(&gen_run.step);
    const gen_step = b.step("test-generators", "Run the generated-input tables and tests (tests/generators.zig) only");
    gen_step.dependOn(&gen_run.step);
    gen_step.dependOn(&gen_tests.step);
    all_step.dependOn(&suite_exe.step);
    const suite_run = testRun(b, "suite", suite_mod, runner, results_dir);
    suite_run.has_side_effects = true; // reads tests/conformance at test time
    common.setSuiteEnv(b, suite_run);
    test_step.dependOn(&suite_run.step);
    b.step("test-suite", "Run the fixture runner's own tests (tests/suite.zig) only").dependOn(&suite_run.step);

    const check = b.step("check", "The pre-commit tier: type-check every root without emitting a binary, and `zig fmt --check` (`--watch -fincremental`: the edit loop)");
    check.dependOn(&fmt.step);
    // RL1-RL14 (tools/layout.py): the path table and the layout rules; its plants prove each rule fires.
    for ([_][]const []const u8{ &.{ "python3", "-I", "tools/layout.py", ".", "--check" }, &.{ "python3", "-I", "tools/layout.py", "selftest" } }) |argv| {
        const run = b.addSystemCommand(argv);
        run.addFileInput(b.path("tools/layout.py"));
        run.has_side_effects = true; // reads `git ls-files` and the tree
        check.dependOn(&run.step);
    }
    for ([_]*Module{ exe.root_module, other_exe.root_module, suite_mod }) |r| {
        check.dependOn(&b.addExecutable(.{ .name = "check", .root_module = r, .use_llvm = false }).step);
    }
    for (mods) |mod| {
        const c = b.addTest(.{ .name = "check", .root_module = testRoot(b, mod), .test_runner = runner, .use_llvm = false });
        check.dependOn(&c.step);
        // The edit loop watches one module's root instead of all 38 (R4,
        // research/builds.md): `zig build check-<module> --watch
        // -fincremental --cache-dir .zig-cache-watch` holds that root's
        // compiler processes (0.14-0.56 GB) instead of every root's (6.4-6.5
        // GB). The plain `check` above stays the pre-commit gate.
        b.step(b.fmt("check-{s}", .{mod.name}), b.fmt("Type-check the {s} module root only, for the edit loop (--watch -fincremental)", .{mod.name})).dependOn(&c.step);
    }
    for ([_]*Module{ exe.root_module, osdi_mod, all_mod, suite_mod, gen_mod, ds_mod }) |r| {
        check.dependOn(&b.addTest(.{ .name = "check", .root_module = r, .test_runner = runner, .use_llvm = false }).step);
    }
    return .{ .suite_exe = suite_exe, .check = check };
}

/// `test-probe`'s probe of emitted code (research/plan/switch.md P16):
/// `tests/bench/diode.va`, `addc.va` and `card.va` through `next --emit-zig`, their strict `eval`
/// (and `diode.va` once more versioned, `diode_fast`),
/// compiled by `tests/codegen_probe_device.zig` for the probe's target and
/// held to that file's `expect:` lines. Called once `next` exists.
pub fn addDeviceProbe(g: Graph, next: *Build.Step.Compile) void {
    const b = g.b;
    var devices: [4]Build.LazyPath = undefined;
    for (&devices, [4][]const u8{ "diode", "addc", "card", "diode" }, [4]bool{ true, true, true, false }, 0..) |*device, name, strict, k| {
        const gen = b.addRunArtifact(next);
        gen.addArgs(&.{"--emit-zig"});
        if (strict) gen.addArg("--strict-units");
        gen.addArg("-I");
        gen.addDirectoryArg2(b.path("tests/conformance/tests/include"), .{});
        gen.addFileArg(b.path(b.fmt("tests/bench/{s}.va", .{name})));
        gen.addArg("-o");
        device.* = gen.addOutputFileArg2(b.fmt("{s}{d}.zig", .{ name, k }), .{});
    }
    const target = probeTarget(b);
    const mods = defineModules(b, target, false);
    const kernel_imports: []const Import = &.{ .{ .name = "contract", .module = byName(mods, "contract") }, .{ .name = "std_kernels", .module = byName(mods, "std_kernels") } };
    const obj = b.addObject(.{ .name = "codegen_probe_device", .root_module = b.createModule(.{
        .root_source_file = b.path("tests/codegen_probe_device.zig"),
        .target = target,
        .optimize = .fast,
        .strip = true,
        .imports = &.{
            kernel_imports[0],
            kernel_imports[1],
            .{ .name = "device", .module = b.createModule(.{ .root_source_file = devices[0], .target = target, .optimize = .fast, .imports = kernel_imports }) },
            .{ .name = "device_addc", .module = b.createModule(.{ .root_source_file = devices[1], .target = target, .optimize = .fast, .imports = kernel_imports }) },
            .{ .name = "device_card", .module = b.createModule(.{ .root_source_file = devices[2], .target = target, .optimize = .fast, .imports = kernel_imports }) },
            .{ .name = "device_fast", .module = b.createModule(.{ .root_source_file = devices[3], .target = target, .optimize = .fast, .imports = kernel_imports }) },
        },
    }) });
    const run = b.addSystemCommand(&.{"python3"});
    run.addFileArg(b.path("tools/asm_probe.py"));
    run.addFileArg(b.path("tests/codegen_probe_device.zig"));
    run.addFileArg(obj.getEmittedAsm());
    run.expectExitCode(0);
    b.top_level_steps.get("test-probe").?.step.dependOn(&run.step);
    g.all_step.dependOn(&obj.step);
}

// ---- private ----

/// A run of the generating vera on `src` (build-root relative). Cached, vera
/// runs from a fixed copy under zig-out/gen named by a plain string, so the Run's
/// hash covers the arguments, `src`'s contents and its `include`s but not
/// vera's binary: a compiler edit leaves every generated device, and every
/// object built from it, cached. Rebuild them after a codegen change with
/// `-Dva-cache=false`.
/// `tests/codegen_probe.zig` as x86_64_v3 ReleaseFast assembly, judged by
/// `tools/asm_probe.py` against the file's `expect:` lines (after its
/// selftest: a judge that passes everything proves nothing). The target is
/// fixed, so every host checks the same instructions.
fn codegenProbe(b: *Build) *Run {
    const target = probeTarget(b);
    const mods = defineModules(b, target, false);
    const obj = b.addObject(.{ .name = "codegen_probe", .root_module = b.createModule(.{
        .root_source_file = b.path("tests/codegen_probe.zig"),
        .target = target,
        .optimize = .fast,
        .strip = true,
        .imports = &.{.{ .name = "std_kernels", .module = byName(mods, "std_kernels") }},
    }) });
    const selftest = b.addSystemCommand(&.{"python3"});
    selftest.addFileArg(b.path("tools/asm_probe.py"));
    selftest.addArg("selftest");
    selftest.expectExitCode(0);
    const run = b.addSystemCommand(&.{"python3"});
    run.addFileArg(b.path("tools/asm_probe.py"));
    run.addFileArg(b.path("tests/codegen_probe.zig"));
    run.addFileArg(obj.getEmittedAsm());
    run.expectExitCode(0);
    run.step.dependOn(&selftest.step);
    return run;
}

/// The probes' fixed target, so every host checks the same instructions.
fn probeTarget(b: *Build) Build.ResolvedTarget {
    return b.resolveTargetQuery(.{ .cpu_arch = .x86_64, .os_tag = .linux, .cpu_model = .{ .explicit = &std.Target.x86.cpu.x86_64_v3 } });
}
