//! The VPI object model of one design, frozen: what the emitter appends
//! (`Builder`) -> what every `vpi_*` routine reads (`edgeTo`, `listOf`,
//! `propOf`, `byName`, ...). One row per object, one array per field; the
//! relationships, properties and names are CSR arrays keyed by row. Built
//! once per design, read per C call (cold), owned by the arena it was
//! built in, single-threaded (the C ABI has no context).
//! Cites: IEEE 1364-2005 §26.3.3 (vpiLineNo), §26.6 and Annex G (types,
//! relationships, properties), §27.19 (vpi_handle_by_name); VAMS-2023
//! §12.21.
//!
//! Contents:
//! - `pub const Obj`, `pub const Str`, `pub const Span`, `pub const Class`, `pub const Row`
//! - `pub const Const`, `pub const Sel`, `pub const Branch`, `pub const none`
//! - `pub const k` (`array_low`, `done_pc`, `quantity_flow`, `net_slot`, `systf_site`), `pub const Error`, `pub const Line`
//! - `pub const objects_max`, `pub const edges_per_row_max`, `pub const props_per_row_max`
//! - `pub const Builder` (`init`, `str`, `row`, `setScope`, `edge`, `list`, `prop`, `strProp`, `constant`, `sel`, `branch`, `line`, `nameable`, `Sets`, `finish`)
//! - `pub fn verify(t: *const Table) void`
//! - `pub fn byName(t: *const Table, scope: Obj, name: []const u8) Obj`
//! - `pub fn isProtected(t: *const Table, o: Obj) bool`
//! - `pub fn edgeTo(t: *const Table, o: Obj, tag: u16) Obj`
//! - `pub fn listOf(t: *const Table, o: Obj, tag: u16) []const Obj`
//! - `pub fn hasList(t: *const Table, o: Obj, tag: u16) bool`
//! - `pub fn propOf(t: *const Table, o: Obj, key: u16) ?u32`
//! - `pub fn string(t: *const Table, s: Str) [:0]const u8`
//! - `pub fn lineOf(t: *const Table, o: Obj) ?Line`
//! - `pub fn moduleOf(t: *const Table, o: Obj) Obj`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;

pub const Obj = enum(u32) { none = std.math.maxInt(u32), _ };
/// Byte offset of a NUL-terminated string in `strings`; offset 0 is "".
pub const Str = enum(u32) { empty = 0, _ };
pub const Span = struct { start: u32, len: u32 };

/// What `Row.payload` indexes. Closed: every reader switches exhaustively.
pub const Class = enum(u8) {
    none, // payload unused
    scope, // std_sim.Program.scopes row: module, gen scope, named block, task/function scope
    slot, // Program.slots row: net, reg, variable, named event, memory word, array element
    select, // `sels` row: a constant bit- or part-select of a slot
    constant, // `consts` row: vpiConstant, vpiParameter, vpiSpecParam, attribute value, folded bound
    expr, // Program.exprs row, evaluated on every read (IEEE 1364-2005 §26.6.19(e))
    stmt, // Program.insts row: the statement's first pc
    process, // Program.insts row: the process's first pc
    sub, // Program.subs row
    driver, // Program.drivers row: continuous assignment, gate, UDP instance
    tran, // Program.trans row
    path, // Program.paths row
    check, // Program.checks row
    systf, // digital: `extra` index of a Program.Systf; analog: Air.Device.systf row k
    node, // analog: Air.Device.nodes row (the solver unknown's index)
    branch, // analog: `branches` row
    quantity, // analog: `branches` row; prop `k.quantity_flow` says which of the two
};

