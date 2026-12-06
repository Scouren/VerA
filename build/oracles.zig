//! The oracles that hold the new pipeline to itself, each a test root
//! under `tests/` (research/plan/transition.md §2), over `vera`: `golden`
//! (every fixture's runs against a snapshot), `test-exe-native`, `test-float`,
//! `test-format`, `measure` against `tests/baseline/`, `rtlil-equiv`,
//! `bench-run`, `exe-run`, `test-vdev-run`, `test-check-race`, the DV0 benches and
//! `doctest` (`driverOracles`), and:
//! `test-air-passes` (the Air passes against Air's interpreter over
//! generated programs; `-Dfull-oracles` runs the nightly's full sweep),
//! `test-air-ref`, `test-kernels-ref` and `kernels-targets` (the f128
//! reference, lane = scalar, no optional contraction), `test-link-jobs`
//! (1 job = N jobs), `test-vpi-value` (Table 12-4 text against its recorded
//! digests), and `test-devices` (every fixture's device against itself,
//! its versioned twin and the host-only relation; `golden-devices` holds
//! its digests to a snapshot). `build.zig` calls `add` once.
//!
//! Contents:
//! - `pub fn add(g: Graph) void`

const std = @import("std");
const common = @import("common.zig");
const Build = std.Build;
const Graph = common.Graph;
const byName = common.byName;
const pathFromRoot = common.pathFromRoot;
const testRun = common.testRun;
const setSuiteEnv = common.setSuiteEnv;

