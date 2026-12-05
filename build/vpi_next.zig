//! The new pipeline's VPI library (research/plan/vpi.md): `libvera-vpi-next.a`
//! (`library`, rooted at `src/vpi_host.zig` over `vpi_rt`), its install step
//! and its applications' runs (`add`). `build.zig` calls both once.
//! Clauses: none (build wiring).
//!
//! Contents:
//! - `pub fn library(g: Graph) *Build.Step.Compile`
//! - `pub fn add(g: Graph, lib: *Build.Step.Compile) void`

const std = @import("std");
const common = @import("common.zig");
const Build = std.Build;
const Graph = common.Graph;
const byName = common.byName;
const checkoutWorkDir = common.checkoutWorkDir;
const dropNixTmpKeys = common.dropNixTmpKeys;

/// `libvera-vpi-next.a`: the simulator a VPI application links, `main` included.
pub fn library(g: Graph) *Build.Step.Compile {
    const b = g.b;
    var imports: std.ArrayList(Build.Module.Import) = .empty;
    for ([_][]const u8{ "comp", "codegen", "sema", "vams", "std_sim", "kernels", "contract", "dynlib", "vpi_table", "vpi_rt" }) |name|
        imports.append(b.allocator, .{ .name = name, .module = byName(g.mods, name) }) catch @panic("OOM");
    const mod = g.m.make("src/vpi_host.zig", imports.items);
    mod.link_libc = true;
    mod.addImport("sim_sources", common.simSources(b));
    mod.addImport("gompute_sources", common.gomputeSources(b));
    const o = b.addOptions();
    o.addOption([]const u8, "version", @import("../build.zig.zon").version);
    mod.addOptions("build_options", o);
    return b.addLibrary(.{ .name = "vera-vpi-next", .linkage = .static, .root_module = mod });
}

