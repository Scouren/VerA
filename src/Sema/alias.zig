//! §9.20 `$analog_node_alias(net, "path")` / `$analog_port_alias`: the
//! call is resolved while lowering (the old `hier_name.zig`
//! `checkAliasCall`/`bindAlias`): a valid target rebinds the net's name to
//! the target's node for every later read and the call is the integer 1;
//! a string that names no valid continuous node leaves the net its own
//! node and the call is 0. The clause's errors are E0812.
//! Cites: VAMS-2023 §9.20, §6.7, §3.11.1.
//!
//! Contents:
//! - `pub fn lower(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const SysFn = vams.SysFn;
const Node = Air.Device.Node;
const Block = Sema.Block;
const Value = Sema.Value;
const Unit = Sema.Unit;

/// §9.20 one alias call: E0812 for the clause's errors, else the net
/// rebound and the constant 1, or the constant 0.
pub fn lower(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    assert(tag == .@"$analog_node_alias" or tag == .@"$analog_port_alias");
    const unit = b.unit;
    const vir = unit.vir;
    const file = unit.file;
    const t = @tagName(tag);
    // "It shall be an error ... to be used outside the analog initial block."
    if (!b.analog_initial) return refuse(s, file, src, "`{s}` is used outside an analog initial block", .{t});
    // "... nor inside conditional statements unless the conditional
    // expression ... can not change during the course of a simulation."
    if (b.runtime != 0) return refuse(s, file, src, "`{s}` is used inside conditional statement whose condition can change during the simulation", .{t});
    const ref = if (args.len != 0) args[0] else .none;
    if (ref == .none) return refuse(s, file, src, "`{s}` needs an analog_net_reference and a hierarchical_reference_string", .{t});
    const ri = ref.toIndex() orelse return refuse(s, file, src, "the analog_net_reference of `{s}` is not a continuous node declared in this module", .{t});
    switch (vir.instructions.items(.tag)[@backingInt(ri)]) {
        .elem, .slice, .slice_up, .slice_down => return refuse(s, file, src, "a vector analog_net_reference must be the whole vector, not a bit select or part select", .{}),
        .decl_ref => {},
        else => return refuse(s, file, src, "the analog_net_reference of `{s}` is not a continuous node declared in this module", .{t}),
    }
    const first = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(ri)].decl_tok.decl);
    const ref_name = vir.string(decl.nameOf(vir, first));
    // The declared rows: an earlier call may have rebound the name.
    const home = s.alias_home.get(.{ unit.instance, first });
    const bind = home orelse unit.binds.get(first) orelse return refuse(s, file, src, "the analog_net_reference of `{s}` is not a continuous node declared in this module", .{t});
    var one: [1]Node.Index = undefined;
    const rows: []const Node.Index = switch (bind) {
        .node => |n| blk: {
            one[0] = n;
            break :blk &one;
        },
        .vector => |v| unit.vec_rows.items[v.first..][0..v.len],
        else => return refuse(s, file, src, "the analog_net_reference of `{s}` is not a continuous node declared in this module", .{t}),
    };
    // "It shall be an error for the analog_net_reference to be a port".
    for (rows) |n| {
        if (n == .ground) return refuse(s, file, src, "the analog_net_reference of `{s}` is not a continuous node declared in this module", .{t});
        if (@backingInt(n) < s.device.num_ports) return refuse(s, file, src, "§9.20 does not allow the analog_net_reference to be a port: `{s}`", .{ref_name});
    }
    const c = if (args.len > 1 and args[1] != .none) try decl.foldRef(s, unit, args[1]) else null;
    const target = if (c) |k| switch (k) {
        .str => |str| str,
        else => null,
    } else null;
    const path = target orelse return refuse(s, file, src, "the hierarchical_reference_string of `{s}` is not a constant string (a string literal or a string parameter)", .{t});
    // "... to reference a node that is used as an analog_net_reference in
    // another ... call": a bare name resolves locally.
    if (std.mem.findScalar(u8, path, '.') == null and !std.mem.eql(u8, path, ref_name)) {
        if (declNamed(unit, path)) |d| if (s.alias_home.contains(.{ unit.instance, d }))
            return refuse(s, file, src, "`\"{s}\"` is already the analog_net_reference of another $analog_node_alias/$analog_port_alias call", .{path});
    }
    // A valid call names its reference whether or not the string resolves.
    if (home == null) try s.alias_home.put(s.arena, .{ unit.instance, first }, bind);
    const hit = (try resolve(s, unit, path)) orelse return zero;
    if (hit.node != .ground) {
        const nodes = s.device.nodes.items(.discipline);
        const ip = &s.zcu.intern_pool;
        const target_disc = ip.stringToSlice(nodes[@backingInt(hit.node)]);
        if (try @import("discipline.zig").conflict(s, ip.stringToSlice(nodes[@backingInt(rows[0])]), target_disc) != null) return zero;
        if (try @import("discipline.zig").domainOf(s, target_disc) == .discrete) return zero;
    }
    // "the resolved hierarchical node reference shall be a port".
    if (tag == .@"$analog_port_alias" and (!hit.direct or hit.node == .ground or @backingInt(hit.node) >= s.device.num_ports)) return zero;
    // Under a parameter condition (`b.conds`, static: `runtime` is 0) a
    // card may choose another arm: the net keeps its node and each probe
    // of it selects (access.zig `probeOf`).
    // ponytail: a scalar net; a vector under a condition binds at the last
    // arm lowered, as a `case` arm does (no `conds`).
    if (b.conds.len != 0 and bind == .node) {
        const g = try s.alias_runtime.getOrPut(s.arena, rows[0]);
        if (!g.found_existing) g.value_ptr.* = .empty;
        try g.value_ptr.append(s.arena, .{ .target = hit.node, .instance = unit.instance, .conds = b.conds });
        return .{ .ref = .fromIntern(.one), .ty = .integer };
    }
    if (bind == .node) _ = s.alias_runtime.remove(rows[0]);
    switch (bind) {
        .node => try unit.binds.put(s.arena, first, .{ .node = hit.node }),
        // A whole vector: every element aliases the one node (`aliasVector`).
        .vector => |v| {
            const fresh = try s.arena.alloc(Node.Index, v.len);
            @memset(fresh, hit.node);
            const at: u32 = @intCast(unit.vec_rows.items.len);
            try unit.vec_rows.appendSlice(s.arena, fresh);
            try unit.binds.put(s.arena, first, .{ .vector = .{ .first = at, .len = v.len, .msb = v.msb, .lsb = v.lsb } });
        },
        else => unreachable, // `rows` admitted only these two
    }
    return .{ .ref = .fromIntern(.one), .ty = .integer };
}

