//! §9.4.3 format strings (the old `analog/format.zig`): a formatting
//! task's operands in, E0810/E0819/E0825/E0826/E0828 out for a conversion
//! its operands cannot pair with, and each integer operand's IEEE 1364
//! width and sign recorded for the formatter: the operand becomes
//! `display$width(value, bits)` (a radix or `%s` conversion) or
//! `display$width(value, bits, signed)` (`%d` and a bare operand's default
//! decimal, IEEE 1364 §17.1.1.3's automatic field).
//! Cites: VAMS-2023 §3.2, §9.4.1, §9.4.2, §9.4.3, §9.4.5, §9.5.2, §9.7.3;
//! IEEE 1364-2005 §5.4.1, §5.5.1, §5.5.2, §17.1.1.2, §17.1.1.3.
//!
//! Contents:
//! - `pub fn operands(s: *Sema, b: *Block, skip: usize, args: []const Inst.Ref, first: usize, vals: []Value, src: Inst.Ref) Allocator.Error!void`
//! - `pub fn skipOf(tag: SysFn.Tag, vals: []const Value) usize`
//! - `pub fn shortfall(vir: *const Vir, args: []const Inst.Ref) ?[2]usize`
//! - `pub fn rangeWidth(s: *Sema, unit: *Unit, range: Vir.Body) Allocator.Error!?u64`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const str_real = @import("std_kernels").printf.str_real;
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const int_sign = @import("sign.zig");
const InternPool = @import("intern_pool");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const SysFn = vams.SysFn;
const Block = Sema.Block;
const Unit = Sema.Unit;
const Value = Sema.Value;

/// One conversion `nextConv` found: its letter, lowercased, whether its
/// flags carried '#', whether anything stood between the `%` and the
/// letter, and the larger of its width and precision (saturating).
const Conv = struct { letter: u8, alt: bool, prefixed: bool = false, field: u64 = 0 };

/// The largest field width or precision a format may write (the old
/// `max_format_field`, VD §7): past it is E0828.
const field_max: u64 = 1 << 30;

/// An integer expression's width in bits (1..64) and sign.
const IntSize = struct { bits: u7, signed: bool };

const one_bit: IntSize = .{ .bits = 1, .signed = false };

/// §3.2's `integer`, and IEEE 1364 Table 5-22's unsized constant.
const integer: IntSize = .{ .bits = 32, .signed = true };

/// The deepest operator nesting `intSize` follows (null past it).
const depth_max: u32 = 1 << 10;

