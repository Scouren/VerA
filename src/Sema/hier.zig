//! Hierarchical names (the old `analog/expr_name.zig` `lowerHierIdent` and
//! `analog_op.natureAttrRef`): a `field` chain in, what it names out. A
//! §5.5.3 `net.potential.attr` (or `.flow.`) is its nature's attribute, a
//! constant; any other path is §6.7's, spelled out (`x1.p`, `blk[2].u.r`)
//! and looked up from the reading instance up through each instance above
//! it, the root's last (§6.2.1 "priority to the local scope", §6.7.1's
//! upward reference): an instance's declaration or a §5.3.2 named block's
//! local. `$root` and the root module's own name open an absolute path.
//! Cites: VAMS-2023 §3.6.1, §3.6.2, §5.3.2, §5.5.3, §6.2.1, §6.7, §6.7.1.
//!
//! Contents:
//! - `pub const Hit = union(enum)`
//! - `pub fn resolve(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Hit`, `pub fn resolveAs`
//! - `pub fn pathText(s: *Sema, unit: *Unit, r: Inst.Ref) Allocator.Error![]const u8`
//! - `pub fn findDecl(unit: *const Unit, name: []const u8) ?Inst.Index`
//! - `pub fn isBranch(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!bool`
//! - `pub fn disciplineAttrOf(s: *Sema, disc_name: InternPool.String, half: u1, attr: []const u8) Allocator.Error!?eval.Const`
//! - `pub fn natureAttrOf(s: *Sema, name: []const u8, attr: []const u8, depth: u32) Allocator.Error!?eval.Const`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const eval = @import("eval.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Block = Sema.Block;
const Unit = Sema.Unit;

/// What a hierarchical name names.
pub const Hit = union(enum) {
    /// A declaration of `unit`'s module.
    bind: struct { unit: *Unit, bind: Sema.Bind },
    /// A §5.3.2 named block's local.
    local: Sema.Slot,
    /// A §5.5.3 nature attribute's value.
    attr: eval.Const,
    /// A §3.4.7 aliasparam (no value: E0373 at the read), by the name of
    /// the parameter it aliases.
    alias: []const u8,
};

/// The deepest `field` chain followed (a path's length).
const parts_max: u32 = 256;