/// Adds the oracles' steps.
pub fn add(g: Graph) void {
    const b = g.b;
    const mods = g.mods;
    // `fixture_root`/`repo_root` are not here (R5, research/builds.md): a
    // worktree-specific absolute path baked in by `addOption` misses the
    // shared cache in every other worktree. `repo_env.zig` reads them from
    // the environment at run time; `setSuiteEnv` sets it on every diff Run
    // step below.
    const repo_env = g.m.make("tests/env.zig", &.{});
    const o = b.addOptions();
    // The merge tier runs a generated-program oracle at a size inside its
    // budget; the nightly passes `-Dfull-oracles` for the whole sweep.
    const full_oracles = b.option(bool, "full-oracles", "test-air-passes, test-float: the nightly's full sweeps (10^4 programs x 10^3 points; every fixture) instead of the merge tier's") orelse false;
    o.addOption(bool, "full_oracles", full_oracles);
    o.addOption([]const u8, "codegen_filter", b.option([]const u8, "codegen-filter", "test-devices: only the fixtures whose path holds one of these `|`-separated substrings") orelse "");
    o.addOption(bool, "codegen_keep", b.option(bool, "codegen-keep", "test-devices: keep the built devices under zig-out/codegen-work-<pid>") orelse false);
    const golden_record = b.option([]const u8, "codegen-golden-record", "test-devices, golden-devices: write each built fixture's golden digest (its strict device's values) to this file") orelse "";
    const golden_against = b.option([]const u8, "codegen-golden-against", "test-devices, golden-devices: fail each built fixture whose golden digest is missing from, or differs from, this file") orelse "";
    o.addOption([]const u8, "codegen_golden_record", golden_record);
    o.addOption([]const u8, "codegen_golden_against", golden_against);
    o.addOption([]const u8, "vpi_value_record", b.option([]const u8, "vpi-value-record", "test-vpi-value: write the text's digest per string format (and toReal) to this file instead of holding it to one") orelse "");
    o.addOption([]const u8, "vpi_value_against", b.option([]const u8, "vpi-value-against", "test-vpi-value: hold each format's digest to this file (default tests/vpi_value.sha256)") orelse "tests/vpi_value.sha256");
    o.addOption(bool, "codegen_gate", b.option(bool, "codegen-gate", "test-devices: G0's F7/F8 gate against tests/baseline/{text,build}-old.tsv: fail on a device over 1.5x its old text or over 1 MiB, a total over half the old, a build total over the old, a batch build over 10 s") orelse false);
    // R2, research/builds.md: a directory per Zig store path (the flake's
    // `ZIG_GLOBAL_CACHE_DIR`), not this worktree's, so unlike the R5 fields
    // above this one is safe to compile in: every worktree on that store
    // path gets the same string and so the same cache key. Null (the
    // variable unset, outside `nix develop`) leaves every batch uncached,
    // today's behaviour.
    const default_codegen_cache = if (b.graph.environ_map.get("ZIG_GLOBAL_CACHE_DIR")) |dir| b.fmt("{s}/vera-codegen", .{dir}) else null;
    o.addOption(?[]const u8, "codegen_cache", b.option([]const u8, "codegen-cache", "test-devices: the built libraries' cache directory (default $ZIG_GLOBAL_CACHE_DIR/vera-codegen)") orelse default_codegen_cache);
    // test-devices builds devices that import std_kernels, which imports Gompute's math.
    o.addOptionPath("gompute_math", b.dependency("gompute", .{}).module("math").root_source_file.?);
    // `libc`: the root loads libraries (`dynlib` needs glibc on Linux).
    // `emit_zig`: fixtures whose `vera --emit-zig` text the root reads from
    // the directory `oracle_options.emitted`, as `<stem>.zig`.
    // test-vpi-value's library: `lib/vpi/value_text.zig` alone (no export).
    const value_text = g.m.make("lib/vpi/value_text.zig", &.{
        .{ .name = "vpi_user", .module = byName(mods, "vpi_user") },
        .{ .name = "std_sim", .module = byName(mods, "std_sim") },
    });
    // What a step reads at run time, beyond its binary and environment:
    // `reads` (single files). `.side_effects` marks a step whose reads are
    // not all declared (it reruns every time).
    const Tree = enum { none, side_effects };
    const Diff = struct { step: []const u8, root: []const u8, what: []const u8, imports: []const []const u8, libc: bool = false, emit_zig: []const []const u8 = &.{}, tree: Tree = .none, reads: []const []const u8 = &.{} };
    const diffs = [_]Diff{
        .{ .step = "test-air-passes", .root = "tests/air_passes.zig", .what = "the Air passes (Interval, Float, Setup) against Air's interpreter over generated programs", .imports = &.{ "air", "intern_pool", "vams" } },
        .{ .step = "test-vpi-value", .root = "tests/vpi_value.zig", .what = "lib/vpi's Table 12-4 text on seeded random four-state values in every string format, held to tests/vpi_value.sha256", .imports = &.{ "value_text", "vpi_user" }, .libc = true, .reads = &.{"tests/vpi_value.sha256"} },
        .{ .step = "test-devices", .root = "tests/devices.zig", .what = "every fixture's device built and run: against itself (revert, central difference, contract.validate), its versioned twin (bit for bit outside the box) and the host-only relation (a write to a non-card row changes nothing)", .imports = &.{ "sema", "air", "intern_pool", "vams", "codegen", "link", "dynlib", "contract" }, .libc = true, .tree = .side_effects },
        .{ .step = "test-air-ref", .root = "tests/air_ref.zig", .what = "Air's interpreter against the f128 reference (exp, pow, tan, log10) and structured control against independent models", .imports = &.{ "air", "intern_pool" } },
        .{ .step = "test-link-jobs", .root = "tests/link_jobs.zig", .what = "link.File.flush at 1 job and at N: the same stripped bytes, the same failure texts, every export resolved", .imports = &.{ "link", "dynlib", "contract" }, .libc = true, .emit_zig = &.{ "tests/osdi/resistor.va", "tests/osdi/diode.va", "tests/osdi/mixed.va" }, .tree = .side_effects },
    };
    for (diffs) |d| {
        const imports = b.allocator.alloc(Build.Module.Import, d.imports.len) catch @panic("OOM");
        for (imports, d.imports) |*i, name| i.* = .{ .name = name, .module = if (std.mem.eql(u8, name, "value_text")) value_text else byName(mods, name) };
        const mod = g.m.make(d.root, imports);
        if (d.libc and g.m.target.result.os.tag == .linux) mod.link_libc = true;
        const opts = if (d.emit_zig.len == 0) o else emitted: {
            const own = b.addOptions();
            const wf = b.addWriteFiles();
            for (d.emit_zig) |va| {
                const run = b.addRunArtifact(g.exe);
                run.addArgs(&.{ "--emit-zig", "-o" });
                const out = run.addOutputFileArg("device.zig");
                run.addFileArg(b.path(va));
                run.expectExitCode(0);
                // Warnings (W0650, ...) are the compiler's business, not this oracle's.
                _ = run.captureStdErr(.{});
                _ = wf.addCopyFile(out, b.fmt("{s}.zig", .{std.fs.path.stem(va)}));
            }
            own.addOptionPathDirectory("emitted", wf.getDirectory());
            own.addOptionPath("gompute_math", b.dependency("gompute", .{}).module("math").root_source_file.?);
            break :emitted own;
        };
        mod.addOptions("oracle_options", opts);
        mod.addImport("env", repo_env);
        if (std.mem.eql(u8, d.step, "test-devices")) mod.addImport("scratch_device", scratchDevice(g));
        const r = testRun(b, d.step, mod, g.runner, g.results_dir);
        setSuiteEnv(b, r);
        // A cache keyed on its declared inputs (AGENTS.md, Builds): the
        // unaffected steps of a gate come from the cache.
        switch (d.tree) {
            .none => {},
            // test-devices and test-link-jobs spawn `zig`, which reads its
            // own lib/ and writes caches no step declares.
            .side_effects => r.has_side_effects = true,
        }
        for (d.reads) |f| r.addFileInput(b.path(f));
        const step = b.step(d.step, d.what);
        step.dependOn(&r.step);
        if (std.mem.eql(u8, d.step, "test-devices")) {
            codegenHosts(g, step);
            benchFast(g);
            // P5b: the same run, held to (or recording) a snapshot of every
            // device's digest; one of the two options is required.
            const gd = b.step("golden-devices", "test-devices with its digests recorded (-Dcodegen-golden-record=FILE) or held to a recording (-Dcodegen-golden-against=FILE)");
            if ((golden_record.len == 0) == (golden_against.len == 0)) gd.dependOn(&b.addFail("golden-devices needs exactly one of -Dcodegen-golden-record=FILE and -Dcodegen-golden-against=FILE").step);
            gd.dependOn(&r.step);
        }
    }
    const kt = b.step("kernels-targets", "std_kernels built for x86_64, aarch64, NVPTX and AMDGCN, its f64 math and the strict family's kernels held to no optional contraction on each, the Fast family's to the fast flags");
    kernelTargets(b, kt);
    // kernels-ref: the kernels' oracles that outlive lib/std/kernels (research/plan/switch.md P8b).
    const kref = g.m.make("tests/kernels_ref.zig", &.{
        .{ .name = "std_kernels", .module = byName(mods, "std_kernels") },
        .{ .name = "contract", .module = byName(mods, "contract") },
        .{ .name = "gompute_math", .module = b.dependency("gompute", .{}).module("math") },
        .{ .name = "sema", .module = byName(mods, "sema") },
        .{ .name = "air", .module = byName(mods, "air") },
    });
    const kref_run = testRun(b, "test-kernels-ref", kref, g.runner, g.results_dir);
    const kref_step = b.step("test-kernels-ref", "Fold equals device, each library function inside Interval.libErr, and Gompute's vector exp/log/pow lane for lane against the scalar call; kernels-targets");
    kref_step.dependOn(&kref_run.step);
    kref_step.dependOn(kt);
    driverOracles(g, full_oracles);
}

