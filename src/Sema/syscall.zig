//! System functions and tasks (Zig's builtin-call handling over
//! `BuiltinFn`): a `call_sys` in, switched on its `SysFn.Tag`: a §4.3
//! math function is its `Air` tag over real (or, for `abs`, `min`, `max`,
//! integer) operands; a query, conversion or random number is a `call` of
//! the table's type; a §9.4 display or §9.5 file task is a `call` with no
//! result, recorded in `device.displays`. A spelling the table does not
//! name is a §2.8.3 user system function.
//! Cites: VAMS-2023 §2.8.3, §4.3 (Tables 4-14, 4-15), §9.4, §9.5, §9.7,
//! §9.10, §9.15.
//!
//! Contents:
//! - `pub fn lower(s: *Sema, b: *Block, c: Inst.SysCall, src: Inst.Ref) Allocator.Error!Value`
//! - `pub const Deferred = struct`
//! - `pub fn task(s: *Sema, b: *Block, c: Inst.SysCall, src: Inst.Ref) Allocator.Error!void`
//! - `pub fn fileRow(s: *Sema, b: *const Block, tag: SysFn.Tag, call: Air.Inst.Ref) Allocator.Error!void`
//! - `pub fn finishDisplays(s: *Sema, b: *Block) Allocator.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const expr = @import("expr.zig");
const decl = @import("decl.zig");
const sign = @import("sign.zig");
const mfactor = @import("mfactor.zig");
const control = @import("control.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const SysFn = vams.SysFn;
const Block = Sema.Block;
const Value = Sema.Value;
const Ref = Air.Inst.Ref;

/// A print `task` left for `finishDisplays`.
pub const Deferred = struct {
    unit: *Sema.Unit,
    tag: SysFn.Tag,
    args: []const Inst.Ref,
    /// Each operand's value at the statement; null for one lowered at the end.
    pre: []const ?Value,
    /// Its `device.displays` row.
    row: u32,
    /// The statement, for §9.4.3's findings.
    src: Inst.Ref,
    /// §9.15 Table 9-28 "path": the generate-block and named-block scopes
    /// enclosing the deferred print.
    gen_path: []const u8,
    block_path: []const u8,
    /// The genvars an operand lowered at the end may read, as the statement had them.
    genvars: []const Genvar,
};

const Genvar = struct { decl: Inst.Index, value: @import("intern_pool").Index };

/// A system function call read as a value.
pub fn lower(s: *Sema, b: *Block, c: Inst.SysCall, src: Inst.Ref) Allocator.Error!Value {
    const vir = b.unit.vir;
    const name = vir.string(c.name);
    const args = vir.list(Inst.Ref, c.args);
    if (std.mem.eql(u8, name, "$simprobe")) return @import("simprobe.zig").lower(s, b, args, src);
    if (std.mem.eql(u8, name, "$prev")) return lowerPrev(s, b, args, src);
    const tag = SysFn.Tag.fromName(name) orelse {
        if (try refuseForeign(s, b, name, src)) return expr.poison;
        return userCall(s, b, name, args, .real_type, src);
    };
    const info = SysFn.get(tag);
    if (try refuseContext(s, b, tag, src)) return expr.poison;
    switch (info.family) {
        // IEEE 1364 §17.1.1.1 gives a print's empty argument a meaning;
        // operators and events judge their own.
        .display, .file_out, .analog_op, .event => {},
        else => if (!try writtenArgs(s, b, tag, args, src)) return expr.poison,
    }
    // Each of these judges its own argument list, with its clause's codes.
    switch (tag) {
        .white_noise, .flicker_noise, .noise_table, .noise_table_log, .ac_stim => return @import("op.zig").noise(s, b, tag, args, src),
        else => if (info.family == .kernel) return @import("kernel.zig").lower(s, b, tag, args, src), // else: the kernel family by its table row; the rest below
    }
    // §9.13 a distribution judges its own arity, as E0816.
    if (info.family == .random) return @import("dist.zig").lower(s, b, tag, args, src);
    if (!info.args.admits(args.len)) {
        try arity(s, b, tag, args.len, src);
        return expr.poison;
    }
    if (try checkDescriptor(s, b, tag, args)) return expr.poison;
    // §9.5.4/§9.12 a reader assigns its destinations.
    if (readFrom(tag)) |first| return @import("string.zig").read(s, b, tag, first, args, src);
    switch (info.family) {
        .math => return math(s, b, info.math.?, args),
        .display, .file_out, .simctl, .string => {
            try task(s, b, c, src);
            return .{ .ref = .fromIntern(.zero_real), .ty = .real_type };
        },
        .analog_op => return @import("op.zig").lower(s, b, tag, args, src),
        .kernel => unreachable, // routed above
        // An event function has a value only inside `@()`.
        .event => {
            try s.fail(.E0701, b.unit.file, src, "", .{});
            return expr.poison;
        },
        .query, .convert, .random, .file_func => {
            if (tag == .@"$analog_node_alias" or tag == .@"$analog_port_alias") return @import("alias.zig").lower(s, b, tag, args, src);
            // §4.4 the generic access functions.
            if (tag == .potential or tag == .flow) return @import("access.zig").access(s, b, name, args, src);
            if (tag == .@"$port_connected") return portConnected(s, b, args, src);
            // §3.4.7 the root reads an aliased system parameter's card row,
            // and a child composes its own value with it (§9.18 Table 9-29).
            if (@import("../Zcu.zig").SystemParam.fromName(name)) |k| if (s.sys_alias.get(k)) |row| {
                const top = s.param_args.items[@backingInt(row)];
                if (b.unit.instance == s.units.items[0].instance) return top;
                return .{ .ref = try hierRead(s, b, k, top.ref), .ty = .real_type };
            };
            if (tag == .analysis and try refuseAnalysisArgs(s, b, args, src)) return expr.poison;
            if (tag == .@"$param_given") {
                // §9.19 the argument is a parameter identifier.
                if (!isParamName(vir, args)) {
                    try s.fail(.E0822, b.unit.file, if (args.len != 0 and args[0] != .none) args[0] else src, "$param_given requires a parameter identifier", .{});
                    return expr.poison;
                }
                if (try paramGiven(s, b, args)) |v| return v;
            }
            // §9.5.1 Table 9-24: a literal type string names one of its forms.
            if (tag == .@"$fopen" and args.len == 2 and args[1] != .none) if (try decl.foldRef(s, b.unit, args[1])) |ty| if (ty == .str and !@import("std_kernels").fopen_types.has(ty.str)) {
                try s.failRule(.{ .part = .{ .arg = 1 } }, .E0889, b.unit.file, src, "`\"{s}\"`", .{ty.str});
                return expr.poison;
            };
            if (tag == .@"$clog2" and try sign.clog2Check(s, b.unit, args[0], src)) return expr.poison;
            if ((tag == .@"$simparam" or tag == .@"$simparam$str") and try unknownSimparam(s, b, tag, args, src)) return expr.poison;
            if (tag == .@"$simparam") if (try simparamTimescale(s, b, args)) |v| return v;
            if (tag == .@"$simparam$str") if (try @import("string.zig").simparamStr(s, b, args)) |v| return v;
            const ty: Sema.Type = switch (info.ty) {
                .real => .real_type,
                .int => .integer_type,
                .str => .string_type,
                .none => .real_type,
            };
            // IEEE 1364-2005 §5.4.1/§5.5: `$clog2`'s argument at its own
            // width (`sign.clog2Arg`); one that lowers to a constant (it reads
            // no card row) folds whole (`eval_fn.clog2Sized`, any width).
            const sized_arg: struct { Ref, ?u32 } = if (tag == .@"$clog2") try sign.clog2Arg(s, b, args[0]) else .{ .none, null };
            const refs = if (tag == .@"$clog2") try s.arena.dupe(Ref, &.{sized_arg[0]}) else try lowerArgs(s, b, args);
            if (tag == .@"$clog2" and expr.constOf(s, refs[0]) != null) if (try clog2Fold(s, b, args[0])) |k|
                return .{ .ref = .fromIntern(try decl.intern(s, .{ .int = k })), .ty = .integer_type };
            // §5.4.1/§17.11.1 (D1-G): `$clog2`'s own self-determined width
            // (`sign.clog2Width`, the fold's: `eval_fn.zig`) rides as a
            // second `Air.Call` argument codegen reads (`calls.zig`); a
            // flat 32 bits (T37) masked `4'shf`'s sign-extended -1 at the
            // wrong width (4294967295, clog2 32, not 15, clog2 4).
            const call_args = if (tag == .@"$clog2") blk: {
                var env = try decl.envOf(s, b.unit);
                defer env.deinit();
                const width = sized_arg[1] orelse (try @import("eval_fn.zig").givenArgWidth(&env, args[0])) orelse sign.clog2Width(vir, args[0]) orelse 32;
                const vw = try sign.clog2Host(s, b, args[0], refs[0], .fromIntern(try decl.intern(s, .{ .int = @as(i64, width) })));
                break :blk try s.arena.dupe(Ref, &vw);
            } else refs;
            const host = try expr.call(s, b, @backingInt(tag), ty, call_args);
            try fileRow(s, b, tag, host);
            if (@import("../Zcu.zig").SystemParam.fromName(name)) |k| return .{ .ref = try hierRead(s, b, k, host), .ty = .real_type };
            return .{ .ref = host, .ty = ty };
        },
    }
}

/// §9.5.9 a descriptor call (`$fopen`, `$fgets`, ...) is a `device.displays`
/// row as well: its effect belongs to the accepted point's I/O phase, in
/// order with the prints (the old `sequenceFileCall`).
pub fn fileRow(s: *Sema, b: *const Block, tag: SysFn.Tag, call: Ref) Allocator.Error!void {
    if (SysFn.get(tag).family != .file_func) return;
    const i = call.toIndex() orelse return;
    try s.device.displays.append(s.gpa, .{ .name = try s.zcu.intern_pool.getString(s.gpa, @tagName(tag)), .call = i, .file = .empty, .line = 0, .analog_initial = b.analog_initial });
}

/// A system task enable (`$strobe(...)`): a `call` with no result; a
/// display or file task is recorded in `device.displays`.
pub fn task(s: *Sema, b: *Block, c: Inst.SysCall, src: Inst.Ref) Allocator.Error!void {
    const vir = b.unit.vir;
    const name = vir.string(c.name);
    const args = vir.list(Inst.Ref, c.args);
    const tag = SysFn.Tag.fromName(name) orelse {
        if (try refuseForeign(s, b, name, src)) return;
        try userTask(s, b, name, args, src);
        return;
    };
    // §9.7.3 (D2-L): `$error` in `analog initial` is a plain display (it
    // does not stop that body), but marks the run so decl.zig's guard,
    // right after the body, can stop the simulation past initialization.
    if (tag == .@"$error" and b.analog_initial) try markInitError(s, b);
    const info = SysFn.get(tag);
    if (try refuseContext(s, b, tag, src)) return;
    // §9.7.2 "The $stop task shall not be used within an analog initial block".
    if (tag == .@"$stop" and b.analog_initial) return s.fail(.E0807, b.unit.file, src, "", .{});
    switch (info.family) {
        // Judged in `lower`, each with its clause's code.
        .math, .analog_op, .kernel, .random => {},
        else => if (!info.args.admits(args.len)) return arity(s, b, tag, args.len, src),
    }
    if (try checkDescriptor(s, b, tag, args)) return;
    // §9.7.3 `finish_number ::= 0 | 1 | 2`; `$fatal`'s leading string is its message.
    if ((tag == .@"$fatal" or tag == .@"$finish") and args.len != 0 and args[0] != .none) if (try decl.foldRef(s, b.unit, args[0])) |fin| if (fin != .str) {
        const n: i64 = fin.asIntExact() orelse -1;
        if (n < 0 or n > 2) return s.failRule(.{ .part = .{ .arg = 0 } }, .E0824, b.unit.file, src, "`{t}`'s finish_number shall be 0, 1 or 2", .{tag});
    };
    if (tag == .@"$sformat" or tag == .@"$swrite") return @import("string.zig").write(s, b, tag, args, src);
    if (readFrom(tag)) |first| {
        _ = try @import("string.zig").read(s, b, tag, first, args, src);
        return;
    }
    switch (info.family) {
        .display, .file_out, .simctl, .string => {},
        else => {
            // A function enabled as a task: its value is dropped.
            _ = try lower(s, b, c, src);
            return;
        },
    }
    // The old `systask`: a task that takes a format, and §9.7's simulation
    // controls, are rows of `displays`.
    const row_kind = switch (tag) {
        .@"$monitoron", .@"$monitoroff" => false,
        else => info.family == .display or info.family == .file_out or info.family == .simctl,
    };
    if (!row_kind) {
        _ = try expr.call(s, b, @backingInt(tag), null, try lowerArgs(s, b, args));
        return;
    }
    // §9.5.1/§9.5.2 `$fclose`/`$fflush`: a row (the old `systask` gives
    // every file_out task one) over the plain call, no format; so a guarded
    // simulation control. An unconditional one ends the run where it stands
    // among the prints, which are minted at the end.
    if (tag == .@"$fclose" or tag == .@"$fflush" or (info.family == .simctl and b.conditional != 0)) {
        const r = try expr.call(s, b, @backingInt(tag), null, try lowerArgs(s, b, args));
        try s.setSrc(r.toIndex().?, b.unit.file, src);
        try s.device.displays.append(s.gpa, .{ .name = try s.zcu.intern_pool.getString(s.gpa, name), .call = r.toIndex().?, .file = .empty, .line = 0, .analog_initial = b.analog_initial });
        return;
    }
    const row: u32 = @intCast(s.device.displays.len);
    try s.device.displays.append(s.gpa, .{ .name = try s.zcu.intern_pool.getString(s.gpa, name), .call = undefined, .file = .empty, .line = 0, .analog_initial = b.analog_initial });
    // §9.4.1 a monitor is set up where the statement stands, under its
    // guards, and reports at the end of every accepted step from then on:
    // every operand is the end's (the old `armMonitor`). In a function or an
    // `analog initial` block its operands end with the body, so it reports there.
    const monitor = tag == .@"$monitor" or tag == .@"$fmonitor";
    if (monitor) {
        _ = try expr.call(s, b, @backingInt(SysFn.Tag.@"monitor$arm"), null, &.{.fromIntern(try decl.intern(s, .{ .int = s.monitors }))});
        s.monitors += 1;
    }
    const at_end = monitor and b.function == null and !b.analog_initial;
    if ((b.conditional != 0 or info.family == .file_out or b.function != null) and !at_end) {
        // A guarded print is minted where it stands, and so is a §9.5.2 write
        // and one in an inlined function, whose operands live in the
        // function's `block` and do not reach the end:
        // §9.5.9 sequences it against `$fclose`, `$fgets` and `$ftell`.
        const vals = try s.arena.alloc(Value, args.len);
        for (args, vals) |a, *v| v.* = try printArg(s, b, a);
        const r = try expr.call(s, b, @backingInt(tag), null, try formatted(s, b, tag, args, vals, src));
        try s.setSrc(r.toIndex().?, b.unit.file, src);
        s.device.displays.items(.call)[row] = r.toIndex().?;
        return;
    }
    // §9.4.1 an unconditional print is minted at the end of the analog
    // blocks: an operand that reads a branch flow is lowered there, against
    // the converged sums; every other operand is its value here.
    const pre = try s.arena.alloc(?Value, args.len);
    var late = false;
    for (args, pre) |a, *p| {
        p.* = if (a == .none or at_end or readsFlow(s, b.unit, a, 0)) null else try expr.lower(s, b, a);
        // §9.4.3 a string operand whose value is a known constant prints it.
        if (p.*) |*v| if (v.ty.eql(.string_type)) if (control.stringValue(s, b, v.ref)) |known| {
            v.ref = known;
        };
        late = late or (p.* == null and a != .none);
    }
    // §6.6.1 an unrolled body's genvars are unbound by the end.
    var genvars: std.ArrayList(Genvar) = .empty;
    if (late) {
        var it = b.unit.binds.iterator();
        while (it.next()) |e| if (e.value_ptr.* == .constant and vir.instructions.items(.tag)[@backingInt(e.key_ptr.*)] == .genvar)
            try genvars.append(s.arena, .{ .decl = e.key_ptr.*, .value = e.value_ptr.constant });
    }
    try s.deferred.append(s.arena, .{ .unit = b.unit, .tag = tag, .args = args, .pre = pre, .row = row, .src = src, .gen_path = s.gen_path, .block_path = b.path, .genvars = genvars.items });
}

/// Mints every print (and simulation control) `task` deferred, in source order, at the end of `b`
/// (the main body).
pub fn finishDisplays(s: *Sema, b: *Block) Allocator.Error!void {
    assert(b.parent == null);
    const saved_gen = s.gen_path;
    const saved_block = b.path;
    defer {
        s.gen_path = saved_gen;
        b.path = saved_block;
    }
    for (s.deferred.items) |d| {
        b.unit = d.unit;
        s.gen_path = d.gen_path;
        b.path = d.block_path;
        for (d.genvars) |g| try d.unit.binds.put(s.arena, g.decl, .{ .constant = g.value });
        defer for (d.genvars) |g| {
            _ = d.unit.binds.remove(g.decl);
        };
        const vals = try s.arena.alloc(Value, d.args.len);
        for (d.args, d.pre, vals) |a, p, *v| v.* = p orelse try printArg(s, b, a);
        const call = try expr.call(s, b, @backingInt(d.tag), null, if (SysFn.get(d.tag).family == .simctl) try refsOf(s, vals) else try formatted(s, b, d.tag, d.args, vals, d.src));
        // Where the user wrote the task: its diagnostics point at its name.
        try s.setSrc(call.toIndex().?, d.unit.file, d.src);
        s.device.displays.items(.call)[d.row] = call.toIndex().?;
    }
    assert(s.deferred.items.len <= s.device.displays.len);
}

// ---- private ----

/// §9.7.3 (D2-L): lazily allocates `s.init_error` (zeroed once, at the
/// main body's entry) and sets it to 1. A design with no `$error` in an
/// `analog initial` body pays for neither the slot nor decl.zig's guard.
fn markInitError(s: *Sema, b: *Block) Allocator.Error!void {
    if (s.init_error == .none) {
        const slot = try decl.addAlloc(s, .integer_type);
        s.init_error = .fromIndex(slot);
        try s.entry.append(s.arena, try s.air.addInst(s.gpa, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = s.init_error, .rhs = .fromIntern(.zero) } } }));
    }
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = s.init_error, .rhs = .fromIntern(.one) } } });
}

