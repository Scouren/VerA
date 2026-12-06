//! User system tasks and functions: §12.32/§12.33 registrations -> rows a
//! compile reads (`userRows`, `width`) and the run calls (`buildCalls`'s
//! compiletf at each call site, `callDigital`'s calltf through the engine
//! seam), the per-call value a calltf puts and reads (IEEE 1364-2005 §20.3)
//! and its user data (§27.31). The digital half of old `old-final:src/vpi/systf.zig`;
//! the analog half's build-time compiletf and derivtf (`buildAnalog`); the
//! analog calltf is `analog_call.zig`'s.
//! Cites: VAMS-2023 §11.6.16, §12.18, §12.32, §12.33; IEEE 1364-2005 §20.3,
//! §26.1.1, §27.13, §27.31.
//!
//! Contents:
//! - `pub const Domain`, `pub const Reg`, `pub const Registry` (`empty`), `pub const UserRow`, `pub const UserKey`
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn reset() void`
//! - `pub fn find(name: []const u8, domain: Domain) ?u32`
//! - `pub fn userRows(arena: Allocator) Allocator.Error![]const UserRow`
//! - `pub fn width(ctx: ?*anyopaque, reg: u32) u32`
//! - `pub fn buildCalls() void`
//! - `pub fn callDigital(s: *State, at: u32) State.Error!void`
//! - `pub fn activeCall() ?Table.Obj`, `pub fn activeAnalog() ?Table.Obj`
//! - `pub const Pair`, `pub fn intAnalogNames(a: Allocator) Allocator.Error![]const []const u8`, `pub fn partialsOf(call: Table.Obj) []const Pair`
//! - `pub fn callValue(o: Table.Obj, a: Allocator) ?value.Source`
//! - `pub fn putResult(o: Table.Obj, value_p: ?*abi.Value) bool`
//! - `pub fn callProp(o: Table.Obj, prop: c_int) ?c_int`
//! - `pub fn userSystfOf(o: Table.Obj) ?abi.vpiHandle`
//! - `pub fn all(a: Allocator) Allocator.Error![]abi.vpiHandle`
//! - `pub fn vpi_register_systf`, `vpi_get_systf_info`, `vpi_put_userdata`, `vpi_get_userdata`, `vpi_register_analog_systf`, `vpi_get_analog_systf_info`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");
const value = @import("value.zig");
const State = std_sim.State;
const Program = std_sim.Program;
const Obj = Table.Obj;
const SystfData = abi.SystfData;
const AnalogSystfData = abi.AnalogSystfData;

pub const Domain = enum { digital, analog };

/// One registration: its domain's data as given (the name the
/// registration's own copy) and a sized function's width once asked.
pub const Reg = struct {
    domain: Domain,
    digital: SystfData = std.mem.zeroes(SystfData),
    analog: AnalogSystfData = std.mem.zeroes(AnalogSystfData),
    name: [:0]u8,
    size: ?u32 = null,
};

/// The session's registrations (`session.s.systfs`), and the call being
/// run.
pub const Registry = struct {
    pool: Handles.Pool(Reg) = .empty,
    /// The registrations in registration order.
    order: std.ArrayList(u32) = .empty,
    /// Per `userRows` row, its registration.
    digital_rows: std.ArrayList(u32) = .empty,
    /// The call row whose compiletf, sizetf or calltf runs, and its registration.
    active: Obj = .none,
    active_reg: u32 = none,
    /// The active call's calltf is running (not its compiletf or sizetf):
    /// its value is readable and writable (§12.30 NOTE).
    calling: bool = false,
    /// §27.31 each call row's user data.
    userdata: std.AutoHashMapUnmanaged(UserKey, ?*anyopaque) = .empty,
    /// The host instance an analog calltf runs for (`Binding.call`).
    active_inst: usize = 0,
    /// Per `Program.Systf` (its `extra` index), the call row.
    by_extra: std.AutoHashMapUnmanaged(u32, Obj) = .empty,
    /// §12.32.2 the partials each analog call's derivtf declared (owned).
    partials: std.AutoHashMapUnmanaged(Obj, []const Pair) = .empty,

    pub const empty: Registry = .{};
};

/// §27.31 user data's key: the call row, the table it is a row of (a
/// `*! library` binding has its own), and the host instance whose call is
/// running (an analog call's per-instance state; 0 elsewhere).
pub const UserKey = struct { o: Obj, table: usize, inst: usize };

/// §12.32.2 one declared partial: d(argument `of`)/d(argument `wrt`), 0 the result.
pub const Pair = struct { of: c_int, wrt: c_int };

/// A digital registration as the compile reads it (`sema.digital.UserSystf`);
/// `functype` 0 int, 1 real, 2 time, 3 sized, 4 sized signed.
pub const UserRow = struct { name: []const u8, task: bool, functype: u8 };

const none = std.math.maxInt(u32);

/// Whether row `index` at generation `gen` is a live registration.
pub fn live(index: u32, gen: u32) bool {
    return session.s.systfs.pool.get(index, gen) != null;
}

/// `session.close`: every registration and its name; every handle stale.
pub fn reset() void {
    const r = &session.s.systfs;
    const gpa = session.s.gpa;
    for (r.order.items) |i| gpa.free(r.pool.items.items[i].name);
    r.pool.deinit(gpa);
    r.order.deinit(gpa);
    r.digital_rows.deinit(gpa);
    r.userdata.deinit(gpa);
    r.by_extra.deinit(gpa);
    var it = r.partials.valueIterator();
    while (it.next()) |p| gpa.free(p.*);
    r.partials.deinit(gpa);
    session.s.systfs = .empty;
}

/// The registration of `name` in `domain`, or null.
pub fn find(name: []const u8, domain: Domain) ?u32 {
    const r = &session.s.systfs;
    for (r.order.items) |i| {
        const g = r.pool.items.items[i];
        if (g.domain == domain and std.mem.eql(u8, g.name, name)) return i;
    }
    return null;
}

/// The digital registrations, in registration order, for the compile
/// (`sema.digital.UserSystfs.rows`; `width`'s `reg` indexes them).
pub fn userRows(arena: Allocator) Allocator.Error![]const UserRow {
    const r = &session.s.systfs;
    r.digital_rows.clearRetainingCapacity();
    var out: std.ArrayList(UserRow) = .empty;
    for (r.order.items) |i| {
        const g = r.pool.items.items[i];
        if (g.domain != .digital) continue;
        try r.digital_rows.append(session.s.gpa, i);
        try out.append(arena, .{
            .name = g.name,
            .task = g.digital.type == user.vpiSysTask,
            .functype = switch (g.digital.sysfunctype) {
                user.vpiRealFunc => 1,
                user.vpiTimeFunc => 2,
                user.vpiSizedFunc => 3,
                user.vpiSizedSignedFunc => 4,
                else => 0,
            },
        });
    }
    return out.items;
}

/// IEEE 1364-2005 §26.1.1: sized function `reg`'s width, its sizetf asked
/// the first time only (32 without one; an answer below 1 is 1).
pub fn width(ctx: ?*anyopaque, reg: u32) u32 {
    _ = ctx;
    const r = &session.s.systfs;
    return widthOf(&r.pool.items.items[r.digital_rows.items[reg]]);
}

/// §12.32.1: each digital call site's compiletf (and a sized function's
/// sizetf), in call order, before cbEndOfCompile; the call is active
/// (`vpi_handle(vpiSysTfCall, NULL)`).
pub fn buildCalls() void {
    const t = session.s.table orelse return;
    if (t.analog) return buildAnalog(t);
    const p = session.s.program orelse return;
    const r = &session.s.systfs;
    var calls: std.ArrayList(struct { site: u32, o: Obj }) = .empty;
    defer calls.deinit(session.s.gpa);
    for (t.rows.items(.class), 0..) |c, i| {
        if (c != .systf) continue;
        const o: Obj = @fromBackingInt(@as(u32, @intCast(i)));
        calls.append(session.s.gpa, .{ .site = t.propOf(o, Table.k.systf_site) orelse 0, .o = o }) catch return;
    }
    std.mem.sort(@TypeOf(calls.items[0]), calls.items, {}, struct {
        fn lt(_: void, a: @TypeOf(calls.items[0]), b: @TypeOf(calls.items[0])) bool {
            return a.site < b.site;
        }
    }.lt);
    for (calls.items) |c| {
        const at = t.rows.items(.payload)[@backingInt(c.o)];
        const reg = r.digital_rows.items[p.extraData(Program.Systf, at).reg];
        const g = &r.pool.items.items[reg];
        // §20.3: a task "can be used in the same places a Verilog HDL task
        // can be used", never in an expression (the host refuses the run).
        if (g.digital.type == user.vpiSysTask and t.rows.items(.vtype)[@backingInt(c.o)] == user.vpiSysFuncCall) continue;
        const outer = .{ r.active, r.active_reg, r.calling };
        r.active, r.active_reg, r.calling = .{ c.o, reg, false };
        defer r.active, r.active_reg, r.calling = outer;
        if (g.digital.compiletf) |f| _ = f(g.digital.user_data);
        if (g.digital.type == user.vpiSysFunc and (g.digital.sysfunctype == user.vpiSizedFunc or g.digital.sysfunctype == user.vpiSizedSignedFunc)) _ = widthOf(g);
    }
}

/// The engine seam's `systf` (`State.Vpi`): the call at `extra` index
/// `at` runs its calltf, the call active.
pub fn callDigital(s: *State, at: u32) State.Error!void {
    _ = s;
    const r = &session.s.systfs;
    const t = session.s.table orelse return;
    const p = session.s.program orelse return;
    if (r.by_extra.count() == 0) for (t.rows.items(.class), t.rows.items(.payload), 0..) |c, payload, i| {
        if (c == .systf) try r.by_extra.put(session.s.gpa, payload, @fromBackingInt(@as(u32, @intCast(i))));
    };
    const o = r.by_extra.get(at) orelse return;
    const reg = r.digital_rows.items[p.extraData(Program.Systf, at).reg];
    const f = r.pool.items.items[reg].digital.calltf orelse return;
    const ud = r.pool.items.items[reg].digital.user_data;
    const outer = .{ r.active, r.active_reg, r.calling };
    r.active, r.active_reg, r.calling = .{ o, reg, true };
    defer r.active, r.active_reg, r.calling = outer;
    _ = f(ud);
}

/// The call row whose compiletf, sizetf or calltf is running, or null.
pub fn activeCall() ?Obj {
    const a = session.s.systfs.active;
    return if (a == .none) null else a;
}

/// The analog call row whose compiletf, derivtf or calltf is running, or null.
pub fn activeAnalog() ?Obj {
    const r = &session.s.systfs;
    if (r.active == .none or r.active_reg == none) return null;
    return if (r.pool.items.items[r.active_reg].domain == .analog) r.active else null;
}

/// The analog system functions registered vpiIntFunc (§12.32.1): the names
/// a device is compiled to call as integers (`Config.int_systfs`). The
/// slice is `a`'s; the names are the registrations' until `reset`.
pub fn intAnalogNames(a: Allocator) Allocator.Error![]const []const u8 {
    const r = &session.s.systfs;
    var out: std.ArrayList([]const u8) = .empty;
    for (r.order.items) |i| {
        const g = r.pool.items.items[i];
        if (g.domain == .analog and g.analog.type == user.vpiAnalogSysFunc and g.analog.sysfunctype == user.vpiIntFunc) try out.append(a, g.name);
    }
    return out.items;
}

/// The partials derivtf declared for analog call row `call`.
pub fn partialsOf(call: Obj) []const Pair {
    return session.s.systfs.partials.get(call) orelse &.{};
}

/// §26.6.19(b): the running function call's own handle reads its current
/// returned value; null for any other row.
pub fn callValue(o: Obj, a: Allocator) ?value.Source {
    _ = a;
    const r = &session.s.systfs;
    if (o != r.active or r.active == .none or !r.calling) return null;
    const res = resultSlot(o) orelse return null;
    const st = session.s.state orelse return null;
    const sl = st.p.slots.get(res);
    const n = Program.words(sl.ty.width);
    if (sl.ty.real) return .{ .real = @bitCast(st.v[sl.word]) };
    return .{ .bits = .{ .width = sl.ty.width, .val = st.v[sl.word..][0..n], .unk = st.x[sl.word..][0..n], .signed = sl.ty.signed } };
}

/// IEEE 1364-2005 §20.3 a put onto the function call whose calltf runs:
/// its returned value (a real as given, else converted); false when `o`
/// is no such call.
pub fn putResult(o: Obj, value_p: ?*abi.Value) bool {
    const r = &session.s.systfs;
    if (o != r.active or r.active == .none or !r.calling) return false;
    const res = resultSlot(o) orelse return false;
    const st = session.s.state orelse return false;
    const v = value_p orelse {
        status.fail("BADVALUE", "vpi_put_value: value_p is NULL", .{});
        return true;
    };
    const ty = st.p.slots.items(.ty)[res];
    const n = Program.words(ty.width);
    const planes = session.s.gpa.alloc(u64, 2 * n) catch {
        status.fail("NOMEM", "vpi_put_value: out of memory", .{});
        return true;
    };
    defer session.s.gpa.free(planes);
    @import("value_put.zig").toPlanes(v, ty.width, planes) catch return true;
    if (ty.real) {
        const f: f64 = if (v.format == user.vpiRealVal) v.value.real else @floatFromInt(@as(i64, @bitCast(planes[0])));
        @memset(planes, 0);
        planes[0] = @bitCast(f);
    }
    st.store(res, .{ .width = ty.width, .signed = ty.signed, .sized = true, .planes = planes }) catch {
        status.fail("ENGINE", "vpi_put_value: the digital engine refused the write", .{});
    };
    return true;
}

/// §11.6.16's computed properties of a call row: vpiUserDefn (NOTE 3),
/// vpiSysFuncType and a function's vpiSize (§26.1.1); null when `prop` is
/// none of them or `o` no call.
pub fn callProp(o: Obj, prop: c_int) ?c_int {
    const t = session.s.table orelse return null;
    const vtype: c_int = t.rows.items(.vtype)[@backingInt(o)];
    if (vtype != user.vpiSysTaskCall and vtype != user.vpiSysFuncCall) return null;
    const reg = regOf(o);
    if (prop == user.vpiUserDefn) return @intFromBool(reg != null);
    const g = &session.s.systfs.pool.items.items[reg orelse return null];
    if (g.domain == .analog) return if (vtype == user.vpiSysFuncCall and prop == user.vpiSysFuncType) g.analog.sysfunctype else null;
    if (vtype != user.vpiSysFuncCall or g.digital.type != user.vpiSysFunc) return null;
    if (prop == user.vpiSysFuncType) return g.digital.sysfunctype;
    if (prop == user.vpiSize) return @intCast(switch (g.digital.sysfunctype) {
        user.vpiIntFunc => 32,
        user.vpiRealFunc, user.vpiTimeFunc => 64,
        else => widthOf(g),
    });
    return null;
}

/// §11.6.16: a call row's vpiUserSystf, or null for a built-in call.
pub fn userSystfOf(o: Obj) ?abi.vpiHandle {
    const reg = regOf(o) orelse return null;
    return Handles.encode(.systf, reg, session.s.systfs.pool.gens.items[reg]);
}

/// §12.32 every registration's handle, in registration order.
pub fn all(a: Allocator) Allocator.Error![]abi.vpiHandle {
    const r = &session.s.systfs;
    const out = try a.alloc(abi.vpiHandle, r.order.items.len);
    for (r.order.items, out) |i, *h| h.* = Handles.encode(.systf, i, r.pool.gens.items[i]);
    return out;
}

/// §12.33: registers a digital system task or function.
pub export fn vpi_register_systf(systf_data_p: ?*const SystfData) abi.vpiHandle {
    status.clearError();
    const d = systf_data_p orelse {
        status.fail("BADSYSTF", "vpi_register_systf: systf_data_p is NULL", .{});
        return null;
    };
    if (d.type != user.vpiSysTask and d.type != user.vpiSysFunc) {
        status.fail("BADSYSTF", "vpi_register_systf: type {d} is neither vpiSysTask nor vpiSysFunction", .{d.type});
        return null;
    }
    if (d.type == user.vpiSysFunc and (d.sysfunctype < user.vpiIntFunc or d.sysfunctype > user.vpiSizedSignedFunc)) {
        status.fail("BADSYSTF", "vpi_register_systf: sysfunctype {d} is not a §12.33.1 function type", .{d.sysfunctype});
        return null;
    }
    const name = checkName("vpi_register_systf", d.tfname, .digital) orelse return null;
    const copy = session.s.gpa.dupeSentinel(u8, name, 0) catch return oom();
    var reg = d.*;
    reg.tfname = copy.ptr;
    const h = add(.{ .domain = .digital, .digital = reg, .name = copy });
    if (h == null) session.s.gpa.free(copy);
    return h;
}

/// §12.32: registers an analog system task or function (called by V9d).
pub export fn vpi_register_analog_systf(systf_data_p: ?*const AnalogSystfData) abi.vpiHandle {
    status.clearError();
    const d = systf_data_p orelse {
        status.fail("BADSYSTF", "vpi_register_analog_systf: systf_data_p is NULL", .{});
        return null;
    };
    if (d.type != user.vpiAnalogSysTask and d.type != user.vpiAnalogSysFunc) {
        status.fail("BADSYSTF", "vpi_register_analog_systf: type {d} is neither vpiAnalogSysTask nor vpiAnalogSysFunction", .{d.type});
        return null;
    }
    if (d.type == user.vpiAnalogSysFunc and d.sysfunctype != user.vpiIntFunc and d.sysfunctype != user.vpiRealFunc) {
        status.fail("BADSYSTF", "vpi_register_analog_systf: sysfunctype {d} is neither vpiIntFunc nor vpiRealFunc", .{d.sysfunctype});
        return null;
    }
    const name = checkName("vpi_register_analog_systf", d.tfname, .analog) orelse return null;
    const copy = session.s.gpa.dupeSentinel(u8, name, 0) catch return oom();
    var reg = d.*;
    reg.tfname = copy.ptr;
    const h = add(.{ .domain = .analog, .analog = reg, .name = copy });
    if (h == null) session.s.gpa.free(copy);
    return h;
}

/// §12.18: a digital registration's data back (its name the registration's copy).
pub export fn vpi_get_systf_info(obj: abi.vpiHandle, systf_data_p: ?*SystfData) void {
    if (status.refused("vpi_get_systf_info")) return;
    const g = regOfHandle(obj) orelse {
        status.fail("BADHANDLE", "vpi_get_systf_info: that handle is not a vpiUserSystf", .{});
        return;
    };
    const out = systf_data_p orelse {
        status.fail("BADSYSTF", "vpi_get_systf_info: systf_data_p is NULL", .{});
        return;
    };
    if (g.domain != .digital) {
        status.fail("DOMAIN", "vpi_get_systf_info: `{s}` is an analog registration; vpi_get_analog_systf_info reads it", .{g.name});
        return;
    }
    out.* = g.digital;
}

/// §12.18's analog twin.
pub export fn vpi_get_analog_systf_info(obj: abi.vpiHandle, systf_data_p: ?*AnalogSystfData) void {
    if (status.refused("vpi_get_analog_systf_info")) return;
    const g = regOfHandle(obj) orelse {
        status.fail("BADHANDLE", "vpi_get_analog_systf_info: that handle is not a vpiUserSystf", .{});
        return;
    };
    const out = systf_data_p orelse {
        status.fail("BADSYSTF", "vpi_get_analog_systf_info: systf_data_p is NULL", .{});
        return;
    };
    if (g.domain != .analog) {
        status.fail("DOMAIN", "vpi_get_analog_systf_info: `{s}` is a digital registration; vpi_get_systf_info reads it", .{g.name});
        return;
    }
    out.* = g.analog;
}

/// IEEE 1364-2005 §27.31: user data kept per call object.
pub export fn vpi_put_userdata(obj: abi.vpiHandle, data: ?*anyopaque) c_int {
    if (status.refused("vpi_put_userdata")) return 0;
    const o = callOf("vpi_put_userdata", obj) orelse return 0;
    session.s.systfs.userdata.put(session.s.gpa, userKey(o), data) catch {
        status.fail("NOMEM", "vpi_put_userdata: out of memory", .{});
        return 0;
    };
    return 1;
}

/// IEEE 1364-2005 §27.31: the user data `vpi_put_userdata` left, or NULL.
pub export fn vpi_get_userdata(obj: abi.vpiHandle) ?*anyopaque {
    if (status.refused("vpi_get_userdata")) return null;
    const o = callOf("vpi_get_userdata", obj) orelse return null;
    return session.s.systfs.userdata.get(userKey(o)) orelse null;
}

// ---- private ----

fn userKey(o: Obj) UserKey {
    const r = &session.s.systfs;
    return .{ .o = o, .table = @intFromPtr(session.s.table), .inst = if (o == r.active) r.active_inst else 0 };
}

/// §12.32.1-§12.32.2 each analog call site's compiletf, then its derivtf,
/// in row order (instance, then source), handed the registration's
/// user_data and the call (old `buildCalls`' analog arm).
fn buildAnalog(t: *const Table) void {
    const r = &session.s.systfs;
    for (t.rows.items(.class), t.rows.items(.name), 0..) |c, name, i| {
        if (c != .systf) continue;
        const o: Obj = @fromBackingInt(@as(u32, @intCast(i)));
        const reg = find(t.string(name), .analog) orelse continue;
        const g = r.pool.items.items[reg].analog;
        const outer = .{ r.active, r.active_reg, r.calling };
        r.active, r.active_reg, r.calling = .{ o, reg, false };
        defer r.active, r.active_reg, r.calling = outer;
        var cb: abi.CbData = .{ .reason = 0, .cb_rtn = null, .obj = Handles.object(o), .time = null, .value = null, .index = 0, .user_data = g.user_data };
        if (g.compiletf) |f| _ = f(&cb);
        // §12.32.2: derivtf "returns a pointer to a t_vpi_stf_partials data
        // structure"; copied, the application's structure is its own.
        if (g.derivtf) |f| if (f(&cb)) |p| declarePartials(o, p);
    }
}

/// Copies the partials a derivtf returned for `call`; a positive count
/// with a NULL array is the application's error, refused, not read.
fn declarePartials(call: Obj, p: *const abi.Partials) void {
    const n: usize = @intCast(@max(p.count, 0));
    if (n != 0 and (p.derivative_of == null or p.derivative_wrt == null)) {
        status.fail("BADPARTIALS", "derivtf: {d} partials declared with a NULL derivative_of or derivative_wrt array", .{n});
        return;
    }
    const gpa = session.s.gpa;
    const pairs = gpa.alloc(Pair, n) catch return;
    for (pairs, 0..) |*q, k| q.* = .{ .of = p.derivative_of[k], .wrt = p.derivative_wrt[k] };
    const g = session.s.systfs.partials.getOrPut(gpa, call) catch return gpa.free(pairs);
    if (g.found_existing) gpa.free(g.value_ptr.*);
    g.value_ptr.* = pairs;
}

fn widthOf(g: *Reg) u32 {
    if (g.size) |w| return w;
    const w: u32 = if (g.digital.sizetf) |f| @intCast(@max(f(g.digital.user_data), 1)) else 32;
    g.size = w;
    return w;
}

/// A call row's registration (by its Program.Systf), or null.
fn regOf(o: Obj) ?u32 {
    const t = session.s.table orelse return null;
    const r = @backingInt(o);
    if (t.rows.items(.class)[r] != .systf) return null;
    if (t.analog) {
        const s = &session.s.systfs;
        if (o == s.active and s.active_reg != none) return s.active_reg;
        return find(t.string(t.rows.items(.name)[r]), .analog);
    }
    const p = session.s.program orelse return null;
    const reg = p.extraData(Program.Systf, t.rows.items(.payload)[r]).reg;
    const rows = session.s.systfs.digital_rows.items;
    return if (reg < rows.len) rows[reg] else null;
}

/// The result slot of call row `o`, or null for a task.
fn resultSlot(o: Obj) ?u32 {
    const t = session.s.table orelse return null;
    const p = session.s.program orelse return null;
    const r = @backingInt(o);
    if (t.rows.items(.class)[r] != .systf) return null;
    const res = p.extraData(Program.Systf, t.rows.items(.payload)[r]).result;
    return if (res == none) null else res;
}

fn regOfHandle(h: abi.vpiHandle) ?*Reg {
    const d = Handles.decode(h) orelse return null;
    if (d.kind != .systf) return null;
    return session.s.systfs.pool.get(d.index, d.gen);
}

fn add(g: Reg) abi.vpiHandle {
    const r = &session.s.systfs;
    r.order.ensureUnusedCapacity(session.s.gpa, 1) catch return oom();
    const at = r.pool.add(session.s.gpa, g) catch return oom();
    r.order.appendAssumeCapacity(at.index);
    return Handles.encode(.systf, at.index, at.gen);
}

fn checkName(who: []const u8, tfname: [*c]const u8, domain: Domain) ?[]const u8 {
    if (tfname == null) {
        status.fail("BADNAME", "{s}: tfname is NULL", .{who});
        return null;
    }
    const name = std.mem.span(tfname);
    // §12.32/§12.33: "first character shall be `$`", and a `$` alone names
    // nothing a source could call.
    if (name.len < 2 or name[0] != '$') {
        status.fail("BADNAME", "{s}: `{s}` does not begin with `$` and a name", .{ who, name });
        return null;
    }
    if (find(name, domain) != null) {
        status.fail("DUPSYSTF", "{s}: `{s}` is already registered in the {t} domain", .{ who, name, domain });
        return null;
    }
    return name;
}

fn oom() abi.vpiHandle {
    status.fail("NOMEM", "systf registration: out of memory", .{});
    return null;
}

fn callOf(comptime who: []const u8, obj: abi.vpiHandle) ?Obj {
    const t = session.s.table orelse {
        status.fail("NODESIGN", who ++ ": no design is open", .{});
        return null;
    };
    const o = Handles.asObject(obj) orelse {
        status.fail("BADHANDLE", who ++ ": that handle is not an object", .{});
        return null;
    };
    const vtype: c_int = t.rows.items(.vtype)[@backingInt(o)];
    if (vtype != user.vpiSysTaskCall and vtype != user.vpiSysFuncCall) {
        status.fail("NOTCALL", who ++ ": `{s}` is not a system task or function call", .{t.string(t.rows.items(.name)[@backingInt(o)])});
        return null;
    }
    return o;
}
