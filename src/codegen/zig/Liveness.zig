//! What the Zig backend knows of an `Air` body before it writes a line
//! (Zig's `Air/Liveness.zig` for this backend): per instruction the solver
//! unknowns its value may depend on (`masks`: the derivative lanes the
//! emitted family value carries, `zOf(S, mask)`), whether anything reads it
//! (`used`: a pure value nothing reads is not emitted, since Zig refuses an
//! unused local), and per `alloc` whether anything writes it (`assigned`: a
//! slot nothing writes is a `const`). Slots and `block` results join every
//! value written to them, flow-insensitively, to a fixed point; the slots
//! of one §3.2.2 array share one mask (`Function` types them as one array).
//! Cites: VAMS-2023 §4.4 (probes), §5.7 (assignments), §4.5.14 (`ddx`).
//!
//! The data, by `data-oriented-design`'s six questions:
//! 1. In: one `Air`. Out: three columns over its instructions.
//! 2. One per device; tens to tens of thousands of rows.
//! 3. Row `i` is `Air.Inst.Index` `i`; a mask is one bit per unknown, at
//!    most `unknowns_max` of them, in `mw = max(1, ceil(n_u / 64))` u64
//!    words: one flat column, row `i` at `words[i * mw ..][0..mw]`.
//! 4. Read by row while `Function` renders an instruction.
//! 5. Lives for one `generate`.
//! 6. Written once by `init`, read only after.
//!
//! Contents:
//! - fields `mw`, `words`, `used`, `assigned`, `targeted`, `kept`, `slot_read`, `pruned`
//! - `pub const Phase = enum(u8) { core, say, noise, display }`, `pub const Options = struct`
//! - `pub const Mask = struct` (`eql`, `isZero`, `format`), `pub const unknowns_max: u32`
//! - `pub fn prune(l: *Liveness, arena: Allocator, air: Air, opts: Options) Allocator.Error!void`
//! - `pub fn wordsOf(n_u: u32) u32`
//! - `pub fn init(arena: Allocator, air: Air, n_u: u32, opts: Options) Allocator.Error!Liveness`
//! - `pub fn mask(l: Liveness, i: u32) Mask`
//! - `pub fn maskOf(l: Liveness, ref: Air.Inst.Ref) Mask`
//! - `pub fn effect(air: Air, tag: Air.Inst.Tag, data: Air.Inst.Data) bool`
//! - `pub fn randomSeedSlot(air: Air, data: Air.Inst.Data) ?Air.Inst.Index`
//! - `pub fn simReads(l: Liveness, air: Air, ip: *const InternPool) contract.SimReads`
//! - `pub fn isKnownSimparamName(name: []const u8) bool`
//! - `pub const Operands = struct` (`collect`, `slice`)

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Air = @import("air");
const InternPool = @import("intern_pool");
const Inst = Air.Inst;
const SysFn = @import("vams").SysFn;
const contract = @import("contract");

/// Which emitted body `Liveness` serves: each body renders a different
/// subset of call arguments (`core` records operator controls, `say` runs
/// display tasks without operator `td`, `noise` reads §4.6.4.1/.2 PSD args).
/// `display` is a printing device's display body, which performs the §9.5
/// calls `say` leaves out. `setup` computes the card's values once
/// (`setup.zig`): its outputs are its roots, and it runs no effect.
pub const Phase = enum(u8) { core, say, noise, display, setup };

/// Inputs beyond `air` and `n_u` for `init`.
pub const Options = struct {
    phase: Phase = .core,
    /// Pool used to check compile-time `$simparam` names (null skips that check).
    ip: ?*const InternPool = null,
    /// Per-instruction extra effect roots (`say` display calls, `noise` resist slots).
    roots: ?[]const bool = null,
    /// §3.2.2 declared arrays whose slots share one mask.
    arrays: []const Air.Device.Array = &.{},
    /// Per instruction: a value the body reads from `Model.su` (CP4,
    /// `setup.zig`): its operands are not read and, a `load`, its slot not.
    leaf: ?[]const bool = null,
    /// `setup`: per instruction, its control is computed in `setup` (a `br`
    /// or `repeat` outside it is not written there).
    ctl: ?[]const bool = null,
    /// Per instruction, whether a §9.7.3 `$fatal`/`$error` message renders
    /// it (`status.reads`); a status call reads no other operand. Null: it
    /// reads every one (the display body prints the whole message).
    status_reads: ?[]const bool = null,
    /// Per instruction, its §4.3.2/§4.2.4 obligation holds for every legal
    /// input (`Air.Float.Verdict.safe`): a value that cannot stop the
    /// process, written only when read. Null: none proven.
    safe: ?[]const bool = null,
};

