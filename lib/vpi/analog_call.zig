//! An analog system task or function call while it runs: its arguments,
//! returned value, output arguments (§12.22.2) and derivative objects
//! (§12.22.1, §12.32.2), as the routines read and put them (old
//! `old-final:src/vpi/analog_call.zig`).
//! Cites: VAMS-2023 §12.22.1, §12.22.2, §12.30, §12.32.2, §12.32.3.
//!
//! Contents:
//! - `pub const Out` (`val`, `part`), `pub const OutKey`, `pub const Active`, `pub var active_call`, `pub const Deriv`
//! - `pub fn live(index: u32, gen: u32) bool`, `pub fn freeDerivs(b: *const Binding) void`, `pub fn reset() void`
//! - `pub fn deviceCall`, `pub fn deviceOut` (`contract.vpi_lib.HostCall`, `HostOut`)
//! - `pub fn oom() f64`
//! - `pub fn putArg(o: Obj, v: f64) bool`, `pub fn argValue(o: Obj) ?f64`, `pub fn putResult(o: Obj, v: f64) bool`
//! - `pub fn asDeriv(h: abi.vpiHandle) ?*Deriv`, `pub fn derivative(ref1: abi.vpiHandle, ref2: abi.vpiHandle) abi.vpiHandle`, `pub fn putDerivative(dv: *Deriv, v: f64) bool`

const std = @import("std");
const assert = std.debug.assert;
const Table = @import("vpi_table");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const analog = @import("analog.zig");
const session = @import("session.zig");
const status = @import("status.zig");
const systf = @import("systf.zig");
const Handles = @import("Handles.zig");
const Binding = @import("Binding.zig");
const Obj = Table.Obj;

/// §12.22.2 one call's output arguments, as its latest calltf left them:
/// `val[j - 1]` and row j - 1 of `part` for each argument j with
/// `put[j - 1]`. `buf` holds `val` then `part`.
pub const Out = struct {
    buf: []f64,
    put: []bool,
    n: usize,

    /// The n values.
    pub fn val(o: Out) []f64 {
        assert(o.buf.len == o.n * (o.n + 1));
        return o.buf[0..o.n];
    }

    /// The n x n partials, row j - 1 for argument j.
    pub fn part(o: Out) []f64 {
        assert(o.buf.len == o.n * (o.n + 1));
        return o.buf[o.n..];
    }
};

/// Which output record: device call k, run for host instance `inst`.
pub const OutKey = struct { k: usize, inst: usize };

/// The call whose §12.32 calltf is running.
pub const Active = struct { b: *Binding, obj: Obj, k: usize, inst: usize, result: f64, partials: []f64 };

pub var active_call: ?*Active = null;

/// One derivative handle (`Handles` kind `.deriv`): its binding, its call
/// and (of, wrt) in §12.32.2's numbering, and the value last put.
pub const Deriv = struct { b: *const Binding, call: Obj, of: c_int, wrt: c_int, value: f64 = 0 };

var derivs: Handles.Pool(Deriv) = .empty;

/// Whether row `index` at generation `gen` is a live derivative handle.
pub fn live(index: u32, gen: u32) bool {
    return derivs.get(index, gen) != null;
}

/// `Binding.detach`: every derivative handle it handed out goes stale.
pub fn freeDerivs(b: *const Binding) void {
    for (derivs.items.items, derivs.gens.items, 0..) |dv, g, i| if (g % 2 == 1 and dv.b == b) derivs.remove(@intCast(i));
}

/// `session.close`: no derivative handle survives it.
pub fn reset() void {
    derivs.deinit(session.s.gpa);
    derivs = .empty;
    active_call = null;
}

/// `HostCall`: `Binding.call` behind the library's C ABI. A library that
/// passes back no `ctx` is refused (NOCTX) and gets 0.
pub fn deviceCall(ctx: ?*anyopaque, inst: usize, k: usize, args: [*]const f64, n: usize, partials: [*]f64) callconv(.c) f64 {
    const b: *Binding = @ptrCast(@alignCast(ctx orelse return noCtx()));
    assert(b.lib != null);
    return b.call(inst, k, args[0..n], partials[0..n]);
}

/// `HostOut`: `Binding.output` behind the library's C ABI.
pub fn deviceOut(ctx: ?*anyopaque, inst: usize, k: usize, j: usize, args: [*]const f64, n: usize, partials: [*]f64) callconv(.c) f64 {
    const b: *const Binding = @ptrCast(@alignCast(ctx orelse return noCtx()));
    assert(b.lib != null);
    return b.output(inst, k, j, args[0..n], partials[0..n]);
}

/// Records NOMEM for `Binding.call`, which returns this 0.
pub fn oom() f64 {
    status.fail("NOMEM", "out of memory for a call's output arguments", .{});
    return 0;
}

