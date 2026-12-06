//! Every location carries a 16-bit file id, so a compilation holds
//! `vams.Preprocessor.files_max` (65535) files, and each `include
//! registers its file again: one header included 65536 times is past the
//! table. An include tree is input, so that is E0154
//! (`lib/std/vams/Diag/codes.zon`), never a crash; the oracle is that code
//! in the bundle of an analog `--lint` and a `.v` `--elab`, and its
//! absence from the `.v` one file fewer.

const std = @import("std");
const Compilation = @import("vera");
const files_max = @import("vams").Preprocessor.files_max;

const Allocator = std.mem.Allocator;

// ---- private ----

/// `n` `include lines of `h.vh`, then `tail`.
fn includes(arena: Allocator, n: usize, tail: []const u8) ![]const u8 {
    var src: std.ArrayList(u8) = .empty;
    for (0..n) |_| try src.appendSlice(arena, "`include \"h.vh\"\n");
    try src.appendSlice(arena, tail);
    return src.items;
}

/// Whether `source`, compiled as `path` to `target` with `dir` searched,
/// reports E0154.
fn hasE0154(path: []const u8, source: []const u8, target: Compilation.Config.Target, dir: []const u8) !bool {
    const gpa = std.testing.allocator;
    const paths = [_][]const u8{path};
    const overlays = [_]Compilation.Config.Overlay{.{ .path = path, .bytes = source }};
    const dirs = [_][]const u8{dir};
    const comp = try Compilation.create(gpa, std.testing.io, .{ .paths = &paths, .overlays = &overlays, .include_dirs = &dirs, .target = target });
    defer comp.destroy();
    try comp.update();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    for (errors.messages()) |i| if (errors.message(i).tag.code == .E0154) {
        try std.testing.expect(errors.failed());
        return true;
    };
    return false;
}

test "E0154: an include tree past 65535 files is a coded refusal in both front ends, not a crash" {
    const io = std.testing.io;
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    try tmp.dir.writeFile(io, .{ .sub_path = "h.vh", .data = "" });
    const dir = try std.fmt.allocPrint(arena, ".zig-cache/tmp/{s}", .{tmp.sub_path});
    const past = files_max; // includes: with the source, one file past the table

    try std.testing.expect(try hasE0154("m.va", try includes(arena, past, "module m; endmodule\n"), .lint, dir));
    try std.testing.expect(try hasE0154("t.v", try includes(arena, past, "module t; endmodule\n"), .elab, dir));
    // One file fewer is inside the table. (A `.va` also registers the
    // built-in annex D files, so its edge is lower.)
    try std.testing.expect(!try hasE0154("t.v", try includes(arena, past - 1, "module t; endmodule\n"), .elab, dir));
}