/// §6.3.6/§9.18 Table 9-29 a hierarchical system parameter read in an
/// instance under the top: the host's value (`host`, the top's) composed
/// with what the instances between them specify (a product for the flips
/// and `$mfactor`, a sum for the rest, `$angle` modulo 360). The top
/// reads the host's alone.
fn hierRead(s: *Sema, b: *Block, k: @import("../Zcu.zig").SystemParam, host: Ref) Allocator.Error!Ref {
    const zcu = s.zcu;
    const hiers = zcu.instances.items(.hier);
    assert(hiers.len != 0);
    const top = s.units.items[0].instance;
    if (b.unit.instance == top) return host;
    const ip = &zcu.intern_pool;
    const here = switch (ip.indexToKey(hiers[@backingInt(b.unit.instance)].get(k))) {
        .float => |f| f,
        // D2-J: did not fold at elaboration (it reads the card); compose
        // as a run-time instruction instead of silently giving up `host`.
        else => return hierReadDynamic(s, b, k, host),
    };
    const at_top = switch (ip.indexToKey(hiers[@backingInt(top)].get(k))) {
        .float => |f| f,
        else => return hierReadDynamic(s, b, k, host),
    };
    return switch (k) {
        .mfactor, .hflip, .vflip => expr.binOp(s, b, .fmul, host, .fromIntern(try decl.intern(s, .{ .real = here / at_top }))),
        .xposition, .yposition => expr.binOp(s, b, .fadd, host, .fromIntern(try decl.intern(s, .{ .real = here - at_top }))),
        .angle => expr.binOp(s, b, .fmod, try expr.binOp(s, b, .fadd, host, .fromIntern(try decl.intern(s, .{ .real = @mod(here - at_top, 360) }))), .fromIntern(try decl.intern(s, .{ .real = 360 }))),
    };
}