// ---- private ----

/// The contract's behavioural hosts (`tests/host/*_host.zig`) run on the
/// devices of their fixtures (`test-devices`, and `test` where `in_test`).
fn codegenHosts(g: Graph, step: *Build.Step) void {
    const b = g.b;
    // `in_test`: also in `test` (a host a former ruling of the old differential gate named;
    // research/baseline/rulings.tsv counts them).
    const Host = struct { host: []const u8, va: []const u8, in_test: bool = false };
    const hosts = [_]Host{
        .{ .host = "tests/host/integer_param_host.zig", .va = "tests/conformance/tests/verilog-a/ch03_data_types/integer_param_low32.va" },
        .{ .host = "tests/host/say_int_host.zig", .va = "tests/host/say_int.va" },
        .{ .host = "tests/host/buffer_loop_host.zig", .va = "tests/host/buffer_loop.va", .in_test = true },
        .{ .host = "tests/host/buffer_lanes_host.zig", .va = "tests/host/buffer_lanes.va", .in_test = true },
        .{ .host = "tests/host/status_int_host.zig", .va = "tests/host/status_int.va" },
        .{ .host = "tests/host/q_only_latch_host.zig", .va = "tests/host/q_only_latch.va", .in_test = true },
        .{ .host = "tests/host/ac_stim_host.zig", .va = "tests/conformance/tests/verilog-a/ch04_expressions/ac_stim_dynamic_magnitude.va", .in_test = true },
        .{ .host = "tests/host/status_host.zig", .va = "tests/conformance/tests/verilog-a/ch09_system_tasks/status_ops.va", .in_test = true },
        .{ .host = "tests/host/noise_psd_host.zig", .va = "tests/host/noise_psd.va" },
        .{ .host = "tests/host/state_query_host.zig", .va = "tests/host/state_query.va" },
        .{ .host = "tests/host/block_param_derive_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/named_block_local_by_hierarchical_name.va", .in_test = true },
        .{ .host = "tests/host/ac_stim_quadrature_host.zig", .va = "tests/conformance/tests/verilog-a/ch04_expressions/ac_stim_quadrature.va", .in_test = true },
        .{ .host = "tests/host/absdelay_ac_reference_host.zig", .va = "tests/conformance/tests/verilog-a/ch04_expressions/absdelay_ac_phase.va", .in_test = true },
        .{ .host = "tests/host/absdelay_ac_phase_host.zig", .va = "tests/conformance/tests/verilog-a/ch04_expressions/absdelay_ac_phase.va", .in_test = true },
        .{ .host = "tests/host/subckt_instances_host.zig", .va = "tests/host/subckt_instances.va", .in_test = true },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_fixed.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_dynamic.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_controls.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_body_controls.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_body_index_controls.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_body_function_controls.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_body_effect_controls.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_body_precomputed_controls.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_body_clog2_controls.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_body_array_controls.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_body_context_controls.va" },
        .{ .host = "tests/host/timer_host.zig", .va = "tests/conformance/tests/verilog-a/ch05_analog_behavior/timer_body_constant_effect_controls.va" },
    };
    const names = [_][]const u8{ "sema", "air", "intern_pool", "vams", "codegen" };
    var imports: [names.len]Build.Module.Import = undefined;
    for (&imports, names) |*i, n| i.* = .{ .name = n, .module = byName(g.mods, n) };
    const gen = b.addExecutable(.{ .name = "codegen-device", .root_module = g.m.make("tests/devices/device_gen.zig", &imports) });
    for (hosts) |h| {
        const run = b.addRunArtifact(gen);
        run.addFileArg(b.path(h.va));
        run.addArg(pathFromRoot(b, "tests/conformance/tests/include"));
        const device = b.createModule(.{
            .root_source_file = run.addOutputFileArg("device.zig"),
            .target = g.m.target,
            .optimize = g.m.optimize,
            .imports = &.{
                .{ .name = "contract", .module = byName(g.mods, "contract") },
                .{ .name = "std_kernels", .module = byName(g.mods, "std_kernels") },
            },
        });
        const host = g.m.make(h.host, &.{
            .{ .name = "contract", .module = byName(g.mods, "contract") },
            .{ .name = "device", .module = device },
        });
        const run_host = testRun(b, b.fmt("codegen-{s}-{s}", .{ std.fs.path.stem(h.host), std.fs.path.stem(h.va) }), host, g.runner, g.results_dir);
        step.dependOn(&run_host.step);
        if (h.in_test) g.test_step.dependOn(&run_host.step);
    }
}