/// §12.30 onto argument j of the call calltf runs for: the value the device
/// reads back as that variable (§12.22.2). False when `o` is no argument of
/// that call; an argument the device does not read back is refused (NOPUT).
pub fn putArg(o: Obj, v: f64) bool {
    const st = active_call orelse return false;
    const j = argPosition(st.obj, o) orelse return false;
    const out = outputOf(st, j, "vpi_put_value") orelse return true;
    out.val()[j - 1] = v;
    out.put[j - 1] = true;
    return true;
}

/// §12.16 for an analog call argument that has no value of its own: its
/// value at the latest evaluation.
pub fn argValue(o: Obj) ?f64 {
    const b = analog.bound() orelse return null;
    return b.arg_values.get(o);
}

/// §12.30 onto the call calltf runs for: its returned value. False when `o`
/// is not that call.
pub fn putResult(o: Obj, v: f64) bool {
    const st = active_call orelse return false;
    if (o != st.obj) return false;
    st.result = v;
    return true;
}

/// `h` as a derivative handle of the binding the routines answer for, or null.
pub fn asDeriv(h: abi.vpiHandle) ?*Deriv {
    const d = Handles.decode(h) orelse return null;
    if (d.kind != .deriv) return null;
    const dv = derivs.get(d.index, d.gen) orelse return null;
    if (dv.b != (analog.bound() orelse return null)) return null;
    return dv;
}

/// §12.22.1 `vpi_handle_multi(vpiDerivative, ref1, ref2)`: the partial of
/// the running call's result or argument `ref1` with respect to argument
/// `ref2`, if derivtf declared it (§12.32.2). Null, with an error, outside a
/// calltf or for an undeclared pair. A repeated request returns the first handle.
pub fn derivative(ref1: abi.vpiHandle, ref2: abi.vpiHandle) abi.vpiHandle {
    const st = active_call orelse {
        status.fail("NOCALL", "vpi_handle_multi(vpiDerivative): no analog system task or function call is running", .{});
        return null;
    };
    const of = position(st.obj, ref1) orelse {
        status.fail("NOTARG", "vpi_handle_multi(vpiDerivative): the first handle is neither the call nor one of its arguments", .{});
        return null;
    };
    const wrt = position(st.obj, ref2) orelse 0;
    if (wrt == 0) {
        status.fail("NOTARG", "vpi_handle_multi(vpiDerivative): a derivative is taken with respect to an argument", .{});
        return null;
    }
    for (systf.partialsOf(st.obj)) |p| {
        if (p.of != of or p.wrt != wrt) continue;
        for (derivs.items.items, derivs.gens.items, 0..) |dv, g, i| {
            if (g % 2 == 1 and dv.b == st.b and dv.call == st.obj and dv.of == of and dv.wrt == wrt) return Handles.encode(.deriv, @intCast(i), g);
        }
        const at = derivs.add(session.s.gpa, .{ .b = st.b, .call = st.obj, .of = of, .wrt = wrt }) catch {
            status.fail("NOMEM", "vpi_handle_multi(vpiDerivative): out of memory", .{});
            return null;
        };
        return Handles.encode(.deriv, at.index, at.gen);
    }
    status.fail("UNDECLARED", "vpi_handle_multi(vpiDerivative): d({d})/d({d}) was not declared by derivtf", .{ of, wrt });
    return null;
}

/// §12.32.2 "values can then be contributed to the derivative using the
/// vpi_put_value function in the calltf call back": a partial of the
/// returned value, or of an argument the device reads back (§12.22.2).
pub fn putDerivative(dv: *Deriv, v: f64) bool {
    assert(dv.of >= 0);
    assert(dv.wrt >= 1);
    const st = active_call orelse {
        status.fail("NOCALL", "vpi_put_value: a derivative takes a value during its call's calltf", .{});
        return false;
    };
    if (dv.call != st.obj) {
        status.fail("NOCALL", "vpi_put_value: that derivative belongs to another call", .{});
        return false;
    }
    const j: usize = @intCast(dv.wrt - 1);
    if (dv.of != 0) {
        const of: usize = @intCast(dv.of);
        const out = outputOf(st, of, "vpi_put_value") orelse return false;
        if (j >= out.n) return false;
        out.part()[(of - 1) * out.n + j] = v;
        out.put[of - 1] = true;
        dv.value = v;
        return true;
    }
    if (j >= st.partials.len) return false;
    st.partials[j] = v;
    dv.value = v;
    return true;
}

// ---- private ----

/// The running call's output record when argument j is one the device reads
/// back, else null with a NOPUT error.
fn outputOf(st: *const Active, j: usize, routine: []const u8) ?Out {
    assert(j >= 1);
    const t = session.s.table.?;
    const name = t.string(t.rows.items(.name)[@backingInt(st.obj)]);
    if (j > 64 or (st.b.call_outs[st.k] >> @intCast(j - 1)) & 1 == 0) {
        status.fail("NOPUT", "{s}: argument {d} of `{s}` is not a variable the design reads back after the call (§12.22.2)", .{ routine, j, name });
        return null;
    }
    const out = st.b.outs.get(.{ .k = st.k, .inst = st.inst }) orelse return null;
    // A host that calls with fewer arguments than the site has made a
    // shorter record: the application asked past it.
    if (j > out.n) {
        status.fail("NOPUT", "{s}: argument {d} of `{s}` was not passed to this call, which has {d}", .{ routine, j, name, out.n });
        return null;
    }
    return out;
}

