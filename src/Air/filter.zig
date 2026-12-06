//! The planned §4.5.11 `laplace_*` / §4.5.12 `zi_*` call's operand
//! encoding: `Sema/filter.zig`'s `plan` writes it, the Zig backend's
//! `ops/filter.zig` reads it back (`decode`, `refusal`). Neither side owns
//! it, so it lives with the Air it rides in.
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
//! - `pub fn int(ip: *const InternPool, r: Air.Inst.Ref) u32`

const std = @import("std");
const assert = std.debug.assert;
const InternPool = @import("intern_pool");
const Air = @import("../Air.zig");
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

/// An interned count operand of a planned call.
pub fn int(ip: *const InternPool, r: Ref) u32 {
    const i = r.toInterned().?;
    return switch (ip.indexToKey(i)) {
        .int => |n| @intCast(n.storage.small),
        else => unreachable, // else: `plan` interns every count as an int
    };
}
