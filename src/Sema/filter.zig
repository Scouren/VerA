//! §4.5.11 `laplace_*` and §4.5.12 `zi_*` as a cascade of sections (the
//! old `src/codegen/device/cg_filters.zig`'s `filterPlan`, moved ahead of
//! codegen): the lowered call (`x`, each coefficient vector as its length
//! and its elements, then T, τ, t0) in, the call codegen's `ops/filter.zig`
//! spells out, `H = ∏ num[i] / den[i]`. Root forms stay factored, one
//! section per real root and one real quadratic per conjugate pair, in the
//! order the roots are written (a pair at its first root); a coefficient
//! form is one section. Every structural decision (which root pairs with
//! which, a root at the origin, the degree) is made here, so codegen only
//! writes the formulas the old `__sec` wrote. A call that breaks a
//! §4.5.11/§4.5.12 rule (E0540's) lowers to `x` and the rule's text, which
//! codegen refuses as the old device did.
//! Cites: VAMS-2023 §4.5.11, §4.5.11.1, §4.5.12, §4.5.14.
//!
//! The planned call's operands (`Cascade`):
//! `x, NS, D, NE, NL, has_ramp, T, τ, t0` (`header_len`; T, τ, t0 are
//! `0.0` where absent so `Air.Verify` sees no `.none` operand, and
//! `has_ramp` is 1 iff τ/t0 are active), then the NE elements, then
//! NE sampled flags (§4.5.14: 1 where the element moves during the
//! analysis), then NL `(start, M)` pairs (a root vector paired at run time
//! by `zRootSecs`), then NS × 2 sections (numerator, denominator) of three
//! operands each, `(form, a, b)` (`Form`, unused `b` encoded as `0`).
//!
//! Contents:
//! - `pub const Form = enum { one, poly, s_term, real_root, pair, roots }`
//! - `pub const header_len`, `pub const sections_max`, `pub const lets_max`
//! - `pub const Cascade = struct`, `pub fn decode(ip: *const InternPool, args: []const Air.Inst.Ref) ?Cascade`
//! - `pub fn refusal(ip: *const InternPool, args: []const Air.Inst.Ref) ?[]const u8`
//! - `pub fn plan(s: *Sema, tag: SysFn.Tag, vals: []const Air.Inst.Ref) Allocator.Error![]const Air.Inst.Ref`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const op = @import("op.zig");
const sema_fold = @import("fold.zig");
const Const = @import("std_kernels").fold.Const;
const SysFn = vams.SysFn;
const Ref = Air.Inst.Ref;

/// One section side's shape; `a` and `b` are its other two operands.
pub const Form = enum(u8) {
    /// The polynomial 1: the side ran out of sections.
    one,
    /// The coefficients ascending: elements `a ..< a + b` (`b` an int).
    poly,
    /// §4.5.11.1 "If a root is zero, then the term associated with it is
    /// implemented as s": `{0, 1}` (z⁻¹ for a `zi_*`).
    s_term,
    /// A real root, element `a`: `1 - s/ρ` (§4.5.11), `1 - z⁻¹ρ` (§4.5.12).
    real_root,
    /// A conjugate pair, real part element `a`, `b` the folded b² (a real).
    pair,
    /// Section `b` (an int) of `zRootSecs` let `a`.
    roots,
};

/// The operands before the elements.
pub const header_len = 9;
/// The most sections a cascade has: one per root of the longer side.
pub const sections_max: u32 = 256;
/// The most `zRootSecs` lets: one per side.
pub const lets_max = 2;