/// What the `field` chain `r` names; null after a diagnostic (E0901 for a
/// path that names nothing, E0359 for an attribute §5.5.3 bars).
pub fn resolve(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Hit {
    return resolveAs(s, b, r, src, "nothing");
}

/// `resolve`, whose E0901 says the path names `noun` (`"no net"` for an
/// access function's terminal, the old words).
pub fn resolveAs(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref, noun: []const u8) Allocator.Error!?Hit {
    const unit = b.unit;
    var parts: std.ArrayList([]const u8) = .empty;
    if (!try pathOf(s, unit, r, &parts, 0)) {
        try s.fail(.E0512, unit.file, src, "a hierarchical name of this shape is not lowered by Sema yet", .{});
        return null;
    }
    // §6.6.3 an unnamed generate block "has no name that can be used in a
    // hierarchical name": `genblk<n>` from outside it.
    if (unnamedGen(s, unit, parts.items)) |head| {
        try s.failRule(.{ .part = .first, .help = "name the block (`begin : g`) and reach it as `g.<item>`" }, .E0998, unit.file, src, "`{s}` reaches into `{s}`, an unnamed generate block", .{ try std.mem.join(s.arena, ".", parts.items), head });
        return null;
    }
    const failed = s.zcu.failed.len;
    if (try natureAttr(s, b, parts.items, src)) |hit| return hit;
    if (s.zcu.failed.len != failed) return null;
    if (try find(s, unit, parts.items)) |hit| {
        // §3.4.7 "an aliasparam ... shall not be used in an expression".
        if (hit == .alias) {
            // The old words: the path as written, then the original's (a
            // system parameter's by its own name).
            const written = asWritten(s, parts.items);
            const original = if (std.mem.startsWith(u8, hit.alias, "$") or written.len < 2)
                hit.alias
            else
                try std.fmt.allocPrint(s.arena, "{s}.{s}", .{ try std.mem.join(s.arena, ".", written[0 .. written.len - 1]), hit.alias });
            try s.failRule(.{ .part = .first }, .E0373, unit.file, src, "`{s}` is an alias; reference the original parameter `{s}`", .{ try std.mem.join(s.arena, ".", written), original });
            return null;
        }
        return hit;
    }
    // §6.6.2 the old words for a head that names a generate block its
    // conditional scheme left out.
    if (parts.items.len > 1 and try unselectedGen(s, unit, parts.items[0])) {
        try s.failRule(.{ .part = .first }, .E0901, unit.file, src, "`{s}` is a generate block its scheme does not select (§6.6.2)", .{parts.items[0]});
        return null;
    }
    try s.failRule(.{ .part = .first }, .E0901, unit.file, src, "`{s}` names {s} in the elaborated design", .{ try std.mem.join(s.arena, ".", asWritten(s, parts.items)), noun });
    return null;
}

/// The path `r` spelled with dots (`c.r`), for a diagnostic.
pub fn pathText(s: *Sema, unit: *Unit, r: Inst.Ref) Allocator.Error![]const u8 {
    var parts: std.ArrayList([]const u8) = .empty;
    if (!try pathOf(s, unit, r, &parts, 0)) return "";
    return std.mem.join(s.arena, ".", parts.items);
}

/// Whether the path `r` names a §3.12 branch (without a diagnostic when
/// it names nothing).
pub fn isBranch(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!bool {
    var parts: std.ArrayList([]const u8) = .empty;
    if (!try pathOf(s, b.unit, r, &parts, 0)) return false;
    const hit = (try find(s, b.unit, parts.items)) orelse return false;
    return hit == .bind and hit.bind.bind == .branch;
}

/// Nature `name`'s attribute `attr`, or its parent's (§3.6.1.2).
pub fn natureAttrOf(s: *Sema, name: []const u8, attr: []const u8, depth: u32) Allocator.Error!?eval.Const {
    if (depth > parts_max or name.len == 0) return null;
    const zcu = s.zcu;
    const d = zcu.natures.get(try zcu.intern_pool.getString(s.gpa, name)) orelse return null;
    const vir = zcu.fileVir(d.file);
    const n = decl.payloadOf(vir, Inst.Nature, zcu.declRow(d).inst);
    for (vir.list(Inst.Attr, n.attrs)) |a| if (std.mem.eql(u8, vir.string(a.name), attr)) return foldIn(s, vir, a.value);
    if (n.parent == .empty) return null;
    const parent = vir.string(n.parent);
    if (n.flags.parent_kind == .none) return natureAttrOf(s, parent, attr, depth + 1);
    // `nature n : disc.potential`: the discipline's nature of that half.
    const dd = zcu.disciplines.get(try zcu.intern_pool.getString(s.gpa, parent)) orelse return null;
    const dvir = zcu.fileVir(dd.file);
    const want: @FieldType(Inst.DisciplineItem, "kind") = if (n.flags.parent_kind == .potential) .potential else .flow;
    const over: @FieldType(Inst.DisciplineItem, "kind") = if (n.flags.parent_kind == .potential) .potential_attr else .flow_attr;
    const items = dvir.list(Inst.DisciplineItem, decl.payloadOf(dvir, Inst.Discipline, zcu.declRow(dd).inst).items);
    // §3.6.1.1 the parent is the discipline's half as declared, its
    // §3.6.2.3 override of the attribute included.
    for (items) |item| if (item.kind == over and std.mem.eql(u8, dvir.string(item.name), attr)) return foldIn(s, dvir, item.value);
    for (items) |item| if (item.kind == want) return natureAttrOf(s, dvir.string(item.name), attr, depth + 1);
    return null;
}

// ---- private ----

/// `parts` as the old words print a path: without a leading `$root`, and
/// without the root module's own name before a further part.
fn asWritten(s: *const Sema, parts: []const []const u8) []const []const u8 {
    var p = parts;
    if (p.len > 1 and std.mem.eql(u8, p[0], "$root")) p = p[1..];
    const top = s.zcu.intern_pool.stringToSlice(s.zcu.instances.items(.name)[0]);
    if (p.len > 1 and std.mem.eql(u8, p[0], top)) p = p[1..];
    return p;
}

/// Whether `head` names a generate block of an `if` or `case` scheme in
/// `unit`'s module or an ancestor's, none of whose scope elaborated (no
/// local, parameter, instance or net below `<prefix><head>.`).
fn unselectedGen(s: *Sema, unit: *Unit, head: []const u8) Allocator.Error!bool {
    var scope: ?*Unit = unit;
    while (scope) |u| : (scope = parentOf(s, u)) {
        if (!inScheme(u, head)) continue;
        const below = try std.fmt.allocPrint(s.arena, "{s}{s}.", .{ u.prefix, head });
        var locals = s.block_locals.keyIterator();
        while (locals.next()) |k| if (std.mem.startsWith(u8, k.*, below)) return false;
        var params = s.block_params.keyIterator();
        while (params.next()) |k| if (std.mem.startsWith(u8, k.*, below)) return false;
        for (s.units.items) |*c| if (std.mem.startsWith(u8, c.prefix, below)) return false;
        var nodes = s.node_rows.keyIterator();
        while (nodes.next()) |k| if (std.mem.startsWith(u8, s.zcu.intern_pool.stringToSlice(k.*), below)) return false;
        return true;
    }
    return false;
}

/// Whether an arm of a conditional generate scheme among `u`'s module
/// items declares a generate block named `head`.
fn inScheme(u: *const Unit, head: []const u8) bool {
    const vir = u.vir;
    for (vir.body(u.module.body)) |i| {
        const tag = vir.instructions.items(.tag)[@backingInt(i)];
        if (tag == .gen_if) {
            const g = decl.payloadOf(vir, Inst.GenIf, i);
            if (blockIn(vir, g.then, head) or blockIn(vir, g.@"else", head)) return true;
        } else if (tag == .gen_case) {
            for (vir.list(Inst.Arm, decl.payloadOf(vir, Inst.GenCase, i).arms)) |arm| if (blockIn(vir, arm.body, head)) return true;
        }
    }
    return false;
}

fn blockIn(vir: *const Vir, body: Vir.Body, head: []const u8) bool {
    for (vir.body(body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .gen_block) continue;
        if (std.mem.eql(u8, vir.string(decl.payloadOf(vir, Inst.GenBlock, i).name), head)) return true;
    }
    return false;
}

/// The §6.7 path `parts` looked up from `unit` up to the root, or null.
fn find(s: *Sema, unit: *Unit, parts: []const []const u8) Allocator.Error!?Hit {
    var p = parts;
    // `$root.` and the root module's own name (unless a local of the root
    // is so named) open a path from the root.
    const root = &s.units.items[0];
    const root_name = root.vir.string(root.vir.decls()[@backingInt(s.zcu.instances.items(.module)[0].index)].name);
    var absolute = false;
    if (p.len > 1 and std.mem.eql(u8, p[0], "$root")) {
        p = p[1..];
        absolute = true;
    }
    if (p.len > 1 and std.mem.eql(u8, p[0], root_name) and (absolute or findDecl(unit, p[0]) == null)) {
        p = p[1..];
        absolute = true;
    }
    const tail = try std.mem.join(s.arena, ".", p);
    // §6.7 from inside a generate block its own scope comes first: `u1`
    // there is the instance `genblk1.u1`.
    if (!absolute) {
        var g = s.gen_path;
        while (g.len != 0) {
            if (try lookup(s, try std.fmt.allocPrint(s.arena, "{s}{s}.{s}", .{ unit.prefix, g, tail }))) |hit| return hit;
            g = g[0 .. std.mem.findScalarLast(u8, g, '.') orelse 0];
        }
    }
    var scope: ?*Unit = if (absolute) root else unit;
    while (scope) |u| : (scope = parentOf(s, u)) {
        const flat = try std.fmt.allocPrint(s.arena, "{s}{s}", .{ u.prefix, tail });
        if (try lookup(s, flat)) |hit| return hit;
    }
    return null;
}

/// Appends `r`'s path, root first: each `field` a part, a constant `[k]`
/// on the part it selects. False for any other shape.
fn pathOf(s: *Sema, unit: *Unit, r: Inst.Ref, out: *std.ArrayList([]const u8), depth: u32) Allocator.Error!bool {
    if (depth > parts_max) return false;
    const vir = unit.vir;
    const i = r.toIndex() orelse return false;
    const data = vir.instructions.items(.data)[@backingInt(i)];
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .field => {
            const f = decl.payloadOf(vir, Inst.Field, i);
            if (!try pathOf(s, unit, f.operand, out, depth + 1)) return false;
            try out.append(s.arena, vir.string(f.name));
        },
        .elem => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            if (!try pathOf(s, unit, x.lhs, out, depth + 1)) return false;
            const k = ((try decl.foldRef(s, unit, x.rhs)) orelse return false).asIntExact() orelse return false;
            const last = &out.items[out.items.len - 1];
            last.* = try std.fmt.allocPrint(s.arena, "{s}[{d}]", .{ last.*, k });
        },
        .decl_ref => try out.append(s.arena, vir.string(decl.nameOf(vir, decl.canonical(vir, data.decl_tok.decl)))),
        .str_ref => try out.append(s.arena, vir.string(data.str_tok.start)),
        else => return false, // else: a path is names and constant selects
    }
    return true;
}

