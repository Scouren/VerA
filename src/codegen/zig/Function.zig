//! One `Air` body in, the Zig statements of the device's `core` out (Zig's
//! `codegen/c.zig` `Function`): every value instruction a `const v<i>`,
//! every slot a `var s<i>` (§11.7), `block`/`br` a labelled block, `cond_br`
//! an `if`, `loop`/`repeat` a labelled `while`. Structured Air is
//! structured Zig, so there is no relooper. A real is a family value typed
//! by the unknowns it depends on (`F.zOf(S, mask)`, `Liveness.mask`), an
//! integer an `i64` wrapped to §3.2's 32 bits. What the body reads beyond
//! its own values (`x`, `model`, `inst`, `sim`) is recorded while it is
//! written (`uses`), never by scanning the text. Each operation is spelled
//! as the old device spelled it (`src/codegen/device/codegen/render_op.zig`),
//! so the two compute the same bits.
//! Cites: VAMS-2023 §3.2, §4.2.1, §4.2.4, §4.2.5, §4.2.7-§4.2.12, §4.3.1
//! (Table 4-14), §4.3.2 (Table 4-15), §4.5.13, §5.7, §5.8, §9.10.
//!
//! Contents:
//! - fields `dg`, `w`, `uses`, `indent`
//! - `pub const Uses = struct { x, model, inst, sim }`
//! - `pub const Real = struct { x }` (`format`): a real constant as Zig source
//! - `pub fn genBody(f: *Function, body: []const Air.Inst.Index) DeclGen.Error!void`, `pub fn genTop` (the same, headed by the mask aliases)
//! - `pub fn planFlow(dg: *DeclGen) DeclGen.Error!void`: DV3, what `genBody` writes less of
//! - `pub fn genTree`, `pub fn genTrees`, `pub fn valueOf`: a derived parameter's default
//! - `pub fn real`, `pub fn int`, `pub fn isIntRef`, `pub fn isInt`, `pub fn line`, `pub fn print`, `pub fn kernel`, `pub fn writeSlot`: what `calls.zig` and `random.zig` write with
//! - `pub const Phase`: which body is written

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const InternPool = @import("intern_pool");
const vams = @import("vams");
const DeclGen = @import("DeclGen.zig");
const setup = @import("setup.zig");
const Liveness = @import("Liveness.zig");
const Ident = @import("Ident.zig");
const calls = @import("calls.zig");
const array = @import("array.zig");
const state = @import("state.zig");
const strings = @import("strings.zig");
const paths = @import("paths.zig");
const Inst = Air.Inst;
const Ref = Inst.Ref;
const Error = DeclGen.Error;

dg: *DeclGen,
w: *std.Io.Writer,
uses: Uses = .{},
/// Statement nesting, for indentation.
indent: u32 = 1,
/// Which body: `core`'s, or `say`'s (prints recorded, `say.zig`).
phase: Phase = .core,
/// DV3: `genBody` writes this body, so `DeclGen.sunk` holds (never in
/// `genTree`, which renders a derived default its own way).
sinking: bool = false,
/// CP7, per instruction: its rendered Zig type is exactly
/// `F.zOf(S, live.mask(i))` (`exactOf`), so `widened` need not convert it.
/// Computed at the first `genBody`, over this body's liveness.
exact: []const bool = &.{},
/// CP7: under `genTop`, each real type and zero is written as the alias
/// `T_<hex>`/`Z_<hex>` of its mask, collected here in first-use order.
aliasing: bool = false,
masks: std.ArrayList(Liveness.Mask) = .empty,
/// Per `masks` entry: whether the body names its zero `Z_<hex>`.
zeros: std.ArrayList(bool) = .empty,

pub const Phase = enum { core, say, noise, setup };

/// Which of `core`'s parameters the body read.
pub const Uses = struct { x: bool = false, model: bool = false, inst: bool = false, sim: bool = false };

/// A real constant as Zig source: a literal that parses back to the same
/// bits, or its bits when no literal does (a NaN, ±inf, -0).
pub const Real = struct {
    x: f64,
    pub fn format(r: Real, w: *std.Io.Writer) std.Io.Writer.Error!void {
        if (!std.math.isFinite(r.x) or (r.x == 0 and std.math.signbit(r.x)))
            return w.print("@as(f64, @bitCast(@as(u64, 0x{x})))", .{@as(u64, @bitCast(r.x))});
        try w.print("{e}", .{r.x});
    }
};

const TypeText = struct {
    int: bool,
    mask: Liveness.Mask,
    /// §3.3 a string: a `[]const u8`.
    str: bool = false,
    /// CP7: written as the body's alias `T_<hex>` (`genTop`).
    alias: bool = false,
    pub fn format(t: TypeText, w: *std.Io.Writer) std.Io.Writer.Error!void {
        if (t.str) return w.writeAll("[]const u8");
        if (t.int) return w.writeAll("i64");
        if (t.alias) return w.print("T_{f}", .{t.mask});
        return w.print("F.zOf(S, 0x{f})", .{t.mask});
    }
};

/// §4.2.4 integer `/` with a zero divisor 0 (the old device's `idiv_fn`).
const idiv_fn = "(struct { fn zd_f(zd_a: i64, zd_b: i64) i64 { " ++
    "return if (zd_b == 0) 0 else @truncate(@divTrunc(@as(i65, zd_a), zd_b)); } }.zd_f)";
/// §4.2.4 integer `%`: a zero divisor traps in a solver device.
const imod_fn = "(struct { fn zm_f(zm_a: i64, zm_b: i64) i64 { if (zm_b == 0) { @trap(); } " ++
    "return if (zm_b == -1) 0 else @rem(zm_a, zm_b); } }.zm_f)";
/// The same in a printing device: E0601 and exit 1 (the old `imodFn`).
const imod_report_fn = "(struct { fn zm_f(zm_a: i64, zm_b: i64) i64 { if (zm_b == 0) { " ++
    "std.debug.print(\"error[E0601]: LRM 4.2.4: integer modulus divisor is zero\\n\", .{}); std.process.exit(1); } " ++
    "return if (zm_b == -1) 0 else @rem(zm_a, zm_b); } }.zm_f)";
/// IEEE 1364-2005 Table 5-6 `**` at 32 bits (`kernels/fold.zig`'s `ipow32`).
const ipow_fn = "(struct { fn zp_f(zp_b: i64, zp_n: i64) i64 { " ++
    "if (zp_n < 0) return if (zp_b == 1) 1 else if (zp_b == -1) (if (@rem(zp_n, 2) == 0) 1 else -1) else 0; " ++
    "var zp_x: i32 = @truncate(zp_b); var zp_e = zp_n; var zp_r: i32 = 1; " ++
    "while (zp_e > 0) : (zp_e >>= 1) { if (zp_e & 1 != 0) zp_r *%= zp_x; zp_x *%= zp_x; } " ++
    "return zp_r; } }.zp_f)";

/// The most elements a scratch array's written-element mask covers: one word.
const mask_elements_max = 64;

const Label = struct {
    i: u32,
    pub fn format(l: Label, w: *std.Io.Writer) std.Io.Writer.Error!void {
        try w.print("ld{d}", .{l.i});
    }
};

/// A scalar slot's name: `s<i>`, or element `i - b` of the §3.2.2 array
/// whose first slot is `b` (`s<b>[i - b]`).
const SlotName = struct {
    i: u32,
    base: ?u32,
    pub fn format(s: SlotName, w: *std.Io.Writer) std.Io.Writer.Error!void {
        if (s.base) |b| return w.print("s{d}[{d}]", .{ b, s.i - b });
        try w.print("s{d}", .{s.i});
    }
};

const Function = @This();

/// Writes `body`'s statements, nested bodies included. Asserts that the
/// body ends in one `noreturn` instruction (`Air.Verify`).
pub fn genBody(f: *Function, body: []const Inst.Index) Error!void {
    assert(body.len != 0);
    assert(f.indent <= Air.nesting_max + 1);
    assert(f.dg.sunk.len == f.dg.air.instructions.len);
    if (f.exact.len == 0) f.exact = try exactOf(f);
    f.sinking = true;
    for (body, 0..) |inst, p| f.dg.sunk[@backingInt(inst)] = f.canSink(body, p);
    for (body) |inst| try f.genInst(inst);
}

/// `genBody` over a whole emitted function's body (`core`, `say`, a noise
/// body, `setup`), headed by one alias per mask it names (CP7, F7):
/// `const T_<hex> = F.zOf(S, 0x<hex>);`, and `const Z_<hex>: T_<hex> =
/// <zero>;` when the body names the zero, in ascending mask order, so
/// `zOf` is analysed once per mask, not once per slot.
pub fn genTop(f: *Function, body: []const Inst.Index) Error!void {
    assert(!f.aliasing);
    assert(f.masks.items.len == 0);
    assert(f.zeros.items.len == 0);
    var text: std.Io.Writer.Allocating = .init(f.dg.arena);
    const out = f.w;
    f.w = &text.writer;
    f.aliasing = true;
    try f.genBody(body);
    f.aliasing = false;
    f.w = out;
    const order = try f.dg.arena.alloc(u32, f.masks.items.len);
    for (order, 0..) |*o, k| o.* = @intCast(k);
    std.mem.sort(u32, order, f.masks.items, maskLess);
    for (order) |k| {
        const m = f.masks.items[k];
        try f.print("\n    const T_{0f} = F.zOf(S, 0x{0f});", .{m});
        if (f.zeros.items[k]) try f.print(" const Z_{0f}: T_{0f} = F.zTo(S, 0x{0f}, S.con(0.0));", .{m});
    }
    try f.print("{s}", .{text.written()});
}

fn maskLess(masks: []const Liveness.Mask, i: u32, j: u32) bool {
    const a = masks[i];
    const b = masks[j];
    var k = a.words.len;
    while (k > 0) {
        k -= 1;
        if (a.words[k] != b.words[k]) return a.words[k] < b.words[k];
    }
    return false;
}

/// The real type of mask `m`: its alias under `genTop`.
fn realType(f: *Function, m: Liveness.Mask) Error!TypeText {
    if (f.aliasing) try f.useMask(m, false);
    return .{ .int = false, .mask = m, .alias = f.aliasing };
}

/// Records mask `m` for `genTop`'s aliases (first use only).
fn useMask(f: *Function, m: Liveness.Mask, zero: bool) Error!void {
    assert(f.aliasing);
    assert(f.zeros.items.len == f.masks.items.len);
    for (f.masks.items, f.zeros.items) |k, *z| if (k.eql(m)) {
        z.* = z.* or zero;
        return;
    };
    try f.masks.append(f.dg.arena, m);
    try f.zeros.append(f.dg.arena, zero);
}

/// DV3: plans what `genBody` writes less of, once over `mainBody` (the
/// three bodies over it share its structure): per instruction how many
/// operands read it (`reads`, saturating at 2) and its last reader; per
/// `br` without an operand whether it is the last statement on every
/// path to its block's end (`omit_br`: falling through says the same);
/// per `block` whether any written `br` names it (`need_label`).
pub fn planFlow(dg: *DeclGen) Error!void {
    const air = dg.air;
    const n = air.instructions.len;
    assert(n != 0);
    dg.reads = try dg.arena.alloc(u8, n);
    dg.reader = try dg.arena.alloc(u32, n);
    dg.sunk = try dg.arena.alloc(bool, n);
    dg.omit_br = try dg.arena.alloc(bool, n);
    dg.need_label = try dg.arena.alloc(bool, n);
    @memset(dg.reads, 0);
    @memset(dg.reader, no_reader);
    @memset(dg.sunk, false);
    @memset(dg.omit_br, false);
    @memset(dg.need_label, false);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (tags, datas, 0..) |tag, data, i| {
        var ops: Liveness.Operands = .{};
        ops.collect(air.*, tag, data, null, null);
        for (ops.slice()) |o| if (o.toIndex()) |oi| {
            const k = @backingInt(oi);
            dg.reads[k] = @min(dg.reads[k] + 1, 2);
            dg.reader[k] = @intCast(i);
        };
    }
    try flowBody(dg, air.mainBody(), &.{}, 0);
    assert(dg.reads.len == dg.need_label.len);
}

