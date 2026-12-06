//! Contributions (the old `accum.zig`, `contrib.zig`): a `<+` in, its
//! value added to its target's slots out. One row per target (access,
//! branch, ordered node pair; §5.6.1.3 accumulation), its resistive and
//! reactive (§5.6.1.2, a linear `ddt` term's argument) sums in slots, and
//! a flag slot set to 1 when a `<+` runs. A flow contribution is scaled by
//! `$mfactor` (§6.3.6). Access lowering is `access.zig`'s.
//! Cites: VAMS-2023 §1.3.4.1, §1.3.4.2, §5.4.3, §5.6, §5.6.1.2, §5.6.1.3,
//! §5.6.7.2, §6.3.6.
//!
//! Contents:
//! - `pub const Target = struct`
//! - `pub fn contribute(s: *Sema, b: *Block, x: Inst.Bin, src: Inst.Ref) Allocator.Error!void`
//! - `pub fn rowOf(s: *Sema, b: *const Block, t: Target, src: Inst.Ref) Allocator.Error!Device.Contribution.Index`
//! - `pub fn flowRead(s: *Sema) Allocator.Error!bool`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const Zcu = @import("../Zcu.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const hier = @import("hier.zig");
const reactive = @import("reactive.zig");
const access = @import("access.zig");
const indirect = @import("indirect.zig");
const mfactor = @import("mfactor.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Device = Air.Device;
const Node = Device.Node;
const Block = Sema.Block;
const Value = Sema.Value;
const Ref = Air.Inst.Ref;

/// What an access names: the quantity, the branch and its ordered pair,
/// and whether the source spelled the pair reversed.
pub const Target = struct {
    access: Device.Access,
    branch: Device.Branch.Index,
    hi: Node.Index,
    lo: Node.Index,
    neg: bool,
    /// §6.7.1 `u.branch(x, y)`: the instance whose unnamed branch it is
    /// (null: the reader's own).
    owner: ?*Sema.Unit = null,
};

/// §5.6 `lhs <+ rhs`.
pub fn contribute(s: *Sema, b: *Block, x: Inst.Bin, src: Inst.Ref) Allocator.Error!void {
    const vir = b.unit.vir;
    const file = b.unit.file;
    const lhs = x.lhs.toIndex() orelse return;
    // §5.5.1 a module name that hides the access function (E0501).
    if (vir.instructions.items(.tag)[@backingInt(lhs)] == .call) if (decl.payloadOf(vir, Inst.Call, lhs).callee.toIndex()) |callee| if (vir.instructions.items(.tag)[@backingInt(callee)] == .decl_ref) {
        const f = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(callee)].decl_tok.decl);
        const fname = vir.string(decl.nameOf(vir, f));
        if (try access.accessOf(s, b, fname)) |g| return s.failRule(.{ .help = if (g == .potential) "use the generic spelling, `potential(...)`" else "use the generic spelling, `flow(...)`" }, .E0501, file, src, "`{s}` is not an access function here: this module declares `{s}`, which hides it (§5.5.1)", .{ fname, fname });
    };
    // An access call (the generic spelling included), or `name(...)` for
    // a name no discipline binds, which `access.target` judges (E0501).
    const ac: access.AccessCall = (try access.accessCall(s, b.unit, x.lhs)) orelse blk: {
        if (vir.instructions.items(.tag)[@backingInt(lhs)] != .call) return s.fail(.E0408, file, src, "", .{});
        const c = decl.payloadOf(vir, Inst.Call, lhs);
        const callee = c.callee.toIndex() orelse return;
        if (vir.instructions.items(.tag)[@backingInt(callee)] != .str_ref) return s.fail(.E0408, file, src, "", .{});
        break :blk .{ .name = vir.string(vir.instructions.items(.data)[@backingInt(callee)].str_tok.start), .args = vir.list(Inst.Ref, c.args) };
    };
    const name = ac.name;
    if (b.restricted()) |ctx| return s.fail(.E0405, file, src, "not allowed in {s}", .{ctx});
    if (b.in_event) return s.fail(.E0406, file, src, "", .{});
    if (b.loop != null) return s.fail(.E0426, file, src, "", .{});
    // `vera_nodiff` would leave the branch with no Jacobian.
    if (b.nodiff) return s.fail(.E0526, file, src, "", .{});
    // §5.4.3 a port access is read-only: it measures what the world outside
    // the module drives in.
    for (ac.args) |a| if (access.isPortBranch(b.unit, a)) return s.failRule(.{ .help = "contribute to the branch instead: `I(p, gnd) <+ ...`" }, .E0407, file, src, "", .{});
    // The access call, not the `<+`: a report about it spans its name.
    const t = (try access.target(s, b, name, ac.args, x.lhs)) orelse {
        // The old side lowered the value too, so its accesses report as well
        // (`I(p) <+ V(p)` on a net with no discipline: both E0337).
        _ = try expr.lower(s, b, x.rhs);
        return;
    };
    if (try access.aliasChosen(s, b, t.hi, t.lo, x.lhs)) return;
    // §1.3.4.1/§1.3.4.2 no contribution to a signal-flow `input` port.
    for ([_]Node.Index{ t.hi, t.lo }) |n| if (@import("net.zig").inputPortOf(s, n)) |port|
        if (try @import("net.zig").isSignalFlow(s, s.device.nodes.items(.discipline)[@backingInt(n)]))
            return s.fail(.E0425, file, src, "`{s}` is an `input` port of discipline `{s}`", .{ port, s.zcu.intern_pool.stringToSlice(s.device.nodes.items(.discipline)[@backingInt(n)]) });
    // §5.6.7.2 "Once a value is indirectly assigned to a branch, it cannot
    // be contributed to using the branch contribution operator <+."
    if (indirect.on(s, t.hi, t.lo)) return s.failRule(.{ .note = "a branch is defined either by accumulated `<+` or by one indirect assignment, never both" }, .E0409, file, src, "`{s}({s},{s})`", .{ name, access.nodeName(s, t.hi), access.nodeName(s, t.lo) });
    // W0650's headline points at the access call that opened the row
    // (the old `mainTok(lhs)`): `x.lhs` is `I(p,n)`/`V(p,n)`'s own call.
    // A terminal through a hierarchical name: §5.6.8.1's new branch in the
    // writing module.
    const hier_name = t.owner != null or for (ac.args) |a| {
        if (a.toIndex()) |ai| if (vir.instructions.items(.tag)[@backingInt(ai)] == .field) break true;
    } else false;
    if (t.access == .potential and t.branch == .unnamed and t.owner == null)
        if (try @import("source_check.zig").add(s, b, t, hier_name, x.lhs)) return;
    // §5.6.5/§6.7.1 "the branch into a switch branch": the other access on
    // another instance's branch, through a hierarchical name.
    if (hier_name and t.branch != .unnamed) if (s.contrib_rows.get(.{ .access = if (t.access == .potential) .flow else .potential, .branch = t.branch, .hi = t.hi, .lo = t.lo })) |opp|
        if (s.device.contributions.items(.instance)[@backingInt(opp)] != decl.rowInstance(b.unit.instance)) {
            // The old label: the other instance's first `<+` to the branch.
            const at = s.inst_srcs.items[@backingInt(s.device.contributions.items(.resist)[@backingInt(opp)])];
            const here = at.file == file;
            return s.failRule(.{
                .label_src = if (here) at.src else .none,
                .label = if (!here) "" else if (t.access == .potential) "the other module instance contributes the flow here" else "the other module instance contributes the potential here",
            }, .E0439, file, x.lhs, "", .{});
        };
    const row = try rowOf(s, b, t, x.lhs);
    try discardOpposite(s, b, t);
    // §6.3.6 every flow contribution is already scaled by $mfactor, and
    // "Verilog-AMS does not provide a method to disable" it: an explicit
    // factor on the contributed value scales it twice (E0912).
    if (t.access == .flow) try checkMfactorDoubleScaling(s, b, x.rhs, src);
    var split: reactive.Split = .{};
    s.contrib_target = t;
    defer s.contrib_target = null;
    // `reactive.split` and the resist/react sum below mint instructions
    // with no `expr.lower` of their own (it is not a value expression: a
    // `<+` has no result), so without this they inherit whatever
    // `s.expr_src` an earlier statement left set -- usually `.none`, this
    // row's W0650 (research/airpasses.md T1) then finding no location for
    // its own resist/react sum. The statement's own ref is the old side's
    // answer too (`locate.inst`'s `.contrib` case: the access call's byte).
    const outer_src = s.expr_src;
    s.expr_src = src;
    defer s.expr_src = outer_src;
    try zeroTransitionZFilter(s, b, x.rhs);
    try reactive.split(s, b, x.rhs, false, &split);
    const finite = @import("finite.zig");
    const non_finite = if (split.resist) |v| try finite.check(s, b, v, x.lhs) else false;
    if (!non_finite) if (split.react) |q| {
        _ = try finite.check(s, b, q, x.lhs);
    };
    if (split.react != null) try s.react_written.put(s.arena, row, {});
    const slots = s.device.contributions.get(@backingInt(row));
    // §6.3.6 "All contributions to a branch flow quantity in the analog
    // block shall be multiplied by $mfactor".
    const m: Ref = if (t.access == .flow) try mfactor.mfactorRef(s, b, b.unit) else .fromIntern(.one_real);
    const share = try @import("vpi.zig").share(s, b, row);
    inline for (.{ "resist", "react" }) |half| if (@field(split, half)) |v1| {
        const v0 = try mfactor.scaled(s, b, v1, m, false);
        const v = if (t.neg) try expr.unOp(s, b, .fneg, v0) else v0;
        const slot = @field(slots, half);
        const old = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot) } });
        const sum = try expr.binOp(s, b, .fadd, old, v);
        _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot), .rhs = sum } } });
        if (comptime std.mem.eql(u8, half, "resist")) if (t.access == .flow and t.branch == .unnamed) try unitShare(s, b, row, (t.owner orelse b.unit).instance, old, v);
        if (share) |sh| try @import("vpi.zig").accumulate(s, b, @field(sh, half), v);
    };
    for (split.sites.items) |site| {
        const slot = try decl.addAlloc(s, .real_type);
        _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot), .rhs = try mfactor.scaled(s, b, site.charge, m, false) } } });
        try s.device.charge_sites.append(s.gpa, .{ .contrib = row, .sign = if (site.negate != t.neg) -1.0 else 1.0, .slot = slot, .lte = site.lte });
    }
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slots.wrote), .rhs = .fromIntern(.one_real) } } });
}

