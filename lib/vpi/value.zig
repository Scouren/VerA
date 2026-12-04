//! §12.16 vpi_get_value: a `Table` row's live value in the format asked
//! (Table 12-4). The bits come by the row's class: a slot's planes in the
//! run's state, a select's bits of its slot, a folded constant, an
//! expression row evaluated now (IEEE 1364-2005 §26.6.19(e)). The text is
//! value_text.zig's; every answer lives in a static buffer (`Store`) until
//! the next call.
//! Cites: VAMS-2023 §12.16; IEEE 1364-2005 §27.14.
//!
//! Contents:
//! - `pub const Store`, `pub var get_store`, `pub var cb_store`
//! - `pub fn read(o: Table.Obj, v: *abi.Value, st: *Store) void`
//! - `pub fn planesOf(t: *const Table, o: Table.Obj, a: Allocator) ?Source`
//! - `pub const Source`
//! - `pub fn reset() void`
//! - `pub fn vpi_get_value(obj: abi.vpiHandle, value_p: ?*abi.Value) void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");
const analog_call = @import("analog_call.zig");
const property = @import("property.zig");
const value_text = @import("value_text.zig");
const systf = @import("systf.zig");
const Bits = value_text.Bits;
const Program = std_sim.Program;
const Obj = Table.Obj;
const Value = abi.Value;
const Bit = std_sim.logic.Bit;

/// §12.16's static answer of one reader (a get, or a callback's value).
pub const Store = struct {
    str: std.ArrayList(u8) = .empty,
    vec: std.ArrayList(abi.VecVal) = .empty,
    time: abi.Time = std.mem.zeroes(abi.Time),

    pub fn clear(st: *Store, gpa: Allocator) void {
        st.str.clearAndFree(gpa);
        st.vec.clearAndFree(gpa);
    }
};

pub var get_store: Store = .{};
pub var cb_store: Store = .{};

/// Where a row's value comes from.
pub const Source = union(enum) {
    bits: Bits,
    real: f64,
};

/// `session.close`: the answer buffers.
pub fn reset() void {
    get_store.clear(session.s.gpa);
    cb_store.clear(session.s.gpa);
}

/// Reads row `o`'s value into `v` in `v.format`, the error recorded on a
/// refusal.
pub fn read(o: Obj, v: *Value, st: *Store) void {
    const t = session.s.table.?;
    const gpa = session.s.gpa;
    const vtype: c_int = t.rows.items(.vtype)[@backingInt(o)];
    var buf: [property.name_buf_len]u8 = undefined;
    if (vtype == user.vpiNamedEvent) {
        status.fail("NOVALUE", "vpi_get_value: `{s}` is a named event, which has no value", .{property.fullName(&buf, t, o)});
        return;
    }
    // §26.6.14/§27.14 a table entry: its decompiled symbols.
    if (vtype == user.vpiTableEntry) return tableEntry(t, o, v, st);
    if (v.format == user.vpiStrengthVal) return strength(t, o, v);
    var scratch: std.heap.ArenaAllocator = .init(gpa);
    defer scratch.deinit();
    const src = planesOf(t, o, scratch.allocator()) orelse if (analog_call.argValue(o)) |f| Source{ .real = f } else {
        if (status.vpi_chk_error(null) == 0) status.fail("NOVALUE", "vpi_get_value: `{s}` has no value this process can read", .{property.fullName(&buf, t, o)});
        return;
    };
    if (v.format == user.vpiObjTypeVal) v.format = switch (src) {
        .real => user.vpiRealVal,
        // §12.16: "For an integer, vpiIntVal ... For a scalar, vpiScalarVal
        // ... For a time variable, vpiTimeVal ... For a vector, vpiVectorVal".
        .bits => |b| if (vtype == user.vpiIntegerVar or vtype == user.vpiConstant) user.vpiIntVal else if (vtype == user.vpiTimeVar) user.vpiTimeVal else if (b.width == 1) user.vpiScalarVal else user.vpiVectorVal,
    };
    formatInto(gpa, src, v, st) catch {
        status.fail("NOMEM", "vpi_get_value: out of memory", .{});
    };
}

