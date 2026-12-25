//! §5.6.5 Which 0 V branches a host may leave out: the two that the card
//! decides, between two nodes and to ground, on the card that makes them 0 V
//! and on no other; never the two that a voltage decides.
//! device tests/host/collapse_card.va

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

const n_u = contract.nU(D);
const S0 = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});

// ---- private ----

/// Oracle: the source by hand. `merged` and `grounded` are the unknowns the card leaves no life of their own: a switch
/// between two nodes that the card decides never needs its current, which is a conductance's in the other arm.
fn expectLeftOut(m: D.Model, merged: []const D.U, grounded: []const D.U) !void {
    const inst: D.Instance = .{};
    for (D.collapse(S0, &m, &inst), 0..) |root, u| {
        const is_merged = std.mem.findScalar(D.U, merged, @fromBackingInt(@intCast(u))) != null;
        try std.testing.expectEqual(@as(?u8, if (is_merged) @backingInt(D.U.p) else null), root);
    }
    for (D.collapse_ground(S0, &m, &inst), 0..) |held, u| {
        try std.testing.expectEqual(std.mem.findScalar(D.U, grounded, @fromBackingInt(@intCast(u))) != null, held);
    }
}

test "a card without the resistance and without the slow node" {
    try expectLeftOut(.{}, &.{ .a, .flowZ28pZ2caZ29 }, &.{ .q, .flowZ28qZ2cgndZ29 });
}

test "a card with one of them each" {
    try expectLeftOut(.{ .r = 1 }, &.{.flowZ28pZ2caZ29}, &.{ .q, .flowZ28qZ2cgndZ29 });
    try expectLeftOut(.{ .slow = 1 }, &.{ .a, .flowZ28pZ2caZ29 }, &.{});
}

test "a voltage decides nothing, wherever its limit lies" {
    try expectLeftOut(.{ .r = 1, .slow = 1, .limit = -1 }, &.{.flowZ28pZ2caZ29}, &.{});
    try expectLeftOut(.{ .r = 1, .slow = 1, .limit = 1 }, &.{.flowZ28pZ2caZ29}, &.{});
}
