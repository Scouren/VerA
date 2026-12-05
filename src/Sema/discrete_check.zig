//! §7.2.2 the discrete context's rules (the old `analog/discrete_check.zig`,
//! in part): an instance's `initial`/`always` bodies in, a diagnostic out
//! for each analog construct written there: an analog operator (E0422,
//! §4.5.15 "can not be used inside an initial or always block"), an analog
//! function call (E0430, §4.7.3), a contribution (E0435, §7.3: "Write
//! operations ... are only allowed from the context of their domain"), a
//! system call whose §9.2 digital cell is No (E0821), `initial_step`/
//! `final_step` (E0708, §5.10), a procedural write to a net (E0482, A.6.2),
//! a probe outside an analog event function in an event control (E0484,
//! §8.5.1), a variable on a switch terminal (E0483, §8.5.3.5). A
//! monitored event there is §5.10.3's function, whose "arguments ... are
//! in the continuous context" (§7.3.5): its argument
//! rules hold (E0517), and a digital function called in its arguments is
//! called from the analog context (E0436, §7.3.7). Then the analog blocks:
//! a variable the digital processes also assign (E0432, §7.2.2), and in an
//! `analog initial` block a read of one (E0431, §5.2.1).
//! Cites: VAMS-2023 §4.5.15, §4.7.3, §5.10, §5.10.3.1-§5.10.3.4, §7.2.2,
//! §7.3, §7.3.5, §7.3.7, §8.5.1, §9.2, A.6.2.
//!
//! Contents:
//! - `pub fn check(s: *Sema, unit: *Unit) Allocator.Error!void`
//! - `pub fn walk(s: *Sema, unit: *Unit, b: Vir.Body, v: anytype, depth: u32) Allocator.Error!void`
//! - private `Pass` (`item`, `decl.eachItem`'s visitor)

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const control = @import("control.zig");
const discrete = @import("discrete.zig");
const func = @import("func.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const SysFn = vams.SysFn;
const Unit = Sema.Unit;

/// The deepest statement or expression nesting the walks follow.
const depth_max: u32 = 1 << 12;

/// §7.3.3 an access function in a digital process reads a continuous net
/// (§7.3.6.3); on a net of a discrete discipline it names nothing: E0501.
fn discreteAccess(s: *Sema, unit: *Unit, ac: @import("access.zig").AccessCall, src: Inst.Ref) Allocator.Error!void {
    const vir = unit.vir;
    if (ac.args.len == 0) return;
    const a = ac.args[0].toIndex() orelse return;
    if (vir.instructions.items(.tag)[@backingInt(a)] != .decl_ref) return;
    const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(a)].decl_tok.decl);
    switch (vir.instructions.items(.tag)[@backingInt(d)]) {
        .net, .io => {},
        else => return, // else: a variable or a branch, no net's discipline
    }
    const name = try @import("net.zig").netDiscipline(s, unit, d);
    // No discipline is §3.6.2.4's E0337, the analog side's to report.
    if (name == .empty) return;
    if (try s.zcu.continuousDiscipline(s.zcu.intern_pool.stringToSlice(name))) return;
    const what = vir.string(decl.nameOf(vir, d));
    const half = if ((s.access_kind.get(ac.name) orelse .potential) == .potential) "potential" else "flow";
    try s.failRule(.{ .note = try std.fmt.allocPrint(s.arena, "`{s}` is of discipline `{s}`, which binds no {s} nature, so `{s}` has no {s} to access", .{ what, s.zcu.intern_pool.stringToSlice(name), half, what, half }) }, .E0501, unit.file, src, "`{s}` is not an access function of `{s}`", .{ ac.name, what });
}