/// D2-J's fallback: `here` and `at_top` as refs (`mfactor.hierRef`), composed
/// with `host` the same way the folding path above does.
fn hierReadDynamic(s: *Sema, b: *Block, k: @import("../Zcu.zig").SystemParam, host: Ref) Allocator.Error!Ref {
    const top = s.units.items[0].instance;
    const here = try mfactor.hierRef(s, b, b.unit.instance, k);
    const at_top = try mfactor.hierRef(s, b, top, k);
    return switch (k) {
        .mfactor, .hflip, .vflip => expr.binOp(s, b, .fmul, host, try expr.binOp(s, b, .fdiv, here, at_top)),
        .xposition, .yposition => expr.binOp(s, b, .fadd, host, try expr.binOp(s, b, .fsub, here, at_top)),
        .angle => blk: {
            const c360: Ref = .fromIntern(try decl.intern(s, .{ .real = 360 }));
            const delta = try expr.binOp(s, b, .fmod, try expr.binOp(s, b, .fsub, here, at_top), c360);
            break :blk expr.binOp(s, b, .fmod, try expr.binOp(s, b, .fadd, host, delta), c360);
        },
    };
}

/// §9.15 Table 9-27 `timeUnit` / `timePrecision`: known from the module's
/// `timescale` stamp in seconds; null without a `timescale` or for any other
/// parameter name.
fn simparamTimescale(s: *Sema, b: *Block, args: []const Inst.Ref) Allocator.Error!?Value {
    if (!b.unit.module.stamp.flags.has_timescale) return null;
    if (args.len == 0 or args[0] == .none) return null;
    const c = (try decl.foldRef(s, b.unit, args[0])) orelse return null;
    if (c != .str) return null;
    const val: f64 = if (std.mem.eql(u8, c.str, "timeUnit"))
        b.unit.module.stamp.unit.get()
    else if (std.mem.eql(u8, c.str, "timePrecision"))
        b.unit.module.stamp.precision.get()
    else
        return null;
    return .{ .ref = .fromIntern(try decl.intern(s, .{ .real = val })), .ty = .real_type };
}

