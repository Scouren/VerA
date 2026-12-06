//! The VPI object model of a lowered design: `Zcu.instances`, the lowering's
//! frames, names and sites (`sema.digital.Vpi`) and the `Program` -> one
//! frozen `vpi_table` (`emit`). Every object's type-specific facts are the
//! props, edges and lists written here, never a reader's special case; the
//! emitter never resolves a name, folds a constant or re-elaborates: it walks
//! each instance's Vir in source order and asks the side tables. Lists are
//! emitted in the order old `old-final:src/vpi/model_digital.zig` built them, which is
//! the oracle's iteration order.
//! Cites: IEEE 1364-2005 §26.6.1-§26.6.12, §26.6.44, §26.3.3; VAMS-2023
//! §11.6, §12.21.
//!
//! Contents:
//! - `pub const Input`, `pub const EmitError`, `pub const Ctx`
//! - `pub fn emit(arena: Allocator, in: Input) EmitError!Table`
//! - `pub const code_tags`, `pub fn strKey(prop: c_int) u16`
//! - `pub fn locate(b: *Table.Builder, cx: *Ctx, obj: Table.Obj, file: Zcu.File.Index, offset: u32) EmitError!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const sema = @import("sema");
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const user = @import("vpi_user");
const Zcu = sema.Zcu;
const digital = sema.digital;
const Program = std_sim.Program;
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Obj = Table.Obj;
const none = digital.none;

const structure = @import("vpi/structure.zig");
const code = @import("vpi/code.zig");
const analog = @import("vpi/analog.zig");

/// What the model is emitted from.
pub const Input = struct {
    zcu: *const Zcu,
    /// A `.v` design (its `vpi` set).
    lowered: ?*const digital.Lowered,
    /// A `.va` design (its `vpi` set, V8).
    analysis: ?*const sema.Sema.Analysis = null,
    /// One per Zcu file.
    trees: []const *const vams.Ast,
    /// Offsets -> file and line.
    pp: vams.Preprocessor.Output,
};

pub const EmitError = Table.Error || error{Unsupported};

/// What the three halves (`vpi/structure.zig`, `vpi/code.zig`,
/// `vpi/analog.zig`) share: the input, and the objects of the instances,
/// `Program.scopes` rows (`.none` for one with no object) and
/// `Program.slots` rows (the declared object, `.none` for a cell).
pub const Ctx = struct {
    in: Input,
    arena: Allocator,
    module_of_instance: []const Obj,
    scope_obj: []const Obj,
    slot_obj: []const Obj,
    /// Per pp file, its source's line starts, made when first asked.
    line_starts: []?[]const u32 = &.{},
    /// The vpiUdpDefn rows (`vpi/structure.zig`), the NULL-reference set.
    udp_defns: []const Obj = &.{},
};

/// The table of `in`'s design. Asserts a digital design lowered under `vpi`.
pub fn emit(arena: Allocator, in: Input) EmitError!Table {
    const l = in.lowered orelse return analog.design(arena, in);
    const v = &l.vpi.?;
    const p = &l.program;
    const zcu = in.zcu;
    const n: u32 = @intCast(zcu.instances.len);
    assert(v.instance_frame.len == n);
    var b: Table.Builder = .init(arena);
    var e: Emit = .{ .b = &b, .arena = arena, .in = in, .l = l, .v = v, .p = p };
    e.scope_obj = try arena.alloc(Obj, p.scopes.len);
    @memset(e.scope_obj, .none);
    e.slot_obj = try arena.alloc(Obj, p.slots.len);
    @memset(e.slot_obj, .none);
    e.module_scopes = try arena.alloc(ModuleLists, n);
    @memset(e.module_scopes, .{});
    e.line_starts = try arena.alloc(?[]const u32, in.pp.files.len);
    @memset(e.line_starts, null);

    // The vpiModule rows first, in `Zcu.instances` order (Table.n_modules).
    var top: std.ArrayList(Obj) = .empty;
    for (0..n) |k| {
        const s = v.frames[v.instance_frame[k]].scope;
        const o = try b.row(.{ .vtype = vt(user.vpiModule), .class = .scope, .scope = .none, .name = try b.str(try scopeName(arena, p, s)), .size = 0, .payload = s });
        e.scope_obj[s] = o;
        if (zcu.instances.items(.parent)[k] == .none) try top.append(arena, o);
    }
    for (0..n) |k| try e.instance(@intCast(k));
    // A module's lexical scope: the object of the scope row its own sits in.
    for (0..n) |k| {
        const s = v.frames[v.instance_frame[k]].scope;
        const up = p.scopes[s].parent;
        if (up != s) b.setScope(@fromBackingInt(@as(u32, @intCast(k))), e.scope_obj[up]);
    }
    for (0..n) |k| try e.moduleLists(@intCast(k));
    try e.callRows();

    const mods = try arena.alloc(Obj, n);
    for (mods, 0..) |*m, k| m.* = @fromBackingInt(@as(u32, @intCast(k)));
    var cx: Ctx = .{ .in = in, .arena = arena, .module_of_instance = mods, .scope_obj = e.scope_obj, .slot_obj = e.slot_obj, .line_starts = e.line_starts };
    try structure.emit(&b, &cx);
    try code.emit(&b, &cx);
    try analog.emit(&b, &cx);
    try e.nameIndex();
    return b.finish(.{
        .n_modules = n,
        .top = top.items,
        .finest = std.math.cast(i8, p.finest) orelse 0,
        .search_up = false,
        .protected_file = try b.str(vams.Preprocessor.protect.file_name),
        .udp_defns = cx.udp_defns,
    });
}

/// Row `obj`'s IEEE 1364-2005 §26.3.3 location: preprocessed offset
/// `offset` of file `file`'s tree, through the source map to a physical
/// line of the file it came from (§19.7 `line renumbering not applied, as old).
pub fn locate(b: *Table.Builder, cx: *Ctx, obj: Obj, file: Zcu.File.Index, offset: u32) EmitError!void {
    _ = file; // every file's offsets are the one pp output's
    const pp = cx.in.pp;
    if (pp.source_map.len == 0 or offset > pp.text.len) return;
    const at = pp.resolve(offset);
    if (at.file == .none) return;
    const f = &pp.files[@backingInt(at.file)];
    const src = vams.Preprocessor.toSourceOffset(f.marks, at.offset);
    const starts = cx.line_starts[@backingInt(at.file)] orelse blk: {
        var list: std.ArrayList(u32) = .empty;
        try list.append(cx.arena, 0);
        for (f.source, 0..) |c, i| if (c == '\n') try list.append(cx.arena, @intCast(i + 1));
        cx.line_starts[@backingInt(at.file)] = list.items;
        break :blk list.items;
    };
    const line = std.sort.partitionPoint(u32, starts, src, struct {
        fn le(key: u32, s: u32) bool {
            return s <= key;
        }
    }.le);
    assert(line >= 1);
    try b.line(obj, try b.str(f.name), @intCast(line));
}