/// Whether `body`'s last statement surely lets control reach its end:
/// false for a jump (a written `br`, `repeat`, `ret`, a `loop`), for a `cond_br`
/// both of whose arms may jump, and for anything not known to fall
/// through, so a false answer only keeps braces.
fn fallsThrough(f: *const Function, body: []const Inst.Index, depth: u32) bool {
    assert(depth <= Air.nesting_max + 1);
    if (body.len == 0) return true;
    const air = f.dg.air;
    const i = @backingInt(body[body.len - 1]);
    const data = air.instructions.items(.data)[i];
    return switch (air.instructions.items(.tag)[i]) {
        // A `br` DV3 omits (`planFlow`, to the end of an enclosing void
        // block) is no text: the body falls through it (FLAT: the
        // `{ { if ... } }` pairs it kept were 35-41 % of a compact model).
        .br => f.dg.omit_br[i],
        .repeat, .ret, .loop => false,
        .cond_br => blk: {
            const x = air.extraData(Air.CondBr, data.pl_op.payload);
            break :blk f.fallsThrough(air.body(x.end, x.data.then_body_len), depth + 1) or
                f.fallsThrough(air.body(x.end + x.data.then_body_len, x.data.else_body_len), depth + 1);
        },
        .block => blk: {
            const x = air.extraData(Air.Block, data.ty_pl.payload);
            break :blk f.dg.need_label[i] or f.fallsThrough(air.body(x.end, x.data.body_len), depth + 1);
        },
        else => true, // else: a statement that does not jump
    };
}

/// No reader yet (`DeclGen.reader`).
const no_reader: u32 = std.math.maxInt(u32);

/// `planFlow`'s walk: `tails` are the void blocks whose end `body`'s last
/// statement falls through to. Recursion is bounded by `Air.nesting_max`.
fn flowBody(dg: *DeclGen, body: []const Inst.Index, tails: []const u32, depth: u32) Error!void {
    assert(depth <= Air.nesting_max + 1);
    assert(tails.len <= depth);
    const air = dg.air;
    for (body, 0..) |inst, p| {
        const i = @backingInt(inst);
        const t: []const u32 = if (p + 1 == body.len) tails else &.{};
        const data = air.instructions.items(.data)[i];
        switch (air.instructions.items(.tag)[i]) {
            .block => {
                const x = air.extraData(Air.Block, data.ty_pl.payload);
                const inner: []const u32 = if (data.ty_pl.ty != .none) &.{} else blk: {
                    const s = try dg.arena.alloc(u32, t.len + 1);
                    @memcpy(s[0..t.len], t);
                    s[t.len] = i;
                    break :blk s;
                };
                try flowBody(dg, air.body(x.end, x.data.body_len), inner, depth + 1);
            },
            .loop => {
                const x = air.extraData(Air.Block, data.ty_pl.payload);
                try flowBody(dg, air.body(x.end, x.data.body_len), &.{}, depth + 1);
            },
            .cond_br => {
                const x = air.extraData(Air.CondBr, data.pl_op.payload);
                try flowBody(dg, air.body(x.end, x.data.then_body_len), t, depth + 1);
                try flowBody(dg, air.body(x.end + x.data.then_body_len, x.data.else_body_len), t, depth + 1);
            },
            .br => {
                const target = @backingInt(data.br.block_inst);
                if (data.br.operand == .none and std.mem.indexOfScalar(u32, t, target) != null)
                    dg.omit_br[i] = true
                else
                    dg.need_label[target] = true;
            },
            else => {}, // else: no nested body, no label
        }
    }
}

/// DV3: whether `body[p]` is written in place at its one reader (`real`,
/// `int`, `cond`) instead of as a `const`: a pure value read once, by an
/// operator that evaluates every operand, reached from `p` past only
/// values that write nothing (and, when `body[p]` can stop the process,
/// past none that can: the order of two stops is kept).
fn canSink(f: *Function, body: []const Inst.Index, p: usize) bool {
    const dg = f.dg;
    const i = @backingInt(body[p]);
    const tag = dg.air.instructions.items(.tag)[i];
    if (!sinkable(tag) or dg.fuse[i] != .none or !dg.live.used[i] or dg.reads[i] != 1) return false;
    // CP4: `setup` stores a value the bodies read after its `const`.
    if (f.phase == .setup and dg.su_idx[i] != setup.none) return false;
    const ty = dg.air.typeOfIndex(dg.ip, body[p]);
    if (strings.isStrType(ty) or f.arrayOf(ty) != null) return false;
    const user = dg.reader[i];
    assert(user != no_reader);
    const utag = dg.air.instructions.items(.tag)[user];
    if (!sinkReader(utag) or dg.fuse[user] != .none) return false;
    if (utag == .assign) {
        const slot = dg.air.instructions.items(.data)[user].bin_op.lhs.toIndex() orelse return false;
        if (f.arrayOf(dg.air.typeOfIndex(dg.ip, slot)) != null) return false;
    }
    return f.reaches(body, p + 1, user, !quiet(tag), 0);
}

/// Whether `user` is the next thing written from `body[from]` on, past
/// only values that write nothing (`strict`: none that can stop the
/// process), descending into a `block` (entered unconditionally).
fn reaches(f: *const Function, body: []const Inst.Index, from: usize, user: u32, strict: bool, depth: u32) bool {
    assert(depth <= Air.nesting_max + 1);
    assert(from <= body.len);
    const air = f.dg.air;
    for (body[from..]) |inst| {
        const j = @backingInt(inst);
        if (j == user) return true;
        const tag = air.instructions.items(.tag)[j];
        const data = air.instructions.items(.data)[j];
        if (tag == .block) {
            const x = air.extraData(Air.Block, data.ty_pl.payload);
            return f.reaches(air.body(x.end, x.data.body_len), 0, user, strict, depth + 1);
        }
        if (tag == .alloc and f.dg.held_field[j] == null) continue;
        if (Liveness.effect(air.*, tag, data) or f.dg.fuse[j] != .none) return false;
        switch (tag) {
            .call, .store, .anew, .alloc, .loop, .path_prev, .path_acc => return false,
            else => {}, // else: a value
        }
        if (!f.dg.live.used[j] and !f.dg.live.kept[j]) continue;
        if (strict and !quiet(tag)) return false;
    }
    return false;
}

/// A value `canSink` may move: pure, written whole by `genValue`.
fn sinkable(tag: Inst.Tag) bool {
    return quiet(tag) or switch (tag) {
        .fdiv, .sqrt, .ln, .ln1p, .idiv, .imod, .select => true,
        else => false, // else: a statement, a kernel, a barrier or a string scan
    };
}

/// A value that never stops the process (§4.2.4's zero divisor, §4.3.2's
/// domains) and reads nothing but its operands and slots.
fn quiet(tag: Inst.Tag) bool {
    return switch (tag) {
        .load, .probe, .arg, .fadd, .fsub, .fmul, .fneg, .exp, .sin, .cos, .tanh, .sinh, .cosh, .atan, .expm1, .fabs => true,
        .flt, .fgt, .fle, .fge, .feq, .fne, .ilt, .igt, .ile, .ige, .ieq, .ine => true,
        .iadd, .isub, .imul, .logand, .logor, .lognot, .bitand, .bitor, .bitxor, .bitxnor, .bitnot, .ineg, .iabs, .if_cast, .dstop, .imin, .imax => true,
        else => false, // else: may stop the process, or not a pure value
    };
}

/// A reader `canSink` may write a value into: it evaluates every operand
/// once, through `real`/`int`/`widened`/`cond` (never `and`/`or`/`?:`).
fn sinkReader(tag: Inst.Tag) bool {
    return switch (tag) {
        .fadd, .fsub, .fmul, .fdiv, .fneg, .exp, .sin, .cos, .tanh, .sinh, .cosh, .atan, .expm1, .sqrt, .ln, .ln1p, .fabs, .dstop => true,
        .flt, .fgt, .fle, .fge, .feq, .fne, .ilt, .igt, .ile, .ige, .ieq, .ine => true,
        .iadd, .isub, .imul, .bitand, .bitor, .bitxor, .lognot, .ineg, .bitnot, .iabs, .if_cast => true,
        .assign, .cond_br, .br => true,
        else => false, // else: short-circuits, conditional, or renders its operands itself
    };
}

/// The sunk instruction `ref` names (`canSink`), or null.
fn isSunk(f: *const Function, ref: Ref) ?Inst.Index {
    const i = ref.toIndex() orelse return null;
    if (!f.sinking or !f.dg.sunk[@backingInt(i)]) return null;
    return i;
}

/// Writes sunk value `i`'s expression where it is read.
fn inPlace(f: *Function, i: Inst.Index) Error!void {
    const tag = f.dg.air.instructions.items(.tag)[@backingInt(i)];
    const data = f.dg.air.instructions.items(.data)[@backingInt(i)];
    assert(f.dg.sunk[@backingInt(i)]);
    // Every value but `?:` is a call, a builtin, a suffix chain or already
    // parenthesised, so it binds tighter than any reader around it.
    const wrap = tag == .select;
    if (wrap) try f.print("(", .{});
    try f.genValue(i, tag, data);
    if (wrap) try f.print(")", .{});
}

/// Writes integer operand `ref` as a Zig `bool` (`ref != 0`): a sunk
/// comparison or logical value directly, without its 0/1 round trip.
fn cond(f: *Function, ref: Ref) Error!void {
    const i = f.isSunk(ref) orelse {
        try f.int(ref);
        return f.print(" != 0", .{});
    };
    const tag = f.dg.air.instructions.items(.tag)[@backingInt(i)];
    const data = f.dg.air.instructions.items(.data)[@backingInt(i)];
    // FX47: a hoisted comparison reads its `Model.su` field (`inPlace`);
    // Liveness marks no operand of a leaf, so none is declared to respell.
    const leaf = if (f.dg.live.leaf) |lf| lf[@backingInt(i)] else false;
    if (!leaf) switch (tag) {
        .flt, .fgt, .fle, .fge, .feq, .fne => {
            try f.print("M.zCmp(S, .{s}, ", .{cmpName(tag)});
            try f.real(data.bin_op.lhs);
            try f.print(", ", .{});
            try f.real(data.bin_op.rhs);
            return f.print(")", .{});
        },
        .ine, .ieq => if (isZeroInt(f, data.bin_op.rhs) and f.isBool(data.bin_op.lhs)) {
            if (tag == .ieq) try f.print("!", .{});
            try f.print("(", .{});
            try f.cond(data.bin_op.lhs);
            return f.print(")", .{});
        },
        .lognot => {
            try f.print("!(", .{});
            try f.cond(data.un_op);
            return f.print(")", .{});
        },
        else => {}, // else: an integer, compared with 0 below
    };
    try f.inPlace(i);
    try f.print(" != 0", .{});
}