/// A planned call, read back.
pub const Cascade = struct {
    x: Ref,
    ns: u32,
    deg: u32,
    has_ramp: bool,
    period: Ref,
    tau: Ref,
    t0: Ref,
    elems: []const Ref,
    sampled: []const Ref,
    /// `(start, M)` per let.
    lets: []const Ref,
    /// `(form, a, b)` per section side, numerator then denominator.
    secs: []const Ref,

    /// Whether element `j` is latched at the start of the analysis.
    pub fn isSampled(c: Cascade, ip: *const InternPool, j: usize) bool {
        assert(j < c.elems.len);
        return int(ip, c.sampled[j]) != 0;
    }

    /// One section side: its form and the two operands `Form` reads.
    pub const Side = struct { form: Form, a: u32, b: Ref };
    /// A `zRootSecs` let: its first element and root count.
    pub const Let = struct { start: u32, m: u32 };

    /// Section `i`'s side (`den`: the denominator).
    pub fn section(c: Cascade, ip: *const InternPool, i: usize, den: bool) Side {
        assert(i < c.ns);
        const at = (i * 2 + @intFromBool(den)) * 3;
        assert(at + 3 <= c.secs.len);
        return .{ .form = @fromBackingInt(@intCast(int(ip, c.secs[at]))), .a = int(ip, c.secs[at + 1]), .b = c.secs[at + 2] };
    }

    /// Let `l`'s first element and root count.
    pub fn let(c: Cascade, ip: *const InternPool, l: usize) Let {
        assert(l < c.lets.len / 2);
        const out: Let = .{ .start = int(ip, c.lets[2 * l]), .m = int(ip, c.lets[2 * l + 1]) };
        assert(out.start + 2 * out.m <= c.elems.len);
        return out;
    }
};

/// The planned call `args`, or null for a refused one.
pub fn decode(ip: *const InternPool, args: []const Ref) ?Cascade {
    if (args.len < header_len) return null;
    for (args) |a| assert(a != .none);
    const ns = int(ip, args[1]);
    const ne = int(ip, args[3]);
    const nl = int(ip, args[4]);
    const has_ramp = int(ip, args[5]);
    const end = header_len + 2 * ne + 2 * nl + 6 * ns;
    assert(end == args.len);
    assert(ns >= 1);
    assert(ns <= sections_max);
    assert(nl <= lets_max);
    assert(has_ramp <= 1);
    var at: usize = header_len;
    const c: Cascade = .{
        .x = args[0],
        .ns = ns,
        .deg = int(ip, args[2]),
        .has_ramp = has_ramp != 0,
        .period = args[6],
        .tau = args[7],
        .t0 = args[8],
        .elems = args[at..][0..ne],
        .sampled = args[at + ne ..][0..ne],
        .lets = args[at + 2 * ne ..][0 .. 2 * nl],
        .secs = blk: {
            at += 2 * ne + 2 * nl;
            break :blk args[at..][0 .. 6 * ns];
        },
    };
    return c;
}

/// The §4.5.11/§4.5.12 rule a refused call broke.
pub fn refusal(ip: *const InternPool, args: []const Ref) ?[]const u8 {
    if (args.len != 2) return null;
    const i = args[1].toInterned() orelse return null;
    return switch (ip.indexToKey(i)) {
        .str => |t| ip.stringToSlice(t),
        else => null, // else: a planned call
    };
}

/// Plans the lowered call `vals` of filter `tag`: the `Cascade` operands,
/// or `x` and the rule it breaks.
pub fn plan(s: *Sema, tag: SysFn.Tag, vals: []const Ref) Allocator.Error![]const Ref {
    assert(vals.len >= 3);
    var p: Plan = .{ .s = s, .z = isZ(tag) };
    const out = p.run(tag, vals) catch |e| switch (e) {
        error.OutOfMemory => return error.OutOfMemory,
        error.Refused => return s.arena.dupe(Ref, &.{ vals[0], .fromIntern(try decl.intern(s, .{ .str = p.why })) }),
    };
    assert(decode(&s.zcu.intern_pool, out) != null);
    return out;
}

// ---- private ----

const Error = Allocator.Error || error{Refused};

/// The deepest expression `foldDefault` and `sameText` walk.
const depth_max: u32 = 32;

fn int(ip: *const InternPool, r: Ref) u32 {
    const i = r.toInterned().?;
    return switch (ip.indexToKey(i)) {
        .int => |n| @intCast(n.storage.small),
        else => unreachable, // else: `plan` interns every count as an int
    };
}

