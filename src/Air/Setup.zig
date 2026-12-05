//! The setup tier: an `Air` and its callees' facts in; which values are the
//! same at every Newton iterate and time point of one card (solve
//! invariance), where setup may compute them, the first value of a
//! `vera_timepoint` statement that moves between the iterations of one
//! timepoint (E0531), and which held slots no evaluation can observe, out.
//!
//! One optimistic fixpoint over the nesting: every value starts fixed and
//! only falls. A §4.4 probe varies; a parameter or constant does not; a call
//! varies unless the caller's facts allow it over fixed arguments; a pure
//! value varies with an operand; a `load` with any `assign` to its slot that
//! writes a varying value or runs under varying control; a `block` with a
//! varying `br` operand or a `br` taken under varying control. Control
//! varies inside an arm of a varying condition, after a block some varying
//! decision may leave early, and inside a `loop` some varying decision
//! repeats or leaves (its iteration count moves). Per solve, a value under
//! varying control is fixed only outside every loop and when it cannot fault
//! (setup computes it unconditionally); per timepoint the data alone decides,
//! since every branch inside the statement is checked itself.
//!
//! A held slot (§3.2: it starts each evaluation with the last one's value)
//! is unobservable when no read can run before a write in one evaluation
//! and every write runs under card-fixed control: a card then writes it
//! before every read, or never, so it always holds its initializer.
//! Cites: VAMS-2023 §2.9, §3.2, §4.4, §5.6.1.2, §5.10.2, §9.15.
//!
//! Contents:
//! - `pub const Mode = enum { solve, timepoint }`
//! - `pub const Result = struct` (`invariant`, `placeable`, `deinit`)
//! - `pub fn invariance(gpa: Allocator, air: Air, ip: *const InternPool, calls: []const Air.CallFacts) Allocator.Error!Result`
//! - `pub fn dataInvariance(gpa: Allocator, air: Air, ip: *const InternPool, calls: []const Air.CallFacts) Allocator.Error!Result`
//! - `pub fn timepoint(gpa: Allocator, air: Air, ip: *const InternPool, calls: []const Air.CallFacts, region: Air.Inst.Index) Allocator.Error!?Air.Inst.Index`
//! - `pub fn pruneHeld(gpa: Allocator, air: Air, ip: *const InternPool, calls: []const Air.CallFacts, held: []const Air.Inst.Index) Allocator.Error![]bool`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const InternPool = @import("intern_pool");
const Air = @import("../Air.zig");
const Inst = Air.Inst;

/// What "fixed" means: across the solves of one card, or across the Newton
/// iterations of one timepoint.
pub const Mode = enum { solve, timepoint };

/// Per instruction, one bit each; the caller frees with `deinit`.
pub const Result = struct {
    /// A value that is the same at every solve of one card.
    invariant: std.DynamicBitSetUnmanaged,
    /// Its control is the card's alone and no varying loop ran before it:
    /// setup may compute it where it stands.
    placeable: std.DynamicBitSetUnmanaged,

    pub fn deinit(r: *Result, gpa: Allocator) void {
        r.invariant.deinit(gpa);
        r.placeable.deinit(gpa);
        r.* = undefined;
    }
};

/// A `block` or `loop` around the walk: whether a decision the entry did not
/// already have varying reached its exit (`varied`), left it early
/// (`escaped`), or carried a varying value out (`data`).
const Frame = struct { inst: Inst.Index, entry: bool, varied: bool = false, escaped: bool = false, data: bool = false };

/// The program order `number` gives, and per slot the writes in it: an
/// `assign` to the slot, or an `eassign` to the array it is an element of
/// (`writers[off[s]..off[s + 1]]`), so a `load` scans only its own slot's.
const Order = struct { pos: []const u32, loop_of: []const u32, off: []const u32, writers: []const u32 };

