//! A mixed module's digital half as the analog block sees it (the old
//! `analog/discrete_input.zig` and `context.isMixed`): an instance's
//! continuous assignments, `initial`/`always` processes and nets in; the
//! digital-owned values its analog blocks read out, each a host-written
//! card row of its own name (`n`, `u.clk`), zero by default, typed per
//! Table 7-1. Such a net never becomes an unknown. A module whose digital
//! part is only `initial` blocks of plain assignments is not mixed.
//! Cites: VAMS-2023 §3.7, §7.2, §7.2.2, §7.3.1, §7.3.6.5, Table 7-1.
//!
//! Contents:
//! - `pub const Kind = enum`
//! - `pub fn mark(s: *Sema, unit: *Unit) Allocator.Error!void`
//! - `pub fn declare(s: *Sema, unit: *Unit, kind: Kind) Allocator.Error!void`
//! - `pub fn base(vir: *const Vir, r: Inst.Ref) ?Inst.Index`
//! - `pub fn writes(vir: *const Vir, b: Vir.Body, out: *std.ArrayList(Inst.Index), arena: Allocator, depth: u32) Allocator.Error!void`
//! - `pub fn isMixed(s: *Sema, unit: *Unit) Allocator.Error!bool`
//! - `pub fn isWreal(unit: *const Unit, d: Inst.Index) bool`, `pub fn isVariablePort`
//! - `pub fn sites(s: *Sema, order: []const *Unit) Allocator.Error!void`, `pub fn hasSite`, `pub fn exportD2a`
//! - `pub fn addRow(s: *Sema, unit: *Unit, src: Inst.Index, name: []const u8, ty: Air.Device.Param.Type) Allocator.Error!Air.Device.Param.Index`, `pub const xz_pending`
//! - private `Owned`, `Reads`, `Mixed` (`item`, `decl.eachItem`'s visitors)

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const access = @import("access.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Unit = Sema.Unit;

/// The deepest statement or expression nesting the walks follow.
const depth_max: u32 = 1 << 12;

/// Who owns a digital value the analog block reads, in the old flattened
/// design's order (`declareDiscreteInputs`): continuous assignments, then
/// processes, then tasks, then switch terminals, then discrete nets read by
/// name. Every unit's run of one kind is declared before the next kind's.
pub const Kind = enum(u8) { assign, process, task, gate, read };

/// `mark`'s digital-owned pass over one `kind`: a continuous assignment's
/// target, a discrete process's or task's writes, and (M3, §8.5.3.5) a
/// switch-level gate instance's terminal nets, whose value the switch
/// kernel resolves.
const Owned = struct {
    out: *std.ArrayList(Inst.Index),
    kind: Kind,

    pub fn item(o: Owned, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        const tag = vir.instructions.items(.tag)[@backingInt(i)];
        const kind: Kind = switch (tag) {
            .assign => .assign,
            .initial, .always => .process,
            .function => .task,
            .instance => .gate,
            else => return, // else: no digital process
        };
        if (kind != o.kind) return;
        switch (tag) {
            .assign => {
                const a = decl.payloadOf(vir, Inst.Assign, i);
                const lhs = vir.body(a.lhs);
                if (lhs.len == 0) return;
                const t = base(vir, lhs[lhs.len - 1].toRef()) orelse return;
                switch (vir.instructions.items(.tag)[@backingInt(t)]) {
                    // A.6.1 a continuous assignment drives a net, never a variable.
                    .variable => try s.failRule(.{ .part = .first }, .E0438, unit.file, lhs[lhs.len - 1].toRef(), "", .{}),
                    .net => if (try continuous(s, unit, t)) try s.failRule(.{ .part = .first }, .E0435, unit.file, lhs[lhs.len - 1].toRef(), "`{s}` is driven by a continuous assignment", .{vir.string(decl.nameOf(vir, t))}) else try o.out.append(s.arena, t),
                    else => try o.out.append(s.arena, t), // else: every other instruction takes the general case
                }
            },
            .initial, .always => try writes(vir, decl.payloadOf(vir, Inst.Process, i).body, o.out, s.arena, 0),
            // A.2.7 a task is enabled only from the discrete context, so what its
            // body writes is digital-owned too (every task, enabled or not).
            .function => {
                const f = decl.payloadOf(vir, Inst.Function, i);
                if (f.flags.task) try writes(vir, f.body, o.out, s.arena, 0);
            },
            .instance => if (decl.payloadOf(vir, Inst.Instance, i).flags.kind == .gate) try switchTerminals(s, unit, i, o.out),
            else => {}, // else: no digital process
        }
    }
};

/// `mark`'s analog-reads pass: every variable and net an analog block reads.
const Reads = struct {
    out: *std.AutoArrayHashMapUnmanaged(Inst.Index, ReadCount),
    skip: *const Skip,

    pub fn item(r: Reads, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        switch (unit.vir.instructions.items(.tag)[@backingInt(i)]) {
            .analog, .analog_initial => try analogReads(s, unit, decl.payloadOf(unit.vir, Inst.Process, i).body, r.out, r.skip),
            else => {}, // else: not an analog block
        }
    }
};

/// Fills `unit.discrete` with the digital-owned values the instance's
/// analog blocks read, one run per `Kind` in its order (`discrete_ends`);
/// a value two kinds own keeps its first place. M1: a generate scheme's
/// items are unrolled (`decl.eachItem`), not only the module's top-level
/// ones.
pub fn mark(s: *Sema, unit: *Unit) Allocator.Error!void {
    assert(unit.discrete.items.len == 0);
    if (!try isMixed(s, unit)) return initial(s, unit);
    s.mixed = true;
    var env = try decl.envOf(s, unit);
    defer env.deinit();
    const top = unit.module.body;
    var owned: std.ArrayList(Inst.Index) = .empty;
    // §7.3.4 the digital set: every owned value, unfiltered, every discrete
    // net or port, and every event a digital process triggers.
    for (std.enums.values(Kind)) |k| if (k != .read) {
        owned.clearRetainingCapacity();
        try decl.eachItem(s, unit, &env, top, Owned{ .out = &owned, .kind = k }, .silent, 0);
        for (owned.items) |d| try unit.owned.put(s.arena, d, {});
    };
    for (unit.vir.body(top)) |i| switch (unit.vir.instructions.items(.tag)[@backingInt(i)]) {
        .net, .io => if (try discreteDecl(s, unit, decl.canonical(unit.vir, i))) try unit.owned.put(s.arena, decl.canonical(unit.vir, i), {}),
        else => {}, // else: no net
    };
    try decl.eachItem(s, unit, &env, top, Triggers{}, .silent, 0);
    var skip: Skip = .empty;
    try decl.eachItem(s, unit, &env, top, Sites{ .skip = &skip }, .silent, 0);
    var reads: std.AutoArrayHashMapUnmanaged(Inst.Index, ReadCount) = .empty;
    try decl.eachItem(s, unit, &env, top, Reads{ .out = &reads, .skip = &skip }, .silent, 0);
    try bridgeReads(s, unit, &reads);
    var it = unit.guarded.iterator();
    while (it.next()) |e| e.value_ptr.* = reads.contains(e.key_ptr.*);
    for (std.enums.values(Kind)) |k| {
        owned.clearRetainingCapacity();
        if (k == .read) {
            // §7.3.1 a discrete net the analog block reads holds the kernel's value.
            for (reads.keys()) |d| if (unit.vir.instructions.items(.tag)[@backingInt(d)] != .variable and try discreteDecl(s, unit, d)) try owned.append(s.arena, d);
            var g = unit.guarded.keyIterator();
            while (g.next()) |d| if (!reads.contains(d.*) and unit.vir.instructions.items(.tag)[@backingInt(d.*)] != .variable and try discreteDecl(s, unit, d.*)) try owned.append(s.arena, d.*);
        } else try decl.eachItem(s, unit, &env, top, Owned{ .out = &owned, .kind = k }, .silent, 0);
        for (owned.items) |d| {
            if (!reads.contains(d) and !unit.guarded.contains(d)) continue;
            if (std.mem.findScalar(Inst.Index, unit.discrete.items, d) != null) continue;
            try unit.discrete.append(s.arena, d);
        }
        unit.discrete_ends[@backingInt(k)] = @intCast(unit.discrete.items.len);
    }
    // §7.3.2 a digital input read only four-state ways gets an unknown plane.
    for (unit.discrete.items) |d| {
        const c = reads.get(d) orelse continue;
        if (c.n != 0 and c.n == c.xz) try unit.xz.put(s.arena, d, xz_pending);
    }
}

/// The instructions `analogReads` passes over (§7.3.4: a D2A site's term,
/// its operand, and the wait it guards, whose body is not read).
const Skip = std.AutoHashMapUnmanaged(Inst.Index, void);
const no_skip: Skip = .empty;

/// `mark`'s pass for the events a digital process triggers (`-> e`).
const Triggers = struct {
    pub fn item(_: Triggers, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .initial, .always => try triggers(s, unit, decl.payloadOf(vir, Inst.Process, i).body, 0),
            else => {}, // else: no digital process
        }
    }
};