/// Whether `ref` is a sunk value that is 0 or 1 (a comparison, a logical).
fn isBool(f: *const Function, ref: Ref) bool {
    const i = f.isSunk(ref) orelse return false;
    return switch (f.dg.air.instructions.items(.tag)[@backingInt(i)]) {
        .flt, .fgt, .fle, .fge, .feq, .fne, .ilt, .igt, .ile, .ige, .ieq, .ine, .logand, .logor, .lognot => true,
        else => false, // else: any integer
    };
}

/// Whether `ref` is the integer constant 0.
fn isZeroInt(f: *const Function, ref: Ref) bool {
    if (ref.toIndex() != null) return false;
    return switch (f.dg.ip.indexToKey(ref.toInterned().?)) {
        .int => |n| switch (n.storage) {
            .small => |s| s == 0,
            .big => false,
        },
        else => false, // else: not an integer constant
    };
}

/// `M.zCmp`'s name of a real comparison.
fn cmpName(tag: Inst.Tag) []const u8 {
    return switch (tag) {
        .flt => "lt",
        .fgt => "gt",
        .fle => "lte",
        .fge => "gte",
        .feq => "eq",
        .fne => "neq",
        else => unreachable, // else: callers pass a real comparison
    };
}

/// Writes `const v<i> = ...;` for `ref` and every instruction it reads,
/// an operand (recursively, dedup'd by `rendered`) before its reader: a
/// derived parameter's default, which reads only `arg`s, constants, pure
/// operations, a `block`/`cond_br`/`br` (§4.2.12's ternary, `&&`/`||`,
/// rendered as a labelled block, each nested body its own statement list)
/// and a `$simparam` of any name but `"iteration"`/`"dt"` (W11, R17).
/// Returns how many `const` it wrote.
pub fn genTree(f: *Function, ref: Ref) Error!u32 {
    const root = ref.toIndex() orelse return 0;
    const rendered = try f.dg.arena.alloc(bool, f.dg.air.instructions.len);
    @memset(rendered, false);
    var n: u32 = 0;
    const seen = try f.dg.arena.alloc(bool, f.dg.air.instructions.len);
    @memset(seen, false);
    try hoistArgs(f, root, seen, rendered, &n);
    try treeInst(f, root, rendered, &n);
    return n;
}

/// `genTree` over every one of `refs` (`.none` skipped) in one statement
/// list: an instruction two of them read is written once.
pub fn genTrees(f: *Function, refs: []const Ref) Error!u32 {
    const rendered = try f.dg.arena.alloc(bool, f.dg.air.instructions.len);
    @memset(rendered, false);
    const seen = try f.dg.arena.alloc(bool, f.dg.air.instructions.len);
    @memset(seen, false);
    var n: u32 = 0;
    for (refs) |ref| if (ref.toIndex()) |root| try hoistArgs(f, root, seen, rendered, &n);
    for (refs) |ref| if (ref.toIndex()) |root| try treeInst(f, root, rendered, &n);
    return n;
}

/// Writes operand `ref` as a plain number: a real's `.val()`, an integer.
pub fn valueOf(f: *Function, ref: Ref) Error!void {
    if (strings.isStr(f, ref)) return strings.operand(f, ref);
    if (isIntRef(f, ref)) return f.int(ref);
    if (ref.toIndex()) |i| return f.print("v{d}.val()", .{@backingInt(i)});
    switch (f.dg.ip.indexToKey(ref.toInterned().?)) {
        .float => |x| return f.print("{f}", .{Real{ .x = x }}),
        else => return f.dg.fail("a derived parameter default that is not a number", .{}), // else: Verify types every real operand
    }
}

/// Writes a real operand: a value, or a constant as an `Of(0)` value.
pub fn real(f: *Function, ref: Ref) Error!void {
    if (f.isSunk(ref)) |i| return f.inPlace(i);
    if (ref.toIndex()) |i| return f.print("v{d}", .{@backingInt(i)});
    switch (f.dg.ip.indexToKey(ref.toInterned().?)) {
        .float => |x| return f.print("S.con({f})", .{Real{ .x = x }}),
        .int => |n| return f.print("S.con({d}.0)", .{n.storage.small}),
        // §2.7 a string literal read as a number: its bytes' integer.
        .str => |t| return f.print("S.con({f})", .{Real{ .x = @floatFromInt(strings.strToInt(f.dg.ip.stringToSlice(t))) }}),
        else => return f.dg.fail("a real operand that is not a number", .{}), // else: Verify types every real operand
    }
}

/// Writes an integer operand.
pub fn int(f: *Function, ref: Ref) Error!void {
    if (f.isSunk(ref)) |i| return f.inPlace(i);
    if (ref.toIndex()) |i| return f.print("v{d}", .{@backingInt(i)});
    switch (f.dg.ip.indexToKey(ref.toInterned().?)) {
        .int => |n| switch (n.storage) {
            .small => |s| return f.print("@as(i64, {d})", .{s}),
            .big => return f.dg.fail("an integer constant wider than 64 bits", .{}),
        },
        // §2.7 a string literal read as a number: its bytes' integer.
        .str => |t| return f.print("@as(i64, {d})", .{strings.strToInt(f.dg.ip.stringToSlice(t))}),
        else => return f.dg.fail("an integer operand that is not an integer", .{}), // else: Verify types every integer operand
    }
}

/// Whether operand `ref` is an integer.
pub fn isIntRef(f: *Function, ref: Ref) bool {
    return isInt(f.dg.ip, f.dg.air.typeOf(f.dg.ip, ref));
}

/// Whether type `ty` is an integer.
pub fn isInt(ip: *const InternPool, ty: InternPool.Index) bool {
    if (ty == InternPool.Index.integer_type) return true;
    return switch (ip.indexToKey(ty)) {
        .int_type => true,
        else => false, // else: a real, a string or an array
    };
}

/// Starts a statement line at the current nesting, four spaces a level up to
/// `max_indent` levels: deeper statements share the last column, so a
/// 500-deep `if` chain is not megabytes of spaces (DV2).
pub fn line(f: *Function) Error!void {
    assert(f.indent <= Air.nesting_max + 1);
    // `@min` against a comptime bound narrows its type: widen before multiplying.
    const levels: usize = @min(f.indent, max_indent);
    try f.print("\n", .{});
    f.w.splatByteAll(' ', 4 * levels) catch return error.OutOfMemory;
}

/// The deepest indentation `line` writes, as the RTLIL emitter's.
const max_indent = 32;

/// Writes to the body.
pub fn print(f: *Function, comptime fmt: []const u8, args: anytype) Error!void {
    f.w.print(fmt, args) catch return error.OutOfMemory;
}

/// Writes `M.<name>` over one scalar type at mask `m` (`F.zL(S, m)`), each
/// operand widened to it.
pub fn kernel(f: *Function, m: Liveness.Mask, name: []const u8, ops: []const Ref) Error!void {
    assert(ops.len == 1 or ops.len == 2);
    try f.print("F.zLu(S, 0x{f}, M.{s}(F.zL(S, 0x{f})", .{ m, name, m });
    for (ops) |o| {
        try f.print(", F.zLw(S, 0x{f}, ", .{m});
        try f.real(o);
        try f.print(")", .{});
    }
    try f.print("))", .{});
}

/// Writes `slot`'s local name (`s<i>`, or `s<b>[i - b]` for a §3.2.2 array element).
pub fn writeSlot(f: *Function, slot: Inst.Index) Error!void {
    try f.print("{f}", .{f.slotName(slot)});
}

// ---- private ----

/// `genTree`'s own pre-pass: every `arg` instruction `i` can reach is
/// rendered here, outside any `block`/`cond_br`, before `treeInst` walks
/// the tree for real. A row's derive reads another row (its own `arg`,
/// `s.param_args`'s one Air instruction per row, shared by every read of
/// that parameter or localparam, never one per occurrence) from wherever
/// the expression names it; two of `||`'s/`&&`'s alternatives can each
/// name the same one (`dependent_control_rg.va`'s `ok`: both of `||`'s
/// right-hand alternatives read `r`). `treeInst`'s own `rendered`-gated
/// walk would otherwise declare it inside whichever branch's `{}` it
/// reaches first, leaving a later, sibling branch's read of the same
/// instruction an undeclared identifier. `seen` is this walk's own
/// dedup (never `rendered`: a non-`arg` instruction it only looks
/// through must still be rendered for real, in place, by `treeInst`).
fn hoistArgs(f: *Function, i: Inst.Index, seen: []bool, rendered: []bool, n: *u32) Error!void {
    const idx = @backingInt(i);
    if (seen[idx]) return;
    seen[idx] = true;
    const air = f.dg.air;
    const tag = air.instructions.items(.tag)[idx];
    const data = air.instructions.items(.data)[idx];
    if (tag == .arg) {
        rendered[idx] = true;
        try f.line();
        try f.print("const v{d} = ", .{idx});
        try f.genValue(i, tag, data);
        try f.print(";", .{});
        n.* += 1;
        return;
    }
    if (tag == .block) {
        const x = air.extraData(Air.Block, data.ty_pl.payload);
        for (air.body(x.end, x.data.body_len)) |bi| try hoistArgs(f, bi, seen, rendered, n);
        return;
    }
    var ops: Liveness.Operands = .{};
    ops.collect(air.*, tag, data, .core, f.dg.ip);
    for (ops.slice()) |o| if (o.toIndex()) |oi| try hoistArgs(f, oi, seen, rendered, n);
    if (tag == .cond_br) {
        const x = air.extraData(Air.CondBr, data.pl_op.payload);
        for (air.body(x.end, x.data.then_body_len)) |bi| try hoistArgs(f, bi, seen, rendered, n);
        for (air.body(x.end + x.data.then_body_len, x.data.else_body_len)) |bi| try hoistArgs(f, bi, seen, rendered, n);
    }
}

