//! §3.12 branch declarations: one instance's `branch (a, b) br;` items in,
//! a `device.branches` row each (named by the instance path) and the
//! branch's bind out; a §3.12.1 port branch (`branch (<p>) br;`) binds
//! the port instead.
//! Cites: VAMS-2023 §3.12, §3.12.1.
//!
//! Contents:
//! - `pub fn declare(s: *Sema, unit: *Unit) Allocator.Error!void`

const std = @import("std");
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const net = @import("net.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Device = Air.Device;
const Node = Device.Node;
const Unit = Sema.Unit;

/// §3.12 the instance's named branches, in declaration order: a scalar
/// branch one row; a vector branch (a vector terminal, or a part of one)
/// and a branch array (`pair[0:1]`) one row per element, bound
/// `.branches`; a §3.12.1 port branch binds its port.
pub fn declare(s: *Sema, unit: *Unit) Allocator.Error!void {
    const vir = unit.vir;
    for (vir.body(unit.module.body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .branch) continue;
        const br = decl.payloadOf(vir, Inst.Branch, i);
        const name = vir.string(br.name);
        if (try portBranch(s, unit, i, br)) |p| {
            try unit.binds.put(s.arena, decl.canonical(vir, i), .{ .port = p });
            continue;
        }
        var his: std.ArrayList(Node.Index) = .empty;
        var los: std.ArrayList(Node.Index) = .empty;
        const hi_vec = (try terminalNodes(s, unit, br.hi, &his, i)) orelse continue;
        const lo_vec = if (br.lo.len == 0) blk: {
            try los.append(s.arena, .ground);
            break :blk false;
        } else (try terminalNodes(s, unit, br.lo, &los, i)) orelse continue;
        if (hi_vec and lo_vec and his.items.len != los.items.len) {
            try s.fail(.E0353, unit.file, i.toRef(), "`{s}` joins a size-{d} vector to a size-{d} one", .{ name, his.items.len, los.items.len });
            continue;
        }
        // A branch array repeats one pair; a vector branch pairs its
        // terminals element by element, a scalar one fanning out.
        const range = try arrayRange(s, unit, br.range);
        const count: u64 = if (range) |r| @abs(r[0] - r[1]) + 1 else @max(his.items.len, los.items.len);
        if (range == null and !hi_vec and !lo_vec) {
            try unit.binds.put(s.arena, decl.canonical(vir, i), .{ .branch = try addRow(s, unit, name, his.items[0], los.items[0]) });
            continue;
        }
        const first: u32 = @intCast(s.device.branches.len + 1);
        for (0..@intCast(count)) |k| {
            const hi = his.items[if (his.items.len == 1 or range != null) 0 else k];
            const lo = los.items[if (los.items.len == 1 or range != null) 0 else k];
            const label: i64 = if (range) |r| (if (r[0] <= r[1]) r[0] + @as(i64, @intCast(k)) else r[0] - @as(i64, @intCast(k))) else @intCast(k);
            _ = try addRow(s, unit, try std.fmt.allocPrint(s.arena, "{s}[{d}]", .{ name, label }), hi, lo);
        }
        const msb: i64 = if (range) |r| r[0] else 0;
        const lsb: i64 = if (range) |r| r[1] else @as(i64, @intCast(count)) - 1;
        try unit.binds.put(s.arena, decl.canonical(vir, i), .{ .branches = .{ .first = first, .len = @intCast(count), .msb = msb, .lsb = lsb } });
    }
}

// ---- private ----

/// Appends one `device.branches` row named `<prefix><name>`; its index.
fn addRow(s: *Sema, unit: *const Unit, name: []const u8, hi: Node.Index, lo: Node.Index) Allocator.Error!Device.Branch.Index {
    try s.device.branches.append(s.gpa, .{
        .name = try s.zcu.intern_pool.getString(s.gpa, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, name })),
        .hi = hi,
        .lo = lo,
        .instance = decl.rowInstance(unit.instance),
    });
    return @fromBackingInt(@intCast(s.device.branches.len));
}

/// A branch array's folded `[msb:lsb]`, or null for none.
fn arrayRange(s: *Sema, unit: *Unit, range: Vir.Body) Allocator.Error!?[2]i64 {
    const vir = unit.vir;
    const insts = vir.body(range);
    if (insts.len == 0) return null;
    const bin = decl.payloadOf(vir, Inst.Bin, insts[insts.len - 1]);
    const msb = ((try decl.foldRef(s, unit, bin.lhs)) orelse return null).asIntExact() orelse return null;
    const lsb = ((try decl.foldRef(s, unit, bin.rhs)) orelse return null).asIntExact() orelse return null;
    return .{ msb, lsb };
}