/// The unknowns a value may depend on, a view of `mw` words: bit `u` is
/// unknown `u`, in word `u / 64`. Its `{f}` text is the Zig literal of
/// `contract.MaskOf(n_u)` without the `0x`.
pub const Mask = struct {
    words: []const u64,

    /// Whether `a` and `b` name the same unknowns. Asserts equal widths.
    pub fn eql(a: Mask, b: Mask) bool {
        assert(a.words.len == b.words.len);
        return std.mem.eql(u64, a.words, b.words);
    }

    /// Whether no unknown is named.
    pub fn isZero(m: Mask) bool {
        assert(m.words.len != 0);
        return std.mem.allEqual(u64, m.words, 0);
    }

    /// The hex digits of one literal: the highest nonzero word unpadded,
    /// each word below it 16 digits, so a one-word mask writes as its
    /// `u64` did and a zero mask as `0`.
    pub fn format(m: Mask, w: *std.Io.Writer) std.Io.Writer.Error!void {
        assert(m.words.len != 0);
        var top = m.words.len - 1;
        while (top > 0 and m.words[top] == 0) top -= 1;
        try w.print("{x}", .{m.words[top]});
        for (0..top) |k| try w.print("{x:0>16}", .{m.words[top - 1 - k]});
    }
};

/// Most unknowns a device may have: `contract.MaskOf(n_u)` is one
/// `u<n_u>`, and Zig's widest integer is `u65535` (`std_kernels.Family`
/// takes `n_u` as a `u16`).
pub const unknowns_max: u32 = std.math.maxInt(u16);

/// Words per mask (`wordsOf(n_u)`); 1 up to 64 unknowns.
mw: u32,
/// Per instruction `mw` words, row `i` at `words[i * mw ..][0..mw]`: the
/// unknowns its value (an `alloc`'s: every value assigned to it; a
/// `block`'s: every `br` operand) may depend on.
words: []u64,
/// `mw` zero words: a constant's mask.
zero: []const u64,
/// `mw` words of scratch for `propagate` and `joinArrays`.
acc: []u64,
/// Per instruction: some instruction reads it as an operand.
used: []bool,
/// Per instruction: an `alloc` some `assign` writes.
assigned: []bool,
/// Per instruction: a `block` some `br` leaves (an unbroken one needs no label).
targeted: []bool,
/// Per instruction: the statement is written. An `assign` when its slot is
/// read; a `cond_br`, `block` or `loop` when a statement inside it is (a
/// value `block` also when its value is used); a `br` or `repeat` when the
/// construct it leaves is; `ret`, a path latch and an effect call always; a
/// value that may stop the process (`mayStop`) when anything reads it,
/// written whether or not its reader is.
/// In `core` every `effect` until `prune`.
kept: []bool,
/// Per `alloc`: a used `load` reads the slot, a root names it (a phase
/// output), or it is no scalar real or integer (never pruned). All true in
/// `core` until `prune`.
slot_read: []bool,
/// Whether `kept` prunes statements (every phase but `core`, and `core`
/// after `prune`): `Function` then writes a body with no kept statement as
/// empty.
pruned: bool,
/// `Options.leaf`, kept for `Function`: a used leaf is written as its
/// `Model.su` field.
leaf: ?[]const bool,