fn triggers(s: *Sema, unit: *Unit, body: Vir.Body, depth: u32) Allocator.Error!void {
    @setEvalBranchQuota(4000);
    if (depth > depth_max) return;
    const vir = unit.vir;
    for (vir.body(body)) |i| {
        const data = vir.instructions.items(.data)[@backingInt(i)];
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .trigger => if (base(vir, data.un_node.operand)) |d| if (vir.instructions.items(.tag)[@backingInt(d)] == .event) try unit.owned.put(s.arena, d, {}),
            inline else => |t| if (comptime Inst.dataKind(t) == .pl_node) { // else: every other instruction by its own tag (comptime)
                const P = Inst.Payload(t);
                if (P != void) {
                    const p = vir.extraData(P, data.pl_node.payload_index);
                    inline for (@typeInfo(P).@"struct".field_names) |name| {
                        const F = @FieldType(P, name);
                        if (F == Vir.Body) try triggers(s, unit, @field(p, name), depth + 1);
                        if (F == Vir.List(Inst.Arm)) for (vir.list(Inst.Arm, @field(p, name))) |arm| try triggers(s, unit, arm.body, depth + 1);
                    }
                }
            },
        }
    }
}

/// `mark`'s pass for the explicit D2A sites of the analog blocks.
const Sites = struct {
    skip: *Skip,

    pub fn item(x: Sites, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .analog, .analog_initial => try siteWalk(s, unit, decl.payloadOf(vir, Inst.Process, i).body, x.skip, 0),
            else => {}, // else: not an analog block
        }
    }
};

/// §7.3.4 the event controls of `body`, in order: a term `d`, `posedge d`
/// or `negedge d` over a value of the digital set is a site.
fn siteWalk(s: *Sema, unit: *Unit, body: Vir.Body, skip: *Skip, depth: u32) Allocator.Error!void {
    if (depth > depth_max) return;
    const vir = unit.vir;
    for (vir.body(body)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .block => try siteWalk(s, unit, decl.payloadOf(vir, Inst.Block, i).body, skip, depth + 1),
        .condbr => {
            const x = decl.payloadOf(vir, Inst.CondBr, i);
            try siteWalk(s, unit, x.then, skip, depth + 1);
            try siteWalk(s, unit, x.@"else", skip, depth + 1);
        },
        .case => for (vir.list(Inst.Arm, decl.payloadOf(vir, Inst.Case, i).arms)) |arm| try siteWalk(s, unit, arm.body, skip, depth + 1),
        .loop => {
            const x = decl.payloadOf(vir, Inst.Loop, i);
            try siteWalk(s, unit, x.body, skip, depth + 1);
        },
        .repeat => try siteWalk(s, unit, decl.payloadOf(vir, Inst.Repeat, i).body, skip, depth + 1),
        .event_wait => {
            const x = decl.payloadOf(vir, Inst.EventWait, i);
            var stack: [64]Inst.Ref = undefined;
            var sp: usize = 1;
            stack[0] = x.event;
            var any = false;
            for (0..4096) |_| {
                if (sp == 0) break;
                sp -= 1;
                const r = stack[sp];
                const t = r.toIndex() orelse continue;
                if (vir.instructions.items(.tag)[@backingInt(t)] == .event_or and sp + 2 <= stack.len) {
                    const o = decl.payloadOf(vir, Inst.Bin, t);
                    stack[sp] = o.rhs; // left before right: the left on top
                    stack[sp + 1] = o.lhs;
                    sp += 2;
                    continue;
                }
                const tag = vir.instructions.items(.tag)[@backingInt(t)];
                const o: Inst.Ref = if (tag == .posedge or tag == .negedge) vir.instructions.items(.data)[@backingInt(t)].un_node.operand else r;
                const oi = o.toIndex() orelse continue;
                if (vir.instructions.items(.tag)[@backingInt(oi)] != .decl_ref) continue;
                const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(oi)].decl_tok.decl);
                if (!unit.owned.contains(d)) continue;
                // ponytail: one site per Vir term per instance; an analog block
                // a loop generate unrolls shares its sites across iterations,
                // where the old flattener has one per copy.
                if (std.mem.findScalar(Inst.Index, unit.d2a_terms.items, t) == null) try unit.d2a_terms.append(s.arena, t);
                try skip.put(s.arena, t, {});
                try skip.put(s.arena, oi, {});
                any = true;
            }
            if (any) {
                try skip.put(s.arena, i, {});
                try guardedReads(s, unit, x.body, 0);
                var w: std.ArrayList(Inst.Index) = .empty;
                try writes(vir, x.body, &w, s.arena, 0);
                for (w.items) |v| try unit.d2a_writes.put(s.arena, decl.canonical(vir, v), {});
            }
            try siteWalk(s, unit, x.body, skip, depth + 1);
        },
        else => {}, // else: no statement body
    };
}

