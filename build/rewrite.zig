//! The oracles that hold the new pipeline to itself, each a test root
//! under `tests/differential/` (research/plan/transition.md §2):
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
//! - `pub fn add(g: Graph) *Build.Step.Compile`

const std = @import("std");
const common = @import("common.zig");
const Build = std.Build;
const Graph = common.Graph;
const byName = common.byName;
const pathFromRoot = common.pathFromRoot;
const testRun = common.testRun;
const setSuiteEnv = common.setSuiteEnv;
/// `vera-next`, `golden` and `conformance-next` (docs/rewrite/comp.md).
const comp = @import("rewrite_comp.zig");

/// Adds the oracles' steps; returns `vera-next` (`rewrite_comp.add`).
pub fn add(g: Graph) *Build.Step.Compile {
    const b = g.b;
    const mods = g.mods;
    // `fixture_root`/`repo_root` are not here (R5, research/builds.md): a
    // worktree-specific absolute path baked in by `addOption` misses the
    // shared cache in every other worktree. `repo_env.zig` reads them from
    // the environment at run time; `setSuiteEnv` sets it on every diff Run
    // step below.
    const repo_env = g.m.make("tests/differential/repo_env.zig", &.{});
    const o = b.addOptions();
    // The merge tier runs a generated-program oracle at a size inside its
    // budget; the nightly passes `-Dfull-oracles` for the whole sweep.
    const full_oracles = b.option(bool, "full-oracles", "test-air-passes, test-float: the nightly's full sweeps (10^4 programs x 10^3 points; every fixture) instead of the merge tier's") orelse false;
    o.addOption(bool, "full_oracles", full_oracles);
    o.addOption([]const u8, "codegen_filter", b.option([]const u8, "codegen-filter", "test-devices: only the fixtures whose path holds one of these `|`-separated substrings") orelse "");
    o.addOption(bool, "codegen_keep", b.option(bool, "codegen-keep", "test-devices: keep the built devices under zig-out/codegen-work") orelse false);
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
    // the directory `rewrite_options.emitted`, as `<stem>.zig`.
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
        .{ .step = "test-air-passes", .root = "tests/differential/air_passes.zig", .what = "the Air passes (Interval, Float, Legalize, Setup) against Air's interpreter over generated programs", .imports = &.{ "air", "intern_pool", "vams" } },
        .{ .step = "test-vpi-value", .root = "tests/differential/vpi_value.zig", .what = "lib/vpi's Table 12-4 text on seeded random four-state values in every string format, held to tests/vpi_value.sha256", .imports = &.{ "value_text", "vpi_user" }, .libc = true, .reads = &.{"tests/vpi_value.sha256"} },
        .{ .step = "test-devices", .root = "tests/differential/codegen.zig", .what = "every fixture's device built and run: against itself (revert, central difference, contract.validate), its versioned twin (bit for bit outside the box) and the host-only relation (a write to a non-card row changes nothing)", .imports = &.{ "sema", "air", "intern_pool", "vams", "codegen", "link", "dynlib", "frontend", "diag", "contract" }, .libc = true, .tree = .side_effects },
        .{ .step = "test-air-ref", .root = "tests/differential/air_ref.zig", .what = "Air's interpreter against the f128 reference (exp, pow, tan, log10) and structured control against independent models", .imports = &.{ "air", "intern_pool" } },
        .{ .step = "test-link-jobs", .root = "tests/differential/link_jobs.zig", .what = "link.File.flush at 1 job and at N: the same stripped bytes, the same failure texts, every export resolved", .imports = &.{ "link", "dynlib", "contract" }, .libc = true, .emit_zig = &.{ "tests/osdi/resistor.va", "tests/osdi/diode.va", "tests/osdi/mixed.va" }, .tree = .side_effects },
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
            break :emitted own;
        };
        mod.addOptions("rewrite_options", opts);
        mod.addImport("repo_env", repo_env);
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
    // kernels-ref: the kernels' oracles that outlive lib/kernels (research/plan/switch.md P8b).
    const kref = g.m.make("tests/differential/kernels_ref.zig", &.{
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
    return comp.add(g, full_oracles);
}

// ---- private ----

/// The contract's behavioural hosts (`tests/host/*_host.zig`) run on the
/// devices of their fixtures (`test-devices`, and `test` where `in_test`).
fn codegenHosts(g: Graph, step: *Build.Step) void {
    const b = g.b;
    // `in_test`: also in `test` (a host a former comp.rulings tiebreak named;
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
    const names = [_][]const u8{ "sema", "air", "intern_pool", "vams", "codegen", "frontend", "diag" };
    var imports: [names.len]Build.Module.Import = undefined;
    for (&imports, names) |*i, n| i.* = .{ .name = n, .module = byName(g.mods, n) };
    const gen = b.addExecutable(.{ .name = "codegen-device", .root_module = g.m.make("tests/differential/codegen/device_gen.zig", &imports) });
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
    const names = [_][]const u8{ "sema", "air", "intern_pool", "vams", "codegen", "frontend", "diag" };
    var imports: [names.len]Build.Module.Import = undefined;
    for (&imports, names) |*i, n| i.* = .{ .name = n, .module = byName(g.mods, n) };
    const gen = b.addExecutable(.{ .name = "bench-device", .root_module = g.m.make("tests/differential/codegen/device_gen.zig", &imports) });
    const contract = b.createModule(.{ .root_source_file = b.path("lib/contract.zig"), .target = g.m.target, .optimize = .ReleaseFast });
    const kernels = b.createModule(.{ .root_source_file = b.path("lib/std/kernels.zig"), .target = g.m.target, .optimize = .ReleaseFast, .imports = &.{
        .{ .name = "contract", .module = contract },
        .{ .name = "gompute_math", .module = b.dependency("gompute", .{ .optimize = .ReleaseFast }).module("math") },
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
/// bsource.va stack of lib/TODO.md §11.10), written by a generator so the
/// oracle compiles it and holds it to `Air.interp`.
fn scratchDevice(g: Graph) *Build.Module {
    const b = g.b;
    const gen = b.addExecutable(.{ .name = "codegen-scratch", .root_module = g.m.make("tests/differential/codegen/scratch_gen.zig", &.{
        .{ .name = "codegen", .module = byName(g.mods, "codegen") },
        .{ .name = "intern_pool", .module = byName(g.mods, "intern_pool") },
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

/// `tests/differential/kernels_targets.zig` for each device target, ReleaseFast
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
        const contract = b.createModule(.{ .root_source_file = b.path("lib/contract.zig"), .target = t, .optimize = .ReleaseFast });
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
            const root = b.createModule(.{ .root_source_file = b.path("tests/differential/kernels_targets.zig"), .target = t, .optimize = .ReleaseFast, .imports = &.{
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
            // and is allowed (lib/TODO.md §11.8).
            const ir = b.addSystemCommand(&.{ "grep", "-Eq", "fmuladd|(fadd|fsub|fmul|fdiv|fneg)[a-z ]* (contract|fast)" });
            ir.addFileArg(obj.getEmittedLlvmIr());
            ir.expectExitCode(if (part == .control or part == .fast) 0 else 1);
            step.dependOn(&ir.step);
        }
    }
}