fn isZ(tag: SysFn.Tag) bool {
    return switch (tag) {
        .zi_zd, .zi_zp, .zi_nd, .zi_np => true,
        .laplace_zd, .laplace_zp, .laplace_nd, .laplace_np => false,
        else => unreachable, // else: `op.lower` plans only the eight filters
    };
}

/// One side's sections, as `(form, a, b)`.
const Sec = struct { form: Form, a: u32 = 0, b: Ref = .none };

const Plan = struct {
    s: *Sema,
    z: bool,
    why: []const u8 = "",
    elems: std.ArrayList(Ref) = .empty,
    sides: [2]std.ArrayList(Sec) = .{ .empty, .empty },
    lets: std.ArrayList([2]u32) = .empty,

    fn refuse(p: *Plan, why: []const u8) error{Refused} {
        p.why = why;
        return error.Refused;
    }

    fn run(p: *Plan, tag: SysFn.Tag, vals: []const Ref) Error![]const Ref {
        const s = p.s;
        // `*_zp`/`*_zd` give the zeros as roots, `*_zp`/`*_np` the poles.
        const num_roots = tag == .laplace_zd or tag == .laplace_zp or tag == .zi_zd or tag == .zi_zp;
        const den_roots = tag == .laplace_zp or tag == .laplace_np or tag == .zi_zp or tag == .zi_np;
        const nv = vec(s, vals, 1) orelse return p.refuse("LRM 4.5.11/4.5.12: the numerator argument of a filter must be a vector");
        const dv = vec(s, vals, nv.next) orelse return p.refuse("LRM 4.5.11/4.5.12: the denominator argument of a filter must be a vector");
        try p.elems.appendSlice(s.arena, nv.elems);
        try p.elems.appendSlice(s.arena, dv.elems);
        try p.side(0, 0, nv.elems.len, num_roots, false);
        try p.side(1, @intCast(nv.elems.len), dv.elems.len, den_roots, true);
        // `side` refuses an empty denominator, so a plan has a section.
        assert(p.sides[1].items.len > 0);
        const ns = @max(p.sides[0].items.len, p.sides[1].items.len);
        if (ns > sections_max) return p.refuse("LRM 4.5.11/4.5.12: a filter of more sections than VerA's cascade holds (256)");
        var deg: usize = 0;
        for (0..ns) |i| for (p.sides) |sd| {
            deg = @max(deg, if (i < sd.items.len) p.len(sd.items[i]) - 1 else 0);
        };
        var period: Ref = .none;
        var tau: Ref = .none;
        var t0: Ref = .none;
        if (p.z) {
            // §4.5.12 "T specifies the period of the filter, is mandatory,
            // and shall be positive."
            if (dv.next >= vals.len) return p.refuse("LRM 4.5.12: the sampling period T of a zi_* filter is mandatory");
            period = vals[dv.next];
            if (foldDefault(s, period, 0)) |c| if (!(c > 0.0)) return p.refuse("LRM 4.5.12: the sampling period T of a zi_* filter shall be positive");
            // §4.5.12 τ and t0: absent or the literal 0, the sampler steps
            // abruptly on the k·T grid; otherwise both are read.
            for (vals[@min(dv.next + 1, vals.len)..], 0..) |a, i| {
                const c = foldDefault(s, a, 0) orelse return p.refuse("LRM 4.5.12: the τ and t0 arguments of a zi_* filter must be constant expressions");
                if (i == 0 and c < 0.0) return p.refuse("LRM 4.5.12: the transition time τ of a zi_* filter shall be nonnegative");
                if (literal(s, a)) |l| if (l == 0.0) continue;
                if (i == 0) tau = a else t0 = a;
            }
            if (tau != .none or t0 != .none) {
                if (tau == .none) tau = .fromIntern(.zero_real);
                if (t0 == .none) t0 = .fromIntern(.zero_real);
            }
        }
        // §4.5.11 the optional ε only "deriv[es] an absolute tolerance (if
        // needed)": it changes no value the device computes.
        return p.encode(vals[0], @intCast(ns), @intCast(deg), period, tau, t0);
    }

    fn encode(p: *Plan, x: Ref, ns: u32, deg: u32, period: Ref, tau: Ref, t0: Ref) Allocator.Error![]const Ref {
        const s = p.s;
        const ne: u32 = @intCast(p.elems.items.len);
        const has_ramp = tau != .none;
        assert(has_ramp == (t0 != .none));
        const zero_real: Ref = .fromIntern(.zero_real);
        const zero_int = try intRef(s, 0);
        var out: std.ArrayList(Ref) = .empty;
        try out.appendSlice(s.arena, &.{
            x,
            try intRef(s, ns),
            try intRef(s, deg),
            try intRef(s, ne),
            try intRef(s, @intCast(p.lets.items.len)),
            try intRef(s, @intFromBool(has_ramp)),
            if (period != .none) period else zero_real,
            if (has_ramp) tau else zero_real,
            if (has_ramp) t0 else zero_real,
        });
        assert(out.items.len == header_len);
        try out.appendSlice(s.arena, p.elems.items);
        // §4.5.14 "the value of the dynamic expression at the start of the
        // analysis" for a coefficient that moves.
        for (p.elems.items) |e| try out.append(s.arena, try intRef(s, @intFromBool(!op.isStatic(s, e, 0))));
        for (p.lets.items) |l| try out.appendSlice(s.arena, &.{ try intRef(s, l[0]), try intRef(s, l[1]) });
        for (0..ns) |i| for (p.sides) |sd| {
            const sec: Sec = if (i < sd.items.len) sd.items[i] else .{ .form = .one };
            const b_ref = if (sec.b != .none) sec.b else zero_int;
            try out.appendSlice(s.arena, &.{ try intRef(s, @backingInt(sec.form)), try intRef(s, sec.a), b_ref });
        };
        assert(out.items.len == header_len + 2 * ne + 2 * p.lets.items.len + 6 * ns);
        return out.items;
    }

    /// A section side's coefficient count.
    fn len(p: *const Plan, x: Sec) usize {
        return switch (x.form) {
            .one => 1,
            .poly => int(&p.s.zcu.intern_pool, x.b),
            .s_term, .real_root => 2,
            .pair, .roots => 3,
        };
    }

    /// One side (`which`: 0 numerator, 1 denominator) from elements
    /// `start ..< start + n`, as roots or as one coefficient polynomial.
    fn side(p: *Plan, which: u1, start: u32, n: usize, roots: bool, is_den: bool) Error!void {
        const s = p.s;
        const out = &p.sides[which];
        const elems = p.elems.items[start..][0..n];
        if (n == 0) {
            // "The zeros argument may be represented as a null argument":
            // the numerator 1. An empty denominator has no such reading.
            if (is_den) return p.refuse("LRM 4.5.11/4.5.12: the denominator of a filter shall not be empty");
            return;
        }
        if (!roots) {
            var all_zero = true;
            for (elems) |e| {
                const c = foldDefault(s, e, 0);
                if (c == null or c.? != 0.0) all_zero = false;
            }
            if (is_den and all_zero) return p.refuse("LRM 4.5.11/4.5.12: the denominator coefficients of this filter are identically zero");
            return out.append(s.arena, .{ .form = .poly, .a = start, .b = try intRef(s, @intCast(n)) });
        }
        // §4.5.11.1 "a vector of M pairs of real numbers ... the real part
        // ... and the second is the imaginary part".
        if (n % 2 != 0) return p.refuse("LRM 4.5.11/4.5.12: a root vector is a list of (real, imaginary) PAIRS, so its length must be even");
        // An imaginary part the card sets pairs only at run time; a real
        // part it sets pairs here by its expression, else at run time too.
        var card = false;
        var card_im = false;
        for (elems, 0..) |e, i| {
            const c = literal(s, e) == null;
            card = card or c;
            card_im = card_im or (c and i % 2 == 1);
        }
        if (card_im) return p.runtime(which, start, n);
        const mark = out.items.len;
        p.constRoots(which, start, n) catch |e| switch (e) {
            error.OutOfMemory => return error.OutOfMemory,
            error.Refused => {
                if (!card) return error.Refused;
                out.shrinkRetainingCapacity(mark);
                return p.runtime(which, start, n);
            },
        };
    }

    /// `zRootSecs` over elements `start ..< start + n`: `(M + 1) / 2`
    /// sections of degree ≤ 2.
    fn runtime(p: *Plan, which: u1, start: u32, n: usize) Allocator.Error!void {
        const s = p.s;
        assert(n % 2 == 0 and n > 0);
        const l: u32 = @intCast(p.lets.items.len);
        // One let per side.
        assert(l < lets_max);
        const m: u32 = @intCast(n / 2);
        try p.lets.append(s.arena, .{ start, m });
        for (0..(m + 1) / 2) |k| try p.sides[which].append(s.arena, .{ .form = .roots, .a = l, .b = try intRef(s, @intCast(k)) });
        assert(p.lets.items.len == l + 1);
    }

    /// The roots as sections whose structure is fixed here: one per real
    /// root, one real quadratic per conjugate pair, at its first root.
    fn constRoots(p: *Plan, which: u1, start: u32, n: usize) Error!void {
        const s = p.s;
        assert(n % 2 == 0 and n > 0);
        const m = n / 2;
        const before = p.sides[which].items.len;
        const used = try s.arena.alloc(bool, m);
        @memset(used, false);
        const elems = p.elems.items[start..][0..n];
        for (0..m) |k| {
            if (used[k]) continue;
            used[k] = true;
            // The conjugate pairing decides how many sections exist and of
            // what degree, so the imaginary part is known here.
            const im = foldDefault(s, elems[2 * k + 1], 0) orelse return p.refuse("LRM 4.5.11/4.5.12: the imaginary part of a filter root must be a constant expression (the conjugate pairing decides the section structure)");
            const re = elems[2 * k];
            const re_at: u32 = start + @as(u32, @intCast(2 * k));
            if (im == 0.0) {
                const re_c = foldDefault(s, re, 0);
                try p.sides[which].append(s.arena, if (re_c != null and re_c.? == 0.0) .{ .form = .s_term } else .{ .form = .real_root, .a = re_at });
                continue;
            }
            // "If a root is complex, its conjugate shall also be present."
            const j = conjugateOf(s, elems, used, re, im) orelse return p.refuse("LRM 4.5.11/4.5.12: a complex filter root has no conjugate partner (\"If a root is complex, its conjugate shall also be present\")");
            assert(j != k and !used[j]);
            used[j] = true;
            try p.sides[which].append(s.arena, .{ .form = .pair, .a = re_at, .b = .fromIntern(try decl.intern(s, .{ .real = im * im })) });
        }
        // Root 0 always opens a section.
        assert(p.sides[which].items.len > before);
    }
};

