//! `test-downstream`: VerA as ESPice calls it (research/plan/switch.md
//! P12). ESPice compiles a `.va` through the `Compilation` API with its
//! integer system functions named (`Config.int_systfs`, VAMS §12.32.1
//! vpiIntFunc), takes the device text and links it under its own `dyn`
//! through `link.File`, then loads the library. Oracles: the model's own
//! closed form (`tests/bench/diode.va`), and §4.2.1.1 integer division for
//! a call the host types integer.
//!
//! Contents: none public; tests only.

const std = @import("std");
const Io = std.Io;
const Compilation = @import("vera");
const link = @import("link");
const DynLib = @import("dynlib").DynLib;
const options = @import("downstream_options");
const repo_options = @import("env");

/// The integer system function ESPice registers.
const int_systfs: []const []const u8 = &.{"$espice_int"};

// ---- private ----

test "a .va device built and loaded as ESPice does evaluates the model's closed form" {
    const gpa = std.testing.allocator;
    const io = std.testing.io;
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const repo = repo_options.repoRoot();
    const lib = try std.fs.path.join(arena, &.{ repo, "lib" });

    const comp = try Compilation.create(gpa, io, .{
        .paths = &.{try std.fs.path.join(arena, &.{ repo, "tests", "bench", "diode.va" })},
        .display = .record,
        .int_systfs = int_systfs,
        .target = .zig,
    });
    defer comp.destroy();
    try comp.update();
    var bundle = try comp.getAllErrors();
    defer bundle.deinit(gpa);
    try std.testing.expect(!bundle.failed());

    const contract = try std.fs.path.join(arena, &.{ lib, "std", "contract.zig" });
    const f: link.File = .{
        .kind = .so,
        .work_dir = try std.fs.path.join(arena, &.{ repo, "zig-out", "downstream" }),
        .name = "bench_diode",
        .optimize = .debug,
        .modules = &.{
            .{ .name = "contract", .root = contract, .deps = &.{"gompute_math"} },
            .{ .name = "gompute_math", .root = options.gompute_math },
            .{ .name = "std_kernels", .root = try std.fs.path.join(arena, &.{ lib, "std", "kernels.zig" }), .deps = &.{ "contract", "gompute_math" } },
            .{ .name = "dyn", .root = try std.fs.path.join(arena, &.{ repo, "tests", "downstream", "dyn.zig" }), .deps = &.{"contract"} },
        },
    };
    var slots: [1]link.Server = undefined;
    var q: link.Queue = .init(&slots, std.testing.environ);
    var built = try f.flush(gpa, io, &q, comp.device.?, 1);
    defer built.deinit(gpa);
    const path = switch (built) {
        .ok => |p| p,
        .failed => |b| {
            var w: Io.Writer.Allocating = .init(arena);
            try b.renderToWriter(.{}, &w.writer);
            std.debug.print("{s}", .{w.written()});
            return error.DeviceDoesNotBuild;
        },
    };
    var dl = try DynLib.open(path);
    defer dl.close();
    const row = dl.lookup(*const fn (f64) callconv(.c) f64, "downstream_row") orelse return error.MissingExport;

    // V(a) = V(x) = 0.6: the series branch carries nothing, so row x is
    // `id` at the defaults is = 1e-14, n = 1.05, gmin = 1e-12.
    const vd = 0.6;
    const want = 1e-14 * (std.math.exp(vd / (1.05 * 0.025852)) - 1.0) + 1e-12 * vd;
    // exp within 1 ulp, condition number vd/vt = 22.
    try std.testing.expectApproxEqRel(want, row(vd), 1e-12);
}

test "a call ESPice names in int_systfs is an integer: x / 2 divides as integers" {
    const gpa = std.testing.allocator;
    const io = std.testing.io;
    const source =
        \\`include "disciplines.vams"
        \\module int_call(p);
        \\  inout p;
        \\  electrical p;
        \\  real x;
        \\  analog begin
        \\    x = $espice_int(1.5) / 2;
        \\    I(p) <+ x;
        \\  end
        \\endmodule
        \\
    ;
    const comp = try Compilation.create(gpa, io, .{
        .paths = &.{"int_call.va"},
        .overlays = &.{.{ .path = "int_call.va", .bytes = source }},
        .int_systfs = int_systfs,
    });
    defer comp.destroy();
    try comp.update();
    var bundle = try comp.getAllErrors();
    defer bundle.deinit(gpa);
    try std.testing.expect(!bundle.failed());
    const tags = comp.analysis.?.air.instructions.items(.tag);
    try std.testing.expect(std.mem.findScalar(@TypeOf(tags[0]), tags, .idiv) != null);
    try std.testing.expect(std.mem.findScalar(@TypeOf(tags[0]), tags, .fdiv) == null);
}