// ---- private ----

/// One module's per-tag lists (old `model.Building`), filled by the walk.
const ModuleLists = struct {
    ports: std.ArrayList(Obj) = .empty,
    nets: std.ArrayList(Obj) = .empty,
    regs: std.ArrayList(Obj) = .empty,
    params: std.ArrayList(Obj) = .empty,
    integers: std.ArrayList(Obj) = .empty,
    reals: std.ArrayList(Obj) = .empty,
    reg_arrays: std.ArrayList(Obj) = .empty,
    net_arrays: std.ArrayList(Obj) = .empty,
    variables: std.ArrayList(Obj) = .empty,
    module_arrays: std.ArrayList(Obj) = .empty,
    gen_arrays: std.ArrayList(Obj) = .empty,
    gen_scopes: std.ArrayList(Obj) = .empty,
};

/// The behavioural double arrows of a module (old `code_tables.ScopeLists`):
/// emitted empty here so each is an answered empty set; V6/V7 append.
pub const code_tags = [_]c_int{ user.vpiContAssign, user.vpiProcess, user.vpiTask, user.vpiFunction, user.vpiNamedEvent, user.vpiNamedEventArray, user.vpiPrimitive, user.vpiModPath, user.vpiTchk, user.vpiParamAssign };

const NameKey = struct { scope: Obj, name: Table.Str };