/// Every declaration a guarded body reads by name (its nested bodies too).
fn guardedReads(s: *Sema, unit: *Unit, body: Vir.Body, depth: u32) Allocator.Error!void {
    @setEvalBranchQuota(4000);
    if (depth > depth_max) return;
    const vir = unit.vir;
    for (vir.body(body)) |i| {
        const data = vir.instructions.items(.data)[@backingInt(i)];
        try guardedOperands(s, unit, i, 0);
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            inline else => |t| if (comptime Inst.dataKind(t) == .pl_node) {
                const P = Inst.Payload(t);
                if (P != void) {
                    const p = vir.extraData(P, data.pl_node.payload_index);
                    inline for (@typeInfo(P).@"struct".field_names) |name| {
                        const F = @FieldType(P, name);
                        if (F == Vir.Body) try guardedReads(s, unit, @field(p, name), depth + 1);
                        if (F == Vir.List(Inst.Arm)) for (vir.list(Inst.Arm, @field(p, name))) |arm| try guardedReads(s, unit, arm.body, depth + 1);
                    }
                }
            },
        }
    }
}

/// The names an instruction reads, through its operands.
fn guardedOperands(s: *Sema, unit: *Unit, top: Inst.Index, depth: u32) Allocator.Error!void {
    _ = depth;
    const vir = unit.vir;
    var stack: std.ArrayList(Inst.Index) = .empty;
    var ops: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    try stack.append(s.arena, top);
    for (0..vir.instructions.len) |_| {
        const i = stack.pop() orelse return;
        const tag = vir.instructions.items(.tag)[@backingInt(i)];
        if (tag == .decl_ref) {
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
            switch (vir.instructions.items(.tag)[@backingInt(d)]) {
                .variable, .net, .io => if (!unit.guarded.contains(d)) try unit.guarded.put(s.arena, d, false),
                else => {}, // else: no value
            }
            continue;
        }
        // An assignment's target is written, not read.
        if (tag == .store or tag == .store_nb) {
            if (decl.payloadOf(vir, Inst.Bin, i).rhs.toIndex()) |r| try stack.append(s.arena, r);
            continue;
        }
        ops.clearRetainingCapacity();
        try @import("control.zig").operands(s.arena, vir, i, &ops);
        var it = ops.keyIterator();
        while (it.next()) |o| try stack.append(s.arena, o.*);
    }
}
/// How often the analog blocks read a declaration by name, and how many of
/// those reads are a `===`/`!==` operand or a `case` subject.
const ReadCount = struct { n: u32 = 0, xz: u32 = 0 };

/// A `Unit.xz` row not declared yet.
pub const xz_pending: Air.Device.Param.Index = @fromBackingInt(std.math.maxInt(u32));

/// Counts `r` as a four-state read when it is a name.
fn fourStateRead(vir: *const Vir, r: Inst.Ref, out: *std.AutoArrayHashMapUnmanaged(Inst.Index, ReadCount), arena: Allocator) Allocator.Error!void {
    const i = r.toIndex() orelse return;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) return;
    const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
    (try out.getOrPutValue(arena, d, .{})).value_ptr.xz += 1;
}

/// One card row per value of `kind` `mark` found, after every parameter
/// (the old flattened design's order: `decl.run` declares every unit's
/// run of one kind before the next kind's), bound so an analog read is its
/// `arg`.
pub fn declare(s: *Sema, unit: *Unit, kind: Kind) Allocator.Error!void {
    const vir = unit.vir;
    const k = @backingInt(kind);
    const start = if (k == 0) 0 else unit.discrete_ends[k - 1];
    assert(start <= unit.discrete_ends[k]);
    for (unit.discrete.items[start..unit.discrete_ends[k]]) |d| {
        const ty: Air.Device.Param.Type = switch (vir.instructions.items(.tag)[@backingInt(d)]) {
            .variable => switch (decl.payloadOf(vir, Inst.Variable, d).flags.storage) {
                .real, .realtime => .real,
                .integer, .time, .reg, .none => .integer,
                .string => {
                    try s.fail(.E0437, unit.file, firstWrite(vir, d) orelse d.toRef(), "`{s}` is a digital `string`, and Table 7-1 converts only integer, bit and real values", .{vir.string(decl.nameOf(vir, d))});
                    _ = unit.xz.remove(d);
                    continue;
                },
            },
            .net => if (decl.payloadOf(vir, Inst.Net, d).flags.net == .wreal) .real else .integer,
            // A port: a `wreal`, or a `real` variable port, carries a real.
            else => if (isWreal(unit, d) or chainStorage(unit, d) == .real or chainStorage(unit, d) == .realtime) .real else .integer, // else: every other instruction takes the general case
        };
        // §7.2.2 a child's discrete port connected to a parent value that
        // has its own row reads that row (the old flattener renames it).
        var name: []const u8 = try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, vir.string(decl.nameOf(vir, d)) });
        if (unit.prefix.len != 0) switch (try parentRow(s, unit, d)) {
            .row => |row| {
                try unit.binds.put(s.arena, d, .{ .param = row });
                // ponytail: a renamed port reads two-state; the parent's own
                // `__xz` row is not followed.
                _ = unit.xz.remove(d);
                continue;
            },
            // The row takes the parent's net's name.
            .net => |n| name = n,
            .none => {},
        };
        if (vir.instructions.items(.tag)[@backingInt(d)] == .variable and decl.payloadOf(vir, Inst.Variable, d).dims.len != 0) {
            try @import("regsel.zig").declareArray(s, unit, d, name);
            _ = unit.xz.remove(d);
            continue;
        }
        // §7.3.4 a value a D2A site's statement reads: its region-1b
        // snapshot row first; read only there, no row of its own.
        if (unit.guarded.get(d)) |also_plain| {
            const snap = try addRow(s, unit, d, try std.fmt.allocPrint(s.arena, "{s}__1b", .{name}), ty);
            try unit.snaps.put(s.arena, d, snap);
            if (!also_plain) {
                try unit.binds.put(s.arena, d, .{ .param = snap });
                _ = unit.xz.remove(d);
                continue;
            }
        }
        const row = try addRow(s, unit, d, name, ty);
        try unit.binds.put(s.arena, d, .{ .param = row });
        // §7.3.1 a wide reg's further words, before its unknown plane.
        if (ty == .integer) try @import("regsel.zig").declare(s, unit, d, name);
        // §7.3.2 its unknown plane, right after it; a real has none.
        if (unit.xz.getPtr(d)) |p| {
            if (ty == .integer) p.* = try addRow(s, unit, d, try std.fmt.allocPrint(s.arena, "{s}__xz", .{name}), .integer) else _ = unit.xz.remove(d);
        }
    }
    assert(s.param_args.items.len == s.device.params.len);
}

