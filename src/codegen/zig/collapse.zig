//! §5.6.5 collapsible zero-short switch branches (`src/codegen/device/codegen/
//! collapse.zig` and `plan/topology.zig`'s `collapsePairs`): a runtime-selected
//! potential contribution whose value is 0 V with 0 flux on every path and whose
//! retention flag is fixed at build time (a function of `Model` and
//! `Instance`-at-build only, never of `x` or time) collapses its internal node
//! and branch-flow unknown onto the far node at build time (`collapse`,
//! `collapse_full`), and splits its residual stamp in `switch_row.genCollapsed`
//! so the open arm stamps its flow directly into KCL without `I_b`.
//! Cites: VAMS-2023 §5.4.2, §5.6.1.3, §5.6.5.
//!
//! Contents:
//! - `pub const Pair = struct { contrib, victim, target, flow_u }`
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn isCollapsible(dg: *const DeclGen, contrib: u32) bool`
//! - `pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const InternPool = @import("intern_pool");
const SysFn = @import("vams").SysFn;
const DeclGen = @import("DeclGen.zig");
const Ident = @import("Ident.zig");
const stamps = @import("stamps.zig");
const status = @import("status.zig");
const Device = Air.Device;
const Ref = Air.Inst.Ref;

/// One collapsible §5.6.5 switch branch: when `contrib`'s retention flag is
/// nonzero at build time, the host aliases unknown `victim` and branch-flow
/// unknown `flow_u` onto `target`. Indices are `U`-enum ordinals.
pub const Pair = struct {
    contrib: u32,
    victim: u32,
    target: u32,
    flow_u: u32,
};

comptime {
    assert(@sizeOf(Pair) == 16);
}

const none: u32 = std.math.maxInt(u32);
/// Recursion cap for `isZeroRef` (an accumulation tree over constant zeros).
const zero_depth_max: u32 = 16;

const WalkCtx = struct { in_loop: bool, cond_free: bool };

const FreeWalk = struct {
    air: Air,
    free: []bool,
    changed: bool,

    fn refFree(w: *const FreeWalk, ref: Ref) bool {
        const i = ref.toIndex() orelse return true;
        return w.free[@backingInt(i)];
    }

    fn drop(w: *FreeWalk, i: usize) void {
        if (w.free[i]) {
            w.free[i] = false;
            w.changed = true;
        }
    }

    // tidy: allow-fn(recursion) bounded by Air.nesting_max (asserted at entry)
    fn walk(w: *FreeWalk, insts: []const Air.Inst.Index, ctx: WalkCtx, depth: u32) void {
        assert(depth <= Air.nesting_max);
        const air = w.air;
        const tags = air.instructions.items(.tag);
        const datas = air.instructions.items(.data);
        for (insts) |inst| {
            const i = @backingInt(inst);
            const tag = tags[i];
            const data = datas[i];
            switch (tag) {
                .probe, .path_prev, .path_acc, .anew, .fload, .iload, .store => w.drop(i),
                .arg, .alloc, .repeat, .ret => {},
                .load => if (!w.refFree(data.un_op)) w.drop(i),
                // An element read: free when its index and every element are.
                .eload => {
                    const x = air.extraData(Air.Elem, data.pl_op.payload).data;
                    if (!w.refFree(data.pl_op.operand) or std.mem.findScalar(bool, w.free[@backingInt(x.base)..][0..Air.arraySlots(x.count)], false) != null) w.drop(i);
                },
                // An element write may write any element.
                .eassign => {
                    const x = air.extraData(Air.ElemAssign, data.pl_op.payload).data;
                    if (ctx.in_loop or !ctx.cond_free or !w.refFree(x.value) or !w.refFree(data.pl_op.operand)) {
                        for (0..Air.arraySlots(x.count)) |e| w.drop(@backingInt(x.base) + @as(u32, @intCast(e)));
                    }
                },
                .assign => {
                    const slot = @backingInt(data.bin_op.lhs.toIndex().?);
                    if (ctx.in_loop or !ctx.cond_free or !w.refFree(data.bin_op.rhs)) w.drop(slot);
                },
                .br => if (data.br.operand != .none) {
                    const blk = @backingInt(data.br.block_inst);
                    if (ctx.in_loop or !ctx.cond_free or !w.refFree(data.br.operand)) w.drop(blk);
                },
                .block => {
                    const x = air.extraData(Air.Block, data.ty_pl.payload);
                    w.walk(air.body(x.end, x.data.body_len), ctx, depth + 1);
                },
                .loop => {
                    w.drop(i);
                    const x = air.extraData(Air.Block, data.ty_pl.payload);
                    const loop_ctx: WalkCtx = .{ .in_loop = true, .cond_free = false };
                    w.walk(air.body(x.end, x.data.body_len), loop_ctx, depth + 1);
                },
                .cond_br => {
                    const x = air.extraData(Air.CondBr, data.pl_op.payload);
                    const cf = ctx.cond_free and !ctx.in_loop and w.refFree(data.pl_op.operand);
                    const sub: WalkCtx = .{ .in_loop = ctx.in_loop, .cond_free = cf };
                    const then_b = air.body(x.end, x.data.then_body_len);
                    const else_b = air.body(x.end + x.data.then_body_len, x.data.else_body_len);
                    w.walk(then_b, sub, depth + 1);
                    w.walk(else_b, sub, depth + 1);
                },
                .select => {
                    const bin = air.extraData(Air.Bin, data.pl_op.payload).data;
                    const ok = w.refFree(data.pl_op.operand) and
                        w.refFree(bin.lhs) and
                        w.refFree(bin.rhs);
                    if (!ok) w.drop(i);
                },
                .call => if (!callFree(air, data, w.free)) w.drop(i),
                else => switch (Air.tag_info.getPtrConst(tag).class) { // else: every other Air instruction takes the general case
                    .un_op => if (!w.refFree(data.un_op)) w.drop(i),
                    .bin_op => if (!w.refFree(data.bin_op.lhs) or !w.refFree(data.bin_op.rhs)) {
                        w.drop(i);
                    },
                    else => w.drop(i),
                },
            }
        }
    }
};