/// The value operands of one instruction (a `call`'s arguments, a
/// `select`'s three, ...), at most `max` of them; the rest of a long call
/// are read through `rest`.
pub const Operands = struct {
    buf: [3]Inst.Ref = undefined,
    len: u8 = 0,
    rest: []const u32 = &.{},

    /// Fills the operands of instruction (`tag`, `data`). When `phase` is
    /// given, a `call` only reports the arguments that body actually renders
    /// (dropping unread `$param_given` args, known `$simparam` fallbacks,
    /// §4.6.4.3/.4 noise-table knots, §4.6.4.1/.2 args outside `noise`,
    /// `transition`'s `td` outside `core`, and ignored trailing tolerances);
    /// `null` reports every operand.
    pub fn collect(o: *Operands, air: Air, tag: Inst.Tag, data: Inst.Data, phase: ?Phase, ip: ?*const InternPool) void {
        assert(o.len == 0);
        switch (tag) {
            .select, .store => {
                const bin = air.extraData(Air.Bin, data.pl_op.payload).data;
                o.push(data.pl_op.operand);
                o.push(bin.lhs);
                o.push(bin.rhs);
            },
            .cond_br => o.push(data.pl_op.operand),
            // §3.2.2 an element read or write names its array by the first
            // slot (`joinArrays` shares one mask over every element).
            .eload => {
                o.push(.fromIndex(air.extraData(Air.Elem, data.pl_op.payload).data.base));
                o.push(data.pl_op.operand);
            },
            .eassign => {
                const x = air.extraData(Air.ElemAssign, data.pl_op.payload).data;
                o.push(.fromIndex(x.base));
                o.push(data.pl_op.operand);
                o.push(x.value);
            },
            .call => {
                const x = air.extraData(Air.Call, data.ty_pl.payload);
                const args = air.extra[x.end..][0..x.data.args_len];
                if (phase) |p| return o.collectCall(x.data.callee, args, p, ip);
                o.rest = args;
            },
            .br => o.push(data.br.operand),
            .anew, .arg, .probe, .alloc, .block, .loop, .repeat => {},
            // Outside `core` a path latch reads its `Instance` field, not
            // its operand (`paths.genInst`).
            .path_prev, .path_acc => if (phase == null or phase.? == .core) o.push(data.un_op),
            else => switch (Air.tag_info.getPtrConst(tag).class) { // else: the rest read their operands by class
                .un_op => o.push(data.un_op),
                .bin_op => {
                    o.push(data.bin_op.lhs);
                    o.push(data.bin_op.rhs);
                },
                .pl_op, .ty_pl, .ty, .ty_index, .br, .repeat => unreachable, // each has its prong above
            },
        }
    }

    /// Collects only the arguments of `callee` that `phase` renders into Zig.
    fn collectCall(o: *Operands, callee: u32, args: []const u32, phase: Phase, ip: ?*const InternPool) void {
        assert(o.len == 0);
        if (callee > max_sysfn_tag) {
            o.rest = args;
            return;
        }
        const fn_tag: SysFn.Tag = @fromBackingInt(@intCast(callee));
        switch (fn_tag) {
            // `$param_given` reads the Air `.arg` index statically (`calls.zig`);
            // `noise_table`/`noise_table_log` export knots in `noise_tables` /
            // `noiseTablePoints`, never inside any body.
            .@"$param_given", .noise_table, .noise_table_log => return,
            // §4.6.4.1/.2 `core` and `say` render a constant 0; `noiseCore`
            // reads `pwr` (and `exp` for flicker), never the string label.
            .white_noise => if (phase == .noise) {
                o.rest = args[0..@min(args.len, 1)];
            },
            .flicker_noise => if (phase == .noise) {
                o.rest = args[0..@min(args.len, 2)];
            },
            // §9.15 a known `$simparam` name never renders its fallback arg.
            .@"$simparam" => {
                if (ip != null and args.len >= 1 and isKnownSimparamRef(ip.?, @fromBackingInt(args[0]))) return;
                o.rest = args;
            },
            // §4.5.8 `ops.zig` reads `expr, td, rise, fall` in `core`, and only
            // `expr, rise, fall` in `say`/`noise` (`td` is `updateState`'s alone;
            // `time_tol` at index 4 is never read).
            .transition => {
                if (phase == .core) {
                    o.rest = args[0..@min(args.len, 4)];
                } else {
                    if (args.len > 0) o.push(@fromBackingInt(args[0]));
                    if (args.len > 2) o.push(@fromBackingInt(args[2]));
                    if (args.len > 3) o.push(@fromBackingInt(args[3]));
                }
            },
            // §4.5.5/§4.5.10 `ops.zig` reads only the leading controls, never trailing tolerances.
            .idtmod => o.rest = args[0..@min(args.len, 4)],
            .last_crossing => o.rest = args[0..@min(args.len, 2)],
            else => switch (SysFn.get(fn_tag).family) {
                // §9.5 a descriptor call renders its type's zero (`calls.fileZero`)
                // in every body but the one that performs it (`files.zig`).
                .file_out, .file_func => if (phase == .display) {
                    o.rest = args;
                },
                else => o.rest = args, // else: every other call, `ac_stim` included
            },
        }
    }

    fn push(o: *Operands, r: Inst.Ref) void {
        if (r == .none) return;
        o.buf[o.len] = r;
        o.len += 1;
    }

    /// The operands, the fixed ones then a call's.
    pub fn slice(o: *const Operands) []const Inst.Ref {
        if (o.rest.len != 0) {
            assert(o.len == 0);
            return @ptrCast(o.rest);
        }
        return o.buf[0..o.len];
    }
};

const max_sysfn_tag = std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type);

const Liveness = @This();

/// Whether `name` is a §9.15 `$simparam` name that `calls.simparam` answers
/// directly without reading its fallback argument (`calls.zig` verifies
/// `host_params` against this list).
pub fn isKnownSimparamName(name: []const u8) bool {
    const known = [_][]const u8{
        "iteration", "dt",                "scale",  "shrink",
        "tnom",      "reltol",            "abstol", "vntol",
        "gmin",      "sourceScaleFactor",
    };
    for (known) |k| if (std.mem.eql(u8, name, k)) return true;
    return false;
}

/// Computes the three columns of `air`, whose probes read `n_u` unknowns,
/// into `arena`; `opts.roots`, per instruction, adds effects (the display
/// tasks `say` records, the assigned resist slots `noise` reads); each of
/// `opts.arrays` gets the join of its slots' masks.
/// Asserts `n_u <= unknowns_max` (the caller refuses past it) and that
/// every probe reads an unknown below `n_u`.
pub fn init(arena: Allocator, air: Air, n_u: u32, opts: Options) Allocator.Error!Liveness {
    assert(n_u <= unknowns_max);
    if (opts.roots) |r| assert(r.len == air.instructions.len);
    const n = air.instructions.len;
    const mw = wordsOf(n_u);
    const zero = try arena.alloc(u64, mw);
    @memset(zero, 0);
    const l: Liveness = .{
        .mw = mw,
        .words = try arena.alloc(u64, n * mw),
        .zero = zero,
        .acc = try arena.alloc(u64, mw),
        .used = try arena.alloc(bool, n),
        .assigned = try arena.alloc(bool, n),
        .targeted = try arena.alloc(bool, n),
        .kept = try arena.alloc(bool, n),
        .slot_read = try arena.alloc(bool, n),
        .pruned = opts.phase != .core,
        .leaf = opts.leaf,
    };
    @memset(l.words, 0);
    @memset(l.used, false);
    @memset(l.assigned, false);
    @memset(l.targeted, false);
    @memset(l.kept, false);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (tags, datas) |tag, data| {
        if (tag == .assign) l.assigned[@backingInt(data.bin_op.lhs.toIndex().?)] = true;
        if (tag == .eassign) {
            const x = air.extraData(Air.ElemAssign, data.pl_op.payload).data;
            @memset(l.assigned[@backingInt(x.base)..][0..Air.arraySlots(x.count)], true);
        }
        if (tag == .br) l.targeted[@backingInt(data.br.block_inst)] = true;
    }
    try l.settle(arena, air, opts);
    // Each pass only ORs bits in, so it stops: at most one pass per bit of
    // every slot and block, plus the pass that sees nothing change.
    const passes_max = @as(u64, n) * n_u + 2;
    var pass: u64 = 0;
    while (l.propagate(air, n_u) or l.joinArrays(opts.arrays)) : (pass += 1) assert(pass < passes_max);
    assert(l.words.len == n * mw);
    return l;
}