// ---- private ----

const zero: Value = .{ .ref = .fromIntern(.zero), .ty = .integer };

fn refuse(s: *Sema, file: @import("../Zcu.zig").File.Index, src: Inst.Ref, comptime fmt: []const u8, args: anytype) Allocator.Error!Value {
    try s.fail(.E0812, file, src, fmt, args);
    return expr.poison;
}

/// The declaration (first instruction) of `unit`'s module named `name`.
fn declNamed(unit: *const Unit, name: []const u8) ?Inst.Index {
    const vir = unit.vir;
    for (vir.body(unit.module.body)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .net, .io => if (std.mem.eql(u8, vir.string(decl.nameOf(vir, i)), name)) return decl.canonical(vir, i),
        else => {}, // else: no net
    };
    return null;
}

const Hit = struct { node: Node.Index, direct: bool };

/// §6.7 `path` against the elaborated design (the old `resolveAliasNode`):
/// a node's flat name, local scope first, then without a leading `$root.`
/// and the root module's name; then a child's port, bound to its parent's
/// node (`direct` false).
fn resolve(s: *Sema, unit: *const Unit, path: []const u8) Allocator.Error!?Hit {
    if (try flat(s, unit, path)) |h| return h;
    var p = path;
    if (std.mem.startsWith(u8, p, "$root.")) p = p["$root.".len..];
    const root = &s.units.items[0];
    const mn = root.vir.string(root.module.name);
    if (p.len > mn.len + 1 and p[mn.len] == '.' and std.mem.startsWith(u8, p, mn)) p = p[mn.len + 1 ..];
    if (p.len == path.len) return null;
    return flat(s, unit, p);
}

fn flat(s: *Sema, unit: *const Unit, p: []const u8) Allocator.Error!?Hit {
    const ip = &s.zcu.intern_pool;
    if (unit.prefix.len != 0) if (s.node_rows.get(try ip.getString(s.gpa, try std.mem.concat(s.arena, u8, &.{ unit.prefix, p })))) |n| return .{ .node = n, .direct = true };
    if (s.node_rows.get(try ip.getString(s.gpa, p))) |n| return .{ .node = n, .direct = true };
    // A child's port: the node its parent connects.
    const dot = std.mem.findScalarLast(u8, p, '.') orelse return null;
    const head = p[0 .. dot + 1];
    const tail = p[dot + 1 ..];
    for (s.units.items) |*u| {
        if (!std.mem.eql(u8, u.prefix, head)) continue;
        for (u.vir.body(u.module.ports)) |port| {
            const d = decl.portDecl(u.vir, port) orelse continue;
            if (!std.mem.eql(u8, u.vir.string(decl.nameOf(u.vir, d)), tail)) continue;
            if (u.binds.get(d)) |bind| if (bind == .node) return .{ .node = bind.node, .direct = false };
            return null;
        }
    }
    return null;
}
