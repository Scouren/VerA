//! §12.11 vpi_get_delays and §12.29 vpi_put_delays over gates, UDP
//! instances, continuous assignments, module paths and timing checks, and
//! IEEE 1364-2005 §26.6.16's inter-module paths (§12.22). Port of old
//! `old-final:src/vpi/delays.zig`: an object's delays are the ones written
//! (`Table.k.delays`), or a put's; a put onto a primitive or continuous
//! assignment sets its drivers' delays in the run (`State.drv_delay`), onto
//! a timing check its limits (`tchk.putLimits`); a path's are the model's.
//! Cites: VAMS-2023 §12.11, §12.22, §12.29, Table 12-5; IEEE 1364 §7.14,
//! §14.3.1 Tables 14-3/14-4, §14.6.1, §26.6.16.
//!
//! Contents:
//! - `pub const Note`, `pub var notes`
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn reset() void`
//! - `pub fn interModPath(ref1: abi.vpiHandle, ref2: abi.vpiHandle) abi.vpiHandle`
//! - `pub fn vpi_get_delays`, `pub fn vpi_put_delays`

const std = @import("std");
const assert = std.debug.assert;
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");
const property = @import("property.zig");
const run = @import("run.zig");
const Delay = abi.Delay;
const Time = abi.Time;
const Obj = Table.Obj;

/// The pulse limits a put gave a module path: each written delay's reject
/// and error limit (§12.29: a put of the delays alone keeps them).
const Limits = struct { reject: []const f64, err: []const f64 };

/// IEEE 1364-2005 §26.6.16: the interconnect from port `ports[0]` (an
/// output or inout) to `ports[1]` (an input or inout), and the delays a
/// put gave it (the model's: no run applies one).
const InterModPath = struct { ports: [2]Obj, delays: [3]f64 = .{ 0, 0, 0 } };

/// The delays puts gave objects (else the written ones), the paths'
/// limits, and the inter-module paths made since the design opened.
var put: std.AutoHashMapUnmanaged(Obj, []const f64) = .empty;
var limits: std.AutoHashMapUnmanaged(Obj, Limits) = .empty;
var paths: Handles.Pool(InterModPath) = .empty;

/// A warning of this file's for the host to report after the run, at a
/// preprocessed offset (`Table.k.src_offset`); `none` for no location.
pub const Note = struct { text: []const u8, at: u32 };

/// The W0251s of inter-module path puts, in order (`src/vpi_host.zig`).
pub var notes: std.ArrayList(Note) = .empty;

/// Whether row `index` at generation `gen` is a live inter-module path.
pub fn live(index: u32, gen: u32) bool {
    return paths.get(index, gen) != null;
}

/// `session.close`: frees the puts, the limits and every path.
pub fn reset() void {
    const gpa = session.s.gpa;
    var it = put.valueIterator();
    while (it.next()) |v| gpa.free(v.*);
    put.clearAndFree(gpa);
    var lt = limits.valueIterator();
    while (lt.next()) |l| {
        gpa.free(l.reject);
        gpa.free(l.err);
    }
    limits.clearAndFree(gpa);
    paths.deinit(gpa);
    paths = .empty;
    for (notes.items) |n| gpa.free(n.text);
    notes.clearAndFree(gpa);
}

/// "shall retrieve the delays or pulse limits of an object and place them in
/// an s_vpi_delay structure". A delay asked beyond those written is IEEE
/// 1364 §7.14's: fall = rise, turn-off = min(rise, fall); a path's are
/// Table 14-3's twelve transitions; the limits are a put's, else the delay.
pub export fn vpi_get_delays(obj: abi.vpiHandle, delay_p: ?*Delay) void {
    if (status.refused("vpi_get_delays")) return;
    if (asPath(obj)) |m| return getPathDelays(m, delay_p);
    const o = Handles.asObject(obj) orelse {
        status.fail("BADHANDLE", "vpi_get_delays: that handle is not an object", .{});
        return;
    };
    const d = delay_p orelse {
        status.fail("BADDELAY", "vpi_get_delays: delay_p is NULL", .{});
        return;
    };
    var buf: [12]f64 = undefined;
    const own = delaysOf(o, &buf);
    if (own.len == 0) {
        status.fail("NODELAY", "vpi_get_delays: that object carries no delays", .{});
        return;
    }
    const t = session.s.table.?;
    const vtype: c_int = t.rows.items(.vtype)[@backingInt(o)];
    const primitive = vtype == user.vpiGate or vtype == user.vpiUdp;
    const legal = switch (vtype) {
        user.vpiModPath => switch (d.no_of_delays) {
            1, 2, 3, 6, 12 => true,
            else => false,
        },
        user.vpiTchk => d.no_of_delays == own.len,
        else => d.no_of_delays >= @as(c_int, if (primitive) 2 else 1) and d.no_of_delays <= @as(c_int, if (vtype == user.vpiDelayControl) 1 else 3),
    };
    if (!legal) {
        status.fail("BADDELAY", "vpi_get_delays: no_of_delays {d} is not legal for this object", .{d.no_of_delays});
        return;
    }
    if (!timeTypeOk("vpi_get_delays", d)) return;
    if (d.da == null) {
        status.fail("BADDELAY", "vpi_get_delays: da is NULL", .{});
        return;
    }
    const rise = own[0];
    const fall = if (own.len > 1) own[1] else rise;
    const off = if (own.len > 2) own[2] else @min(rise, fall);
    var values_buf: [12]f64 = undefined;
    const values: []const f64 = if (vtype == user.vpiModPath)
        pathDelays(own, &values_buf)
    else if (vtype == user.vpiTchk)
        own
    else blk: {
        values_buf[0..3].* = .{ rise, fall, off };
        break :blk values_buf[0..3];
    };
    var reject_buf: [12]f64 = undefined;
    var err_buf: [12]f64 = undefined;
    const lim = if (vtype == user.vpiModPath) limits.get(o) else null;
    const rejects: []const f64 = if (lim) |l| pathDelays(l.reject, &reject_buf) else values;
    const errs: []const f64 = if (lim) |l| pathDelays(l.err, &err_buf) else values;
    assert(values.len >= @as(usize, @intCast(d.no_of_delays)));
    fill(d, values, rejects, errs, obj);
}

/// "shall set the delays or timing limits of an object as indicated in the
/// delay_p structure". A primitive's or continuous assignment's drivers take
/// the new delays from their next transition on; a timing check's limits
/// judge every later event; a path's are the model's. Table 12-5's
/// layouts: the typical of a min/typ/max triple; a (delay, reject, error)
/// triple, whose limits only a path keeps.
pub export fn vpi_put_delays(obj: abi.vpiHandle, delay_p: ?*Delay) void {
    if (status.refused("vpi_put_delays")) return;
    if (asPath(obj)) |m| return putPathDelays(m, delay_p);
    const o = Handles.asObject(obj) orelse {
        status.fail("BADHANDLE", "vpi_put_delays: that handle is not an object", .{});
        return;
    };
    const d = delay_p orelse {
        status.fail("BADDELAY", "vpi_put_delays: delay_p is NULL", .{});
        return;
    };
    const t = session.s.table.?;
    const r = @backingInt(o);
    const vtype: c_int = t.rows.items(.vtype)[r];
    if (vtype == user.vpiModPath) {
        _ = putModelDelays(o, d);
        return;
    }
    if (vtype == user.vpiTchk) {
        if (putModelDelays(o, d)) putEngineLimits(obj, o, d);
        return;
    }
    const primitive = vtype == user.vpiGate or vtype == user.vpiUdp;
    if (!primitive and vtype != user.vpiContAssign) {
        status.fail("NODELAY", "vpi_put_delays: that object has no delays a put can set", .{});
        return;
    }
    const least: c_int = if (primitive) 2 else 1;
    if (d.no_of_delays < least or d.no_of_delays > 3) {
        status.fail("BADDELAY", "vpi_put_delays: no_of_delays {d} is not legal here ({d}..3)", .{ d.no_of_delays, least });
        return;
    }
    if (!timeTypeOk("vpi_put_delays", d)) return;
    if (d.da == null) {
        status.fail("BADDELAY", "vpi_put_delays: da is NULL", .{});
        return;
    }
    const st = session.s.state orelse {
        status.fail("NOENGINE", "vpi_put_delays: no simulation is running this object's drivers", .{});
        return;
    };
    const n: usize = @intCast(d.no_of_delays);
    var ticks: [3]u64 = undefined;
    var units: [3]f64 = undefined;
    for (0..n) |k| {
        const tm = part(d, k, 0);
        if (tm.type != d.time_type) {
            status.fail("BADDELAY", "vpi_put_delays: da[{d}] is not of the structure's time_type", .{k});
            return;
        }
        ticks[k] = run.ticksOf(tm, obj) orelse return;
        units[k] = if (tm.type == user.vpiScaledRealTime) tm.real else run.unitsOf(ticks[k], obj);
        if (d.pulsere_flag != 0) for (1..3) |p| {
            const lt = part(d, k, p);
            const same = if (lt.type == user.vpiSimTime) lt.high == tm.high and lt.low == tm.low else lt.real == tm.real;
            if (lt.type != tm.type or !same) {
                status.fail("NOTSUPPORTED", "vpi_put_delays: this object's pulse limits are its delay (IEEE 1364 §14.6.1); other reject or error limits are not implemented for it", .{});
                return;
            }
        };
    }
    // IEEE 1364 §7.14's derivations for the delays not given.
    if (n < 2) ticks[1] = ticks[0];
    if (n < 3) ticks[2] = @min(ticks[0], ticks[1]);
    const count = t.propOf(o, Table.k.drivers) orelse 0;
    if (t.rows.items(.class)[r] != .driver or count == 0) {
        status.fail("NODRIVER", "vpi_put_delays: the engine holds no driver for that statement", .{});
        return;
    }
    const first = t.rows.items(.payload)[r];
    for (st.drv_delay[first..][0..count]) |*dl| dl.* = .{ .rise = ticks[0], .fall = ticks[1], .off = ticks[2], .present = true };
    setPut(o, units[0..n]);
}

/// `h` as a live inter-module path, or null.
fn asPath(h: abi.vpiHandle) ?*InterModPath {
    const d = Handles.decode(h) orelse return null;
    if (d.kind != .impath) return null;
    return paths.get(d.index, d.gen);
}

/// §12.22: "vpi_handle_multi() shall return a handle to objects of type
/// vpiInterModPath associated with a list of output port and input port
/// reference objects. The ports shall be of the same size". The same pair
/// is the same path, the same handle.
pub fn interModPath(ref1: abi.vpiHandle, ref2: abi.vpiHandle) abi.vpiHandle {
    const who = "vpi_handle_multi(vpiInterModPath)";
    const t = session.s.table.?;
    const a = Handles.asObject(ref1);
    const b = Handles.asObject(ref2);
    const vt = t.rows.items(.vtype);
    if (a == null or b == null or vt[@backingInt(a.?)] != user.vpiPort or vt[@backingInt(b.?)] != user.vpiPort) {
        status.fail("BADHANDLE", who ++ ": an inter-module path joins two port handles", .{});
        return null;
    }
    const from = a.?;
    const to = b.?;
    var buf: [property.name_buf_len]u8 = undefined;
    var buf2: [property.name_buf_len]u8 = undefined;
    if (from == to) {
        status.fail("BADPORT", who ++ ": `{s}` is both ends; a path joins two ports", .{property.fullName(&buf, t, from)});
        return null;
    }
    const dir_from = t.propOf(from, @intCast(user.vpiDirection)) orelse 0;
    const dir_to = t.propOf(to, @intCast(user.vpiDirection)) orelse 0;
    if (dir_from != user.vpiOutput and dir_from != user.vpiInout) {
        status.fail("BADPORT", who ++ ": `{s}` is not an output or inout port, and the path leaves the first one", .{property.fullName(&buf, t, from)});
        return null;
    }
    if (dir_to != user.vpiInput and dir_to != user.vpiInout) {
        status.fail("BADPORT", who ++ ": `{s}` is not an input or inout port, and the path enters the second one", .{property.fullName(&buf, t, to)});
        return null;
    }
    const sz = t.rows.items(.size);
    if (sz[@backingInt(from)] != sz[@backingInt(to)] or sz[@backingInt(from)] == 0) {
        status.fail("BADPORT", who ++ ": `{s}` and `{s}` are not of the same size", .{ property.fullName(&buf, t, from), property.fullName(&buf2, t, to) });
        return null;
    }
    for (paths.items.items, paths.gens.items, 0..) |m, g, i| {
        if (g % 2 == 1 and m.ports[0] == from and m.ports[1] == to) return Handles.encode(.impath, @intCast(i), g);
    }
    const at = paths.add(session.s.gpa, .{ .ports = .{ from, to } }) catch {
        status.fail("NOMEM", who ++ ": out of memory", .{});
        return null;
    };
    return Handles.encode(.impath, at.index, at.gen);
}

// ---- private ----

/// `o`'s delays now: a put's, else the written ones (`Table.k.delays`).
fn delaysOf(o: Obj, buf: *[12]f64) []const f64 {
    if (put.get(o)) |v| return v;
    const t = session.s.table.?;
    const rows = t.listOf(o, Table.k.delays);
    const n = @min(rows.len, buf.len);
    for (rows[0..n], buf[0..n]) |c, *v| {
        const k = t.consts[t.rows.items(.payload)[@backingInt(c)]];
        v.* = @bitCast(t.const_words[k.words.start]);
    }
    return buf[0..n];
}

fn setPut(o: Obj, v: []const f64) void {
    const gpa = session.s.gpa;
    const copy = gpa.dupe(f64, v) catch {
        status.fail("NOMEM", "vpi_put_delays: out of memory", .{});
        return;
    };
    const gop = put.getOrPut(gpa, o) catch {
        gpa.free(copy);
        status.fail("NOMEM", "vpi_put_delays: out of memory", .{});
        return;
    };
    if (gop.found_existing) gpa.free(gop.value_ptr.*);
    gop.value_ptr.* = copy;
}

/// `d.da`'s delay `k`, part `p` (0 delay, 1 reject, 2 error).
fn part(d: *const Delay, k: usize, p: usize) Time {
    assert(d.da != null);
    assert(k < @as(usize, @intCast(d.no_of_delays)));
    assert(p < 3);
    return d.da[element(k, p, if (d.mtm_flag != 0) 3 else 1, if (d.pulsere_flag != 0) 3 else 1)];
}

/// Writes `values` (with `rejects` and `errs`) into `d.da` as Table 12-5
/// lays them out, in `d.time_type`; a vpiSimTime counts ticks of
/// `unit_of`'s module's unit.
fn fill(d: *Delay, values: []const f64, rejects: []const f64, errs: []const f64, unit_of: abi.vpiHandle) void {
    assert(d.da != null);
    assert(d.no_of_delays >= 1);
    const mtm: usize = if (d.mtm_flag != 0) 3 else 1;
    const pulse: usize = if (d.pulsere_flag != 0) 3 else 1;
    var at: usize = 0;
    for (values[0..@intCast(d.no_of_delays)], 0..) |delay_v, i| {
        for (0..pulse) |p| for (0..mtm) |_| {
            const v = switch (p) {
                0 => delay_v,
                1 => if (i < rejects.len) rejects[i] else delay_v,
                else => if (i < errs.len) errs[i] else delay_v,
            };
            var tm: Time = .{ .type = d.time_type, .high = 0, .low = 0, .real = v };
            if (d.time_type == user.vpiSimTime) {
                const ticks = run.ticksOf(.{ .type = user.vpiScaledRealTime, .high = 0, .low = 0, .real = v }, unit_of) orelse return;
                tm = .{ .type = user.vpiSimTime, .high = @truncate(ticks >> 32), .low = @truncate(ticks), .real = 0 };
            }
            d.da[at] = tm;
            at += 1;
        };
    }
    assert(at == @as(usize, @intCast(d.no_of_delays)) * mtm * pulse);
}

/// IEEE 1364 §14.3.1 Table 14-3: a path's written delays as the twelve
/// transitions 0->1, 1->0, 0->z, z->1, 1->z, z->0, 0->x, x->1, 1->x, x->0,
/// x->z, z->x; the x ones of a six-value path pessimistic.
fn pathDelays(w: []const f64, out: *[12]f64) []const f64 {
    assert(w.len != 0);
    const t: [6]f64 = switch (w.len) {
        1 => .{ w[0], w[0], w[0], w[0], w[0], w[0] },
        2 => .{ w[0], w[1], w[0], w[0], w[1], w[1] },
        3 => .{ w[0], w[1], w[2], w[0], w[2], w[1] },
        6, 12 => w[0..6].*,
        else => return w,
    };
    out[0..6].* = t;
    if (w.len == 12) {
        out[6..12].* = w[6..12].*;
    } else {
        out[6] = @min(t[0], t[2]);
        out[7] = @max(t[0], t[3]);
        out[8] = @min(t[1], t[4]);
        out[9] = @max(t[1], t[5]);
        out[10] = @max(t[4], t[2]);
        out[11] = @min(t[3], t[5]);
    }
    assert(out[0] == w[0]);
    return out[0..12];
}

/// Table 12-5's index of delay `k`'s part `p`, its typical when `mtm` is 3.
fn element(k: usize, p: usize, mtm: usize, pulse: usize) usize {
    assert(mtm == 1 or mtm == 3);
    assert(p < pulse);
    return k * mtm * pulse + p * mtm + (if (mtm == 3) @as(usize, 1) else 0);
}

fn timeTypeOk(comptime who: []const u8, d: *const Delay) bool {
    if (d.time_type == user.vpiScaledRealTime or d.time_type == user.vpiSimTime) return true;
    status.fail("BADDELAY", who ++ ": time_type {d} is neither vpiScaledRealTime nor vpiSimTime", .{d.time_type});
    return false;
}

/// A path's or a timing check's delays as the model holds them; false,
/// with the error recorded, when the put is refused.
fn putModelDelays(o: Obj, d: *const Delay) bool {
    const t = session.s.table.?;
    const vtype: c_int = t.rows.items(.vtype)[@backingInt(o)];
    var buf: [12]f64 = undefined;
    const legal = if (vtype == user.vpiModPath) switch (d.no_of_delays) {
        1, 2, 3, 6, 12 => true,
        else => false,
    } else d.no_of_delays == delaysOf(o, &buf).len;
    if (!legal) {
        status.fail("BADDELAY", "vpi_put_delays: no_of_delays {d} is not legal for this object", .{d.no_of_delays});
        return false;
    }
    if (d.time_type != user.vpiScaledRealTime or d.da == null) {
        status.fail("BADDELAY", "vpi_put_delays: a specify object's delays are put as vpiScaledRealTime, in an array", .{});
        return false;
    }
    const n: usize = @intCast(d.no_of_delays);
    var out: [12]f64 = undefined;
    for (out[0..n], 0..) |*v, k| v.* = part(d, k, 0).real;
    for (out[0..n]) |v| if (!delayOk(v)) return false;
    if (d.pulsere_flag != 0 and vtype == user.vpiModPath) {
        const gpa = session.s.gpa;
        const reject = gpa.alloc(f64, n) catch return noMem();
        const err = gpa.alloc(f64, n) catch {
            gpa.free(reject);
            return noMem();
        };
        for (0..n) |k| {
            reject[k] = part(d, k, 1).real;
            err[k] = part(d, k, 2).real;
        }
        for (reject) |v| if (!delayOk(v)) {
            gpa.free(reject);
            gpa.free(err);
            return false;
        };
        for (err) |v| if (!delayOk(v)) {
            gpa.free(reject);
            gpa.free(err);
            return false;
        };
        const gop = limits.getOrPut(gpa, o) catch {
            gpa.free(reject);
            gpa.free(err);
            return noMem();
        };
        if (gop.found_existing) {
            gpa.free(gop.value_ptr.reject);
            gpa.free(gop.value_ptr.err);
        }
        gop.value_ptr.* = .{ .reject = reject, .err = err };
    }
    setPut(o, out[0..n]);
    return true;
}

/// A timing check's limits, in its module's time unit, in the run
/// (`tchk.putLimits`).
fn putEngineLimits(obj: abi.vpiHandle, o: Obj, d: *const Delay) void {
    const t = session.s.table.?;
    const st = session.s.state orelse return;
    const n: usize = @intCast(d.no_of_delays);
    var ticks: [2]u64 = undefined;
    if (n > ticks.len) return;
    for (ticks[0..n], 0..) |*tk, k| tk.* = run.ticksOf(part(d, k, 0), obj) orelse return;
    if (t.rows.items(.class)[@backingInt(o)] != .check) {
        status.fail("NODRIVER", "vpi_put_delays: the engine holds no timing check for that object", .{});
        return;
    }
    std_sim.tchk.putLimits(st, t.rows.items(.payload)[@backingInt(o)], ticks[0..n]);
}

fn delayOk(v: f64) bool {
    if (std.math.isFinite(v) and v >= 0) return true;
    status.fail("BADDELAY", "vpi_put_delays: {d} is not a delay", .{v});
    return false;
}

fn noMem() bool {
    status.fail("NOMEM", "vpi_put_delays: out of memory", .{});
    return false;
}

/// §12.11: an inter-module path takes 2 or 3 delays; its limits are the
/// delay itself.
fn getPathDelays(m: *const InterModPath, delay_p: ?*Delay) void {
    const d = delay_p orelse {
        status.fail("BADDELAY", "vpi_get_delays: delay_p is NULL", .{});
        return;
    };
    if (!pathStruct("vpi_get_delays", d)) return;
    if (!timeTypeOk("vpi_get_delays", d)) return;
    fill(d, &m.delays, &m.delays, &m.delays, Handles.object(m.ports[0]));
}

/// §12.29 with §12.11's count: 2 or 3 delays as vpiScaledRealTime in the
/// first port's unit; other pulse limits refused. The run reports W0251:
/// no simulation applies an interconnect delay.
fn putPathDelays(m: *InterModPath, delay_p: ?*Delay) void {
    const d = delay_p orelse {
        status.fail("BADDELAY", "vpi_put_delays: delay_p is NULL", .{});
        return;
    };
    if (!pathStruct("vpi_put_delays", d)) return;
    if (d.time_type != user.vpiScaledRealTime) {
        status.fail("BADDELAY", "vpi_put_delays: an inter-module path's delays are put as vpiScaledRealTime", .{});
        return;
    }
    const st = session.s.state orelse {
        status.fail("NOENGINE", "vpi_put_delays: an inter-module path's delays are put on a digital run, and none is running", .{});
        return;
    };
    const n: usize = @intCast(d.no_of_delays);
    var got: [3]f64 = undefined;
    for (got[0..n], 0..) |*v, k| {
        v.* = part(d, k, 0).real;
        if (!delayOk(v.*)) return;
        if (d.pulsere_flag == 0) continue;
        for (1..3) |p| {
            if (part(d, k, p).real == v.*) continue;
            status.fail("NOTSUPPORTED", "vpi_put_delays: an inter-module path's pulse limits are its delay (IEEE 1364 §14.6.1); others are not held", .{});
            return;
        }
    }
    if (n < 3) got[2] = @min(got[0], got[1]);
    m.delays = got;
    _ = st;
    const t = session.s.table.?;
    const gpa = session.s.gpa;
    var b1: [property.name_buf_len]u8 = undefined;
    var b2: [property.name_buf_len]u8 = undefined;
    const text = std.fmt.allocPrint(gpa, "vpi_put_delays: the inter-module path from `{s}` to `{s}` holds its delays for vpi_get_delays; no simulation applies an interconnect delay", .{ property.fullName(&b1, t, m.ports[0]), property.fullName(&b2, t, m.ports[1]) }) catch return noteFail();
    notes.append(gpa, .{ .text = text, .at = t.propOf(m.ports[0], Table.k.src_offset) orelse std.math.maxInt(u32) }) catch {
        gpa.free(text);
        return noteFail();
    };
}

fn noteFail() void {
    status.fail("NOMEM", "vpi_put_delays: out of memory", .{});
}

fn pathStruct(comptime who: []const u8, d: *const Delay) bool {
    if (d.no_of_delays != 2 and d.no_of_delays != 3) {
        status.fail("BADDELAY", who ++ ": an inter-module path takes 2 or 3 delays, not {d} (§12.11)", .{d.no_of_delays});
        return false;
    }
    if (d.da == null) {
        status.fail("BADDELAY", who ++ ": da is NULL", .{});
        return false;
    }
    return true;
}

test "IEEE 1364 §14.3.1 Tables 14-3/14-4: a path's delays over the twelve transitions" {
    var out: [12]f64 = undefined;
    for ([_]struct { []const f64, [12]f64 }{
        .{ &.{5}, .{ 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5 } },
        .{ &.{ 1, 2 }, .{ 1, 2, 1, 1, 2, 2, 1, 1, 2, 2, 2, 1 } },
        .{ &.{ 1, 2, 3 }, .{ 1, 2, 3, 1, 3, 2, 1, 1, 2, 2, 3, 1 } },
        .{ &.{ 1, 2, 3, 4, 5, 6 }, .{ 1, 2, 3, 4, 5, 6, 1, 4, 2, 6, 5, 4 } },
    }) |case| try std.testing.expectEqualSlices(f64, &case[1], pathDelays(case[0], &out));
}

test "Table 12-5: the element holding a delay's typical value, reject or error limit" {
    for (0..4) |k| {
        try std.testing.expectEqual(k, element(k, 0, 1, 1));
        try std.testing.expectEqual(3 * k + 1, element(k, 0, 3, 1));
        for (0..3) |p| try std.testing.expectEqual(9 * k + 3 * p + 1, element(k, p, 3, 3));
    }
}

// A hand-built table with one gate (#(2, 3)), one module path and one
// `$setup` limit. Oracle: §12.29 "The same ordering of delays shall be used
// as described in the vpi_get_delays() function", so a put then a get of
// the same count gives back what was put; IEEE 1364 §7.14 derives a gate's
// turn-off as min(rise, fall).
test "§12.11/§12.29: a put then a get returns what was put; a gate's third delay is §7.14's" {
    const gpa = std.testing.allocator;
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    var b: Table.Builder = .init(arena_state.allocator());
    const real: u32 = @bitCast(std_sim.Program.Ty.real_ty);
    const m = try b.row(.{ .vtype = @intCast(user.vpiModule), .class = .scope, .scope = .none, .name = try b.str("top"), .size = 0, .payload = 0 });
    var written: [2]Obj = undefined;
    for (&written, [_]f64{ 2, 3 }) |*w, v| w.* = try b.row(.{ .vtype = @intCast(user.vpiConstant), .class = .constant, .scope = .none, .name = .empty, .size = 64, .payload = try b.constant(real, &.{@as(u64, @bitCast(v))}, &.{0}) });
    const limit = try b.row(.{ .vtype = @intCast(user.vpiConstant), .class = .constant, .scope = .none, .name = .empty, .size = 64, .payload = try b.constant(real, &.{@as(u64, @bitCast(@as(f64, 5)))}, &.{0}) });
    const gate = try b.row(.{ .vtype = @intCast(user.vpiGate), .class = .none, .scope = m, .name = .empty, .size = 2, .payload = 0 });
    const path = try b.row(.{ .vtype = @intCast(user.vpiModPath), .class = .none, .scope = m, .name = .empty, .size = 0, .payload = 0 });
    const tchk = try b.row(.{ .vtype = @intCast(user.vpiTchk), .class = .none, .scope = m, .name = .empty, .size = 0, .payload = 0 });
    try b.list(gate, Table.k.delays, &written);
    try b.list(path, Table.k.delays, written[0..1]);
    try b.list(tchk, Table.k.delays, &.{limit});
    const table = try b.finish(.{ .n_modules = 1, .top = &.{m}, .search_up = false });
    try session.open(gpa, &table);
    defer session.close();

    var da: [36]Time = undefined;
    var d: Delay = .{ .da = &da, .no_of_delays = 3, .time_type = user.vpiScaledRealTime, .mtm_flag = 0, .append_flag = 0, .pulsere_flag = 0 };
    vpi_get_delays(Handles.object(gate), &d);
    try std.testing.expectEqual(@as(c_int, 0), status.vpi_chk_error(null));
    for ([_]f64{ 2, 3, 2 }, da[0..3]) |want, got| try std.testing.expectEqual(want, got.real);

    for ([_]c_int{ 1, 2, 3, 6, 12 }) |n| for ([_]c_int{ 0, 1 }) |mtm| {
        const per: usize = if (mtm != 0) 3 else 1;
        const count: usize = @intCast(n);
        for (0..count) |k| for (0..per) |p| {
            da[k * per + p] = .{ .type = user.vpiScaledRealTime, .high = 0, .low = 0, .real = @floatFromInt(10 * k + p + 1) };
        };
        d = .{ .da = &da, .no_of_delays = n, .time_type = user.vpiScaledRealTime, .mtm_flag = mtm, .append_flag = 0, .pulsere_flag = 0 };
        vpi_put_delays(Handles.object(path), &d);
        try std.testing.expectEqual(@as(c_int, 0), status.vpi_chk_error(null));
        @memset(&da, std.mem.zeroes(Time));
        vpi_get_delays(Handles.object(path), &d);
        try std.testing.expectEqual(@as(c_int, 0), status.vpi_chk_error(null));
        // The typical of each delay is what was put.
        for (0..count) |k| try std.testing.expectEqual(@as(f64, @floatFromInt(10 * k + per / 2 + 1)), da[k * per + per / 2].real);
    };

    da[0] = .{ .type = user.vpiScaledRealTime, .high = 0, .low = 0, .real = 7 };
    d = .{ .da = &da, .no_of_delays = 1, .time_type = user.vpiScaledRealTime, .mtm_flag = 0, .append_flag = 0, .pulsere_flag = 0 };
    vpi_put_delays(Handles.object(tchk), &d);
    da[0].real = 0;
    vpi_get_delays(Handles.object(tchk), &d);
    try std.testing.expectEqual(@as(f64, 7), da[0].real);
}
