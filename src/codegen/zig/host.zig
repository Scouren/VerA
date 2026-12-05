//! The OSDI host's tables as data: what `lib/osdi_dyn` otherwise derives
//! at compile time from the device (by scanning `jac_pattern` and
//! reflecting on `Model`), written once from this backend's own tables,
//! the stamp plan's per-row patterns, `Air.Device.params` and `.aliases`. Six
//! declarations, each optional in the contract (a host that does not read
//! them is unaffected): `osdi_entries` (the Jacobian entry table: row,
//! column, 1 resistive | 2 reactive), `osdi_param_fields` and
//! `osdi_param_kinds` (the §3.4 parameter list: `Model` field, 0 real,
//! 1 integer or 2 string), and the descriptor's parameter records in compact form,
//! `osdi_param_names` (every C name NUL-terminated, end to end),
//! `osdi_param_name_at` (where record `i`'s starts) and
//! `osdi_param_flags` (its OSDI type and kind bits). `lib/osdi_dyn`
//! compares them with the derived ones in a Debug build
//! (`Library(D).literal_error`).
//! Cites: VAMS-2023 §3.4 (parameters), §5.6 (the Jacobian), §6.3.6
//! (`$mfactor`); OpenVAF-Reloaded `osdi_0_4.h` (`PARA_TY_*`,
//! `PARA_KIND_INST`, `JACOBIAN_ENTRY_*`).
//!
//! Contents:
//! - `pub fn genTables(dg: *DeclGen, w: *std.Io.Writer, p: *const stamps.Plan) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const InternPool = @import("intern_pool");
const DeclGen = @import("DeclGen.zig");
const Liveness = @import("Liveness.zig");
const stamps = @import("stamps.zig");
const Ident = @import("Ident.zig");

/// `osdi_0_4.h` `PARA_TY_REAL`, `PARA_TY_INT`, `PARA_TY_STR`, `PARA_KIND_INST`.
const para_ty_real: u32 = 0;
const para_ty_int: u32 = 1;
const para_ty_str: u32 = 2;
const para_kind_inst: u32 = 1 << 30;
/// An `osdi_entries` flag: the entry has a reactive half.
const entry_react: u16 = 2;
/// Values per line of the number tables.
const per_line: u32 = 24;

/// Writes the six declarations of the device `dg` writes, whose `eval` rows
/// depend on the unknowns `pattern` gives (`stamps.Plan.pattern`, the
/// emitted `jac_pattern`).
///
/// The entries are `lib/osdi_dyn/tables.zig`'s `derived_entries` rule over
/// the tables this backend emits: every (row, column) in `jac_pattern`
/// (resistive) or `q_pattern` (reactive, with a charge site), an
/// `ac_dyn_slots` entry with both halves, less each collapsed short's flow
/// row and column (`collapse_pairs`' `flow_u`). No `jac_const` is emitted;
/// when one is, its entries join here. The parameters: the instance side is
/// the ones the source
/// marks `(* type = "instance" *)` (`instance_params`), or every one when
/// none is marked; `Instance` has `mfactor`, so the records are the
/// instance side, `$mfactor`, then the model side (`osdi_dyn`'s order).
pub fn genTables(dg: *DeclGen, w: *std.Io.Writer, p: *const stamps.Plan) DeclGen.Error!void {
    const n: u32 = @intCast(dg.u_names.len);
    const mw = p.mw;
    assert(p.pattern.len == n * mw);
    assert(n <= std.math.maxInt(u16));
    // `genFacts`' `q_pattern`: each row's charge sites' masks.
    const has_q = dg.device.charge_sites.len != 0;
    const q_pat = try dg.arena.alloc(u64, n * mw);
    @memset(q_pat, 0);
    const sites = dg.device.charge_sites.items(.slot);
    for (p.q) |q| for (q_pat[q.row * mw ..][0..mw], dg.live.mask(@backingInt(sites[q.site])).words) |*o, m| {
        o.* |= m;
    };
    const short = try dg.arena.alloc(bool, n);
    @memset(short, false);
    for (dg.collapse_pairs) |c| short[c.flow_u] = true;
    const dyn_cols = try DeclGen.acDynCols(dg);
    try dg.print(w, "\n/// The host's Jacobian entry table as data, row-major: row, column, flags (1 resistive, 2 reactive).\npub const osdi_entries = [_][3]u16{{\n", .{});
    var entries: u32 = 0;
    for (0..n) |r| {
        if (short[r]) continue;
        const row = p.row(@intCast(r));
        const q_row: Liveness.Mask = .{ .words = q_pat[r * mw ..][0..mw] };
        for (0..n) |c| {
            if (short[c]) continue;
            const dyn = if (dyn_cols) |cols| bit(.{ .words = cols }, c) and bit(row, c) else false;
            const re = bit(row, c) or dyn;
            const react = (has_q and bit(q_row, c)) or dyn;
            if (!re and !react) continue;
            try dg.print(w, "    .{{ {d}, {d}, {d} }},\n", .{ r, c, @as(u16, @intFromBool(re)) | @as(u16, @intFromBool(react)) * entry_react });
            entries += 1;
        }
    }
    try dg.print(w, "}};\n", .{});
    assert(entries <= n * n);
    try genParams(dg, w);
}