/// Step `vera-vpi-next` (install), the header-identity check in `test`, and
/// the escaped-name and negative-input applications against the library as
/// `test-vpi-escaped-next`, `test-vpi-negative-next`, `test-vpi-mem-next` and
/// the acceptance application's `test-vpi-app-next`, each in `test` (V10).
pub fn add(g: Graph, lib: *Build.Step.Compile) void {
    const b = g.b;
    const install = b.addInstallArtifact(lib, .{});
    b.step("vera-vpi-next", "Build and install libvera-vpi-next.a, the new pipeline's VPI library (src/vpi_host.zig)").dependOn(&install.step);
    g.all_step.dependOn(&lib.step);
    // One header until the switch-over (V10 deletes the old one and this).
    const same = b.addSystemCommand(&.{"cmp"});
    same.addFileArg(b.path("src/vpi/vpi_user.h"));
    same.addFileArg(b.path("lib/vpi/include/vpi_user.h"));
    same.expectExitCode(0);
    g.test_step.dependOn(&same.step);
    for ([_]struct { step: []const u8, c: []const u8, design: []const u8, stdout: []const u8, what: []const u8 }{
        .{ .step = "test-vpi-escaped-next", .c = "tests/vpi_escaped/roundtrip.c", .design = "tests/vpi_escaped/escaped.v", .stdout = "vpi-escaped=ok objects=32 ", .what = "The escaped-identifier vpi_handle_by_name round trip (tests/vpi_escaped) against libvera-vpi-next.a" },
        .{ .step = "test-vpi-negative-next", .c = "tests/vpi_negative/negative.c", .design = "tests/vpi_negative/negative.v", .stdout = "vpi-negative=ok\n", .what = "The VPI negative-input table (tests/vpi_negative) against libvera-vpi-next.a" },
    }) |row| {
        const mod = b.createModule(.{ .target = g.m.target, .optimize = g.m.optimize, .link_libc = true });
        mod.addCSourceFile(.{ .file = b.path(row.c), .flags = &.{ "-std=c99", "-Wall", "-Werror" } });
        mod.addIncludePath(b.path("lib/vpi/include"));
        mod.addIncludePath(b.path(std.fs.path.dirname(row.c).?));
        mod.linkLibrary(lib);
        const app = b.addExecutable(.{ .name = b.fmt("vpi-next-{s}", .{std.fs.path.stem(row.c)}), .root_module = mod });
        g.all_step.dependOn(&app.step);
        const run = b.addRunArtifact(app);
        run.addFileArg2(b.path(row.design), .{ .make_absolute = true });
        run.setCwd(b.tmpPath());
        run.setEnvironmentVariable("VERA_ZIG", b.graph.zig_exe);
        run.setEnvironmentVariable("VERA_VPI_WORK", checkoutWorkDir(b, "vera-vpi-next"));
        dropNixTmpKeys(run);
        run.expectExitCode(0);
        run.expectStdOutMatch(row.stdout);
        g.test_step.dependOn(&run.step);
        b.step(row.step, row.what).dependOn(&run.step);
    }
    // The analog library (V9a): `tests/vpi_mem`'s application runs an
    // operating point on a device with a memory-backed array, so the
    // library is built, loaded and walked; its exit code is the check (the
    // old step's `mem_bytes` grep read the runner's text; `Facts.mem_bytes`
    // is `bench.facts`'s now).
    const mod = b.createModule(.{ .target = g.m.target, .optimize = g.m.optimize, .link_libc = true });
    mod.addCSourceFile(.{ .file = b.path("tests/vpi_mem/memory_array_library.c"), .flags = &.{ "-std=c99", "-Wall", "-Werror" } });
    mod.addIncludePath(b.path("lib/vpi/include"));
    mod.linkLibrary(lib);
    const app = b.addExecutable(.{ .name = "vpi-next-memory_array_library", .root_module = mod });
    g.all_step.dependOn(&app.step);
    const run = b.addRunArtifact(app);
    run.addFileArg2(b.path("tests/vpi_mem/memory_array_library.va"), .{ .make_absolute = true });
    run.addFileArg2(b.path("tests/vpi_mem/memory_array_library.c"), .{ .make_absolute = true });
    run.setCwd(b.tmpPath());
    run.setEnvironmentVariable("VERA_ZIG", b.graph.zig_exe);
    run.setEnvironmentVariable("VERA_VPI_WORK", checkoutWorkDir(b, "vera-vpi-next"));
    dropNixTmpKeys(run);
    run.has_side_effects = true; // builds and loads a library under the work dir
    run.expectExitCode(0);
    g.test_step.dependOn(&run.step);
    b.step("test-vpi-mem-next", "The VPI analog library over a memory-backed array (tests/vpi_mem) against libvera-vpi-next.a").dependOn(&run.step);
    // V10: the acceptance application on its design, with the old
    // expectation (`build/vpi.zig`): its census line, and each `// evidence:`
    // check's PASS or XFAIL line.
    const acc_c = "tests/conformance/tests/verilog-ams/ch11_vpi/vpi_app.c";
    const acc_mod = b.createModule(.{ .target = g.m.target, .optimize = g.m.optimize, .link_libc = true });
    acc_mod.addCSourceFile(.{ .file = b.path(acc_c), .flags = &.{ "-std=c99", "-Wall", "-Werror" } });
    acc_mod.addIncludePath(b.path("lib/vpi/include"));
    acc_mod.addIncludePath(b.path(std.fs.path.dirname(acc_c).?));
    acc_mod.linkLibrary(lib);
    const acc = b.addExecutable(.{ .name = "vpi-next-vpi_app", .root_module = acc_mod });
    g.all_step.dependOn(&acc.step);
    const acc_run = b.addRunArtifact(acc);
    acc_run.addFileArg2(b.path("tests/conformance/tests/verilog-ams/ch11_vpi/vpi_design.va"), .{ .make_absolute = true });
    acc_run.setCwd(b.tmpPath());
    acc_run.setEnvironmentVariable("VERA_ZIG", b.graph.zig_exe);
    acc_run.setEnvironmentVariable("VERA_VPI_WORK", checkoutWorkDir(b, "vera-vpi-next"));
    dropNixTmpKeys(acc_run);
    acc_run.expectExitCode(0);
    acc_run.expectStdOutEqual("vpi: scopes=5 ports=11 nets=6 regs=2 params=8 checks=702\n");
    var lines = std.mem.splitScalar(u8, common.configText(b, acc_c), '\n');
    while (lines.next()) |raw| {
        const rest = std.mem.cutPrefix(u8, std.mem.trim(u8, raw, " \t\r"), "// evidence: ") orelse continue;
        const status, const name = std.mem.cutScalar(u8, rest, ' ') orelse @panic("bad C evidence declaration");
        acc_run.expectStdErrMatch(b.fmt("{s} {s}:", .{ if (std.mem.eql(u8, status, "xfail")) "XFAIL" else "PASS", name }));
    }
    g.test_step.dependOn(&acc_run.step);
    b.step("test-vpi-app-next", "The VPI acceptance application (ch11_vpi/vpi_app.c) against libvera-vpi-next.a").dependOn(&acc_run.step);
}
