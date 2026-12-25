//! A card shape's file (`vera --kernel=FILE`) -> the values a kernel is
//! specialised on: per card of the shape what the device's own `setup` left
//! in `Model.su`, the unknowns its collapse merges, and the reference
//! terminal. `contract.writeShape` writes the file from a prepared `Model`,
//! so the numbers are the device's, not this compiler's. One line per
//! value: `units` or `flags` (whether card values that are 0, 1 or -1 on
//! every card are folded), `reference U`, `root U R` per unknown, `ground U`
//! for each the cards hold at ground, then per
//! card `card`, `gmin X`, `temperature X`, `p NAME X` per parameter, `r K X`,
//! `i K X` and `b K X`,
//! reals as hexadecimal floats.
//! Cites: §5.6.1.3 (the merges), §9.15.
//!
//! Contents:
//! - `pub const Shape = struct`: `parse`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Card = @import("trace.zig").Card;
const cards_max = @import("graph.zig").cards_max;

/// What a shape file holds.
pub const Shape = struct {
    /// Whether card values that are 0, 1 or -1 on every card are folded.
    units: bool,
    /// The device unknown the others' potentials are taken against.
    reference: u32,
    /// Per device unknown, the unknown it merges into: itself for none.
    roots: []const u32,
    /// Per device unknown, whether the cards hold it at ground.
    grounded: []const bool,
    cards: []const Card,

    /// Reads a shape file of a device with `unknowns` unknowns and the
    /// given numbers of setup reals, integers and flags. Everything lives
    /// in `arena`. `error.BadShape` for a line that is none of the format's,
    /// a value out of range, or a file that leaves a value out: it was
    /// written for another device or another VerA.
    pub fn parse(arena: Allocator, text: []const u8, unknowns: u32, reals: u32, integers: u32, flags: u32) (Allocator.Error || error{BadShape})!Shape {
        const roots = try arena.alloc(u32, unknowns);
        @memset(roots, std.math.maxInt(u32));
        const grounded = try arena.alloc(bool, unknowns);
        @memset(grounded, false);
        var units: ?bool = null;
        var reference: ?u32 = null;
        var cards: std.ArrayList(Card) = .empty;
        var given: u32 = 0;
        // Of the card being read: its own list, whose items the card keeps.
        var parameters: std.ArrayList(Card.Parameter) = .empty;
        const per_card = reals + integers + flags + 2;
        var lines = std.mem.tokenizeScalar(u8, text, '\n');
        while (lines.next()) |line| {
            var words = std.mem.tokenizeScalar(u8, line, ' ');
            const word = words.next() orelse continue;
            const tag = std.meta.stringToEnum(enum { units, flags, reference, root, ground, card, gmin, temperature, p, r, i, b }, word) orelse return error.BadShape;
            switch (tag) {
                .units, .flags => units = tag == .units,
                .reference => reference = try index(words.next(), unknowns),
                .root => roots[try index(words.next(), unknowns)] = try index(words.next(), unknowns),
                .ground => grounded[try index(words.next(), unknowns)] = true,
                .card => {
                    if (cards.items.len != 0 and given != per_card or cards.items.len == cards_max) return error.BadShape;
                    given = 0;
                    parameters = .empty;
                    try cards.append(arena, .{
                        .reals = try arena.alloc(f64, reals),
                        .integers = try arena.alloc(f64, integers),
                        .flags = try arena.alloc(f64, flags),
                        .gmin = 0,
                        .temperature = 0,
                    });
                },
                .p => {
                    if (cards.items.len == 0) return error.BadShape;
                    try parameters.append(arena, .{ .name = words.next() orelse return error.BadShape, .value = try number(words.next()) });
                    cards.items[cards.items.len - 1].parameters = parameters.items;
                },
                .gmin, .temperature, .r, .i, .b => {
                    if (cards.items.len == 0) return error.BadShape;
                    const card = &cards.items[cards.items.len - 1];
                    given += 1;
                    switch (tag) {
                        .gmin => card.gmin = try number(words.next()),
                        .temperature => card.temperature = try number(words.next()),
                        .r => @constCast(card.reals)[try index(words.next(), reals)] = try number(words.next()),
                        .i => @constCast(card.integers)[try index(words.next(), integers)] = try number(words.next()),
                        .b => @constCast(card.flags)[try index(words.next(), flags)] = try number(words.next()),
                        else => unreachable, // else: the outer arm's five tags
                    }
                },
            }
            if (words.next() != null) return error.BadShape;
        }
        for (roots) |root| if (root == std.math.maxInt(u32) or roots[root] != root) return error.BadShape;
        if (cards.items.len == 0 or given != per_card) return error.BadShape;
        const at = reference orelse return error.BadShape;
        if (roots[at] != at or grounded[at]) return error.BadShape;
        for (roots, grounded) |root, held| if (grounded[root] != held) return error.BadShape;
        return .{ .units = units orelse return error.BadShape, .reference = at, .roots = roots, .grounded = grounded, .cards = cards.items };
    }
};

// ---- private ----

/// A position below `end`.
fn index(word: ?[]const u8, end: u32) error{BadShape}!u32 {
    const k = std.fmt.parseInt(u32, word orelse return error.BadShape, 10) catch return error.BadShape;
    return if (k < end) k else error.BadShape;
}

fn number(word: ?[]const u8) error{BadShape}!f64 {
    return std.fmt.parseFloat(f64, word orelse return error.BadShape) catch error.BadShape;
}

test "a shape file reads back, and one that leaves a value out is refused" {
    // Oracle: the format's own description, worked by hand.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const text = "units\nreference 1\nroot 0 0\nroot 1 1\nroot 2 0\ncard\ngmin 0x1p-40\ntemperature 300\np bulkmod 2\nr 0 -0x1.8p1\nb 0 1\n";
    const shape = try Shape.parse(arena, text, 3, 1, 0, 1);
    try std.testing.expect(shape.units);
    try std.testing.expectEqualSlices(u32, &.{ 0, 1, 0 }, shape.roots);
    try std.testing.expectEqualSlices(bool, &.{ false, false, false }, shape.grounded);
    try std.testing.expectEqual(@as(f64, -3), shape.cards[0].reals[0]);
    try std.testing.expectEqual(@as(f64, 1), shape.cards[0].flags[0]);
    assert(shape.cards.len == 1);
    try std.testing.expectEqualStrings("bulkmod", shape.cards[0].parameters[0].name);
    try std.testing.expectEqual(@as(f64, 2), shape.cards[0].parameters[0].value);
    const tied = try Shape.parse(arena, "flags\nreference 1\nroot 0 0\nroot 1 1\nroot 2 0\nground 0\nground 2\ncard\ngmin 0\ntemperature 300\n", 3, 0, 0, 0);
    try std.testing.expectEqualSlices(bool, &.{ true, false, true }, tied.grounded);
    // Half a set of merged unknowns at ground, and the reference there.
    try std.testing.expectError(error.BadShape, Shape.parse(arena, "flags\nreference 1\nroot 0 0\nroot 1 1\nroot 2 0\nground 2\ncard\ngmin 0\ntemperature 300\n", 3, 0, 0, 0));
    try std.testing.expectError(error.BadShape, Shape.parse(arena, "flags\nreference 1\nroot 0 0\nroot 1 1\nground 1\ncard\ngmin 0\ntemperature 300\n", 2, 0, 0, 0));
    try std.testing.expectError(error.BadShape, Shape.parse(arena, text[0 .. text.len - "b 0 1\n".len], 3, 1, 0, 1));
    try std.testing.expectError(error.BadShape, Shape.parse(arena, text, 2, 1, 0, 1));
}