const Emit = struct {
    b: *Table.Builder,
    arena: Allocator,
    in: Input,
    l: *const digital.Lowered,
    v: *const digital.Vpi,
    p: *const Program,
    scope_obj: []Obj = &.{},
    slot_obj: []Obj = &.{},
    module_scopes: []ModuleLists = &.{},
    line_starts: []?[]const u32 = &.{},
    /// The rows the vpi_handle_by_name index holds, in emission order;
    /// keyed once every scope is set (`nameIndex`).
    names: std.ArrayList(struct { obj: Obj, implicit: bool }) = .empty,
    /// Each declared row, by the `names` row it was made from (a call's
    /// argument naming it is that row).
    named: std.AutoHashMapUnmanaged(*const digital.Name, Obj) = .empty,
    /// The instance being walked and its module row.
    k: u32 = 0,
    module: Obj = .none,

    fn vir(e: *const Emit) *const Vir {
        const d = e.in.zcu.instances.items(.module)[e.k];
        return e.in.zcu.fileVir(d.file);
    }

    fn file(e: *const Emit) Zcu.File.Index {
        return e.in.zcu.instances.items(.module)[e.k].file;
    }

    /// The preprocessed offset where instruction `i` of the instance's file starts.
    fn offsetOf(e: *const Emit, i: Inst.Index) u32 {
        const x = e.vir();
        const tree = e.in.trees[@backingInt(e.file())];
        const data = x.instructions.items(.data)[@backingInt(i)];
        const tok: vams.Ast.TokenIndex = switch (Inst.dataKind(x.instructions.items(.tag)[@backingInt(i)])) {
            .pl_node => tree.nodeMainToken(data.pl_node.src_node),
            .un_node => tree.nodeMainToken(data.un_node.src_node),
            .decl_tok => data.decl_tok.src_tok,
            .str_tok => data.str_tok.src_tok,
            .int, .float, .str => return none,
        };
        return tree.tokenStart(tok);
    }

    fn line(e: *Emit, o: Obj, i: Inst.Index) EmitError!void {
        const at = e.offsetOf(i);
        if (at == none) return;
        var cx: Ctx = .{ .in = e.in, .arena = e.arena, .module_of_instance = &.{}, .scope_obj = e.scope_obj, .slot_obj = e.slot_obj, .line_starts = e.line_starts };
        try locate(e.b, &cx, o, e.file(), at);
    }

    /// Enters `o` in the name index; `implicit` loses to what is there.
    fn nameable(e: *Emit, o: Obj, implicit: bool) EmitError!void {
        assert(e.b.rows.items(.name)[@backingInt(o)] != .empty);
        try e.names.append(e.arena, .{ .obj = o, .implicit = implicit });
    }

    /// One object per (scope, name): the later declaration wins unless it is
    /// implicit (old `model.freeze`'s `by_name`), entered in the builder.
    fn nameIndex(e: *Emit) EmitError!void {
        var index: std.AutoArrayHashMapUnmanaged(NameKey, Obj) = .empty;
        const scopes = e.b.rows.items(.scope);
        const names = e.b.rows.items(.name);
        for (e.names.items) |x| {
            const r = @backingInt(x.obj);
            const gop = try index.getOrPut(e.arena, .{ .scope = scopes[r], .name = names[r] });
            if (gop.found_existing and x.implicit) continue;
            gop.value_ptr.* = x.obj;
        }
        for (index.values()) |o| try e.b.nameable(o);
    }

    fn row(e: *Emit, vtype: c_int, class: Table.Class, scope: Obj, name: []const u8, size: u32, payload: u32) EmitError!Obj {
        return e.b.row(.{ .vtype = vt(vtype), .class = class, .scope = scope, .name = try e.b.str(name), .size = size, .payload = payload });
    }

    fn prop(e: *Emit, o: Obj, key: c_int, value: anytype) EmitError!void {
        const x: i32 = switch (@TypeOf(value)) {
            bool => @intFromBool(value),
            else => @intCast(value),
        };
        try e.b.prop(o, @intCast(key), x);
    }

    /// vpiScalar and vpiVector of a `size`-bit object (§11.6.4 NOTE 3).
    fn sized(e: *Emit, o: Obj, size: u32) EmitError!void {
        try e.prop(o, user.vpiScalar, size == 1);
        try e.prop(o, user.vpiVector, size > 1);
    }

    /// A decimal 32-bit vpiConstant of value `value` (an index, a bound).
    fn constant(e: *Emit, scope: Obj, value: i64) EmitError!Obj {
        const ty: u32 = @bitCast(Program.Ty.int(32, true));
        const c = try e.b.constant(ty, &.{@as(u32, @truncate(@as(u64, @bitCast(value))))}, &.{0});
        const o = try e.row(user.vpiConstant, .constant, scope, "", 32, c);
        try e.prop(o, user.vpiConstType, user.vpiDecConst);
        try e.sized(o, 32);
        return o;
    }

    /// One instance: its module row's props, then its module's declarations.
    fn instance(e: *Emit, k: u32) EmitError!void {
        e.k = k;
        e.module = @fromBackingInt(k);
        const zcu = e.in.zcu;
        const d = zcu.instances.items(.module)[k];
        const x = e.vir();
        const decl = zcu.declRow(d);
        const s = e.v.frames[e.v.instance_frame[k]].scope;
        const m = e.module;
        const t = e.p.times[e.p.scopes[s].time];
        try e.prop(m, user.vpiTopModule, zcu.instances.items(.parent)[k] == .none);
        try e.prop(m, user.vpiArray, e.p.scopes[s].index != null);
        try e.prop(m, user.vpiTimeUnit, t.unit_exp);
        try e.prop(m, user.vpiTimePrecision, t.unit_exp - @as(i32, std.math.log10_int(@as(u64, t.scale.local_per_unit))));
        const def = try e.b.str(x.string(decl.name));
        try e.b.strProp(m, strKey(user.vpiDefName), def);
        try e.b.strProp(m, strKey(user.vpiCell), def);
        try e.b.strProp(m, strKey(user.vpiLibrary), try e.b.str(zcu.libraryOf(d)));
        try e.nameable(m, false);
        if (decl.kind == .primitive) return;
        const mod = Lower.payload(x, Inst.Module, decl.inst);
        const f = e.v.instance_frame[k];
        try e.ports(f, mod);
        // A.1.3 the header's `#( parameter ... )` list, before the body's.
        for (x.body(mod.params)) |i| if (Lower.tag(x, i) == .param) try e.param(f, m, i);
        try e.declarations(f, m, if (mod.flags.ansi) mod.ports else .empty, mod.body, .module);
        try e.generates(f, m, mod.body, 0);
    }

    /// IEEE 1364-2005 §26.6.5 the module's ports, in its list of ports'
    /// order; a null port names none (A.1.3).
    fn ports(e: *Emit, f: u32, mod: Inst.Module) EmitError!void {
        const x = e.vir();
        const lists = &e.module_scopes[e.k];
        for (x.body(mod.ports), 0..) |pt, index| {
            const name_s, const inner: ?Inst.Index = switch (Lower.tag(x, pt)) {
                .io => .{ Lower.payload(x, Inst.Io, pt).name, pt },
                .port => blk: {
                    const port = Lower.payload(x, Inst.Port, pt);
                    const value = x.body(port.value);
                    const first: ?Inst.Index = if (value.len != 0 and Lower.tag(x, value[0]) == .decl_ref) x.instructions.items(.data)[@backingInt(value[0])].decl_tok.decl else null;
                    break :blk .{ port.name, first };
                },
                else => continue, // else: a header holds only ports and port declarations
            };
            if (name_s == .empty) continue;
            const n = if (inner) |i| digital.vpi.lookup(e.v, x, f, i) else null;
            const size: u32 = if (n) |nm| nm.ty.width * nm.count else 1;
            const o = try e.row(user.vpiPort, if (n != null) .slot else .none, e.module, x.string(name_s), size, if (n) |nm| nm.slot else 0);
            try e.prop(o, user.vpiDirection, direction(x, mod, inner));
            try e.prop(o, user.vpiPortIndex, index);
            try e.sized(o, size);
            if (n) |nm| try e.prop(o, Table.k.net_slot, nm.slot);
            try e.line(o, pt);
            try e.nameable(o, false);
            try lists.ports.append(e.arena, o);
        }
    }

    /// The declarations of one scope's `header` and `body` in source order,
    /// each group (`input a; reg a;`) once at its first declaration.
    fn declarations(e: *Emit, f: u32, scope: Obj, header: Vir.Body, body: Vir.Body, where: enum { module, gen }) EmitError!void {
        const x = e.vir();
        const all = try std.mem.concat(e.arena, Inst.Index, &.{ x.body(header), x.body(body) });
        const lists = &e.module_scopes[e.k];
        // Nets: the explicitly typed ones at their first typed declaration,
        // then the ports declared with no net type (§12.3.3), then (§4.5)
        // the implicit ones (old `buildDigital`'s order).
        var port_nets: std.ArrayList(struct { first: Inst.Index, name: *const digital.Name }) = .empty;
        var gen_nets: std.ArrayList(Obj) = .empty;
        for (all) |i| {
            const first = sema_canonical(x, i);
            switch (Lower.tag(x, i)) {
                .io, .net, .variable => {},
                else => continue, // else: not a signal declaration
            }
            const n = e.ownName(f, first) orelse continue;
            switch (n.kind) {
                .net => {
                    const typed = switch (Lower.tag(x, i)) {
                        .net => true,
                        .io => Lower.payload(x, Inst.Io, i).flags.net != .none,
                        else => false, // else: no other instruction has what `declarations` looks for
                    };
                    if (!typed) {
                        if (i == first and !groupTyped(x, all, first)) try port_nets.append(e.arena, .{ .first = first, .name = n });
                        continue;
                    }
                    if (firstTyped(x, all, first) != i) continue;
                    const o = try e.signal(f, scope, first, i, n, .net);
                    if (where == .gen) try gen_nets.append(e.arena, o);
                },
                .variable => {
                    if (i != first or where == .gen) continue;
                    _ = try e.signal(f, scope, first, i, n, .variable);
                },
                else => continue, // else: an event, bound by V6
            }
        }
        if (where == .module) {
            for (port_nets.items) |pn| {
                const o = try e.net(scope, x.string(nameOf(x, pn.first)), pn.name, true);
                try lists.nets.append(e.arena, o);
            }
            for (e.v.implicit) |im| {
                if (im.frame != f) continue;
                const o = try e.net(scope, x.string(im.name), &e.v.names[im.row], true);
                try lists.nets.append(e.arena, o);
            }
            for (all) |i| if (Lower.tag(x, i) == .param) try e.param(f, scope, i);
        } else {
            try e.b.list(scope, @intCast(user.vpiNet), gen_nets.items);
        }
    }

    /// The names row frame `f` itself binds `first` to, or null.
    fn ownName(e: *const Emit, f: u32, first: Inst.Index) ?*const digital.Name {
        const at = e.v.frames[f].names.get(first) orelse return null;
        return &e.v.names[at];
    }

    /// A declared net or variable (an array, a scalar or vector) at
    /// declaration `i`, its group's first `first`.
    fn signal(e: *Emit, f: u32, scope: Obj, first: Inst.Index, i: Inst.Index, n: *const digital.Name, kind: enum { net, variable }) EmitError!Obj {
        _ = f;
        const x = e.vir();
        const lists = &e.module_scopes[e.k];
        const name = x.string(nameOf(x, first));
        if (kind == .net) {
            if (n.dims.len != 0) {
                const a = try e.array(scope, name, n, .net, i);
                try lists.net_arrays.append(e.arena, a);
                return a;
            }
            const o = try e.net(scope, name, n, false);
            try e.line(o, i);
            try e.bits(o, name, n, user.vpiNetBit, i);
            if (scope == e.module) try lists.nets.append(e.arena, o);
            return o;
        }
        const storage = storageOf(x, first);
        if (n.dims.len != 0) {
            const which: ArrayKind = if (storage == .reg) .reg else if (storage == .real or storage == .realtime) .real else .integer;
            const a = try e.array(scope, name, n, which, i);
            switch (which) {
                .reg => try lists.reg_arrays.append(e.arena, a),
                .real => try lists.reals.append(e.arena, a),
                else => try lists.integers.append(e.arena, a),
            }
            if (which != .reg) try lists.variables.append(e.arena, a);
            return a;
        }
        const vtype: c_int = switch (storage) {
            .reg => user.vpiReg,
            .integer => user.vpiIntegerVar,
            .time => user.vpiTimeVar,
            .real, .realtime => user.vpiRealVar,
            .none, .string => return .none,
        };
        const size = n.ty.width;
        const o = try e.row(vtype, .slot, scope, name, size, n.slot);
        try e.named.put(e.arena, n, o);
        if (e.slot_obj[n.slot] == .none) e.slot_obj[n.slot] = o;
        try e.sized(o, size);
        try e.prop(o, user.vpiArray, false);
        try e.prop(o, user.vpiAutomatic, false);
        if (vtype != user.vpiRealVar) try e.prop(o, user.vpiSigned, vtype != user.vpiTimeVar and (n.ty.signed or vtype == user.vpiIntegerVar));
        if (vtype == user.vpiReg) try e.prop(o, user.vpiIsMemory, false);
        try e.line(o, i);
        try e.nameable(o, false);
        if (vtype != user.vpiReg) try lists.variables.append(e.arena, o);
        switch (vtype) {
            user.vpiReg => try lists.regs.append(e.arena, o),
            user.vpiRealVar => try lists.reals.append(e.arena, o),
            user.vpiIntegerVar => try lists.integers.append(e.arena, o),
            else => {}, // else: a time variable is in neither per-type list
        }
        if (vtype == user.vpiReg) try e.bits(o, name, n, user.vpiRegBit, i);
        return o;
    }

    /// A scalar or vector net named `name`, bound to `n`.
    fn net(e: *Emit, scope: Obj, name: []const u8, n: *const digital.Name, implicit: bool) EmitError!Obj {
        const size = n.ty.width;
        const o = try e.row(user.vpiNet, .slot, scope, name, size, n.slot);
        try e.named.put(e.arena, n, o);
        if (e.slot_obj[n.slot] == .none) e.slot_obj[n.slot] = o;
        if (netType(e.p, n)) |t| try e.prop(o, user.vpiNetType, t);
        try e.prop(o, user.vpiImplicitDecl, implicit);
        try e.prop(o, user.vpiArray, false);
        try e.sized(o, size);
        try e.nameable(o, implicit);
        return o;
    }

    /// §26.6.6 Details a, §26.6.7: a vector's bits as vpiNetBit / vpiRegBit
    /// rows from its msb, in list vpiBit (empty for a scalar).
    fn bits(e: *Emit, vec: Obj, name: []const u8, n: *const digital.Name, vtype: c_int, at: Inst.Index) EmitError!void {
        const size = n.ty.width;
        if (size < 2) return e.b.list(vec, @intCast(user.vpiBit), &.{});
        const scope = e.b.rows.items(.scope)[@backingInt(vec)];
        const out = try e.arena.alloc(Obj, size);
        const step: i64 = if (n.msb >= n.lsb) -1 else 1;
        for (out, 0..) |*bit, k| {
            const i = n.msb + step * @as(i64, @intCast(k));
            const c = try e.constant(scope, i);
            // Old `model_arrays.addBits`' rows hold no value (a get or put
            // on one is NOVALUE), and the oracle is old: no `sels` row.
            bit.* = try e.row(vtype, .none, scope, try std.fmt.allocPrint(e.arena, "{s}[{d}]", .{ name, i }), 1, 0);
            try e.b.edge(bit.*, @intCast(user.vpiParent), vec);
            try e.b.edge(bit.*, @intCast(user.vpiIndex), c);
            try e.line(bit.*, at);
            try e.nameable(bit.*, false);
        }
        try e.b.list(vec, @intCast(user.vpiBit), out);
    }

    const ArrayKind = enum { reg, integer, real, net };

    /// §11.6.10/§11.6.11 an array over its element slots, its elements in
    /// increasing (row-major) index, each with vpiParent and vpiIndex (the
    /// innermost index), and its first dimension as a vpiRange.
    fn array(e: *Emit, scope: Obj, name: []const u8, n: *const digital.Name, kind: ArrayKind, i: Inst.Index) EmitError!Obj {
        const vtype: c_int = switch (kind) {
            .reg => user.vpiRegArray,
            .net => user.vpiNetArray,
            .real => user.vpiRealVar,
            .integer => user.vpiIntegerVar,
        };
        const a = try e.row(vtype, .none, scope, name, n.count, 0);
        try e.named.put(e.arena, n, a);
        try e.prop(a, user.vpiArray, true);
        if (kind != .net) try e.prop(a, user.vpiIsMemory, kind == .reg);
        try e.line(a, i);
        try e.nameable(a, false);
        const members = try e.arena.alloc(Obj, n.count);
        const width = n.ty.width;
        var suffix: std.ArrayList(u8) = .empty;
        for (members, 0..) |*m, k| {
            suffix.clearRetainingCapacity();
            var q: i64 = @intCast(k);
            var inner: i64 = 0;
            var d = n.dims.len;
            while (d > 0) {
                d -= 1;
                const sp = n.dims[d];
                const span = sp.high - sp.low + 1;
                const idx = sp.low + @mod(q, span);
                q = @divTrunc(q, span);
                if (d == n.dims.len - 1) inner = idx;
                const text = try std.fmt.allocPrint(e.arena, "[{d}]", .{idx});
                try suffix.insertSlice(e.arena, 0, text);
            }
            const c = try e.constant(scope, inner);
            const slot = n.slot + @as(u32, @intCast(k));
            const elem: c_int = switch (kind) {
                .reg => user.vpiReg,
                .net => user.vpiNet,
                .real, .integer => user.vpiVarSelect,
            };
            m.* = try e.row(elem, .slot, scope, try std.fmt.allocPrint(e.arena, "{s}{s}", .{ name, suffix.items }), width, slot);
            if (e.slot_obj[slot] == .none) e.slot_obj[slot] = m.*;
            try e.b.edge(m.*, @intCast(user.vpiParent), a);
            try e.b.edge(m.*, @intCast(user.vpiIndex), c);
            try e.sized(m.*, width);
            try e.prop(m.*, user.vpiArray, kind != .real and kind != .integer);
            if (kind == .net) {
                if (netType(e.p, n)) |t| try e.prop(m.*, user.vpiNetType, t);
                try e.prop(m.*, user.vpiImplicitDecl, false);
                try e.line(m.*, i);
            }
            try e.nameable(m.*, false);
        }
        switch (kind) {
            .reg => {
                try e.b.list(a, @intCast(user.vpiMemoryWord), members);
                try e.b.list(a, @intCast(user.vpiReg), members);
            },
            .net => try e.b.list(a, @intCast(user.vpiNet), members),
            .real, .integer => try e.b.list(a, @intCast(user.vpiVarSelect), members),
        }
        // ponytail: Name.dims holds low <= high, so a range declared
        // high-to-low reads as low-to-high; Sema keeps no declared order.
        const sp = n.dims[0];
        const left = try e.constant(scope, sp.low);
        const right = try e.constant(scope, sp.high);
        const range = try e.row(user.vpiRange, .none, scope, "", @intCast(sp.high - sp.low + 1), 0);
        try e.b.edge(range, @intCast(user.vpiLeftRange), left);
        try e.b.edge(range, @intCast(user.vpiRightRange), right);
        try e.b.list(a, @intCast(user.vpiRange), &.{range});
        return a;
    }

    /// §11.6.12 a parameter or localparam, its value its folded slot's.
    fn param(e: *Emit, f: u32, scope: Obj, i: Inst.Index) EmitError!void {
        const x = e.vir();
        const pm = Lower.payload(x, Inst.Param, i);
        if (pm.flags.kind == .specparam) return;
        const n = e.ownName(f, i) orelse return;
        if (n.kind != .param) return;
        const o = try e.row(user.vpiParameter, .slot, scope, x.string(pm.name), 0, n.slot);
        try e.named.put(e.arena, n, o);
        if (e.slot_obj[n.slot] == .none) e.slot_obj[n.slot] = o;
        try e.prop(o, user.vpiLocalParam, pm.flags.local or pm.flags.kind == .localparam);
        switch (pm.flags.storage) {
            .real, .realtime => try e.prop(o, user.vpiConstType, user.vpiRealConst),
            .integer => try e.prop(o, user.vpiConstType, user.vpiIntConst),
            .string => try e.prop(o, user.vpiConstType, user.vpiStringConst),
            .none, .reg, .time => {}, // NOTYPE: its constant type follows its value
        }
        try e.line(o, i);
        try e.nameable(o, false);
        try e.module_scopes[e.k].params.append(e.arena, o);
    }

    /// IEEE 1364-2005 §26.6.44 the generate blocks of frame `f`'s `body`:
    /// a vpiGenScope row per block (per iteration of a loop scheme), its
    /// nets, and a vpiGenScopeArray per loop scheme over its iterations;
    /// §26.6.1 vpiModuleArray per arrayed instance.
    fn generates(e: *Emit, f: u32, scope: Obj, body: Vir.Body, depth: u32) EmitError!void {
        if (depth >= 1 << 12) return error.Unsupported;
        const x = e.vir();
        for (x.body(body)) |i| switch (Lower.tag(x, i)) {
            .gen_for => {
                var members: std.ArrayList(Obj) = .empty;
                var base: []const u8 = "";
                for (x.body(Lower.payload(x, Inst.GenFor, i).body)) |b| if (Lower.tag(x, b) == .gen_block) {
                    base = x.string(Lower.payload(x, Inst.GenBlock, b).name);
                    for (digital.vpi.sitesOf(e.v, f, b, .frame)) |s| try members.append(e.arena, try e.genScope(s.value, scope, b, depth));
                };
                if (members.items.len == 0) continue;
                const a = try e.row(user.vpiGenScopeArray, .none, scope, base, @intCast(members.items.len), 0);
                try e.b.list(a, @intCast(user.vpiGenScope), members.items);
                try e.nameable(a, false);
                if (scope == e.module) {
                    try e.module_scopes[e.k].gen_arrays.append(e.arena, a);
                    try e.module_scopes[e.k].gen_scopes.appendSlice(e.arena, members.items);
                }
            },
            .gen_if, .gen_case, .gen_block => try e.arms(f, scope, i, depth),
            .instance => try e.instanceArray(f, scope, i),
            else => {}, // else: no other item opens a scope this card models
        };
    }

    /// A conditional scheme's arms and a plain generate block: the blocks
    /// the walk entered (one site each).
    fn arms(e: *Emit, f: u32, scope: Obj, i: Inst.Index, depth: u32) EmitError!void {
        const x = e.vir();
        switch (Lower.tag(x, i)) {
            .gen_block => for (digital.vpi.sitesOf(e.v, f, i, .frame)) |s| {
                _ = try e.genScope(s.value, scope, i, depth);
            },
            .gen_if => {
                const g = Lower.payload(x, Inst.GenIf, i);
                for ([_]Vir.Body{ g.then, g.@"else" }) |arm| for (x.body(arm)) |b| try e.arms(f, scope, b, depth + 1);
            },
            .gen_case => for (x.list(Inst.Arm, Lower.payload(x, Inst.GenCase, i).arms)) |arm| for (x.body(arm.body)) |b| try e.arms(f, scope, b, depth + 1),
            else => {}, // else: an arm's condition expressions
        }
    }

    /// One generate block entered as frame `inner`: its scope row, its nets,
    /// its own generate blocks and instance arrays.
    fn genScope(e: *Emit, inner: u32, scope: Obj, b: Inst.Index, depth: u32) EmitError!Obj {
        const x = e.vir();
        const blk = Lower.payload(x, Inst.GenBlock, b);
        const s = e.v.frames[inner].scope;
        const ps = e.p.scopes[s];
        const o = try e.row(user.vpiGenScope, .scope, scope, try scopeName(e.arena, e.p, s), 0, s);
        e.scope_obj[s] = o;
        try e.prop(o, user.vpiArray, ps.index != null);
        try e.prop(o, user.vpiImplicitDecl, !blk.flags.named);
        if (ps.index) |idx| try e.b.edge(o, @intCast(user.vpiIndex), try e.constant(scope, idx));
        try e.nameable(o, false);
        try e.declarations(inner, o, .empty, blk.body, .gen);
        try e.generates(inner, o, blk.body, depth + 1);
        return o;
    }

    /// §6.2.2 an arrayed instance: one vpiModuleArray over its elements in
    /// increasing index, each element's vpiModuleArray and vpiIndex.
    fn instanceArray(e: *Emit, f: u32, scope: Obj, i: Inst.Index) EmitError!void {
        const x = e.vir();
        const in = Lower.payload(x, Inst.Instance, i);
        if (in.range.len == 0) return;
        const sites = digital.vpi.sitesOf(e.v, f, i, .instance);
        if (sites.len == 0) return;
        const a = try e.row(user.vpiModuleArray, .none, scope, x.string(in.name), @intCast(sites.len), 0);
        const members = try e.arena.alloc(Obj, sites.len);
        for (sites, members) |s, *m| {
            m.* = @fromBackingInt(s.value);
            const ms = e.v.frames[e.v.instance_frame[s.value]].scope;
            try e.b.edge(m.*, @intCast(user.vpiModuleArray), a);
            try e.b.edge(m.*, @intCast(user.vpiIndex), try e.constant(e.module, e.p.scopes[ms].index.?));
        }
        try e.b.list(a, @intCast(user.vpiModule), members);
        try e.nameable(a, false);
        try e.module_scopes[e.k].module_arrays.append(e.arena, a);
    }

    /// IEEE 1364-2005 §26.6.19-§26.6.20 one vpiSysTaskCall or vpiSysFuncCall
    /// row per user call site (`Vpi.sites` `.systf`), numbered
    /// (`k.systf_site`) by instance then source position, the order old
    /// `buildCalls` runs compiletf in; its arguments (vpiArgument) the
    /// declared object an identifier names, else an expression row over the
    /// retained `exprs` row.
    fn callRows(e: *Emit) EmitError!void {
        const Call = struct { k: u32, at: u32, site: digital.VpiSite };
        var calls: std.ArrayList(Call) = .empty;
        for (e.v.sites) |site| {
            if (site.kind != .systf) continue;
            e.k = @backingInt(e.v.frames[site.frame].instance);
            try calls.append(e.arena, .{ .k = e.k, .at = e.offsetOf(site.inst), .site = site });
        }
        std.mem.sort(Call, calls.items, {}, struct {
            fn lt(_: void, a: Call, b: Call) bool {
                if (a.k != b.k) return a.k < b.k;
                return a.at < b.at;
            }
        }.lt);
        for (calls.items, 0..) |c, order| {
            e.k = c.k;
            e.module = @fromBackingInt(c.k);
            const x = e.vir();
            const site = c.site;
            const sys = Lower.payload(x, Inst.SysCall, site.inst);
            const sf = e.p.extraData(Program.Systf, site.value);
            const vtype: c_int = if (sf.result == none) user.vpiSysTaskCall else user.vpiSysFuncCall;
            const scope = e.scope_obj[e.v.frames[site.frame].scope];
            const o = try e.row(vtype, .systf, scope, x.string(sys.name), 0, site.value);
            try e.prop(o, Table.k.systf_site, order);
            try e.line(o, site.inst);
            const args = x.list(Inst.Ref, sys.args);
            const rows = e.p.list(sf.args);
            var members: std.ArrayList(Obj) = .empty;
            for (args, rows, 0..) |a, retained, ai| {
                if (a == .none) continue;
                const arg = try e.argument(site.frame, site.inst, ai, a, retained) orelse continue;
                try members.append(e.arena, arg);
            }
            try e.b.list(o, @intCast(user.vpiArgument), members.items);
        }
    }

    /// Argument `ai` (`a`, its retained row `retained`) of call `call` in frame
    /// `f`: the declared row an identifier names, else an expression row
    /// (vpiConstant for a literal, vpiOperation otherwise) over `row`, its
    /// vpiDecompile the argument's source text; null for one with neither.
    fn argument(e: *Emit, f: u32, call: Inst.Index, ai: usize, a: Inst.Ref, retained: u32) EmitError!?Obj {
        const x = e.vir();
        if (a.toIndex()) |i| if (Lower.tag(x, i) == .decl_ref) {
            const d = x.instructions.items(.data)[@backingInt(i)].decl_tok.decl;
            if (digital.vpi.lookup(e.v, x, f, d)) |n| {
                if (n.kind == .scope) if (n.slot < e.scope_obj.len and e.scope_obj[n.slot] != .none) return e.scope_obj[n.slot];
                if (e.named.get(n)) |o| return o;
            }
        };
        if (retained == none) return null;
        const literal = if (a.toIndex()) |i| switch (Inst.dataKind(Lower.tag(x, i))) {
            .int, .float, .str => true,
            else => false,
        } else true;
        const ty = e.p.exprs.items(.ty)[retained];
        const o = try e.row(if (literal) user.vpiConstant else user.vpiOperation, .expr, .none, "", ty.width, retained);
        // The call node's `ai`th argument node: its source text.
        const tree = e.in.trees[@backingInt(e.file())];
        const data = x.instructions.items(.data)[@backingInt(call)];
        if (Inst.dataKind(Lower.tag(x, call)) == .pl_node) {
            const cn = data.pl_node.src_node;
            if (tree.nodeTag(cn) == .call) {
                const slots = tree.extraDataSlice(tree.extraData(tree.nodeData(cn).node_and_extra[1], vams.Ast.Node.SubRange), vams.Ast.Node.OptionalIndex);
                if (ai < slots.len) if (slots[ai].unwrap()) |an| {
                    var w: std.Io.Writer.Allocating = .init(e.arena);
                    vams.render.expr(&w.writer, tree, an) catch return error.OutOfMemory;
                    try e.b.strProp(o, strKey(user.vpiDecompile), try e.b.str(w.written()));
                };
            }
        }
        return o;
    }

    /// Module `k`'s §11.6.1 double arrows, each emitted (an empty one is an
    /// answered empty set, old `iterate.zig`), and each port's vpiLowConn.
    fn moduleLists(e: *Emit, k: u32) EmitError!void {
        const m: Obj = @fromBackingInt(k);
        const s = &e.module_scopes[k];
        var children: std.ArrayList(Obj) = .empty;
        const parents = e.in.zcu.instances.items(.parent);
        for (parents, 0..) |p, c| if (p != .none and @backingInt(p) == k) try children.append(e.arena, @fromBackingInt(@as(u32, @intCast(c))));
        const internal = try std.mem.concat(e.arena, Obj, &.{ children.items, s.gen_scopes.items });
        const b = e.b;
        const lists = [_]struct { c_int, []const Obj }{
            .{ user.vpiModule, children.items },
            .{ user.vpiInternalScope, internal },
            .{ user.vpiPort, s.ports.items },
            .{ user.vpiNet, s.nets.items },
            .{ user.vpiReg, s.regs.items },
            .{ user.vpiParameter, s.params.items },
            .{ user.vpiIntegerVar, s.integers.items },
            .{ user.vpiRealVar, s.reals.items },
            .{ user.vpiMemory, s.reg_arrays.items },
            .{ user.vpiRegArray, s.reg_arrays.items },
            .{ user.vpiNetArray, s.net_arrays.items },
            .{ user.vpiVariables, s.variables.items },
            .{ user.vpiModuleArray, s.module_arrays.items },
            .{ user.vpiNode, &.{} },
            .{ user.vpiBranch, &.{} },
            .{ user.vpiGenScopeArray, s.gen_arrays.items },
        };
        for (lists) |row_| try b.list(m, @intCast(row_[0]), row_[1]);
        for (code_tags) |t| try b.list(m, @intCast(t), &.{});
        // IEEE 1364-2005 §26.6.5 port -> vpiLowConn: the declaration of the
        // port's name in the module.
        const names = b.rows.items(.name);
        for (s.ports.items) |pt| {
            const low = find: for ([_][]const Obj{ s.nets.items, s.regs.items, s.integers.items, s.reals.items, s.variables.items, s.reg_arrays.items, s.net_arrays.items }) |list| {
                for (list) |o| if (names[@backingInt(o)] == names[@backingInt(pt)]) break :find o;
            } else continue;
            try b.edge(pt, @intCast(user.vpiLowConn), low);
        }
    }
};