/// An instruction of a digital process, in context `where`.
const Digital = struct {
    where: []const u8,
    owners: *const Owners,

    fn inst(d: Digital, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        const file = unit.file;
        const src = i.toRef();
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .step_event => {
                const final = decl.payloadOf(vir, Inst.StepEvent, i).flags.final;
                try s.fail(.E0708, file, src, "`{s}` in {s}, the digital context", .{ if (final) "final_step" else "initial_step", d.where });
            },
            .call => if (try @import("access.zig").accessCall(s, unit, src)) |ac| {
                try discreteAccess(s, unit, ac, src);
            } else if (func.calleeOf(vir, i)) |f| if (decl.payloadOf(vir, Inst.Function, f).flags.analog)
                try s.failRule(.{ .note = "an analog function shall only be called from an analog block or from another analog function" }, .E0430, file, src, "`{s}`", .{vir.string(decl.payloadOf(vir, Inst.Function, f).name)}),
            .contrib, .contrib_indirect => try s.fail(.E0435, file, src, "contributed from {s}", .{d.where}),
            // A.6.2: a blocking, nonblocking or procedural `assign`/`deassign`
            // writes a `variable_lvalue`; only `force`/`release` take a net.
            .store, .store_nb, .proc_assign => |t| try netWrite(s, unit, decl.payloadOf(vir, Inst.Bin, i).lhs, src, t),
            .store_timed, .store_nb_timed => |t| try netWrite(s, unit, decl.payloadOf(vir, Inst.Timed, i).lhs, src, t),
            .deassign => try netWrite(s, unit, vir.instructions.items(.data)[@backingInt(i)].un_node.operand, src, .deassign),
            // §8.5.1 "A2D events must be analog event controlled statements".
            // §7.3.6.1 admits "analog variables that are only assigned values
            // in analog event statements"; any other changes as a probe does.
            // A statement refused as analog-only (E0821, §9.2) is that
            // refusal alone: the fixture's `//! reject E0821`, and the old
            // side's extra E0484 there is a ruled bug (lower.rulings).
            .event_wait => if (!try refusedBody(s, unit, decl.payloadOf(vir, Inst.EventWait, i).body)) if (try probeOutside(s, unit, decl.payloadOf(vir, Inst.EventWait, i).event, d.owners, 0)) |p| {
                // The old words, by what was found: the variable, or the
                // access function a probe calls.
                const pi = p.toIndex().?;
                if (vir.instructions.items(.tag)[@backingInt(pi)] == .decl_ref)
                    try s.fail(.E0484, file, p, "`{s}`, which the analog block assigns outside any event statement, in the event control of {s}", .{ vir.string(decl.nameOf(vir, decl.canonical(vir, vir.instructions.items(.data)[@backingInt(pi)].decl_tok.decl))), d.where })
                else if (try @import("access.zig").accessCall(s, unit, p)) |ac|
                    try s.fail(.E0484, file, p, "`{s}(...)` in the event control of {s}", .{ ac.name, d.where })
                else
                    try s.fail(.E0484, file, p, "a probe, or a variable the analog block assigns outside any event statement, in the event control of {s}", .{d.where});
            },
            .call_sys => {
                const c = decl.payloadOf(vir, Inst.SysCall, i);
                const name = vir.string(c.name);
                const args = vir.list(Inst.Ref, c.args);
                if (analogOnly(name)) {
                    try s.fail(.E0821, file, src, "`{s}` in {s}", .{ name, d.where });
                } else if (SysFn.Tag.fromName(name)) |t| switch (SysFn.get(t).family) {
                    // §9.4.3 the pairing rule is the format text's, so it
                    // holds in the digital context too (§9.4.7 adds %r).
                    .display, .file_out => if (@import("format.zig").shortfall(vir, args)) |nh|
                        try s.fail(.E0810, file, src, "the format string has {d} consuming format specifiers but {d} arguments follow it", .{ nh[0], nh[1] }),
                    else => {}, // else: no format argument
                };
                if (std.mem.eql(u8, name, "absdelta")) {
                    try absdelta(s, unit, args, src);
                    for (args) |a| try digitalCalls(s, unit, a, 0);
                    return;
                }
                const tag = SysFn.Tag.fromName(name) orelse return;
                switch (SysFn.get(tag).family) {
                    .analog_op => try s.fail(.E0422, file, src, "not allowed in {s}", .{d.where}),
                    .event => if (tag == .cross or tag == .above or tag == .timer) {
                        _ = try control.eventArgs(s, unit, tag, args, src);
                        for (args) |a| try digitalCalls(s, unit, a, 0);
                    },
                    else => {}, // else: no rule of the discrete context
                }
            },
            else => {}, // else: no analog construct
        }
    }
};