/// CP3b: reruns `used`, `kept` and `slot_read` over `core` with `roots`
/// (per instruction: the slots `core`'s return names, `DeclGen.retSlot`)
/// as the only outputs, so `core` writes a statement only when its slot is
/// read. The masks stay: they do not depend on what is written.
pub fn prune(l: *Liveness, arena: Allocator, air: Air, opts: Options) Allocator.Error!void {
    assert(!l.pruned);
    assert(opts.phase == .core);
    assert(opts.roots.?.len == l.used.len);
    l.pruned = true;
    l.leaf = opts.leaf;
    @memset(l.used, false);
    @memset(l.kept, false);
    @memset(l.slot_read, false);
    try l.settle(arena, air, opts);
    assert(l.pruned);
}

/// Seeds `kept` and `slot_read` (by `pruned`) and runs `markUsed` to its
/// fixpoint over the main body.
fn settle(l: Liveness, arena: Allocator, air: Air, opts: Options) Allocator.Error!void {
    const n = air.instructions.len;
    assert(l.used.len == n);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    // Only the main body's instructions run in `core`: a derived
    // parameter's tree (`Param.derive`) sits outside it and reads args the
    // body may not.
    const reach = try arena.alloc(bool, n);
    @memset(reach, false);
    const parent = try arena.alloc(u32, n);
    @memset(parent, no_parent);
    markReach(air, air.mainBody(), reach, parent, no_parent);
    if (!l.pruned) {
        for (tags, datas, reach, l.kept) |tag, data, r, *k| k.* = r and effect(air, tag, data);
        @memset(l.slot_read, true);
    } else {
        for (tags, datas, 0..) |tag, data, i| {
            if (tag != .alloc) continue;
            const root = if (opts.roots) |rs| rs[i] else false;
            // `setup` reads no array or string (`setup.plan` hoists none).
            l.slot_read[i] = root or (opts.phase != .setup and !isScalar(opts.ip, data.ty));
        }
        if (opts.phase != .setup) for (opts.arrays) |a| @memset(l.slot_read[@backingInt(a.slot)..][0..Air.arraySlots(a.count)], true);
        // `setup`'s roots are values it stores, read or not.
        if (opts.phase == .setup) for (tags, opts.roots.?, l.used) |tag, root, *u| {
            u.* = u.* or (root and tag != .alloc);
        };
    }
    // §9.13 a random call with a variable seed writes back to that slot.
    for (tags, datas, reach) |tag, data, r| {
        if (!r or tag != .call) continue;
        if (randomSeedSlot(air, data)) |slot| l.assigned[@backingInt(slot)] = true;
    }
    // Backward from the effects: a value only a print reads is dead in the
    // residual. Operands mostly precede their readers, so a reverse sweep
    // settles in a pass or two; each pass that changes marks a new bit of
    // `used`, `kept` or `slot_read`.
    // Per instruction: some reachable instruction reads it (`mayStop`).
    const read = try arena.alloc(bool, n);
    @memset(read, false);
    for (tags, datas, reach) |tag, data, r| {
        if (!r) continue;
        var ops: Operands = .{};
        ops.collect(air, tag, data, opts.phase, opts.ip);
        for (ops.slice()) |o| if (o.toIndex()) |oi| {
            read[@backingInt(oi)] = true;
        };
    }
    var sweep: usize = 0;
    while (l.markUsed(air, reach, parent, read, opts)) : (sweep += 1) assert(sweep <= 3 * n + 1);
}

/// The words of a mask over `n_u` unknowns: `max(1, ceil(n_u / 64))`.
pub fn wordsOf(n_u: u32) u32 {
    assert(n_u <= unknowns_max);
    const mw = @max(1, std.math.divCeil(u32, n_u, 64) catch unreachable);
    assert(mw * 64 >= n_u);
    return mw;
}

/// The unknowns instruction `i`'s value may depend on.
pub fn mask(l: Liveness, i: u32) Mask {
    assert(i < l.used.len);
    return .{ .words = l.words[i * l.mw ..][0..l.mw] };
}

/// The unknowns operand `ref` may depend on; none for a constant.
pub fn maskOf(l: Liveness, ref: Inst.Ref) Mask {
    assert(ref != .none);
    const i = ref.toIndex() orelse return .{ .words = l.zero };
    return l.mask(@backingInt(i));
}

