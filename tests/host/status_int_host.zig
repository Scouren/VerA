//! §9.7.3 a `$fatal` argument that is a 64-bit integer reaches the host
//! exactly (`contract.StatusSite.ints`): tests/host/status_int.va latches
//! 64'h4142434445464748 beside a real. Oracle: IEEE 1364-2005 §17.1.1.3,
//! `%d` prints the value's decimal digits; the digits are the literal's,
//! by hand (0x4142434445464748 = 4702394921427289928). Through an f64 the
//! status would print 4702394921427290112 and 4142434445464800.
//! Runs on the new device only (build/oracles.zig's `codegenHosts`): the old
//! one, the frozen oracle, still rounds.

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});

test "status: a 64-bit integer past 2^53 in a `$fatal` prints its exact digits beside a real" {
    var x: [n_u]f64 = @splat(0.0);
    x[@backingInt(D.U.p)] = 0.5;
    var m: D.Model = .{};
    if (@hasDecl(D, "setup")) D.setup(S, &m);
    var inst: D.Instance = .{};
    _ = D.eval(S, &x, &m, &inst, .{ .t = 1e-9, .dt = 1e-9, .kind = .tran });
    try std.testing.expectEqual(contract.statusCode(.fatal, 0), inst.vera_status__);
    var buf: [256]u8 = undefined;
    var w: std.Io.Writer = .fixed(&buf);
    try contract.formatStatus(D, &inst, &w);
    const at = std.mem.find(u8, w.buffered(), ": fatal: ") orelse return error.NoFatal;
    try std.testing.expectEqualStrings("code=4702394921427289928 4142434445464748 v=0.5", w.buffered()[at + ": fatal: ".len ..]);
}