/// `genTree`'s own recursive renderer (never `genInst`/`genBody`: those
/// gate a value's `const v<i> = ...;` on `live.used`, computed for `core`
/// alone, so a value only a derived default reads would silently come up
/// one `const` short there). `i`'s operands and nested bodies are rendered
/// first, deduped by `rendered` (a shared operand, e.g. `a+a`, once).
fn treeInst(f: *Function, i: Inst.Index, rendered: []bool, n: *u32) Error!void {
    if (rendered[@backingInt(i)]) return;
    rendered[@backingInt(i)] = true;
    const air = f.dg.air;
    const idx = @backingInt(i);
    const tag = air.instructions.items(.tag)[idx];
    const data = air.instructions.items(.data)[idx];
    switch (tag) {
        .alloc, .load, .assign, .eload, .eassign, .probe, .loop, .repeat, .ret, .anew, .store, .fload, .iload, .path_prev, .path_acc => return f.dg.fail("a derived parameter default that reads `{t}`", .{tag}),
        .block => {
            const x = air.extraData(Air.Block, data.ty_pl.payload);
            try f.line();
            try f.print("const v{d}: {f} = b{d}: {{", .{ idx, try f.typeText(i), idx });
            try treeBody(f, air.body(x.end, x.data.body_len), rendered, n);
            try f.line();
            try f.print("}};", .{});
            n.* += 1;
            return;
        },
        else => {}, // else: `ops.collect` below reads its operands by class
    }
    var ops: Liveness.Operands = .{};
    ops.collect(air.*, tag, data, .core, f.dg.ip);
    for (ops.slice()) |o| if (o.toIndex()) |oi| try treeInst(f, oi, rendered, n);
    switch (tag) {
        .cond_br => {
            const x = air.extraData(Air.CondBr, data.pl_op.payload);
            try f.line();
            try f.print("if (", .{});
            try f.int(data.pl_op.operand);
            try f.print(" != 0) {{", .{});
            try treeBody(f, air.body(x.end, x.data.then_body_len), rendered, n);
            try f.line();
            try f.print("}} else {{", .{});
            try treeBody(f, air.body(x.end + x.data.then_body_len, x.data.else_body_len), rendered, n);
            try f.line();
            try f.print("}}", .{});
        },
        .br => {
            try f.line();
            if (data.br.operand == .none) {
                try f.print("break :b{d};", .{@backingInt(data.br.block_inst)});
                return;
            }
            try f.print("break :b{d} ", .{@backingInt(data.br.block_inst)});
            try f.widened(data.br.block_inst, data.br.operand);
            try f.print(";", .{});
        },
        .call => {
            const x = air.extraData(Air.Call, data.ty_pl.payload);
            const args: []const Inst.Ref = @ptrCast(air.extra[x.end..][0..x.data.args_len]);
            if (x.data.callee > std.math.maxInt(@typeInfo(vams.SysFn.Tag).@"enum".tag_type))
                return f.dg.fail("a derived parameter default that calls a user function", .{});
            const sys_tag: vams.SysFn.Tag = @fromBackingInt(@intCast(x.data.callee));
            // §3.3 string comparison and §9.14 `$clog2` are as pure as the
            // operators; §9.19 `$param_given` reads the card `derive` reads
            // (`$clog2`'s card-sized width, `Sema/sign.zig` `clog2Host`).
            if (sys_tag != .@"str$cmp" and sys_tag != .@"$clog2" and sys_tag != .@"$param_given" and !isHostSimparam(sys_tag, args, f.dg.ip)) return f.dg.fail("a derived parameter default that calls `{t}`", .{sys_tag});
            try f.line();
            try f.print("const v{d} = ", .{idx});
            try calls.gen(f, i, sys_tag, args);
            try f.print(";", .{});
            n.* += 1;
        },
        else => { // else: every other Air instruction takes the general case
            try f.line();
            try f.print("const v{d} = ", .{idx});
            try f.genValue(i, tag, data);
            try f.print(";", .{});
            n.* += 1;
        },
    }
}

/// `body`'s statements, one indent deeper, in their own declared order
/// (each declares before a later one in the same body reads it).
fn treeBody(f: *Function, body: []const Inst.Index, rendered: []bool, n: *u32) Error!void {
    assert(f.indent <= Air.nesting_max + 1);
    f.indent += 1;
    defer f.indent -= 1;
    for (body) |bi| try treeInst(f, bi, rendered, n);
}

/// W11/R17: whether `tag` is `$simparam` of any name but `"iteration"` or
/// `"dt"` (Table 9-27's two run-time ones): `calls.zig`'s `simparam`
/// renders every other name from `model` alone, a constant, or its own
/// (already-rendered) fallback argument — never `sim`.
fn isHostSimparam(tag: vams.SysFn.Tag, args: []const Ref, ip: *const InternPool) bool {
    if (tag != .@"$simparam" or args.len == 0) return false;
    const idx = args[0].toInterned() orelse return false;
    const name = switch (ip.indexToKey(idx)) {
        .str => |t| ip.stringToSlice(t),
        else => return false, // else: not a string literal
    };
    return !std.mem.eql(u8, name, "iteration") and !std.mem.eql(u8, name, "dt");
}

fn genInst(f: *Function, inst: Inst.Index) Error!void {
    const air = f.dg.air;
    const i = @backingInt(inst);
    const tag = air.instructions.items(.tag)[i];
    const data = air.instructions.items(.data)[i];
    const live = f.dg.live;
    switch (f.dg.fuse[i]) {
        .none => {},
        // `setup` reads no array (`setup.plan`).
        _ => |x| return if (f.phase == .setup) {} else f.genFused(inst, f.dg.fused[@backingInt(x)]),
    }
    // CP3a: a statement nothing written reads, a slot nothing reads.
    switch (tag) {
        .alloc => if (!live.slot_read[i]) return,
        .assign, .eassign, .block, .loop, .cond_br, .br, .repeat, .ret, .path_prev, .path_acc => if (!live.kept[i]) return,
        // `setup` runs no call for its effect (a task, a draw, an operator).
        .call => if (f.phase == .setup and !live.used[i]) return,
        else => {}, // else: a value (`used`), or a statement every phase writes
    }
    switch (tag) {
        .alloc => {
            // §3.2.2 an array's elements are its first slot's `[n]`.
            if (array.base(f.dg, i)) |b| {
                if (b == i) try f.genArraySlot(i);
                return;
            }
            try f.line();
            const kw = if (live.assigned[i]) "var" else "const";
            if (strings.isStrType(data.ty)) {
                // §3.3 a string slot; §5.10 a held one starts from its field.
                if (f.dg.held_field[i]) |field| {
                    f.uses.inst = true;
                    try f.print("{s} s{d}: []const u8 = inst.{s}.get();", .{ kw, i, field });
                } else try f.print("{s} s{d}: []const u8 = \"\";", .{ kw, i });
            } else if (f.dg.held_field[i]) |field| {
                // §5.10 the value the last accepted point left.
                f.uses.inst = true;
                if (isInt(f.dg.ip, data.ty))
                    try f.print("{s} s{d}: i64 = M.zInstI(S, inst, \"{s}\");", .{ kw, i, field })
                else
                    try f.print("{s} s{d}: F.zOf(S, 0x{f}) = F.zTo(S, 0x{f}, M.zInst(S, inst, \"{s}\"));", .{ kw, i, live.mask(i), live.mask(i), field });
            } else if (isInt(f.dg.ip, data.ty)) {
                try f.print("{s} s{d}: i64 = {s};", .{ kw, i, if (f.uninit(i)) uninit_int else "0" });
            } else if (data.ty == InternPool.Index.real_type) {
                try f.print("{s} s{d}: {f} = ", .{ kw, i, try f.realType(live.mask(i)) });
                try f.realStart(i);
                try f.print(";", .{});
            } else if (f.arrayOf(data.ty)) |a| {
                // §11.10 a scratch array: its storage is never zeroed; the
                // written-element mask `_m` says which elements hold a value.
                if (a.len > mask_elements_max) return f.dg.fail("a §3.2.2 array of {d} elements, past the {d} a written-element mask covers", .{ a.len, mask_elements_max });
                try f.print("var s{d}: [{d}]{f} = undefined; var s{d}_m: u64 = 0; _ = .{{ &s{d}, &s{d}_m }};", .{ i, a.len, f.elemText(a.elem, i), i, i, i });
                return;
            } else return f.dg.fail("a slot of type {d} (a string)", .{@backingInt(data.ty)});
            try f.print(" _ = &s{d};", .{i});
        },
        .assign => {
            const slot = data.bin_op.lhs.toIndex().?;
            if (f.arrayOf(f.dg.air.typeOfIndex(f.dg.ip, slot)) != null) return f.assignArray(slot, data.bin_op.rhs);
            if (f.patchedBase(@backingInt(slot))) |b| {
                try f.line();
                try f.print("{{ const k: i64 = {d}; ", .{@backingInt(slot) - b});
                return f.patchWrite(inst, b, data.bin_op.rhs);
            }
            try f.line();
            try f.print("{f} = ", .{f.slotName(slot)});
            try f.widened(slot, data.bin_op.rhs);
            try f.print(";", .{});
        },
        .block => {
            if (condAcc(f, inst)) |acc| return f.genCondAcc(inst, acc);
            try f.genBlock(inst);
        },
        .loop => {
            const x = air.extraData(Air.Block, data.ty_pl.payload);
            try f.line();
            try f.print("l{d}: while (true) {{", .{i});
            try f.nested(air.body(x.end, x.data.body_len));
            try f.line();
            try f.print("}}", .{});
        },
        .cond_br => {
            const x = air.extraData(Air.CondBr, data.pl_op.payload);
            const then_body = air.body(x.end, x.data.then_body_len);
            const else_body = air.body(x.end + x.data.then_body_len, x.data.else_body_len);
            // DV3: no empty `else`; an empty `then` is the negated test.
            const then_empty = f.fallsOnly(then_body);
            const else_empty = f.fallsOnly(else_body);
            try f.line();
            if (then_empty and else_empty) {
                // Both arms empty (a check only `say` writes): the test
                // alone, still evaluated, its operands still read.
                try f.print("_ = ", .{});
                try f.cond(data.pl_op.operand);
                return f.print(";", .{});
            }
            const negate = then_empty and !else_empty;
            try f.print("if ({s}", .{if (negate) "!(" else ""});
            try f.cond(data.pl_op.operand);
            try f.print("{s}) {{", .{if (negate) ")" else ""});
            if (!then_empty) try f.nested(then_body);
            if (then_empty and !else_empty) try f.nested(else_body);
            if (!then_empty and !else_empty) {
                try f.line();
                try f.print("}} else {{", .{});
                try f.nested(else_body);
            }
            try f.line();
            try f.print("}}", .{});
        },
        .br => {
            const blk = data.br.block_inst;
            if (f.dg.omit_br[i]) return;
            try f.line();
            if (data.br.operand == .none) return f.print("break :b{d};", .{@backingInt(blk)});
            try f.print("break :b{d} ", .{@backingInt(blk)});
            try f.widened(blk, data.br.operand);
            try f.print(";", .{});
        },
        .repeat => {
            try f.line();
            try f.print("continue :l{d};", .{@backingInt(data.repeat.loop_inst)});
        },
        .ret => {
            try f.line();
            try f.dg.genReturn(f);
        },
        .call => try calls.genCall(f, inst, data),
        // An array version is its slot's storage, written in place: a fresh
        // one is the mask's reset (`assignArray`), a load names the storage.
        .anew => {},
        .load => if (f.arrayOf(air.typeOfIndex(f.dg.ip, inst)) == null) try f.genValueStmt(inst, tag, data),
        .store => try f.genStore(data),
        .path_prev, .path_acc => try paths.genInst(f, inst, tag, data),
        else => try f.genValueStmt(inst, tag, data), // else: every other tag is a value: written when something reads it
    }
}

/// A labelled block: `b<i>: { ... }`, `const v<i>: T = b<i>: { ... };` when
/// it yields a value something reads.
fn genBlock(f: *Function, inst: Inst.Index) Error!void {
    const air = f.dg.air;
    const i = @backingInt(inst);
    const data = air.instructions.items(.data)[i];
    assert(air.instructions.items(.tag)[i] == .block);
    const x = air.extraData(Air.Block, data.ty_pl.payload);
    // DV3: a void block no `br` names is its statements, in place (every
    // name in it is unique to its instruction), unless they may end in a
    // jump: Zig refuses a statement after one in the same body, and the
    // braces keep what follows reachable.
    // `setup` drops a jump out of control it cannot spell (`setup_ctl`).
    const label = f.dg.need_label[i] and (f.phase != .setup or f.breaksTo(air.body(x.end, x.data.body_len), inst, 0));
    if (data.ty_pl.ty == .none and !label and f.fallsThrough(air.body(x.end, x.data.body_len), 0))
        return f.genBody(air.body(x.end, x.data.body_len));
    try f.line();
    if (data.ty_pl.ty != .none and f.dg.live.used[i]) {
        try f.print("const v{d}: {f} = ", .{ i, try f.typeText(inst) });
    } else if (data.ty_pl.ty != .none) try f.print("_ = ", .{});
    if (label) try f.print("b{d}: ", .{i});
    try f.print("{{", .{});
    try f.nested(air.body(x.end, x.data.body_len));
    try f.line();
    try f.print("}}{s}", .{if (data.ty_pl.ty != .none) ";" else ""});
}

