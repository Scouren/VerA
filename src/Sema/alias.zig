//! §9.20 `$analog_node_alias` / `$analog_port_alias` (the old
//! `analog/hier_name.zig`'s `checkAliasCall`, `bindAlias`, `aliasVector`
//! and `resolveAliasNode`): one call in an `analog initial` block in; E0812
//! for the clause's six errors, else the net's name rebound to the node the
//! string resolves to and the integer 1, or 0 when it resolves to no valid
//! node. The binding is made while lowering, in source order, so "the last
//! evaluated call shall take precedence" and only reads lowered after the
//! call see it. The aliased net keeps its own `device.nodes` row. A call
//! under a static `if` arm (a parameter) is recorded instead, and every
//! potential probe of the net chooses at run time (`Sema.alias_runtime`).
//! Cites: VAMS-2023 §9.20, §3.11.1, §6.7.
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
const discipline = @import("discipline.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const SysFn = vams.SysFn;
const Block = Sema.Block;
const Unit = Sema.Unit;
const Value = Sema.Value;
const Node = Air.Device.Node;

/// §9.20 one alias call (`tag` is `$analog_node_alias` or
/// `$analog_port_alias`): E0812 and poison for the clause's errors, else
/// the integer 1 with the net rebound, or 0 with nothing bound.
pub fn lower(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    assert(tag == .@"$analog_node_alias" or tag == .@"$analog_port_alias");
    const unit = b.unit;
    const vir = unit.vir;
    const file = unit.file;
    // 1. "an error ... to be used outside the analog initial block".
    if (!b.analog_initial) return refuse(s, file, src, "`{t}` is used outside an analog initial block", .{tag});
    // 2. no conditional "unless the conditional expression ... consists of
    // terms which can not change during the course of a simulation".
    if (b.runtime != 0) return refuse(s, file, src, "`{t}` is used inside conditional statement whose condition can change during the simulation", .{tag});
    // 3. "either a scalar or vector continuous node declared in the module".
    const ref = if (args.len != 0) args[0] else .none;
    const ri = ref.toIndex() orelse return refuse(s, file, src, "`{t}` needs an analog_net_reference and a hierarchical_reference_string", .{tag});
    switch (vir.instructions.items(.tag)[@backingInt(ri)]) {
        .elem, .slice, .slice_up, .slice_down => return refuse(s, file, src, "a vector analog_net_reference must be the whole vector, not a bit select or part select", .{}),
        .decl_ref => {},
        else => return refuse(s, file, src, "the analog_net_reference of `{t}` is not a continuous node declared in this module", .{tag}), // else: §9.20 takes a node name
    }
    const first = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(ri)].decl_tok.decl);
    const bind = unit.binds.get(first) orelse return refuse(s, file, src, "the analog_net_reference of `{t}` is not a continuous node declared in this module", .{tag});
    // The net's declared rows: an earlier call may have rebound the name.
    var scalar: [1]Node.Index = undefined;
    const home: []const Node.Index = switch (bind) {
        .node => |n| if (n == .ground) &.{} else blk: {
            scalar[0] = try homeOf(s, unit, first, n);
            break :blk &scalar;
        },
        // ponytail: a vector aliased before reads its current rows here.
        .vector => |v| unit.vec_rows.items[v.first..][0..v.len],
        else => &.{}, // else: a variable, parameter or branch is no node
    };
    if (home.len == 0) return refuse(s, file, src, "the analog_net_reference of `{t}` is not a continuous node declared in this module", .{tag});
    // 4. "an error for the analog_net_reference to be a port".
    for (vir.body(unit.module.ports)) |p| if (decl.portDecl(vir, p) == first)
        return refuse(s, file, src, "§9.20 does not allow the analog_net_reference to be a port: `{s}`", .{vir.string(decl.nameOf(vir, first))});
    // 5. "a CONSTANT string value (string literal or string parameter)".
    const c = if (args.len > 1 and args[1] != .none) try decl.foldRef(s, unit, args[1]) else null;
    const path = if (c) |k| switch (k) {
        .str => |t| t,
        else => null, // else: an integer or real is no string
    } else null;
    if (path == null) return refuse(s, file, src, "the hierarchical_reference_string of `{t}` is not a constant string (a string literal or a string parameter)", .{tag});
    const target = path.?;
    // 6. the string may not name "a node that is used as an
    // analog_net_reference in ANOTHER" call: only a bare name can name one
    // of this module's nets (§6.7), and the same net twice is legal.
    const own = vir.string(decl.nameOf(vir, first));
    if (std.mem.findScalar(u8, target, '.') == null and !std.mem.eql(u8, target, own)) {
        var it = s.alias_home.keyIterator();
        while (it.next()) |k| if (k[0] == unit.instance and std.mem.eql(u8, vir.string(decl.nameOf(vir, k[1])), target))
            return refuse(s, file, src, "`\"{s}\"` is already the analog_net_reference of another $analog_node_alias/$analog_port_alias call", .{target});
    }
    try s.alias_home.put(s.arena, .{ unit.instance, first }, {});
    const hit = (try resolve(s, unit, target)) orelse return zero;
    // "The discipline of the analog_net_reference and the resolved
    // hierarchical node reference shall be compatible" (§3.11.1); ground is
    // a valid continuous node of any (the clause's `top.gnd`).
    if (hit.node != .ground) {
        const ip = &s.zcu.intern_pool;
        const want = ip.stringToSlice(s.device.nodes.items(.discipline)[@backingInt(hit.node)]);
        const have = ip.stringToSlice(s.device.nodes.items(.discipline)[@backingInt(home[0])]);
        if (want.len != 0 and !try s.zcu.continuousDiscipline(want)) return zero;
        if (want.len != 0 and have.len != 0 and !try discipline.compatible(s, have, want)) return zero;
    }
    // `$analog_port_alias`: "the resolved hierarchical node reference shall
    // be a port", of the device (the only port whose §5.4.3 flow exists).
    if (tag == .@"$analog_port_alias" and (!hit.direct or hit.node == .ground or @backingInt(hit.node) >= s.device.num_ports)) return zero;
    switch (bind) {
        .node => |now| if (b.conds.len != 0) {
            // A call under a parameter's `if` arm: every later potential
            // probe of the net chooses by the arms' conditions (access.zig
            // `probeOf`); the net reads its declared node otherwise.
            const gop = try s.alias_runtime.getOrPut(s.arena, home[0]);
            if (!gop.found_existing) gop.value_ptr.* = .{ .base = now };
            try gop.value_ptr.entries.append(s.arena, .{ .target = hit.node, .unit = unit, .conds = b.conds });
            try unit.binds.put(s.arena, first, .{ .node = home[0] });
        } else {
            // An unconditional call overrides every conditional one.
            _ = s.alias_runtime.remove(home[0]);
            try unit.binds.put(s.arena, first, .{ .node = hit.node });
        },
        // ponytail: a whole vector under a parameter's arm rebinds at the
        // last arm lowered; record it per element if a fixture needs it.
        // A whole vector: every element on the one node (the old `aliasVector`).
        .vector => |v| @memset(unit.vec_rows.items[v.first..][0..v.len], hit.node),
        else => unreachable, // else: `home` is empty for any other bind
    }
    return .{ .ref = .fromIntern(.one), .ty = .integer_type };
}