/// The unused root conjugate to (`re`, `im`): the same real part (the
/// same expression), the negated imaginary part.
fn conjugateOf(s: *const Sema, elems: []const Ref, used: []const bool, re: Ref, im: f64) ?usize {
    assert(elems.len == 2 * used.len);
    assert(im != 0.0);
    for (used, 0..) |u, j| {
        if (u) continue;
        const jm = foldDefault(s, elems[2 * j + 1], 0) orelse continue;
        if (jm != -im) continue;
        if (sameText(s, elems[2 * j], re, 0)) return j;
    }
    return null;
}

/// The flattened vector at `vals[i]`: `Sema.op.vectorArg`'s count, then
/// its elements.
fn vec(s: *const Sema, vals: []const Ref, i: usize) ?struct { elems: []const Ref, next: usize } {
    if (i >= vals.len) return null;
    const c = expr.constOf(s, vals[i]) orelse return null;
    if (c != .int or c.int < 0) return null;
    const n: usize = @intCast(c.int);
    if (i + 1 + n > vals.len) return null;
    return .{ .elems = vals[i + 1 ..][0..n], .next = i + 1 + n };
}

fn intRef(s: *Sema, v: u32) Allocator.Error!Ref {
    return .fromIntern(try decl.intern(s, .{ .int = v }));
}