/// `bench-fast`: `tests/bench_fast.zig` over the new devices of
/// `tests/bench/*.va`, ReleaseFast as a device is: strict against fast-math
/// evaluation time (AGENTS.md: a speed claim cites a benchmark).
fn benchFast(g: Graph) void {
    const b = g.b;
    const names = [_][]const u8{ "sema", "air", "intern_pool", "vams", "codegen" };
    var imports: [names.len]Build.Module.Import = undefined;
    for (&imports, names) |*i, n| i.* = .{ .name = n, .module = byName(g.mods, n) };
    const gen = b.addExecutable(.{ .name = "bench-device", .root_module = g.m.make("tests/devices/device_gen.zig", &imports) });
    const gompute_math = b.dependency("gompute", .{ .optimize = .ReleaseFast }).module("math");
    const contract = b.createModule(.{ .root_source_file = b.path("lib/std/contract.zig"), .target = g.m.target, .optimize = .ReleaseFast, .imports = &.{
        .{ .name = "gompute_math", .module = gompute_math },
    } });
    const kernels = b.createModule(.{ .root_source_file = b.path("lib/std/kernels.zig"), .target = g.m.target, .optimize = .ReleaseFast, .imports = &.{
        .{ .name = "contract", .module = contract },
        .{ .name = "gompute_math", .module = gompute_math },
    } });
    const root = b.createModule(.{ .root_source_file = b.path("tests/bench_fast.zig"), .target = g.m.target, .optimize = .ReleaseFast, .imports = &.{
        .{ .name = "contract", .module = contract },
        .{ .name = "std_kernels", .module = kernels },
    } });
    for ([_][]const u8{ "diode", "mosfet", "abs", "tanh_amp", "mos_exp" }) |name| for ([_][]const u8{ "", "_v" }) |side| {
        const run = b.addRunArtifact(gen);
        run.addFileArg(b.path(b.fmt("tests/bench/{s}.va", .{name})));
        run.addArg(pathFromRoot(b, "tests/conformance/tests/include"));
        const out = run.addOutputFileArg("device.zig");
        if (side.len != 0) run.addArg("versioned");
        root.addImport(b.fmt("{s}{s}", .{ name, side }), b.createModule(.{
            .root_source_file = out,
            .target = g.m.target,
            .optimize = .ReleaseFast,
            .imports = &.{
                .{ .name = "contract", .module = contract },
                .{ .name = "std_kernels", .module = kernels },
            },
        }));
    };
    const exe = b.addExecutable(.{ .name = "bench-fast", .root_module = root });
    const step = b.step("bench-fast", "Strict against fast-math device evaluation time held to every versioned device faster than strict, tolerance 0 (tests/bench/*.va, ReleaseFast, median and least of 301 runs)");
    step.dependOn(&b.addRunArtifact(exe).step);
}