// ---- private ----

const zero: Value = .{ .ref = .fromIntern(.zero), .ty = .integer_type };

const Hit = struct { node: Node.Index, direct: bool };

fn refuse(s: *Sema, file: @import("../Zcu.zig").File.Index, src: Inst.Ref, comptime fmt: []const u8, args: anytype) Allocator.Error!Value {
    try s.fail(.E0812, file, src, fmt, args);
    return expr.poison;
}

/// The row scalar net `first` of `unit` was declared with: its flat name's
/// row (an alias rebinds `binds`, not `node_rows`), else `bound`.
fn homeOf(s: *Sema, unit: *const Unit, first: Inst.Index, bound: Node.Index) Allocator.Error!Node.Index {
    const name = try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, unit.vir.string(decl.nameOf(unit.vir, first)) });
    return s.node_rows.get(try s.zcu.intern_pool.getString(s.gpa, name)) orelse bound;
}

/// §6.7 the node a hierarchical_reference_string names, the local scope
/// first: a node's flat name (below this instance, then from the root),
/// the same after a leading `$root.` and the root module's name, then a
/// child instance's header port (`direct` false: flattening bound it to
/// its parent's net). Null for none, a whole vector's base name included.
fn resolve(s: *Sema, unit: *const Unit, path: []const u8) Allocator.Error!?Hit {
    if (try flat(s, unit, path)) |h| return h;
    var p = path;
    if (std.mem.startsWith(u8, p, "$root.")) p = p["$root.".len..];
    const zcu = s.zcu;
    const root = zcu.instances.items(.module)[0];
    const top = zcu.fileVir(root.file).string(zcu.declRow(root).name);
    if (p.len > top.len + 1 and p[top.len] == '.' and std.mem.startsWith(u8, p, top)) p = p[top.len + 1 ..];
    if (p.len == path.len) return null;
    return flat(s, unit, p);
}

fn flat(s: *Sema, unit: *const Unit, p: []const u8) Allocator.Error!?Hit {
    const ip = &s.zcu.intern_pool;
    if (s.node_rows.get(try ip.getString(s.gpa, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, p })))) |n| return .{ .node = n, .direct = true };
    if (s.node_rows.get(try ip.getString(s.gpa, p))) |n| return .{ .node = n, .direct = true };
    const dot = std.mem.findScalarLast(u8, p, '.') orelse return null;
    const head = p[0 .. dot + 1];
    const tail = p[dot + 1 ..];
    for (s.units.items) |*u| {
        if (!std.mem.eql(u8, u.prefix, head)) continue;
        for (u.vir.body(u.module.ports)) |port| {
            const d = decl.portDecl(u.vir, port) orelse continue;
            if (!std.mem.eql(u8, u.vir.string(decl.nameOf(u.vir, d)), tail)) continue;
            const bound = u.binds.get(d) orelse return null;
            return if (bound == .node) .{ .node = bound.node, .direct = false } else null;
        }
    }
    return null;
}