// ---- private ----

/// Whether pattern row `row` has unknown `c`: a column past the mask's
/// width is taken as set, as the host reads an emitted row.
fn bit(row: Liveness.Mask, c: usize) bool {
    assert(row.words.len != 0);
    if (c >= 64 * row.words.len) return true;
    return (row.words[c / 64] >> @intCast(c % 64)) & 1 != 0;
}

/// `osdi_param_fields`, `osdi_param_kinds`, `instance_params` and the three
/// record tables.
fn genParams(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    const d = dg.device;
    const np: u32 = @intCast(d.params.len);
    const inst = try instSide(dg);
    // §3.4.7 an aliasparam is a `Model` field after the parameters, a card
    // name of its own (the old device's record, `osdi_dyn`'s `derived_params`).
    const nm: u32 = np + @as(u32, @intCast(d.aliases.len));
    const records: u32 = @intCast(inst.len + 1 + nm);
    if (d.instance_params.items.len != 0) {
        try dg.print(w, "/// The parameters marked `(* type = \"instance\" *)`: an OSDI host lists\n/// only these as instance parameters.\npub const instance_params = [_][]const u8{{\n", .{});
        for (inst) |k| try dg.print(w, "    \"{f}\",\n", .{Ident{ .name = dg.ip.stringToSlice(d.params.items(.name)[k]) }});
        try dg.print(w, "}};\n", .{});
    }
    try dg.print(w, "/// The host's §3.4 parameter list as data: `Model` field, and kind (0 real, 1 integer, 2 string).\npub const osdi_param_fields = [_][]const u8{{\n", .{});
    for (0..nm) |j| try dg.print(w, "    \"{f}\",\n", .{Ident{ .name = modelName(dg, @intCast(j)) }});
    try dg.print(w, "}};\npub const osdi_param_kinds = [_]u8{{", .{});
    for (0..nm) |j| try dg.print(w, "{s}{d},", .{ sep(j), modelKind(dg, @intCast(j)) });
    try dg.print(w, "\n}};\n", .{});

    try dg.print(w, "/// The descriptor's parameter records as data: C names end to end, each record's start, its flags.\npub const osdi_param_names = \"", .{});
    var at: u32 = 0;
    for (0..records) |i| at += try cString(dg, w, recordName(dg, inst, @intCast(i)));
    try dg.print(w, "\";\npub const osdi_param_name_at = [_]u32{{", .{});
    var start: u32 = 0;
    for (0..records) |i| {
        try dg.print(w, "{s}{d},", .{ sep(i), start });
        start += @intCast(recordName(dg, inst, @intCast(i)).len + 1);
    }
    assert(start == at);
    try dg.print(w, "\n}};\npub const osdi_param_flags = [_]u32{{", .{});
    for (0..records) |i| try dg.print(w, "{s}{d},", .{ sep(i), recordFlags(dg, inst, @intCast(i)) });
    try dg.print(w, "\n}};\n", .{});
}

/// The instance side's parameter indices: those `instance_params` names,
/// in parameter order (`osdi_dyn`'s `inst_idx`), or every parameter when
/// none is marked.
fn instSide(dg: *DeclGen) DeclGen.Error![]const u32 {
    const d = dg.device;
    const names = d.params.items(.name);
    var out: std.ArrayList(u32) = .empty;
    for (names, 0..) |n, k| {
        const marked = d.instance_params.items.len == 0 or std.mem.findScalar(InternPool.String, d.instance_params.items, n) != null;
        if (marked) try out.append(dg.arena, @intCast(k));
    }
    assert(out.items.len <= names.len);
    return out.items;
}

/// Model-side parameter `j`'s source name: parameter `j`, then the
/// aliasparams.
fn modelName(dg: *const DeclGen, j: u32) []const u8 {
    const d = dg.device;
    const np: u32 = @intCast(d.params.len);
    assert(j < np + d.aliases.len);
    return dg.ip.stringToSlice(if (j < np) d.params.items(.name)[j] else d.aliases.items(.name)[j - np]);
}

