//! The new pipeline's device for one fixture (`sides.new`, strict), written
//! to a file the build compiles a `tests/host/*_host.zig` against: argv is
//! the fixture, its include directory and the output path, then `versioned`
//! for the versioned device (§11.9) instead. diff-codegen's host phase runs
//! the contract's behavioural hosts on the new devices; `bench-fast` times
//! the strict device against the versioned one.
//! No LRM clause: each host cites its own.
//!
//! Contents: `main` only.

const std = @import("std");
const sides = @import("sides.zig");

pub fn main(init: std.process.Init) !void {
    var arena_state: std.heap.ArenaAllocator = .init(init.gpa);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const args = try init.minimal.args.toSlice(arena);
    if (args.len != 4 and !(args.len == 5 and std.mem.eql(u8, args[4], "versioned"))) return error.Usage;
    const source = try std.Io.Dir.cwd().readFileAlloc(init.io, args[1], arena, .limited(1 << 26));
    const dirs = [_][]const u8{ std.fs.path.dirname(args[1]).?, args[2] };
    switch (try sides.new(init.gpa, arena, init.io, args[1], source, &dirs, .cards)) {
        .refused => |why| {
            std.debug.print("codegen refused: {s}\n", .{why});
            return error.NewSideRefused;
        },
        .fail => |why| {
            std.debug.print("codegen: {s}\n", .{why});
            return error.CodegenFailed;
        },
        // A box whose versioned text is the strict one's comes back null
        // (`sides.new`): that text is the versioned device.
        .ok => |n| try std.Io.Dir.cwd().writeFile(init.io, .{ .sub_path = args[3], .data = if (args.len == 5) n.versioned orelse (if (n.card.box != null) n.text else return error.NotVersioned) else n.text }),
    }
}