/// §3.12.1 `branch (<p>) pb;`: the port's node, or null when the
/// terminal is no port reference; E0372 when `p` is no port of the module.
fn portBranch(s: *Sema, unit: *Unit, i: Inst.Index, br: Inst.Branch) Allocator.Error!?Node.Index {
    const vir = unit.vir;
    const insts = vir.body(br.hi);
    if (insts.len == 0) return null;
    const last = insts[insts.len - 1];
    if (vir.instructions.items(.tag)[@backingInt(last)] != .port_branch) return null;
    const o = vir.instructions.items(.data)[@backingInt(last)].un_node.operand.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(o)] != .decl_ref) return null;
    const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(o)].decl_tok.decl);
    const is_port = for (vir.body(unit.module.ports)) |p| {
        if (decl.portDecl(vir, p) == d) break true;
    } else false;
    if (!is_port) {
        try s.fail(.E0372, unit.file, i.toRef(), "`{s}` is declared over `{s}`, which is not a port of `{s}`", .{ vir.string(br.name), vir.string(decl.nameOf(vir, d)), vir.string(unit.module.name) });
        return null;
    }
    const bind = unit.binds.get(d) orelse return null;
    return if (bind == .node) bind.node else null;
}

/// The nodes a terminal body names, appended to `out`: a scalar net's one,
/// or a vector's (or a part-select's) elements, msb first. Whether it is a
/// vector; null when it names no node, or after E0352.
fn terminalNodes(s: *Sema, unit: *Unit, b: Vir.Body, out: *std.ArrayList(Node.Index), src: Inst.Index) Allocator.Error!?bool {
    const vir = unit.vir;
    const insts = vir.body(b);
    if (insts.len == 0) return null;
    const last = insts[insts.len - 1];
    const tag = vir.instructions.items(.tag)[@backingInt(last)];
    // §3.6.5 an undeclared name an instance connects is an implicit net
    // (`net.implicitNets`); a branch on it is a branch on that node, its
    // discipline the one resolution gave it (the old `resolveDiscipline`).
    if (tag == .str_ref) {
        const name = vir.string(vir.instructions.items(.data)[@backingInt(last)].str_tok.start);
        const key = try s.zcu.intern_pool.getString(s.gpa, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, name }));
        try out.append(s.arena, s.node_rows.get(key) orelse return null);
        return false;
    }
    const base_ref: Inst.Ref = switch (tag) {
        .decl_ref => last.toRef(),
        .elem => decl.payloadOf(vir, Inst.Bin, last).lhs,
        .slice, .slice_up, .slice_down => decl.payloadOf(vir, Inst.Triple, last).a,
        else => return null, // else: no net terminal (`nets` reports a name with none)
    };
    const base = base_ref.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(base)] != .decl_ref) return null;
    const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(base)].decl_tok.decl);
    const bind = unit.binds.get(d) orelse return null;
    switch (bind) {
        .node => |n| {
            if (tag != .decl_ref) return null;
            try out.append(s.arena, n);
            return false;
        },
        .vector => |v| {
            const rows = unit.vec_rows.items[v.first..][0..v.len];
            if (tag == .decl_ref) {
                try out.appendSlice(s.arena, rows);
                return true;
            }
            const declared: [2]i64 = .{ v.msb, v.lsb };
            const r: [2]i64 = if (tag == .elem) blk: {
                const k = ((try decl.foldRef(s, unit, decl.payloadOf(vir, Inst.Bin, last).rhs)) orelse return null).asIntExact() orelse return null;
                break :blk .{ k, k };
            } else blk: {
                const x = decl.payloadOf(vir, Inst.Triple, last);
                const f1 = ((try decl.foldRef(s, unit, x.b)) orelse return null).asIntExact() orelse return null;
                const f2 = ((try decl.foldRef(s, unit, x.c)) orelse return null).asIntExact() orelse return null;
                break :blk if (tag == .slice) .{ f1, f2 } else net.indexedRange(declared, f1, f2, tag == .slice_down);
            };
            if (!net.partOf(declared, r)) {
                try s.fail(.E0352, unit.file, src.toRef(), "`{s}` is [{d}:{d}], so [{d}:{d}] is not a part of it", .{ vir.string(decl.nameOf(vir, d)), v.msb, v.lsb, r[0], r[1] });
                return null;
            }
            // From r[0] to r[1], each the row of its declared position.
            const n: usize = @intCast(@abs(r[0] - r[1]) + 1);
            for (0..n) |k| {
                const idx: i64 = if (r[0] >= r[1]) r[0] - @as(i64, @intCast(k)) else r[0] + @as(i64, @intCast(k));
                const off: usize = @intCast(if (v.msb >= v.lsb) v.msb - idx else idx - v.msb);
                try out.append(s.arena, rows[off]);
            }
            return tag != .elem;
        },
        else => return null, // else: no net
    }
}