/// `r`'s value when it is a literal constant (the old `foldConst(e, false)`).
fn literal(s: *const Sema, r: Ref) ?f64 {
    const c = expr.constOf(s, r) orelse return null;
    return switch (c) {
        .real => |x| x,
        .int => |x| @floatFromInt(x),
        else => null, // else: a string is no coefficient
    };
}

/// `r`'s value under the parameters' defaults (the old `foldConst(e,
/// true)`), or null when it reads anything else.
fn foldDefault(s: *const Sema, r: Ref, depth: u32) ?f64 {
    if (literal(s, r)) |x| return x;
    const i = r.toIndex() orelse return null;
    if (depth > depth_max) return null;
    const ip = &s.zcu.intern_pool;
    const tag = s.air.instructions.items(.tag)[@backingInt(i)];
    const data = s.air.instructions.items(.data)[@backingInt(i)];
    if (tag == .arg) {
        const d = s.device.params.items(.default)[data.ty_index.index];
        if (d == .none) return null;
        return switch (ip.indexToKey(d)) {
            .float => |x| x,
            .int => |n| switch (n.storage) {
                .small => |v| @floatFromInt(v),
                .big => null,
            },
            else => null, // else: no number
        };
    }
    const c: [2]f64 = switch (Air.tag_info.getPtrConst(tag).class) {
        .un_op => .{ foldDefault(s, data.un_op, depth + 1) orelse return null, 0 },
        .bin_op => .{ foldDefault(s, data.bin_op.lhs, depth + 1) orelse return null, foldDefault(s, data.bin_op.rhs, depth + 1) orelse return null },
        else => return null, // else: no arithmetic of constants
    };
    const un = Air.tag_info.getPtrConst(tag).class == .un_op;
    const ops = [2]Const{ .{ .real = c[0] }, .{ .real = c[1] } };
    const out = sema_fold.tag(tag, if (un) ops[0..1] else ops[0..2]) orelse return null;
    return switch (out) {
        .real => |x| x,
        .int => |x| @floatFromInt(x),
        else => null, // else: no number
    };
}