/// Fills `dg.collapse_pairs`: every §5.6.5 collapsible 0 V switch branch.
/// Must run after `stamps.unknowns` and `state.plan` (reads `dg.branch_u`,
/// `dg.u_names`, `dg.held_field`) and before `stamps.plan`.
pub fn plan(dg: *DeclGen) DeclGen.Error!void {
    const d = dg.device;
    assert(dg.branch_u.len == d.contributions.len);
    assert(dg.held_field.len == dg.air.instructions.len);
    // `collapse` returns `[n_u]?u8`, so devices past 255 unknowns skip it.
    if (dg.u_names.len > std.math.maxInt(u8) or d.contributions.len == 0) {
        dg.collapse_pairs = &.{};
        return;
    }

    var free: ?[]bool = null;
    var out: std.ArrayList(Pair) = try .initCapacity(dg.arena, d.contributions.len);
    const np = d.num_ports;
    const gnd = @backingInt(Device.Node.Index.ground);

    for (0..d.contributions.len) |ci| {
        const k: u32 = @intCast(ci);
        const c = d.contributions.get(ci);
        if (c.kind != .direct or c.access != .potential) continue;
        if (try stamps.retention(dg, c.wrote) != .runtime) continue;
        const fu = dg.branch_u[ci];
        if (fu == none) continue;
        if (!zeroSlot(dg.air.*, dg.ip, c.resist)) continue;
        if (!zeroSlot(dg.air.*, dg.ip, c.react)) continue;
        if (unknownProbed(dg.air.*, fu)) continue;
        const hi = @backingInt(c.hi);
        const lo = @backingInt(c.lo);
        const hi_free = hi != gnd and hi >= np;
        const lo_free = lo != gnd and lo >= np;
        if (!hi_free and !lo_free) continue;
        const victim: u32 = if (hi_free and lo_free) @max(hi, lo) else if (hi_free) hi else lo;
        const target: u32 = if (hi_free and lo_free) @min(hi, lo) else if (hi_free) lo else hi;
        if (target == gnd or target >= victim or target >= fu) continue;
        if (free == null) free = try buildFreeMap(dg);
        if (!free.?[@backingInt(c.wrote)]) continue;
        assert(target < victim);
        assert(target < fu);
        assert(victim >= np);
        out.appendAssumeCapacity(.{
            .contrib = k,
            .victim = victim,
            .target = target,
            .flow_u = fu,
        });
    }
    assert(out.items.len <= d.contributions.len);
    dg.collapse_pairs = out.items;
}

/// Whether potential contribution `contrib` is in `dg.collapse_pairs`.
pub fn isCollapsible(dg: *const DeclGen, contrib: u32) bool {
    for (dg.collapse_pairs) |p| if (p.contrib == contrib) return true;
    return false;
}