const Lower = digital.Lower;

/// The prop key string property `prop` is written at (`Table.k.str_bit`).
pub fn strKey(prop: c_int) u16 {
    return Table.k.str_bit | @as(u16, @intCast(prop));
}

fn vt(t: c_int) u16 {
    return @intCast(t);
}

/// A scope row's own name: `name`, or `name[index]` for an element of an
/// instance array or an iteration of a loop generate.
fn scopeName(arena: Allocator, p: *const Program, s: u32) Allocator.Error![]const u8 {
    const sc = p.scopes[s];
    const name = p.str(sc.name);
    const idx = sc.index orelse return name;
    return std.fmt.allocPrint(arena, "{s}[{d}]", .{ name, idx });
}

fn sema_canonical(x: *const Vir, i: Inst.Index) Inst.Index {
    return switch (Lower.tag(x, i)) {
        .io, .net, .variable => blk: {
            const prev: Inst.Ref = switch (Lower.tag(x, i)) {
                .io => Lower.payload(x, Inst.Io, i).prev,
                .net => Lower.payload(x, Inst.Net, i).prev,
                else => Lower.payload(x, Inst.Variable, i).prev, // else: every other instruction takes the general case
            };
            break :blk prev.toIndex() orelse i;
        },
        else => i, // else: every other instruction takes the general case
    };
}