/// Whether an instruction runs for what it does, not for its value: control,
/// an assignment, a call that changes what a later evaluation sees (a §9.13
/// draw, a §4.5 operator `ops.zig` keeps, a §9.7.3
/// `$fatal`/`$error` `status.zig` latches `core`-side, whose input
/// `updateState`/`eval`/`q` read from `core` even where only a print reads
/// its value). A §9.4 print or the rest of §9.7's tasks run in the
/// device's display phase, so they do not run in `core` for their own sake;
/// nor does a §9.5 file call, which a recording device never performs (its
/// value is its type's zero, `calls.zig`'s `fileZero`).
pub fn effect(air: Air, tag: Inst.Tag, data: Inst.Data) bool {
    return switch (tag) {
        .block, .loop, .cond_br, .br, .repeat, .ret, .assign, .eassign, .path_prev, .path_acc => true,
        .call => {
            const callee = air.extraData(Air.Call, data.ty_pl.payload).data.callee;
            // §12.32 a user system function or task crosses to the VPI host (`systf.zig`).
            if (callee > std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type)) return true;
            const fn_tag: SysFn.Tag = @fromBackingInt(@intCast(callee));
            if (fn_tag == .transition or fn_tag == .slew or fn_tag == .@"idt$hold" or fn_tag == .idtmod or fn_tag == .last_crossing or fn_tag == .absdelay) return true;
            // §4.5.11/§4.5.12 a filter's input feeds its history (`ops/filter.zig`).
            switch (fn_tag) {
                .laplace_zd, .laplace_zp, .laplace_nd, .laplace_np, .zi_zd, .zi_zp, .zi_nd, .zi_np => return true,
                else => {}, // else: not a filter
            }
            // §5.10.3 an event records its input for `updateState` (`ops/events.zig`).
            if (fn_tag == .cross or fn_tag == .above or fn_tag == .timer) return true;
            if (fn_tag == .@"$fatal" or fn_tag == .@"$error") return true;
            return switch (SysFn.get(fn_tag).family) {
                .random => true,
                else => false, // else: a value, or a task of another phase
            };
        },
        else => false, // else: a value
    };
}

/// §9.13 the `alloc` slot a `.random` call's inout seed writes back to
/// (`args[0]` is a `.load` of that slot), or null for an omitted, constant,
/// or parameter seed.
pub fn randomSeedSlot(air: Air, data: Inst.Data) ?Inst.Index {
    const x = air.extraData(Air.Call, data.ty_pl.payload);
    if (x.data.callee > max_sysfn_tag or x.data.args_len == 0) return null;
    const fn_tag: SysFn.Tag = @fromBackingInt(@intCast(x.data.callee));
    if (SysFn.get(fn_tag).family != .random) return null;
    const arg0: Inst.Ref = @fromBackingInt(air.extra[x.end]);
    const ld = arg0.toIndex() orelse return null;
    const tags = air.instructions.items(.tag);
    if (tags[@backingInt(ld)] != .load) return null;
    const slot = air.instructions.items(.data)[@backingInt(ld)].un_op.toIndex() orelse return null;
    assert(tags[@backingInt(slot)] == .alloc);
    return slot;
}

/// What the body `l` describes reads of `contract.SimState`, a superset:
/// the `SimReads` fields each call that runs (an effect, or a value read)
/// spells, by its callee (`calls.zig`, `ops.zig`, `ops/*.zig`). A call this
/// table does not know, a user system function or a §9.17 kernel call,
/// reads all three.
pub fn simReads(l: Liveness, air: Air, ip: *const InternPool) contract.SimReads {
    var r: contract.SimReads = .{ .t = false, .dt = false, .iteration = false };
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    assert(l.used.len == tags.len);
    for (tags, datas, l.used) |tag, data, used| {
        if (tag != .call or !(used or effect(air, tag, data))) continue;
        const x = air.extraData(Air.Call, data.ty_pl.payload);
        if (x.data.callee > max_sysfn_tag) return .{};
        const fn_tag: SysFn.Tag = @fromBackingInt(@intCast(x.data.callee));
        switch (fn_tag) {
            .@"$abstime", .@"$realtime" => r.t = true,
            .@"op$static" => r.dt = true,
            .@"$simparam" => {
                const arg: Inst.Ref = @fromBackingInt(air.extra[x.end]);
                const name = if (x.data.args_len == 0) "" else if (arg.toInterned()) |c| switch (ip.indexToKey(c)) {
                    .str => |t| ip.stringToSlice(t),
                    else => "", // else: no name, so no field it names
                } else "";
                r.iteration = r.iteration or std.mem.eql(u8, name, "iteration");
                r.dt = r.dt or std.mem.eql(u8, name, "dt");
            },
            else => switch (SysFn.get(fn_tag).family) {
                // §4.5/§5.10.3 their state moves with the time and the step.
                .analog_op, .event => {
                    r.t = true;
                    r.dt = true;
                },
                .kernel => return .{},
                .math, .query, .convert, .display, .simctl, .file_out, .file_func, .string, .random => {},
            },
        }
    }
    return r;
}

// ---- private ----

/// Whether `ref` is an interned string literal naming a known `$simparam`.
fn isKnownSimparamRef(ip: *const InternPool, ref: Inst.Ref) bool {
    const i = ref.toInterned() orelse return false;
    return switch (ip.indexToKey(i)) {
        .str => |s| isKnownSimparamName(ip.stringToSlice(s)),
        else => false, // else: not a string literal
    };
}