/// One fixpoint's tables; every slice per instruction, in `arena`.
const Scan = struct {
    arena: Allocator,
    air: Air,
    ip: *const InternPool,
    calls: []const Air.CallFacts,
    mode: Mode,
    tags: []const Inst.Tag,
    datas: []const Inst.Data,
    /// The value varies; for an `alloc`, some write to its slot does; for a
    /// `loop`, its iteration count does.
    vary: []bool,
    /// Control varied at the instruction, in the last round.
    ctl: []bool,
    placeable: []bool,
    frames: std.ArrayList(Frame) = .empty,
    loops: u32 = 0,
    /// A varying loop ran before the walk's point.
    past: bool = false,
    /// `.timepoint` only: the walk order, each instruction's loop, and every
    /// `assign`, so a `load` sees only the writes that reach it (`reaches`).
    order: ?Order = null,
    changed: bool = false,

    fn init(arena: Allocator, air: Air, ip: *const InternPool, calls: []const Air.CallFacts, mode: Mode) Allocator.Error!Scan {
        const n = air.instructions.len;
        const s: Scan = .{
            .arena = arena,
            .air = air,
            .ip = ip,
            .calls = calls,
            .mode = mode,
            .tags = air.instructions.items(.tag),
            .datas = air.instructions.items(.data),
            .vary = try arena.alloc(bool, n),
            .ctl = try arena.alloc(bool, n),
            .placeable = try arena.alloc(bool, n),
        };
        @memset(s.vary, false);
        @memset(s.ctl, false);
        @memset(s.placeable, false);
        return s;
    }

    /// Rounds until no flag rises: each round but the last raises one.
    fn solve(s: *Scan) Allocator.Error!void {
        var rounds: usize = 0;
        while (true) : (rounds += 1) {
            assert(rounds <= s.vary.len + 1);
            s.changed = false;
            s.past = false;
            try s.walk(s.air.mainBody(), false, 0);
            assert(s.frames.items.len == 0);
            if (!s.changed) break;
        }
    }

    fn walk(s: *Scan, insts: []const Inst.Index, ctl_in: bool, depth: u32) Allocator.Error!void {
        assert(depth <= Air.nesting_max);
        var ctl = ctl_in;
        for (insts) |inst| {
            const i = @backingInt(inst);
            const data = s.datas[i];
            s.ctl[i] = ctl;
            s.placeable[i] = !ctl and !s.past;
            switch (s.tags[i]) {
                .block => {
                    const x = s.air.extraData(Air.Block, data.ty_pl.payload);
                    try s.frames.append(s.arena, .{ .inst = inst, .entry = ctl });
                    try s.walk(s.air.body(x.end, x.data.body_len), ctl, depth + 1);
                    const f = s.frames.pop().?;
                    if (f.varied or f.data or s.underControl(.block, ctl)) s.raise(i);
                    ctl = ctl or f.escaped;
                },
                .loop => {
                    const x = s.air.extraData(Air.Block, data.ty_pl.payload);
                    try s.frames.append(s.arena, .{ .inst = inst, .entry = ctl });
                    s.loops += 1;
                    try s.walk(s.air.body(x.end, x.data.body_len), ctl or s.vary[i], depth + 1);
                    s.loops -= 1;
                    const f = s.frames.pop().?;
                    if (f.varied or f.escaped) s.raise(i);
                    if (s.vary[i]) s.past = true;
                    return;
                },
                .cond_br => {
                    const x = s.air.extraData(Air.CondBr, data.pl_op.payload);
                    const c = ctl or s.varies(data.pl_op.operand);
                    try s.walk(s.air.body(x.end, x.data.then_body_len), c, depth + 1);
                    try s.walk(s.air.body(x.end + x.data.then_body_len, x.data.else_body_len), c, depth + 1);
                    return;
                },
                .br => return s.exit(data.br.block_inst, ctl, data.br.operand),
                .repeat => return s.exit(data.repeat.loop_inst, ctl, .none),
                .ret => {
                    for (s.frames.items) |*f| f.escaped = f.escaped or (ctl and !f.entry);
                    return;
                },
                .alloc => {},
                .assign => if (ctl or s.varies(data.bin_op.rhs)) {
                    s.raise(@backingInt(data.bin_op.lhs.toIndex().?));
                    // The write itself, for `reaches` (`.timepoint`).
                    if (s.order != null) s.raise(i);
                },
                // §3.2.2 an element write may write any element: each varies
                // with the index, the value or the control.
                .eassign => {
                    const x = s.air.extraData(Air.ElemAssign, data.pl_op.payload).data;
                    if (ctl or s.varies(data.pl_op.operand) or s.varies(x.value)) {
                        for (0..Air.arraySlots(x.count)) |e| s.raise(@backingInt(x.base) + @as(u32, @intCast(e)));
                        if (s.order != null) s.raise(i);
                    }
                },
                else => |tag| if (s.rule(tag, data, i) or s.underControl(tag, ctl)) s.raise(i), // else: the value tags
            }
        }
        unreachable; // a well-formed body ends in a noreturn tag
    }

    /// Records an exit to `target` under `ctl`: the frames it leaves early,
    /// and the target's own decision and carried value.
    fn exit(s: *Scan, target: Inst.Index, ctl: bool, operand: Inst.Ref) void {
        var k = s.frames.items.len;
        while (k > 0) {
            k -= 1;
            const f = &s.frames.items[k];
            const new = ctl and !f.entry;
            if (f.inst != target) {
                f.escaped = f.escaped or new;
                continue;
            }
            f.varied = f.varied or new;
            if (operand != .none and s.varies(operand)) f.data = true;
            return;
        }
        unreachable; // Verify: a `br` or `repeat` names an enclosing frame
    }

    /// Whether a value computed under varying control `ctl` varies per
    /// solve: inside a loop its sequence does; outside, a value setup cannot
    /// compute unconditionally (it may fault, or reads state) does.
    fn underControl(s: *const Scan, tag: Inst.Tag, ctl: bool) bool {
        if (!ctl or s.mode == .timepoint) return false;
        return s.loops > 0 or !speculable(tag);
    }

    /// The data rule: whether value `tag` varies with its inputs.
    fn rule(s: *const Scan, tag: Inst.Tag, data: Inst.Data, i: u32) bool {
        return switch (tag) {
            .arg, .anew => false,
            .probe => true,
            .load => if (s.order) |o| s.reaches(o, i, data.un_op) else s.vary[@backingInt(data.un_op.toIndex().?)],
            .eload => blk: {
                const x = s.air.extraData(Air.Elem, data.pl_op.payload).data;
                if (s.varies(data.pl_op.operand)) break :blk true;
                for (0..Air.arraySlots(x.count)) |e| {
                    const slot: Inst.Ref = .fromIndex(@fromBackingInt(@backingInt(x.base) + @as(u32, @intCast(e))));
                    if (if (s.order) |o| s.reaches(o, i, slot) else s.varies(slot)) break :blk true;
                }
                break :blk false;
            },
            // §5.6.1.2: the latches move with every accepted solve.
            .path_prev, .path_acc => s.mode == .solve or s.varies(data.un_op),
            .call => blk: {
                const x = s.air.extraData(Air.Call, data.ty_pl.payload);
                const facts: Air.CallFacts = if (x.data.callee < s.calls.len) s.calls[x.data.callee] else .{};
                const fixed = facts.invariant or (s.mode == .timepoint and (facts.timepoint or s.strArg(x.end, x.data.args_len, facts.timepoint_arg)));
                if (!fixed) break :blk true;
                for (s.air.extra[x.end..][0..x.data.args_len]) |a| if (s.varies(@fromBackingInt(a))) break :blk true;
                break :blk false;
            },
            .select, .store => blk: {
                const bin = s.air.extraData(Air.Bin, data.pl_op.payload).data;
                break :blk s.varies(data.pl_op.operand) or s.varies(bin.lhs) or s.varies(bin.rhs);
            },
            else => switch (Air.tag_info.getPtrConst(tag).class) { // else: the rest by class
                .un_op => s.varies(data.un_op),
                .bin_op => s.varies(data.bin_op.lhs) or s.varies(data.bin_op.rhs),
                .pl_op, .ty_pl, .ty, .ty_index, .br, .repeat => true,
            },
        };
    }

    /// Whether a call's first argument (its arguments at `extra[at..]`) is
    /// the interned string `want` (never for an empty `want`).
    fn strArg(s: *const Scan, at: u32, len: u32, want: []const u8) bool {
        if (want.len == 0 or len == 0) return false;
        const r: Inst.Ref = @fromBackingInt(s.air.extra[at]);
        const index = r.toInterned() orelse return false;
        return switch (s.ip.indexToKey(index)) {
            .str => |t| std.mem.eql(u8, s.ip.stringToSlice(t), want),
            else => false, // else: a number has no name
        };
    }

    /// `.timepoint`: whether a varying write to `slot` reaches load `i`. Each
    /// Newton iteration of a timepoint starts from the accepted state, so a
    /// write after the load in program order reaches it only through a loop
    /// around both (the old IR's SSA: a read is its reaching definitions).
    fn reaches(s: *const Scan, o: Order, i: u32, slot: Inst.Ref) bool {
        const sl = @backingInt(slot.toIndex().?);
        if (o.pos[i] == none_pos) return s.vary[sl];
        for (o.writers[o.off[sl]..o.off[sl + 1]]) |a| {
            if (!s.vary[a]) continue;
            if (o.pos[a] < o.pos[i] or sharesLoop(o.loop_of, i, a)) return true;
        }
        return false;
    }

    fn varies(s: *const Scan, ref: Inst.Ref) bool {
        const i = ref.toIndex() orelse return false;
        return s.vary[@backingInt(i)];
    }

    fn raise(s: *Scan, i: u32) void {
        if (s.vary[i]) return;
        s.vary[i] = true;
        s.changed = true;
    }
};