/// §7.3.4 the `__d2a<k>` rows: every unit's site terms, units in lowering
/// order, numbered over the whole design (no instance prefix).
pub fn sites(s: *Sema, order: []const *Unit) Allocator.Error!void {
    for (order) |u| for (u.d2a_terms.items) |t| {
        const k = s.d2a_sites.count();
        const row = try addRow(s, u, t, try std.fmt.allocPrint(s.arena, "__d2a{d}", .{k}), .integer);
        try s.d2a_sites.put(s.arena, .{ .instance = u.instance, .term = t }, row);
    };
}

/// Whether a term of event expression `event` is a D2A site of `unit`.
pub fn hasSite(s: *const Sema, unit: *const Unit, event: Inst.Ref) bool {
    const vir = unit.vir;
    var stack: [64]Inst.Ref = undefined;
    var sp: usize = 1;
    stack[0] = event;
    for (0..4096) |_| {
        if (sp == 0) return false;
        sp -= 1;
        const t = stack[sp].toIndex() orelse continue;
        if (vir.instructions.items(.tag)[@backingInt(t)] == .event_or and sp + 2 <= stack.len) {
            const o = decl.payloadOf(vir, Inst.Bin, t);
            stack[sp] = o.lhs;
            stack[sp + 1] = o.rhs;
            sp += 2;
            continue;
        }
        if (s.d2a_sites.contains(.{ .instance = unit.instance, .term = t })) return true;
    }
    return false;
}

/// The mixed runner's half of the D2A sites (gpa-owned): per site, the
/// flat path of the value it waits on and its edge; and the variables only
/// D2A statements assign (§8.5.3.6), by flat name.
pub fn exportD2a(s: *Sema) Allocator.Error!struct { events: []const Sema.Analysis.D2aEvent, held: []const InternPool.String } {
    const ip = &s.zcu.intern_pool;
    const events = try s.gpa.alloc(Sema.Analysis.D2aEvent, s.d2a_sites.count());
    errdefer s.gpa.free(events);
    var held: std.ArrayList(InternPool.String) = .empty;
    defer held.deinit(s.gpa);
    for (s.d2a_sites.keys(), events) |key, *e| {
        const u = for (s.units.items) |*u| {
            if (u.instance == key.instance) break u;
        } else unreachable; // every site's unit is lowered
        const vir = u.vir;
        const tag = vir.instructions.items(.tag)[@backingInt(key.term)];
        const o: Inst.Ref = if (tag == .posedge or tag == .negedge) vir.instructions.items(.data)[@backingInt(key.term)].un_node.operand else key.term.toRef();
        const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(o.toIndex().?)].decl_tok.decl);
        e.* = .{
            .path = try ip.getString(s.gpa, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ u.prefix, vir.string(decl.nameOf(vir, d)) })),
            .edge = switch (tag) {
                .posedge => .posedge,
                .negedge => .negedge,
                else => .any, // else: every other instruction takes the general case
            },
        };
    }
    // A variable every analog write of which is in a D2A statement.
    for (s.units.items) |*u| {
        if (u.d2a_terms.items.len == 0) continue;
        var all: std.ArrayList(Inst.Index) = .empty;
        var in_d2a: std.ArrayList(Inst.Index) = .empty;
        for (u.vir.body(u.module.body)) |i| switch (u.vir.instructions.items(.tag)[@backingInt(i)]) {
            .analog, .analog_initial => {
                const body = decl.payloadOf(u.vir, Inst.Process, i).body;
                try writes(u.vir, body, &all, s.arena, 0);
                try d2aWrites(s, u, body, &in_d2a, 0);
            },
            else => {}, // else: not an analog block
        };
        for (in_d2a.items, 0..) |d, k| {
            if (std.mem.findScalar(Inst.Index, in_d2a.items[0..k], d) != null) continue;
            if (std.mem.count(Inst.Index, all.items, &.{d}) != std.mem.count(Inst.Index, in_d2a.items, &.{d})) continue;
            try held.append(s.gpa, try ip.getString(s.gpa, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ u.prefix, u.vir.string(decl.nameOf(u.vir, d)) })));
        }
    }
    return .{ .events = events, .held = try held.toOwnedSlice(s.gpa) };
}

/// The writes of every D2A-guarded statement under `body`.
fn d2aWrites(s: *Sema, u: *const Unit, body: Vir.Body, out: *std.ArrayList(Inst.Index), depth: u32) Allocator.Error!void {
    @setEvalBranchQuota(4000);
    if (depth > depth_max) return;
    const vir = u.vir;
    for (vir.body(body)) |i| {
        const data = vir.instructions.items(.data)[@backingInt(i)];
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .event_wait => {
                const x = decl.payloadOf(vir, Inst.EventWait, i);
                if (hasSite(s, u, x.event)) try writes(vir, x.body, out, s.arena, 0) else try d2aWrites(s, u, x.body, out, depth + 1);
            },
            inline else => |t| if (comptime Inst.dataKind(t) == .pl_node) { // else: every other instruction by its own tag (comptime)
                const P = Inst.Payload(t);
                if (P != void) {
                    const p = vir.extraData(P, data.pl_node.payload_index);
                    inline for (@typeInfo(P).@"struct".field_names) |name| {
                        const F = @FieldType(P, name);
                        if (F == Vir.Body) try d2aWrites(s, u, @field(p, name), out, depth + 1);
                        if (F == Vir.List(Inst.Arm)) for (vir.list(Inst.Arm, @field(p, name))) |arm| try d2aWrites(s, u, arm.body, out, depth + 1);
                    }
                }
            },
        }
    }
}

