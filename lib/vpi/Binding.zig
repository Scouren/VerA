//! One attached device library (VerA #84): its call table mapped onto the
//! call rows of its table, the §12.22.2 outputs its calls put, and the
//! solution it holds. The time walk over it is `analog_walk.zig`'s.
//! Cites: VAMS-2023 §12.22.2, §12.32.1, §12.32.3; IEEE 1364-2005 §27.31.
//!
//! Contents:
//! - fields `lib`, `own`, `outer`, `flow_u`, `n_x`, `now_vals`, `prev_react`, `vals_fresh`, `ac_x`, `t_accepted`, `have_solution`, `open_step`, `reject_step`, `awaiting`, `fail_converge`, `call_obj`, `call_outs`, `outs`, `arg_values`
//! - `pub const run`, `sweep`, `attempt`, `accept`, `refreshRows` (`analog_walk.zig`)
//! - `pub fn attach(b: *Binding, l: *const analog.Lib, own: ?*const Table) error{OutOfMemory}!void`
//! - `pub fn detach(b: *Binding) void`
//! - `pub fn call(b: *Binding, inst: usize, k: usize, args: []const f64, partials: []f64) f64`
//! - `pub fn output(b: *const Binding, inst: usize, k: usize, j: usize, args: []const f64, partials: []f64) f64`

const std = @import("std");
const assert = std.debug.assert;
const Table = @import("vpi_table");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const analog = @import("analog.zig");
const analog_call = @import("analog_call.zig");
const analog_walk = @import("analog_walk.zig");
const session = @import("session.zig");
const status = @import("status.zig");
const systf = @import("systf.zig");
const Handles = @import("Handles.zig");
const Obj = Table.Obj;
const Out = analog_call.Out;
const OutKey = analog_call.OutKey;

lib: ?*const analog.Lib = null,

/// The table this library's calls are rows of, when the binding owns one
/// (`attach`'s `own`, a `*! library`'s); while entered, the open table it
/// stands in for is `outer`.
own: ?*const Table = null,
outer: ?*const Table = null,

/// Per `Lib.row`: the unknown that is a potential source's flow, -1 for none.
flow_u: []i32 = &.{},

/// How many unknowns `Lib.x` holds: 0 for a host that binds VerA only for
/// the calls and keeps its solution to itself.
n_x: usize = 0,

/// Each row's (resistive, reactive) value at the current x, then each
/// instance's share of a shared row, the same way.
now_vals: []f64 = &.{},

/// The same rows' and shares' reactive value at the last ACCEPTED
/// solution: the other operand of the backward-Euler difference.
prev_react: []f64 = &.{},

vals_fresh: bool = false,

/// §12.8's small-signal solution, every unknown's real part then every
/// imaginary part (`Lib.ac`); meaningful while the frequency is not 0.
ac_x: []f64 = &.{},

/// The latest converged and accepted solution's time.
t_accepted: f64 = 0,

/// A solution has been attempted, so x means something.
have_solution: bool = false,

/// A later-than-first solution is attempted and not yet accepted.
open_step: bool = false,

/// §12.36 vpiRejectTransientStep was called on the open step.
reject_step: bool = false,

/// A solution is attempted and not yet accepted, first one included.
awaiting: bool = false,

/// §12.36 vpiTransientFailConverge was called on the awaiting solution.
fail_converge: bool = false,

/// Per device call index `k`: the call row whose payload is `k`, or `.none`.
call_obj: []Obj = &.{},

/// Per device call index: the arguments the device reads back after the
/// call (`contract.Systf.outs`, bit j - 1 for argument j).
call_outs: []u64 = &.{},

/// Per (call, host instance): its latest calltf's output arguments.
outs: std.AutoHashMapUnmanaged(OutKey, Out) = .empty,

/// Each call argument's value at the latest evaluation, by row: what
/// `vpi_get_value` answers for an argument with no value of its own.
arg_values: std.AutoHashMapUnmanaged(Obj, f64) = .empty,

