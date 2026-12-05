//! `zig build suite -- --sweep`: generated Verilog-A of growing size ->
//! a device-size table and a per-phase timing table on stdout, from `vera`
//! processes (`--lint`, `--emit-zig -o`). Each axis of `gen` is swept over
//! `sweep` with the others at 1, so the slope is the point: an O(n^2) scan
//! and a flat one can cost the same at n = 8.
//!
//! The half that can fail is `expected`, kept below: the device file's length
//! for every generated shape, asserted by `suite -- sweep-check` under
//! `zig build test` (two agents moving these sizes regenerate the table, they
//! do not pick a side).
//!
//! Contents:
//! - `pub const mode`
//! - `pub const Axis = enum`
//! - `pub fn elapsed(io: Io, t0: Io.Timestamp) u64`
//! - `pub fn report(_: Allocator, io: Io, arena: Allocator, w: *Io.Writer) !u8`
//! - `pub fn check(arena: Allocator, io: Io) !u8`

const std = @import("std");
const options = @import("suite_options");
const harness = @import("Fixtures.zig");
const Child = @import("Child.zig");

const Io = std.Io;
const Allocator = std.mem.Allocator;

/// The mode the engine was compiled in, printed on every row because only a
/// ReleaseFast time is the shipping number (Debug is several times slower).
/// `builtin.mode` is this module's `-O`, which `build.zig` keeps equal to the
/// `vera` module's.
pub const mode = @tagName(@import("builtin").mode);

/// The sweep. Powers of eight, so a doubling and a squaring are visibly
/// different shapes across four steps rather than two.
pub const sweep = [_]u32{ 1, 8, 64, 512, 4096 };

/// The generated cases. Each pins the other two axes at 1, so a bend in one
/// column is attributable to one axis.
pub const Axis = enum { contrib, vals, inst };

/// N for the sweep; the estimator is the min over it.
/// Noise on a shared machine only ever adds time, so the min is the closest
/// sample to the code's cost, where a mean measures the machine's load.
const reps = 5;

/// The length of the file `vera --emit-zig -o` writes for every generated
/// shape, in `sweep` order, measured by this sweep. Pure functions of the
/// source, so the same on every machine and optimize mode: a change here is a
/// change in what VerA emits, and the commit that moves it explains it.
const expected = std.enums.directEnumArrayDefault(Axis, [sweep.len]u64, null, 0, .{
    .contrib = .{ 39006, 39361, 42104, 64507, 247087 },
    .vals = .{ 39006, 39188, 40644, 52349, 146110 },
    .inst = .{ 39006, 40210, 50058, 130592, 788377 },
});

/// The sweep's phases, one `vera` process each (a process is the unit a user
/// pays for; there is no seam that resumes a compilation midway):
///   lint      `vera --lint`            text -> diagnostics
///   codegen   `vera --emit-zig -o`     text -> device.zig
const Phase = enum { lint, codegen };

/// `bytes` is what the phase handled: the source for `lint`, the device file
/// for `codegen`.
const Sample = struct { min_ns: u64, bytes: u64 };

/// Nanoseconds since `t0` on the monotonic (`.awake`) clock.
pub fn elapsed(io: Io, t0: Io.Timestamp) u64 {
    const ns = t0.durationTo(.now(io, .awake)).nanoseconds;
    return @intCast(@max(ns, 0));
}

/// `--sweep`: the device-size table, then the timing table, on `w`; returns
/// exit code 0. A shape that departs from `expected` is an error, not a row.
/// `arena` holds the generated sources until the caller frees it.
pub fn report(_: Allocator, io: Io, arena: Allocator, w: *Io.Writer) !u8 {
    // The size table is its own pass, one compile per shape outside every timer.
    try w.writeAll("case\tn\tdevice_bytes\n");
    for (std.enums.values(Axis)) |axis| {
        for (sweep, 0..) |n, i| try w.print("{s}\t{d}\t{d}\n", .{ @tagName(axis), n, try checkShape(arena, io, axis, i) });
    }
    try w.flush();

    try w.writeAll("\nmode\tcase\tn\tphase\tmin_ns\tbytes\n");
    if (@import("builtin").mode != .fast) try w.print(
        "# {s}: NOT the shipping number (~8x slow). Re-run with -Doptimize=ReleaseFast.\n",
        .{mode},
    );
    for (std.enums.values(Axis)) |axis| {
        for (sweep) |n| {
            const src = try writeShape(arena, io, axis, n);
            for (std.enums.values(Phase)) |p| try emit(w, @tagName(axis), n, p, try measure(arena, io, p, src));
            try w.flush();
        }
    }
    return 0;
}

/// `suite -- sweep-check`: every shape held to `expected`, no timing; exit 0
/// or an error naming the shape. The `zig build test` half of this file.
pub fn check(arena: Allocator, io: Io) !u8 {
    for (std.enums.values(Axis)) |axis| {
        for (0..sweep.len) |i| _ = try checkShape(arena, io, axis, i);
    }
    return 0;
}

// ---- private ----

// ---------------------------------------------------------------------------
// The generator
// ---------------------------------------------------------------------------