/// §7.3.6.1 who assigns each variable a digital event control may wait on
/// (the old `Lowered.discrete_reads` and held `.event` state).
const Owners = struct {
    /// Each variable an analog block assigns: true when some assignment
    /// stands outside every event statement.
    analog: std.AutoHashMapUnmanaged(Inst.Index, bool) = .empty,
    /// The variables a digital process or task assigns.
    digital: Set = .empty,
    /// What the tasks write (A.2.7), gathered before `digital` is filled.
    tasks: std.ArrayList(Inst.Index) = .empty,
    /// Whether the module has an analog block at all.
    mixed: bool = false,

    /// Whether variable `d` in an event control is an analog variable not
    /// "only assigned values in analog event statements".
    fn free(o: *const Owners, vir: *const Vir, d: Inst.Index) bool {
        if (!o.mixed or vir.instructions.items(.tag)[@backingInt(d)] != .variable) return false;
        return !o.digital.contains(d) and (o.analog.get(d) orelse true);
    }
};

/// An analog block's assignments to variables: those under an event
/// statement (`in_event`, walked by a second walker, so the recursion is
/// one level) and every one the walk meets outside an event body. A store
/// can be met in both (its event body and the enclosing body list it), so
/// `Owners.analog` is settled after the walk (`settle`).
const AnalogWrites = struct {
    out: *Owners,
    in_event: bool,
    events: *Set,
    outside: *std.ArrayList(Inst.Index),

    pub fn skips(w: AnalogWrites, tag: Inst.Tag) bool {
        return !w.in_event and tag == .event_wait;
    }

    fn inst(w: AnalogWrites, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        const lhs = switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .store, .store_nb => decl.payloadOf(vir, Inst.Bin, i).lhs,
            .event_wait => return if (!w.in_event) walk(s, unit, decl.payloadOf(vir, Inst.EventWait, i).body, AnalogWrites{ .out = w.out, .in_event = true, .events = w.events, .outside = w.outside }, 0),
            else => return, // else: assigns nothing
        };
        const d = discrete.base(vir, lhs) orelse return;
        if (vir.instructions.items(.tag)[@backingInt(d)] != .variable) return;
        if (w.in_event) {
            try w.events.put(s.arena, i, {});
            _ = try w.out.analog.getOrPutValue(s.arena, d, false);
        } else try w.outside.append(s.arena, i);
    }

    /// Marks each variable a store outside every event body assigns.
    fn settle(w: AnalogWrites, vir: *const Vir, s: *Sema) Allocator.Error!void {
        for (w.outside.items) |i| if (!w.events.contains(i)) {
            const d = discrete.base(vir, decl.payloadOf(vir, Inst.Bin, i).lhs).?;
            try w.out.analog.put(s.arena, d, true);
        };
    }
};

const Set = std.AutoHashMapUnmanaged(Inst.Index, void);

/// The variables the digital processes assign, each to the first process
/// (`initial`/`always`) that does.
const Writers = std.AutoHashMapUnmanaged(Inst.Index, Inst.Index);