/// §9.4.3 over a formatting task's operands `vals` (the source operands
/// `args`, `.none` a null argument, `args[0]` the call's argument `first`),
/// past its first `skip` (`skipOf`):
/// a format shortfall (E0810), each conversion against its operand's type
/// (E0819) and its own spelling (E0825, E0826, E0828), and the width
/// markers, written into `vals`.
pub fn operands(s: *Sema, b: *Block, skip: usize, args: []const Inst.Ref, first: usize, vals: []Value, src: Inst.Ref) Allocator.Error!void {
    assert(args.len == vals.len);
    assert(skip <= vals.len);
    const file = b.unit.file;
    try pairing(s, b, vals, src);
    var at: usize = skip;
    while (at < vals.len) {
        const fmt = formatOf(s, vals[at]) orelse {
            // §9.4.3 a bare operand takes "the default decimal format", `%d`'s field.
            if (vals[at].ty.eql(.integer_type) and args[at] != .none) try decimalWidth(s, b, args[at], &vals[at]);
            at += 1;
            continue;
        };
        var next = at + 1;
        var i: usize = 0;
        while (nextConv(fmt, &i)) |cv| {
            // §9.4.2 Table 9-21's `%%` is two characters (#42).
            if (cv.letter == '%' and cv.prefixed) {
                try s.fail(.E0826, file, src, "a flag, width or precision before the second `%` of `%%`", .{});
                continue;
            }
            if (cv.field > field_max) try s.fail(.E0828, file, src, "`%{c}` has a field width or precision past {d}", .{ cv.letter, field_max });
            if (cv.alt and !str_real.zcAltOk(cv.letter)) try s.fail(.E0825, file, src, "`%#{c}`: '#' is C's alternative form, which §9.4.3 grants only to %e, %f and %g", .{cv.letter});
            if (!consumes(cv.letter)) continue;
            if (next >= vals.len) return; // E0810's shortfall
            const conv = cv.letter;
            const k = next;
            next += 1;
            // §9.4.1 a null argument's one rendering is the space `%s` prints.
            if (args[k] == .none) {
                if (conv != 's') try s.fail(.E0819, file, src, "`%{c}` consumes a null argument, which §9.4.1 gives only a space; write `%s`", .{conv});
                continue;
            }
            const ty = vals[k].ty;
            const bad = switch (conv) {
                's' => !ty.eql(.string_type) and !ty.eql(.integer_type),
                'c' => ty.eql(.string_type),
                'e', 'f', 'g', 'r', 't', 'u', 'z', 'v' => ty.eql(.string_type),
                else => false,
            };
            if (bad) {
                const help = switch (conv) {
                    's' => "print the number with `%g` or `%d`",
                    'c' => "`%c` takes a character code; use `%s` for the text",
                    else => "use `%s` for the text, or `%d` for the string's integer value",
                };
                // At the operand; a literal one by its place among the call's arguments.
                if (@import("locate.zig").hasToken(b.unit.vir, args[k]))
                    try s.failRule(.{ .help = help }, .E0819, file, args[k], "`%{c}` on a {s} operand", .{ conv, ty.name() })
                else
                    try s.failRule(.{ .help = help, .part = .{ .arg = @intCast(first + k) } }, .E0819, file, src, "`%{c}` on a {s} operand", .{ conv, ty.name() });
                continue;
            }
            if (conv == 's') {
                if (ty.eql(.integer_type)) {
                    const size = (try intSize(s, b.unit, args[k], 0)) orelse {
                        try s.fail(.E0819, file, if (args[k].toIndex() != null) args[k] else src, "numeric `%s` needs a preserved integral width; this expression's sizing is not implemented", .{});
                        continue;
                    };
                    vals[k].ref = try mark(s, b, vals[k], size, false);
                } else if (expr.constOf(s, vals[k].ref)) |c| if (c == .str) {
                    // §9.4.5 a literal's leading zero bytes are suppressed.
                    vals[k].ref = .fromIntern(try decl.intern(s, .{ .str = std.mem.trimStart(u8, c.str, &.{0}) }));
                };
            } else if ((conv == 'h' or conv == 'x' or conv == 'o' or conv == 'b') and ty.eql(.integer_type)) {
                // IEEE 1364 §17.1.1.2: the operand's bit pattern at its own width.
                if (try intSize(s, b.unit, args[k], 0)) |size| vals[k].ref = try mark(s, b, vals[k], size, false);
            } else if (conv == 'd' and ty.eql(.integer_type) and !cv.prefixed) {
                // A flag or width replaces §17.1.1.3's automatic size.
                try decimalWidth(s, b, args[k], &vals[k]);
            }
        }
        at = next;
    }
}

/// How many leading operands of task `tag` are not message text: §9.5.2's
/// descriptor and §9.7.3's non-string `$fatal` finish_number.
pub fn skipOf(tag: SysFn.Tag, vals: []const Value) usize {
    if (SysFn.get(tag).family == .file_out) return @min(vals.len, 1);
    if (tag == .@"$fatal" and vals.len > 0 and !vals[0].ty.eql(.string_type)) return 1;
    return 0;
}

// ---- private ----

/// §9.4.3 "for each % character (except %m, %% and %l) ... a corresponding
/// expression argument shall be supplied": a shortfall after the first
/// operand that is a constant string (E0810). A null argument is one.
fn pairing(s: *Sema, b: *Block, vals: []const Value, src: Inst.Ref) Allocator.Error!void {
    const at, const fmt = for (vals, 0..) |v, k| {
        if (formatOf(s, v)) |f| break .{ k, f };
    } else return;
    var need: usize = 0;
    var i: usize = 0;
    while (nextConv(fmt, &i)) |c| need += @intFromBool(consumes(c.letter));
    const have = vals.len - (at + 1);
    if (have < need) try s.fail(.E0810, b.unit.file, src, "the format string has {d} consuming format specifiers but {d} arguments follow it", .{ need, have });
}

/// §9.4.3's pairing over a call's source arguments, in the digital
/// context: the first string literal is the format; its consuming
/// conversions against the arguments after it. Null when no literal is the
/// format or the supply suffices; else `{ need, have }`.
pub fn shortfall(vir: *const Vir, args: []const Inst.Ref) ?[2]usize {
    const at, const fmt = for (args, 0..) |a, k| {
        const i = a.toIndex() orelse continue;
        if (vir.instructions.items(.tag)[@backingInt(i)] != .str) continue;
        const d = vir.instructions.items(.data)[@backingInt(i)].str;
        break .{ k, vir.string_bytes[@backingInt(d.start)..][0..d.len] };
    } else return null;
    var need: usize = 0;
    var i: usize = 0;
    while (nextConv(fmt, &i)) |c| need += @intFromBool(consumes(c.letter));
    const have = args.len - (at + 1);
    return if (have < need) .{ need, have } else null;
}