/// The contribution row of `t`, made on its first `<+` with its slots.
/// `src` is that first `<+`'s access call (or, for an operator row,
/// its operator call): on a new row only, W0650's headline points there.
pub fn rowOf(s: *Sema, b: *const Block, t: Target, src: Inst.Ref) Allocator.Error!Device.Contribution.Index {
    const key: Sema.ContribKey = .{ .access = t.access, .branch = t.branch, .hi = t.hi, .lo = t.lo };
    const gop = try s.contrib_rows.getOrPut(s.arena, key);
    if (gop.found_existing) return gop.value_ptr.*;
    const row: Device.Contribution.Index = @fromBackingInt(@intCast(s.device.contributions.len));
    const resist = try decl.addAlloc(s, .real_type);
    const react = try decl.addAlloc(s, .real_type);
    const wrote = try decl.addAlloc(s, .real_type);
    try s.device.contributions.append(s.gpa, .{
        .access = t.access,
        .kind = .direct,
        .branch = t.branch,
        .hi = t.hi,
        .lo = t.lo,
        .resist = resist,
        .react = react,
        .wrote = wrote,
        .instance = decl.rowInstance((t.owner orelse b.unit).instance),
        .flow = .none,
    });
    gop.value_ptr.* = row;
    try s.setSrc(resist, b.unit.file, src);
    return row;
}