/// Whether `body` (nested bodies too) writes a `break` to `block`: a kept
/// `br` naming it that is not omitted. Bounded by `Air.nesting_max`.
fn breaksTo(f: *const Function, body: []const Inst.Index, block: Inst.Index, depth: u32) bool {
    assert(depth <= Air.nesting_max + 1);
    const air = f.dg.air;
    for (body) |inst| {
        const i = @backingInt(inst);
        if (!f.dg.live.kept[i]) continue;
        const data = air.instructions.items(.data)[i];
        switch (air.instructions.items(.tag)[i]) {
            .br => if (data.br.block_inst == block and !f.dg.omit_br[i]) return true,
            .block, .loop => {
                const x = air.extraData(Air.Block, data.ty_pl.payload);
                if (f.breaksTo(air.body(x.end, x.data.body_len), block, depth + 1)) return true;
            },
            .cond_br => {
                const x = air.extraData(Air.CondBr, data.pl_op.payload);
                if (f.breaksTo(air.body(x.end, x.data.then_body_len + x.data.else_body_len), block, depth + 1)) return true;
            },
            else => {}, // else: no jump
        }
    }
    return false;
}

/// A conditional accumulation `if (c) acc = acc + x;` (K5): the block's
/// then-body is pure values, then its `assign`s, then the `br`; one
/// `assign` writes `fadd(load slot, x)` (the accumulation), the others any
/// value (a §5.6.1.3 contribution's flag, say); the else-body only the `br`.
const CondAcc = struct {
    cond: Ref,
    /// The then-body's values, written as they are (`sum` among them).
    values: []const Inst.Index,
    /// The then-body's `assign`s, the accumulation's at `acc_at`.
    assigns: []const Inst.Index,
    acc_at: u32,
    /// The accumulation's `fadd`, the one value the `.optimized` form skips.
    sum: Inst.Index,
    /// The `fadd`'s operand that is the slot's load, and the other one.
    acc: Ref,
    term: Ref,
};

/// The most instructions a conditional accumulation's then-body may hold:
/// past it, the branch stays.
const cond_acc_body_max = 32;

/// `block`'s conditional accumulation, or null. Only `core`'s body (`mode`
/// in scope) and only arithmetic that cannot trap qualifies, since the
/// `.optimized` form computes the then-body whether or not `c` holds.
fn condAcc(f: *Function, block: Inst.Index) ?CondAcc {
    if (f.phase != .core) return null;
    const air = f.dg.air;
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    const bd = datas[@backingInt(block)];
    if (bd.ty_pl.ty != .none) return null;
    const bx = air.extraData(Air.Block, bd.ty_pl.payload);
    const body = air.body(bx.end, bx.data.body_len);
    if (body.len != 1 or tags[@backingInt(body[0])] != .cond_br) return null;
    const br = datas[@backingInt(body[0])];
    const cx = air.extraData(Air.CondBr, br.pl_op.payload);
    const then = air.body(cx.end, cx.data.then_body_len);
    const els = air.body(cx.end + cx.data.then_body_len, cx.data.else_body_len);
    if (!isBreakOf(f, els, block) or then.len < 3 or then.len > cond_acc_body_max) return null;
    if (!isBreakOf(f, then[then.len - 1 ..], block)) return null;
    // Values first, then assigns: a load never reads a slot this body wrote.
    var n_values: usize = 0;
    while (n_values < then.len - 1 and tags[@backingInt(then[n_values])] != .assign) : (n_values += 1) {
        const p = then[n_values];
        if (f.dg.fuse[@backingInt(p)] != .none) return null;
        switch (tags[@backingInt(p)]) {
            .fadd, .fsub, .fmul, .fdiv, .fneg => {},
            .load => if (air.typeOfIndex(f.dg.ip, p) != InternPool.Index.real_type) return null,
            else => return null, // else: a call, a store, a branch, an integer: kept under its branch
        }
    }
    const values = then[0..n_values];
    const assigns = then[n_values .. then.len - 1];
    if (values.len == 0 or assigns.len == 0) return null;
    // Every statement after the values is an `assign` before any is read as
    // one (a call or a nested block past them keeps the branch), and each is
    // written (CP3b): this form writes every one of them.
    for (assigns) |a| if (tags[@backingInt(a)] != .assign or !f.dg.live.kept[@backingInt(a)]) return null;
    var found: ?struct { at: u32, sum: Inst.Index, acc: Ref, term: Ref } = null;
    for (assigns, 0..) |a, k| {
        assert(tags[@backingInt(a)] == .assign);
        const ad = datas[@backingInt(a)].bin_op;
        const slot = ad.lhs.toIndex() orelse return null;
        if (air.typeOfIndex(f.dg.ip, slot) != InternPool.Index.real_type) return null;
        if (array.base(f.dg, @backingInt(slot)) != null or f.dg.held_field[@backingInt(slot)] != null) return null;
        for (assigns[0..k]) |b| if (datas[@backingInt(b)].bin_op.lhs == ad.lhs) return null;
        if (found != null) continue;
        const add = ad.rhs.toIndex() orelse continue;
        if (tags[@backingInt(add)] != .fadd or std.mem.findScalar(Inst.Index, values, add) == null) continue;
        // FX47: a hoisted sum reads its `Model.su` field; Liveness marks no
        // operand of a leaf, so none is declared to respell.
        if (f.dg.live.leaf) |lf| if (lf[@backingInt(add)]) continue;
        const sum = datas[@backingInt(add)].bin_op;
        const acc, const term = if (isLoadOf(f, sum.lhs, slot)) .{ sum.lhs, sum.rhs } else if (isLoadOf(f, sum.rhs, slot)) .{ sum.rhs, sum.lhs } else continue;
        // The sum is read by its assign alone, so the `.optimized` form,
        // which spells the sum itself, can leave it unwritten.
        if (readsOther(f, values, assigns, a, add)) continue;
        found = .{ .at = @intCast(k), .sum = add, .acc = acc, .term = term };
    }
    const acc = found orelse return null;
    assert(acc.at < assigns.len);
    return .{ .cond = br.pl_op.operand, .values = values, .assigns = assigns, .acc_at = acc.at, .sum = acc.sum, .acc = acc.acc, .term = acc.term };
}

fn isBreakOf(f: *Function, body: []const Inst.Index, block: Inst.Index) bool {
    if (body.len != 1) return false;
    const i = @backingInt(body[0]);
    if (f.dg.air.instructions.items(.tag)[i] != .br) return false;
    const br = f.dg.air.instructions.items(.data)[i].br;
    return br.block_inst == block and br.operand == .none;
}

/// Whether anything in `values` or `assigns` but assign `own` reads `v`.
fn readsOther(f: *Function, values: []const Inst.Index, assigns: []const Inst.Index, own: Inst.Index, v: Inst.Index) bool {
    const tags = f.dg.air.instructions.items(.tag);
    const datas = f.dg.air.instructions.items(.data);
    const r = Ref.fromIndex(v);
    for (values) |p| {
        const d = datas[@backingInt(p)];
        const reads = switch (tags[@backingInt(p)]) {
            .fadd, .fsub, .fmul, .fdiv => d.bin_op.lhs == r or d.bin_op.rhs == r,
            .fneg, .load => d.un_op == r,
            else => unreachable, // else: `condAcc` admits only these values
        };
        if (reads) return true;
    }
    for (assigns) |a| if (a != own and datas[@backingInt(a)].bin_op.rhs == r) return true;
    return false;
}

fn isLoadOf(f: *Function, ref: Ref, slot: Inst.Index) bool {
    const i = ref.toIndex() orelse return false;
    if (f.dg.air.instructions.items(.tag)[@backingInt(i)] != .load) return false;
    return f.dg.air.instructions.items(.data)[@backingInt(i)].un_op == Ref.fromIndex(slot);
}

/// K5: under `.optimized`, `acc = acc + (if (c) x else 0)`: the select
/// feeds the add, so the accumulation chain is one add per term and no
/// branch; each other assign of the body becomes `s = if (c) v else s`.
/// Not under `.strict`: `-0.0 + 0.0` is `+0.0`, where the branch leaves
/// `-0.0` (§11.9's versioned unit holds the fast body to an ulp bound, the
/// strict one to the bit), so the strict text is the block as written.
fn genCondAcc(f: *Function, block: Inst.Index, acc: CondAcc) Error!void {
    assert(f.phase == .core);
    assert(acc.values.len + acc.assigns.len < cond_acc_body_max);
    assert(acc.acc_at < acc.assigns.len);
    const datas = f.dg.air.instructions.items(.data);
    try f.line();
    try f.print("if (comptime mode == .optimized) {{", .{});
    {
        f.indent += 1;
        defer f.indent -= 1;
        for (acc.values) |p| if (p != acc.sum) try f.genInst(p);
        for (acc.assigns, 0..) |a, k| {
            const slot = datas[@backingInt(a)].bin_op.lhs.toIndex().?;
            const m = f.dg.live.mask(@backingInt(slot));
            try f.line();
            try f.print("{f} = F.zTo(S, 0x{f}, ", .{ f.slotName(slot), m });
            if (k == acc.acc_at) {
                try f.print("(", .{});
                try f.real(acc.acc);
                try f.print(").add(if (", .{});
                try f.int(acc.cond);
                try f.print(" != 0) F.zTo(S, 0x{f}, ", .{m});
                try f.real(acc.term);
                try f.print(") else F.zTo(S, 0x{f}, S.con(0.0))));", .{m});
            } else {
                try f.print("if (", .{});
                try f.int(acc.cond);
                try f.print(" != 0) F.zTo(S, 0x{f}, ", .{m});
                try f.real(datas[@backingInt(a)].bin_op.rhs);
                try f.print(") else {f});", .{f.slotName(slot)});
            }
        }
    }
    try f.line();
    try f.print("}} else {{", .{});
    {
        f.indent += 1;
        defer f.indent -= 1;
        try f.genBlock(block);
    }
    try f.line();
    try f.print("}}", .{});
}

/// `const v<i> = <value>;` when something reads instruction `inst`.
fn genValueStmt(f: *Function, inst: Inst.Index, tag: Inst.Tag, data: Inst.Data) Error!void {
    const used = f.dg.live.used[@backingInt(inst)];
    // A value kept for its check (`Liveness.mayStop`) nothing written reads.
    const checked = !used and f.dg.live.kept[@backingInt(inst)];
    if (!used and !checked) return;
    // DV3: written where its one reader reads it.
    if (f.sinking and f.dg.sunk[@backingInt(inst)]) return;
    try f.line();
    try f.print("const v{d} = ", .{@backingInt(inst)});
    try f.genValue(inst, tag, data);
    try f.print(";", .{});
    if (checked) try f.print(" _ = v{d};", .{@backingInt(inst)});
    if (f.phase == .setup) try setup.store(f, inst);
}

/// Whether `body` writes nothing: one `br` that falls through, or (in a
/// pruned phase) no kept statement but such a `br`.
fn fallsOnly(f: *const Function, body: []const Inst.Index) bool {
    assert(body.len != 0);
    const live = f.dg.live;
    if (!live.pruned) return body.len == 1 and f.dg.omit_br[@backingInt(body[0])];
    for (body) |inst| {
        const i = @backingInt(inst);
        if (live.kept[i] and !f.dg.omit_br[i]) return false;
    }
    return true;
}