/// One of `check`'s three passes over the module's items (generate
/// schemes unrolled by `decl.eachItem`): who assigns each variable, then
/// the digital processes, then the analog blocks against what those
/// assign.
const Pass = struct {
    owners: *Owners,
    vars: *const Writers,
    owned: *std.ArrayList(Inst.Index),
    /// `owned`'s processes, row for row.
    writers: *std.ArrayList(Inst.Index),
    phase: enum { owners, digital, analog },

    pub fn item(p: Pass, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        const tag = vir.instructions.items(.tag)[@backingInt(i)];
        if (tag == .instance and p.phase == .digital) return switchVariables(s, unit, i);
        // A.2.7 a task is enabled only from the discrete context: what it
        // writes is digital-owned (discrete.zig `Owned`).
        if (tag == .function and p.phase == .owners) {
            const f = decl.payloadOf(vir, Inst.Function, i);
            if (f.flags.task) try discrete.writes(vir, f.body, &p.owners.tasks, s.arena, 0);
            return;
        }
        const b = switch (tag) {
            .analog, .analog_initial, .initial, .always => decl.payloadOf(vir, Inst.Process, i).body,
            else => return, // else: no process
        };
        const analog = tag == .analog or tag == .analog_initial;
        switch (p.phase) {
            .owners => if (analog) {
                p.owners.mixed = true;
                var events: Set = .empty;
                var outside: std.ArrayList(Inst.Index) = .empty;
                const w: AnalogWrites = .{ .out = p.owners, .in_event = false, .events = &events, .outside = &outside };
                try walk(s, unit, b, w, 0);
                try w.settle(vir, s);
            } else {
                try discrete.writes(vir, b, p.owned, s.arena, 0);
                try p.writers.appendNTimes(s.arena, i, p.owned.items.len - p.writers.items.len);
            },
            .digital => if (!analog) try walk(s, unit, b, Digital{ .where = if (tag == .always) "an always block" else "an initial block", .owners = p.owners }, 0),
            .analog => if (analog) {
                try walk(s, unit, b, Analog{ .vars = p.vars }, 0);
                if (tag != .analog_initial) return;
                var targets: Set = .empty;
                try walk(s, unit, b, Targets{ .out = &targets }, 0);
                try walk(s, unit, b, Initial{ .vars = p.vars, .targets = &targets }, 0);
            },
        }
    }
};

/// The assignment targets of an analog block, by instruction.
const Targets = struct {
    out: *Set,

    fn inst(t: Targets, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .store, .store_nb => if (decl.payloadOf(vir, Inst.Bin, i).lhs.toIndex()) |l| try t.out.put(s.arena, l, {}),
            else => {}, // else: assigns nothing
        }
    }
};

/// §5.2.1 "digital values cannot be accessed from the analog initial block
/// as they have not yet been assigned": a read there of a variable in
/// `vars` the digital processes assign (E0431); `targets` are writes.
const Initial = struct {
    vars: *const Writers,
    targets: *const Set,

    fn inst(n: Initial, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref or n.targets.contains(i)) return;
        const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
        const w = n.vars.get(d) orelse return;
        const name = vir.string(decl.nameOf(vir, d));
        const label = try std.fmt.allocPrint(s.arena, "`{s}` is assigned here, in the discrete context", .{name});
        try s.failRule(.{ .label_src = w.toRef(), .label = label }, .E0431, unit.file, i.toRef(), "`{s}`", .{name});
    }
};

/// An instruction of an analog block, against the variables `vars` the
/// digital processes assign: §7.2.2 "It shall be an error to assign to a
/// given variable in both contexts" (E0432), through an assignment or an
/// analog function's `output`/`inout` actual.
const Analog = struct {
    vars: *const Writers,

    fn inst(a: Analog, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .store, .store_nb => try a.write(s, unit, decl.payloadOf(vir, Inst.Bin, i).lhs),
            .call => if (func.calleeOf(vir, i)) |f| {
                const formals = vir.body(decl.payloadOf(vir, Inst.Function, f).formals);
                const args = vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Call, i).args);
                for (formals[0..@min(formals.len, args.len)], args[0..@min(formals.len, args.len)]) |formal, arg| {
                    switch (decl.payloadOf(vir, Inst.Io, formal).flags.dir) {
                        .output, .inout => try a.write(s, unit, arg),
                        .none, .input => {},
                    }
                }
            },
            else => {}, // else: writes no variable
        }
    }

    fn write(a: Analog, s: *Sema, unit: *Unit, lhs: Inst.Ref) Allocator.Error!void {
        const d = discrete.base(unit.vir, lhs) orelse return;
        const w = a.vars.get(d) orelse return;
        const name = unit.vir.string(decl.nameOf(unit.vir, d));
        const label = try std.fmt.allocPrint(s.arena, "`{s}` is also assigned here, in the discrete context", .{name});
        try s.failRule(.{ .label_src = w.toRef(), .label = label }, .E0432, unit.file, lhs, "`{s}`", .{name});
    }
};

