//! Prepared cards of a device in; the shape file `vera --kernel` reads out
//! (`src/codegen/device/kernel/shape.zig` states the format): what `setup`
//! left in each `Model.su`, the unknowns the cards' collapse merges or holds
//! at ground, and the reference terminal. The cards of one shape share one kernel, so a
//! host passes together the ones it wants served by the same code, an n
//! and a p device for example.
//! Cites: VAMS-2023 §5.6.1.3 (collapse), §9.15 (`gmin`).
//!
//! Contents:
//! - `pub fn writeShape(comptime D: type, writer: *std.Io.Writer, units: bool, reference: D.U, cards: []const *const D.Model) (std.Io.Writer.Error || error{CollapseDiffers})!void`

const std = @import("std");
const assert = std.debug.assert;
const family = @import("family.zig");
const nU = @import("masks.zig").nU;

/// Writes the shape of `cards`, each prepared by `derive` and `setup`, with
/// potentials against `reference`. With `units` the kernel also folds card
/// values that are 0, 1 or -1 on every card; without, it serves every card
/// whose flags are these. `error.CollapseDiffers` when the cards merge
/// or ground different unknowns, which no one kernel serves. Asserts at least one card.
pub fn writeShape(comptime D: type, writer: *std.Io.Writer, units: bool, reference: D.U, cards: []const *const D.Model) (std.Io.Writer.Error || error{CollapseDiffers})!void {
    @setEvalBranchQuota(100_000);
    assert(cards.len != 0);
    const n = nU(D);
    const Values = family.RefFamily(f64, &@as([n]u8, @splat(family.no_lane)), .{ .collapse_applied = true });
    const merged: [n]?u8 = if (@hasDecl(D, "collapse")) D.collapse(Values, cards[0], &D.Instance{}) else @splat(null);
    for (cards[1..]) |card| {
        const other: [n]?u8 = if (@hasDecl(D, "collapse")) D.collapse(Values, card, &D.Instance{}) else @splat(null);
        if (!std.meta.eql(merged, other) or !std.meta.eql(groundedOf(D, Values, cards[0], merged), groundedOf(D, Values, card, other))) return error.CollapseDiffers;
    }
    try writer.print("{s}\nreference {d}\n", .{ if (units) "units" else "flags", @backingInt(reference) });
    for (merged, 0..) |root, unknown| try writer.print("root {d} {d}\n", .{ unknown, root orelse unknown });
    for (groundedOf(D, Values, cards[0], merged), 0..) |held, unknown| if (held) try writer.print("ground {d}\n", .{unknown});
    for (cards) |card| {
        try writer.print("card\ngmin {x}\ntemperature {x}\n", .{ if (@hasField(D.Model, "gmin__")) card.gmin__ else 0, card.temperature__ });
        // The parameters `eval` reads as the card gives them; the others came through `setup`.
        inline for (@typeInfo(D.Model).@"struct".field_names) |name| if (comptime !std.mem.endsWith(u8, name, "__") and !std.mem.eql(u8, name, "su")) {
            const value = @field(card, name);
            switch (@typeInfo(@TypeOf(value))) {
                .float => try writer.print("p {s} {x}\n", .{ name, value }),
                .int => try writer.print("p {s} {d}\n", .{ name, value }),
                else => {}, // else: a string or an array, which no kernel reads
            }
        };
        if (!@hasDecl(D, "Setup")) continue;
        if (@hasField(D.Setup, "r")) for (card.su.r, 0..) |value, k| try writer.print("r {d} {x}\n", .{ k, value });
        if (@hasField(D.Setup, "i")) for (card.su.i, 0..) |value, k| try writer.print("i {d} {d}\n", .{ k, value });
        if (@hasField(D.Setup, "b")) for (0..card.su.b.capacity()) |k| try writer.print("b {d} {d}\n", .{ k, @intFromBool(card.su.b.isSet(k)) });
    }
}

// ---- private ----

/// Per unknown whether `card` holds it at ground: every member of a set of merged ones, or none.
fn groundedOf(comptime D: type, comptime Values: type, card: *const D.Model, merged: [nU(D)]?u8) [nU(D)]bool {
    var held: [nU(D)]bool = if (@hasDecl(D, "collapse_ground")) D.collapse_ground(Values, card, &D.Instance{}) else @splat(false);
    for (merged, 0..) |root, unknown| if (root) |r| {
        held[r] = held[r] or held[unknown];
    };
    for (merged, 0..) |root, unknown| if (root) |r| {
        held[unknown] = held[r];
    };
    return held;
}