/// The head of `parts` when it is an unnamed generate block's `genblk<n>`
/// the reader is not inside, else null.
fn unnamedGen(s: *const Sema, unit: *const Unit, parts: []const []const u8) ?[]const u8 {
    if (parts.len < 2) return null;
    const head = parts[0];
    const digits = std.mem.cutPrefix(u8, head, "genblk") orelse return null;
    if (digits.len == 0) return null;
    for (digits) |c| if (!std.ascii.isDigit(c)) return null;
    if (findDecl(unit, head) != null) return null; // a declaration so named
    const g = s.gen_path;
    if (std.mem.eql(u8, g, head) or (std.mem.startsWith(u8, g, head) and g[head.len] == '.')) return null;
    return head;
}

/// The unit of `u`'s parent instance; null for the root.
fn parentOf(s: *Sema, u: *const Unit) ?*Unit {
    const parent = s.zcu.instances.items(.parent)[@backingInt(u.instance)];
    if (parent == .none) return null;
    for (s.units.items) |*p| if (p.instance == parent) return p;
    return null;
}

/// The declaration or named-block local the flat name `flat` (`x1.p`)
/// spells, or null.
fn lookup(s: *Sema, flat: []const u8) Allocator.Error!?Hit {
    if (s.block_locals.get(flat)) |slot| return .{ .local = slot };
    if (s.block_params.get(flat)) |p| return .{ .bind = .{ .unit = p.unit, .bind = p.bind } };
    const dot = std.mem.findScalarLast(u8, flat, '.');
    const prefix = if (dot) |d| flat[0 .. d + 1] else "";
    const name = if (dot) |d| flat[d + 1 ..] else flat;
    for (s.units.items) |*u| {
        if (!std.mem.eql(u8, u.prefix, prefix)) continue;
        const d = findDecl(u, name) orelse {
            // §6.5.4 an implicit net an instance connection made: no
            // declaration, a node by its flat name (net.zig).
            const n = s.node_rows.get(try s.zcu.intern_pool.getString(s.gpa, flat)) orelse return null;
            return .{ .bind = .{ .unit = u, .bind = .{ .node = n } } };
        };
        if (u.vir.instructions.items(.tag)[@backingInt(d)] == .aliasparam) return .{ .alias = u.vir.string(decl.payloadOf(u.vir, Inst.Aliasparam, d).target) };
        const bind = u.binds.get(d) orelse return null;
        return .{ .bind = .{ .unit = u, .bind = bind } };
    }
    return null;
}