pub const run = analog_walk.run;
pub const sweep = analog_walk.sweep;
pub const attempt = analog_walk.attempt;
pub const accept = analog_walk.accept;
pub const refreshRows = analog_walk.refreshRows;

const Binding = @This();

/// Binds library `l` and reads its row table and call table. `own` is the
/// library's own table (a `*! library`'s), which the binding makes the open
/// one while its calls and walk run, its compiletf/derivtf run here; null
/// binds the calls to the open table and makes this the binding the
/// routines answer for outside any call. Asserts `b` is not attached.
pub fn attach(b: *Binding, l: *const analog.Lib, own: ?*const Table) error{OutOfMemory}!void {
    assert(b.lib == null);
    const gpa = session.s.gpa;
    b.* = .{ .lib = l, .own = own };
    errdefer b.detach();
    const prev = analog.enter(b);
    defer analog.leave(b, prev);
    const t = session.s.table.?;
    const n_calls = l.n_systf();
    b.call_obj = try gpa.alloc(Obj, n_calls);
    b.call_outs = try gpa.alloc(u64, n_calls);
    @memset(b.call_obj, .none);
    // The emitter wrote each call row's payload as its `Device.systf` row k.
    for (t.rows.items(.class), t.rows.items(.payload), 0..) |c, k, i| {
        if (c == .systf and k < n_calls) b.call_obj[k] = @fromBackingInt(@as(u32, @intCast(i)));
    }
    for (b.call_outs, 0..) |*m, k| m.* = l.systf_outs(k);
    if (own != null) systf.buildCalls();
    if (n_calls != 0) l.systf(b, analog_call.deviceCall, analog_call.deviceOut);
    const n = l.n_rows();
    b.flow_u = try gpa.alloc(i32, n);
    const n_vals = n + l.n_shares();
    b.now_vals = try gpa.alloc(f64, 2 * n_vals);
    b.prev_react = try gpa.alloc(f64, n_vals);
    @memset(b.prev_react, 0);
    b.n_x = l.n_u();
    b.ac_x = try gpa.alloc(f64, 2 * b.n_x);
    for (b.flow_u, 0..) |*u, k| {
        var m: [4]i32 = undefined;
        l.row(k, &m);
        u.* = m[3];
    }
    if (own == null) analog.installed = b;
    assert(b.call_obj.len == b.call_outs.len);
    assert(b.now_vals.len == 2 * b.prev_react.len);
}

/// Unbinds the library and frees what `attach` and the analyses built, and
/// clears the point. Safe on a binding never attached.
pub fn detach(b: *Binding) void {
    assert(analog.active != b);
    const gpa = session.s.gpa;
    gpa.free(b.call_obj);
    gpa.free(b.call_outs);
    var it = b.outs.valueIterator();
    while (it.next()) |o| {
        gpa.free(o.buf);
        gpa.free(o.put);
    }
    b.outs.deinit(gpa);
    b.arg_values.deinit(gpa);
    analog_call.freeDerivs(b);
    gpa.free(b.flow_u);
    gpa.free(b.now_vals);
    gpa.free(b.prev_react);
    gpa.free(b.ac_x);
    if (analog.installed == b) analog.installed = null;
    b.* = .{};
    analog.setPoint(null, 0, 0, 0);
}