fn slotName(f: *const Function, slot: Inst.Index) SlotName {
    const i = @backingInt(slot);
    return .{ .i = i, .base = array.base(f.dg, i) };
}

/// §3.2.2 a declared array's one slot, at its first element's `alloc`: a
/// `[n]` of the element type, each element from its §5.10 held field (DV1:
/// a loop, not a line per element), else zero.
/// VerA's `vera_scratch = "uninit"` (§2.9): whether slot `i` starts each
/// evaluation unwritten (`Device.uninit`).
fn uninit(f: *const Function, i: u32) bool {
    return std.mem.findScalar(Air.Inst.Index, f.dg.device.uninit.items, @fromBackingInt(i)) != null;
}

/// An unwritten integer under runtime safety (the old `render_array`).
const uninit_int = "if (std.debug.runtime_safety) std.math.minInt(i64) else 0";

/// A real slot's value at evaluation start: zero, or for an `uninit`
/// scratch slot under runtime safety NaN in the value and every lane
/// (`scale` carries the NaN into each), so a read before a write shows.
fn realStart(f: *Function, i: u32) Error!void {
    const m = f.dg.live.mask(i);
    if (!f.uninit(i)) {
        if (!f.aliasing) return f.print("F.zTo(S, 0x{f}, S.con(0.0))", .{m});
        try f.useMask(m, true);
        return f.print("Z_{f}", .{m});
    }
    try f.print("if (std.debug.runtime_safety) F.zTo(S, 0x{0f}, S.con(std.math.nan(f64))).scale(std.math.nan(f64)) else F.zTo(S, 0x{0f}, S.con(0.0))", .{m});
}

fn genArraySlot(f: *Function, i: u32) Error!void {
    const n = state.arrayLen(f.dg, i).?;
    const live = f.dg.live;
    const ty = f.dg.air.instructions.items(.data)[i].ty;
    const is_int = isInt(f.dg.ip, ty);
    if (strings.isStrType(ty)) {
        // §3.3 a string array: each element a `[]const u8`, "" until written;
        // §5.10 a held one starts from its field's elements.
        var written = false;
        for (live.assigned[i..][0..Air.arraySlots(n)]) |a| written = written or a;
        try f.line();
        const kw = if (written) "var" else "const";
        if (f.dg.held_field[i]) |field| {
            f.uses.inst = true;
            return f.print("{s} s{d}: [{d}][]const u8 = h{d}: {{ var ha: [{d}][]const u8 = undefined; for (&ha, &inst.{s}) |*he, *e| he.* = e.get(); break :h{d} ha; }}; _ = &s{d};", .{ kw, i, n, i, n, field, i, i });
        }
        return f.print("{s} s{d}: [{d}][]const u8 = @splat(\"\"); _ = &s{d};", .{ kw, i, n, i });
    }
    if (!is_int and ty != InternPool.Index.real_type) return f.dg.fail("an array slot of type {d}", .{@backingInt(ty)});
    if (state.isWork(f.dg, i)) {
        // ponytail: ceiling: each evaluation refills a work array
        // (`state.isWork`) whole, every element and lane. Upgrade: a
        // per-element written mark in place of the refill.
        // §5.10 the values the last accepted point left (no lane: a held
        // value is a constant of this evaluation), else §3.2's zero.
        f.uses.inst = true;
        try f.line();
        if ((try state.workLanes(f.dg, i)).len != 0) {
            if (f.dg.held_field[i]) |field| return f.print("for (&inst.work{d}, &inst.{s}) |*e, h| {{ e.* = @splat(0); e[0] = h; }}", .{ i, field });
            return f.print("for (&inst.work{d}) |*e| e.* = @splat(0);", .{i});
        }
        if (f.dg.held_field[i]) |field| return f.print("@memcpy(&inst.work{d}, &inst.{s});", .{ i, field });
        return f.print("@memset(&inst.work{d}, 0);", .{i});
    }
    assert(live.mask(i).eql(live.mask(i + Air.arraySlots(n) - 1)));
    var assigned = false;
    for (live.assigned[i..][0..Air.arraySlots(n)]) |a| assigned = assigned or a;
    const kw = if (assigned) "var" else "const";
    const elem: TypeText = .{ .int = is_int, .mask = live.mask(i) };
    try f.line();
    if (f.dg.held_sites[i]) |sites| {
        // #82: no frame copy; each store site's (written, index, value).
        // No `inst` read here: `patchRead` records its own.
        for (0..sites.len) |j| {
            try f.print("var s{0d}_w{1d} = false; var s{0d}_k{1d}: i64 = 0; var s{0d}_v{1d}: {2f} = ", .{ i, j, elem });
            if (is_int) try f.print("0;", .{}) else try f.print("F.zTo(S, 0x{f}, S.con(0.0));", .{live.mask(i)});
            try f.print(" _ = .{{ &s{0d}_w{1d}, &s{0d}_k{1d}, &s{0d}_v{1d} }};", .{ i, j });
        }
        return;
    }
    if (f.dg.held_field[i]) |field| {
        // §5.10 the values the last accepted point left.
        f.uses.inst = true;
        try f.print("{s} s{d}: [{d}]{f} = h{d}: {{ var ha: [{d}]{f} = undefined; for (&ha, 0..) |*he, hk| he.* = ", .{ kw, i, n, elem, i, n, elem });
        if (is_int) try f.print("M.zInstIA(S, inst, \"{s}\", hk)", .{field}) else try f.print("F.zTo(S, 0x{f}, M.zInstA(S, inst, \"{s}\", hk))", .{ live.mask(i), field });
        try f.print("; break :h{d} ha; }};", .{i});
    } else if (is_int) {
        try f.print("{s} s{d}: [{d}]i64 = @splat({s});", .{ kw, i, n, if (f.uninit(i)) uninit_int else "0" });
    } else {
        try f.print("{s} s{d}: [{d}]{f} = @splat(", .{ kw, i, n, elem });
        try f.realStart(i);
        try f.print(");", .{});
    }
    try f.print(" _ = &s{d};", .{i});
}

/// The first slot of the patched held array (#82, `state.planPatches`)
/// slot `i` is an element of, or null.
fn patchedBase(f: *const Function, i: u32) ?u32 {
    const b = array.base(f.dg, i) orelse return null;
    return if (f.dg.held_sites[b] != null) b else null;
}

/// After `{ const k: i64 = <index>; `: store site `inst` of patched array
/// `b` records `(true, k, value)` when `k` is inside the array (§3.2.2: an
/// index outside writes nothing), and closes the block.
fn patchWrite(f: *Function, inst: Inst.Index, b: u32, value: Ref) Error!void {
    const j = f.dg.held_site_of[@backingInt(inst)];
    assert(j != state.no_site);
    try f.print("if (k >= 0 and k < {d}) {{ s{1d}_w{2d} = true; s{1d}_k{2d} = k; s{1d}_v{2d} = ", .{ state.arrayLen(f.dg, b).?, b, j });
    if (isInt(f.dg.ip, f.dg.air.instructions.items(.data)[b].ty)) try f.int(value) else try f.widened(@fromBackingInt(b), value);
    try f.print("; }} }}", .{});
}

/// After `<label>: { const k: i64 = <index>; `: element `k` of patched
/// array `b`: the latest written site that wrote it (sites run in source
/// order, once each), else the `Instance` field, else (outside the array)
/// `oob` or the element type's zero. Closes the block.
fn patchRead(f: *Function, inst: Inst.Index, b: u32, oob: ?Ref) Error!void {
    const sites = f.dg.held_sites[b].?;
    const field = f.dg.held_field[b].?;
    const is_int = isInt(f.dg.ip, f.dg.air.instructions.items(.data)[b].ty);
    const m = f.dg.live.mask(b);
    f.uses.inst = true;
    try f.print("break :{f} ", .{Label{ .i = @backingInt(inst) }});
    var j = sites.len;
    while (j > 0) {
        j -= 1;
        try f.print("if (s{0d}_w{1d} and s{0d}_k{1d} == k) s{0d}_v{1d} else ", .{ b, j });
    }
    try f.print("if (k >= 0 and k < {d}) ", .{state.arrayLen(f.dg, b).?});
    if (is_int) try f.print("M.zInstIA(S, inst, \"{s}\", @intCast(k)) else ", .{field}) else try f.print("F.zTo(S, 0x{f}, M.zInstA(S, inst, \"{s}\", @intCast(k))) else ", .{ m, field });
    if (oob) |v| try f.widened(inst, v) else if (is_int) try f.print("0", .{}) else try f.print("F.zTo(S, 0x{f}, S.con(0.0))", .{m});
    try f.print("; }}", .{});
}

/// A run-time-index chain over a §3.2.2 array (`array.zig`) as one indexed
/// read or write: an index outside the array reads the chain's constant
/// and writes nothing, as the chain did.
fn genFused(f: *Function, inst: Inst.Index, row: array.Fused) Error!void {
    const a = f.dg.device.arrays.items[row.group];
    const b = @backingInt(a.slot);
    const live = f.dg.live;
    assert(live.mask(b).eql(live.mask(b + Air.arraySlots(a.count) - 1)));
    switch (row.kind) {
        .read => {
            const i = @backingInt(inst);
            if (!live.used[i]) return;
            // The chain's value carries its elements' lanes, the array's.
            assert(live.mask(i).eql(live.mask(b)));
            try f.line();
            try f.print("const v{d} = {f}: {{ const k: i64 = ", .{ i, Label{ .i = i } });
            try f.int(row.k);
            if (f.dg.held_sites[b] != null) {
                try f.print("; ", .{});
                try f.patchRead(inst, b, row.v);
                return f.print(";", .{});
            }
            if (state.isWork(f.dg, b)) {
                f.uses.inst = true;
                if (isInt(f.dg.ip, f.dg.air.instructions.items(.data)[b].ty))
                    try f.print("; break :{f} if (k >= 0 and k < {d}) inst.work{d}[@intCast(k)] else ", .{ Label{ .i = i }, a.count, b })
                else if ((try state.workLanes(f.dg, b)).len != 0)
                    try f.print("; break :{f} if (k >= 0 and k < {d}) work{d}Get(S, &inst.work{d}[@intCast(k)]) else ", .{ Label{ .i = i }, a.count, b, b })
                else
                    try f.print("; break :{f} if (k >= 0 and k < {d}) F.zTo(S, 0x{f}, S.con(inst.work{d}[@intCast(k)])) else ", .{ Label{ .i = i }, a.count, live.mask(b), b });
            } else try f.print("; break :{f} if (k >= 0 and k < {d}) s{d}[@intCast(k)] else ", .{ Label{ .i = i }, a.count, b });
            try f.widened(inst, row.v);
            try f.print("; }};", .{});
        },
        .write => {
            try f.line();
            try f.print("{{ const k: i64 = ", .{});
            try f.int(row.k);
            if (f.dg.held_sites[b] != null) {
                try f.print("; ", .{});
                return f.patchWrite(inst, b, row.v);
            }
            if (state.isWork(f.dg, b)) {
                f.uses.inst = true;
                const is_int = isInt(f.dg.ip, f.dg.air.instructions.items(.data)[b].ty);
                if ((try state.workLanes(f.dg, b)).len != 0) {
                    try f.print("; if (k >= 0 and k < {d}) work{d}Put(&inst.work{d}[@intCast(k)], ", .{ a.count, b, b });
                    try f.widened(a.slot, row.v);
                    return f.print("); }}", .{});
                }
                try f.print("; if (k >= 0 and k < {d}) inst.work{d}[@intCast(k)] = ", .{ a.count, b });
                if (is_int) try f.int(row.v) else {
                    try f.print("(", .{});
                    try f.widened(a.slot, row.v);
                    try f.print(").val()", .{});
                }
                return f.print("; }}", .{});
            }
            try f.print("; if (k >= 0 and k < {d}) s{d}[@intCast(k)] = ", .{ a.count, b });
            try f.widened(a.slot, row.v);
            try f.print("; }}", .{});
        },
    }
}