/// The canonical declaration of `name` among `unit`'s module items.
pub fn findDecl(unit: *const Unit, name: []const u8) ?Inst.Index {
    const vir = unit.vir;
    for ([_]Vir.Body{ unit.module.ports, unit.module.body }) |body| for (vir.body(body)) |i| {
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .io, .net, .variable, .param, .aliasparam, .branch, .instance, .gen_block => {},
            else => continue, // else: declares no name a path reaches
        }
        if (std.mem.eql(u8, vir.string(decl.nameOf(vir, i)), name)) return decl.canonical(vir, i);
    };
    return null;
}

/// §5.5.3 `net.potential.attr`, `net.flow.attr` (a branch's: its
/// terminals' discipline): the attribute's value through the net's
/// discipline (its override first) and nature (its parents next). Null when
/// `parts` is no such reference.
fn natureAttr(s: *Sema, b: *Block, parts: []const []const u8, src: Inst.Ref) Allocator.Error!?Hit {
    if (parts.len != 3) return null;
    const half: u1 = if (std.mem.eql(u8, parts[1], "potential")) 0 else if (std.mem.eql(u8, parts[1], "flow")) 1 else return null;
    const d = findDecl(b.unit, parts[0]);
    // §6.5.4 an implicit net: its node, by flat name.
    const implicit: ?Sema.Bind = if (d == null) if (s.node_rows.get(try s.zcu.intern_pool.getString(s.gpa, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ b.unit.prefix, parts[0] })))) |n| .{ .node = n } else null else null;
    const node: Sema.Bind = implicit orelse b.unit.binds.get(d orelse return null) orelse return null;
    const row = switch (node) {
        .node => |n| n,
        .vector => |v| b.unit.vec_rows.items[v.first],
        .branch => |br| blk: {
            const x = s.device.branches.get(@backingInt(br) - 1);
            break :blk if (x.hi == .ground) x.lo else x.hi;
        },
        else => return null,
    };
    if (row == .ground) return null;
    const attr = parts[2];
    // "shall not be used for the access, ddt_nature, or idt_nature attributes".
    for ([_][]const u8{ "access", "ddt_nature", "idt_nature" }) |banned| if (std.mem.eql(u8, attr, banned)) {
        try s.failRule(.{ .part = .first, .note = "§5.5.3: \"This syntax shall not be used for the access, ddt_nature, or idt_nature attributes of a nature, nor any other attribute whose value is not a constant expression\"" }, .E0359, b.unit.file, src, "`{s}`", .{attr});
        return null;
    };
    // §7.2.4 a net reads its own module's discipline (declared or resolved),
    // not that of the node it shares with its parent.
    const local: InternPool.String = if (node == .branch or d == null) .empty else try @import("net.zig").netDiscipline(s, b.unit, d.?);
    const c = (try disciplineAttrOf(s, if (local != .empty) local else s.device.nodes.items(.discipline)[@backingInt(row)], half, attr)) orelse return null;
    return .{ .attr = c };
}