/// `contract.SystfHost.call` for host instance `inst` of the device: runs
/// the registration's calltf "each time the system task or function is
/// invoked during simulation execution" (§12.32.1), call `k` active.
/// Returns what calltf put on the call (§12.30); `partials` receives what
/// it put on §12.22.1 derivative objects, 0 elsewhere. A `k` with no call
/// row is refused (AMBIGUOUS) and returns 0. Asserts `partials.len == args.len`.
pub fn call(b: *Binding, inst: usize, k: usize, args: []const f64, partials: []f64) f64 {
    assert(partials.len == args.len);
    @memset(partials, 0);
    const obj = if (k < b.call_obj.len) b.call_obj[k] else Obj.none;
    if (obj == .none) {
        status.fail("AMBIGUOUS", "this analog system function call is not one call object of the design (a module instantiated twice shares its calls' source)", .{});
        return 0;
    }
    const prev = analog.enter(b);
    defer analog.leave(b, prev);
    const gpa = session.s.gpa;
    const t = session.s.table.?;
    const n = args.len;
    const reg = systf.find(t.string(t.rows.items(.name)[@backingInt(obj)]), .analog) orelse return 0;
    const items = t.listOf(obj, @intCast(user.vpiArgument));
    for (items[0..@min(n, items.len)], 0..) |a, j| b.arg_values.put(gpa, a, args[j]) catch {
        status.fail("NOMEM", "this analog system function call's arguments could not be recorded", .{});
        return 0;
    };
    const g = session.s.systfs.pool.items.items[reg].analog;
    const f = g.calltf orelse return 0;
    // This call's outputs start over: an argument calltf does not put
    // keeps its value (`output`).
    if (b.call_outs[k] != 0) {
        const e = b.outs.getOrPut(gpa, .{ .k = k, .inst = inst }) catch return analog_call.oom();
        if (!e.found_existing) {
            const buf = gpa.alloc(f64, n * (n + 1)) catch {
                b.outs.removeByPtr(e.key_ptr);
                return analog_call.oom();
            };
            const put = gpa.alloc(bool, n) catch {
                gpa.free(buf);
                b.outs.removeByPtr(e.key_ptr);
                return analog_call.oom();
            };
            e.value_ptr.* = .{ .buf = buf, .put = put, .n = n };
        }
        const rec = e.value_ptr.*;
        assert(rec.n == n); // one call site always passes the same arguments
        @memcpy(rec.val(), args);
        @memset(rec.put, false);
        @memset(rec.part(), 0);
    }
    var st: analog_call.Active = .{ .b = b, .obj = obj, .k = k, .inst = inst, .result = 0, .partials = partials };
    const r = &session.s.systfs;
    const outer = .{ analog_call.active_call, r.active, r.active_reg, r.calling, r.active_inst };
    analog_call.active_call = &st;
    r.active, r.active_reg, r.calling, r.active_inst = .{ obj, reg, true, inst };
    defer analog_call.active_call, r.active, r.active_reg, r.calling, r.active_inst = outer;
    var cb: abi.CbData = .{ .reason = 0, .cb_rtn = null, .obj = Handles.object(obj), .time = null, .value = null, .index = 0, .user_data = g.user_data };
    _ = f(&cb);
    return st.result;
}

/// `contract.SystfHost.out` for host instance `inst`: argument j (1-based)
/// of call k as that instance's latest calltf left it (§12.22.2), with its
/// partials; an argument calltf put nothing on is unchanged (partial 1 on
/// itself). j outside 1..`args.len` returns 0. Asserts `partials.len == args.len`.
pub fn output(b: *const Binding, inst: usize, k: usize, j: usize, args: []const f64, partials: []f64) f64 {
    assert(partials.len == args.len);
    const n = args.len;
    @memset(partials, 0);
    if (j == 0 or j > n) return 0;
    const o = b.outs.get(.{ .k = k, .inst = inst }) orelse {
        partials[j - 1] = 1;
        return args[j - 1];
    };
    if (o.n != n or !o.put[j - 1]) {
        partials[j - 1] = 1;
        return args[j - 1];
    }
    @memcpy(partials, o.part()[(j - 1) * n ..][0..n]);
    return o.val()[j - 1];
}

test "§12.22.2 Binding.output: an argument calltf put nothing on reads back unchanged" {
    const b: Binding = .{};
    const args = [3]f64{ 1.5, -2, 4 };
    var partials: [3]f64 = undefined;
    try std.testing.expectEqual(@as(f64, -2), b.output(0, 7, 2, &args, &partials));
    try std.testing.expectEqualSlices(f64, &.{ 0, 1, 0 }, &partials);
    try std.testing.expectEqual(@as(f64, 0), b.output(0, 7, 0, &args, &partials));
    try std.testing.expectEqual(@as(f64, 0), b.output(0, 7, 4, &args, &partials));
}