/// One reverse pass of one fixpoint (every rule only sets bits): every
/// operand of a live instruction (a kept statement, a root, or a value some
/// live instruction reads) is used; a used `load` reads its slot; a
/// statement is kept by `kept`'s rules, and keeps every construct around it
/// (`parent`). Returns whether any mark was new.
fn markUsed(l: Liveness, air: Air, reach: []const bool, parent: []const u32, read: []const bool, opts: Options) bool {
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    var grew = false;
    var i = tags.len;
    while (i > 0) {
        i -= 1;
        if (!reach[i]) continue;
        const root = if (opts.roots) |r| r[i] else false;
        if (l.pruned and !l.kept[i] and l.keeps(air, tags[i], datas[i], root, read[i], opts, i)) {
            grew = true;
            var k: u32 = @intCast(i);
            // Each construct sits in one parent, so the chain is the nesting depth.
            while (k != no_parent and !l.kept[k]) : (k = parent[k]) l.kept[k] = true;
            assert(l.kept[i]);
        }
        if (!l.used[i] and !root and !l.kept[i]) continue;
        if (opts.leaf) |lf| if (lf[i]) continue;
        if (tags[i] == .load and l.used[i]) if (datas[i].un_op.toIndex()) |s| {
            if (tags[@backingInt(s)] == .alloc and !l.slot_read[@backingInt(s)]) {
                l.slot_read[@backingInt(s)] = true;
                grew = true;
            }
        };
        var ops: Operands = .{};
        ops.collect(air, tags[i], datas[i], opts.phase, opts.ip);
        const status = opts.status_reads != null and isStatus(air, tags[i], datas[i]);
        for (ops.slice()) |r| if (r.toIndex()) |o| {
            if (status and !opts.status_reads.?[@backingInt(o)]) continue;
            if (!l.used[@backingInt(o)]) grew = true;
            l.used[@backingInt(o)] = true;
        };
    }
    return grew;
}

/// Whether statement `i` (`tag`, `data`) is kept for its own sake, given
/// the marks so far (`kept`'s rules; a construct is kept through `parent`).
/// In `setup` a root value is kept (its store follows it), and nothing
/// runs for its effect: no call, no latch, no return.
fn keeps(l: Liveness, air: Air, tag: Inst.Tag, data: Inst.Data, root: bool, read: bool, opts: Options, i: usize) bool {
    assert(l.pruned);
    const setup = opts.phase == .setup;
    const ctl = if (opts.ctl) |c| c[i] else true;
    return switch (tag) {
        .assign => l.slot_read[@backingInt(data.bin_op.lhs.toIndex().?)],
        // §3.2.2 an element write is kept while its array is read.
        .eassign => l.slot_read[@backingInt(air.extraData(Air.ElemAssign, data.pl_op.payload).data.base)],
        .br => ctl and l.kept[@backingInt(data.br.block_inst)],
        .repeat => ctl and l.kept[@backingInt(data.repeat.loop_inst)],
        .ret => !setup,
        // A path latch stages its operand for the commit in `core` only;
        // elsewhere it is the latched value, written when read.
        .path_prev, .path_acc => opts.phase == .core or (!setup and l.used[i]),
        .block => data.ty_pl.ty != .none and l.used[i],
        .call => root or (!setup and (effect(air, tag, data) or (opts.phase == .display and isFileCall(air, data)))),
        .alloc => false,
        else => (setup and root) or (stops(opts.phase) and read and mayStop(tag) and !(if (opts.safe) |s| s[i] else false)), // else: a value (written when used), or a construct kept through what it holds
    };
}

/// Whether a body performs `mayStop`'s checks itself: `core`, and the
/// display body, which prints as it runs. `say` and the noise bodies run
/// at a point `eval` already evaluated (`contract.SaySite`: once per
/// accepted point, or after a Newton iteration; the PSDs at the operating
/// point), so the same check at the same x has already stopped there.
fn stops(phase: Phase) bool {
    return switch (phase) {
        .core, .display => true,
        .say, .noise, .setup => false,
    };
}

/// Whether value `tag` may stop the process: §4.2.4 a zero modulus, §4.3.2
/// a domain error (`std_kernels.math` `zModZero`, `zDomain`). Its reader
/// may be unwritten, but the evaluation that assigns it still stops.
pub fn mayStop(tag: Inst.Tag) bool {
    return switch (tag) {
        .imod, .fmod, .sqrt, .ln, .ln1p, .log10, .pow, .asin, .acos, .acosh, .atanh => true,
        else => false, // else: no check that stops
    };
}

/// §9.5 a file call, which the display body performs (`files.zig`).
fn isFileCall(air: Air, data: Inst.Data) bool {
    const callee = air.extraData(Air.Call, data.ty_pl.payload).data.callee;
    if (callee > max_sysfn_tag) return false;
    return switch (SysFn.get(@fromBackingInt(@intCast(callee))).family) {
        .file_out, .file_func => true,
        else => false, // else: no file call
    };
}

/// Whether a slot of type `ty` is a scalar real or integer, the only slots
/// a phase prunes. Without a pool only the two named types count.
fn isScalar(ip: ?*const InternPool, ty: InternPool.Index) bool {
    if (ty == InternPool.Index.real_type or ty == InternPool.Index.integer_type) return true;
    const pool = ip orelse return false;
    return switch (pool.indexToKey(ty)) {
        .int_type => true,
        else => false, // else: a string or an array
    };
}