/// Returns the solve-invariant values and the placeable instructions.
/// Scratch lives in an arena on `gpa`; the bit sets are the caller's.
/// Asserts that `air` is well formed.
pub fn invariance(gpa: Allocator, air: Air, ip: *const InternPool, calls: []const Air.CallFacts) Allocator.Error!Result {
    return scanned(gpa, air, ip, calls, .solve);
}

/// `invariance` by the data alone, a `load` by its reaching definitions in
/// program order (`.timepoint`'s reading, the old IR's SSA): whether a
/// value depends on the solution where it is computed, as the old driver's
/// `xDep` asks of a `$limit` seed. A slot written with a varying value only
/// later in the evaluation (bsim3.va's scratch `t0`) does not move a read
/// before that write. `placeable` is `.timepoint`'s and means nothing here.
pub fn dataInvariance(gpa: Allocator, air: Air, ip: *const InternPool, calls: []const Air.CallFacts) Allocator.Error!Result {
    return scanned(gpa, air, ip, calls, .timepoint);
}

fn scanned(gpa: Allocator, air: Air, ip: *const InternPool, calls: []const Air.CallFacts, mode: Mode) Allocator.Error!Result {
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    var s = try Scan.init(arena.allocator(), air, ip, calls, mode);
    if (mode == .timepoint) s.order = try orderOf(arena.allocator(), air);
    try s.solve();
    const n = air.instructions.len;
    var r: Result = .{ .invariant = try .initEmpty(gpa, n), .placeable = undefined };
    errdefer r.invariant.deinit(gpa);
    r.placeable = try .initEmpty(gpa, n);
    for (0..n) |i| {
        const tag = s.tags[i];
        const value = tag != .alloc and tag != .assign and air.typeOfIndex(ip, @fromBackingInt(@intCast(i))) != .none;
        if (value and !s.vary[i]) r.invariant.set(i);
        if (s.placeable[i]) r.placeable.set(i);
    }
    if (n != 0) assert(r.invariant.count() <= n);
    return r;
}

