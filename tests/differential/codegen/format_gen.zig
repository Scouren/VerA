//! diff-codegen's generated fixtures `gen:format<k>`: every §9.4.3
//! conversion a string writer (`$swrite`) spells from a literal format, so
//! the compile-time translation (`src/codegen/zig/strings.zig` `conv`,
//! the old `appendConv`) is held old against new on inputs no fixture
//! has. Module `k` is operand type `k / 9` (integer, real, string) at
//! width `k / 3 % 3` (none, 1, 8) and precision `k % 3` (none, `.0`,
//! `.3`), with every subset of the flags `-`, `+`, space and `0` and every
//! conversion the type takes, each written to `t` and then to the §9.5
//! file `format<k>.txt` (`$fdisplay(fd, "%s|", t)`) at the points with
//! |V(p, n)| < 0.05. The operands are set from `V(p, n)`, so nothing folds.
//! What this holds today: both sides accept the same conversions and the
//! new device builds (a run-time string under `%d`/`%h` did not). What it
//! does not: the text. Neither side records a run-time string, in a
//! display task (`say.zig`, the old W0850) or a file task (both drop
//! `$fdisplay` of `t`), so no channel diff-codegen compares carries it.
//! Cites: VAMS-2023 §9.4.3, §9.5, IEEE 1364-2005 §17.1.1.3.
//!
//! Contents:
//! - `pub const count: u32`
//! - `pub const prefix: []const u8`
//! - `pub fn source(arena: Allocator, k: u32) ![]const u8`

// ponytail: the text is unobserved until a run-time string reaches a
// compared channel (a file task that writes one, or a `%c` scan digest
// into a row); a planted `conv` fault stays green until then.

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;

/// Modules: operand types times widths times precisions, so one new
/// device builds in about 30 s (a type and width alone took 83 s).
pub const count: u32 = 27;
/// A generated fixture's name is this, then `k`.
pub const prefix = "gen:format";

const flags = "-+ 0";
const widths = [_][]const u8{ "", "1", "8" };
const precisions = [_][]const u8{ "", ".0", ".3" };
const letters = "dhxobcsefgrDHXOBCSEFGR";
const operands = [_][]const u8{ "i", "x", "s" };

/// Module `k`'s source.
pub fn source(arena: Allocator, k: u32) ![]const u8 {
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
        \\`include "disciplines.vams"
        \\module format{d}(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  integer i, fd;
        \\  real x;
        \\  string s, t;
        \\  analog begin
        \\    @(initial_step) fd = $fopen("format{d}.txt", "w");
        \\    i = V(p, n) * 1000;
        \\    x = V(p, n) * 1e3;
        \\    s = (V(p, n) > 0) ? "ab" : "wxyz";
        \\    if (abs(V(p, n)) < 0.05) begin
        \\
    , .{ k, k });
    for (0..16) |set| for (letters) |c| {
        if (std.mem.findScalar(u8, refused, c) != null) continue;
        try w.writeAll("      $swrite(t, \"%");
        for (flags, 0..) |f, b| if (set >> @intCast(b) & 1 != 0) try w.writeByte(f);
        try w.print("{s}{s}{c}\", {s}); $fdisplay(fd, \"%s|\", t);\n", .{ widths[k / 3 % 3], precisions[k % 3], c, operands[ty] });
    };
    try w.writeAll("    end\n    I(p, n) <+ V(p, n);\n  end\nendmodule\n");
    return out.written();
}