/// Which argument (1-based) of call `call` the row `o` is, or null.
fn argPosition(call: Obj, o: Obj) ?usize {
    const t = session.s.table.?;
    for (t.listOf(call, @intCast(user.vpiArgument)), 0..) |a, j| if (a == o) return j + 1;
    return null;
}

/// Which §12.32.2 position `h` is on call `call`: 0 the call itself, 1.. its
/// arguments, null for neither.
fn position(call: Obj, h: abi.vpiHandle) ?c_int {
    const o = Handles.asObject(h) orelse return null;
    if (o == call) return 0;
    return @intCast(argPosition(call, o) orelse return null);
}

/// A library that hands back no `ctx` calls no binding.
fn noCtx() f64 {
    status.fail("NOCTX", "a device library called back without the context VerA handed it", .{});
    return 0;
}

/// A hand-written library of one call, `$dbl(x)`, and the registration's
/// callbacks: calltf puts 2·x on the call and 2 on d(result)/d(x), which
/// derivtf declared.
const Dbl = struct {
    var arg: Obj = .none;
    fn zero() callconv(.c) usize {
        return 0;
    }
    fn one() callconv(.c) usize {
        return 1;
    }
    fn outs(_: usize) callconv(.c) u64 {
        return 0;
    }
    fn hop(_: ?*anyopaque, _: ?analog.HostCall, _: ?analog.HostOut) callconv(.c) void {}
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
    const lib: analog.Lib = .{ .open = open, .solve = solve, .accept = none, .x = xs, .n_u = zero, .n_rows = zero, .row = row, .rows = rows, .n_shares = zero, .shares = rows, .systf = hop, .n_systf = one, .systf_outs = outs, .ac = ac, .breakpoint = bp, .node = node };

    fn calltf(cb: *abi.CbData) callconv(.c) c_int {
        var v: abi.Value = .{ .format = user.vpiRealVal, .value = .{ .real = 0 } };
        @import("value.zig").vpi_get_value(Handles.object(arg), &v);
        var out: abi.Value = .{ .format = user.vpiRealVal, .value = .{ .real = 2 * v.value.real } };
        _ = @import("value_put.zig").vpi_put_value(cb.obj, &out, null, user.vpiNoDelay);
        var two: abi.Value = .{ .format = user.vpiRealVal, .value = .{ .real = 2 } };
        _ = @import("value_put.zig").vpi_put_value(derivative(cb.obj, Handles.object(arg)), &two, null, user.vpiNoDelay);
        return 0;
    }
    fn derivtf(_: *abi.CbData) callconv(.c) ?*abi.Partials {
        const S = struct {
            var of = [1]c_int{0};
            var wrt = [1]c_int{1};
            var p: abi.Partials = .{ .count = 1, .derivative_of = &of, .derivative_wrt = &wrt };
        };
        return &S.p;
    }
};

// Oracle: §12.32.2's own reading, by hand: calltf put 2·x on the call and
// 2 on the declared d(result)/d(x), so `Binding.call` at x = 3 answers 6
// and partial 2 (a library's Newton step reads both).
test "§12.32.2 Binding.call: the calltf's returned value and the declared partial it put" {
    const gpa = std.testing.allocator;
    session.init(gpa);
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    var b: Table.Builder = .init(arena_state.allocator());
    const m = try b.row(.{ .vtype = @intCast(user.vpiModule), .class = .none, .scope = .none, .name = try b.str("top"), .size = 0, .payload = 0 });
    const c = try b.row(.{ .vtype = @intCast(user.vpiSysFuncCall), .class = .systf, .scope = m, .name = try b.str("$dbl"), .size = 0, .payload = 0 });
    Dbl.arg = try b.row(.{ .vtype = @intCast(user.vpiAccessFunc), .class = .none, .scope = m, .name = try b.str("V"), .size = 0, .payload = 0 });
    try b.list(c, @intCast(user.vpiArgument), &.{Dbl.arg});
    const t = try b.finish(.{ .n_modules = 1, .top = &.{m}, .search_up = true, .analog = true });
    try session.open(gpa, &t);
    defer session.close();
    var name = "$dbl".*;
    const reg: abi.AnalogSystfData = .{ .type = user.vpiAnalogSysFunc, .sysfunctype = user.vpiRealFunc, .tfname = &name, .calltf = Dbl.calltf, .compiletf = null, .sizetf = null, .derivtf = Dbl.derivtf, .user_data = null };
    try std.testing.expect(systf.vpi_register_analog_systf(&reg) != null);
    systf.buildCalls();
    var bind: Binding = .{};
    defer bind.detach();
    try bind.attach(&Dbl.lib, null);
    var partials: [1]f64 = undefined;
    try std.testing.expectEqual(@as(f64, 6), bind.call(0, 0, &.{3}, &partials));
    try std.testing.expectEqual(@as(f64, 2), partials[0]);
}