/// §9.15 "If param_name is not known, and the optional expression is not
/// supplied, then an error is generated" (E0811): a name that folds and
/// that Table 9-27 (`$simparam`) or 9-28 (`$simparam$str`, which takes no
/// fallback) does not hold. True when raised.
fn unknownSimparam(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!bool {
    if (args.len == 0 or args[0] == .none or (tag == .@"$simparam" and args.len > 1)) return false;
    const c = (try decl.foldRef(s, b.unit, args[0])) orelse return false;
    if (c != .str) return false;
    const known = if (tag == .@"$simparam") SysFn.simparam_names else SysFn.simparam_str_names;
    // `timeUnit`/`timePrecision` are known only under a `timescale.
    const timescale = std.mem.eql(u8, c.str, "timeUnit") or std.mem.eql(u8, c.str, "timePrecision");
    if (known.has(c.str) and (!timescale or b.unit.module.stamp.flags.has_timescale)) return false;
    if (tag == .@"$simparam")
        try s.failRule(.{ .note = try std.fmt.allocPrint(s.arena, "$simparam(\"{s}\", <expression>) supplies the value to use instead, and §9.15 makes that form legal for any name", .{c.str}) }, .E0811, b.unit.file, src, "`\"{s}\"`", .{c.str})
    else
        try s.failRule(.{ .note = "$simparam$str supports \"analysis_name\", \"analysis_type\", \"cwd\", \"module\", \"instance\" and \"path\"" }, .E0811, b.unit.file, src, "`\"{s}\"` is not a Table 9-28 string parameter", .{c.str});
    return true;
}

/// §9.19 `$param_given(p)` in an instance under the top: whether its
/// instance statement, a defparam or its paramset gave `p` a value, a
/// constant elaboration knows. Null at the top, whose card the host reads,
/// and for an argument that is no parameter of the module.
fn paramGiven(s: *Sema, b: *Block, args: []const Inst.Ref) Allocator.Error!?Value {
    const unit = b.unit;
    if (unit.instance == s.units.items[0].instance or args.len != 1) return null;
    const vir = unit.vir;
    const i = args[0].toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) return null;
    const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
    var env = try decl.envOf(s, unit);
    defer env.deinit();
    const at = env.positions.getIndex(d) orelse return null;
    const given = s.zcu.instances.items(.given)[@backingInt(unit.instance)];
    const yes = given != .none and s.zcu.intern_pool.indexToKey(given).aggregate.elems[at] == InternPool.Index.one;
    return .{ .ref = .fromIntern(if (yes) InternPool.Index.one else InternPool.Index.zero), .ty = .integer_type };
}