/// E0531: returns the first condition inside `region` (a `block`, the
/// `vera_timepoint` statement) that moves between the Newton iterations of
/// one timepoint, else the first such value computed inside it (a `load`
/// only reads it: `w = y * 2.0` names the product, as the old driver did),
/// else the first varying read, else null.
/// Asserts that `region` is a `block`.
pub fn timepoint(gpa: Allocator, air: Air, ip: *const InternPool, calls: []const Air.CallFacts, region: Inst.Index) Allocator.Error!?Inst.Index {
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    var s = try Scan.init(arena.allocator(), air, ip, calls, .timepoint);
    s.order = try orderOf(arena.allocator(), air);
    try s.solve();
    assert(s.tags[@backingInt(region)] == .block);
    const x = air.extraData(Air.Block, s.datas[@backingInt(region)].ty_pl.payload);
    const insts = air.body(x.end, x.data.body_len);
    if (firstIn(&s, insts, .cond, 0)) |c| return c;
    if (firstIn(&s, insts, .computed, 0)) |c| return c;
    return firstIn(&s, insts, .any, 0);
}

/// Returns, per `held` slot (an `alloc` whose slot starts each evaluation
/// with the previous one's final value), whether an evaluation can observe
/// that value: a read that may run before a write in one evaluation, or a
/// write under control the card does not fix. The mask is the caller's
/// (`gpa`). Asserts that each `held` row is an `alloc`.
pub fn pruneHeld(gpa: Allocator, air: Air, ip: *const InternPool, calls: []const Air.CallFacts, held: []const Inst.Index) Allocator.Error![]bool {
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    var s = try Scan.init(arena, air, ip, calls, .solve);
    try s.solve();
    const n = air.instructions.len;
    // Walk order and the enclosing loop of each instruction.
    const pos = try arena.alloc(u32, n);
    const loop_of = try arena.alloc(u32, n);
    @memset(pos, std.math.maxInt(u32));
    var next: u32 = 0;
    try number(air, air.mainBody(), std.math.maxInt(u32), pos, loop_of, &next, 0);
    // Per slot its writes and reads, one pass each (a scan of every
    // instruction per write was quadratic in the body).
    var writes: std.ArrayList([2]u32) = .empty;
    try slotPairs(arena, air, pos, .write, &writes);
    var reads: std.ArrayList([2]u32) = .empty;
    try slotPairs(arena, air, pos, .read, &reads);
    const w = try byKey(arena, n, writes.items);
    const r = try byKey(arena, n, reads.items);
    const keep = try gpa.alloc(bool, held.len);
    for (held, keep) |h, *k| {
        assert(s.tags[@backingInt(h)] == .alloc);
        const sl = @backingInt(h);
        k.* = false;
        for (w.vals[w.off[sl]..w.off[sl + 1]]) |a| {
            // An element write keeps every element it does not name: the
            // previous evaluation's values survive it (the `select` chain
            // it replaced read each element first).
            if (s.ctl[a] or s.tags[a] == .eassign) k.* = true;
            for (r.vals[r.off[sl]..r.off[sl + 1]]) |l| {
                if (pos[l] < pos[a] or sharesLoop(loop_of, l, a)) k.* = true;
            }
        }
    }
    return keep;
}