/// §3.2.2 the array slot a version reads: a `load` of it, or a `store` made
/// from one. Null for any other shape (a fresh `anew` read before it is
/// stored to a slot), which this backend does not spell.
fn rootSlot(f: *Function, ref: Ref) ?Inst.Index {
    var r = ref;
    // A chain of stores is as long as the body.
    for (0..f.dg.air.instructions.len + 1) |_| {
        const i = r.toIndex() orelse return null;
        const data = f.dg.air.instructions.items(.data)[@backingInt(i)];
        switch (f.dg.air.instructions.items(.tag)[@backingInt(i)]) {
            .load => return data.un_op.toIndex(),
            .store => r = data.pl_op.operand,
            else => return null, // else: an `anew`, a `select` or `block` of versions
        }
    }
    unreachable; // the chain walked every instruction
}

/// `slot = rhs` for an array slot: a fresh version is the per-evaluation
/// reset, one word (§11.10: no memset); a version stored from the slot's
/// own is already in place.
fn assignArray(f: *Function, slot: Inst.Index, rhs: Ref) Error!void {
    const i = rhs.toIndex() orelse return f.dg.fail("an array slot assigned a constant", .{});
    if (f.dg.air.instructions.items(.tag)[@backingInt(i)] == .anew) {
        try f.line();
        return f.print("s{d}_m = 0;", .{@backingInt(slot)});
    }
    if (f.rootSlot(rhs) != slot) return f.dg.fail("an array version assigned to a slot it was not read from", .{});
}

/// `store`: element `index` of the version's storage set to `value`, its
/// mask bit with it; an index outside the array writes nothing (§3.2.2).
fn genStore(f: *Function, data: Inst.Data) Error!void {
    const bin = f.dg.air.extraData(Air.Bin, data.pl_op.payload).data;
    const slot = f.rootSlot(data.pl_op.operand) orelse return f.dg.fail("a store into an array version that no slot holds", .{});
    const s = @backingInt(slot);
    const a = f.arrayOf(f.dg.air.typeOfIndex(f.dg.ip, slot)).?;
    try f.line();
    try f.print("{{ const k: i64 = ", .{});
    try f.int(bin.lhs);
    try f.print("; if (k >= 0 and k < {d}) {{ s{d}[@intCast(k)] = ", .{ a.len, s });
    if (strings.isStrType(a.elem)) try strings.operand(f, bin.rhs) else if (isInt(f.dg.ip, a.elem)) try f.int(bin.rhs) else try f.widened(slot, bin.rhs);
    try f.print("; s{d}_m |= @as(u64, 1) << @intCast(k); }} }}", .{s});
}

/// `fload`/`iload`: element `index` when its mask bit says it was written,
/// else the element type's zero (§3.2.2: an unwritten element, or one
/// outside the array, reads 0).
fn genLoad(f: *Function, inst: Inst.Index, data: Inst.Data) Error!void {
    const slot = f.rootSlot(data.bin_op.lhs) orelse return f.dg.fail("a load from an array version that no slot holds", .{});
    const s = @backingInt(slot);
    const a = f.arrayOf(f.dg.air.typeOfIndex(f.dg.ip, slot)).?;
    try f.print("{f}: {{ const k: i64 = ", .{Label{ .i = @backingInt(inst) }});
    try f.int(data.bin_op.rhs);
    try f.print("; break :{f} if (k >= 0 and k < {d} and (s{d}_m >> @intCast(k)) & 1 != 0) s{d}[@intCast(k)] else ", .{ Label{ .i = @backingInt(inst) }, a.len, s, s });
    if (strings.isStrType(a.elem)) try f.print("\"\"; }}", .{}) else if (isInt(f.dg.ip, a.elem)) try f.print("0; }}", .{}) else try f.print("F.zTo(S, 0x{f}, S.con(0.0)); }}", .{f.dg.live.mask(s)});
}

/// The length and element type of array type `ty`, or null.
fn arrayOf(f: *Function, ty: InternPool.Index) ?InternPool.Key.ArrayType {
    if (ty == .none) return null;
    return switch (f.dg.ip.indexToKey(ty)) {
        .array_type => |a| a,
        else => null, // else: a scalar or a string
    };
}

/// An array slot's element type: an `i64`, or the family value at the
/// slot's mask.
fn elemText(f: *Function, elem: InternPool.Index, slot: u32) TypeText {
    return .{ .int = isInt(f.dg.ip, elem), .mask = f.dg.live.mask(slot), .str = strings.isStrType(elem) };
}

/// `a + k`, `a - k`, `k·a` (and `k + b`, `k - b`, `k·b`) with `k` free of
/// lanes, as the old device spells them (`render_op.zig` `arithOpen`):
/// `addC` and `scale` skip the zero-lane add and multiply `.strict` will
/// not fold. The value is the same IEEE operation with its operands
/// swapped; `addC` copies the lanes where `add` adds `+0.0`. Taken when
/// the other side carries lanes (the residue), or when `k` is a literal or
/// a card parameter (shorter text, no `S.con`); two lane-free values that
/// would need `.val()` stay `add`/`mul`, which have no lanes to skip.
/// False, and nothing written, when not taken, or when writing `b` first
/// would move a sunk `a` that can stop the process after it.
fn genOneSided(f: *Function, tag: Inst.Tag, a: Ref, b: Ref) Error!bool {
    assert(tag == .fadd or tag == .fsub or tag == .fmul);
    const live = f.dg.live;
    const free_a = live.maskOf(a).isZero();
    const free_b = live.maskOf(b).isZero();
    if (free_b and (!free_a or f.isLiteral(b))) {
        try f.print("(", .{});
        try f.real(a);
        try f.print(").{s}(", .{if (tag == .fmul) "scale" else "addC"});
        try f.constOf(b, tag == .fsub);
        try f.print(")", .{});
        return true;
    }
    if (!free_a or !(!free_b or f.isLiteral(a))) return false;
    if (f.isSunk(a)) |i| if (!quiet(f.dg.air.instructions.items(.tag)[@backingInt(i)])) return false;
    try f.print("(", .{});
    try f.real(b);
    try f.print("){s}.{s}(", .{ if (tag == .fsub) ".neg()" else "", if (tag == .fmul) "scale" else "addC" });
    try f.constOf(a, false);
    try f.print(")", .{});
    return true;
}

/// Whether `constOf` writes `ref` without `.val()`: a constant, or a sunk
/// card parameter.
fn isLiteral(f: *const Function, ref: Ref) bool {
    const i = f.isSunk(ref) orelse return ref.toInterned() != null;
    return f.dg.air.instructions.items(.tag)[@backingInt(i)] == .arg;
}

/// Lane-free real operand `ref` as an `f64` expression, negated when
/// `neg`: a constant as its literal (negated in the literal), a card
/// parameter as `model.<name>`, anything else as `(<value>).val()`
/// (`render_op.zig` `writeConst`, `writeNegConst`).
fn constOf(f: *Function, ref: Ref, neg: bool) Error!void {
    assert(f.dg.live.maskOf(ref).isZero());
    const sign: f64 = if (neg) -1.0 else 1.0;
    if (ref.toInterned()) |ii| return switch (f.dg.ip.indexToKey(ii)) {
        .float => |x| f.print("{f}", .{Real{ .x = sign * x }}),
        .int => |n| f.print("{f}", .{Real{ .x = sign * @as(f64, @floatFromInt(n.storage.small)) }}),
        .str => |t| f.print("{f}", .{Real{ .x = sign * @as(f64, @floatFromInt(strings.strToInt(f.dg.ip.stringToSlice(t)))) }}),
        else => f.dg.fail("a real operand that is not a number", .{}), // else: Verify types every real operand
    };
    const i = ref.toIndex().?;
    if (f.isSunk(ref) != null and f.dg.air.instructions.items(.tag)[@backingInt(i)] == .arg) {
        f.uses.model = true;
        return f.print("{s}model.{f}", .{ if (neg) "-" else "", Ident{ .name = f.dg.paramName(f.dg.air.instructions.items(.data)[@backingInt(i)].ty_index.index) } });
    }
    try f.print("{s}", .{if (neg) "-((" else "("});
    try f.real(ref);
    try f.print(").val(){s}", .{if (neg) ")" else ""});
}