/// Whether any module's source reads a flow access (`I(…)`, `flow(…)`,
/// `I(<p>)`, `I(u.branch(…))`) other than as a contribution's target: the
/// only reads a `unitShare` serves. Each distinct Vir is scanned once.
pub fn flowRead(s: *Sema) Allocator.Error!bool {
    var seen: std.AutoHashMapUnmanaged(Zcu.Decl, void) = .empty;
    for (s.units.items) |*u| {
        // Each instantiated module once (`Unit.module`'s body and every body
        // nested in it): a module no instance has reads nothing.
        if ((try seen.getOrPut(s.arena, s.zcu.instances.items(.module)[@backingInt(u.instance)])).found_existing) continue;
        var calls: std.ArrayList(Inst.Index) = .empty;
        var targets: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
        try @import("discrete_check.zig").walk(s, u, u.module.body, FlowReads{ .calls = &calls, .targets = &targets }, null, 0);
        for (calls.items) |i| {
            if (targets.contains(i)) continue;
            const ac = (try access.accessCall(s, u, i.toRef())) orelse continue;
            if (std.mem.eql(u8, ac.name, "flow")) return true;
            // A name two disciplines bind to both halves (`V`, `I` under
            // annex D's `current`): the half the net's own discipline gives it.
            if (s.access_both.contains(ac.name)) {
                if (potentialOn(s, u, ac)) continue;
                return true;
            }
            if ((s.access_kind.get(ac.name) orelse .potential) == .flow) return true;
        }
    }
    return false;
}

