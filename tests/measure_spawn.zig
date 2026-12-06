//! `measure`'s launcher: runs `argv[1..]` in the current directory, its
//! output discarded, and prints `<wall_us> <cpu_us> <rss_kb> <status>`.
//! Linux keeps a process's peak RSS across `execve`, so a child forked from
//! the measuring test binary starts at that binary's resident set (about
//! 20 MB, measured against GNU time -v); forked from this small process it
//! starts near zero, as under GNU time. CPU is user + system, the child's
//! waited-for children included (`wait4`). Linux only.
//! No LRM clause: a measuring tool.
//!
//! Contents: `main` only.

const std = @import("std");
const assert = std.debug.assert;
const Io = std.Io;

pub fn main(init: std.process.Init) !u8 {
    const io = init.io;
    const arena = init.arena.allocator();
    const raw = try init.minimal.args.toSlice(arena);
    if (raw.len < 2) return error.NoCommand;
    const argv = try arena.alloc([]const u8, raw.len - 1);
    for (argv, raw[1..]) |*a, r| a.* = r;
    const t0 = Io.Clock.awake.now(io);
    var child = try std.process.spawn(io, .{ .argv = argv, .stdin = .ignore, .stdout = .ignore, .stderr = .ignore, .request_resource_usage_statistics = true });
    const term = try child.wait(io);
    const wall_us: u64 = @intCast(@divTrunc(t0.durationTo(Io.Clock.awake.now(io)).toNanoseconds(), std.time.ns_per_us));
    const ru = child.resource_usage_statistics.rusage orelse return error.NoRusage;
    const cpu_us: u64 = @intCast((ru.utime.sec + ru.stime.sec) * std.time.us_per_s + ru.utime.usec + ru.stime.usec);
    const status: u8 = switch (term) {
        .exited => |c| c,
        else => 255,
    };
    var buf: [128]u8 = undefined;
    var out = Io.File.stdout().writerStreaming(io, &buf);
    try out.interface.print("{d} {d} {d} {d}\n", .{ @max(wall_us, 1), cpu_us, child.resource_usage_statistics.getMaxRss().? / 1024, status });
    try out.interface.flush();
    return 0;
}