/// A.8.2 an empty slot before a written argument would shift every later
/// one (`$hypot(x, , y)`), and dropping trailing empty slots must leave an
/// arity the row admits (E0894; the old `writtenArgs`). False after the
/// diagnostic.
fn writtenArgs(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!bool {
    var n = args.len;
    while (n > 0 and args[n - 1] == .none) n -= 1;
    assert(n <= args.len);
    for (args[0..n], 1..) |a, pos| if (a == .none) {
        try s.fail(.E0894, b.unit.file, src, "argument {d} of `{t}` is empty", .{ pos, tag });
        return false;
    };
    if (n == args.len or SysFn.get(tag).args.admits(n)) return true;
    try s.fail(.E0894, b.unit.file, src, "argument {d} of `{t}` is empty", .{ n + 1, tag });
    return false;
}

/// §9.5.1/§9.5.2 a descriptor argument is "a 32-bit integer" (E0888): a
/// real or string literal, or a variable of that type. True after the
/// diagnostic.
/// ponytail: a descriptor that is a real-valued expression (not a name or a literal) is not judged; thread the lowered Value if a fixture needs it
fn checkDescriptor(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref) Allocator.Error!bool {
    const k = SysFn.get(tag).fd;
    if (k == SysFn.no_arg or k >= args.len) return false;
    const i = args[k].toIndex() orelse return false;
    const vir = b.unit.vir;
    const ty: Sema.Type = switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .real => .real_type,
        .str => .string_type,
        else => @import("string.zig").slotType(b, args[k]) orelse return false, // else: every other instruction takes the general case
    };
    const what = switch (ty.ip) {
        .integer_type => return false,
        .real_type => "a real",
        .string_type => "a string",
        else => unreachable,
    };
    try s.fail(.E0888, b.unit.file, args[k], "`{t}`'s descriptor argument is {s}", .{ tag, what });
    return true;
}

/// A.8.2 `analysis ( "id" {, "id"} )`: at least one argument, each a
/// quoted name (E0574). True after the diagnostic.
fn refuseAnalysisArgs(s: *Sema, b: *Block, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!bool {
    const vir = b.unit.vir;
    if (args.len == 0) {
        try s.fail(.E0574, b.unit.file, src, "`analysis()` names no analysis", .{});
        return true;
    }
    for (args, 0..) |a, k| {
        const i = a.toIndex() orelse {
            try s.failRule(.{ .part = .{ .arg = @intCast(k) } }, .E0574, b.unit.file, src, "each argument of `analysis()` is a quoted analysis name", .{});
            return true;
        };
        if (vir.instructions.items(.tag)[@backingInt(i)] == .str) continue;
        try s.failRule(.{ .part = .{ .arg = @intCast(k) } }, .E0574, b.unit.file, src, "each argument of `analysis()` is a quoted analysis name", .{});
        return true;
    }
    return false;
}

/// Whether `args` is one name of a parameter (or genvar), §9.19's
/// `$param_given` argument.
fn isParamName(vir: *const Vir, args: []const Inst.Ref) bool {
    if (args.len != 1) return false;
    const i = args[0].toIndex() orelse return false;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) return false;
    const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
    return switch (vir.instructions.items(.tag)[@backingInt(d)]) {
        .param, .aliasparam, .genvar => true,
        else => false, // else: a variable, net or port is no parameter
    };
}

