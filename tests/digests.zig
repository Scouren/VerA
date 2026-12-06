//! Recorded digest files (B1; the P5B2 pattern of `codegen.zig`'s `golden`):
//! sorted `<name>\t<sha256 hex>` lines under a header
//! `# <what> zig <version> <arch> <cpu model> commit <sha>`. A file recorded
//! on another Zig or CPU fails as such and never compares (its last bits may
//! differ by right); the commit is for the reader and is not compared.
//! Oracle: none of its own; the callers' digests are the new side's output at
//! the last differential gate (a golden is "unchanged", not "right").
//!
//! Contents:
//! - `pub fn settle(arena: Allocator, io: Io, repo: []const u8, what: []const u8, record: []const u8, against: []const u8, filtered: bool, got: *std.StringArrayHashMapUnmanaged([32]u8)) !u32`

const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;

/// Writes `got` to `record` (relative to `repo`) when it is given, or holds
/// `got` to the file `against`, naming each name that moved, was run and not
/// recorded, or was recorded and not run (unless `filtered`). Returns how
/// many it named; a header from another build counts as one.
pub fn settle(arena: Allocator, io: Io, repo: []const u8, what: []const u8, record: []const u8, against: []const u8, filtered: bool, got: *std.StringArrayHashMapUnmanaged([32]u8)) !u32 {
    const builtin = @import("builtin");
    const machine = try std.fmt.allocPrint(arena, "# {s} zig {s} {t} {s}", .{ what, builtin.zig_version_string, builtin.cpu.arch, builtin.cpu.model.name });
    got.sort(struct {
        keys: []const []const u8,
        pub fn lessThan(c: @This(), a: usize, b: usize) bool {
            return std.mem.lessThan(u8, c.keys[a], c.keys[b]);
        }
    }{ .keys = got.keys() });
    if (record.len != 0) {
        const head = std.process.run(arena, io, .{ .argv = &.{ "git", "-C", repo, "rev-parse", "HEAD" } }) catch null;
        var text: Io.Writer.Allocating = .init(arena);
        try text.writer.print("{s} commit {s}\n", .{ machine, if (head) |h| std.mem.trimEnd(u8, h.stdout, "\n") else "unknown" });
        for (got.keys(), got.values()) |name, d| try text.writer.print("{s}\t{s}\n", .{ name, &std.fmt.bytesToHex(d, .lower) });
        try Io.Dir.cwd().writeFile(io, .{ .sub_path = try std.fs.path.resolve(arena, &.{ repo, record }), .data = text.written() });
        return 0;
    }
    const file = try Io.Dir.cwd().readFileAlloc(io, try std.fs.path.resolve(arena, &.{ repo, against }), arena, .limited(1 << 26));
    var lines = std.mem.splitScalar(u8, file, '\n');
    const header = lines.next() orelse "";
    if (!std.mem.startsWith(u8, header, machine)) {
        std.debug.print("DIGEST {s}: recorded on `{s}`, this build is `{s}`; re-record here\n", .{ against, header, machine });
        return 1;
    }
    var n: u32 = 0;
    var seen: std.StringHashMapUnmanaged(void) = .empty;
    while (lines.next()) |line| {
        if (line.len == 0) continue;
        const tab = std.mem.findScalar(u8, line, '\t') orelse return error.DigestLineHasNoTab;
        const name = line[0..tab];
        try seen.put(arena, name, {});
        const d = got.get(name) orelse {
            if (!filtered) {
                n += 1;
                std.debug.print("DIGEST {s}: recorded, not run here\n", .{name});
            }
            continue;
        };
        const hex = std.fmt.bytesToHex(d, .lower);
        if (!std.mem.eql(u8, &hex, line[tab + 1 ..])) {
            n += 1;
            std.debug.print("DIGEST {s}: moved (digest {s}, recorded {s})\n", .{ name, &hex, line[tab + 1 ..] });
        }
    }
    for (got.keys()) |name| if (!seen.contains(name)) {
        n += 1;
        std.debug.print("DIGEST {s}: run here, not recorded\n", .{name});
    };
    return n;
}