// ---- private ----

/// `number`'s unnumbered mark: an instruction no body of the main walk holds.
const none_pos = std.math.maxInt(u32);

/// The walk order of `air`'s main body and its `assign`s, in `arena`.
fn orderOf(arena: Allocator, air: Air) Allocator.Error!Order {
    const n = air.instructions.len;
    const pos = try arena.alloc(u32, n);
    const loop_of = try arena.alloc(u32, n);
    @memset(pos, none_pos);
    var next: u32 = 0;
    try number(air, air.mainBody(), none_pos, pos, loop_of, &next, 0);
    var pairs: std.ArrayList([2]u32) = .empty;
    try slotPairs(arena, air, pos, .write, &pairs);
    const csr = try byKey(arena, n, pairs.items);
    return .{ .pos = pos, .loop_of = loop_of, .off = csr.off, .writers = csr.vals };
}

/// `(slot, instruction)` for every numbered write (`.write`: `assign`, and
/// `eassign` once per element) or read (`.read`: `load`, `eload`) of a slot.
fn slotPairs(arena: Allocator, air: Air, pos: []const u32, what: enum { write, read }, out: *std.ArrayList([2]u32)) Allocator.Error!void {
    for (air.instructions.items(.tag), air.instructions.items(.data), pos, 0..) |t, d, p, ii| {
        if (p == none_pos) continue;
        const i: u32 = @intCast(ii);
        switch (t) {
            .assign => if (what == .write) try out.append(arena, .{ @backingInt(d.bin_op.lhs.toIndex().?), i }),
            .load => if (what == .read) try out.append(arena, .{ @backingInt(d.un_op.toIndex().?), i }),
            .eassign => if (what == .write) {
                const x = air.extraData(Air.ElemAssign, d.pl_op.payload).data;
                for (0..Air.arraySlots(x.count)) |e| try out.append(arena, .{ @backingInt(x.base) + @as(u32, @intCast(e)), i });
            },
            .eload => if (what == .read) {
                const x = air.extraData(Air.Elem, d.pl_op.payload).data;
                for (0..Air.arraySlots(x.count)) |e| try out.append(arena, .{ @backingInt(x.base) + @as(u32, @intCast(e)), i });
            },
            else => {}, // else: no other tag reads or writes a slot
        }
    }
}