/// `flowRead`'s visitor: the calls of a module, and its contributions'
/// targets.
const FlowReads = struct {
    calls: *std.ArrayList(Inst.Index),
    targets: *std.AutoHashMapUnmanaged(Inst.Index, void),

    pub fn inst(v: FlowReads, s: *Sema, unit: *Sema.Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .call, .call_sys => try v.calls.append(s.arena, i),
            .contrib => if (decl.payloadOf(vir, Inst.Bin, i).lhs.toIndex()) |l| try v.targets.put(s.arena, l, {}),
            else => {}, // else: no access call
        }
    }
};

// ---- private ----

/// §5.4.1/§6.7.1 an instance's own share of an unnamed-branch flow row
/// several instances write (one row per node pair; the node equations
/// see the sum): `I(u.branch(x, y))` reads `u`'s share alone. Kept once
/// a second instance writes the row; the first writer's share is then
/// seeded with all the row held, which was its.
/// `before` is the row's sum ahead of this `<+` of `v`.
fn unitShare(s: *Sema, b: *Block, row: Device.Contribution.Index, instance: Zcu.Instance.Index, before: Ref, v: Ref) Allocator.Error!void {
    // A share nothing reads is a slot per instance the prover then walks:
    // 4097 instances made it 4 GiB (generate_loop_4097_instances).
    if (!s.flow_read) return;
    const first: Zcu.Instance.Index = @fromBackingInt(@backingInt(s.device.contributions.items(.instance)[@backingInt(row)]));
    if (!s.unit_sums.contains(.{ .row = row, .instance = first })) {
        if (first == instance) return; // the row is still its one writer's
        const own = try decl.addAlloc(s, .real_type);
        try s.unit_sums.put(s.arena, .{ .row = row, .instance = first }, own);
        _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(own), .rhs = before } } });
    }
    const gop = try s.unit_sums.getOrPut(s.arena, .{ .row = row, .instance = instance });
    if (!gop.found_existing) gop.value_ptr.* = try decl.addAlloc(s, .real_type);
    const old = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(gop.value_ptr.*) } });
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(gop.value_ptr.*), .rhs = try expr.binOp(s, b, .fadd, old, v) } } });
}

/// Whether access call `ac` in `u` names its first terminal's potential:
/// a scalar net whose discipline binds `ac.name` as its potential access.
fn potentialOn(s: *Sema, u: *const Sema.Unit, ac: access.AccessCall) bool {
    if (ac.args.len == 0) return false;
    const vir = u.vir;
    const i = ac.args[0].toIndex() orelse return false;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) return false;
    const bind = u.binds.get(decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl)) orelse return false;
    if (bind != .node or bind.node == .ground) return false;
    const disc = s.zcu.intern_pool.stringToSlice(s.device.nodes.items(.discipline)[@backingInt(bind.node)]);
    const pair = s.disc_access.get(disc) orelse return false;
    return std.mem.eql(u8, pair[0], ac.name);
}

/// §4.5.12 "a Z-filter with zero (0) transition time shall not be directly
/// assigned to a branch" (E0518; the contribution is still lowered).
fn zeroTransitionZFilter(s: *Sema, b: *Block, rhs: Inst.Ref) Allocator.Error!void {
    const vir = b.unit.vir;
    const i = rhs.toIndex() orelse return;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .call_sys) return;
    const c = decl.payloadOf(vir, Inst.SysCall, i);
    if (!std.mem.startsWith(u8, vir.string(c.name), "zi_")) return;
    const args = vir.list(Inst.Ref, c.args);
    if (args.len < 5 or args[4] == .none) return;
    const tau = (try decl.foldRef(s, b.unit, args[4])) orelse return;
    if (tau == .str or tau.asReal() != 0.0) return;
    try s.failRule(.{ .help = "read it into a variable first, then contribute the variable" }, .E0518, b.unit.file, rhs, "a Z-filter with zero (0) transition time shall not be directly assigned to a branch", .{});
}