/// One VPI object. Stored as `std.MultiArrayList(Row)` (one array per field).
/// No per-row flags: what a row "is" beyond its type is an existence table
/// (`name_*`, `line_*`) or a property (vpiAutomatic).
pub const Row = struct {
    /// Annex G object type (vpiModule = 32, ...; the header's largest is < 1 << 16).
    vtype: u16,
    class: Class,
    _pad: u8 = 0,
    /// The lexical scope object (vpiScope); a top module's is .none.
    /// vpiModule of a row = the first vpiModule row up this chain.
    scope: Obj,
    /// vpiName; .empty when unnamed. vpiFullName is computed up `scope`.
    name: Str,
    /// vpiSize; 0 = vpiUndefined.
    size: u32,
    /// By `class`.
    payload: u32,
};
comptime {
    assert(@sizeOf(Row) == 20);
}

/// Folded value: `ty` is a `std_sim.Program.Ty` as its u32; `words` = v plane then x plane.
pub const Const = struct { ty: u32, words: Span };
pub const Sel = struct { slot: u32, lo: u32, width: u32 };
/// Analog branch facts (old `schema.Cold`): node rows (`none` = ground), the
/// Air.Device.contributions rows carrying its potential and flow, its share row.
pub const Branch = struct { hi: u32, lo: u32, contrib_pot: u32, contrib_flow: u32, share: u32, flags: packed struct(u32) { flow_unknowable: bool = false, flow_neg: bool = false, _: u30 = 0 } };
pub const none: u32 = std.math.maxInt(u32);
/// A row's source location (`lineOf`).
pub const Line = struct { file: Str, line: u32 };

rows: std.MultiArrayList(Row).Slice,
/// rows[0..n_modules) are the vpiModule rows; row i is `Zcu.instances` row i.
n_modules: u32,
// CSR, each `*_start` holds rows.len + 1 offsets; within a row, emission order.
edge_start: []const u32,
edge_tag: []const u16,
edge_to: []const Obj,
list_start: []const u32,
list_tag: []const u16,
list_span: []const Span,
items: []const Obj,
/// Int props (an i32's bits) and string props (a Str).
prop_start: []const u32,
prop_key: []const u16,
prop_val: []const u32,
strings: []const u8,
consts: []const Const,
const_words: []const u64,
sels: []const Sel,
branches: []const Branch,
/// IEEE §26.3.3, an existence table: only rows with a source location, sorted by `line_obj`.
line_obj: []const Obj,
line_file: []const Str,
line_no: []const u32,
/// The file a §28 envelope's cleartext is registered as, `.empty` when the design has
/// none: a row is vpiProtected exactly when its `line_file` is this (old property.zig:58).
protected_file: Str,
/// The vpi_handle_by_name index, an existence table: only the nameable rows, sorted by
/// (`name_scope`, the bytes of `name_str`).
name_scope: []const Obj,
name_str: []const Str,
name_obj: []const Obj,
/// An analog design's table: values route to analog_value.zig.
analog: bool,
/// The NULL-reference iterations: vpiModule, vpiDiscipline, vpiNature, vpiUdpDefn.
top: []const Obj,
disciplines: []const Obj,
natures: []const Obj,
udp_defns: []const Obj,
/// vpiTimePrecision of a NULL object (the design's finest), 0 for an analog design.
finest: i8,
/// vpi_handle_by_name climbs scopes (VAMS §12.21) or not (IEEE §27.19, a `.v` design).
search_up: bool,