/// Row `o`'s value now, by its class; null when it has none (the error
/// recorded when the reason is not "no value at all").
pub fn planesOf(t: *const Table, o: Obj, a: Allocator) ?Source {
    const r = @backingInt(o);
    const payload = t.rows.items(.payload)[r];
    switch (t.rows.items(.class)[r]) {
        .slot => {
            const st = session.s.state orelse return null;
            const sl = st.p.slots.get(payload);
            const n = Program.words(sl.ty.width);
            if (sl.ty.real) return .{ .real = @bitCast(st.v[sl.word]) };
            return .{ .bits = .{ .width = sl.ty.width, .val = st.v[sl.word..][0..n], .unk = st.x[sl.word..][0..n], .signed = sl.ty.signed } };
        },
        .select => {
            const st = session.s.state orelse return null;
            const s = t.sels[payload];
            const sl = st.p.slots.get(s.slot);
            const n = Program.words(s.width);
            const planes = a.alloc(u64, 2 * n) catch return oomNull();
            @memset(planes, 0);
            const src_n = Program.words(sl.ty.width);
            for (0..s.width) |i| {
                const from = s.lo + @as(u32, @intCast(i));
                if (from >= sl.ty.width) break;
                const vb = (st.v[sl.word..][0..src_n][from / 64] >> @truncate(from)) & 1;
                const ub = (st.x[sl.word..][0..src_n][from / 64] >> @truncate(from)) & 1;
                planes[i / 64] |= vb << @truncate(i);
                planes[n + i / 64] |= ub << @truncate(i);
            }
            return .{ .bits = .{ .width = s.width, .val = planes[0..n], .unk = planes[n..], .signed = false } };
        },
        .constant => {
            const c = t.consts[payload];
            const ty: Program.Ty = @bitCast(c.ty);
            const words = t.const_words[c.words.start..][0..c.words.len];
            const n = words.len / 2;
            if (ty.real) return .{ .real = @bitCast(words[0]) };
            return .{ .bits = .{ .width = ty.width, .val = words[0..n], .unk = words[n..], .signed = ty.signed } };
        },
        .expr => {
            const st = session.s.state orelse return null;
            const ty = st.p.exprs.items(.ty)[payload];
            if (ty.real) return .{ .real = std_sim.eval.real(st, a, payload) catch return evalFail() };
            const lit = std_sim.eval.eval(st, a, payload) catch return evalFail();
            return .{ .bits = .{ .width = lit.width, .val = lit.values(), .unk = lit.unknowns(), .signed = lit.signed } };
        },
        .systf => return systf.callValue(o, a),
        // IEEE 1364-2005 §26.6.24 a continuous assignment: what its driver drives now.
        .driver => {
            const st = session.s.state orelse return null;
            const lit = std_sim.resolve.current(st, payload);
            return .{ .bits = .{ .width = lit.width, .val = lit.values(), .unk = lit.unknowns(), .signed = false } };
        },
        .none, .scope, .stmt, .process, .sub, .tran, .path, .check, .node, .branch, .quantity => return null,
    }
}

/// "shall retrieve the simulation value of an object ... in the format
/// given by value_p".
pub export fn vpi_get_value(obj: abi.vpiHandle, value_p: ?*Value) void {
    if (status.refused("vpi_get_value")) return;
    const v = value_p orelse {
        status.fail("BADVALUE", "vpi_get_value: value_p is NULL", .{});
        return;
    };
    // §12.22.1 a derivative object reads back what calltf put on it.
    if (analog_call.asDeriv(obj)) |dv| {
        v.format = user.vpiRealVal;
        v.value.real = dv.value;
        return;
    }
    var o = Handles.asObject(obj) orelse {
        status.fail("BADHANDLE", "vpi_get_value: that handle is not an object with a value", .{});
        return;
    };
    const t = session.s.table.?;
    // IEEE 1364-2005 §26.6.13: a prim term's value is its terminal's.
    if (t.rows.items(.vtype)[@backingInt(o)] == user.vpiPrimTerm) {
        o = t.edgeTo(o, @intCast(user.vpiExpr));
        if (o == .none) {
            status.fail("NOVALUE", "vpi_get_value: that terminal's expression is not one this model holds", .{});
            return;
        }
    }
    read(o, v, &get_store);
}

// ---- private ----

fn oomNull() ?Source {
    status.fail("NOMEM", "vpi_get_value: out of memory", .{});
    return null;
}

fn evalFail() ?Source {
    status.fail("EXPREVAL", "vpi_get_value: cannot evaluate this digital expression", .{});
    return null;
}