/// Whether `a` and `b` are the same host expression (the old side compared
/// the two real parts' text): the same constant bits, parameter, slot, or
/// operation over such. A value that moves is never the same text.
fn sameText(s: *const Sema, a: Ref, b: Ref, depth: u32) bool {
    if (depth > depth_max) return false;
    if (a.toInterned()) |x| {
        const y = b.toInterned() orelse return false;
        const lx = literal(s, .fromIntern(x)) orelse return false;
        const ly = literal(s, .fromIntern(y)) orelse return false;
        return @as(u64, @bitCast(lx)) == @as(u64, @bitCast(ly));
    }
    const ia = a.toIndex().?;
    const ib = b.toIndex() orelse return false;
    if (depth == 0 and !op.isStatic(s, a, 0)) return false;
    const tags = s.air.instructions.items(.tag);
    const datas = s.air.instructions.items(.data);
    const tag = tags[@backingInt(ia)];
    if (tag != tags[@backingInt(ib)]) return false;
    const da = datas[@backingInt(ia)];
    const db = datas[@backingInt(ib)];
    if (ia == ib) return true;
    return switch (tag) {
        .arg => da.ty_index.index == db.ty_index.index,
        .load => da.un_op == db.un_op,
        else => switch (Air.tag_info.getPtrConst(tag).class) { // else: every other Air instruction takes the general case
            .un_op => sameText(s, da.un_op, db.un_op, depth + 1),
            .bin_op => sameText(s, da.bin_op.lhs, db.bin_op.lhs, depth + 1) and sameText(s, da.bin_op.rhs, db.bin_op.rhs, depth + 1),
            else => false, // else: not a host expression
        },
    };
}