/// A call of `tag` with `n` arguments, which its row does not admit: a
/// §4.3 function or §4.5 operator is E0506, any other system call E0887
/// (the old `checkArity`).
fn arity(s: *Sema, b: *Block, tag: SysFn.Tag, n: usize, src: Inst.Ref) Allocator.Error!void {
    const a = SysFn.get(tag).args;
    assert(!a.admits(n));
    switch (SysFn.get(tag).family) {
        // §4.5 an operator's mandatory arguments (the old `analog_op.zig`).
        .analog_op => if (n < a.min)
            try s.fail(.E0505, b.unit.file, src, "`{t}()` needs {d} argument(s), got {d}", .{ tag, a.min, n })
        else
            try s.fail(.E0506, b.unit.file, src, "`{t}()` takes at most {d} argument(s), got {d} (A.8.2)", .{ tag, a.max, n }),
        .math => try s.fail(.E0506, b.unit.file, src, "`{t}()` takes {f}", .{ tag, Count{ .a = a, .noun = false } }),
        else => try s.fail(.E0887, b.unit.file, src, "`{t}` takes {f}, got {d}", .{ tag, Count{ .a = a }, n }),
    }
}

/// An arity in the old `checkArity`'s words: `1 argument`, `3 arguments`,
/// `at most 1 argument`, `0 to 2 arguments` (no noun after a §4.3
/// function's count: `takes 2`).
const Count = struct {
    a: SysFn.Arity,
    noun: bool = true,

    pub fn format(c: Count, w: *std.Io.Writer) std.Io.Writer.Error!void {
        const open = c.a.max == std.math.maxInt(u8);
        if (c.a.min == c.a.max) {
            try w.print("{d}", .{c.a.min});
        } else if (c.a.min == 0 and !open) {
            try w.print("at most {d}", .{c.a.max});
        } else if (open) {
            try w.print("at least {d}", .{c.a.min});
        } else try w.print("{d} to {d}", .{ c.a.min, c.a.max });
        if (!c.noun) return;
        const last = if (c.a.min == c.a.max or open) c.a.min else c.a.max;
        try w.writeAll(if (last == 1) " argument" else " arguments");
    }
};

/// A print operand's value; a null argument is §9.4.1's space.
fn printArg(s: *Sema, b: *Block, a: Inst.Ref) Allocator.Error!Value {
    if (a == .none) return .{ .ref = .fromIntern(try decl.intern(s, .{ .str = " " })), .ty = .string_type };
    return expr.lower(s, b, a);
}

/// A print's operand refs, after §9.4.3 judged and marked `vals` (format.zig).
fn formatted(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, vals: []Value, src: Inst.Ref) Allocator.Error![]const Ref {
    const format = @import("format.zig");
    try format.operands(s, b, format.skipOf(tag, vals), args, 0, vals, src);
    return refsOf(s, vals);
}

fn refsOf(s: *Sema, vals: []const Value) Allocator.Error![]const Ref {
    const refs = try s.arena.alloc(Ref, vals.len);
    for (vals, refs) |v, *r| r.* = v.ref;
    return refs;
}

/// Whether `r` reads a branch flow (an access whose name is a flow's
/// anywhere): such an operand is lowered at the end of the blocks.
fn readsFlow(s: *Sema, unit: *const Sema.Unit, r: Inst.Ref, depth: u32) bool {
    const i = r.toIndex() orelse return false;
    if (depth > expr.depth_max) return false;
    const vir = unit.vir;
    const data = vir.instructions.items(.data)[@backingInt(i)];
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .call => {
            const c = decl.payloadOf(vir, Inst.Call, i);
            if (c.callee.toIndex()) |callee| if (vir.instructions.items(.tag)[@backingInt(callee)] == .str_ref) {
                const name = vir.string(vir.instructions.items(.data)[@backingInt(callee)].str_tok.start);
                if (s.access_kind.get(name)) |k| return k == .flow or s.access_both.contains(name);
            };
            for (vir.list(Inst.Ref, c.args)) |a| if (readsFlow(s, unit, a, depth + 1)) return true;
            return false;
        },
        .call_sys => {
            const c = decl.payloadOf(vir, Inst.SysCall, i);
            for (vir.list(Inst.Ref, c.args)) |a| if (readsFlow(s, unit, a, depth + 1)) return true;
            return false;
        },
        .pos, .neg, .not, .bit_not, .red_and, .red_nand, .red_or, .red_nor, .red_xor, .red_xnor => return readsFlow(s, unit, data.un_node.operand, depth + 1),
        .add, .sub, .mul, .div, .mod, .pow, .shl, .shr, .ashl, .ashr, .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq, .bit_and, .bit_or, .bit_xor, .bit_xnor, .bool_and, .bool_or => {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            return readsFlow(s, unit, bin.lhs, depth + 1) or readsFlow(s, unit, bin.rhs, depth + 1);
        },
        .ternary => {
            const t = decl.payloadOf(vir, Inst.Triple, i);
            return readsFlow(s, unit, t.a, depth + 1) or readsFlow(s, unit, t.b, depth + 1) or readsFlow(s, unit, t.c, depth + 1);
        },
        // An assignment pattern's or a concatenation's operands (a function's
        // array actual `'{I(br), 0.0}`), a replication's, a select's.
        .pattern, .concat => {
            for (vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Refs, i))) |a| if (readsFlow(s, unit, a, depth + 1)) return true;
            return false;
        },
        .pattern_repl, .replicate, .elem => {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            return readsFlow(s, unit, bin.lhs, depth + 1) or readsFlow(s, unit, bin.rhs, depth + 1);
        },
        else => return false, // else: a leaf reads no flow
    }
}

/// The first destination argument of a §9.5.4/§9.12 reader, or null.
fn readFrom(tag: SysFn.Tag) ?usize {
    return switch (tag) {
        .@"$sscanf", .@"$fscanf" => 2,
        .@"$fgets" => 0,
        .@"$ferror" => 1,
        .@"$value$plusargs" => 1,
        else => null, // else: no destination argument
    };
}