/// Private property keys (never a vpi_get argument): 0x7000 and up.
pub const k = struct {
    /// i32: the index of an array's first member in its member list.
    pub const array_low: u16 = 0x7000;
    /// The override instruction's pc of an assign/force/deassign/release stmt.
    pub const done_pc: u16 = 0x7001;
    /// 1: the flow quantity; 0: the potential.
    pub const quantity_flow: u16 = 0x7002;
    /// A vpiPort row: the Program.slots row behind it.
    pub const net_slot: u16 = 0x7003;
    /// A tf-call row: its call index in source order (compiletf order).
    pub const systf_site: u16 = 0x7004;
    /// A list tag: an object's written delays (old `Obj.delays`), as real
    /// vpiConstant rows; absent when one is not a literal (V7).
    pub const delays: u16 = 0x7005;
    /// A primitive or continuous assignment: how many `Program.drivers`
    /// rows from its payload on it drives (V7).
    pub const drivers: u16 = 0x7006;
    /// A vpiTableEntry: its symbols, a string prop at `str_bit | entry_text` (V7).
    pub const entry_text: u16 = 0x7007;
    /// A vpiPort row: the preprocessed offset of its header port, where a
    /// diagnostic about it points (V7: W0251 of an inter-module path).
    pub const src_offset: u16 = 0x7008;
    /// Prop `absent + tag` (tag < `absent_max`): the row draws one-to-one
    /// relationship `tag` and it is absent here, so vpi_handle answers NULL
    /// with no error (old's edge to none; V7).
    pub const absent: u16 = 0x7400;
    pub const absent_max: u16 = 0x0400;
    /// A string prop is written and read at `str_bit | prop`, so an int
    /// prop of the same number never reads a string's offset.
    pub const str_bit: u16 = 0x8000;
};

pub const Error = Allocator.Error || error{TooManyObjects};
pub const objects_max: u32 = 1 << 28;
pub const edges_per_row_max: u32 = 32;
pub const props_per_row_max: u32 = 64;