/// The constant string `v` is, or null.
fn formatOf(s: *const Sema, v: Value) ?[]const u8 {
    if (!v.ty.eql(.string_type)) return null;
    const c = expr.constOf(s, v.ref) orelse return null;
    return if (c == .str) c.str else null;
}

/// IEEE 1364 §17.1.1.3: a decimal field as wide as the operand's largest
/// value; a 1-bit unsigned result needs no record, and an operand
/// `intSize` cannot size takes an `integer`'s field.
fn decimalWidth(s: *Sema, b: *Block, arg: Inst.Ref, v: *Value) Allocator.Error!void {
    const size = (try intSize(s, b.unit, arg, 0)) orelse integer;
    if (size.bits == 1 and !size.signed) return;
    v.ref = try mark(s, b, v.*, size, true);
}

/// `display$width(v, bits)`, or with `signed` its sign too.
fn mark(s: *Sema, b: *Block, v: Value, size: IntSize, signed: bool) Allocator.Error!Air.Inst.Ref {
    const bits: Air.Inst.Ref = .fromIntern(try decl.intern(s, .{ .int = size.bits }));
    const tag = @backingInt(SysFn.Tag.@"display$width");
    if (!signed) return expr.call(s, b, tag, .integer_type, &.{ v.ref, bits });
    const sign: Air.Inst.Ref = .fromIntern(try decl.intern(s, .{ .int = @intFromBool(size.signed) }));
    return expr.call(s, b, tag, .integer_type, &.{ v.ref, bits, sign });
}

/// The width and sign of integer operand `r` (the old `intSize`): IEEE 1364
/// Table 5-22 and §5.5.1 read in the analog context. Null when the
/// carrier does not hold the expression's IEEE 1364 bits.
fn intSize(s: *Sema, unit: *Unit, r: Inst.Ref, depth: u32) Allocator.Error!?IntSize {
    if (depth > depth_max) return null;
    const i = r.toIndex() orelse return integer;
    const vir = unit.vir;
    const data = vir.instructions.items(.data)[@backingInt(i)];
    return switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .int => if (std.math.cast(i32, data.int) != null or std.math.cast(u32, data.int) != null) integer else .{ .bits = 64, .signed = true },
        .big_int => blk: {
            const lit = decl.payloadOf(vir, Inst.BigInt, i);
            if (lit.size > 64) break :blk null;
            if (lit.size != 0) break :blk .{ .bits = @intCast(lit.size), .signed = lit.flags.signed };
            const c = (try decl.foldRef(s, unit, r)) orelse break :blk null; // four-state (E0130)
            const n = c.asIntExact() orelse break :blk null;
            const fits = std.math.cast(i32, n) != null or std.math.cast(u32, n) != null;
            break :blk .{ .bits = if (fits) 32 else 64, .signed = lit.flags.signed };
        },
        .pos => intSize(s, unit, data.un_node.operand, depth + 1),
        .not, .red_and, .red_nand, .red_or, .red_nor, .red_xor, .red_xnor => one_bit,
        .neg, .bit_not => narrow(s, unit, data.un_node.operand, .none, depth),
        .eq, .neq, .case_eq, .case_neq, .lt, .lte, .gt, .gte, .bool_and, .bool_or => one_bit,
        // Table 5-22: a shift's or `**`'s right operand is self-determined.
        .shl, .shr, .ashl, .ashr, .pow => narrow(s, unit, decl.payloadOf(vir, Inst.Bin, i).lhs, .none, depth),
        .add, .sub, .mul, .div, .mod, .bit_and, .bit_or, .bit_xor, .bit_xnor => blk: {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            break :blk narrow(s, unit, x.lhs, x.rhs, depth);
        },
        .ternary => blk: {
            const t = decl.payloadOf(vir, Inst.Triple, i);
            const then = (try intSize(s, unit, t.b, depth + 1)) orelse break :blk null;
            const els = (try intSize(s, unit, t.c, depth + 1)) orelse break :blk null;
            // Table 5-22: max(L(j), L(k)); §5.5.1: signed only if both are.
            const signed = then.signed and els.signed;
            const nar = if (then.bits < els.bits) then else els;
            if (then.bits != els.bits and nar.signed and !signed) break :blk null;
            break :blk .{ .bits = @max(then.bits, els.bits), .signed = signed };
        },
        .decl_ref => declSize(s, unit, decl.canonical(vir, data.decl_tok.decl), depth),
        .call_sys => if (std.mem.eql(u8, vir.string(decl.payloadOf(vir, Inst.SysCall, i).name), "$realtobits")) .{ .bits = 64, .signed = false } else integer,
        // §4.2.13 a concatenation of sized constants is as wide as its
        // operands together, and unsigned (IEEE 1364 §5.5.1).
        .concat, .replicate => if (try @import("bits.zig").width(s, unit, i)) |w| (if (w >= 1 and w <= 64) .{ .bits = @intCast(w), .signed = false } else integer) else integer,
        else => integer, // else: a call, a select: §7.3.1's or §3.2's `integer`
    };
}