/// One host-written card row `name` of type `ty`, zero by default, and its
/// `arg` in the prologue (src: declaration `src`).
pub fn addRow(s: *Sema, unit: *Unit, src: Inst.Index, name: []const u8, ty: Air.Device.Param.Type) Allocator.Error!Air.Device.Param.Index {
    const ip = &s.zcu.intern_pool;
    const zero: InternPool.Index = if (ty == .real) .zero_real else .zero;
    const row: Air.Device.Param.Index = @fromBackingInt(@intCast(s.device.params.len));
    try s.device.params.append(s.gpa, .{
        .name = try ip.getString(s.gpa, name),
        .ty = ty,
        .local = false,
        .default = zero,
        .ranges_start = @intCast(s.device.ranges.items.len),
        .ranges_len = 0,
        .instance = decl.rowInstance(unit.instance),
        .derive = .none,
        .int32 = ty == .integer,
    });
    const vty: Sema.Ty = if (ty == .real) .real else .integer;
    const arg = try s.air.addInst(s.gpa, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = decl.typeIndex(vty), .index = @backingInt(row) } } });
    try s.setSrc(arg, unit.file, src.toRef());
    try s.prologue.append(s.arena, arg);
    try s.param_args.append(s.arena, .{ .ref = .fromIndex(arg), .ty = vty });
    assert(s.param_args.items.len == s.device.params.len);
    return row;
}

/// The declaration an assignment target names (through its selects).
pub fn base(vir: *const Vir, r: Inst.Ref) ?Inst.Index {
    var at = r;
    for (0..depth_max) |_| {
        const i = at.toIndex() orelse return null;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .decl_ref => return decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl),
            .elem => at = decl.payloadOf(vir, Inst.Bin, i).lhs,
            .slice, .slice_up, .slice_down => at = decl.payloadOf(vir, Inst.Triple, i).a,
            else => return null, // else: a concatenation target or no name
        }
    }
    return null;
}

/// Appends every declaration a digital body writes, in order.
pub fn writes(vir: *const Vir, b: Vir.Body, out: *std.ArrayList(Inst.Index), arena: Allocator, depth: u32) Allocator.Error!void {
    if (depth > depth_max) return;
    for (vir.body(b)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .store, .store_nb, .proc_assign, .force => if (base(vir, decl.payloadOf(vir, Inst.Bin, i).lhs)) |d| try out.append(arena, d),
        .store_timed, .store_nb_timed => if (base(vir, decl.payloadOf(vir, Inst.Timed, i).lhs)) |d| try out.append(arena, d),
        .block => try writes(vir, decl.payloadOf(vir, Inst.Block, i).body, out, arena, depth + 1),
        .condbr => {
            const x = decl.payloadOf(vir, Inst.CondBr, i);
            try writes(vir, x.then, out, arena, depth + 1);
            try writes(vir, x.@"else", out, arena, depth + 1);
        },
        .case => for (vir.list(Inst.Arm, decl.payloadOf(vir, Inst.Case, i).arms)) |arm| try writes(vir, arm.body, out, arena, depth + 1),
        .loop => {
            const x = decl.payloadOf(vir, Inst.Loop, i);
            try writes(vir, x.body, out, arena, depth + 1);
            try writes(vir, x.step, out, arena, depth + 1);
        },
        .repeat => try writes(vir, decl.payloadOf(vir, Inst.Repeat, i).body, out, arena, depth + 1),
        .wait => try writes(vir, decl.payloadOf(vir, Inst.Wait, i).body, out, arena, depth + 1),
        .delay => try writes(vir, decl.payloadOf(vir, Inst.Delay, i).body, out, arena, depth + 1),
        .event_wait => try writes(vir, decl.payloadOf(vir, Inst.EventWait, i).body, out, arena, depth + 1),
        else => {}, // else: writes nothing
    };
}

/// §7.2.2 whether the digital half runs on the mixed kernel: a continuous
/// assignment, a `wreal` net, an `always`, an `initial` that does more than
/// assign, or a discrete net the analog block reads by name. `held_writes`
/// gates `a2dReads` on this too, since a non-mixed module's variables are
/// never digital-read.
pub fn isMixed(s: *Sema, unit: *Unit) Allocator.Error!bool {
    const vir = unit.vir;
    var hit = false;
    {
        // A generate scheme's items too (M1).
        var env = try decl.envOf(s, unit);
        defer env.deinit();
        try decl.eachItem(s, unit, &env, unit.module.body, Mixed{ .hit = &hit }, .silent, 0);
    }
    if (hit) return true;
    // Only a net or port of no continuous discipline can be a discrete read.
    const any = for (vir.body(unit.module.body)) |i| {
        const tag = vir.instructions.items(.tag)[@backingInt(i)];
        if ((tag == .net or tag == .io) and try discreteDecl(s, unit, decl.canonical(vir, i))) break true;
    } else false;
    if (!any) return false;
    var reads: std.AutoArrayHashMapUnmanaged(Inst.Index, ReadCount) = .empty;
    for (vir.body(unit.module.body)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .analog, .analog_initial => try analogReads(s, unit, decl.payloadOf(vir, Inst.Process, i).body, &reads, &no_skip),
        else => {}, // else: not an analog block
    };
    for (reads.keys()) |d| if (vir.instructions.items(.tag)[@backingInt(d)] != .variable and try discreteDecl(s, unit, d)) return true;
    return false;
}

// ---- private ----

/// The target of the first assignment to variable `d` in its file (the
/// instructions are in source order), or null for none.
fn firstWrite(vir: *const Vir, d: Inst.Index) ?Inst.Ref {
    for (vir.instructions.items(.tag), 0..) |tag, k| {
        const i: Inst.Index = @fromBackingInt(@intCast(k));
        const lhs = switch (tag) {
            .store, .store_nb, .proc_assign, .force => decl.payloadOf(vir, Inst.Bin, i).lhs,
            .store_timed, .store_nb_timed => decl.payloadOf(vir, Inst.Timed, i).lhs,
            else => continue, // else: assigns nothing
        };
        if (base(vir, lhs) == d) return lhs;
    }
    return null;
}