/// Judges each `initial` and `always` body of `unit`'s module, then each
/// analog block's writes against the variables those bodies assign.
pub fn check(s: *Sema, unit: *Unit) Allocator.Error!void {
    var env = try decl.envOf(s, unit);
    defer env.deinit();
    const top = unit.module.body;
    var owners: Owners = .{};
    var owned: std.ArrayList(Inst.Index) = .empty;
    var writers: std.ArrayList(Inst.Index) = .empty;
    try decl.eachItem(s, unit, &env, top, Pass{ .owners = &owners, .vars = undefined, .owned = &owned, .writers = &writers, .phase = .owners }, .silent, 0);
    assert(owned.items.len == writers.items.len);
    var vars: Writers = .empty;
    for (owned.items, writers.items) |d, w| if (unit.vir.instructions.items(.tag)[@backingInt(d)] == .variable) {
        const gop = try vars.getOrPut(s.arena, d);
        if (!gop.found_existing) gop.value_ptr.* = w;
        try owners.digital.put(s.arena, d, {});
    };
    for (owners.tasks.items) |d| try owners.digital.put(s.arena, d, {});
    try decl.eachItem(s, unit, &env, top, Pass{ .owners = &owners, .vars = undefined, .owned = &owned, .writers = &writers, .phase = .digital }, .silent, 0);
    if (vars.count() == 0) return;
    try decl.eachItem(s, unit, &env, top, Pass{ .owners = &owners, .vars = &vars, .owned = &owned, .writers = &writers, .phase = .analog }, .silent, 0);
}

/// `body`'s instructions, and those of every body nested in one, each
/// handed to `v.inst` (a body under an instruction `v.skips` is not).
pub fn walk(s: *Sema, unit: *Unit, b: Vir.Body, v: anytype, depth: u32) Allocator.Error!void {
    // One comptime `dataKind` per instruction tag below.
    @setEvalBranchQuota(4000);
    if (depth > depth_max) return;
    const vir = unit.vir;
    for (vir.body(b)) |i| {
        try v.inst(s, unit, i);
        if (@hasDecl(@TypeOf(v), "skips") and v.skips(vir.instructions.items(.tag)[@backingInt(i)])) continue;
        const data = vir.instructions.items(.data)[@backingInt(i)];
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            inline else => |t| if (comptime Inst.dataKind(t) == .pl_node) {
                const P = Inst.Payload(t);
                if (P == void) continue;
                const p = vir.extraData(P, data.pl_node.payload_index);
                inline for (@typeInfo(P).@"struct".field_names) |name| {
                    const F = @FieldType(P, name);
                    if (F == Vir.Body) try walk(s, unit, @field(p, name), v, depth + 1);
                    if (F == Vir.List(Inst.Arm)) for (vir.list(Inst.Arm, @field(p, name))) |arm| try walk(s, unit, arm.body, v, depth + 1);
                }
            },
        }
    }
}

// ---- private ----

/// E0313 when procedural assignment target `lhs` names no declaration
/// (§6.8: nothing else lowers a digital process); E0482 when it is a
/// net: a blocking, nonblocking or procedural `assign` at the target, in
/// the old words for its kind (an intra-assignment delay too); any other
/// at the statement.
fn netWrite(s: *Sema, unit: *Unit, lhs: Inst.Ref, src: Inst.Ref, tag: Inst.Tag) Allocator.Error!void {
    const vir = unit.vir;
    if (lhs.toIndex()) |l| if (vir.instructions.items(.tag)[@backingInt(l)] == .str_ref)
        return s.fail(.E0313, unit.file, lhs, "`{s}`", .{vir.string(vir.instructions.items(.data)[@backingInt(l)].str_tok.start)});
    const d = discrete.base(vir, lhs) orelse return;
    if (vir.instructions.items(.tag)[@backingInt(d)] != .net) return;
    const name = vir.string(decl.nameOf(vir, d));
    const kind: []const u8 = switch (tag) {
        .store, .store_timed => "a blocking assignment (§8.5.3.3) updates a variable",
        .store_nb, .store_nb_timed => "a nonblocking assignment (§8.5.3.4) updates a variable",
        .proc_assign => "a procedural `assign` (§8.5.3.2) writes a variable",
        else => return s.fail(.E0482, unit.file, src, "`{s}` is a net, and a procedural assignment writes a variable", .{name}), // else: a deassign
    };
    try s.fail(.E0482, unit.file, lhs, "`{s}` is a net, and {s}", .{ name, kind });
}