fn nameOf(x: *const Vir, i: Inst.Index) Vir.String {
    return switch (Lower.tag(x, i)) {
        .io => Lower.payload(x, Inst.Io, i).name,
        .net => Lower.payload(x, Inst.Net, i).name,
        .variable => Lower.payload(x, Inst.Variable, i).name,
        else => unreachable, // else: the walk names signals only
    };
}

/// The storage keyword of the group `first` begins (`signal`'s rule).
fn storageOf(x: *const Vir, first: Inst.Index) Inst.Storage {
    var storage: Inst.Storage = .none;
    const n: usize = x.instructions.len;
    for (@backingInt(first)..n) |at| {
        const i: Inst.Index = @fromBackingInt(@as(u32, @intCast(at)));
        switch (Lower.tag(x, i)) {
            .io, .variable => {},
            else => continue, // else: only these carry a storage keyword
        }
        if (sema_canonical(x, i) != first) continue;
        const st = if (Lower.tag(x, i) == .io) Lower.payload(x, Inst.Io, i).flags.storage else Lower.payload(x, Inst.Variable, i).flags.storage;
        if (st != .none) storage = st;
    }
    return storage;
}

/// The first declaration of group `first` among `all` with a net type.
fn firstTyped(x: *const Vir, all: []const Inst.Index, first: Inst.Index) ?Inst.Index {
    for (all) |i| {
        if (sema_canonical(x, i) != first) continue;
        switch (Lower.tag(x, i)) {
            .net => return i,
            .io => if (Lower.payload(x, Inst.Io, i).flags.net != .none) return i,
            else => {}, // else: a variable types no net
        }
    }
    return null;
}