/// `integer` when each operand is sized and at most 32 bits wide; else null.
fn narrow(s: *Sema, unit: *Unit, a: Inst.Ref, b: Inst.Ref, depth: u32) Allocator.Error!?IntSize {
    if (((try intSize(s, unit, a, depth + 1)) orelse return null).bits > 32) return null;
    if (b != .none) if (((try intSize(s, unit, b, depth + 1)) orelse return null).bits > 32) return null;
    return integer;
}

/// A name's width and sign (the old `identSize`): a `reg`'s range (1 bit
/// with none, unless it is a §7.3.1 discrete read — `unit.discrete` — which
/// Table 7-1 reads as `integer` when unranged), a parameter's range; a
/// root parameter with no type or range a model card can set has the card
/// value's width, known only at run time (null, VD-089); any other untyped,
/// unranged parameter has its final value's width (`untypedSize`). A net
/// (Table 7-1 reads a discrete net as an `integer`), anything else, and a
/// width past 64, is `integer`.
fn declSize(s: *Sema, unit: *Unit, d: Inst.Index, depth: u32) Allocator.Error!?IntSize {
    const vir = unit.vir;
    var w: u64 = 32;
    var signed = true;
    switch (vir.instructions.items(.tag)[@backingInt(d)]) {
        .variable => {
            const v = decl.payloadOf(vir, Inst.Variable, d);
            if (v.flags.storage == .reg) {
                if (v.range.len == 0 and std.mem.findScalar(Inst.Index, unit.discrete.items, d) != null) return integer;
                w = if (v.range.len == 0) 1 else (try rangeWidth(s, unit, v.range)) orelse return integer;
                signed = v.flags.signed;
            }
        },
        // A.2.1.2 `output reg [3:0] r`: a variable port, sized as a `reg`.
        .io => {
            const v = decl.payloadOf(vir, Inst.Io, d);
            if (v.flags.storage == .reg) {
                if (v.range.len == 0 and std.mem.findScalar(Inst.Index, unit.discrete.items, d) != null) return integer;
                w = if (v.range.len == 0) 1 else (try rangeWidth(s, unit, v.range)) orelse return integer;
                signed = v.flags.signed;
            }
        },
        .param => {
            const p = decl.payloadOf(vir, Inst.Param, d);
            if (p.range.len != 0) {
                w = (try rangeWidth(s, unit, p.range)) orelse return integer;
                signed = p.flags.signed;
            } else if (p.flags.storage == .none) {
                const b = vir.body(p.value);
                if (unit.prefix.len == 0 and p.flags.kind == .parameter and !p.flags.local) {
                    if (b.len != 0) if (try decl.foldRef(s, unit, b[b.len - 1].toRef())) |c| if (c == .int) return null;
                }
                if (try untypedSize(s, unit, d, p, depth)) |sz| return sz;
            }
        },
        else => {}, // else: an `integer`, a formal, a genvar
    }
    if (w == 0 or w > 64) return integer;
    return .{ .bits = @intCast(w), .signed = signed };
}

