//! The call side of the VPI negative-input table (`tests/vpi_negative/`
//! holds the entry points a C application calls): what an application's
//! derivtf returns and what a device library hands back reach VerA as input,
//! and each refusal is a `vpi_chk_error` code and a 0 or empty answer, never
//! a crash. Driven in process because no C application can reach the library
//! side: VerA builds and loads the device itself. Cites IEEE 1364-2005 §27.4,
//! VAMS-2023 §12.32.2.

const std = @import("std");
const vpi = @import("vpi_rt");
const abi = vpi.abi;
const user = vpi.user;
const Table = vpi.Table;

var null_partials: abi.Partials = .{ .count = 2, .derivative_of = null, .derivative_wrt = null };

/// The hops the library is handed at `attach`, kept to call back with.
var hop_call: ?vpi.analog.HostCall = null;
var hop_out: ?vpi.analog.HostOut = null;

test {
    // The library's `export fn`s, which its C half calls.
    std.testing.refAllDecls(vpi);
}

// ---- private ----

/// The code of the error `vpi_chk_error` reports, or null when none.
fn errorCode() ?[]const u8 {
    var info: abi.ErrorInfo = undefined;
    if (vpi.status.vpi_chk_error(&info) == 0) return null;
    return std.mem.span(info.code);
}

/// A design of one module `top` with one analog call `$c(V)`, its row the
/// library's call 0, opened in the session. Returns the call's row.
fn openDesign(arena: std.mem.Allocator) !Table.Obj {
    const gpa = std.testing.allocator;
    vpi.session.init(gpa);
    var b: Table.Builder = .init(arena);
    const m = try b.row(.{ .vtype = @intCast(user.vpiModule), .class = .none, .scope = .none, .name = try b.str("top"), .size = 0, .payload = 0 });
    const c = try b.row(.{ .vtype = @intCast(user.vpiSysFuncCall), .class = .systf, .scope = m, .name = try b.str("$c"), .size = 0, .payload = 0 });
    const arg = try b.row(.{ .vtype = @intCast(user.vpiAccessFunc), .class = .none, .scope = m, .name = try b.str("V"), .size = 0, .payload = 0 });
    try b.list(c, @intCast(user.vpiArgument), &.{arg});
    const t = try arena.create(Table);
    t.* = try b.finish(.{ .n_modules = 1, .top = &.{m}, .search_up = true, .analog = true });
    try vpi.session.open(gpa, t);
    return c;
}

fn register(derivtf: ?*const fn (*abi.CbData) callconv(.c) ?*abi.Partials) !void {
    var tf = "$c".*;
    const reg: abi.AnalogSystfData = .{ .type = user.vpiAnalogSysFunc, .sysfunctype = user.vpiRealFunc, .tfname = &tf, .calltf = null, .compiletf = null, .sizetf = null, .derivtf = derivtf, .user_data = null };
    try std.testing.expect(vpi.systf.vpi_register_analog_systf(&reg) != null);
}

fn nullPartials(_: *abi.CbData) callconv(.c) ?*abi.Partials {
    return &null_partials;
}

/// A device library of one analog call that solves nothing.
const OneCall = struct {
    fn zero() callconv(.c) usize {
        return 0;
    }
    fn one() callconv(.c) usize {
        return 1;
    }
    fn outs(_: usize) callconv(.c) u64 {
        return 0;
    }
    fn hop(_: ?*anyopaque, _: ?vpi.analog.HostCall, _: ?vpi.analog.HostOut) callconv(.c) void {}
    fn open(_: u8) callconv(.c) void {}
    fn solve(_: f64, _: f64, _: bool, _: bool) callconv(.c) bool {
        return true;
    }
    fn none() callconv(.c) void {}
    fn xs() callconv(.c) [*]const f64 {
        return &[0]f64{};
    }
    fn row(_: usize, _: *[4]i32) callconv(.c) void {}
    fn rows(_: [*]f64) callconv(.c) void {}
    fn ac(_: f64, _: [*]f64, _: [*]f64) callconv(.c) bool {
        return false;
    }
    fn bp(_: f64) callconv(.c) f64 {
        return std.math.inf(f64);
    }
    fn node(_: [*]const u8, _: usize) callconv(.c) isize {
        return -1;
    }
    fn keepHops(_: ?*anyopaque, call: ?vpi.analog.HostCall, out: ?vpi.analog.HostOut) callconv(.c) void {
        hop_call = call;
        hop_out = out;
    }
    const lib: vpi.analog.Lib = .{ .open = open, .solve = solve, .accept = none, .x = xs, .n_u = zero, .n_rows = zero, .row = row, .rows = rows, .n_shares = zero, .shares = rows, .systf = hop, .n_systf = one, .systf_outs = outs, .ac = ac, .breakpoint = bp, .node = node };
};

test "§12.32.2 derivtf: a positive count with NULL arrays is BADPARTIALS and declares none" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const c = try openDesign(arena.allocator());
    defer vpi.session.close();
    try register(nullPartials);
    vpi.systf.buildCalls();
    try std.testing.expectEqualStrings("BADPARTIALS", errorCode() orelse "");
    try std.testing.expectEqual(@as(usize, 0), vpi.systf.partialsOf(c).len);
}

test "a device library calling back without its ctx is NOCTX and gets 0" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    _ = try openDesign(arena.allocator());
    defer vpi.session.close();
    try register(null);
    vpi.systf.buildCalls();
    var l = OneCall.lib;
    l.systf = OneCall.keepHops;
    var b: vpi.Binding = .{};
    defer b.detach();
    try b.attach(&l, null);
    const args = [1]f64{0.5};
    var partials: [1]f64 = undefined;
    try std.testing.expectEqual(@as(f64, 0), hop_call.?(null, 0, 0, &args, 1, &partials));
    try std.testing.expectEqualStrings("NOCTX", errorCode() orelse "");
    vpi.status.clearError();
    try std.testing.expectEqual(@as(f64, 0), hop_out.?(null, 0, 0, 1, &args, 1, &partials));
    try std.testing.expectEqualStrings("NOCTX", errorCode() orelse "");
}

test "a library call index that names no call object of the design is refused, 0" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    _ = try openDesign(arena.allocator());
    defer vpi.session.close();
    try register(null);
    vpi.systf.buildCalls();
    var b: vpi.Binding = .{};
    defer b.detach();
    try b.attach(&OneCall.lib, null);
    const args = [1]f64{0.5};
    var partials: [1]f64 = undefined;
    try std.testing.expectEqual(@as(f64, 0), b.call(0, 1, &args, &partials));
    try std.testing.expect(errorCode() != null);
}