fn groupTyped(x: *const Vir, all: []const Inst.Index, first: Inst.Index) bool {
    return firstTyped(x, all, first) != null;
}

/// §26.6.5 vpiDirection of the port whose declaration is `inner`.
fn direction(x: *const Vir, mod: Inst.Module, inner: ?Inst.Index) c_int {
    const first = sema_canonical(x, inner orelse return user.vpiNoDirection);
    for ([_]Vir.Body{ mod.ports, mod.body }) |b| for (x.body(b)) |i| {
        if (Lower.tag(x, i) != .io or sema_canonical(x, i) != first) continue;
        return switch (Lower.payload(x, Inst.Io, i).flags.dir) {
            .input => user.vpiInput,
            .output => user.vpiOutput,
            .inout => user.vpiInout,
            .none => user.vpiNoDirection,
        };
    };
    return user.vpiNoDirection;
}

/// IEEE 1364-2005 §26.6.6 vpiNetType of a net, Annex G numbered (vpiWire
/// 1 .. vpiUwire 13; vpi_user.h names none of them); null for a `wreal`,
/// which has no IEEE 1364 number.
fn netType(p: *const Program, n: *const digital.Name) ?c_int {
    if (n.net == none) return 1;
    return switch (p.nets[n.net].kind) {
        .wire => 1,
        .wand => 2,
        .wor => 3,
        .tri => 4,
        .tri0 => 5,
        .tri1 => 6,
        .trireg => 7,
        .triand => 8,
        .trior => 9,
        .supply1 => 10,
        .supply0 => 11,
        .uwire => 13,
        .wreal => null,
    };
}

