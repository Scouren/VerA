//! The `diff-vpi-value` oracle: the new VPI library's Table 12-4 text
//! (`lib/vpi/value_text.zig`) against the old one's (`src/vpi/value_text.zig`)
//! on 10^5 seeded random four-state values, widths 1..200 with x and z
//! mixed in at three densities (the planes clear past the width, as a run's
//! are), signed and unsigned, in every string format
//! (binary, octal, hex, decimal, the 8-bit string) and as a real: the same
//! bytes, the same double. A difference prints its width, planes and both
//! texts.
//! Cites: VAMS-2023 §12.16 Table 12-4.
//!
//! Contents: none public; tests only.

const std = @import("std");
const old = @import("vpi").value_text;
const new = @import("new_value_text");
const user = @import("vpi_user");

const cases = 100_000;
const width_max = 200;

test "Table 12-4: new text == old text, every string format, 10^5 random four-state values" {
    const gpa = std.testing.allocator;
    var prng: std.Random.DefaultPrng = .init(0x1226);
    const random = prng.random();
    var got: std.ArrayList(u8) = .empty;
    defer got.deinit(gpa);
    // The old side appends with its own allocator (old `value_text.gpa`).
    var want: std.ArrayList(u8) = .empty;
    defer want.deinit(std.heap.smp_allocator);
    var val: [4]u64 = undefined;
    var unk: [4]u64 = undefined;
    var differ: usize = 0;
    for (0..cases) |k| {
        const width: u32 = random.intRangeAtMost(u32, 1, width_max);
        for (&val, &unk) |*v, *u| {
            v.* = random.int(u64);
            u.* = switch (k % 3) {
                0 => 0,
                1 => random.int(u64) & random.int(u64) & random.int(u64),
                else => random.int(u64),
            };
        }
        const signed = random.boolean();
        const n = (width + 63) / 64;
        // A run's planes hold nothing past the width (the engine normalizes
        // every store), and the decimal form reads the planes whole.
        if (width % 64 != 0) {
            const m = (@as(u64, 1) << @intCast(width % 64)) - 1;
            val[n - 1] &= m;
            unk[n - 1] &= m;
        }
        for ([_]c_int{ user.vpiBinStrVal, user.vpiOctStrVal, user.vpiHexStrVal, user.vpiDecStrVal, user.vpiStringVal }) |format| {
            got.clearRetainingCapacity();
            want.clearRetainingCapacity();
            try new.radixString(gpa, &got, .{ .width = width, .val = val[0..n], .unk = unk[0..n], .signed = signed }, format);
            try old.radixString(&want, .{ .width = width, .val = val[0..n], .unk = unk[0..n], .signed = signed }, format);
            if (std.mem.eql(u8, got.items, want.items)) continue;
            differ += 1;
            if (differ <= 5) std.debug.print("format {d}, width {d}, signed {}, val {any}, unk {any}: new `{s}`, old `{s}`\n", .{ format, width, signed, val[0..n], unk[0..n], got.items, want.items });
        }
        const r_new = new.toReal(.{ .width = width, .val = val[0..n], .unk = unk[0..n], .signed = signed });
        const r_old = old.toReal(.{ .width = width, .val = val[0..n], .unk = unk[0..n], .signed = signed });
        if (@as(u64, @bitCast(r_new)) != @as(u64, @bitCast(r_old))) {
            differ += 1;
            if (differ <= 5) std.debug.print("toReal width {d}: new {e}, old {e}\n", .{ width, r_new, r_old });
        }
    }
    try std.testing.expectEqual(@as(usize, 0), differ);
}
