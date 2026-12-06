//! §9.4 a `.record` device's integer operand reaches the host exactly
//! (`contract.SaySite.ints`): tests/host/say_int.va prints
//! 64'h4142434445464748 beside a real. Oracle: IEEE 1364-2005 §17.1.1.3,
//! `%d` prints the value's decimal digits; the digits are the literal's,
//! by hand (0x4142434445464748 = 4702394921427289928). Through an f64 the
//! record would print 4702394921427290112 and 4142434445464800.
//! Runs on the new device only (build/oracles.zig's `codegenHosts`): the old
//! one, the frozen oracle, still rounds.

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &.{ 0, 1 }, .{});

test "say: a 64-bit integer past 2^53 prints its exact digits beside a real" {
    var x: [n_u]f64 = @splat(0.0);
    x[@backingInt(D.U.p)] = 0.5;
    var m: D.Model = .{};
    var inst: D.Instance = .{};
    var store: [16]f64 = undefined;
    var out: contract.Say = .{ .buf = &store };
    D.say(S, &x, &m, &inst, .{ .t = 1e-9, .dt = 1e-9, .kind = .tran }, &out);
    var buf: [256]u8 = undefined;
    var w: std.Io.Writer = .fixed(&buf);
    try contract.formatSay(D, &out, "x1", &w);
    try std.testing.expectEqualStrings("4702394921427289928 4142434445464748 0.5\n", w.buffered());
}