/// Model-side parameter `j`'s OSDI type: an alias's is its original's.
fn modelKind(dg: *const DeclGen, j: u32) u32 {
    const d = dg.device;
    const np: u32 = @intCast(d.params.len);
    assert(j < np + d.aliases.len);
    return kindOf(dg, if (j < np) j else @backingInt(d.aliases.items(.param)[j - np]));
}

/// Record `i`'s C name: instance parameter `inst[i]`, then `$mfactor`, then
/// model-side parameter `i - inst.len - 1`. The source spelling, which is
/// what the host's `cName` recovers from the sanitized field.
fn recordName(dg: *const DeclGen, inst: []const u32, i: u32) []const u8 {
    const ni: u32 = @intCast(inst.len);
    assert(i < ni + 1 + dg.device.params.len + dg.device.aliases.len);
    if (i == ni) return "$mfactor";
    if (i < ni) return dg.ip.stringToSlice(dg.device.params.items(.name)[inst[i]]);
    return modelName(dg, i - ni - 1);
}

/// Record `i`'s flags: its type, and `PARA_KIND_INST` on the instance side.
fn recordFlags(dg: *const DeclGen, inst: []const u32, i: u32) u32 {
    const ni: u32 = @intCast(inst.len);
    assert(i < ni + 1 + dg.device.params.len + dg.device.aliases.len);
    if (i == ni) return para_ty_real | para_kind_inst;
    if (i < ni) return kindOf(dg, inst[i]) | para_kind_inst;
    return modelKind(dg, i - ni - 1);
}

/// The §3.4 parameters: every `Device.params` row, then every §3.4.7
/// `Device.aliases` row, the order `DeclGen.genModel` writes `Model`'s
/// fields in.
fn paramCount(dg: *const DeclGen) u32 {
    return @intCast(dg.device.params.len + dg.device.aliases.len);
}

/// Parameter `k`'s OSDI type, as `genModel` types its field: an `i64`
/// (a derived default of an `integer` parameter, or a folded integer
/// default) is integer, a `[]const u8` (a derived default of a `string`
/// parameter, or a folded string default) string, else real. An alias is
/// typed by its original's declared type alone.
fn kindOf(dg: *const DeclGen, k: u32) u32 {
    const d = dg.device;
    assert(k < paramCount(dg));
    if (k >= d.params.len) return switch (d.params.items(.ty)[@backingInt(d.aliases.items(.param)[k - d.params.len])]) {
        .integer => para_ty_int,
        .string => para_ty_str,
        else => para_ty_real, // else: a real, or one typed by its default
    };
    const def = d.params.items(.default)[k];
    if (def == InternPool.Index.undef or def == .none) return switch (d.params.items(.ty)[k]) {
        .integer => para_ty_int,
        .string => para_ty_str,
        else => para_ty_real, // else: a real, or one typed by its default
    };
    return switch (dg.ip.indexToKey(def)) {
        .int => para_ty_int,
        .str => para_ty_str,
        else => para_ty_real, // else: a float (`genModel` refuses every other key)
    };
}

/// Writes `s` and its NUL as the inside of a Zig string literal; returns
/// the bytes the literal holds.
fn cString(dg: *DeclGen, w: *std.Io.Writer, s: []const u8) DeclGen.Error!u32 {
    for (s) |c| {
        assert(c != 0);
        if (c >= 0x20 and c < 0x7f and c != '"' and c != '\\') try dg.print(w, "{c}", .{c}) else try dg.print(w, "\\x{x:0>2}", .{c});
    }
    try dg.print(w, "\\x00", .{});
    return @intCast(s.len + 1);
}

/// The separator before value `i` of a number table: a new line every
/// `per_line` values.
fn sep(i: usize) []const u8 {
    return if (i % per_line == 0) "\n    " else " ";
}

test bit {
    const one: Liveness.Mask = .{ .words = &.{0b101} };
    try std.testing.expect(bit(one, 0));
    try std.testing.expect(!bit(one, 1));
    try std.testing.expect(bit(one, 2));
    // Past the mask's width, as the host reads `jac_pattern`.
    try std.testing.expect(bit(one, 64));
    // A second word: unknown 64 + k is bit k of word 1.
    const two: Liveness.Mask = .{ .words = &.{ 0, 0b10 } };
    try std.testing.expect(!bit(two, 64));
    try std.testing.expect(bit(two, 65));
    try std.testing.expect(!bit(two, 3));
}