/// Writes a value instruction's expression.
fn genValue(f: *Function, inst: Inst.Index, tag: Inst.Tag, data: Inst.Data) Error!void {
    const i = @backingInt(inst);
    const m = f.dg.live.mask(i);
    // CP4: a body's hoisted value (never `genTree`'s: `derive` runs before `setup`).
    if (f.dg.live.leaf) |lf| if (f.sinking and lf[i]) return setup.leaf(f, inst);
    switch (tag) {
        .arg => {
            f.uses.model = true;
            const k = data.ty_index.index;
            const name = f.dg.paramName(k);
            if (isInt(f.dg.ip, data.ty_index.ty) or strings.isStrType(data.ty_index.ty)) return f.print("model.{f}", .{Ident{ .name = name }});
            return f.print("S.con(model.{f})", .{Ident{ .name = name }});
        },
        .probe => {
            f.uses.x = true;
            return f.print("x[{d}]", .{data.ty_index.index});
        },
        .load => {
            const slot = @backingInt(data.un_op.toIndex().?);
            if (f.patchedBase(slot)) |b| {
                try f.print("{f}: {{ const k: i64 = {d}; ", .{ Label{ .i = @backingInt(inst) }, slot - b });
                return f.patchRead(inst, b, null);
            }
            return f.print("{f}", .{f.slotName(data.un_op.toIndex().?)});
        },
        // §4.2.4 real arithmetic over the family's methods.
        .fadd, .fsub, .fmul, .fdiv => {
            if (tag != .fdiv and try f.genOneSided(tag, data.bin_op.lhs, data.bin_op.rhs)) return;
            try f.print("(", .{});
            try f.real(data.bin_op.lhs);
            try f.print(").{s}(", .{switch (tag) {
                .fadd => "add",
                .fsub => "sub",
                .fmul => "mul",
                else => "div", // else: the prong's four tags
            }});
            try f.real(data.bin_op.rhs);
            return f.print(")", .{});
        },
        .fneg, .exp, .sin, .cos, .tanh, .sinh, .cosh, .atan, .expm1 => {
            try f.print("(", .{});
            try f.real(data.un_op);
            return f.print(").{s}()", .{switch (tag) {
                .fneg => "neg",
                .exp => "exp",
                .sin => "sin",
                .cos => "cos",
                .tanh => "tanh",
                .sinh => "sinh",
                .cosh => "cosh",
                .atan => "atan",
                else => "expm1", // else: the prong's tags
            }});
        },
        // §4.3.2 the one-bound domains, checked where they run.
        .sqrt, .ln, .ln1p => {
            try f.print("M.{s}(S, ", .{switch (tag) {
                .sqrt => "zSqrtD",
                .ln => "zLnD",
                else => "zLn1pD", // else: the prong's tags
            }});
            try f.real(data.un_op);
            return f.print(")", .{});
        },
        .fabs => {
            try f.print("F.zAbs(S, ", .{});
            try f.real(data.un_op);
            return f.print(")", .{});
        },
        .log10, .tan, .asin, .acos, .asinh, .acosh, .atanh, .floor, .ceil => return f.kernel(m, switch (tag) {
            .log10 => "zLog10D",
            .tan => "zTan",
            .asin => "zAsin",
            .acos => "zAcos",
            .asinh => "zAsinh",
            .acosh => "zAcosh",
            .atanh => "zAtanh",
            .floor => "zFloor",
            else => "zCeil", // else: the prong's tags
        }, &.{data.un_op}),
        .fmod, .hypot, .atan2, .fmin, .fmax => return f.kernel(m, switch (tag) {
            .fmod => "zFmod",
            .hypot => "zHypot",
            .atan2 => "zAtan2",
            .fmin => "zMin",
            else => "zMax", // else: the prong's tags
        }, &.{ data.bin_op.lhs, data.bin_op.rhs }),
        .pow => {
            const b = data.bin_op.rhs;
            if (f.dg.live.maskOf(b).isZero()) {
                // An exponent that does not move with the solve.
                try f.print("M.zPowK(S, ", .{});
                try f.real(data.bin_op.lhs);
                try f.print(", (", .{});
                try f.real(b);
                return f.print(").val())", .{});
            }
            try f.print("F.zPowL(S, 0x{f}, F.zTo(S, 0x{f}, ", .{ m, m });
            try f.real(data.bin_op.lhs);
            try f.print("), F.zTo(S, 0x{f}, ", .{m});
            try f.real(b);
            return f.print("), true)", .{});
        },
        // §4.2.1 conversions.
        .if_cast => {
            try f.print("S.con(@as(f64, @floatFromInt(", .{});
            try f.int(data.un_op);
            return f.print(")))", .{});
        },
        .fi_cast => {
            try f.print("M.zRoundI(S, ", .{});
            try f.real(data.un_op);
            return f.print(")", .{});
        },
        .opt_barrier => return if (strings.isStr(f, data.un_op)) strings.operand(f, data.un_op) else if (isIntRef(f, data.un_op)) f.int(data.un_op) else f.real(data.un_op),
        .dstop => {
            try f.print("M.zStrip(S, ", .{});
            try f.real(data.un_op);
            return f.print(")", .{});
        },
        // §4.2.12 a value-level `?:`.
        .select => {
            const bin = f.dg.air.extraData(Air.Bin, data.pl_op.payload).data;
            const int_result = isIntRef(f, bin.lhs);
            if (!int_result) try f.print("@as({f}, ", .{try f.typeText(inst)});
            try f.print("if (", .{});
            try f.int(data.pl_op.operand);
            try f.print(" != 0) ", .{});
            try f.widened(inst, bin.lhs);
            try f.print(" else ", .{});
            try f.widened(inst, bin.rhs);
            if (!int_result) try f.print(")", .{});
        },
        // §4.2.5/§4.2.7 comparisons, integer 0/1.
        .flt, .fgt, .fle, .fge, .feq, .fne => {
            try f.print("@as(i64, @intFromBool(M.zCmp(S, .{s}, ", .{switch (tag) {
                .flt => "lt",
                .fgt => "gt",
                .fle => "lte",
                .fge => "gte",
                .feq => "eq",
                else => "neq", // else: the prong's tags
            }});
            try f.real(data.bin_op.lhs);
            try f.print(", ", .{});
            try f.real(data.bin_op.rhs);
            return f.print(")))", .{});
        },
        .ilt, .igt, .ile, .ige, .ieq, .ine => return f.intOp("@as(i64, @intFromBool((", data, switch (tag) {
            .ilt => ") < (",
            .igt => ") > (",
            .ile => ") <= (",
            .ige => ") >= (",
            .ieq => ") == (",
            else => ") != (", // else: the prong's tags
        }, ")))"),
        // §3.2 integer arithmetic at 32-bit two's complement width.
        .iadd => return f.intOp("@as(i64, @as(i32, @truncate((", data, ") +% (", "))))"),
        .isub => return f.intOp("@as(i64, @as(i32, @truncate((", data, ") -% (", "))))"),
        .imul => return f.intOp("@as(i64, @as(i32, @truncate((", data, ") *% (", "))))"),
        .idiv => return f.intOp("@as(i64, @as(i32, @truncate(" ++ idiv_fn ++ "(", data, ", ", "))))"),
        .imod => return if (f.dg.options.display == .emit) f.intOp(imod_report_fn ++ "(", data, ", ", ")") else f.intOp(imod_fn ++ "(", data, ", ", ")"),
        .imin => return f.intOp("@min(", data, ", ", ")"),
        .imax => return f.intOp("@max(", data, ", ", ")"),
        .ipow => return f.intOp(ipow_fn ++ "(", data, ", ", ")"),
        .logand => return f.intOp("@as(i64, @intFromBool((", data, ") != 0 and (", ") != 0))"),
        .logor => return f.intOp("@as(i64, @intFromBool((", data, ") != 0 or (", ") != 0))"),
        .bitand => return f.intOp("((", data, ") & (", "))"),
        .bitor => return f.intOp("((", data, ") | (", "))"),
        .bitxor => return f.intOp("((", data, ") ^ (", "))"),
        .bitxnor => return f.intOp("~((", data, ") ^ (", "))"),
        .shl => return f.intOp("@as(i64, @as(i32, @truncate(M.zShl(", data, ", ", "))))"),
        .shr => return f.intOp("M.zShr(", data, ", ", ")"),
        .ineg, .lognot, .bitnot, .iabs => {
            try f.print("{s}", .{switch (tag) {
                .ineg => "@as(i64, @as(i32, @truncate(-%(",
                .lognot => "@as(i64, @intFromBool((",
                .bitnot => "~(",
                else => "M.zIabs((", // else: the prong's tags
            }});
            try f.int(data.un_op);
            return f.print("{s}", .{switch (tag) {
                .ineg => "))))",
                .lognot => ") == 0))",
                .bitnot => ")",
                else => "))", // else: the prong's tags
            }});
        },
        .path_prev, .path_acc => unreachable, // `genInst` routes them to `paths.genInst`
        .fload, .iload => return f.genLoad(inst, data),
        .anew, .store => unreachable, // `genInst` writes them as statements
        else => unreachable, // else: the control tags, `alloc`, `assign` and `call` are statements (`genInst`)
    }
}

/// Writes `head a mid b tail` over a `bin_op`'s integer operands.
fn intOp(f: *Function, head: []const u8, data: Inst.Data, mid: []const u8, tail: []const u8) Error!void {
    try f.print("{s}", .{head});
    try f.int(data.bin_op.lhs);
    try f.print("{s}", .{mid});
    try f.int(data.bin_op.rhs);
    try f.print("{s}", .{tail});
}

/// Writes `ref` converted to the type of `to` (a slot, a block, a
/// `select`): a real widened to its mask, an integer as it is.
fn widened(f: *Function, to: Inst.Index, ref: Ref) Error!void {
    const ty = f.dg.air.typeOfIndex(f.dg.ip, to);
    if (strings.isStrType(ty)) return strings.operand(f, ref);
    if (isInt(f.dg.ip, ty)) return f.int(ref);
    const m = f.dg.live.mask(@backingInt(to));
    // CP7: a value already of `to`'s type is written as it is.
    if (f.exactRef(ref) and f.dg.live.maskOf(ref).eql(m)) return f.real(ref);
    try f.print("F.zTo(S, 0x{f}, ", .{m});
    try f.real(ref);
    try f.print(")", .{});
}

/// CP7: per instruction, whether this body writes its value with exactly
/// the type `F.zOf(S, live.mask(i))`: a probe, a real `arg` or `Model.su`
/// leaf, a `load` of a scalar real slot, the family's arithmetic and unary
/// methods over such values, a `select` or value `block` (written with
/// their type), an `if_cast`, an `opt_barrier` over one, and every form
/// `kernel` writes. Anything else is not, until someone proves it (a
/// `call`: a `ddx` value is `OfCarried`). One pass in index order:
/// operands precede their readers.
fn exactOf(f: *Function) Error![]const bool {
    const dg = f.dg;
    const air = dg.air;
    const n = air.instructions.len;
    const ex = try dg.arena.alloc(bool, n);
    @memset(ex, false);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    const leaf = dg.live.leaf;
    for (tags, datas, 0..) |tag, data, i| {
        if (dg.fuse[i] != .none) continue;
        if (leaf) |lf| if (lf[i] and f.phase != .setup) {
            ex[i] = true;
            continue;
        };
        ex[i] = switch (tag) {
            .probe => true,
            .arg => air.typeOfIndex(dg.ip, @fromBackingInt(@as(u32, @intCast(i)))) == InternPool.Index.real_type,
            .load => blk: {
                const s = @backingInt(data.un_op.toIndex() orelse break :blk false);
                break :blk tags[s] == .alloc and datas[s].ty == InternPool.Index.real_type and array.base(dg, s) == null;
            },
            .fadd, .fsub, .fmul, .fdiv => refExact(ex, data.bin_op.lhs) and refExact(ex, data.bin_op.rhs),
            .fneg, .exp, .sin, .cos, .tanh, .sinh, .cosh, .atan, .expm1, .opt_barrier => refExact(ex, data.un_op),
            .select, .if_cast => true,
            .block => data.ty_pl.ty == InternPool.Index.real_type,
            .log10, .tan, .asin, .acos, .asinh, .acosh, .atanh, .floor, .ceil, .fmod, .hypot, .atan2, .fmin, .fmax => true,
            else => false, // else: not proven (a call, `pow`, `sqrt`, `fabs`, `dstop`, an integer)
        };
    }
    return ex;
}

fn refExact(ex: []const bool, ref: Ref) bool {
    const i = ref.toIndex() orelse return true; // a constant: `S.con(<literal>)`, mask 0
    return ex[@backingInt(i)];
}

fn exactRef(f: *const Function, ref: Ref) bool {
    if (f.exact.len == 0) return false;
    return refExact(f.exact, ref);
}

/// The Zig type of instruction `inst`'s value.
fn typeText(f: *Function, inst: Inst.Index) Error!TypeText {
    const ty = f.dg.air.typeOfIndex(f.dg.ip, inst);
    const is_int = isInt(f.dg.ip, ty);
    const is_str = strings.isStrType(ty);
    if (!is_int and !is_str) return f.realType(f.dg.live.mask(@backingInt(inst)));
    return .{ .int = is_int, .mask = f.dg.live.mask(@backingInt(inst)), .str = is_str };
}

fn nested(f: *Function, body: []const Inst.Index) Error!void {
    f.indent += 1;
    defer f.indent -= 1;
    try f.genBody(body);
}

test "Real: every constant prints as a literal that parses back to its bits" {
    const xs = [_]f64{ 1e-15, 1.380649e-23, -1.0, 0.1, 3.0, std.math.floatMax(f64), std.math.floatTrueMin(f64), -0.0, std.math.inf(f64), std.math.nan(f64), 0.0, 8.617333262145179e-5 };
    var buf: [128]u8 = undefined;
    for (xs) |x| {
        const text = try std.fmt.bufPrint(&buf, "{f}", .{Real{ .x = x }});
        if (std.mem.startsWith(u8, text, "@as")) {
            try std.testing.expect(!std.math.isFinite(x) or std.math.signbit(x));
            continue;
        }
        const back = try std.fmt.parseFloat(f64, text);
        try std.testing.expectEqual(@as(u64, @bitCast(x)), @as(u64, @bitCast(back)));
    }
}