/// §9.19 `$port_connected(p)`: the root's port is the host's bit (a call
/// on its ordinal); a child's is known here, from its connection.
fn portConnected(s: *Sema, b: *Block, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    const unit = b.unit;
    const vir = unit.vir;
    const a = if (args.len == 1) args[0].toIndex() else null;
    const port: ?Inst.Index = if (a) |i| if (vir.instructions.items(.tag)[@backingInt(i)] == .decl_ref) decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl) else null else null;
    const ordinal: ?u32 = if (port) |p| for (vir.body(unit.module.ports), 0..) |f, k| {
        if (decl.portDecl(vir, f) == p) break @intCast(k);
    } else null else null;
    const k = ordinal orelse {
        try s.failArg(.E0822, unit.file, src, args, 0, "$port_connected requires a port identifier", .{});
        return expr.poison;
    };
    if (unit.prefix.len == 0) return .{ .ref = try expr.call(s, b, @backingInt(SysFn.Tag.@"$port_connected"), .integer_type, &.{.fromIntern(try decl.intern(s, .{ .int = k }))}), .ty = .integer_type };
    const zcu = s.zcu;
    const list = zcu.instances.items(.ports)[@backingInt(unit.instance)];
    const formals = zcu.ports.items(.formal)[list.start..][0..list.len];
    const actuals = zcu.ports.items(.actual)[list.start..][0..list.len];
    const connected = for (formals, actuals) |f, act| {
        if (decl.portDecl(vir, f) == port.?) break act != .none;
    } else false;
    return .{ .ref = .fromIntern(if (connected) .one else .zero), .ty = .integer_type };
}

/// §9.2 a digital-context name in an analog block is E0806; §9.22 a driver
/// access function outside a connect module E0818 (and in one's analog
/// block E0806).
fn refuseContext(s: *Sema, b: *Block, tag: SysFn.Tag, src: Inst.Ref) Allocator.Error!bool {
    return refuseIn(s, b, SysFn.get(tag).context, @tagName(tag), src);
}

/// `refuseContext` for a spelling of `SysFn.foreign`.
fn refuseForeign(s: *Sema, b: *Block, name: []const u8, src: Inst.Ref) Allocator.Error!bool {
    // Annex G Table G.1: the v1.0 spelling of `limexp`.
    if (std.mem.eql(u8, name, "$limexp")) {
        try s.failRule(.{ .suggest = "limexp" }, .E0808, b.unit.file, src, "`$limexp`", .{});
        return true;
    }
    // A name VerA mints for its own rewrites.
    if (SysFn.reserved.has(name)) {
        try s.fail(.E1014, b.unit.file, src, "`{s}`", .{name});
        return true;
    }
    return refuseIn(s, b, SysFn.foreign.get(name) orelse return false, name, src);
}

fn refuseIn(s: *Sema, b: *Block, context: SysFn.Context, name: []const u8, src: Inst.Ref) Allocator.Error!bool {
    switch (context) {
        .both, .analog => return false,
        .digital => try s.fail(.E0806, b.unit.file, src, "`{s}`", .{name}),
        .connect => {
            const in_cm = b.unit.module.flags.kind == .connectmodule;
            if (in_cm and !std.mem.eql(u8, name, "$receiver_count"))
                try s.failRule(.{ .note = "§9.2 Tables 9-19/9-20: \"Supported in analog context of connectmodule: No\"; call it from an `always` or `initial` block of the connect module" }, .E0806, b.unit.file, src, "`{s}` in the analog block of a connect module", .{name})
            else
                try s.failRule(.{ .note = try std.fmt.allocPrint(s.arena, "§9.22: \"Driver access functions can only be called from connect modules.\" This is a `{t}`", .{b.unit.module.flags.kind}) }, .E0818, b.unit.file, src, "`{s}` can only be called from a connect module", .{name});
        },
    }
    return true;
}

/// Each argument lowered, in order; an omitted one is a real 0.
/// `$clog2(arg)` folded at `arg`'s own width in `b`'s instance, or null
/// when `arg` reads a run-time value.
fn clog2Fold(s: *Sema, b: *Block, arg: Inst.Ref) Allocator.Error!?i64 {
    var env = try decl.envOf(s, b.unit);
    defer env.deinit();
    return @import("eval_fn.zig").clog2Sized(&env, arg);
}

fn lowerArgs(s: *Sema, b: *Block, args: []const Inst.Ref) Allocator.Error![]const Ref {
    const out = try s.arena.alloc(Ref, args.len);
    for (args, out) |a, *o| o.* = if (a == .none) .fromIntern(.zero_real) else (try expr.lower(s, b, a)).ref;
    return out;
}

/// Engine extension (no LRM basis): `$prev(e)` is `e` at the last accepted
/// solve through the §5.6.1.2 `path_prev` latch (0.0 before the first commit).
fn lowerPrev(s: *Sema, b: *Block, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    if (args.len != 1 or args[0] == .none) {
        try s.fail(.E0809, b.unit.file, src, "`$prev` takes exactly 1 argument, got {d}", .{args.len});
        return expr.poison;
    }
    const v = try expr.coerce(s, b, try expr.lower(s, b, args[0]), .real_type);
    const reactive = @import("reactive.zig");
    return .{
        .ref = if (reactive.coeffIsConst(s, v)) v else try expr.unOp(s, b, .path_prev, v),
        .ty = .real_type,
    };
}

/// §12.32.3 W0852 at each call of a `$name` function this compiler does not
/// define: grammatical, and left to a VPI application (the old
/// `emitUnregistered`, which a task statement's call never reached).
fn unregistered(s: *Sema, b: *Block, name: []const u8, src: Inst.Ref) Allocator.Error!void {
    try s.fail(.W0852, b.unit.file, src, "`{s}` is not a system function this compiler defines, so it is exported in `systf_calls` for a VPI application to supply; a host that binds none will not build", .{name});
}