/// Append-only writer; any file of the emitter may add edges, lists and props
/// to a row another file made. `finish` sorts them into the CSR arrays.
pub const Builder = struct {
    arena: Allocator,
    rows: std.MultiArrayList(Row) = .empty,
    strings: std.ArrayList(u8) = .empty,
    interned: std.HashMapUnmanaged(u32, void, std.hash_map.StringIndexContext, std.hash_map.default_max_load_percentage) = .empty,
    edges: std.ArrayList(struct { from: Obj, tag: u16, to: Obj }) = .empty,
    lists: std.ArrayList(struct { from: Obj, tag: u16, members: Span }) = .empty,
    members: std.ArrayList(Obj) = .empty,
    props: std.ArrayList(struct { of: Obj, key: u16, val: u32 }) = .empty,
    consts: std.ArrayList(Const) = .empty,
    const_words: std.ArrayList(u64) = .empty,
    sels: std.ArrayList(Sel) = .empty,
    branches: std.ArrayList(Branch) = .empty,
    lines: std.ArrayList(struct { obj: Obj, file: Str, no: u32 }) = .empty,
    names: std.ArrayList(Obj) = .empty,

    /// Everything the builder and the `Table` it finishes allocate comes
    /// from `arena` and lives as long as it.
    pub fn init(arena: Allocator) Builder {
        return .{ .arena = arena };
    }

    /// `bytes` interned: one `Str` per distinct string. Asserts no NUL.
    pub fn str(b: *Builder, bytes: []const u8) Error!Str {
        assert(std.mem.findScalar(u8, bytes, 0) == null);
        if (b.strings.items.len == 0) try b.strings.append(b.arena, 0);
        if (bytes.len == 0) return .empty;
        const gop = try b.interned.getOrPutContextAdapted(b.arena, bytes, std.hash_map.StringIndexAdapter{ .bytes = &b.strings }, .{ .bytes = &b.strings });
        if (gop.found_existing) return @fromBackingInt(gop.key_ptr.*);
        const at: u32 = @intCast(b.strings.items.len);
        try b.strings.ensureUnusedCapacity(b.arena, bytes.len + 1);
        b.strings.appendSliceAssumeCapacity(bytes);
        b.strings.appendAssumeCapacity(0);
        gop.key_ptr.* = at;
        assert(at != 0);
        return @fromBackingInt(at);
    }

    /// A new row; error.TooManyObjects past `objects_max`.
    pub fn row(b: *Builder, r: Row) Error!Obj {
        if (b.rows.len >= objects_max) return error.TooManyObjects;
        assert(r.scope == .none or @backingInt(r.scope) < b.rows.len);
        try b.rows.append(b.arena, r);
        return @fromBackingInt(@as(u32, @intCast(b.rows.len - 1)));
    }

    /// The module rows come first; one inside a gen scope learns its scope later.
    pub fn setScope(b: *Builder, of: Obj, scope: Obj) void {
        assert(@backingInt(of) < b.rows.len);
        assert(scope == .none or @backingInt(scope) < b.rows.len);
        b.rows.items(.scope)[@backingInt(of)] = scope;
    }

    pub fn edge(b: *Builder, from: Obj, tag: u16, to: Obj) Error!void {
        assert(@backingInt(from) < b.rows.len);
        assert(@backingInt(to) < b.rows.len);
        try b.edges.append(b.arena, .{ .from = from, .tag = tag, .to = to });
    }

    /// A second call with the same (from, tag) appends to the first's list.
    pub fn list(b: *Builder, from: Obj, tag: u16, members: []const Obj) Error!void {
        assert(@backingInt(from) < b.rows.len);
        for (members) |m| assert(@backingInt(m) < b.rows.len);
        const start: u32 = @intCast(b.members.items.len);
        try b.members.appendSlice(b.arena, members);
        try b.lists.append(b.arena, .{ .from = from, .tag = tag, .members = .{ .start = start, .len = @intCast(members.len) } });
    }

    pub fn prop(b: *Builder, of: Obj, key: u16, value: i32) Error!void {
        assert(@backingInt(of) < b.rows.len);
        try b.props.append(b.arena, .{ .of = of, .key = key, .val = @bitCast(value) });
    }

    pub fn strProp(b: *Builder, of: Obj, key: u16, value: Str) Error!void {
        assert(@backingInt(of) < b.rows.len);
        try b.props.append(b.arena, .{ .of = of, .key = key, .val = @backingInt(value) });
    }

    /// A folded value's `consts` row. Asserts the planes are as wide as each other.
    pub fn constant(b: *Builder, ty: u32, v: []const u64, x: []const u64) Error!u32 {
        assert(v.len == x.len);
        const start: u32 = @intCast(b.const_words.items.len);
        try b.const_words.appendSlice(b.arena, v);
        try b.const_words.appendSlice(b.arena, x);
        try b.consts.append(b.arena, .{ .ty = ty, .words = .{ .start = start, .len = @intCast(2 * v.len) } });
        return @intCast(b.consts.items.len - 1);
    }

    pub fn sel(b: *Builder, s: Sel) Error!u32 {
        assert(s.width != 0);
        try b.sels.append(b.arena, s);
        return @intCast(b.sels.items.len - 1);
    }

    pub fn branch(b: *Builder, br: Branch) Error!u32 {
        try b.branches.append(b.arena, br);
        return @intCast(b.branches.items.len - 1);
    }

    /// Row `of`'s source location; at most one per row.
    pub fn line(b: *Builder, of: Obj, file: Str, line_no: u32) Error!void {
        assert(@backingInt(of) < b.rows.len);
        try b.lines.append(b.arena, .{ .obj = of, .file = file, .no = line_no });
    }

    /// `finish` enters (rows.scope[of], rows.name[of]) -> of in the name index.
    pub fn nameable(b: *Builder, of: Obj) Error!void {
        assert(@backingInt(of) < b.rows.len);
        assert(b.rows.items(.name)[@backingInt(of)] != .empty);
        try b.names.append(b.arena, of);
    }

    pub const Sets = struct {
        n_modules: u32,
        top: []const Obj,
        disciplines: []const Obj = &.{},
        natures: []const Obj = &.{},
        udp_defns: []const Obj = &.{},
        finest: i8 = 0,
        search_up: bool,
        analog: bool = false,
        protected_file: Str = .empty,
    };

    /// The frozen table: every edge, list and prop grouped per row in
    /// emission order, the lines and names sorted. The builder is spent.
    pub fn finish(b: *Builder, sets: Sets) Error!Table {
        if (b.strings.items.len == 0) try b.strings.append(b.arena, 0);
        const n: u32 = @intCast(b.rows.len);
        assert(sets.n_modules <= n);
        const a = b.arena;

        // Edges and props: a stable counting sort by row.
        const edge_start = try a.alloc(u32, n + 1);
        const edge_tag = try a.alloc(u16, b.edges.items.len);
        const edge_to = try a.alloc(Obj, b.edges.items.len);
        countStarts(edge_start, b.edges.items, "from");
        const fill = try a.dupe(u32, edge_start[0..n]);
        for (b.edges.items) |e| {
            const at = &fill[@backingInt(e.from)];
            edge_tag[at.*] = e.tag;
            edge_to[at.*] = e.to;
            at.* += 1;
        }
        const prop_start = try a.alloc(u32, n + 1);
        const prop_key = try a.alloc(u16, b.props.items.len);
        const prop_val = try a.alloc(u32, b.props.items.len);
        countStarts(prop_start, b.props.items, "of");
        @memcpy(fill, prop_start[0..n]);
        for (b.props.items) |p| {
            const at = &fill[@backingInt(p.of)];
            prop_key[at.*] = p.key;
            prop_val[at.*] = p.val;
            at.* += 1;
        }

        // Lists: grouped per row, then one span per distinct tag, the
        // calls with that tag concatenated in call order.
        const by_row = try a.alloc(u32, b.lists.items.len);
        const call_start = try a.alloc(u32, n + 1);
        countStarts(call_start, b.lists.items, "from");
        @memcpy(fill, call_start[0..n]);
        for (b.lists.items, 0..) |l, i| {
            const at = &fill[@backingInt(l.from)];
            by_row[at.*] = @intCast(i);
            at.* += 1;
        }
        const list_start = try a.alloc(u32, n + 1);
        var list_tag: std.ArrayList(u16) = .empty;
        var list_span: std.ArrayList(Span) = .empty;
        const items = try a.alloc(Obj, b.members.items.len);
        var placed: u32 = 0;
        for (0..n) |r| {
            list_start[r] = @intCast(list_tag.items.len);
            const calls = by_row[call_start[r]..call_start[r + 1]];
            for (calls, 0..) |c, ci| {
                const tag = b.lists.items[c].tag;
                const seen = for (calls[0..ci]) |e| {
                    if (b.lists.items[e].tag == tag) break true;
                } else false;
                if (seen) continue;
                const start = placed;
                for (calls[ci..]) |e| if (b.lists.items[e].tag == tag) {
                    const m = b.lists.items[e].members;
                    @memcpy(items[placed..][0..m.len], b.members.items[m.start..][0..m.len]);
                    placed += m.len;
                };
                try list_tag.append(a, tag);
                try list_span.append(a, .{ .start = start, .len = placed - start });
            }
        }
        list_start[n] = @intCast(list_tag.items.len);
        assert(placed == items.len);

        // Lines, by row; names, by (scope, bytes).
        const Ln = @TypeOf(b.lines.items[0]);
        std.mem.sort(Ln, b.lines.items, {}, struct {
            fn lt(_: void, x: Ln, y: Ln) bool {
                return @backingInt(x.obj) < @backingInt(y.obj);
            }
        }.lt);
        const line_obj = try a.alloc(Obj, b.lines.items.len);
        const line_file = try a.alloc(Str, b.lines.items.len);
        const line_no = try a.alloc(u32, b.lines.items.len);
        for (b.lines.items, line_obj, line_file, line_no) |l, *o, *f, *no| {
            o.* = l.obj;
            f.* = l.file;
            no.* = l.no;
        }
        const scopes = b.rows.items(.scope);
        const row_names = b.rows.items(.name);
        const NameCtx = struct {
            scopes: []const Obj,
            names: []const Str,
            strings: []const u8,
            fn lt(c: @This(), x: Obj, y: Obj) bool {
                const sx = @backingInt(c.scopes[@backingInt(x)]);
                const sy = @backingInt(c.scopes[@backingInt(y)]);
                if (sx != sy) return sx < sy;
                return std.mem.lessThan(u8, cstr(c.strings, c.names[@backingInt(x)]), cstr(c.strings, c.names[@backingInt(y)]));
            }
        };
        std.mem.sort(Obj, b.names.items, NameCtx{ .scopes = scopes, .names = row_names, .strings = b.strings.items }, NameCtx.lt);
        const name_scope = try a.alloc(Obj, b.names.items.len);
        const name_str = try a.alloc(Str, b.names.items.len);
        for (b.names.items, name_scope, name_str) |o, *sc, *st| {
            sc.* = scopes[@backingInt(o)];
            st.* = row_names[@backingInt(o)];
        }

        const t: Table = .{
            .rows = b.rows.slice(),
            .n_modules = sets.n_modules,
            .edge_start = edge_start,
            .edge_tag = edge_tag,
            .edge_to = edge_to,
            .list_start = list_start,
            .list_tag = list_tag.items,
            .list_span = list_span.items,
            .items = items,
            .prop_start = prop_start,
            .prop_key = prop_key,
            .prop_val = prop_val,
            .strings = b.strings.items,
            .consts = b.consts.items,
            .const_words = b.const_words.items,
            .sels = b.sels.items,
            .branches = b.branches.items,
            .line_obj = line_obj,
            .line_file = line_file,
            .line_no = line_no,
            .protected_file = sets.protected_file,
            .name_scope = name_scope,
            .name_str = name_str,
            .name_obj = b.names.items,
            .analog = sets.analog,
            .top = sets.top,
            .disciplines = sets.disciplines,
            .natures = sets.natures,
            .udp_defns = sets.udp_defns,
            .finest = sets.finest,
            .search_up = sets.search_up,
        };
        t.verify();
        return t;
    }

    /// `start[r]`: the first index of row r's entries once grouped by
    /// `field` (stable); `start[n]` the count.
    fn countStarts(start: []u32, entries: anytype, comptime field: []const u8) void {
        @memset(start, 0);
        for (entries) |e| start[@backingInt(@field(e, field)) + 1] += 1;
        for (1..start.len) |r| start[r] += start[r - 1];
        assert(start[start.len - 1] == entries.len);
    }
};