/// IEEE 1364-2005 §12.2/§5.4.1 (the old `source_width`, `clog2Width` of
/// the declaration's final value): an untyped, unranged parameter `d` the
/// instance gave a value is 64 bits when the value needs them, else 32;
/// one whose default is another parameter's name is that one's size; else
/// its default's self-determined width. Null leaves `integer`.
/// ponytail: the override's value, not its expression's width
/// (`#(.p(64'h1))` reads 32); carry `walk.Given.expr`'s `sign.clog2Width`
/// on the instance when a fixture needs it.
fn untypedSize(s: *Sema, unit: *Unit, d: Inst.Index, p: Inst.Param, depth: u32) Allocator.Error!?IntSize {
    const vir = unit.vir;
    const b = vir.body(p.value);
    if (b.len == 0) return null;
    var env = try decl.envOf(s, unit);
    defer env.deinit();
    const given = s.zcu.instances.items(.given)[@backingInt(unit.instance)];
    if (unit.prefix.len != 0 and given != .none) if (env.positions.get(d)) |k| {
        if (s.zcu.intern_pool.indexToKey(given).aggregate.elems[k] == InternPool.Index.one) {
            const n = ((try env.param(d)) orelse return null).asIntExact() orelse return null;
            const fits = std.math.cast(i32, n) != null or std.math.cast(u32, n) != null;
            return .{ .bits = if (fits) 32 else 64, .signed = true };
        }
    };
    const last = b[b.len - 1];
    if (vir.instructions.items(.tag)[@backingInt(last)] == .decl_ref) {
        const to = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(last)].decl_tok.decl);
        if (vir.instructions.items(.tag)[@backingInt(to)] == .param) return if (depth > depth_max) integer else declSize(s, unit, to, depth + 1);
    }
    const w = int_sign.clog2Width(vir, last.toRef()) orelse 32;
    if (w == 0 or w > 64) return integer;
    return .{ .bits = @intCast(w), .signed = if (p.flags.signed) true else (int_sign.signed(vir, last.toRef()) orelse true) };
}

/// `[msb:lsb]`'s width, or null when a bound does not fold.
pub fn rangeWidth(s: *Sema, unit: *Unit, range: Vir.Body) Allocator.Error!?u64 {
    const r = unit.vir.body(range);
    const bin = decl.payloadOf(unit.vir, Inst.Bin, r[r.len - 1]);
    const msb = ((try decl.foldRef(s, unit, bin.lhs)) orelse return null).asIntExact() orelse return null;
    const lsb = ((try decl.foldRef(s, unit, bin.rhs)) orelse return null).asIntExact() orelse return null;
    return std.math.cast(u64, @abs(@as(i128, msb) - lsb) + 1);
}

/// §9.4.3 `%[flags][width][.precision]conv`: the next conversion at or
/// after `i.*`, `%%` included (letter '%'), with `i.*` moved past it; null
/// when the format ends first (the old `nextConv`).
fn nextConv(fmt: []const u8, i: *usize) ?Conv {
    assert(i.* <= fmt.len);
    const p = std.mem.findScalarPos(u8, fmt, i.*, '%') orelse return null;
    i.* = p + 1;
    var alt = false;
    var run: u64 = 0; // the number being read: the width, then the precision
    var field: u64 = 0;
    while (i.* < fmt.len) : (i.* += 1) {
        const c = fmt[i.*];
        if (std.ascii.isDigit(c)) {
            run = run *| 10 +| (c - '0');
            field = @max(field, run);
        } else if (c == '.') {
            run = 0;
        } else if (str_real.zcFlag(c)) |f| {
            alt = alt or f == str_real.zc_alt;
            run = 0;
        } else break;
    }
    if (i.* >= fmt.len) return null;
    const letter = std.ascii.toLower(fmt[i.*]);
    const prefixed = i.* > p + 1;
    i.* += 1;
    return .{ .letter = letter, .alt = alt, .prefixed = prefixed, .field = field };
}

/// Whether conversion `letter` consumes an argument (all but %m, %%, %l).
fn consumes(letter: u8) bool {
    return letter != '%' and letter != 'm' and letter != 'l';
}

test "§9.4.3 nextConv: flags, width and the letter" {
    var i: usize = 0;
    try std.testing.expectEqual(Conv{ .letter = 'g', .alt = true, .prefixed = true, .field = 12 }, nextConv("%#12g", &i).?);
    i = 0;
    try std.testing.expectEqual(Conv{ .letter = '%', .alt = false, .prefixed = true, .field = 5 }, nextConv("%5%", &i).?);
    i = 0;
    try std.testing.expectEqual(@as(?Conv, null), nextConv("%#", &i));
}