/// Whether declaration `d` (its first instruction) is a value of the
/// discrete domain (§7.2, §3.7): a variable; a `wreal` net or port; a port
/// declared a variable; a net or port of a discipline that is not
/// continuous. A port declared with no discipline is not (unless a
/// digital process writes it: `mark`'s other passes).
fn discreteDecl(s: *Sema, unit: *const Unit, d: Inst.Index) Allocator.Error!bool {
    const vir = unit.vir;
    switch (vir.instructions.items(.tag)[@backingInt(d)]) {
        .variable => return true,
        .net => return isWreal(unit, d) or !try continuous(s, unit, d),
        .io => {
            if (isWreal(unit, d) or chainStorage(unit, d) != .none) return true;
            // The port's own declaration, not its segment's resolution.
            const net = @import("net.zig");
            const own = net.ownDiscipline(unit, d);
            if (own != .empty) return !try s.zcu.continuousDiscipline(unit.vir.string(own));
            const disc = try net.netDiscipline(s, unit, d);
            if (disc == .empty) return false;
            return !try s.zcu.continuousDiscipline(s.zcu.intern_pool.stringToSlice(disc));
        },
        else => return false, // else: no value of either domain
    }
}

/// Whether any declaration of `d`'s name is `wreal`.
pub fn isWreal(unit: *const Unit, d: Inst.Index) bool {
    const vir = unit.vir;
    for ([_]Vir.Body{ unit.module.ports, unit.module.body }) |body| for (vir.body(body)) |i| {
        if (decl.canonical(vir, i) != d) continue;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .net => if (decl.payloadOf(vir, Inst.Net, i).flags.net == .wreal) return true,
            .io => if (decl.payloadOf(vir, Inst.Io, i).flags.net == .wreal) return true,
            else => {}, // else: no net kind
        }
    };
    return false;
}

/// Whether port `d` is a variable (`output integer o`, `output time t`,
/// `output o; real o;`): A.2.1.2's variable port, never a net.
pub fn isVariablePort(unit: *const Unit, d: Inst.Index) bool {
    return chainStorage(unit, d) != .none;
}

/// The storage a port's declarations give it (`output integer o`, or
/// `output o; real o;`), `.none` for none.
fn chainStorage(unit: *const Unit, d: Inst.Index) Inst.Storage {
    const vir = unit.vir;
    for ([_]Vir.Body{ unit.module.ports, unit.module.body }) |body| for (vir.body(body)) |i| {
        if (decl.canonical(vir, i) != d) continue;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .io => if (decl.payloadOf(vir, Inst.Io, i).flags.storage != .none) return decl.payloadOf(vir, Inst.Io, i).flags.storage,
            .variable => return decl.payloadOf(vir, Inst.Variable, i).flags.storage,
            else => {}, // else: no storage
        }
    };
    return .none;
}

/// What a child's port `d` reads in the parent: the parent's row when its
/// connection is a plain name the parent gave one, or the flat name of a
/// discrete parent net that has none; `.none` otherwise.
const Parent = union(enum) { none, row: Air.Device.Param.Index, net: []const u8 };

fn parentRow(s: *Sema, unit: *const Unit, d: Inst.Index) Allocator.Error!Parent {
    const zcu = s.zcu;
    const parent = zcu.instances.items(.parent)[@backingInt(unit.instance)];
    const pu = for (s.units.items) |*u| {
        if (u.instance == parent) break u;
    } else return .none;
    // §7.8.4 a connect module's discrete port is the digital signal of the
    // module port it bridges (the old flattener's: the parent net's value).
    if (bridgedSignal(s, unit.instance)) |a| return parentValue(s, pu, a);
    // A port a connect module bridges reads the bridge's discrete port: the
    // row takes its name (the old segment's `<bridge>.<port>`).
    if (s.bridged.get(.{ unit.instance, d })) |br| for (s.units.items) |*bu| {
        if (bu.instance != br.bridge) continue;
        for (bu.vir.body(bu.module.ports)) |p| {
            const first = decl.portDecl(bu.vir, p) orelse continue;
            if (try continuous(s, bu, first)) continue;
            return .{ .net = try std.fmt.allocPrint(s.arena, "{s}{s}", .{ bu.prefix, bu.vir.string(decl.nameOf(bu.vir, first)) }) };
        }
    };
    const list = zcu.instances.items(.ports)[@backingInt(unit.instance)];
    for (zcu.ports.items(.formal)[list.start..][0..list.len], zcu.ports.items(.actual)[list.start..][0..list.len]) |f, a| {
        if (decl.portDecl(unit.vir, f) != d) continue;
        return parentValue(s, pu, a);
    }
    return .none;
}

/// The parent's row or discrete net that connection `a` names.
fn parentValue(s: *Sema, pu: *const Unit, a: Inst.Ref) Allocator.Error!Parent {
    const ai = a.toIndex() orelse return .none;
    if (pu.vir.instructions.items(.tag)[@backingInt(ai)] != .decl_ref) return .none;
    const pd = decl.canonical(pu.vir, pu.vir.instructions.items(.data)[@backingInt(ai)].decl_tok.decl);
    if (pu.binds.get(pd)) |bind| if (bind == .param) return .{ .row = bind.param };
    // A parent net of the discrete domain, or a parent variable (§7.2.2:
    // `reg d` driving `u.dnet`): the row takes the parent's name.
    const ptag = pu.vir.instructions.items(.tag)[@backingInt(pd)];
    if ((ptag == .net or ptag == .variable) and try discreteDecl(s, pu, pd))
        return .{ .net = try std.fmt.allocPrint(s.arena, "{s}{s}", .{ pu.prefix, pu.vir.string(decl.nameOf(pu.vir, pd)) }) };
    return .none;
}

