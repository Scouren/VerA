//! VAMS §9.4/§9.7.3 a printing device writes its own transcript: three
//! accepted points of `emit_print.va` through `display`, its stderr caught
//! in a file. Oracle, by hand: §9.4.1 `$strobe` prints at every point and
//! `$monitor` only when its value changed from the last point reported (so
//! not at the second, where `V(p)` is again 1); §9.7.3 `$warning` opens with
//! its severity word and "the simulation run time" (`t=`, the device's own
//! `zWhen` with no host hook in the root).
//! device tests/host/emit_print.va
//! display emit

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});
const linux = std.os.linux;

test "§9.4.1/§9.7.3 the device prints, warns with its time, and monitors a change only" {
    const io = std.testing.io;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    const file = try tmp.dir.createFile(io, "stderr.txt", .{});
    const saved: i32 = @intCast(linux.dup(2));
    try std.testing.expectEqual(@as(usize, 2), linux.dup2(file.handle, 2));
    var model: D.Model = .{};
    if (@hasDecl(D, "setup")) D.setup(S, &model);
    var inst: D.Instance = .{};
    for ([_]f64{ 1, 1, 2 }, 0..) |v, k| {
        var x: [n_u]f64 = @splat(0);
        x[@backingInt(D.U.p)] = v;
        D.display(S, &x, &model, &inst, .{ .kind = .tran, .t = @floatFromInt(k) });
    }
    _ = linux.dup2(saved, 2);
    _ = linux.close(saved);
    file.close(io);
    const got = try tmp.dir.readFileAlloc(io, "stderr.txt", std.testing.allocator, .unlimited);
    defer std.testing.allocator.free(got);
    try std.testing.expectEqualStrings(
        "v=1\nWARNING: t=0 w\nm=1\n" ++
            "v=1\nWARNING: t=1 w\n" ++
            "v=2\nWARNING: t=2 w\nm=2\n",
        got,
    );
}
