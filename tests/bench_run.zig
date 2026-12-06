//! `vera-next --run` end to end over benches whose transcript is derived by
//! hand (docs/rewrite/exe.md): a resistor `I(p,n) <+ V(p,n)/r` swept and
//! re-carded, every residual row and Jacobian entry checked against Ohm's
//! law. The device prints nothing of its own, so the check does not wait on
//! the device's §9.4 display phase, and a runner that drops, repeats or
//! reorders a point, or writes the wrong card, fails it.
//! Cites: VAMS-2023 §3.4 (the card), §5.6 (the residual), §8.2 (a swept
//! parameter is its own sub-task).
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const options = @import("golden_options");

const resistor =
    \\`include "disciplines.vams"
    \\module res(p, n);
    \\  inout p, n;
    \\  electrical p, n;
    \\  parameter real r = 1000.0 from (0.0:inf);
    \\  analog I(p, n) <+ V(p, n) / r;
    \\endmodule
    \\
;

// ---- private ----

/// Runs `vera-next --run res.va` over `resistor` plus `directives` in a
/// fresh directory and returns its stderr (the transcript), in `arena`.
fn run(arena: std.mem.Allocator, directives: []const u8) ![]const u8 {
    return runText(arena, "res.va", try std.mem.concat(arena, u8, &.{ resistor, directives }));
}

/// Runs `vera-next --run` over `text` written to `name` in a fresh
/// directory and returns its stderr, in `arena`.
fn runText(arena: std.mem.Allocator, name: []const u8, text: []const u8) ![]const u8 {
    const io = std.testing.io;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    try tmp.dir.writeFile(io, .{ .sub_path = name, .data = text });
    const cwd = try tmp.dir.realPathFileAlloc(io, ".", arena);
    const exe = try Io.Dir.cwd().realPathFileAlloc(io, options.vera_next, arena);
    const r = try std.process.run(arena, io, .{ .argv = &.{ exe, "--run", "--allow=W0650", name }, .cwd = .{ .path = cwd } });
    if (!r.term.success()) {
        std.debug.print("vera-next --run failed ({any}):\n{s}\n", .{ r.term, r.stderr });
        return error.RunFailed;
    }
    return r.stderr;
}

/// One operating point's block, as the runner prints it: the bias `v` on
/// `p` (`n` is the reference), then `res[p] = v/r`, `res[n] = -v/r` and the
/// Jacobian `±1/r`, every number as `{e:.6}`.
fn point(arena: std.mem.Allocator, n: u32, v: f64, r: f64) ![]const u8 {
    const g = 1.0 / r;
    return std.fmt.allocPrint(arena,
        \\--- point {d} ---
        \\  x[p] = {e:.6}
        \\  x[n] = {e:.6}
        \\  res[p] = {e:.6}
        \\    d res[p]/d x[p] = {e:.6}
        \\    d res[p]/d x[n] = {e:.6}
        \\  res[n] = {e:.6}
        \\    d res[n]/d x[p] = {e:.6}
        \\    d res[n]/d x[n] = {e:.6}
        \\
    , .{ n, v, @as(f64, 0), v * g, g, -g, -v * g, -g, g });
}

test "a sweep runs every point in order, each residual Ohm's law" {
    // Oracle: Ohm's law by hand. r = 2 from the card, V(p) = 1, 2, 4 and
    // V(n) tied to 0, so I(p,n) = 0.5, 1, 2 leaves p and enters n.
    var a: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer a.deinit();
    const arena = a.allocator();
    const got = try run(arena, "//! param r = 2\n//! sweep V(p) = 1, 2, 4\n");
    const want = try std.mem.concat(arena, u8, &.{ "=== res ===\n", try point(arena, 0, 1, 2), try point(arena, 1, 2, 2), try point(arena, 2, 4, 2) });
    try std.testing.expectEqualStrings(want, got);
}

test "a flow unknown is named as the device spells it, in a directive and in the transcript" {
    // Oracle: §5.4.2's `I(p,n)` is the flow unknown `flow(p,n)`, which the
    // device ABI spells `flowZ28pZ2cnZ29` (codegen's `Ident`, by hand); the
    // bias pins it, so the transcript prints that name with that value.
    var a: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer a.deinit();
    const arena = a.allocator();
    const src =
        \\`include "disciplines.vams"
        \\module vs(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  analog V(p, n) <+ 2.0;
        \\endmodule
        \\//! bias I(p,n) = 0.5
        \\
    ;
    const got = try runText(arena, "vs.va", src);
    try std.testing.expect(std.mem.find(u8, got, "  x[flowZ28pZ2cnZ29] = 5.000000e-1\n") != null);
    try std.testing.expect(std.mem.find(u8, got, "flow(") == null);
}

test "a card of a shape parameter is a compile-time value (§3.4)" {
    // Oracle: Ohm's law by hand. `N` sizes a generate loop of unit
    // conductances, so N = 5 from the card is 5 S in parallel at V(p) = 1;
    // the declaration's 3 would print 3 S.
    var a: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer a.deinit();
    const arena = a.allocator();
    const src =
        \\`include "disciplines.vams"
        \\module res(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  genvar i;
        \\  parameter integer N = 3;
        \\  generate
        \\    for (i = 0; i < N; i = i + 1) begin : s
        \\      analog I(p, n) <+ V(p, n);
        \\    end
        \\  endgenerate
        \\endmodule
        \\//! param N = 5
        \\//! bias V(p) = 1
        \\
    ;
    const got = try runText(arena, "res.va", src);
    const want = try std.mem.concat(arena, u8, &.{ "=== res ===\n", try point(arena, 0, 1, 0.2) });
    try std.testing.expectEqualStrings(want, got);
}

test "a nonlinear branch's Jacobian comes from its derivative lanes (§4.3.1 abs)" {
    // Oracle: d|v|/dv = sign(v), by hand. `I(p,n) <+ abs(V(p,n))` at
    // V(p) = -2.5, V(n) = 0: I = 2.5 leaves p, and d I/d V(p) = -1, so
    // d res[p]/d x[p] = -1, d res[p]/d x[n] = +1, and res[n] the negation.
    // No jac_const covers it: every entry is a lane's.
    var a: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer a.deinit();
    const arena = a.allocator();
    const src =
        \\`include "disciplines.vams"
        \\module rect(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  analog I(p, n) <+ abs(V(p, n));
        \\endmodule
        \\//! bias V(p) = -2.5
        \\
    ;
    const got = try runText(arena, "rect.va", src);
    try std.testing.expectEqualStrings(
        \\=== rect ===
        \\--- point 0 ---
        \\  x[p] = -2.500000e0
        \\  x[n] = 0.000000e0
        \\  res[p] = 2.500000e0
        \\    d res[p]/d x[p] = -1.000000e0
        \\    d res[p]/d x[n] = 1.000000e0
        \\  res[n] = -2.500000e0
        \\    d res[n]/d x[p] = 1.000000e0
        \\    d res[n]/d x[n] = -1.000000e0
        \\
    , got);
}

test "a psweep gives each point its own card (§8.2)" {
    // Oracle: Ohm's law by hand at V(p) = 3 for r = 1, 3, 6.
    var a: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer a.deinit();
    const arena = a.allocator();
    const got = try run(arena, "//! bias V(p) = 3\n//! psweep r = 1, 3, 6\n");
    const want = try std.mem.concat(arena, u8, &.{ "=== res ===\n", try point(arena, 0, 3, 1), try point(arena, 1, 3, 3), try point(arena, 2, 3, 6) });
    try std.testing.expectEqualStrings(want, got);
}
