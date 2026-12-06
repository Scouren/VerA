//! `test-vdev-run`: every `.v` fixture whose device has no pins, through
//! `vera-next --emit-zig`, stepped by `tests/host/vdev_run.zig` as a
//! transient host does; the transcript the device commits must equal
//! `vera-next --run`'s stdout byte for byte (`golden/device.zig` `agrees`;
//! research/plan/switch.md P8d). A design with pins has its own oracle
//! (vdev_host) and is counted, not judged; a design the device backend
//! refuses is counted. `-Dgolden-filter=` runs a subset. Nightly size: one
//! host build per fixture, no memo.
//! No LRM clause: this checks VerA's device against VerA's interpreter.
//!
//! Contents: none public; tests only.

const std = @import("std");
const assert = std.debug.assert;
const Io = std.Io;
const options = @import("golden_options");
const repo_env = @import("env");
const fixture = @import("golden/fixture.zig");
const device = @import("golden/device.zig");
const memo = @import("golden/memo.zig");

// ---- private ----

fn picked(rel: []const u8) bool {
    if (options.filter.len == 0) return true;
    var alts = std.mem.splitScalar(u8, options.filter, '|');
    while (alts.next()) |alt| if (alt.len != 0 and std.mem.find(u8, rel, alt) != null) return true;
    return false;
}

test "vdev-run: a pinless .v device's transcript is vera-next --run's" {
    const io = std.testing.io;
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const env = try arena.create(std.process.Environ.Map);
    env.* = try std.testing.environ.createMap(arena);
    const exe_new = try Io.Dir.cwd().realPathFileAlloc(io, options.vera_next, arena);
    const root = repo_env.fixtureRoot();
    const repo = repo_env.repoRoot();
    var off: memo.Memo = .{ .dir = null, .budget = 0 };
    const cache: device.Cache = .{ .memo = &off, .base = @splat(0), .fixture_root = root };
    var judged: u32 = 0;
    var pins: u32 = 0;
    var refused: u32 = 0;
    var failed: u32 = 0;
    for (try fixture.collect(arena, io, root), 0..) |f, k| {
        if (f.lang != .verilog or !picked(f.rel)) continue;
        const args = try arena.dupe([]const u8, try fixture.argv(arena, f, root));
        assert(args.len >= 2);
        args[0] = "--check";
        const work = try std.fmt.allocPrint(arena, "{s}/zig-out/vdev-run/{d}", .{ repo, k });
        const why = try device.agrees(arena, io, env, exe_new, repo, args, work, f.reject, cache) orelse {
            judged += 1;
            continue;
        };
        if (std.mem.startsWith(u8, why, "the device has pins")) {
            pins += 1;
        } else if (std.mem.startsWith(u8, why, "--emit-zig exited")) {
            refused += 1;
        } else {
            judged += 1;
            failed += 1;
            std.debug.print("FAIL {s}: {s}\n", .{ f.rel, why });
        }
    }
    std.debug.print("vdev-run: {d} pinless devices judged, {d} failures; {d} with pins, {d} the device backend refused\n", .{ judged, failed, pins, refused });
    try std.testing.expect(judged != 0);
    try std.testing.expectEqual(@as(u32, 0), failed);
}
