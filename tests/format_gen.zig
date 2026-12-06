//! test-format's generated fixtures: every §9.4.3 conversion a string
//! writer (`$swrite`) spells from a literal format, so the compile-time
//! translation (`src/codegen/zig/strings.zig` `conv`) is held to its
//! recorded text (once the old `appendConv`'s) on inputs no fixture has.
//! Module `k` is operand type `k / 9` (integer, real, string) at width
//! `k / 3 % 3` (none, 1, 8) and precision `k % 3` (none, `.0`, `.3`), with
//! every subset of the flags `-`, `+`, space and `0` and every conversion
//! the type takes, each written to `t` and printed by `$strobe("%s|", t)`
//! at each point of a `//! sweep` of V(p): the operands are run-time
//! values, so nothing folds, and the sweep gives each sign and a zero.
//! The `.run_time` variant holds each format in a string variable the
//! compiler cannot fold (`f`, through `$sformat`), so the same conversions
//! go through the run-time format kernel instead, for a comparison by
//! hand (no step runs it).
//! Cites: VAMS-2023 §9.4.3, IEEE 1364-2005 §17.1.1.3.
//!
//! Contents:
//! - `pub const count: u32`
//! - `pub const Form = enum { literal, run_time }`
//! - `pub fn source(arena: Allocator, k: u32, form: Form) ![]const u8`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;

/// Modules: operand types times widths times precisions, so one new
/// device builds in about 30 s (a type and width alone took 83 s).
pub const count: u32 = 27;

const flags = "-+ 0";
const widths = [_][]const u8{ "", "1", "8" };
const precisions = [_][]const u8{ "", ".0", ".3" };
const letters = "dhxobcsefgrDHXOBCSEFGR";
const operands = [_][]const u8{ "i", "x", "s" };

/// How each `$swrite` gets its format: the literal, or a variable.
pub const Form = enum { literal, run_time };

/// Module `k`'s source, named `format<k>`.
pub fn source(arena: Allocator, k: u32, form: Form) ![]const u8 {
    assert(k < count);
    const ty = k / 9;
    // A conversion the old side refuses (E0819: a real's `%s`, a string's
    // `%c`; a string has no real conversion) would refuse the module
    // whole, and the rest would go unseen.
    const refused: []const u8 = switch (ty) {
        0 => "",
        1 => "sS",
        else => "cCefgrEFGR",
    };
    var out: std.Io.Writer.Allocating = .init(arena);
    const w = &out.writer;
    try w.print(
        \\//! lrm 9.4.3
        \\//! sweep V(p) = -2.5, -0.0425, 0, 0.0123, 0.0371
        \\`include "disciplines.vams"
        \\module format{d}(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  integer i;
        \\  real x;
        \\  string s, t, f;
        \\  analog begin
        \\    i = V(p, n) * 1000;
        \\    x = V(p, n) * 1e3;
        \\    s = (V(p, n) > 0) ? "ab" : "wxyz";
        \\
    , .{k});
    for (0..16) |set| for (letters) |c| {
        if (std.mem.findScalar(u8, refused, c) != null) continue;
        // The run-time form: a format no compiler folds (V(p) never
        // reaches 1e9).
        try w.writeAll(switch (form) {
            .literal => "    $swrite(t, \"%",
            .run_time => "    f = (V(p, n) > 1e9) ? \"\" : \"%",
        });
        for (flags, 0..) |f, b| if (set >> @intCast(b) & 1 != 0) try w.writeByte(f);
        try w.print("{s}{s}{c}\"", .{ widths[k / 3 % 3], precisions[k % 3], c });
        // §9.5.3 `$sformat` reads its format from a variable; `$swrite`
        // would print `f` as a value.
        if (form == .run_time) try w.writeAll("; $sformat(t, f");
        try w.print(", {s}); $strobe(\"%s|\", t);\n", .{operands[ty]});
    };
    try w.writeAll("    I(p, n) <+ V(p, n);\n  end\nendmodule\n");
    return out.written();
}
