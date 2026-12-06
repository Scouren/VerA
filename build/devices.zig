//! The contract devices: each `tests/host/*_host.zig` against the devices
//! its `//! device` lines name (and its GPU twin's kernels), the `.v`
//! devices' hosts, and the refusals and warnings of `--emit-zig`,
//! `--emit-osdi`, `--run` and `--emit-exe`. Analog builds only; `build.zig`
//! calls `add` once.
//!
//! Contents:
//! - `pub fn add(g: Graph, gen_exe: *Build.Step.Compile) void`

const std = @import("std");
const common = @import("common.zig");
const Build = std.Build;
const Module = Build.Module;
const Import = Module.Import;
const Run = Build.Step.Run;
const Graph = common.Graph;
const byName = common.byName;
const configText = common.configText;
const globFiles = common.globFiles;
const testRun = common.testRun;

/// Every `tests/host/*_host.zig`, once per `//! device <path>` line: a path
/// under `tests/conformance`, or `tests/host/...` or `tests/bench/...` for a
/// device only VerA's host judges (the suite holds only tests any tool can be judged on). A
/// `//! display emit` line builds the devices `--display=emit`.
const HostTest = struct { host: []const u8, va: []const u8, emit: bool };

/// `gen_exe` generates the test devices: `g.exe`, or a host-built vera for
/// a cross target. A device imports `contract` and `std_kernels` (a `.v`
/// device `std_sim`).
pub fn add(g: Graph, gen_exe: *Build.Step.Compile) void {
    const b = g.b;
    const m = g.m;
    const target = g.m.target;
    const optimize = g.m.optimize;
    const exe = g.exe;
    const test_step = g.test_step;
    const runner = g.runner;
    const results_dir = g.results_dir;
    const contract = byName(g.mods, "contract");
    const dynlib = byName(g.mods, "dynlib");
    const std_kernels = byName(g.mods, "std_kernels");
    // One check that the devices are the new backend's (P0's self-check).
    var kernels_checked = false;
    const emit_step = b.step("test-emit", "Run the `//! display emit` hosts over their printing devices only");

    for (hostTests(b)) |h| {
        const gen = b.addRunArtifact(gen_exe);
        gen.addArg("--emit-zig");
        if (h.emit) gen.addArg("--display=emit");
        gen.addArg("-I"); // its directory is the next argument
        gen.addDirectoryArg2(b.path("tests/conformance/tests/include"), .{});
        gen.addFileArg(b.path(h.va));
        gen.addArg("-o");
        const device = gen.addOutputFileArg2("device.zig", .{});
        _ = gen.captureStdErr(.{});
        if (!kernels_checked) {
            test_step.dependOn(&b.addCheckFile(device, .{ .expected_matches = &.{"@import(\"std_kernels\")"} }).step);
            kernels_checked = true;
        }
        const device_imports: []const Import = &.{ .{ .name = "contract", .module = contract }, .{ .name = "std_kernels", .module = std_kernels } };
        const host = m.make(h.host, &.{
            .{ .name = "contract", .module = contract },
            .{ .name = "device", .module = b.createModule(.{ .root_source_file = device, .target = target, .optimize = optimize, .imports = device_imports }) },
        });
        const ptx_opts: ?*Build.Step.Options = if (std.mem.find(u8, configText(b, h.host), "@import(\"ptx\")") != null) b.addOptions() else null;
        if (ptx_opts) |po| host.addOptions("ptx", po);
        const run_host = testRun(b, b.fmt("{s}--{s}", .{ std.fs.path.stem(h.host), std.fs.path.stem(h.va) }), host, runner, results_dir);
        test_step.dependOn(&run_host.step);
        if (h.emit) {
            emit_step.dependOn(&run_host.step);
            b.step(b.fmt("test-emit-{s}--{s}", .{ std.fs.path.stem(h.host), std.fs.path.stem(h.va) }), b.fmt("Run {s} over {s}'s printing device only", .{ h.host, h.va })).dependOn(&run_host.step);
        }

        // `<x>_gpu.zig` must export `<x>_ops_kernel`. NVPTX goes to LLVM IR, since the
        // backend refuses an @export alias of a kernel; ptx hosts check its PTX.
        const stem = h.host[0 .. h.host.len - "_host.zig".len];
        const gpu_src = b.fmt("{s}_gpu.zig", .{stem});
        b.root.root_dir.handle.access(b.graph.io, gpu_src, .{}) catch continue;
        for ([_][2][]const u8{ .{ "nvptx64-cuda", "sm_70" }, .{ "amdgcn-amdhsa", "gfx906" } }) |gpu| {
            const gt = b.resolveTargetQuery(std.Target.Query.parse(.{ .arch_os_abi = gpu[0], .cpu_features = gpu[1] }) catch unreachable);
            const gg: Import = .{ .name = "gompute_math", .module = b.dependency("gompute", .{}).module("math") };
            const gc: Import = .{ .name = "contract", .module = b.createModule(.{ .root_source_file = b.path("lib/std/contract.zig"), .target = gt, .optimize = .fast, .imports = &.{gg} }) };
            // As build/oracles.zig's `kernelTargets` builds one per target.
            const gk: Import = .{ .name = "std_kernels", .module = b.createModule(.{ .root_source_file = b.path("lib/std/kernels.zig"), .target = gt, .optimize = .fast, .imports = &.{ gc, gg } }) };
            const gpu_device_imports: []const Import = &.{ gc, gk };
            const obj = b.addObject(.{ .name = std.fs.path.stem(gpu_src), .root_module = b.createModule(.{
                .root_source_file = b.path(gpu_src),
                .target = gt,
                .optimize = .fast,
                .strip = true,
                .imports = &.{ gc, .{ .name = "device", .module = b.createModule(.{ .root_source_file = device, .target = gt, .optimize = .fast, .imports = gpu_device_imports }) } },
            }) });
            const nvptx = gt.result.cpu.arch == .nvptx64;
            const out = if (!nvptx) obj.getEmittedBin() else if (ptx_opts != null) obj.getEmittedAsm() else obj.getEmittedLlvmIr();
            if (nvptx) if (ptx_opts) |po| po.addOptionPath("path", out);
            test_step.dependOn(&b.addCheckFile(out, .{ .expected_matches = &.{b.fmt("{s}_ops_kernel", .{std.fs.path.basename(stem)})} }).step);
        }
    }

    const vdev_host = m.make("tests/host/vdev_host.zig", &.{.{ .name = "contract", .module = contract }});
    const so_opts = b.addOptions();
    const vdev_so_host = m.make("tests/host/vdev_so_host.zig", &.{
        .{ .name = "vdev_dyn", .module = b.createModule(.{ .root_source_file = b.path("tests/host/vdev_dyn.zig"), .imports = &.{.{ .name = "contract", .module = contract }} }) },
        .{ .name = "vdev_so_options", .module = so_opts.createModule() },
        .{ .name = "dynlib", .module = dynlib },
    });
    vdev_so_host.link_libc = true;
    // The suite's `.v` devices, then those only this host judges (tests/host/vdev/).
    for ([_][]const u8{ "v_inv", "v_buf", "v_count", "v_a2d", "v_edge", "v_any", "v_wide", "v_huge", "v_say", "v_edge_clock", "v_skew", "v_tell", "v_stop", "v_dff_procs" }) |name| {
        const own = std.mem.eql(u8, name, "v_edge_clock") or std.mem.eql(u8, name, "v_skew") or std.mem.eql(u8, name, "v_tell") or std.mem.eql(u8, name, "v_stop") or std.mem.eql(u8, name, "v_dff_procs");
        const src_path = if (own) b.fmt("tests/host/vdev/{s}.v", .{name}) else b.fmt("tests/conformance/tests/verilog-ams/ch07_mixed_signal/{s}.v", .{name});
        const src = b.path(src_path);
        const gen = b.addRunArtifact(gen_exe);
        gen.addArg("--emit-zig");
        gen.addFileArg(src);
        gen.addArg("-o");
        const dev_mod = b.createModule(.{
            .root_source_file = gen.addOutputFileArg2(b.fmt("{s}.zig", .{name}), .{}),
            .target = target,
            .optimize = optimize,
            .imports = &.{ .{ .name = "contract", .module = contract }, .{ .name = "std_sim", .module = byName(g.mods, "std_sim") } },
        });
        vdev_host.addImport(name, dev_mod);
        if (!std.mem.eql(u8, name, "v_count") and !std.mem.eql(u8, name, "v_a2d") and !std.mem.eql(u8, name, "v_buf")) continue;
        vdev_so_host.addImport(name, dev_mod);
        const so = b.addRunArtifact(gen_exe);
        so.addArgs(&.{ "--emit-so", "--contract" });
        so.addFileArg(b.path("lib/std/contract.zig"));
        for (globFiles(b, "lib/std/contract", ".zig")) |f| so.addFileInput(b.path(f));
        so.addArg("--dyn");
        so.addFileArg(b.path("tests/host/vdev_dyn.zig"));
        so.addArg("--work-dir");
        const wd = so.addOutputDirectoryArg2(name, .{});
        so.addFileArg(src);
        const host = &b.graph.host.result;
        so_opts.addOptionPath(name, wd.path(b, b.fmt("{s}{s}.1{s}", .{ host.libPrefix(), name, host.dynamicLibSuffix() })));
    }
    const vdev_run = testRun(b, "vdev_host", vdev_host, runner, results_dir);
    test_step.dependOn(&vdev_run.step);
    b.step("test-vdev", "Run tests/host/vdev_host.zig (the `.v` contract devices, lib/std/sim/Device.zig) only").dependOn(&vdev_run.step);
    test_step.dependOn(&testRun(b, "vdev_so_host", vdev_so_host, runner, results_dir).step);

    for ([_]struct { []const []const u8, []const u8, u8, []const u8 }{
        .{ &.{"--emit-zig"}, "verilog-ams/ch07_mixed_signal/v_inout.v", 1, "error[E1103]: design cannot be a contract device: module `v_inout`: an inout port" },
        .{ &.{"--emit-zig"}, "verilog-ams/ch07_mixed_signal/v_integer.v", 1, "error[E1103]: design cannot be a contract device: module `v_integer`: an integer or time port" },
        .{ &.{"--emit-zig"}, "verilog-ams/ch07_mixed_signal/v_pins.v", 1, "error[E1103]: design cannot be a contract device: module `v_pins`: more than 65535 pins" },
        .{ &.{"--emit-zig"}, "verilog-ams/ch07_mixed_signal/v_tran.v", 1, "error[E1103]: design cannot be a contract device: module `v_tran`: a §7.6 pass switch" },
        // One 4-state mode: `--state=2` is a command-line refusal.
        .{ &.{ "--emit-zig", "--state=2" }, "verilog-ams/ch07_mixed_signal/v_inv.v", 2, "error: `--state=2`: the .v executable is IEEE 1364 §4.1 4-state; it has no 2-state mode" },
        .{ &.{"--emit-zig"}, "verilog-ams/ch07_mixed_signal/v_sv.sv", 2, "error[E1104]: a SystemVerilog source is not supported" },
        .{ &.{"--emit-zig"}, "verilog-ams/ch07_mixed_signal/v_seconds.v", 0, "warning[W1155]: device digital tick is 1 s" },
    }) |r| {
        const run = b.addRunArtifact(exe);
        run.addArgs(r[0]);
        run.addFileArg(b.path(b.fmt("tests/conformance/tests/{s}", .{r[1]})));
        run.expectExitCode(r[2]);
        run.addCheck(.{ .expect_stderr_match = r[3] });
        test_step.dependOn(&run.step);
    }

    // `--emit-osdi`. The `.v` half is a known gap, named: features.md FE1
    // (exit 126, E1110); when FE1 lands this row fails until it says W1155.
    for ([_]struct { []const u8, u8, []const u8 }{
        .{ "verilog-a/ch05_analog_behavior/vera_reject_step_retry.va", 1, "error[E1099]" },
        .{ "verilog-a/ch04_expressions/noise_anticorrelated_coefficient.va", 0, "warning[W1098]" },
        .{ "verilog-ams/ch07_mixed_signal/v_seconds.v", 126, "error[E1110]: a .v design under --emit-osdi is not built" },
        .{ "verilog-a/ch03_data_types/module_without_parameters.va", 0, "" },
    }) |r| {
        const run = b.addRunArtifact(exe);
        run.addArgs(&.{ "--emit-osdi", "-I" });
        run.addDirectoryArg2(b.path("tests/conformance/tests/include"), .{});
        run.addArg("--work-dir");
        _ = run.addOutputDirectoryArg2("osdi", .{});
        if (r[1] == 0) {
            run.addArg("-o");
            _ = run.addOutputFileArg2("device.osdi", .{});
        }
        run.addFileArg(b.path(b.fmt("tests/conformance/tests/{s}", .{r[0]})));
        run.expectExitCode(r[1]);
        run.addCheck(.{ .expect_stderr_match = r[2] });
        test_step.dependOn(&run.step);
    }

    // §15.5.1 the suite's conditional `negative_timing_enabled.v.in`, run
    // with the option it needs, against its expected text.
    {
        const nt = b.addWriteFiles();
        const v = nt.addCopyFile(b.path("tests/conformance/tests/verilog/15_timing_checks/negative_timing_enabled.v.in"), "negative_timing_enabled.v");
        const want = configText(b, "tests/conformance/tests/verilog/15_timing_checks/negative_timing_enabled.expected.txt.in");
        const run = b.addRunArtifact(exe);
        run.addArgs(&.{ "--run", "--negative-timing" });
        run.addFileArg(v);
        run.expectExitCode(0);
        run.expectStdOutEqual(want);
        test_step.dependOn(&run.step);
    }

    // A mixed testbench past 2^64 ticks of its finest precision is refused
    // before the build (tests/host/mixed_time_past_ticks.va).
    {
        const run = b.addRunArtifact(exe);
        run.addArgs(&.{ "--run", "-I" });
        run.addDirectoryArg2(b.path("tests/conformance/tests/include"), .{});
        run.addArg("--work-dir");
        _ = run.addOutputDirectoryArg2("tb", .{});
        run.addFileArg(b.path("tests/host/mixed_time_past_ticks.va"));
        run.expectExitCode(2);
        run.addCheck(.{ .expect_stderr_match = "is at or past 2^64 ticks" });
        test_step.dependOn(&run.step);
    }

    // VAMS §6.3.4 a swept card that moves a parameter the digital half
    // folded into a range is refused at that point, never run stale
    // (tests/host/mixed_swept_folded_param.va).
    {
        const run = b.addRunArtifact(exe);
        run.addArgs(&.{ "--run", "--allow=W0650", "--work-dir" });
        _ = run.addOutputDirectoryArg2("tb", .{});
        run.addFileArg(b.path("tests/host/mixed_swept_folded_param.va"));
        run.expectExitCode(1);
        run.addCheck(.{ .expect_stderr_match = "LRM 6.3.4: the model card sets parameter `w` to 8" });
        test_step.dependOn(&run.step);
    }

    for ([_][]const u8{ "--run", "--emit-exe" }) |mode| for ([_][]const u8{ "allow", "warn", "deny", "forbid" }) |level| {
        const rejected = std.mem.eql(u8, level, "deny") or std.mem.eql(u8, level, "forbid");
        const run = b.addRunArtifact(exe);
        run.addArgs(&.{ mode, b.fmt("--{s}=W0750", .{level}), "--allow=W0650", "-I" });
        run.addDirectoryArg2(b.path("tests/conformance/tests/include"), .{});
        run.addArg("--work-dir");
        _ = run.addOutputDirectoryArg2("tb", .{});
        run.addFileArg(b.path("tests/conformance/tests/verilog-a/ch05_analog_behavior/event_cross_fires_on_a_time_grid.va"));
        run.expectExitCode(if (rejected) 1 else 0);
        if (rejected) {
            run.expectStdOutEqual("");
            run.addCheck(.{ .expect_stderr_match = "error[W0750]" });
        } else {
            if (std.mem.eql(u8, mode, "--run"))
                run.addCheck(.{ .expect_stderr_match = "one rising clk edge is one event got=          1 want=          1 ok=1" });
            if (std.mem.eql(u8, level, "warn"))
                run.addCheck(.{ .expect_stderr_match = "warning[W0750]" })
            else if (std.mem.eql(u8, mode, "--emit-exe"))
                run.expectStdErrEqual("");
        }
        test_step.dependOn(&run.step);
    };
}

// ---- private ----

fn hostTests(b: *Build) []const HostTest {
    var found: std.ArrayList(HostTest) = .empty;
    for (globFiles(b, "tests/host", "_host.zig")) |host| {
        const emit = std.mem.find(u8, configText(b, host), "\n//! display emit\n") != null;
        var lines = std.mem.splitScalar(u8, configText(b, host), '\n');
        while (lines.next()) |raw| {
            const va = std.mem.cutPrefix(u8, std.mem.trimEnd(u8, raw, "\r"), "//! device ") orelse continue;
            const own = std.mem.startsWith(u8, va, "tests/host/") or std.mem.startsWith(u8, va, "tests/bench/");
            const path = if (own) va else b.fmt("tests/conformance/{s}", .{va});
            found.append(b.allocator, .{ .host = host, .va = path, .emit = emit }) catch @panic("OOM");
        }
    }
    return found.items;
}