/// No enclosing construct: a statement of the main body.
const no_parent: u32 = std.math.maxInt(u32);

/// Whether instruction (`tag`, `data`) is a §9.7.3 `$fatal`/`$error` call.
fn isStatus(air: Air, tag: Inst.Tag, data: Inst.Data) bool {
    if (tag != .call) return false;
    const callee = air.extraData(Air.Call, data.ty_pl.payload).data.callee;
    return callee == @backingInt(SysFn.Tag.@"$fatal") or callee == @backingInt(SysFn.Tag.@"$error");
}

/// Marks every instruction of `body` and of the bodies nested in it, and
/// each one's enclosing construct (`up`). Each instruction sits in one body,
/// so the walk is bounded by `air`.
fn markReach(air: Air, body: []const Inst.Index, reach: []bool, parent: []u32, up: u32) void {
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (body) |inst| {
        const i = @backingInt(inst);
        assert(!reach[i]);
        reach[i] = true;
        parent[i] = up;
        const self: u32 = @intCast(i);
        switch (tags[i]) {
            .block, .loop => {
                const x = air.extraData(Air.Block, datas[i].ty_pl.payload);
                markReach(air, air.body(x.end, x.data.body_len), reach, parent, self);
            },
            .cond_br => {
                const x = air.extraData(Air.CondBr, datas[i].pl_op.payload);
                markReach(air, air.body(x.end, x.data.then_body_len), reach, parent, self);
                markReach(air, air.body(x.end + x.data.then_body_len, x.data.else_body_len), reach, parent, self);
            },
            else => {}, // else: no nested body
        }
    }
}

/// One pass over every instruction in index order; returns whether any
/// mask grew. Probes read unknowns below `n_u`.
fn propagate(l: Liveness, air: Air, n_u: u32) bool {
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    var grew = false;
    for (tags, datas, 0..) |tag, data, i| {
        const acc = l.acc;
        @memset(acc, 0);
        switch (tag) {
            .probe => {
                const u = data.ty_index.index;
                assert(u < n_u);
                acc[u / 64] = @as(u64, 1) << @intCast(u % 64);
            },
            .load => l.orIn(acc, data.un_op),
            .eload => l.orIn(acc, .fromIndex(air.extraData(Air.Elem, data.pl_op.payload).data.base)),
            .eassign => {
                const x = air.extraData(Air.ElemAssign, data.pl_op.payload).data;
                grew = l.orInto(@backingInt(x.base), l.maskOf(x.value)) or grew;
                continue;
            },
            .assign => {
                grew = l.orInto(@backingInt(data.bin_op.lhs.toIndex().?), l.maskOf(data.bin_op.rhs)) or grew;
                continue;
            },
            .br => {
                if (data.br.operand != .none) grew = l.orInto(@backingInt(data.br.block_inst), l.maskOf(data.br.operand)) or grew;
                continue;
            },
            .store => {
                const bin = air.extraData(Air.Bin, data.pl_op.payload).data;
                l.orIn(acc, data.pl_op.operand);
                l.orIn(acc, bin.rhs);
            },
            .select => {
                const bin = air.extraData(Air.Bin, data.pl_op.payload).data;
                l.orIn(acc, bin.lhs);
                l.orIn(acc, bin.rhs);
            },
            .fload => l.orIn(acc, data.bin_op.lhs),
            // A real's lanes are its operands'; an integer, a derivative stop
            // and a latch carry none.
            .fadd, .fsub, .fmul, .fdiv, .fmod, .pow, .hypot, .fmin, .fmax, .atan2 => {
                l.orIn(acc, data.bin_op.lhs);
                l.orIn(acc, data.bin_op.rhs);
            },
            .fneg, .sqrt, .exp, .expm1, .ln, .ln1p, .log10, .floor, .ceil, .fabs, .sin, .cos, .tan, .asin, .acos, .atan, .sinh, .cosh, .tanh, .asinh, .acosh, .atanh, .opt_barrier => l.orIn(acc, data.un_op),
            .call => {
                const x = air.extraData(Air.Call, data.ty_pl.payload);
                for (air.extra[x.end..][0..x.data.args_len]) |w| {
                    const r: Inst.Ref = @fromBackingInt(w);
                    if (r != .none) l.orIn(acc, r);
                }
            },
            // Blocks and slots gather from their `br`s and `assign`s above.
            .block, .alloc => continue,
            // Integers, comparisons, casts to integer, `dstop`, the §5.6.1.2
            // latches, `arg`, `anew` and the control tags carry no lanes.
            else => {}, // else: every tag above the lanes come from
        }
        grew = l.orInto(@intCast(i), .{ .words = acc }) or grew;
    }
    return grew;
}