/// §8.5.3.5 a switch drives the nets it joins: A.3.3's `inout_terminal`
/// (both of a pass switch) and `output_terminal` (a MOS/CMOS switch's
/// first) are `net_lvalue`s, so a variable there is E0483 (the old
/// `context.zig` `checkSwitchTerminals`).
fn switchVariables(s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
    const vir = unit.vir;
    const in = decl.payloadOf(vir, Inst.Instance, i);
    if (in.flags.kind != .gate) return;
    const conns = vir.list(Inst.Arg, in.conns);
    for (conns, 0..) |c, k| {
        const role = @import("connect.zig").terminal(vir.string(in.target), k, conns.len) orelse continue;
        if (!role.switch_ or role.dir == .input) continue;
        const value = vir.body(c.value);
        if (value.len == 0) continue;
        const t = value[value.len - 1].toRef();
        const d = discrete.base(vir, t) orelse continue;
        if (vir.instructions.items(.tag)[@backingInt(d)] == .variable)
            try s.fail(.E0483, unit.file, t, "`{s}` is a variable, on a terminal of `{s}`", .{ vir.string(decl.nameOf(vir, d)), vir.string(in.target) });
    }
}

/// Whether body `b` calls a system task §9.2 refuses in the digital
/// context (`analogOnly`, E0821).
fn refusedBody(s: *Sema, unit: *Unit, b: Vir.Body) Allocator.Error!bool {
    var hit = false;
    try walk(s, unit, b, AnalogOnlyCall{ .hit = &hit }, 0);
    return hit;
}

const AnalogOnlyCall = struct {
    hit: *bool,

    fn inst(c: AnalogOnlyCall, _: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        if (vir.instructions.items(.tag)[@backingInt(i)] != .call_sys) return;
        if (analogOnly(vir.string(decl.payloadOf(vir, Inst.SysCall, i).name))) c.hit.* = true;
    }
};

/// The first branch or port probe, or read of an `owners.free` variable,
/// in event expression `r` that no analog event function (`cross`,
/// `above`, `timer`, `absdelta`) encloses, or null.
fn probeOutside(s: *Sema, unit: *Unit, r: Inst.Ref, owners: *const Owners, depth: u32) Allocator.Error!?Inst.Ref {
    if (depth > depth_max) return null;
    const i = r.toIndex() orelse return null;
    const vir = unit.vir;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .call_sys => {
            const name = vir.string(decl.payloadOf(vir, Inst.SysCall, i).name);
            const event = for ([_][]const u8{ "cross", "above", "timer", "absdelta" }) |e| {
                if (std.mem.eql(u8, e, name)) break true;
            } else false;
            if (event) return null;
        },
        .call => if (try @import("access.zig").accessCall(s, unit, r) != null) return r,
        .port_branch => return r,
        .decl_ref => if (owners.free(vir, decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl))) return r,
        else => {}, // else: searched through its operands
    }
    var ops: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    try control.operands(s.arena, vir, i, &ops);
    var it = ops.keyIterator();
    while (it.next()) |o| if (try probeOutside(s, unit, o.toRef(), owners, depth + 1)) |p| return p;
    return null;
}

/// §9.2's digital column: the names whose "Supported in digital context"
/// cell is No (the old `isAnalogOnlySysFunc`).
fn analogOnly(name: []const u8) bool {
    const names = std.StaticStringMap(void).initComptime(.{
        .{"$debug"},          .{"$fdebug"},            .{"$fatal"},             .{"$warning"},
        .{"$error"},          .{"$info"},              .{"$simprobe"},          .{"$discontinuity"},
        .{"$limit"},          .{"$bound_step"},        .{"$vera_reject_step"},  .{"$param_given"},
        .{"$port_connected"}, .{"$analog_node_alias"}, .{"$analog_port_alias"},
    });
    return names.has(name);
}

