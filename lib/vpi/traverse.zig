//! Traversal over the open `Table`: a handle and a type, a name or an index
//! -> another object's handle (§12.19-§12.21 vpi_handle, vpi_handle_by_name,
//! vpi_handle_by_index), and a handle and a type -> an iterator over a set
//! (§12.23 vpi_iterate, §12.35 vpi_scan). NULL with no error is "no such
//! object" or an empty set; NULL with an error is a relationship the
//! class's diagram does not draw. The texts are old `handle.zig`'s and
//! `iterate.zig`'s.
//! Cites: VAMS-2023 §12.19-§12.23, §12.35, §11.6; IEEE 1364-2005 §26.6.43,
//! §27.14-§27.18.
//!
//! Contents:
//! - `pub const Iter`, `pub const Iters` (`empty`)
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn freeIter(index: u32) void`
//! - `pub fn iterType(h: abi.vpiHandle) c_int`
//! - `pub fn handlesIter(handles: []const abi.vpiHandle) abi.vpiHandle`
//! - `pub fn reset() void`
//! - `pub fn vpi_handle`, `vpi_handle_by_name`, `vpi_handle_by_index`, `vpi_handle_by_multi_index`, `vpi_handle_multi`
//! - `pub fn vpi_iterate`, `vpi_scan`

const std = @import("std");
const assert = std.debug.assert;
const Table = @import("vpi_table");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");
const property = @import("property.zig");
const systf = @import("systf.zig");
const callback = @import("callback.zig");
const run = @import("run.zig");
const delays = @import("delays.zig");
const Obj = Table.Obj;

/// §12.23's iterator: the handles it walks (owned) and its cursor, the
/// reference it was made from (vpiUse) and the type it iterates
/// (vpiIteratorType, IEEE 1364-2005 §26.6.43).
pub const Iter = struct {
    handles: []abi.vpiHandle,
    at: u32 = 0,
    use: abi.vpiHandle = null,
    ty: c_int = 0,
};

/// The session's live iterators (`session.s.iters`).
pub const Iters = struct {
    pool: Handles.Pool(Iter) = .empty,

    pub const empty: Iters = .{};
};

/// Whether row `index` at generation `gen` is a live iterator.
pub fn live(index: u32, gen: u32) bool {
    return session.s.iters.pool.get(index, gen) != null;
}

/// `vpi_free_object` of a live iterator: frees row `index`.
pub fn freeIter(index: u32) void {
    const p = &session.s.iters.pool;
    session.s.gpa.free(p.items.items[index].handles);
    p.remove(index);
}

/// vpiIteratorType of live iterator handle `h`.
pub fn iterType(h: abi.vpiHandle) c_int {
    const d = Handles.decode(h).?;
    return session.s.iters.pool.get(d.index, d.gen).?.ty;
}

/// An iterator over a copy of `handles`, or NULL for none (§12.23: an
/// empty set is NULL with no error) or with NOMEM recorded.
pub fn handlesIter(handles: []const abi.vpiHandle) abi.vpiHandle {
    if (handles.len == 0) return null;
    const gpa = session.s.gpa;
    const owned = gpa.dupe(abi.vpiHandle, handles) catch return oom();
    const at = session.s.iters.pool.add(gpa, .{ .handles = owned }) catch {
        gpa.free(owned);
        return oom();
    };
    return Handles.encode(.iter, at.index, at.gen);
}

/// `session.close`: frees every iterator; every iterator handle goes stale.
pub fn reset() void {
    const p = &session.s.iters.pool;
    for (p.items.items, p.gens.items) |it, g| if (g % 2 == 1) session.s.gpa.free(it.handles);
    p.deinit(session.s.gpa);
    session.s.iters = .empty;
}

/// §12.19 the object `obj_type` one-to-one from `ref`.
pub export fn vpi_handle(obj_type: c_int, ref: abi.vpiHandle) abi.vpiHandle {
    // §11.6.16 NOTE 1: the call whose compiletf/sizetf/calltf is running.
    if (obj_type == user.vpiSysTfCall and ref == null) {
        if (status.refused("vpi_handle")) return null;
        const at = systf.activeCall() orelse return null;
        return Handles.object(at);
    }
    const t = status.enter("vpi_handle") orelse return null;
    if (status.unansweredType(obj_type)) |u| {
        status.failUnanswered("vpi_handle", u);
        return null;
    }
    // IEEE 1364-2005 §26.6.43: an iterator's one edge.
    if (Handles.decode(ref)) |d| if (d.kind == .iter) if (session.s.iters.pool.get(d.index, d.gen)) |it| {
        if (obj_type == user.vpiUse) return it.use;
        status.fail("NOTRAVERSE", "vpi_handle: an iterator has no relationship {d}", .{obj_type});
        return null;
    };
    // IEEE 1364-2005 §26.6.41's circled single arrow: the $timeformat call
    // that ran last ("If $timeformat() has not been called ... NULL").
    if (obj_type == user.vpiActiveTimeFormat and ref == null) {
        const at = session.s.clock.active_format;
        return if (at == .none) null else Handles.object(at);
    }
    const o = status.object("vpi_handle", ref) orelse return null;
    const r = @backingInt(o);
    if (obj_type > 0 and obj_type < Table.k.array_low) {
        const to = t.edgeTo(o, @intCast(obj_type));
        if (to != .none) return Handles.object(to);
        // A relationship the class draws, absent here: NULL with no error.
        if (obj_type < Table.k.absent_max and t.propOf(o, Table.k.absent + @as(u16, @intCast(obj_type))) != null) return null;
    }
    // §11.6.16: sys task/func call -> user systf (V4).
    // NOTE 3: NULL, with no error, for a built-in one.
    if (obj_type == user.vpiUserSystf) {
        if (systf.userSystfOf(o)) |h| return h;
        const vt: c_int = t.rows.items(.vtype)[r];
        if (vt == user.vpiSysTaskCall or vt == user.vpiSysFuncCall) return null;
    }
    const kind = property.kindName(t, o);
    const vtype: c_int = t.rows.items(.vtype)[r];
    // An analog arrow the class draws, to no object (old `analogEdge`).
    if (analogEdge(vtype, obj_type)) return null;
    switch (obj_type) {
        user.vpiScope, user.vpiModule => {
            if (vtype == user.vpiDiscipline or vtype == user.vpiNature or vtype == user.vpiQuantity) return noEdge(obj_type, kind);
            const scope = t.rows.items(.scope)[r];
            // An expression is in no scope (§11.6.19 draws no scope arrow).
            if (std.mem.eql(u8, kind, "code") and scope == .none) return noEdge(obj_type, kind);
            // A module's scope, as its module, is its parent module.
            const up = if (obj_type == user.vpiModule or vtype == user.vpiModule) t.moduleOf(o) else scope;
            return if (up == .none) null else Handles.object(up);
        },
        user.vpiParent => {
            if (!std.mem.eql(u8, kind, "word") and !std.mem.eql(u8, kind, "var_select")) return noEdge(obj_type, kind);
            return null;
        },
        user.vpiModuleArray => {
            if (vtype != user.vpiModule) return noEdge(obj_type, kind);
            return null;
        },
        user.vpiIndex => {
            if (!std.mem.eql(u8, kind, "word") and !std.mem.eql(u8, kind, "var_select") and vtype != user.vpiModule) return noEdge(obj_type, kind);
            return null;
        },
        else => {
            status.fail("NOTRAVERSE", "vpi_handle: no one-to-one relationship {d} from a {s}", .{ obj_type, kind });
            return null;
        },
    }
}

/// §12.21: the object `name` names, a full name from the top (scope NULL)
/// or a name relative to `scope`'s module (IEEE 1364-2005 §27.19: no upward
/// search in a `.v` design). An escaped segment (`\m.1 `) is one name.
pub export fn vpi_handle_by_name(name: [*c]const u8, scope: abi.vpiHandle) abi.vpiHandle {
    const t = status.enter("vpi_handle_by_name") orelse return null;
    if (name == null) {
        status.fail("BADNAME", "vpi_handle_by_name: the name is NULL", .{});
        return null;
    }
    const text = std.mem.span(name);
    // Old's key spelling of `text`, for the messages.
    var key_buf: [property.name_buf_len]u8 = undefined;
    const want = modelName(&key_buf, text) orelse {
        status.fail("BADNAME", "vpi_handle_by_name: `{s}` is no hierarchical name (an escaped segment ends at white space, and the text holds at most {d} bytes)", .{ text, key_buf.len });
        return null;
    };
    var at: Obj = .none;
    if (scope != null) {
        const from = status.object("vpi_handle_by_name", scope) orelse return null;
        at = if (t.rows.items(.vtype)[@backingInt(from)] == user.vpiModule) from else t.moduleOf(from);
        if (at == .none) {
            status.fail("NONAME", "vpi_handle_by_name: `{s}` names no object in that scope", .{want});
            return null;
        }
    }
    // VAMS §12.21 (§6.7): a name not found in the scope is looked for in
    // its parent, and so on to the top, where a hierarchical name is an
    // absolute one; a `.v` design searches the scope alone (IEEE §27.19).
    const up = scope != null and t.search_up;
    var base = at;
    var hops: usize = 0;
    while (true) : (hops += 1) {
        assert(hops <= t.rows.len);
        const found = walk(t, base, text);
        if (found != .none and text.len != 0) return Handles.object(found);
        if (!up or base == .none) break;
        base = t.rows.items(.scope)[@backingInt(base)];
    }
    if (up)
        status.fail("NONAME", "vpi_handle_by_name: `{s}` names no object from that scope", .{want})
    else if (scope != null)
        status.fail("NONAME", "vpi_handle_by_name: `{s}` names no object in that scope", .{want})
    else
        status.fail("NONAME", "vpi_handle_by_name: `{s}` names no object in the design", .{want});
    return null;
}

/// The object `text`'s segments name from `base` down (`.none`: from the
/// top), or `.none`. An escaped segment (`\m.1 `) is one name.
fn walk(t: *const Table, base: Obj, text: []const u8) Obj {
    var at = base;
    var i: usize = 0;
    var steps: usize = 0;
    while (i < text.len) : (steps += 1) {
        assert(steps <= text.len);
        var seg: []const u8 = undefined;
        if (text[i] == '\\') {
            const end = std.mem.findAnyPos(u8, text, i, " \t\n\r").?; // `modelName` checked it
            seg = text[i + 1 .. end];
            i = end + 1;
        } else {
            const end = std.mem.findScalarPos(u8, text, i, '.') orelse text.len;
            seg = text[i..end];
            i = end;
        }
        if (i < text.len) i += 1; // the `.`
        at = t.byName(at, seg);
        if (at == .none) return .none;
    }
    return at;
}

/// §12.20: element `index` of an array, bit `index` of a vector, or
/// argument `index` of a system call (0 its returned value, §12.32.3).
pub export fn vpi_handle_by_index(obj: abi.vpiHandle, index: c_int) abi.vpiHandle {
    const t = status.enter("vpi_handle_by_index") orelse return null;
    const o = status.object("vpi_handle_by_index", obj) orelse return null;
    const vtype: c_int = t.rows.items(.vtype)[@backingInt(o)];
    var buf: [property.name_buf_len]u8 = undefined;
    if (vtype == user.vpiSysFuncCall or vtype == user.vpiSysTaskCall) {
        if (index == 0 and vtype == user.vpiSysFuncCall) return Handles.object(o);
        const args = t.listOf(o, @intCast(user.vpiArgument));
        if (index >= 1 and index <= args.len) return Handles.object(args[@intCast(index - 1)]);
        status.fail("NOINDEX", "vpi_handle_by_index: `{s}` has no argument {d}", .{ t.string(t.rows.items(.name)[@backingInt(o)]), index });
        return null;
    }
    if (vtype == user.vpiNamedEventArray) {
        const ranges = t.listOf(o, @intCast(user.vpiRange)).len;
        if (ranges != 1) {
            status.fail("NOINDEX", "vpi_handle_by_index: `{s}` requires {d} event-array indices", .{ property.fullName(&buf, t, o), ranges });
            return null;
        }
    }
    const elements: ?c_int = switch (vtype) {
        user.vpiNamedEventArray => user.vpiNamedEvent,
        user.vpiRegArray => user.vpiReg,
        user.vpiNetArray => user.vpiNet,
        user.vpiModuleArray => user.vpiModule,
        user.vpiIntegerVar, user.vpiRealVar => if (t.hasList(o, @intCast(user.vpiVarSelect))) user.vpiVarSelect else null,
        else => null,
    };
    if (elements) |tag| {
        for (t.listOf(o, @intCast(tag))) |m| if (indexOf(t, m) == index) return Handles.object(m);
        status.fail("NOINDEX", "vpi_handle_by_index: `{s}` has no element {d}", .{ property.fullName(&buf, t, o), index });
        return null;
    }
    if (!std.mem.eql(u8, property.kindName(t, o), "code") and t.hasList(o, @intCast(user.vpiBit))) {
        for (t.listOf(o, @intCast(user.vpiBit))) |bit| if (indexOf(t, bit) == index) return Handles.object(bit);
        status.fail("NOINDEX", "vpi_handle_by_index: `{s}` has no bit {d}", .{ property.fullName(&buf, t, o), index });
        return null;
    }
    status.fail("NOINDEX", "vpi_handle_by_index: a {s} has no indexed object at {d} — bit-level objects are not modelled", .{ property.kindName(t, o), index });
    return null;
}

/// IEEE 1364-2005 §27.16: one index only (a VerA limit), as `vpi_handle_by_index`.
pub export fn vpi_handle_by_multi_index(obj: abi.vpiHandle, num_index: c_int, index_array: ?[*]const c_int) abi.vpiHandle {
    const t = status.enter("vpi_handle_by_multi_index") orelse return null;
    const o = status.object("vpi_handle_by_multi_index", obj) orelse return null;
    const idx = index_array orelse {
        status.fail("NOINDEX", "vpi_handle_by_multi_index: index_array is NULL", .{});
        return null;
    };
    var buf: [property.name_buf_len]u8 = undefined;
    // A named event array: one index per dimension, each element's vpiIndex
    // list innermost first.
    if (t.rows.items(.vtype)[@backingInt(o)] == user.vpiNamedEventArray) {
        if (num_index > 0 and num_index == t.listOf(o, @intCast(user.vpiRange)).len) for (t.listOf(o, @intCast(user.vpiNamedEvent))) |m| {
            const ixs = t.listOf(m, @intCast(user.vpiIndex));
            assert(ixs.len == @as(usize, @intCast(num_index)));
            const matches = for (ixs, 0..) |ix, k| {
                if (constOf(t, ix) != idx[ixs.len - 1 - k]) break false;
            } else true;
            if (matches) return Handles.object(m);
        };
        status.fail("NOINDEX", "vpi_handle_by_multi_index: no event in `{s}` has the supplied indices", .{property.fullName(&buf, t, o)});
        return null;
    }
    if (num_index != 1) {
        status.fail("NOINDEX", "vpi_handle_by_multi_index: `{s}` takes one index here, not {d} (a VerA limit)", .{ property.fullName(&buf, t, o), num_index });
        return null;
    }
    return vpi_handle_by_index(obj, idx[0]);
}

/// §12.22: vpiInterModPath of two ports (`delays.interModPath`); the
/// derivative of the running analog call (`analog_call.derivative`, V9d).
pub export fn vpi_handle_multi(obj_type: c_int, ref1: abi.vpiHandle, ref2: abi.vpiHandle, ...) callconv(.c) abi.vpiHandle {
    if (status.refused("vpi_handle_multi")) return null;
    switch (obj_type) {
        user.vpiInterModPath => return delays.interModPath(ref1, ref2),
        user.vpiDerivative => return @import("analog_call.zig").derivative(ref1, ref2),
        else => status.fail("NOTRAVERSE", "vpi_handle_multi: {d} is not a many-to-one relationship", .{obj_type}),
    }
    return null;
}

/// §12.23: an iterator over the `obj_type` objects of `ref` (the top-level
/// modules for NULL, §11.6.1 NOTE 1); NULL for an empty set.
pub export fn vpi_iterate(obj_type: c_int, ref: abi.vpiHandle) abi.vpiHandle {
    const h = iterate(obj_type, ref);
    if (Handles.decode(h)) |d| {
        const it = session.s.iters.pool.get(d.index, d.gen).?;
        it.use = ref;
        it.ty = obj_type;
    }
    return h;
}

/// §12.35: the next handle, or NULL at the end, which frees the iterator.
pub export fn vpi_scan(itr: abi.vpiHandle) abi.vpiHandle {
    _ = status.enter("vpi_scan") orelse return null;
    const d = Handles.decode(itr);
    const it = if (d != null and d.?.kind == .iter) session.s.iters.pool.get(d.?.index, d.?.gen) else null;
    const x = it orelse {
        status.fail("BADHANDLE", "vpi_scan: {s} is not a handle to a live iterator", .{Handles.describe(itr)});
        return null;
    };
    assert(x.at <= x.handles.len);
    if (x.at == x.handles.len) {
        freeIter(d.?.index);
        return null;
    }
    x.at += 1;
    return x.handles[x.at - 1];
}

// ---- private ----

fn iterate(obj_type: c_int, ref: abi.vpiHandle) abi.vpiHandle {
    const t = status.enter("vpi_iterate") orelse return null;
    if (status.unansweredType(obj_type)) |u| {
        status.failUnanswered("vpi_iterate", u);
        return null;
    }
    // IEEE 1364-2005 §26.6.39: the callbacks of an object or a time queue,
    // or the global ones for NULL.
    if (obj_type == user.vpiCallback) {
        if (ref != null and Handles.asObject(ref) == null and run.queueTime(ref) == null) {
            _ = status.object("vpi_iterate", ref);
            return null;
        }
        return ownedIter(callback.all(session.s.gpa, ref));
    }
    if (ref == null) {
        if (obj_type == user.vpiTimeQueue) return ownedIter(run.timeQueues(session.s.gpa));
        if (obj_type == user.vpiUserSystf) return ownedIter(systf.all(session.s.gpa));
        // §11.6.2's circled arrows: design-wide sets.
        const set: []const Obj = switch (obj_type) {
            user.vpiModule => t.top,
            user.vpiDiscipline => t.disciplines,
            user.vpiNature => t.natures,
            user.vpiUdpDefn => t.udp_defns,
            else => {
                status.fail("NOTRAVERSE", "vpi_iterate: {d} is not iterable from a NULL reference", .{obj_type});
                return null;
            },
        };
        return objectsIter(set);
    }
    const o = status.object("vpi_iterate", ref) orelse return null;
    // IEEE 1364-2005 §26.6.43: the emitter lists every simple object's uses.
    if (obj_type == user.vpiUse and !t.hasList(o, @intCast(user.vpiUse))) {
        status.fail("NOTRAVERSE", "vpi_iterate: a {s} is no simple expression, so it has no vpiUse", .{property.typeName(t.rows.items(.vtype)[@backingInt(o)])});
        return null;
    }
    if (obj_type > 0 and obj_type < Table.k.array_low and t.hasList(o, @intCast(obj_type))) return objectsIter(t.listOf(o, @intCast(obj_type)));
    const vtype: c_int = t.rows.items(.vtype)[@backingInt(o)];
    const kind = property.kindName(t, o);
    if (std.mem.eql(u8, kind, "code")) {
        status.fail("NOTRAVERSE", "vpi_iterate: a {s} is the reference object of no relationship {d}", .{ property.typeName(vtype), obj_type });
        return null;
    }
    // §11.6.8 net ->> port: the ports of its module whose low connection it is.
    if (vtype == user.vpiNet and obj_type == user.vpiPort) return lowConnPorts(t, o);
    // IEEE 1364-2005 §26.6.22/§26.6.23 drivers and loads of a net or reg.
    if ((vtype == user.vpiNet or (vtype == user.vpiReg and std.mem.eql(u8, kind, "reg"))) and
        (obj_type == user.vpiDriver or obj_type == user.vpiLoad or obj_type == user.vpiLocalDriver or obj_type == user.vpiLocalLoad))
        return driversLoads(t, o, obj_type == user.vpiDriver or obj_type == user.vpiLocalDriver, obj_type == user.vpiLocalDriver or obj_type == user.vpiLocalLoad);
    if (vtype == user.vpiModule) {
        status.fail("NOTRAVERSE", "vpi_iterate: no one-to-many relationship {d} from a module", .{obj_type});
        return null;
    }
    status.fail("NOTRAVERSE", "vpi_iterate: a {s} is the reference object of no one-to-many relationship {d}", .{ kind, obj_type });
    return null;
}

/// An iterator over handles a routine computed (owned by the iterator).
fn ownedIter(handles: std.mem.Allocator.Error![]abi.vpiHandle) abi.vpiHandle {
    const hs = handles catch return oom();
    if (hs.len == 0) {
        session.s.gpa.free(hs);
        return null;
    }
    const at = session.s.iters.pool.add(session.s.gpa, .{ .handles = hs }) catch {
        session.s.gpa.free(hs);
        return oom();
    };
    return Handles.encode(.iter, at.index, at.gen);
}

/// An iterator over table rows.
fn objectsIter(set: []const Obj) abi.vpiHandle {
    if (set.len == 0) return null;
    const gpa = session.s.gpa;
    const hs = gpa.alloc(abi.vpiHandle, set.len) catch return oom();
    for (set, hs) |o, *h| h.* = Handles.object(o);
    const at = session.s.iters.pool.add(gpa, .{ .handles = hs }) catch {
        gpa.free(hs);
        return oom();
    };
    return Handles.encode(.iter, at.index, at.gen);
}

/// IEEE 1364-2005 §26.6.22/§26.6.23 (old `reverse_index.driversLoads`):
/// the drivers (`drivers`) or loads of net or reg `o`, in row order. A prim
/// term drives what its output names and loads what an input names (both
/// through an inout); a continuous assignment drives its left side and
/// loads what its right side reads; a force or assign statement too while
/// its hold is active (§26.6.6 Details i, j); a port of `o`'s module of its
/// name, by its direction. `local` keeps what `o`'s own module holds.
fn driversLoads(t: *const Table, o: Obj, drivers: bool, local: bool) abi.vpiHandle {
    const gpa = session.s.gpa;
    var out: std.ArrayList(abi.vpiHandle) = .empty;
    defer out.deinit(gpa);
    const m = t.moduleOf(o);
    const vtypes = t.rows.items(.vtype);
    for (0..t.rows.len) |i| {
        const x: Obj = @fromBackingInt(@as(u32, @intCast(i)));
        if (x == o) continue;
        if (local and t.moduleOf(x) != m) continue;
        const hit = switch (vtypes[i]) {
            user.vpiPrimTerm => mentions(t, t.edgeTo(x, @intCast(user.vpiExpr)), o) and switch (t.propOf(x, @intCast(user.vpiDirection)) orelse 0) {
                user.vpiOutput => drivers,
                user.vpiInout => true,
                else => !drivers,
            },
            user.vpiContAssign => mentions(t, t.edgeTo(x, @intCast(if (drivers) user.vpiLhs else user.vpiRhs)), o),
            user.vpiForce, user.vpiAssignStmt => activeOverride(t, x) and mentions(t, t.edgeTo(x, @intCast(if (drivers) user.vpiLhs else user.vpiRhs)), o),
            user.vpiPort => vtypes[@backingInt(o)] == user.vpiNet and t.moduleOf(x) == m and t.rows.items(.name)[i] == t.rows.items(.name)[@backingInt(o)] and switch (t.propOf(x, @intCast(user.vpiDirection)) orelse 0) {
                user.vpiInput => drivers,
                user.vpiOutput => !drivers,
                user.vpiInout => true,
                else => false,
            },
            else => false,
        };
        if (hit) out.append(gpa, Handles.object(x)) catch return oom();
    }
    return handlesIter(out.items);
}

/// Does expression row `root` read `target`'s storage: is it the object, a
/// declared object on its slot, a select of it, or an operation or call
/// with such an operand? A worklist bounded by the table.
fn mentions(t: *const Table, root: Obj, target: Obj) bool {
    var todo: [256]Obj = undefined;
    var n: usize = 0;
    if (root == .none) return false;
    todo[0] = root;
    n = 1;
    const classes = t.rows.items(.class);
    const payloads = t.rows.items(.payload);
    var steps: usize = 0;
    while (n > 0) : (steps += 1) {
        if (steps > t.rows.len) return false;
        n -= 1;
        const e = todo[n];
        if (e == target) return true;
        const kind = property.kindName(t, e);
        if (!std.mem.eql(u8, kind, "code")) {
            if (classes[@backingInt(e)] == .slot and classes[@backingInt(target)] == .slot and payloads[@backingInt(e)] == payloads[@backingInt(target)]) return true;
            continue;
        }
        switch (t.rows.items(.vtype)[@backingInt(e)]) {
            user.vpiPartSelect, user.vpiNetBit, user.vpiRegBit => {
                const p = t.edgeTo(e, @intCast(user.vpiParent));
                if (p != .none and n < todo.len) {
                    todo[n] = p;
                    n += 1;
                }
            },
            user.vpiOperation, user.vpiFuncCall, user.vpiSysFuncCall => for ([_]c_int{ user.vpiOperand, user.vpiArgument }) |tag| for (t.listOf(e, @intCast(tag))) |x| {
                if (n == todo.len) break;
                todo[n] = x;
                n += 1;
            },
            else => {}, // else: no other class reads through operands
        }
    }
    return false;
}

/// §26.6.6 i, j: whether force or assign statement `x`'s hold is active
/// now: one of its `override_on`s holds its target with the process it
/// installed (a VPI force has an empty range and is no statement's).
fn activeOverride(t: *const Table, x: Obj) bool {
    const st = session.s.state orelse return false;
    if (t.rows.items(.class)[@backingInt(x)] != .stmt) return false;
    const first = t.rows.items(.payload)[@backingInt(x)];
    const last = t.propOf(x, Table.k.done_pc) orelse return false;
    const p = st.p;
    for (first..last + 1) |pc| {
        if (p.insts.items(.tag)[pc] != .override_on) continue;
        const ov = p.extraData(@import("std_sim").Program.Override, p.insts.items(.data)[pc].a);
        const layers = st.holds_by_slot.get(ov.slot) orelse continue;
        if (ov.width != 0) {
            for (layers.parts.items) |part| if (part.range.start == ov.start) return true;
            continue;
        }
        if (if (ov.force) layers.force else layers.assign) |r| if (r.start == ov.start) return true;
    }
    return false;
}

/// The ports of net `o`'s module whose vpiLowConn is `o`.
fn lowConnPorts(t: *const Table, o: Obj) abi.vpiHandle {
    const m = t.moduleOf(o);
    if (m == .none) return null;
    var out: std.ArrayList(abi.vpiHandle) = .empty;
    defer out.deinit(session.s.gpa);
    for (t.listOf(m, @intCast(user.vpiPort))) |pt| if (t.edgeTo(pt, @intCast(user.vpiLowConn)) == o) {
        out.append(session.s.gpa, Handles.object(pt)) catch return oom();
    };
    return handlesIter(out.items);
}

/// The value of element or bit `m`'s vpiIndex constant, or null.
fn indexOf(t: *const Table, m: Obj) ?i64 {
    const c = t.edgeTo(m, @intCast(user.vpiIndex));
    if (c == .none) return null;
    return constOf(t, c);
}

/// Constant row `c`'s value as a 32-bit integer.
fn constOf(t: *const Table, c: Obj) i64 {
    assert(t.rows.items(.class)[@backingInt(c)] == .constant);
    const k = t.consts[t.rows.items(.payload)[@backingInt(c)]];
    const word = t.const_words[k.words.start];
    return @as(i32, @bitCast(@as(u32, @truncate(word))));
}

/// Whether class `vtype` draws the analog single arrow `obj_type`
/// (§11.6.2-§11.6.7, old `handle.analogEdge`): one with no target is
/// "no such object", NULL with no error.
fn analogEdge(vtype: c_int, obj_type: c_int) bool {
    return switch (vtype) {
        user.vpiNet => obj_type == user.vpiNode or obj_type == user.vpiDiscipline,
        user.vpiPort => obj_type == user.vpiNode,
        user.vpiNode => obj_type == user.vpiDiscipline,
        user.vpiBranch => obj_type == user.vpiPosNode or obj_type == user.vpiNegNode or obj_type == user.vpiDiscipline or obj_type == user.vpiFlow or obj_type == user.vpiPotential,
        user.vpiQuantity => obj_type == user.vpiBranch or obj_type == user.vpiNature,
        user.vpiDiscipline => obj_type == user.vpiFlowNature or obj_type == user.vpiPotentialNature,
        user.vpiNature => obj_type == user.vpiParent,
        else => false,
    };
}

fn noEdge(obj_type: c_int, kind: []const u8) abi.vpiHandle {
    status.fail("NOTRAVERSE", "vpi_handle: a {s} has no relationship {d}", .{ kind, obj_type });
    return null;
}

fn oom() abi.vpiHandle {
    status.fail("NOMEM", "vpi_iterate: out of memory", .{});
    return null;
}

/// Old `handle.modelName`: `text` in the old model's key spelling (an
/// escaped segment's `.` as a space, a `$`- or `\`-led one keeping a `\`),
/// or null when an escaped segment does not end at white space before a
/// `.` or the end, or the result passes `buf`.
fn modelName(buf: []u8, text: []const u8) ?[]const u8 {
    if (std.mem.findScalar(u8, text, '\\') == null) return text;
    var n: usize = 0;
    var i: usize = 0;
    while (i < text.len) {
        assert(n <= i + 1);
        if (text[i] != '\\') {
            const end = std.mem.findScalarPos(u8, text, i, '.') orelse text.len;
            if (n + (end - i) > buf.len) return null;
            @memcpy(buf[n..][0 .. end - i], text[i..end]);
            n += end - i;
            i = end;
        } else {
            const end = std.mem.findAnyPos(u8, text, i, " \t\n\r") orelse return null;
            if (end == i + 1) return null;
            const body = text[i + 1 .. end];
            if (body[0] == '$' or body[0] == '\\') {
                if (n == buf.len) return null;
                buf[n] = '\\';
                n += 1;
            }
            for (body) |c| {
                if (n == buf.len) return null;
                buf[n] = if (c == '.') ' ' else c;
                n += 1;
            }
            i = end + 1;
            if (i < text.len and text[i] != '.') return null;
        }
        if (i < text.len) {
            if (n == buf.len) return null;
            buf[n] = '.';
            n += 1;
            i += 1;
        }
    }
    return buf[0..n];
}

test "modelName: escaped segments end at white space, plain ones at a period" {
    var buf: [64]u8 = undefined;
    try std.testing.expectEqualStrings("top.m 1.u[1]", modelName(&buf, "top.\\m.1 .u[1]").?);
    try std.testing.expectEqualStrings("\\$x", modelName(&buf, "\\$x ").?);
    try std.testing.expect(modelName(&buf, "top.\\m.1") == null);
    try std.testing.expect(modelName(&buf, "\\ x") == null);
    try std.testing.expectEqualStrings("a.b", modelName(&buf, "a.b").?);
}
