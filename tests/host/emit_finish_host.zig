//! VAMS §9.7.1 a printing device's `$finish` ends the run, and no task of
//! the pass that ran it prints after it: three accepted points of
//! `emit_finish.va` through `display` in a child process, its stderr caught
//! in a file. Oracle: the old device (`vera --emit-zig --display=emit`, the
//! same host over it in `test`) and its gate, every task waiting on
//! `zFinish == 0`, with the prints performed after the block's statements:
//! the first point prints both lines; the second runs the `$finish` (level
//! 0: no message), so neither print of that pass runs, nor any of the
//! `final_step` evaluation's, and the process exits 0 before the third.
//! device tests/host/emit_finish.va
//! display emit

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});
const linux = std.os.linux;

test "§9.7.1 a task after $finish does not print, and the run ends with status 0" {
    const io = std.testing.io;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    const file = try tmp.dir.createFile(io, "stderr.txt", .{});
    const pid = linux.fork();
    if (pid == 0) {
        _ = linux.dup2(file.handle, 2);
        var model: D.Model = .{};
        if (@hasDecl(D, "setup")) D.setup(S, &model);
        var inst: D.Instance = .{};
        for ([_]f64{ 1, 2, 3 }, 0..) |v, k| {
            var x: [n_u]f64 = @splat(0);
            x[@backingInt(D.U.p)] = v;
            D.display(S, &x, &model, &inst, .{ .kind = .tran, .t = @floatFromInt(k) });
        }
        linux.exit_group(99); // the run did not end
    }
    var status: i32 = 0;
    _ = linux.waitpid(@intCast(pid), &status, 0);
    file.close(io);
    try std.testing.expect(linux.W.IFEXITED(@bitCast(status)));
    try std.testing.expectEqual(@as(u8, 0), linux.W.EXITSTATUS(@bitCast(status)));
    const got = try tmp.dir.readFileAlloc(io, "stderr.txt", std.testing.allocator, .unlimited);
    defer std.testing.allocator.free(got);
    try std.testing.expectEqualStrings("a=1\nb=1\n", got);
}