/// §5.10.3.4 `absdelta(expr, delta [, time_tol [, expr_tol [, enable]]])`:
/// the two required slots, nothing past the enable, delta and both
/// tolerances non-negative and the enable integral where they fold (E0517).
/// An operand that reads a parameter of the root instance is not judged
/// here: the host's model card may replace its default, so only its run-time
/// value is the one §5.10.3.4 constrains.
fn absdelta(s: *Sema, unit: *Unit, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!void {
    const file = unit.file;
    for ([_][]const u8{ "expr", "delta" }, 0..) |slot, k| if (k >= args.len or args[k] == .none)
        return s.fail(.E0517, file, src, "`absdelta()` requires its {s} argument", .{slot});
    if (args.len > 5) return s.fail(.E0517, file, src, "`absdelta()` takes at most 5 arguments, got {d} (A.6.5)", .{args.len});
    if (args.len == 5 and args[4] == .none) return s.fail(.E0517, file, src, "`absdelta()` has a comma before its enable and no enable", .{});
    for ([_][]const u8{ "delta", "time_tol", "expr_tol" }, 1..) |slot, k| {
        if (k >= args.len or args[k] == .none) continue;
        if (try cardMoves(s, unit, args[k], 0)) continue;
        const c = (try decl.foldRef(s, unit, args[k])) orelse continue;
        if (c != .str and c.asReal() < 0) try s.failArg(.E0517, file, src, args, k, "`absdelta()` {s} shall be non-negative, got {d}", .{ slot, c.asReal() });
    }
    if (args.len == 5 and !try cardMoves(s, unit, args[4], 0)) if (try decl.foldRef(s, unit, args[4])) |c| {
        if (c != .str and c.asReal() != @round(c.asReal())) try s.failArg(.E0517, file, src, args, 4, "`absdelta()` enable shall evaluate to an integer, got {d}", .{c.asReal()});
    };
}

/// Whether expression `r` reads a parameter of a root instance, whose value
/// the host's model card may replace.
fn cardMoves(s: *Sema, unit: *Unit, r: Inst.Ref, depth: u32) Allocator.Error!bool {
    if (s.zcu.instances.items(.parent)[@backingInt(unit.instance)] != .none) return false;
    if (depth > depth_max) return false;
    const i = r.toIndex() orelse return false;
    const vir = unit.vir;
    if (vir.instructions.items(.tag)[@backingInt(i)] == .decl_ref) {
        const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
        return vir.instructions.items(.tag)[@backingInt(d)] == .param and @import("walk.zig").isOverridable(vir, d);
    }
    var ops: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    try control.operands(s.arena, vir, i, &ops);
    var it = ops.keyIterator();
    while (it.next()) |o| if (try cardMoves(s, unit, o.toRef(), depth + 1)) return true;
    return false;
}

/// §7.3.7 "Digital functions cannot be called from within the analog
/// context": each call of one in the expression `r` (E0436).
fn digitalCalls(s: *Sema, unit: *Unit, r: Inst.Ref, depth: u32) Allocator.Error!void {
    if (depth > depth_max) return;
    const i = r.toIndex() orelse return;
    const vir = unit.vir;
    if (vir.instructions.items(.tag)[@backingInt(i)] == .call) if (func.calleeOf(vir, i)) |f| {
        const name = vir.string(decl.payloadOf(vir, Inst.Function, f).name);
        if (!decl.payloadOf(vir, Inst.Function, f).flags.analog)
            try s.failRule(.{ .label_src = f.toRef(), .label = try func.declaredDigital(s, name) }, .E0436, unit.file, i.toRef(), "`{s}`, in the arguments of an analog event, which §7.3.5 puts in the continuous context", .{name});
    };
    var ops: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    try control.operands(s.arena, vir, i, &ops);
    var it = ops.keyIterator();
    while (it.next()) |o| try digitalCalls(s, unit, o.toRef(), depth + 1);
}