/// test-devices' scratch-array device (`codegen.examples.stack`, the
/// bsource.va stack of docs/ARCHITECTURE.md decision 10), written by a generator so the
/// oracle compiles it and holds it to `Air.interp`.
fn scratchDevice(g: Graph) *Build.Module {
    const b = g.b;
    const gen = b.addExecutable(.{ .name = "codegen-scratch", .root_module = g.m.make("tests/devices/scratch_gen.zig", &.{
        .{ .name = "codegen", .module = byName(g.mods, "codegen") },
        .{ .name = "intern_pool", .module = byName(g.mods, "intern_pool") },
        .{ .name = "air", .module = byName(g.mods, "air") },
    }) });
    const run = b.addRunArtifact(gen);
    return b.createModule(.{
        .root_source_file = run.addOutputFileArg("scratch_device.zig"),
        .target = g.m.target,
        .optimize = g.m.optimize,
        .imports = &.{
            .{ .name = "contract", .module = byName(g.mods, "contract") },
            .{ .name = "std_kernels", .module = byName(g.mods, "std_kernels") },
        },
    });
}

/// `tests/kernels_targets.zig` for each device target, ReleaseFast
/// as a device is: every exported kernel built, and the `f64` math's LLVM IR
/// grepped for optional contraction (exit 1: none). The grep's own canary,
/// an optimized-mode `a * b + c`, must be found on each target, so a pattern
/// that misses a target's spelling fails instead of passing everything.
fn kernelTargets(b: *Build, step: *Build.Step) void {
    const targets = [_]std.Target.Query{
        .{ .cpu_arch = .x86_64, .os_tag = .linux, .cpu_model = .{ .explicit = &std.Target.x86.cpu.x86_64_v3 } },
        .{ .cpu_arch = .aarch64, .os_tag = .linux },
        .{ .cpu_arch = .nvptx64, .os_tag = .cuda, .cpu_model = .{ .explicit = &std.Target.nvptx.cpu.sm_80 } },
        .{ .cpu_arch = .amdgcn, .os_tag = .amdhsa, .cpu_model = .{ .explicit = &std.Target.amdgcn.cpu.gfx1100 } },
    };
    const gompute_math = b.dependency("gompute", .{}).module("math");
    for (targets) |q| {
        const t = b.resolveTargetQuery(q);
        const contract = b.createModule(.{ .root_source_file = b.path("lib/std/contract.zig"), .target = t, .optimize = .ReleaseFast, .imports = &.{
            .{ .name = "gompute_math", .module = gompute_math },
        } });
        const kernels = b.createModule(.{ .root_source_file = b.path("lib/std/kernels.zig"), .target = t, .optimize = .ReleaseFast, .imports = &.{
            .{ .name = "contract", .module = contract },
            .{ .name = "gompute_math", .module = gompute_math },
        } });
        // `family`: the generic kernels over the strict reference family;
        // `fast`: over its `Fast` twin, which must carry the fast flags.
        const Part = enum { all, math, family, fast, control };
        for ([_]Part{ .all, .math, .family, .fast, .control }) |part| {
            const o = b.addOptions();
            o.addOption(bool, "math_only", part == .math);
            o.addOption(bool, "control", part == .control);
            o.addOption(bool, "family_only", part == .family or part == .fast);
            o.addOption(bool, "fast", part == .fast);
            const root = b.createModule(.{ .root_source_file = b.path("tests/kernels_targets.zig"), .target = t, .optimize = .ReleaseFast, .imports = &.{
                .{ .name = "std_kernels", .module = kernels },
                .{ .name = "contract", .module = contract },
            } });
            root.addOptions("kernels_targets_options", o);
            const obj = b.addObject(.{ .name = b.fmt("kernels-{s}-{s}", .{ @tagName(q.cpu_arch.?), @tagName(part) }), .root_module = root });
            if (part == .all) {
                step.dependOn(&obj.step);
                continue;
            }
            // What Zig hands LLVM: no `llvm.fmuladd` and no `contract`/`fast`
            // flag, on every target: contraction each target may or may not
            // do. An explicit `@mulAdd` (`llvm.fma`) rounds once everywhere
            // and is allowed (docs/ARCHITECTURE.md decision 8).
            const ir = b.addSystemCommand(&.{ "grep", "-Eq", "fmuladd|(fadd|fsub|fmul|fdiv|fneg)[a-z ]* (contract|fast)" });
            ir.addFileArg(obj.getEmittedLlvmIr());
            ir.expectExitCode(if (part == .control or part == .fast) 0 else 1);
            step.dependOn(&ir.step);
        }
    }
}