/// §6.3.6 (C-P9's neighbour): "The first example, badres, misuses the
/// $mfactor such that the contributed current would be multiplied by
/// $mfactor twice ... The simulator will generate an error for this
/// module." `rhs` is E0912 when `$mfactor` is itself a factor of a `*` or
/// `/` on `rhs`'s product spine, reported at the statement `stmt`.
/// ponytail: only the `$mfactor` syscall spelling is read, not a §3.4.7
/// `aliasparam m = $mfactor;` name for it; add a `Zcu.hier_srcs`-style
/// lookup from a declaration to `s.sys_alias` if a fixture needs it.
fn checkMfactorDoubleScaling(s: *Sema, b: *Block, rhs: Inst.Ref, stmt: Inst.Ref) Allocator.Error!void {
    if (!scalesByMfactor(b.unit.vir, rhs)) return;
    try s.failRule(.{
        .note = "§6.3.6: every flow contribution is scaled by $mfactor automatically, and \"Verilog-AMS does not provide a method to disable\" it — so an explicit factor scales it twice",
        .help = "delete the `$mfactor` factor; read it in a guard if the equation needs to know the multiplicity",
    }, .E0912, b.unit.file, stmt, "this flow contribution multiplies by `$mfactor`", .{});
}

/// Whether the product spine of `r` (`*`, `/`, a sign) reads `$mfactor`
/// directly: scaling one addend of a sum does not scale the current
/// (`I(p) <+ V(p) + 0.0 * $mfactor;` is legal on purpose), so the walk
/// stops at `+`/`-`.
fn scalesByMfactor(vir: *const Vir, r: Inst.Ref) bool {
    const i = r.toIndex() orelse return false;
    return switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .mul, .div => blk: {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            break :blk isMfactorRead(vir, bin.lhs) or isMfactorRead(vir, bin.rhs) or scalesByMfactor(vir, bin.lhs) or scalesByMfactor(vir, bin.rhs);
        },
        .pos, .neg => scalesByMfactor(vir, vir.instructions.items(.data)[@backingInt(i)].un_node.operand),
        else => false, // else: not on the multiplicative spine
    };
}

/// A direct `$mfactor` syscall read.
fn isMfactorRead(vir: *const Vir, r: Inst.Ref) bool {
    const i = r.toIndex() orelse return false;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .call_sys) return false;
    const c = decl.payloadOf(vir, Inst.SysCall, i);
    return std.mem.eql(u8, vir.string(c.name), "$mfactor");
}

/// §5.6.1.3 "contributing [the other access] to a branch which already has
/// a value retained for [this one] results in [it] being discarded and the
/// branch being converted to a [this-access] source": when `t`'s branch
/// already holds a row for the opposite access, opened by this same
/// instance, every sum this `<+` would otherwise add to is stale, so its
/// resistive and reactive sums, its retention flag and every charge site it
/// fed are reset to 0 before this contribution accumulates into its own
/// row. A same-access `<+` (the common case) finds no opposite row and does
/// nothing.
fn discardOpposite(s: *Sema, b: *Block, t: Target) Allocator.Error!void {
    const opp: Device.Access = if (t.access == .potential) .flow else .potential;
    const key: Sema.ContribKey = .{ .access = opp, .branch = t.branch, .hi = t.hi, .lo = t.lo };
    const row = s.contrib_rows.get(key) orelse return;
    if (s.device.contributions.items(.instance)[@backingInt(row)] != decl.rowInstance(b.unit.instance)) return;
    const slots = s.device.contributions.get(@backingInt(row));
    for ([_]Air.Inst.Index{ slots.resist, slots.react, slots.wrote }) |slot|
        _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot), .rhs = .fromIntern(.zero_real) } } });
    for (s.device.charge_sites.items(.contrib), s.device.charge_sites.items(.slot)) |c, slot| {
        if (c != row) continue;
        _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot), .rhs = .fromIntern(.zero_real) } } });
    }
}