/// `pairs` grouped by key (a counting sort): `vals[off[k]..off[k + 1]]`.
fn byKey(arena: Allocator, n: usize, pairs: []const [2]u32) Allocator.Error!struct { off: []u32, vals: []u32 } {
    const off = try arena.alloc(u32, n + 1);
    @memset(off, 0);
    for (pairs) |p| off[p[0] + 1] += 1;
    for (0..n) |k| off[k + 1] += off[k];
    const vals = try arena.alloc(u32, pairs.len);
    const fill = try arena.dupe(u32, off[0..n]);
    for (pairs) |p| {
        vals[fill[p[0]]] = p[1];
        fill[p[0]] += 1;
    }
    assert(off[n] == pairs.len);
    return .{ .off = off, .vals = vals };
}

/// The first varying condition (`conds`) or value inside `insts`, in walk order.
/// What `firstIn` looks for: a varying condition, a varying value other than
/// a `load`, or any varying value.
const Pass = enum { cond, computed, any };

fn firstIn(s: *const Scan, insts: []const Inst.Index, pass: Pass, depth: u32) ?Inst.Index {
    assert(depth <= Air.nesting_max);
    for (insts) |inst| {
        const i = @backingInt(inst);
        const data = s.datas[i];
        switch (s.tags[i]) {
            .block, .loop => {
                const x = s.air.extraData(Air.Block, data.ty_pl.payload);
                if (firstIn(s, s.air.body(x.end, x.data.body_len), pass, depth + 1)) |f| return f;
            },
            .cond_br => {
                if (pass == .cond and s.varies(data.pl_op.operand)) return data.pl_op.operand.toIndex().?;
                const x = s.air.extraData(Air.CondBr, data.pl_op.payload);
                if (firstIn(s, s.air.body(x.end, x.data.then_body_len + x.data.else_body_len), pass, depth + 1)) |f| return f;
            },
            .alloc, .assign, .eassign, .br, .repeat, .ret => {},
            .load, .eload => if (pass == .any and s.vary[i]) return inst,
            else => if (pass != .cond and s.vary[i]) return inst, // else: the value tags
        }
    }
    return null;
}

fn number(air: Air, insts: []const Inst.Index, loop: u32, pos: []u32, loop_of: []u32, next: *u32, depth: u32) Allocator.Error!void {
    assert(depth <= Air.nesting_max);
    for (insts) |inst| {
        const i = @backingInt(inst);
        pos[i] = next.*;
        next.* += 1;
        loop_of[i] = loop;
        const data = air.instructions.items(.data)[i];
        switch (air.instructions.items(.tag)[i]) {
            .block, .loop => |t| {
                const x = air.extraData(Air.Block, data.ty_pl.payload);
                try number(air, air.body(x.end, x.data.body_len), if (t == .loop) i else loop, pos, loop_of, next, depth + 1);
            },
            .cond_br => {
                const x = air.extraData(Air.CondBr, data.pl_op.payload);
                try number(air, air.body(x.end, x.data.then_body_len + x.data.else_body_len), loop, pos, loop_of, next, depth + 1);
            },
            else => {}, // else: no other tag has a body
        }
    }
}

/// Whether some loop encloses both `a` and `b`: a read in one iteration
/// then reaches a write in the next.
fn sharesLoop(loop_of: []const u32, a: u32, b: u32) bool {
    var la = loop_of[a];
    while (la != std.math.maxInt(u32)) : (la = loop_of[la]) {
        var lb = loop_of[b];
        while (lb != std.math.maxInt(u32)) : (lb = loop_of[lb]) if (la == lb) return true;
    }
    return false;
}

/// A value setup may compute where its source would not run: a real
/// operation that cannot fault (a real outside its domain is NaN or inf,
/// and these have unchecked spellings) or a comparison. No integer
/// arithmetic (a zero divisor traps), no `%`, none of the four functions
/// every spelling of which reports a domain error, no state.
fn speculable(tag: Inst.Tag) bool {
    const info = Air.tag_info.getPtrConst(tag);
    if (info.class != .un_op and info.class != .bin_op) return false;
    if (info.operand == null) return false;
    if (info.int and !info.bool01) return false;
    return switch (info.domain) {
        .all, .positive, .gt_neg_one, .non_negative, .pow_sign, .tan_poles => tag != .path_prev and tag != .path_acc,
        .unit_closed, .unit_open, .ge_one, .nonzero_divisor => false,
    };
}
