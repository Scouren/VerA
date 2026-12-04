//! The comptime evaluator's system-call folds (`eval.zig`'s `Env.sysCall`,
//! moved here beside `eval_1364_fn.zig`'s precedent): a `call_sys`
//! instruction's folded arguments in, its §4.3/§9.11/§9.18/§17.11.1 result
//! out, or null for any call no table folds.
//! Cites: VAMS-2023 §4.2.1.1, §4.3 (Tables 4-14, 4-15), §9.11, §9.14, §9.18;
//! IEEE 1364-2005 §17.11.1.
//!
//! Contents:
//! - `pub fn sysCall(env: *Env, call: Inst.SysCall) Allocator.Error!?Const`
//! - `pub fn givenArgWidth(env: *Env, r: Inst.Ref) Allocator.Error!?u32`
//! - `pub fn clog2Sized(env: *Env, r: Inst.Ref) Allocator.Error!?i64`

const std = @import("std");
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const fold = @import("std_kernels").fold;
const InternPool = @import("intern_pool");
const Zcu = @import("../Zcu.zig");
const eval = @import("eval.zig");
const sign = @import("sign.zig");
const Env = eval.Env;
const Const = eval.Const;
const Vir = vams.Vir;
const Inst = Vir.Inst;

/// §4.3's functions and IEEE 1364-2005 §17.11's `$clog2` and math
/// functions; any other call has no constant value.
pub fn sysCall(env: *Env, call: Inst.SysCall) Allocator.Error!?Const {
    std.debug.assert(call.name != .empty);
    const raw = env.vir.string(call.name);
    const name = if (raw.len != 0 and raw[0] == '$') raw[1..] else raw;
    const args = env.vir.list(Inst.Ref, call.args);
    if (args.len == 0) if (Zcu.SystemParam.fromName(raw)) |k| return env.toConst(env.hier.get(k));
    var vals: [fold.MathFn.arity_max]Const = undefined;
    if (args.len == 0 or args.len > vals.len) return null;
    if (std.mem.eql(u8, name, "clog2") and args.len == 1) if (try clog2Sized(env, args[0])) |k| return .{ .int = k };
    for (args, vals[0..args.len]) |a, *v| v.* = (try env.ref(a)) orelse return null;
    if (std.mem.eql(u8, name, "clog2")) {
        if (args.len != 1) return null;
        // D1-G: the argument's own IEEE 1364-2005 §5.4.1 self-determined
        // width, not a flat 32 bits (`clog2_unsigned_width.va`'s
        // `4'hf + 4'h1`, self-determined at 4 bits, discards the carry).
        // §12.2: each overridden parameter in it is as wide as its given value.
        const width = sign.clog2WidthGiven(env.vir, args[0], Given{ .env = env }) orelse 32;
        return .{ .int = fold.clog2(vals[0].asIntExact() orelse return null, width) };
    }
    // §4.2.1.1 / §9.11: `$rtoi` truncates toward zero into §3.2's
    // 32-bit integer (null outside it, or for NaN: a run-time question);
    // `$itor` is the integer's real.
    const rtoi = std.mem.eql(u8, raw, "$rtoi");
    if (rtoi or std.mem.eql(u8, raw, "$itor")) {
        if (args.len != 1 or vals[0] == .str) return null;
        if (!rtoi) return .{ .real = @floatFromInt(vals[0].asIntExact() orelse return null) };
        const t = @trunc(vals[0].asReal());
        if (!(t >= -2147483648.0 and t <= 2147483647.0)) return null;
        return .{ .int = @intFromFloat(t) };
    }
    const f = fold.MathFn.fromName(if (std.mem.eql(u8, name, "log10")) "log" else name) orelse return null;
    return fold.math(f, vals[0..args.len]);
}

/// `$clog2`'s argument `r`'s self-determined width in the instance `env`
/// folds in: a bare `reg`'s range, else IEEE 1364-2005 §12.2/§5.4.1's
/// width of the expression with each overridden parameter at its given
/// width (the old `nameWidthFor`), for the run-time call too
/// (`syscall.zig`); null when nothing states it.
pub fn givenArgWidth(env: *Env, r: Inst.Ref) Allocator.Error!?u32 {
    if (try regWidth(env, r)) |w| return w;
    return sign.clog2WidthGiven(env.vir, r, Given{ .env = env });
}

/// IEEE 1364-2005 §5.4.1/§5.5: `$clog2` of `r` evaluated at `r`'s own
/// width, every context-determined operator inside it at that width
/// (`eval_1364`'s sizing), so `(4'sh7 + 4'sh1) / 4'sh2` wraps to -4 =
/// 1100b and gives 4. Null for a real, an x or z bit, or a value past 64
/// bits: `sysCall`'s masked path decides those.
pub fn clog2Sized(env: *Env, r: Inst.Ref) Allocator.Error!?i64 {
    const v = (try @import("eval_1364.zig").value(env, r)) orelse return null;
    const l = switch (v) {
        .int => |l| l,
        .real => return null, // E0892 is raised where the call is lowered
    };
    if (l.width > 64 or l.hasUnknown()) return null;
    return fold.clog2(@bitCast(l.planes[0]), l.width);
}

/// A bare `reg`'s width: its range's, 1 without one.
fn regWidth(env: *Env, r: Inst.Ref) Allocator.Error!?u32 {
    const i = r.toIndex() orelse return null;
    if (env.vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) return null;
    const d = env.vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl;
    if (env.vir.instructions.items(.tag)[@backingInt(d)] != .variable) return null;
    const v = env.vir.extraData(Inst.Variable, env.vir.instructions.items(.data)[@backingInt(d)].pl_node.payload_index);
    if (v.flags.storage != .reg) return null;
    const range = env.vir.body(v.range);
    if (range.len == 0) return 1;
    const bin = env.vir.extraData(Inst.Bin, env.vir.instructions.items(.data)[@backingInt(range[range.len - 1])].pl_node.payload_index);
    const msb = ((try env.ref(bin.lhs)) orelse return null).asIntExact() orelse return null;
    const lsb = ((try env.ref(bin.rhs)) orelse return null).asIntExact() orelse return null;
    return std.math.cast(u32, @abs(@as(i128, msb) - lsb) + 1);
}

/// The width an instance gives parameter `d`: its value's expression's
/// (`given_width`, during the walk), else 64 bits when its given value
/// needs them, else 32 (`format.zig`'s `untypedSize`); null when the
/// instance gives it none.
const Given = struct {
    env: *Env,

    pub fn width(g: Given, d: Inst.Index) ?u32 {
        const env = g.env;
        if (env.given_width.get(d)) |w| return w;
        const v = env.given.get(d) orelse flagged: {
            if (env.given_flags == .none) return null;
            const k = env.positions.get(d) orelse return null;
            if (env.ip.indexToKey(env.given_flags).aggregate.elems[k] != InternPool.Index.one) return null;
            // A walk's own environment fills `values` as it folds.
            if (env.values.items.len == 0 and env.base.len == 0) return null;
            break :flagged env.valueAt(k);
        };
        const n = (env.toConst(v) orelse return null).asIntExact() orelse return null;
        return if (std.math.cast(i32, n) != null or std.math.cast(u32, n) != null) 32 else 64;
    }
};