/// Annex G's vpiModule (vpi_user.h; this module imports nothing, and
/// `user.zig`'s test holds the header's numbers).
const vpi_module: u16 = 32;

const Table = @This();

/// Asserts every invariant (offsets monotone, every Obj < rows.len, per-row caps,
/// rows[0..n_modules) all vpiModule, `line_obj` sorted, the name index sorted and free of
/// duplicate keys, strings[0] == 0). `session.open` calls it.
pub fn verify(t: *const Table) void {
    const n = t.rows.len;
    assert(n <= objects_max);
    assert(t.strings.len != 0);
    assert(t.strings[0] == 0);
    assert(t.n_modules <= n);
    for (t.rows.items(.vtype)[0..t.n_modules]) |v| assert(v == vpi_module);
    for (t.rows.items(.scope)) |s| assert(s == .none or @backingInt(s) < n);
    for (t.rows.items(.name)) |s| assert(@backingInt(s) < t.strings.len);
    for ([_][]const u32{ t.edge_start, t.prop_start, t.list_start }) |start| {
        assert(start.len == n + 1);
        assert(start[0] == 0);
        for (start[1..], start[0..n]) |hi, lo| assert(lo <= hi);
    }
    for (0..n) |r| assert(t.edge_start[r + 1] - t.edge_start[r] <= edges_per_row_max);
    for (0..n) |r| assert(t.prop_start[r + 1] - t.prop_start[r] <= props_per_row_max);
    assert(t.edge_start[n] == t.edge_to.len);
    assert(t.prop_start[n] == t.prop_val.len);
    assert(t.list_start[n] == t.list_span.len);
    for (t.edge_to) |o| assert(@backingInt(o) < n);
    for (t.items) |o| assert(@backingInt(o) < n);
    for (t.list_span) |s| assert(s.start + s.len <= t.items.len);
    for (t.line_obj, 0..) |o, i| {
        assert(@backingInt(o) < n);
        if (i != 0) assert(@backingInt(t.line_obj[i - 1]) < @backingInt(o));
    }
    for (t.name_obj, t.name_scope, t.name_str, 0..) |o, sc, st, i| {
        assert(@backingInt(o) < n);
        assert(t.rows.items(.scope)[@backingInt(o)] == sc);
        if (i == 0) continue;
        const ps = @backingInt(t.name_scope[i - 1]);
        assert(ps <= @backingInt(sc));
        if (ps == @backingInt(sc)) assert(std.mem.lessThan(u8, t.string(t.name_str[i - 1]), t.string(st)));
    }
    for (t.top) |o| assert(@backingInt(o) < n);
}