/// The bits the first `display$width` call of `body` (after the
/// electrical prelude) records, through the whole pipeline; null for none.
fn recordedBits(comptime body: []const u8) !?u64 {
    const gpa = std.testing.allocator;
    const Zcu = @import("../Zcu.zig");
    const src: [:0]const u8 =
        \\nature Voltage; access = V; units = "V"; abstol = 1e-6; endnature
        \\nature Current; access = I; units = "A"; abstol = 1e-12; endnature
        \\discipline electrical; potential Voltage; flow Current; enddiscipline
        \\discipline ddiscrete; domain discrete; enddiscipline
        \\
    ++ body;
    var ast = try vams.Ast.parse(gpa, src, .{});
    defer ast.deinit(gpa);
    try std.testing.expectEqual(@as(usize, 0), ast.errors.len);
    var vir = try vams.AstGen.generate(gpa, &ast, .{});
    defer vir.deinit(gpa);
    var zcu: Zcu = try .init(gpa);
    defer zcu.deinit();
    _ = try zcu.addFile("test.va", vir, 0);
    try Sema.elaborate(&zcu, .{ .roots = .first });
    var analysis = try Sema.analyze(&zcu);
    defer if (analysis) |*a| a.deinit(gpa);
    try std.testing.expectEqualSlices(vams.Diag.Code, &.{}, zcu.failed.items(.code));
    const a = &(analysis orelse return error.TestUnexpectedResult);
    const callee_tag = @backingInt(SysFn.Tag.@"display$width");
    for (a.air.instructions.items(.tag), a.air.instructions.items(.data)) |t, data| {
        if (t != .call) continue;
        const x = a.air.extraData(Air.Call, data.ty_pl.payload);
        if (x.data.callee != callee_tag) continue;
        const args: []const Air.Inst.Ref = @ptrCast(a.air.extra[x.end..][0..x.data.args_len]);
        const idx = args[1].toInterned() orelse continue;
        const c = zcu.intern_pool.indexToKey(idx);
        if (c != .int or c.int.storage != .small) continue;
        return @intCast(c.int.storage.small);
    }
    return null;
}

// §7.3.1/Table 7-1 oracle (hand derivation, the LRM table), for `declSize`:
// a scalar `reg` kept as a §7.2.2 discrete read (a mixed module's
// digital-owned value an analog block reads, `unit.discrete`) has no range
// to size it from, so it is a generic 32-bit `integer`, never its own 1
// bit. A planted 1-bit `declSize` makes this go red with no call at all: a
// 1-bit unsigned value needs no width record.
test "§7.3.1/Table 7-1 a mixed module's unranged discrete reg displays at integer width" {
    try std.testing.expectEqual(@as(?u64, 32), try recordedBits(
        \\module m(p); inout p; electrical p;
        \\  reg flag;
        \\  initial flag <= 1'b1;
        \\  analog begin
        \\    $display("%d", flag);
        \\    I(p) <+ V(p);
        \\  end
        \\endmodule
        \\
    ));
}

test "§3.4.1/§9.4.3 untyped localparam preserves 64-bit width for `%s`" {
    // `numeric_string_local_width.va`: 64 bits, not the 32-bit `integer`.
    try std.testing.expectEqual(@as(?u64, 64), try recordedBits(
        \\module m(p); inout p; electrical p;
        \\  localparam wide = 64'h4142434445464748;
        \\  string text;
        \\  analog begin
        \\    $sformat(text, "%s", wide);
        \\    I(p) <+ V(p);
        \\  end
        \\endmodule
        \\
    ));
}

test "IEEE 1364-2005 §5.4.1 an untyped localparam over a 64-bit operand displays at 64 bits" {
    // integer_parameter_precision_host.va's `low` (the old `source_width`).
    try std.testing.expectEqual(@as(?u64, 64), try recordedBits(
        \\module m(p); inout p; electrical p;
        \\  parameter base = 64'h0020000000000001;
        \\  localparam low = base & 64'h00000000ffffffff;
        \\  analog begin
        \\    $display("%d", low);
        \\    I(p) <+ V(p);
        \\  end
        \\endmodule
        \\
    ));
}

test "§7.3.1/Table 7-1 a discrete bus read in the analog block displays at integer width" {
    // ddiscrete_net_continuously_assigned.va: a net is no `reg` (the old `identSize`).
    try std.testing.expectEqual(@as(?u64, 32), try recordedBits(
        \\module m(p); inout p; electrical p;
        \\  reg [3:0] b;
        \\  ddiscrete [3:0] code;
        \\  assign code = b;
        \\  initial b = 4'b1100;
        \\  analog begin
        \\    $display("%d", code);
        \\    I(p) <+ V(p);
        \\  end
        \\endmodule
        \\
    ));
}