/// Attribute `attr` of discipline `disc`'s potential (`half` 0) or flow (1)
/// nature, after the discipline's §3.6.2.3 override; null when none.
pub fn disciplineAttrOf(s: *Sema, disc_name: InternPool.String, half: u1, attr: []const u8) Allocator.Error!?eval.Const {
    const zcu = s.zcu;
    const disc = zcu.disciplines.get(disc_name) orelse return null;
    const vir = zcu.fileVir(disc.file);
    const dp = decl.payloadOf(vir, Inst.Discipline, zcu.declRow(disc).inst);
    var nature: []const u8 = "";
    for (vir.list(Inst.DisciplineItem, dp.items)) |item| {
        const kind_half: ?u1 = switch (item.kind) {
            .potential, .potential_attr => 0,
            .flow, .flow_attr => 1,
            .domain, .attr => null,
        };
        if (kind_half != half) continue;
        if (item.kind == .potential or item.kind == .flow) nature = vir.string(item.name);
        // §3.6.2.3 a discipline's override of its nature's attribute.
        if ((item.kind == .potential_attr or item.kind == .flow_attr) and std.mem.eql(u8, vir.string(item.name), attr))
            if (try foldIn(s, vir, item.value)) |c| return c;
    }
    return natureAttrOf(s, nature, attr, 0);
}

/// The constant value of body `b` of file `vir` (no parameters in scope).
fn foldIn(s: *Sema, vir: *const Vir, b: Vir.Body) Allocator.Error!?eval.Const {
    var env: eval.Env = try .init(s.gpa, s.arena, &s.zcu.intern_pool, vir, &.{});
    defer env.deinit();
    return env.body(b);
}