/// The driver's oracles over `g.exe` (`vera`): `golden`, `test-exe-native`, `test-float`, `test-format`,
/// `measure`, the DV0 benches and `doctest`, and the exe/vdev/bench/check-race runs.
fn driverOracles(g: Graph, full_oracles: bool) void {
    const b = g.b;
    const vera = g.exe;

    // `fixture_root`/`repo_root` are not compiled in (R5, research/builds.md):
    // `tests/env.zig` reads them from the environment,
    // which `setSuiteEnv` sets on every Run step below that needs them.
    const repo_env = g.m.make("tests/env.zig", &.{});
    // golden and test-exe-native: vera over the corpus, as child processes.
    const o = b.addOptions();
    o.addOptionPath("vera_exe", vera.getEmittedBin());
    // tests/golden/device.zig builds hosts over std_kernels, which imports Gompute's math.
    o.addOptionPath("gompute_math", b.dependency("gompute", .{}).module("math").root_source_file.?);
    // A VPI fixture's application links the new pipeline's library
    // (golden/vpi.zig); `zig` comes from `setSuiteEnv`.
    o.addOptionPath("vpi_lib", g.vpi_lib.getEmittedBin());
    o.addOption([]const u8, "filter", b.option([]const u8, "golden-filter", "golden, test-exe-native, test-vdev-run: only the fixtures whose path holds this (`|` between alternatives)") orelse "");
    o.addOption(u32, "jobs", b.option(u32, "golden-jobs", "golden, test-exe-native: fixtures run at once (default 4; the machine is shared)") orelse 4);
    o.addOption(u32, "j1_sample", b.option(u32, "golden-j1", "golden against a snapshot: also run this many of the harness row's fixtures at -j1 and hold the bytes to -jN's (default 200)") orelse 200);
    // rtlil-equiv's judge (tests/golden/yosys.zig): required, never skipped.
    o.addOption([]const u8, "yosys", b.option([]const u8, "yosys", "rtlil-equiv: the Yosys executable (default `yosys` on PATH, as `nix develop .#external` has it)") orelse "yosys");
    // `zig build golden` (research/plan/switch.md P5a): every row below
    // writes or is held to a snapshot of vera's runs.
    const golden_record = b.option([]const u8, "golden-record", "golden: write every fixture's vera runs (the five rows) under DIR (keep it under .zig-cache/vera-golden/)");
    const golden_against = b.option([]const u8, "golden-against", "golden: hold every fixture's vera runs to the snapshot under DIR");
    o.addOption(?[]const u8, "golden_record", golden_record);
    o.addOption(?[]const u8, "golden_against", golden_against);
    // The harness line itself, then the `.v` backends' runs
    // (old-final:docs/rewrite/digital.md): the same fixtures with `--run` swapped for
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
        const mod = g.m.make("tests/golden.zig", &.{});
        mod.addOptions("golden_options", o);
        mod.addOptions("v_options", vo);
        mod.addImport("env", repo_env);
        const r = testRun(b, if (native) "test-exe-native" else b.fmt("golden-{s}", .{row.name}), mod, g.runner, g.results_dir);
        setSuiteEnv(b, r);
        r.has_side_effects = true; // Reads the fixture tree and the snapshot, runs vera.
        if (native) {
            r.addFileInput(b.path("tests/exe_native.xfail"));
            b.step("test-exe-native", "Every .v fixture's (and tests/exe_native/'s) vera --emit-exe binary run with its native step and with the interpreter alone (VERA_INTERPRET=1), byte for byte, against tests/exe_native.xfail").dependOn(&r.step);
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
    const launcher = b.addExecutable(.{ .name = "measure-spawn", .root_module = g.m.make("tests/measure_spawn.zig", &.{}) });
    mo.addOptionPath("launcher", launcher.getEmittedBin());
    const measure_mod = g.m.make("tests/measure.zig", &.{});
    measure_mod.addOptions("golden_options", o);
    measure_mod.addOptions("measure_options", mo);
    measure_mod.addImport("env", repo_env);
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
    for (&float_imports, [_][]const u8{ "vera", "air", "codegen", "intern_pool", "vams", "sema" }) |*i, n| i.* = .{ .name = n, .module = byName(g.mods, n) };
    const float_mod = g.m.make("tests/float.zig", &float_imports);
    float_mod.addOptions("float_options", fo);
    float_mod.addImport("env", repo_env);
    const float_run = testRun(b, "test-float", float_mod, g.runner, g.results_dir);
    setSuiteEnv(b, float_run);
    float_run.has_side_effects = true; // Reads the fixture tree.
    float_run.addFileInput(b.path("tests/float.xfail"));
    b.step("test-float", "Every unit's float verdict against its certificate: a .strict unit has a witness input (or a float.xfail line), a proved one survives 1,000 falsification points in its box (a sample; -Dfull-oracles: every fixture)").dependOn(&float_run.step);
    g.test_step.dependOn(&float_run.step);

    // rtlil-equiv: tests/rtlil's RTLIL held Yosys-equivalent to the recorded text.
    const eq_mod = g.m.make("tests/rtlil_equiv.zig", &.{});
    eq_mod.addOptions("golden_options", o);
    eq_mod.addImport("env", repo_env);
    const eq = testRun(b, "rtlil-equiv", eq_mod, g.runner, g.results_dir);
    setSuiteEnv(b, eq);
    eq.has_side_effects = true; // Runs vera and Yosys.
    b.step("rtlil-equiv", "tests/rtlil through vera --emit-rtlil, held equivalent to tests/rtlil/*.expected.il by Yosys (required: `nix develop .#external`), and planted faults caught").dependOn(&eq.step);
    // Needs Yosys: the README's external gate line runs it.

    // §12: concurrent --check runs of one model in one directory.
    const race_mod = g.m.make("tests/check_race.zig", &.{});
    race_mod.addOptions("golden_options", o);
    race_mod.addImport("env", repo_env);
    const race = testRun(b, "test-check-race", race_mod, g.runner, g.results_dir);
    setSuiteEnv(b, race); // VERA_REPO_ROOT: the checkout's lib/std/contract.zig
    race.has_side_effects = true; // Spawns vera, which spawns zig.
    b.step("test-check-race", "Eight concurrent `vera --emit-zig --check` runs of one model in one directory all succeed (ESPice's race: each invocation its own scratch)").dependOn(&race.step);

    // bench-run: `vera --run` over hand-derived benches (old-final:docs/rewrite/exe.md).
    const bench_mod = g.m.make("tests/bench_run.zig", &.{});
    bench_mod.addOptions("golden_options", o);
    const bench = testRun(b, "bench-run", bench_mod, g.runner, g.results_dir);
    bench.has_side_effects = true; // Spawns vera, which spawns zig.
    b.step("bench-run", "vera --run on a swept and re-carded resistor: every transcript line against Ohm's law").dependOn(&bench.step);

    // test-format: every literal $swrite conversion, generated, through
    // vera --run (tests/format.zig), held to
    // tests/format.sha256. Its own step: 27 devices, minutes.
    const fmt_o = b.addOptions();
    fmt_o.addOption([]const u8, "filter", b.option([]const u8, "format-filter", "test-format: only these modules (`|` between numbers)") orelse "");
    fmt_o.addOption([]const u8, "record", b.option([]const u8, "format-record", "test-format: write each module's digest (status, stdout, stderr, files) to this file instead of holding it to one") orelse "");
    fmt_o.addOption([]const u8, "against", b.option([]const u8, "format-against", "test-format: hold each module's digest to this file (default tests/format.sha256)") orelse "tests/format.sha256");
    const format_mod = g.m.make("tests/format.zig", &.{});
    format_mod.addOptions("golden_options", o);
    format_mod.addOptions("format_options", fmt_o);
    format_mod.addImport("env", repo_env);
    const format_run = testRun(b, "test-format", format_mod, g.runner, g.results_dir);
    setSuiteEnv(b, format_run);
    format_run.has_side_effects = true; // Spawns vera, which spawns zig.
    b.step("test-format", "Every literal $swrite conversion (tests/format_gen.zig) through vera --run, held to tests/format.sha256").dependOn(&format_run.step);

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
    const exe_mod = g.m.make("tests/exe_run.zig", &.{});
    exe_mod.addOptions("golden_options", o);
    const exe_run = testRun(b, "exe-run", exe_mod, g.runner, g.results_dir);
    exe_run.has_side_effects = true; // Spawns vera, which spawns zig.
    b.step("exe-run", "A .v --emit-exe binary prints what vera --run prints, byte for byte").dependOn(&exe_run.step);

    // vdev-run: every pinless `.v` device stepped by tests/host/vdev_run.zig
    // against vera --run (research/plan/switch.md P8d). Nightly size.
    const vdev_run_mod = g.m.make("tests/vdev_run.zig", &.{.{ .name = "vams", .module = byName(g.mods, "vams") }});
    vdev_run_mod.addOptions("golden_options", o);
    vdev_run_mod.addImport("env", repo_env);
    const vrun = testRun(b, "test-vdev-run", vdev_run_mod, g.runner, g.results_dir);
    setSuiteEnv(b, vrun);
    vrun.has_side_effects = true; // Reads the fixture tree, spawns vera and zig.
    b.step("test-vdev-run", "Every pinless .v fixture's vera device, stepped by tests/host/vdev_run.zig, prints what vera --run prints").dependOn(&vrun.step);
}