fn strength(t: *const Table, o: Obj, v: *Value) void {
    const out = v.value.strength orelse {
        status.fail("BADVALUE", "vpi_get_value: vpiStrengthVal with a NULL strength array", .{});
        return;
    };
    const r = @backingInt(o);
    const st = session.s.state;
    const vtype: c_int = t.rows.items(.vtype)[r];
    const slot = t.rows.items(.payload)[r];
    if (st == null or t.rows.items(.class)[r] != .slot or vtype == user.vpiNet or vtype == user.vpiRealVar or st.?.p.slots.items(.ty)[slot].real) {
        status.fail("BADFORMAT", "vpi_get_value: vpiStrengthVal is answered for a reg or integer variable only", .{});
        return;
    }
    const sl = st.?.p.slots.get(slot);
    const n = Program.words(sl.ty.width);
    const b: Bits = .{ .width = sl.ty.width, .val = st.?.v[sl.word..][0..n], .unk = st.?.x[sl.word..][0..n], .signed = sl.ty.signed };
    const bits: [*]abi.StrengthVal = @ptrCast(out);
    for (0..b.width) |i| bits[i] = .{ .logic = scalar(b.bit(@intCast(i))), .s0 = user.vpiStrongDrive, .s1 = user.vpiStrongDrive };
}

fn scalar(b: Bit) c_int {
    return switch (b) {
        .zero => user.vpi0,
        .one => user.vpi1,
        .z => user.vpiZ,
        .x => user.vpiX,
    };
}

var const_word: [2]u64 = undefined;

fn constBits(i: i64) Bits {
    const_word = .{ @bitCast(i), 0 };
    return .{ .width = 32, .val = const_word[0..1], .unk = const_word[1..2], .signed = true };
}

fn formatInto(gpa: Allocator, src: Source, v: *Value, st: *Store) Allocator.Error!void {
    assert(v.format != user.vpiObjTypeVal); // `read` resolved it
    switch (v.format) {
        user.vpiSuppressVal => {},
        user.vpiBinStrVal, user.vpiOctStrVal, user.vpiHexStrVal, user.vpiDecStrVal, user.vpiStringVal => {
            st.str.clearRetainingCapacity();
            switch (src) {
                .bits => |b| try value_text.radixString(gpa, &st.str, b, v.format),
                .real => |f| {
                    // NOTE to Table 12-4: a real is rounded to an integer
                    // before any format but vpiRealVal.
                    if (v.format == user.vpiStringVal) {
                        try st.str.print(gpa, "{d}", .{f});
                    } else try value_text.radixString(gpa, &st.str, constBits(value_text.roundAway(f)), v.format);
                },
            }
            try st.str.append(gpa, 0);
            v.value.str = st.str.items.ptr;
        },
        user.vpiScalarVal => switch (src) {
            .bits => |b| v.value.scalar = scalar(b.bit(0)),
            .real => return badFormat(v.format, "non-bit"),
        },
        user.vpiIntVal => v.value.integer = switch (src) {
            .bits => |b| @bitCast(@as(u32, @truncate(b.low64()))),
            .real => |f| @truncate(value_text.roundAway(f)),
        },
        user.vpiRealVal => v.value.real = switch (src) {
            .bits => |b| value_text.toReal(b),
            .real => |f| f,
        },
        user.vpiVectorVal => {
            const b = switch (src) {
                .bits => |b| b,
                .real => |f| constBits(value_text.roundAway(f)),
            };
            const n = (b.width + 31) / 32;
            st.vec.clearRetainingCapacity();
            try st.vec.ensureTotalCapacity(gpa, n);
            for (0..n) |k| {
                const w = k / 2;
                const shift: u6 = if (k % 2 == 0) 0 else 32;
                var a: u32 = @truncate(b.val[w] >> shift);
                var u: u32 = @truncate(b.unk[w] >> shift);
                // Bits past the object's width are not part of it.
                const top = b.width - @as(u32, @intCast(k)) * 32;
                if (top < 32) {
                    const m = (@as(u32, 1) << @intCast(top)) - 1;
                    a &= m;
                    u &= m;
                }
                st.vec.appendAssumeCapacity(.{ .aval = @bitCast(a), .bval = @bitCast(u) });
            }
            v.value.vector = st.vec.items.ptr;
        },
        user.vpiTimeVal => {
            const b = switch (src) {
                .bits => |b| b,
                .real => return badFormat(v.format, "non-bit"),
            };
            const x = b.low64();
            st.time = .{ .type = user.vpiSimTime, .high = @truncate(x >> 32), .low = @truncate(x), .real = 0 };
            v.value.time = &st.time;
        },
        else => return badFormat(v.format, "any"),
    }
}