/// The object named `name` directly in `scope` (`.none`: a top module), or
/// `.none` when absent. A binary search.
pub fn byName(t: *const Table, scope: Obj, name: []const u8) Obj {
    var lo: usize = 0;
    var hi: usize = t.name_obj.len;
    while (lo < hi) {
        const mid = lo + (hi - lo) / 2;
        const ms = @backingInt(t.name_scope[mid]);
        const order = if (ms != @backingInt(scope))
            std.math.order(ms, @backingInt(scope))
        else
            std.mem.order(u8, t.string(t.name_str[mid]), name);
        switch (order) {
            .eq => return t.name_obj[mid],
            .lt => lo = mid + 1,
            .gt => hi = mid,
        }
    }
    assert(lo == hi);
    return .none;
}

/// Whether `o`'s source is a §28 envelope's cleartext.
pub fn isProtected(t: *const Table, o: Obj) bool {
    if (t.protected_file == .empty) return false;
    const l = t.lineOf(o) orelse return false;
    return l.file == t.protected_file;
}

/// The first edge of `o` tagged `tag`, or `.none`.
pub fn edgeTo(t: *const Table, o: Obj, tag: u16) Obj {
    const r = @backingInt(o);
    assert(r < t.rows.len);
    for (t.edge_start[r]..t.edge_start[r + 1]) |i| if (t.edge_tag[i] == tag) return t.edge_to[i];
    return .none;
}