/// The parent's connection of the module port connect module `bridge`
/// was inserted on (`Zcu.inserts`), or null for a primitive terminal's
/// bridge or an instance that is no bridge.
fn bridgedSignal(s: *Sema, bridge: @import("../Zcu.zig").Instance.Index) ?Inst.Ref {
    const zcu = s.zcu;
    for (zcu.inserts.items(.instance), zcu.inserts.items(.port), zcu.inserts.items(.bridge)) |child, port, b| {
        if (b != bridge) continue;
        const list = zcu.instances.items(.ports)[@backingInt(child)];
        for (zcu.ports.items(.formal)[list.start..][0..list.len], zcu.ports.items(.actual)[list.start..][0..list.len]) |f, a| if (f == port) return a;
        return null;
    }
    return null;
}

/// §7.8.4 each discrete net of `unit` a module port's connect module
/// bridges: the bridge reads it as its discrete port (`parentRow`), so it
/// is read as an analog block's read is.
fn bridgeReads(s: *Sema, unit: *const Unit, reads: *std.AutoArrayHashMapUnmanaged(Inst.Index, ReadCount)) Allocator.Error!void {
    const zcu = s.zcu;
    const vir = unit.vir;
    for (zcu.inserts.items(.bridge)) |bridge| {
        if (zcu.instances.items(.parent)[@backingInt(bridge)] != unit.instance) continue;
        const a = bridgedSignal(s, bridge) orelse continue;
        if (!try readsSignal(s, bridge)) continue;
        const ai = a.toIndex() orelse continue;
        if (vir.instructions.items(.tag)[@backingInt(ai)] != .decl_ref) continue;
        const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(ai)].decl_tok.decl);
        if (vir.instructions.items(.tag)[@backingInt(d)] == .net and try discreteDecl(s, unit, d)) {
            const g = try reads.getOrPut(s.arena, d);
            if (!g.found_existing) g.value_ptr.* = .{ .n = 1 };
        }
    }
}

/// Whether connect module `bridge` reads the signal it bridges: its
/// discrete port is no `output`. An a2d's discrete port drives the signal
/// (`net_read_by_digital_code_resolves_digital`'s `output cm`), so the
/// signal keeps its own node, which the bridged port names.
fn readsSignal(s: *Sema, bridge: @import("../Zcu.zig").Instance.Index) Allocator.Error!bool {
    const bu = for (s.units.items) |*u| {
        if (u.instance == bridge) break u;
    } else return false;
    for (bu.vir.body(bu.module.ports)) |p| {
        const first = decl.portDecl(bu.vir, p) orelse continue;
        if (try continuous(s, bu, first)) continue;
        return @import("net.zig").dirOf(bu, first) != .output;
    }
    return false;
}

/// `isMixed`'s pass: an item that puts the digital half on the kernel.
const Mixed = struct {
    hit: *bool,

    pub fn item(m: Mixed, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .assign, .always => m.hit.* = true,
            .net => if (decl.payloadOf(vir, Inst.Net, i).flags.net == .wreal) {
                m.hit.* = true;
            },
            .initial => if (!try plain(s, vir, decl.payloadOf(vir, Inst.Process, i).body, 0)) {
                m.hit.* = true;
            },
            else => {}, // else: no digital half
        }
    }
};

/// §8.5.3.5 (M3): a gate-level instance's discrete terminal nets are
/// digital-owned, their value the switch kernel's to resolve. A terminal
/// on a continuous net is a mixed one: its connect module bridges it
/// (§7.8.5.1), and the net stays a node.
fn switchTerminals(s: *Sema, unit: *Unit, i: Inst.Index, out: *std.ArrayList(Inst.Index)) Allocator.Error!void {
    const vir = unit.vir;
    for (vir.list(Inst.Arg, decl.payloadOf(vir, Inst.Instance, i).conns)) |c| {
        const value = vir.body(c.value);
        if (value.len == 0) continue;
        const d = base(vir, value[value.len - 1].toRef()) orelse continue;
        if (vir.instructions.items(.tag)[@backingInt(d)] == .net and !try continuous(s, unit, d)) try out.append(s.arena, d);
    }
}

/// A.6.2/§7.2.2 the old `constantShape`: whether an `initial` body is only
/// blocking assignments of constant expressions to scalar names, in blocks
/// with no local declarations. Only that body means "this variable holds
/// this constant for the whole analysis"; any other runs on the kernel.
fn plain(s: *Sema, vir: *const Vir, b: Vir.Body, depth: u32) Allocator.Error!bool {
    if (depth > depth_max) return false;
    // A call an expression reads is judged by `constant`; one nothing
    // reads is a task enable, which the kernel runs.
    var used: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    for (vir.body(b)) |i| try @import("control.zig").operands(s.arena, vir, i, &used);
    for (vir.body(b)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .call, .call_sys => if (!used.contains(i)) return false,
        .store => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            const t = x.lhs.toIndex() orelse return false;
            if (vir.instructions.items(.tag)[@backingInt(t)] != .decl_ref) return false;
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(t)].decl_tok.decl);
            if (vir.instructions.items(.tag)[@backingInt(d)] == .variable and decl.payloadOf(vir, Inst.Variable, d).dims.len != 0) return false;
            if (!try constant(s, vir, x.rhs, depth + 1)) return false;
        },
        .block => if (!try plain(s, vir, decl.payloadOf(vir, Inst.Block, i).body, depth + 1)) return false,
        // A local declaration, or a statement the kernel runs.
        .variable, .param, .store_nb, .condbr, .case, .loop, .repeat, .wait, .delay, .event_wait, .store_timed, .store_nb_timed, .proc_assign, .force, .deassign, .release, .trigger, .disable, .delay_ctl, .event_ctl, .repeat_ctl => return false,
        else => {}, // else: an operand of the statement that reads it
    };
    return true;
}

/// The old `constantExpr`: whether `r` is built only from literals (no x
/// or z), parameters, operators, §4.3 math and `$rtoi`/`$itor`/`$clog2`.
fn constant(s: *Sema, vir: *const Vir, r: Inst.Ref, depth: u32) Allocator.Error!bool {
    if (depth > depth_max) return false;
    const i = r.toIndex() orelse return true;
    const tag = vir.instructions.items(.tag)[@backingInt(i)];
    switch (tag) {
        .int, .real, .str => return true,
        .big_int => {
            const digits = vir.string(decl.payloadOf(vir, Inst.BigInt, i).digits);
            return std.mem.findAny(u8, digits, "xz?") == null;
        },
        .decl_ref => {
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
            return vir.instructions.items(.tag)[@backingInt(d)] == .param;
        },
        .call_sys => {
            const name = vir.string(decl.payloadOf(vir, Inst.SysCall, i).name);
            const tag_fn = vams.SysFn.Tag.fromName(name) orelse return false;
            if (tag_fn != .@"$rtoi" and tag_fn != .@"$itor" and tag_fn != .@"$clog2" and vams.SysFn.get(tag_fn).family != .math) return false;
        },
        .pos, .neg, .not, .bit_not, .red_and, .red_nand, .red_or, .red_nor, .red_xor, .red_xnor, .add, .sub, .mul, .div, .mod, .pow, .shl, .shr, .ashl, .ashr, .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq, .bit_and, .bit_or, .bit_xor, .bit_xnor, .bool_and, .bool_or, .ternary => {},
        else => return false, // else: a variable, net, call or access is a value only a run computes
    }
    var ops: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    try @import("control.zig").operands(s.arena, vir, i, &ops);
    var it = ops.keyIterator();
    while (it.next()) |o| if (!try constant(s, vir, o.*.toRef(), depth + 1)) return false;
    return true;
}