/// A table entry's value: its symbols as a string (vpiStringVal), or IEEE
/// 1364-2005 §27.14's vector of two-byte ASCII symbols, four per vecval
/// (first in aval's high half, then its low half, then bval's).
fn tableEntry(t: *const Table, o: Obj, v: *Value, st: *Store) void {
    const gpa = session.s.gpa;
    const text = t.string(@fromBackingInt(t.propOf(o, Table.k.str_bit | Table.k.entry_text) orelse 0));
    if (v.format == user.vpiObjTypeVal) v.format = user.vpiStringVal;
    switch (v.format) {
        user.vpiStringVal => {
            st.str.clearRetainingCapacity();
            st.str.appendSlice(gpa, text) catch return noMem();
            st.str.append(gpa, 0) catch return noMem();
            v.value.str = st.str.items.ptr;
        },
        user.vpiVectorVal => {
            st.vec.clearRetainingCapacity();
            var i: usize = 0;
            var n: usize = 0;
            while (i < text.len) {
                const c = text[i];
                if (c == ' ' or c == '\t' or c == ':') {
                    i += 1;
                    continue;
                }
                const symbol: u32 = if (c == '(' and i + 3 < text.len) (@as(u32, text[i + 1]) << 8) | text[i + 2] else @as(u32, c) << 8;
                i += if (c == '(') @as(usize, 4) else 1;
                if (n % 4 == 0) st.vec.append(gpa, .{ .aval = 0, .bval = 0 }) catch return noMem();
                const row = &st.vec.items[n / 4];
                const word = if (n % 4 < 2) &row.aval else &row.bval;
                const shift: u5 = if (n % 2 == 0) 16 else 0;
                word.* = @bitCast(@as(u32, @bitCast(word.*)) | (symbol << shift));
                n += 1;
            }
            v.value.vector = st.vec.items.ptr;
        },
        else => badFormat(v.format, "string"),
    }
}

fn noMem() void {
    status.fail("NOMEM", "vpi_get_value: out of memory", .{});
}

fn badFormat(format: c_int, what: []const u8) void {
    status.fail("BADFORMAT", "value format {d} is not answered for a {s} value", .{ format, what });
}

test "Table 12-4 vpiIntVal: x/z read as 0, a signed value sign-extends from its width" {
    const gpa = std.testing.allocator;
    var st: Store = .{};
    defer st.clear(gpa);
    var v: Value = std.mem.zeroes(Value);
    v.format = user.vpiIntVal;
    const val = [1]u64{0b1010};
    const known = [1]u64{0};
    const x1 = [1]u64{0b0010};
    try formatInto(gpa, .{ .bits = .{ .width = 4, .val = &val, .unk = &known, .signed = true } }, &v, &st);
    try std.testing.expectEqual(@as(c_int, -6), v.value.integer);
    try formatInto(gpa, .{ .bits = .{ .width = 4, .val = &val, .unk = &known, .signed = false } }, &v, &st);
    try std.testing.expectEqual(@as(c_int, 10), v.value.integer);
    try formatInto(gpa, .{ .bits = .{ .width = 4, .val = &val, .unk = &x1, .signed = true } }, &v, &st);
    try std.testing.expectEqual(@as(c_int, -8), v.value.integer);
}

test "Table 12-4 vpiVectorVal: 32-bit words, bits past the width cleared" {
    const gpa = std.testing.allocator;
    var st: Store = .{};
    defer st.clear(gpa);
    var v: Value = std.mem.zeroes(Value);
    v.format = user.vpiVectorVal;
    const val = [1]u64{std.math.maxInt(u64)};
    const unk = [1]u64{0};
    try formatInto(gpa, .{ .bits = .{ .width = 36, .val = &val, .unk = &unk, .signed = false } }, &v, &st);
    try std.testing.expectEqual(@as(usize, 2), st.vec.items.len);
    try std.testing.expectEqual(@as(c_int, -1), v.value.vector[0].aval);
    try std.testing.expectEqual(@as(c_int, 0xF), v.value.vector[1].aval);
}