/// Emits `collapse`, `zCollapseRoot`, `zCollapseUnion` and `collapse_full`
/// when `dg.collapse_pairs` is non-empty.
pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    const pairs = dg.collapse_pairs;
    if (pairs.len == 0) return;
    assert(dg.u_names.len <= std.math.maxInt(u8));
    const mutable = dg.table_len.len != 0 or status.hasStatus(dg);
    try dg.print(w,
        \\
        \\/// §5.6.5 zero-parasitic node collapse: evaluates the build-time
        \\/// retention flags at x = 0 and resolves chains by min-index union-find.
        \\pub fn collapse(comptime S: type, model: *const Model, inst: *const Instance) [n_u]?u8 {{
        \\    const x: [n_u]S.V = std.mem.zeroes([n_u]S.V);
        \\{s}    const m = run(S, &x, D.zProbe(S, &x), model, {s}, .{{}});
        \\    var parent: [n_u]u8 = undefined;
        \\    for (&parent, 0..) |*p, i| p.* = @intCast(i);
        \\
    , .{
        if (mutable) "    var pin = inst.*;\n" else "",
        if (mutable) "&pin" else "inst",
    });
    for (pairs) |p| {
        assert(p.victim < dg.u_names.len);
        assert(p.target < dg.u_names.len);
        const fmt = "    if (m.w{d}.val() != 0.0) zCollapseUnion(&parent, " ++
            "@intFromEnum(U.{f}), @intFromEnum(U.{f}));\n";
        try dg.print(w, fmt, .{
            p.contrib,
            Ident{ .name = dg.u_names[p.victim] },
            Ident{ .name = dg.u_names[p.target] },
        });
    }
    try genAliases(dg, w, pairs);
    try dg.print(w,
        \\    return out;
        \\}}
        \\
        \\fn zCollapseRoot(parent: *const [n_u]u8, start: u8) u8 {{
        \\    var u = start;
        \\    var steps: usize = 0;
        \\    while (parent[u] != u) : (steps += 1) {{
        \\        std.debug.assert(steps < n_u);
        \\        u = parent[u];
        \\    }}
        \\    return u;
        \\}}
        \\
        \\fn zCollapseUnion(parent: *[n_u]u8, a: u8, b: u8) void {{
        \\    const ra = zCollapseRoot(parent, a);
        \\    const rb = zCollapseRoot(parent, b);
        \\    if (ra == rb) return;
        \\    if (ra < rb) parent[rb] = ra else parent[ra] = rb;
        \\}}
        \\
        \\/// §5.6.5 maximal collapse (every retention flag set), comptime.
        \\pub const collapse_full: [n_u]?u8 = blk: {{
        \\    var parent: [n_u]u8 = undefined;
        \\    for (&parent, 0..) |*p, i| p.* = @intCast(i);
        \\
    , .{});
    for (pairs) |p| {
        try dg.print(
            w,
            "    zCollapseUnion(&parent, @intFromEnum(U.{f}), @intFromEnum(U.{f}));\n",
            .{ Ident{ .name = dg.u_names[p.victim] }, Ident{ .name = dg.u_names[p.target] } },
        );
    }
    try genAliases(dg, w, pairs);
    try dg.print(w, "    break :blk out;\n}};\n", .{});
}

// ---- private ----

/// Emits the union-find alias map shared by `collapse` and `collapse_full`:
/// each collapsed node maps to its root, and each collapsible branch's flow
/// unknown maps to its target's root unconditionally.
fn genAliases(dg: *DeclGen, w: *std.Io.Writer, pairs: []const Pair) DeclGen.Error!void {
    assert(pairs.len != 0);
    try dg.print(w,
        \\    var out: [n_u]?u8 = @splat(null);
        \\    for (0..n_u) |u| {{
        \\        const r = zCollapseRoot(&parent, @intCast(u));
        \\        if (r != u) out[u] = r;
        \\    }}
        \\
    , .{});
    for (pairs) |p| {
        assert(p.flow_u < dg.u_names.len);
        assert(p.target < dg.u_names.len);
        try dg.print(
            w,
            "    out[@intFromEnum(U.{f})] = zCollapseRoot(&parent, @intFromEnum(U.{f}));\n",
            .{ Ident{ .name = dg.u_names[p.flow_u] }, Ident{ .name = dg.u_names[p.target] } },
        );
    }
}

/// Whether unknown `u` is read by any `.probe` instruction in `air`.
fn unknownProbed(air: Air, u: u32) bool {
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    assert(tags.len == datas.len);
    for (tags, datas) |tag, data| {
        if (tag == .probe and data.ty_index.index == u) return true;
    }
    return false;
}

/// Whether `slot` holds 0.0 on every path: every `.assign` targeting `slot`
/// writes an expression identically 0.0 (treating self-loads of `slot` as 0).
fn zeroSlot(air: Air, ip: *const InternPool, slot: Air.Inst.Index) bool {
    assert(@backingInt(slot) < air.instructions.len);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (tags, datas) |tag, data| {
        if (tag == .eassign) {
            const x = air.extraData(Air.ElemAssign, data.pl_op.payload).data;
            const in = @backingInt(slot) >= @backingInt(x.base) and @backingInt(slot) < @backingInt(x.base) + Air.arraySlots(x.count);
            if (in and !isZeroRef(air, ip, slot, x.value, 0)) return false;
            continue;
        }
        if (tag != .assign) continue;
        if (data.bin_op.lhs.toIndex() != slot) continue;
        if (!isZeroRef(air, ip, slot, data.bin_op.rhs, 0)) return false;
    }
    return true;
}

// tidy: allow-fn(recursion) bounded by zero_depth_max = 16
fn isZeroRef(
    air: Air,
    ip: *const InternPool,
    slot: Air.Inst.Index,
    ref: Ref,
    depth: u32,
) bool {
    assert(depth <= zero_depth_max + 1);
    if (depth > zero_depth_max) return false;
    if (ref.toInterned()) |idx| {
        return switch (ip.indexToKey(idx)) {
            .float => |x| x == 0.0,
            .int => |n| n.storage == .small and n.storage.small == 0,
            else => false,
        };
    }
    const i = ref.toIndex() orelse return false;
    const tag = air.instructions.items(.tag)[@backingInt(i)];
    const data = air.instructions.items(.data)[@backingInt(i)];
    return switch (tag) {
        .load => data.un_op.toIndex() == slot,
        .fadd, .fsub => isZeroRef(air, ip, slot, data.bin_op.lhs, depth + 1) and
            isZeroRef(air, ip, slot, data.bin_op.rhs, depth + 1),
        .fneg, .opt_barrier, .dstop => isZeroRef(air, ip, slot, data.un_op, depth + 1),
        .select => blk: {
            const bin = air.extraData(Air.Bin, data.pl_op.payload).data;
            break :blk isZeroRef(air, ip, slot, bin.lhs, depth + 1) and
                isZeroRef(air, ip, slot, bin.rhs, depth + 1);
        },
        else => false, // else: no other Air instruction has what `isZeroRef` looks for
    };
}

/// Optimistic monotone fixpoint: `free[i]` is true iff instruction `i` (or
/// slot `i`) depends only on constants, model parameters, and the build-time
/// environment (`$param_given`, `$temperature`, `$vt`, `$mfactor`), never on
/// probes `x`, time, held state, loops or arrays (matching old `buildFree`).
fn buildFreeMap(dg: *const DeclGen) DeclGen.Error![]bool {
    const air = dg.air.*;
    const n = air.instructions.len;
    assert(n == dg.held_field.len);
    const free = try dg.arena.alloc(bool, n);
    @memset(free, true);
    for (dg.held_field, 0..) |h, i| if (h != null) {
        free[i] = false;
    };
    var w: FreeWalk = .{ .air = air, .free = free, .changed = false };
    // Each pass only turns `free` bits off, so the fixpoint settles in <= n + 1 passes.
    for (0..n + 1) |_| {
        w.changed = false;
        w.walk(air.mainBody(), .{ .in_loop = false, .cond_free = true }, 0);
        if (!w.changed) break;
    } else unreachable;
    return free;
}

/// Allowlist of build-time-constant callees (matching old `plan/topology.zig`
/// `constFree`): `$param_given`, `$temperature`, `$vt`, `$mfactor`.
fn callFree(air: Air, data: Air.Inst.Data, free: []const bool) bool {
    const x = air.extraData(Air.Call, data.ty_pl.payload);
    const max_tag = std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type);
    if (x.data.callee > max_tag) return false;
    switch (@as(SysFn.Tag, @fromBackingInt(@intCast(x.data.callee)))) {
        .@"$param_given", .@"$temperature", .@"$vt", .@"$mfactor" => {},
        else => return false,
    }
    for (air.extra[x.end..][0..x.data.args_len]) |w| {
        const r: Ref = @fromBackingInt(w);
        const i = r.toIndex() orelse continue;
        if (!free[@backingInt(i)]) return false;
    }
    return true;
}
