//! A buffer array (2^17 elements) whose elements carry V(p)'s lane,
//! written in a `for` loop: the `Instance` work field holds each element's
//! value and `ddxAt`, `work<k>Get` rebuilds it.
//! Oracle, by hand from buffer_lanes.va: x[k] = k·V(p), so at V(p) = 1/2
//! the row is 131071/2 + 1/2 + 1/2048 = 65536.00048828125 and d row /
//! d V(p) = 131071 + 1 + 1/1024 = 131072.0009765625, both exact. x[0] =
//! -(0·V(p)) is -0 with lane -0; a sign lost in the field adds 1 (value)
//! or 2 (lane) to the row.
//! device tests/host/buffer_lanes.va

const std = @import("std");
const contract = @import("contract");
const D = @import("device");
const n_u = @typeInfo(D.U).@"enum".field_names.len;
const lanes = blk: {
    var l: [n_u]u8 = @splat(contract.no_lane);
    l[@backingInt(D.U.p)] = 0;
    break :blk l;
};
const S = contract.RefFamily(f64, &lanes, .{});

test "a loop-filled buffer array keeps its elements' derivative lanes" {
    const gpa = std.testing.allocator;
    var model: D.Model = .{};
    if (@hasDecl(D, "derive")) D.derive(S, &model);
    if (@hasDecl(D, "setup")) D.setup(S, &model);
    const inst = try gpa.create(D.Instance);
    defer gpa.destroy(inst);
    inst.* = .{};
    var x: [n_u]f64 = @splat(0.0);
    x[@backingInt(D.U.p)] = 0.5;
    const row = D.eval(S, &x, &model, inst, .{})[@backingInt(D.U.p)];
    try std.testing.expectEqual(@as(f64, 65536.00048828125), row.v);
    try std.testing.expectEqual(@as(f64, 131072.0009765625), row.ddxAt(@backingInt(D.U.p)));
}