/// `o`'s list tagged `tag`, empty when it has none.
pub fn listOf(t: *const Table, o: Obj, tag: u16) []const Obj {
    const r = @backingInt(o);
    assert(r < t.rows.len);
    for (t.list_start[r]..t.list_start[r + 1]) |i| if (t.list_tag[i] == tag) {
        const s = t.list_span[i];
        return t.items[s.start..][0..s.len];
    };
    return &.{};
}

/// Whether `o` has a list tagged `tag`: an empty list that exists differs from none.
pub fn hasList(t: *const Table, o: Obj, tag: u16) bool {
    const r = @backingInt(o);
    assert(r < t.rows.len);
    return std.mem.findScalar(u16, t.list_tag[t.list_start[r]..t.list_start[r + 1]], tag) != null;
}

/// `o`'s property `key`, the first one written, or null.
pub fn propOf(t: *const Table, o: Obj, key: u16) ?u32 {
    const r = @backingInt(o);
    assert(r < t.rows.len);
    for (t.prop_start[r]..t.prop_start[r + 1]) |i| if (t.prop_key[i] == key) return t.prop_val[i];
    return null;
}

pub fn string(t: *const Table, s: Str) [:0]const u8 {
    assert(@backingInt(s) < t.strings.len);
    return cstr(t.strings, s);
}

/// `o`'s source location, or null when it has none.
pub fn lineOf(t: *const Table, o: Obj) ?Line {
    const i = std.sort.binarySearch(Obj, t.line_obj, o, struct {
        fn order(key: Obj, item: Obj) std.math.Order {
            return std.math.order(@backingInt(key), @backingInt(item));
        }
    }.order) orelse return null;
    return .{ .file = t.line_file[i], .line = t.line_no[i] };
}

