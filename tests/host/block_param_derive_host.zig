//! §5.3.2/§3.4 a named block's `parameter real p2 = p1;` is a card row
//! whose default reads p1: a card that moves p1 and names no p2 gives
//! p2 = p1 after `derive`; a card that names p2 keeps its value. Oracle:
//! the default's own expression, evaluated by hand (p1 = 3 gives 3.0); the
//! old device's `if (!given p2) p2 = p1` agrees.
//! device tests/verilog-a/ch05_analog_behavior/named_block_local_by_hierarchical_name.va

const std = @import("std");
const contract = @import("contract");
const D = @import("device");
const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});

test "§3.4 a block parameter the card does not name follows the parameter its default reads" {
    var model: D.Model = .{};
    model.p1 = 3;
    D.derive(S, &model);
    try std.testing.expectEqual(@as(f64, 3.0), model.p2);
}

test "§3.4 a block parameter the card names keeps the card's value" {
    var model: D.Model = .{};
    model.p1 = 3;
    model.p2 = 2.5;
    if (@hasDecl(D.Model, "setGiven")) model.setGiven("p2"); // no bit: a device with no derive of p2
    D.derive(S, &model);
    try std.testing.expectEqual(@as(f64, 2.5), model.p2);
}