/// Every slot of each array to the join of the array's masks; returns
/// whether any mask grew.
fn joinArrays(l: Liveness, arrays: []const Air.Device.Array) bool {
    var grew = false;
    for (arrays) |a| {
        assert(a.count > 1);
        const n = Air.arraySlots(a.count);
        const slots = l.words[@backingInt(a.slot) * l.mw ..][0 .. n * l.mw];
        const m = l.acc;
        @memset(m, 0);
        for (0..n) |k| for (m, slots[k * l.mw ..][0..l.mw]) |*x, y| {
            x.* |= y;
        };
        for (0..n) |k| {
            const s = slots[k * l.mw ..][0..l.mw];
            grew = grew or !std.mem.eql(u64, s, m);
            @memcpy(s, m);
        }
        assert(std.mem.eql(u64, slots[0..l.mw], m));
        assert(std.mem.eql(u64, slots[(n - 1) * l.mw ..][0..l.mw], m));
    }
    return grew;
}

/// Ors operand `ref`'s mask into `acc`, `mw` words.
fn orIn(l: Liveness, acc: []u64, ref: Inst.Ref) void {
    assert(acc.len == l.mw);
    for (acc, l.maskOf(ref).words) |*x, y| x.* |= y;
}

/// Ors `m` into instruction `i`'s mask; returns whether it grew.
fn orInto(l: Liveness, i: u32, m: Mask) bool {
    assert(m.words.len == l.mw);
    const row = l.words[i * l.mw ..][0..l.mw];
    var grew = false;
    for (row, m.words) |*x, y| {
        grew = grew or y & ~x.* != 0;
        x.* |= y;
    }
    return grew;
}

test "Liveness: a slot joins every value assigned to it; a constant has no lanes" {
    // %0 = probe 0, %1 = probe 1, %2 = alloc, assign(%2, %0), assign(%2, %1),
    // %5 = load(%2), %6 = fmul(%5, 2.0), ret: the load carries both lanes.
    const gpa = std.testing.allocator;
    var b = try Air.Builder.init(gpa);
    defer b.deinit(gpa);
    const p0 = try b.addInst(gpa, .{ .tag = .probe, .data = .{ .ty_index = .{ .ty = .real_type, .index = 0 } } });
    const p1 = try b.addInst(gpa, .{ .tag = .probe, .data = .{ .ty_index = .{ .ty = .real_type, .index = 1 } } });
    const s = try b.addInst(gpa, .{ .tag = .alloc, .data = .{ .ty = .real_type } });
    const a0 = try b.addBinOp(gpa, .assign, .fromIndex(s), .fromIndex(p0));
    const a1 = try b.addBinOp(gpa, .assign, .fromIndex(s), .fromIndex(p1));
    const ld = try b.addUnOp(gpa, .load, .fromIndex(s));
    const mul = try b.addBinOp(gpa, .fmul, .fromIndex(ld), .fromIntern(InternPool.Index.two_real));
    const ret = try b.addUnOp(gpa, .ret, .fromIndex(mul));
    var air = try b.finish(gpa, &.{ p0, p1, s, a0, a1, ld, mul, ret });
    defer air.deinit(gpa);
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    const l = try init(arena.allocator(), air, 2, .{});
    try std.testing.expectEqualSlices(u64, &.{0b11}, l.mask(@backingInt(ld)).words);
    try std.testing.expectEqualSlices(u64, &.{0b11}, l.mask(@backingInt(mul)).words);
    try std.testing.expect(l.assigned[@backingInt(s)]);
    try std.testing.expect(l.used[@backingInt(mul)]);
    try std.testing.expect(!l.used[@backingInt(ret)]);
    try std.testing.expect(l.maskOf(.fromIntern(InternPool.Index.two_real)).isZero());
}

test "Liveness: past 64 unknowns a mask is one column of mw words, bits 64 and up kept" {
    // %0 = probe 1, %1 = probe 129, %2 = fadd(%0, %1), ret: three words,
    // and the literal is one hex number, the top word unpadded.
    const gpa = std.testing.allocator;
    var b = try Air.Builder.init(gpa);
    defer b.deinit(gpa);
    const p0 = try b.addInst(gpa, .{ .tag = .probe, .data = .{ .ty_index = .{ .ty = .real_type, .index = 1 } } });
    const p1 = try b.addInst(gpa, .{ .tag = .probe, .data = .{ .ty_index = .{ .ty = .real_type, .index = 129 } } });
    const add = try b.addBinOp(gpa, .fadd, .fromIndex(p0), .fromIndex(p1));
    const ret = try b.addUnOp(gpa, .ret, .fromIndex(add));
    var air = try b.finish(gpa, &.{ p0, p1, add, ret });
    defer air.deinit(gpa);
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    const l = try init(arena.allocator(), air, 130, .{});
    try std.testing.expectEqual(@as(u32, 3), l.mw);
    try std.testing.expectEqualSlices(u64, &.{ 0b10, 0, 0b10 }, l.mask(@backingInt(add)).words);
    var buf: [64]u8 = undefined;
    try std.testing.expectEqualStrings("2" ++ "0000000000000000" ++ "0000000000000002", try std.fmt.bufPrint(&buf, "{f}", .{l.mask(@backingInt(add))}));
    try std.testing.expectEqualStrings("2", try std.fmt.bufPrint(&buf, "{f}", .{l.mask(@backingInt(p0))}));
    try std.testing.expectEqual(@as(u32, 1), wordsOf(0));
    try std.testing.expectEqual(@as(u32, 1), wordsOf(64));
    try std.testing.expectEqual(@as(u32, 2), wordsOf(65));
    try std.testing.expectEqual(@as(u32, 1024), wordsOf(unknowns_max));
}