/// A.6.2 a non-mixed instance's `initial` blocks (each `plain`): the value
/// each assigns a module variable, the last one winning (the old
/// `collectInitialState`). One whose value does not fold is E0433.
fn initial(s: *Sema, unit: *Unit) Allocator.Error!void {
    const vir = unit.vir;
    for (vir.body(unit.module.body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .initial) continue;
        try initialBody(s, unit, decl.payloadOf(vir, Inst.Process, i).body, 0);
    }
}

fn initialBody(s: *Sema, unit: *Unit, b: Vir.Body, depth: u32) Allocator.Error!void {
    if (depth > depth_max) return;
    const vir = unit.vir;
    for (vir.body(b)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .block => try initialBody(s, unit, decl.payloadOf(vir, Inst.Block, i).body, depth + 1),
        .store => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            const t = x.lhs.toIndex().?; // `plain`: a name
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(t)].decl_tok.decl);
            if (vir.instructions.items(.tag)[@backingInt(d)] != .variable) continue;
            const c = (try decl.foldRef(s, unit, x.rhs)) orelse {
                const note = "an initial block runs once, before the analysis, so a value it computes from anything the analysis produces does not exist yet";
                try s.failRule(.{ .note = note }, .E0433, unit.file, x.lhs, "`{s}` is assigned a value that is not constant", .{vir.string(decl.nameOf(vir, d))});
                continue;
            };
            try unit.initial.put(s.arena, d, c);
        },
        else => {}, // else: an operand (`plain` admitted nothing else)
    };
}

/// Whether net `d`'s discipline is of the continuous domain (§3.6.2.2: a
/// `domain`, else a nature bound); no discipline is discrete.
fn continuous(s: *Sema, unit: *const Unit, d: Inst.Index) Allocator.Error!bool {
    // The whole declaration chain (`ground g; electrical g;`), not the first.
    const name = try @import("net.zig").netDiscipline(s, unit, decl.canonical(unit.vir, d));
    return s.zcu.continuousDiscipline(if (name == .empty) "" else s.zcu.intern_pool.stringToSlice(name));
}

/// Every variable or net the analog body `b` reads by name: an access
/// function's operands are nodes, and an assignment's target is written.
/// One worklist, so a deep expression costs no stack and no per-level map.
fn analogReads(s: *Sema, unit: *Unit, b: Vir.Body, out: *std.AutoArrayHashMapUnmanaged(Inst.Index, ReadCount), skip: *const Skip) Allocator.Error!void {
    const vir = unit.vir;
    var stack: std.ArrayList(Inst.Index) = .empty;
    var seen: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    var ops: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    try stack.appendSlice(s.arena, vir.body(b));
    while (stack.pop()) |i| {
        if ((try seen.getOrPut(s.arena, i)).found_existing) continue;
        const tag = vir.instructions.items(.tag)[@backingInt(i)];
        // §7.3.4 a D2A site's term is no read, and its guarded body's reads
        // are snapshots (`unit.guarded`); a guarded wait's other terms are.
        if (skip.contains(i)) {
            if (tag == .event_wait) if (decl.payloadOf(vir, Inst.EventWait, i).event.toIndex()) |e| try stack.append(s.arena, e);
            continue;
        }
        switch (tag) {
            .decl_ref => {
                const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
                switch (vir.instructions.items(.tag)[@backingInt(d)]) {
                    .variable, .net, .io => (try out.getOrPutValue(s.arena, d, .{})).value_ptr.n += 1,
                    else => {}, // else: a parameter, a function, a branch...
                }
                continue;
            },
            .call => if (try access.accessCall(s, unit, i.toRef()) != null) continue,
            .store, .store_nb => {
                if (decl.payloadOf(vir, Inst.Bin, i).rhs.toIndex()) |r| try stack.append(s.arena, r);
                continue;
            },
            // §7.3.2 a read as an operand of `===`/`!==` or a `case` subject.
            .case_eq, .case_neq => {
                const x = decl.payloadOf(vir, Inst.Bin, i);
                try fourStateRead(vir, x.lhs, out, s.arena);
                try fourStateRead(vir, x.rhs, out, s.arena);
            },
            .case => try fourStateRead(vir, decl.payloadOf(vir, Inst.Case, i).operand, out, s.arena),
            else => {}, // else: its operands and bodies, below
        }
        ops.clearRetainingCapacity();
        try @import("control.zig").operands(s.arena, vir, i, &ops);
        var it = ops.keyIterator();
        while (it.next()) |o| try stack.append(s.arena, o.*);
        const bodies: []const Vir.Body = switch (tag) {
            .block => &.{decl.payloadOf(vir, Inst.Block, i).body},
            .condbr => &.{ decl.payloadOf(vir, Inst.CondBr, i).then, decl.payloadOf(vir, Inst.CondBr, i).@"else" },
            .loop => &.{ decl.payloadOf(vir, Inst.Loop, i).cond, decl.payloadOf(vir, Inst.Loop, i).body, decl.payloadOf(vir, Inst.Loop, i).step },
            .repeat => &.{decl.payloadOf(vir, Inst.Repeat, i).body},
            .event_wait => &.{decl.payloadOf(vir, Inst.EventWait, i).body},
            else => &.{}, // else: no body (a case's arms below)
        };
        for (bodies) |x| try stack.appendSlice(s.arena, vir.body(x));
        if (tag == .case) for (vir.list(Inst.Arm, decl.payloadOf(vir, Inst.Case, i).arms)) |arm| try stack.appendSlice(s.arena, vir.body(arm.body));
    }
}
