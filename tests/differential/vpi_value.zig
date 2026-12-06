//! `test-vpi-value`: the VPI library's Table 12-4 text
//! (`lib/vpi/value_text.zig`) on 10^5 seeded random four-state values,
//! widths 1..200 with x and z mixed in at three densities (the planes clear
//! past the width, as a run's are), signed and unsigned, in every string
//! format (binary, octal, hex, decimal, the 8-bit string) and as a real,
//! held to `tests/vpi_value.sha256`: one SHA-256 per format (and one for
//! toReal), in `digests.zig`'s format, recorded from the same draws when
//! the old library's text still agreed with it byte for byte (B1).
//! `-Dvpi-value-record=FILE` writes the digests instead;
//! `-Dvpi-value-against=FILE` holds them to another file.
//! Cites: VAMS-2023 §12.16 Table 12-4.
//!
//! Contents: none public; tests only.

const std = @import("std");
const new = @import("value_text");
const user = @import("vpi_user");
const options = @import("rewrite_options");
const repo_env = @import("repo_env");
const digests = @import("digests.zig");

const cases = 100_000;
const width_max = 200;

test "Table 12-4: every string format of 10^5 random four-state values holds its recorded digest" {
    const gpa = std.testing.allocator;
    var prng: std.Random.DefaultPrng = .init(0x1226);
    const random = prng.random();
    var got: std.ArrayList(u8) = .empty;
    defer got.deinit(gpa);
    var val: [4]u64 = undefined;
    var unk: [4]u64 = undefined;
    const names = [_][]const u8{ "bin", "oct", "hex", "dec", "str" };
    var hashes: [names.len + 1]std.crypto.hash.sha2.Sha256 = @splat(.init(.{}));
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
        for ([_]c_int{ user.vpiBinStrVal, user.vpiOctStrVal, user.vpiHexStrVal, user.vpiDecStrVal, user.vpiStringVal }, 0..) |format, fi| {
            got.clearRetainingCapacity();
            try new.radixString(gpa, &got, .{ .width = width, .val = val[0..n], .unk = unk[0..n], .signed = signed }, format);
            hashes[fi].update(std.mem.asBytes(&@as(u32, @intCast(got.items.len))));
            hashes[fi].update(got.items);
        }
        const r_new = new.toReal(.{ .width = width, .val = val[0..n], .unk = unk[0..n], .signed = signed });
        hashes[names.len].update(std.mem.asBytes(&r_new));
    }
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    var rows: std.StringArrayHashMapUnmanaged([32]u8) = .empty;
    for (&hashes, names ++ [_][]const u8{"real"}) |*h, name| try rows.put(arena.allocator(), name, h.finalResult());
    const n = try digests.settle(arena.allocator(), std.testing.io, repo_env.repoRoot(), "vpi_value", options.vpi_value_record, options.vpi_value_against, false, &rows);
    try std.testing.expectEqual(@as(u32, 0), n);
}