/// The vpiModule of `o`: the first vpiModule row up its scope chain, or
/// `.none` for a top module. Bounded by rows.len.
pub fn moduleOf(t: *const Table, o: Obj) Obj {
    const scopes = t.rows.items(.scope);
    const types = t.rows.items(.vtype);
    var at = scopes[@backingInt(o)];
    for (0..t.rows.len) |_| {
        if (at == .none or types[@backingInt(at)] == vpi_module) return at;
        at = scopes[@backingInt(at)];
    }
    unreachable; // a scope chain longer than the table is a cycle
}

// ---- private ----

fn cstr(strings: []const u8, s: Str) [:0]const u8 {
    return std.mem.sliceTo(@as([*:0]const u8, @ptrCast(strings[@backingInt(s)..].ptr)), 0);
}

test "Builder: rows, edges, lists and props come back grouped per row in emission order" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    var b: Builder = .init(arena_state.allocator());
    const top_name = try b.str("top");
    try std.testing.expectEqual(top_name, try b.str("top"));
    try std.testing.expectEqual(Str.empty, try b.str(""));
    const m = try b.row(.{ .vtype = vpi_module, .class = .scope, .scope = .none, .name = top_name, .size = 0, .payload = 0 });
    const a = try b.row(.{ .vtype = 36, .class = .slot, .scope = m, .name = try b.str("a"), .size = 1, .payload = 0 });
    const c = try b.row(.{ .vtype = 36, .class = .slot, .scope = m, .name = try b.str("c"), .size = 4, .payload = 1 });
    const anon = try b.row(.{ .vtype = 7, .class = .expr, .scope = m, .name = .empty, .size = 1, .payload = 0 });
    // Out of row order, and a list in two calls.
    try b.list(m, 36, &.{c});
    try b.edge(c, 32, m);
    try b.prop(a, 1, -7);
    try b.list(m, 7, &.{});
    try b.edge(a, 32, m);
    try b.list(m, 36, &.{a});
    try b.edge(a, 99, c);
    try b.prop(a, 2, 3);
    try b.line(c, top_name, 9);
    try b.line(a, top_name, 4);
    try b.nameable(c);
    try b.nameable(m);
    try b.nameable(a);
    const t = try b.finish(.{ .n_modules = 1, .top = &.{m}, .search_up = false });
    t.verify();
    try std.testing.expectEqualSlices(Obj, &.{ c, a }, t.listOf(m, 36));
    try std.testing.expect(t.hasList(m, 7));
    try std.testing.expectEqual(@as(usize, 0), t.listOf(m, 7).len);
    try std.testing.expect(!t.hasList(m, 8));
    try std.testing.expectEqual(m, t.edgeTo(a, 32));
    try std.testing.expectEqual(c, t.edgeTo(a, 99));
    try std.testing.expectEqual(Obj.none, t.edgeTo(anon, 32));
    try std.testing.expectEqual(@as(?u32, @bitCast(@as(i32, -7))), t.propOf(a, 1));
    try std.testing.expectEqual(@as(?u32, 3), t.propOf(a, 2));
    try std.testing.expectEqual(@as(?u32, null), t.propOf(c, 1));
    try std.testing.expectEqual(@as(u32, 9), t.lineOf(c).?.line);
    try std.testing.expectEqual(@as(?Line, null), t.lineOf(m));
    try std.testing.expectEqualStrings("top", t.string(t.lineOf(a).?.file));
    // byName finds each nameable row and nothing else.
    try std.testing.expectEqual(m, t.byName(.none, "top"));
    try std.testing.expectEqual(a, t.byName(m, "a"));
    try std.testing.expectEqual(c, t.byName(m, "c"));
    try std.testing.expectEqual(Obj.none, t.byName(m, "b"));
    try std.testing.expectEqual(Obj.none, t.byName(.none, "a"));
    try std.testing.expectEqual(m, t.moduleOf(c));
    try std.testing.expectEqual(Obj.none, t.moduleOf(m));
    try std.testing.expect(!t.isProtected(a));
}