/// Emit a .va with `n_contrib` contributions, `n_vals` chained reals and
/// `n_inst` instances. Everything is LIVE: the value chain terminates in the
/// contributions and the contributions terminate in the top module's ports, so
/// nothing here measures the speed at which VerA deletes dead code.
fn gen(w: *Io.Writer, n_contrib: u32, n_vals: u32, n_inst: u32) Io.Writer.Error!void {
    try w.writeAll(
        \\`include "disciplines.vams"
        \\module bench_leaf(a, b);
        \\  inout a, b;
        \\  electrical a, b;
        \\  parameter real gain = 1.0;
        \\
    );
    // A.6.3: only a named block declares, so the chain lives at module scope.
    for (0..n_vals) |i| try w.print("    real v{d};\n", .{i});
    try w.writeAll("  analog begin\n");
    try w.writeAll("    v0 = V(a, b) * gain;\n");
    for (1..n_vals) |i| try w.print("    v{d} = v{d} * 1.5 + 0.25;\n", .{ i, i - 1 });
    for (0..n_contrib) |i| try w.print(
        "    I(a, b) <+ gain * v{d} * {d}.0;\n",
        .{ n_vals - 1, i + 1 },
    );
    try w.writeAll(
        \\  end
        \\endmodule
        \\
        \\module bench_top(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\
    );
    for (0..n_inst) |i| try w.print("  bench_leaf i{d}(p, n);\n", .{i});
    try w.writeAll("endmodule\n");
}

fn genSource(gpa: Allocator, axis: Axis, n: u32) ![]const u8 {
    var aw: Io.Writer.Allocating = .init(gpa);
    errdefer aw.deinit();
    try gen(
        &aw.writer,
        if (axis == .contrib) n else 1,
        if (axis == .vals) n else 1,
        if (axis == .inst) n else 1,
    );
    return aw.toOwnedSlice();
}

// ---------------------------------------------------------------------------
// The assertions — the half of this file that can fail
// ---------------------------------------------------------------------------

/// Compile one generated shape with `vera --emit-zig -o` and hold the device
/// file's length to `expected`; returns that length. Shared by `report` (every
/// point of the sweep) and `check`, so the assertion has exactly one spelling.
fn checkShape(arena: Allocator, io: Io, axis: Axis, i: usize) !u64 {
    const src = try writeShape(arena, io, axis, sweep[i]);
    const len = try emitZig(arena, io, src);
    const want = expected[@backingInt(axis)][i];
    if (len != want) {
        std.debug.print("sweep: {t} n={d}: device is {d} bytes, expected {d}\n", .{ axis, sweep[i], len, want });
        return error.SizeChanged;
    }
    return len;
}

fn exe() ![]const u8 {
    return harness.vera_exe orelse error.NoVeraExe;
}

/// Writes shape (`axis`, `n`) to its own file under the work root; returns the path.
fn writeShape(arena: Allocator, io: Io, axis: Axis, n: u32) ![]const u8 {
    const dir = try std.fs.path.join(arena, &.{ options.workRoot(), "benchmark/gen" });
    try Io.Dir.cwd().createDirPath(io, dir);
    const path = try arena.print("{s}/{t}_{d}.va", .{ dir, axis, n });
    try Io.Dir.cwd().writeFile(io, .{ .sub_path = path, .data = try genSource(arena, axis, n) });
    return path;
}

/// `vera --emit-zig -o <src>.zig <src>`: the device file's length.
fn emitZig(arena: Allocator, io: Io, src: []const u8) !u64 {
    const out = try arena.print("{s}.zig", .{src});
    const got = try Child.capture(arena, io, &.{ try exe(), "--emit-zig", "-o", out, src });
    if (got.exit != 0) {
        std.debug.print("sweep: vera --emit-zig {s} exited {d}:\n{s}\n", .{ src, got.exit, got.stderr });
        return error.EmitFailed;
    }
    const st = try Io.Dir.cwd().statFile(io, out, .{});
    return st.size;
}

/// `phase` over one shape, `reps` times; the minimum wall time.
fn measure(arena: Allocator, io: Io, phase: Phase, src: []const u8) !Sample {
    var min: u64 = std.math.maxInt(u64);
    var bytes: u64 = 0;
    for (0..reps) |_| {
        const t0: Io.Timestamp = .now(io, .awake);
        switch (phase) {
            .lint => {
                const got = try Child.capture(arena, io, &.{ try exe(), "--lint", src });
                if (got.exit != 0) return error.LintFailed;
            },
            .codegen => bytes = try emitZig(arena, io, src),
        }
        min = @min(min, elapsed(io, t0));
    }
    if (phase == .lint) bytes = (try Io.Dir.cwd().statFile(io, src, .{})).size;
    return .{ .min_ns = min, .bytes = bytes };
}

fn emit(w: *Io.Writer, case: []const u8, n: u32, phase: Phase, s: Sample) !void {
    try w.print("{s}\t{s}\t{d}\t{t}\t{d}\t{d}\n", .{ mode, case, n, phase, s.min_ns, s.bytes });
}

test "gen emits every axis it is asked for" {
    var aw: Io.Writer.Allocating = .init(std.testing.allocator);
    defer aw.deinit();
    try gen(&aw.writer, 3, 2, 4);
    const text = aw.written();

    // The axes are independent: asking for 3 contributions must not also change
    // how many instances or values come out.
    try std.testing.expectEqual(@as(usize, 3), std.mem.count(u8, text, "I(a, b) <+"));
    try std.testing.expectEqual(@as(usize, 2), std.mem.count(u8, text, "    real v"));
    try std.testing.expectEqual(@as(usize, 4), std.mem.count(u8, text, "  bench_leaf i"));
    // The chain terminates in the contribution, so nothing generated is dead.
    try std.testing.expect(std.mem.find(u8, text, "gain * v1 * 1.0;") != null);
}