// A three-module design with a loop generate, a memory, a vector and
// ports, through the front end, elaboration and the digital lowering under
// `vpi`, emitted. Oracle: the source's own declarations, counted by hand
// below, and `Table.verify` (run by `finish`).
test "emit: one module row per instance, each module's ports, one object per declared slot" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\`timescale 1ns/1ps
        \\module leaf(input a, output [3:0] y); assign y = {4{a}}; endmodule
        \\module mid(i); input i; wire [3:0] w; leaf u(.a(i), .y(w)); endmodule
        \\module top; reg r; reg [7:0] mem [0:3]; integer k; parameter P = 3;
        \\  genvar g;
        \\  generate for (g = 0; g < 2; g = g + 1) begin : blk wire n; mid m(.i(r)); end endgenerate
        \\endmodule
        \\
    ;
    var pp: vams.Preprocessor = .init(a, .{ .std_defs = false });
    try pp.addUnit("t.v", src);
    while (try pp.run()) |_| return error.UnexpectedInclude;
    const out = pp.output();
    try std.testing.expect(!out.failed);
    const tree = try a.create(vams.Ast);
    tree.* = try vams.Ast.parse(a, try a.dupeSentinel(u8, out.text, 0), .{});
    try std.testing.expectEqual(@as(usize, 0), tree.errors.len);
    const vir = try vams.AstGen.generate(a, tree, .{ .directives = out.directives });
    var zcu: Zcu = try .init(a);
    _ = try zcu.addFile("t.v", vir, 0);
    try sema.Sema.elaborate(&zcu, .{ .roots = .first });
    var why: digital.Why = .{};
    const outp = try a.create(vams.Preprocessor.Output);
    outp.* = out;
    const lowered = digital.lower(a, &zcu, .{ .sources = &.{.{ .tree = tree, .pp = outp }}, .vpi = true }, &why) catch |e| {
        std.debug.print("lowering {t}: {s}\n", .{ e, why.text });
        return error.TestUnexpectedResult;
    };
    const t = try emit(a, .{ .zcu = &zcu, .lowered = &lowered, .trees = &.{tree}, .pp = out });
    // top, two mids (one per iteration), two leaves.
    try std.testing.expectEqual(@as(usize, 5), zcu.instances.len);
    try std.testing.expectEqual(@as(u32, 5), t.n_modules);
    try std.testing.expectEqual(@as(usize, 1), t.top.len);
    // Each module's list of ports: leaf 2, mid 1, top 0.
    for (0..t.n_modules) |k| {
        const m: Obj = @fromBackingInt(@as(u32, @intCast(k)));
        const def = t.string(@fromBackingInt(t.propOf(m, strKey(user.vpiDefName)).?));
        const want: usize = if (std.mem.eql(u8, def, "leaf")) 2 else if (std.mem.eql(u8, def, "mid")) 1 else 0;
        try std.testing.expectEqual(want, t.listOf(m, @intCast(user.vpiPort)).len);
    }
    // Every declared net, variable and parameter slot has an object, and
    // no scope has two on one slot (a port's net collapses into the net it
    // connects to, §12.3.10, so two scopes may share one).
    var seen: std.AutoHashMapUnmanaged([2]u32, void) = .empty;
    var slots: std.AutoHashMapUnmanaged(u32, void) = .empty;
    for (t.rows.items(.class), t.rows.items(.vtype), t.rows.items(.payload), t.rows.items(.scope)) |c, v, p, s| {
        if (c != .slot or v == user.vpiPort) continue;
        try std.testing.expect(try seen.fetchPut(a, .{ @backingInt(s), p }, {}) == null);
        try slots.put(a, p, {});
    }
    for (lowered.slot_names, 0..) |name, slot| {
        for ([_][]const u8{ "a", "y", "i", "w", "r", "mem", "k", "P", "n" }) |want| if (std.mem.eql(u8, name, want))
            try std.testing.expect(slots.contains(@intCast(slot)));
    }
    // The memory's four words, the loop generate's two scopes.
    const top = t.top[0];
    const mem = t.byName(top, "mem");
    try std.testing.expectEqual(@as(usize, 4), t.listOf(mem, @intCast(user.vpiReg)).len);
    try std.testing.expectEqual(@as(usize, 1), t.listOf(top, @intCast(user.vpiGenScopeArray)).len);
    try std.testing.expect(t.byName(t.byName(top, "blk[1]"), "n") != .none);
    try std.testing.expect(t.byName(t.byName(t.byName(top, "blk[0]"), "m"), "w") != .none);
}