/// §12 a user system function: a `call` of `user_callee`, its name in
/// `device.systf` for the host's table.
fn userCall(s: *Sema, b: *Block, name: []const u8, args: []const Inst.Ref, ty: ?Sema.Type, src: Inst.Ref) Allocator.Error!Value {
    const refs = try lowerArgs(s, b, args);
    const r = try expr.call(s, b, expr.user_callee, ty, refs);
    try s.device.systf.append(s.gpa, .{ .name = try s.zcu.intern_pool.getString(s.gpa, name), .call = r.toIndex().?, .file = .empty, .line = 0 });
    try unregistered(s, b, name, src);
    try @import("vpi.zig").call(s, b, src, false);
    // §12.32.1 a function registered vpiIntFunc: its real result rounded (§4.2.1.1).
    for (s.zcu.int_systfs) |n| if (std.mem.eql(u8, n, name)) return .{ .ref = try expr.coerce(s, b, .{ .ref = r, .ty = .real_type }, .integer_type), .ty = .integer_type };
    return .{ .ref = r, .ty = ty orelse .real_type };
}

/// §12.22.2 a user system task and its output arguments: every argument that
/// names a scalar `real` or `integer` variable (not a `reg`) is read back
/// after the call via `systf$out(k, j, args...)`, `j` 1-based, and written
/// back to its slot (`old-final:src/analog/systask.zig`'s `systfOutputs`).
fn userTask(s: *Sema, b: *Block, name: []const u8, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!void {
    assert(name.len >= 2);
    assert(name[0] == '$');
    const refs = try lowerArgs(s, b, args);
    const r = try expr.call(s, b, expr.user_callee, null, refs);
    // Where a W0852 for the call points (backend.zig, `codegen.Facts`).
    try s.setSrc(r.toIndex().?, b.unit.file, src);
    const k: u32 = @intCast(s.device.systf.len);
    try s.device.systf.append(s.gpa, .{ .name = try s.zcu.intern_pool.getString(s.gpa, name), .call = r.toIndex().?, .file = .empty, .line = 0 });
    assert(s.device.systf.len == k + 1);
    try @import("vpi.zig").call(s, b, src, true);
    const vir = b.unit.vir;
    const discrete = @import("discrete.zig");
    for (args, 0..) |a, j| {
        const ai = a.toIndex() orelse continue;
        if (vir.instructions.items(.tag)[@backingInt(ai)] != .decl_ref) continue;
        if (discrete.base(vir, a)) |vd| {
            if (vir.instructions.items(.tag)[@backingInt(vd)] == .variable and decl.payloadOf(vir, Inst.Variable, vd).flags.storage == .reg) continue;
        }
        const first = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(ai)].decl_tok.decl);
        const bind = b.unit.binds.get(first) orelse continue;
        if (bind != .slot or bind.slot.ty.eql(.string_type)) continue;
        const out_args = try s.arena.alloc(Ref, refs.len + 2);
        out_args[0] = .fromIntern(try decl.intern(s, .{ .int = k }));
        out_args[1] = .fromIntern(try decl.intern(s, .{ .int = @intCast(j + 1) }));
        @memcpy(out_args[2..], refs);
        const out = try expr.call(s, b, @backingInt(SysFn.Tag.@"systf$out"), .real_type, out_args);
        try control.assignTo(s, b, a, .{ .ref = out, .ty = .real_type }, src);
    }
}

/// §4.3 a Table 4-14/4-15 function over its operands (the old `analog/math.zig`).
fn math(s: *Sema, b: *Block, m: SysFn.Math, args: []const Inst.Ref) Allocator.Error!Value {
    var vals: [2]Value = undefined;
    for (args, vals[0..args.len]) |a, *v| {
        v.* = try expr.lower(s, b, a);
        if (v.ty.eql(.string_type)) {
            try s.fail(.E0321, b.unit.file, a, "a §4.3 math function operand shall be numeric (integer or real); this one is a string", .{});
            return expr.poison;
        }
    }
    switch (m) {
        .abs => {
            const a = vals[0];
            return .{ .ref = try expr.unOp(s, b, if (a.ty.eql(.integer_type)) .iabs else .fabs, a.ref), .ty = a.ty };
        },
        .min, .max => {
            const real = vals[0].ty.eql(.real_type) or vals[1].ty.eql(.real_type);
            const ty: Sema.Type = if (real) .real_type else .integer_type;
            const tag: Air.Inst.Tag = if (m == .min) (if (real) .fmin else .imin) else (if (real) .fmax else .imax);
            return .{ .ref = try expr.binOp(s, b, tag, try expr.coerce(s, b, vals[0], ty), try expr.coerce(s, b, vals[1], ty)), .ty = ty };
        },
        else => {}, // else: a real function, below
    }
    const tag: Air.Inst.Tag = switch (m) {
        .sqrt => .sqrt,
        .exp => .exp,
        .expm1 => .expm1,
        .ln => .ln,
        .ln1p => .ln1p,
        .log10 => .log10,
        .pow => .pow,
        .hypot => .hypot,
        .floor => .floor,
        .ceil => .ceil,
        .sin => .sin,
        .cos => .cos,
        .tan => .tan,
        .asin => .asin,
        .acos => .acos,
        .atan => .atan,
        .atan2 => .atan2,
        .sinh => .sinh,
        .cosh => .cosh,
        .tanh => .tanh,
        .asinh => .asinh,
        .acosh => .acosh,
        .atanh => .atanh,
        .abs, .min, .max => unreachable, // returned above
    };
    if (Air.tag_info.getPtrConst(tag).class == .un_op) return .{ .ref = try expr.unOp(s, b, tag, try expr.coerce(s, b, vals[0], .real_type)), .ty = .real_type };
    assert(args.len == 2);
    return .{ .ref = try expr.binOp(s, b, tag, try expr.coerce(s, b, vals[0], .real_type), try expr.coerce(s, b, vals[1], .real_type)), .ty = .real_type };
}
