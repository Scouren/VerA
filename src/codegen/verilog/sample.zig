//! The variables in, one analog run per assignment of them out: for every
//! state and every mask (each variable at 0 or VDD), the state's KCL residual,
//! charge and transition delay, or its potential target. Each run is
//! `Air.interp.run` over the device's body, its probes the node potentials,
//! an observer keeping each slot's last value and the longest
//! `transition`/`absdelay` delay on any path into each value (the old
//! `Interp.Val.d`), and a host answering the calls with one static value per
//! assignment. Cites Verilog-AMS §4.5.7 (`absdelay`), §4.5.8
//! (`transition`), §4.5.9 (`slew`), §4.5.13 (`limexp`), §5.6 (KCL residual),
//! §5.6.1.2 (charge), §5.6.1.3 (which row is retained), §9.10
//! (`$temperature`, `$vt`), §3.2.2 (arrays, refused).
//!
//! Contents:
//! - `pub const Samples = struct`
//! - `pub fn Samples.at(s: *const Samples, state: usize, mask: u32) usize`
//! - `pub const Error = error{ OutOfMemory, Refused }`
//! - `pub fn sample(scratch: Allocator, in: Model, pins: []const Pin, drive: *const Drive, vdd: f64, refusal: *Refusal) Error!Samples`
//! - `pub const Model = struct`
//! - `pub fn later(a: f64, b: f64) f64`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Air = @import("air");
const Device = Air.Device;
const InternPool = @import("intern_pool");
const SysFn = @import("vams").SysFn;
const interp = Air.interp;
const Pin = @import("ports.zig").Pin;
const Drive = @import("drive.zig").Drive;
const vars_max = @import("drive.zig").vars_max;
const Refusal = @import("refusal.zig").Refusal;

/// One row per (state, mask), state-major (`at`), so `settle` walks one
/// state's masks contiguously. Every column lives in the caller's scratch.
pub const Samples = struct {
    /// `1 << vars.len`: the assignments run.
    masks: u32,
    /// Flow rows: the residual S (A) with the state at its mask's value.
    /// Potential rows: the target potential (V).
    current: []f64,
    /// The charge Q (C) of the flow rows; 0 for a potential row.
    charge: []f64,
    /// The longest `transition`/`absdelay` td (s) the row read through; NaN
    /// when a td was.
    delay_s: []f64,
    /// The state's potential row was retained (§5.6.1.3) in this run, so
    /// `current` is its target.
    retained: std.DynamicBitSetUnmanaged,

    /// Returns the row of `state` under `mask`.
    pub fn at(s: *const Samples, state: usize, mask: u32) usize {
        assert(mask < s.masks);
        const row = state * s.masks + mask;
        assert(row < s.current.len);
        return row;
    }
};

/// The analysed device a run reads, borrowed. `names` has one entry per
/// `device.nodes` row.
pub const Model = struct {
    air: *const Air,
    ip: *const InternPool,
    device: *const Device,
    names: []const []const u8,
};

/// Every way `sample` fails; `refusal` holds the reason of `Refused` (the
/// first run's first refusal, in mask order).
pub const Error = error{ OutOfMemory, Refused };

/// The most `repeat`s one run may take before it is refused as not
/// finishing (the old interpreter's block bound).
const loop_cap: u32 = 1 << 20;

/// Runs the analog block once per mask over `drive.vars`, supplies at their
/// rails, and records every state's row. Costs 2^vars runs; `scratch` holds
/// 24 bytes and a bit per row, and each run's values (freed per run).
pub fn sample(scratch: Allocator, in: Model, pins: []const Pin, drive: *const Drive, vdd: f64, refusal: *Refusal) Error!Samples {
    const device = in.device;
    assert(drive.vars.len <= vars_max);
    assert(pins.len == device.num_ports);
    assert(in.names.len == device.nodes.len);
    const states = drive.states();
    const cs = device.contributions.slice();
    const masks = @as(u32, 1) << @intCast(drive.vars.len);
    const rows = @as(usize, masks) * states.len;
    var s: Samples = .{
        .masks = masks,
        .current = try scratch.alloc(f64, rows),
        .charge = try scratch.alloc(f64, rows),
        .delay_s = try scratch.alloc(f64, rows),
        .retained = try .initEmpty(scratch, rows),
    };
    const flows = try flowRows(scratch, device, states);
    const args = try argValues(scratch, in, refusal);

    // Supplies sit at their rails and the variables are set per run; every
    // other row is NaN, which a probe refuses to read.
    const volts = try scratch.alloc(f64, device.nodes.len);
    @memset(volts, std.math.nan(f64));
    for (pins, volts[0..pins.len]) |p, *v| v.* = switch (p) {
        .power => vdd,
        .ground => 0,
        .digital, .analog => std.math.nan(f64),
    };
    var run: Run = .{
        .model = in,
        .volts = volts,
        .vals = try scratch.alloc(interp.Value, in.air.instructions.len),
        .d = try scratch.alloc(f64, in.air.instructions.len),
        .brs = try blockExits(scratch, in.air),
    };
    var per_run: std.heap.ArenaAllocator = .init(scratch);
    defer per_run.deinit();
    for (0..masks) |m| {
        for (drive.vars, 0..) |r, k| volts[r] = if (m >> @intCast(k) & 1 == 1) vdd else 0;
        _ = per_run.reset(.retain_capacity);
        try run.once(per_run.allocator(), args, refusal);
        for (states, drive.potential, 0..) |r, source, si| {
            const row = s.at(si, @intCast(m));
            var current: f64 = 0;
            var charge: f64 = 0;
            var delay_s: f64 = 0;
            const retained = if (source == .none) false else run.truth(cs.items(.wrote)[@backingInt(source)]);
            if (retained) {
                const k = @backingInt(source);
                assert(@backingInt(cs.items(.hi)[k]) == r);
                const lo = cs.items(.lo)[k];
                const resist = cs.items(.resist)[k];
                current = run.real(resist) + if (lo == .ground) 0 else volts[@backingInt(lo)];
                delay_s = run.d[@backingInt(resist)];
            } else for (flows.entries[flows.starts[si]..flows.starts[si + 1]]) |ci| {
                const sign: f64 = if (@backingInt(cs.items(.hi)[ci]) == r) 1 else -1;
                const resist = cs.items(.resist)[ci];
                const react = cs.items(.react)[ci];
                current += sign * run.real(resist);
                charge += sign * run.real(react);
                delay_s = later(delay_s, later(run.d[@backingInt(resist)], run.d[@backingInt(react)]));
            }
            s.current[row] = current;
            s.charge[row] = charge;
            s.delay_s[row] = delay_s;
            s.retained.setValue(row, retained);
        }
    }
    assert(s.current.len == rows);
    assert(s.retained.bit_length == rows);
    return s;
}

/// Returns the later of two delays, NaN if either is: `@max` returns the
/// other operand of a NaN, which would drop a NaN `td` to 0 ns and print it
/// (#47).
pub fn later(a: f64, b: f64) f64 {
    return if (std.math.isNan(a) or std.math.isNan(b)) std.math.nan(f64) else @max(a, b);
}

// ---- private ----

/// Each state's flow contributions, in contribution order: CSR, state `si`'s
/// entries at `entries[starts[si]..starts[si + 1]]`.
const FlowRows = struct {
    starts: []u32,
    /// `Device.contributions` rows.
    entries: []const u32,
};

fn flowRows(scratch: Allocator, device: *const Device, states: []const u32) Allocator.Error!FlowRows {
    assert(states.len <= vars_max);
    const cs = device.contributions.slice();
    const starts = try scratch.alloc(u32, states.len + 1);
    var entries: std.ArrayList(u32) = .empty;
    for (states, 0..) |r, si| {
        starts[si] = @intCast(entries.items.len);
        for (cs.items(.access), cs.items(.hi), cs.items(.lo), 0..) |access, hi, lo, ci| {
            if (access != .flow or (@backingInt(hi) != r and @backingInt(lo) != r)) continue;
            try entries.append(scratch, @intCast(ci));
        }
    }
    starts[states.len] = @intCast(entries.items.len);
    assert(starts[0] == 0);
    assert(entries.items.len <= device.contributions.len * states.len);
    return .{ .starts = starts, .entries = entries.items };
}

/// The model card at its declared defaults, one value per `arg` index, of
/// the `arg`'s type. Refuses a default that does not fold (the old
/// interpreter read it through the MIR; no corpus model needs it).
fn argValues(scratch: Allocator, in: Model, refusal: *Refusal) Error![]const interp.Value {
    const params = in.device.params.slice();
    const args = try scratch.alloc(interp.Value, in.device.params.len);
    const types = try scratch.alloc(InternPool.Index, args.len);
    @memset(types, .real_type);
    for (in.air.instructions.items(.tag), in.air.instructions.items(.data)) |tag, data| {
        if (tag == .arg) types[data.ty_index.index] = data.ty_index.ty;
    }
    for (args, types, params.items(.default)) |*a, ty, default| {
        const v: interp.Value = switch (in.ip.indexToKey(default)) {
            .float => |x| .{ .real = x },
            .int => |x| if (x.storage == .small) .{ .int = x.storage.small } else return refusal.raise(.undefined_value),
            .str => |t| .{ .str = in.ip.stringToSlice(t) },
            else => return refusal.raise(.undefined_value), // else: `.undef`, a default that does not fold
        };
        a.* = switch (ty) {
            .integer_type => .{ .int = switch (v) {
                .int => |i| i,
                .real => |f| std.math.lossyCast(i64, @round(f)),
                .str, .array => 0,
            } },
            .string_type => v,
            else => .{
                .real = switch (v) { // else: a real
                    .int => |i| @floatFromInt(i),
                    .real => |f| f,
                    .str, .array => 0,
                },
            },
        };
    }
    return args;
}

/// Per `block`, the operands of the `br`s that leave it with a value (CSR
/// by block index): a block's delay is theirs.
const BlockExits = struct {
    starts: []u32,
    operands: []const Air.Inst.Ref,
};

fn blockExits(scratch: Allocator, air: *const Air) Allocator.Error!BlockExits {
    const n = air.instructions.len;
    const counts = try scratch.alloc(u32, n + 1);
    @memset(counts, 0);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (tags, datas) |tag, data| {
        if (tag == .br and data.br.operand != .none) counts[@backingInt(data.br.block_inst) + 1] += 1;
    }
    for (1..n + 1) |k| counts[k] += counts[k - 1];
    const operands = try scratch.alloc(Air.Inst.Ref, counts[n]);
    const fill = try scratch.dupe(u32, counts[0..n]);
    for (tags, datas) |tag, data| {
        if (tag != .br or data.br.operand == .none) continue;
        const b = @backingInt(data.br.block_inst);
        operands[fill[b]] = data.br.operand;
        fill[b] += 1;
    }
    return .{ .starts = counts, .operands = operands };
}

/// One run's state: each instruction's value and delay, and the first
/// refusal the observer or the host met.
const Run = struct {
    model: Model,
    volts: []const f64,
    /// One per instruction: its value this run, or an `alloc`'s last write.
    vals: []interp.Value,
    /// One per instruction: the longest td (s) on any path into it.
    d: []f64,
    brs: BlockExits,
    /// The run's first refusal, kept until the run returns.
    why: ?Refusal = null,
    /// The instruction the observer saw last this run.
    last: u32 = 0,
    /// The td of the `transition`/`absdelay` call the host last answered.
    td: f64 = 0,

    /// Runs the body once over `volts`. Refuses as the old interpreter did:
    /// a read of a row with no potential, an array, a call with no static
    /// value, a value with no value, and a run past `loop_cap`.
    fn once(run: *Run, scratch: Allocator, args: []const interp.Value, refusal: *Refusal) Error!void {
        const air = run.model.air;
        for (run.vals, air.instructions.items(.tag), air.instructions.items(.data)) |*v, tag, data| {
            v.* = if (tag == .alloc and data.ty == InternPool.Index.integer_type) .{ .int = 0 } else .{ .real = 0 };
        }
        @memset(run.d, 0);
        run.why = null;
        run.last = 0;
        const result = interp.run(scratch, air.*, run.model.ip, .{
            .args = args,
            .probes = run.volts,
            .loop_cap = loop_cap,
            .observe = .{ .ctx = run, .seen = seen },
            .calls = .{ .ctx = run, .value = host },
            .paths_zero = true,
        });
        if (run.why) |why| return refusal.raise(why);
        _ = result catch |e| return switch (e) {
            error.OutOfMemory => error.OutOfMemory,
            error.LoopCap => refusal.raise(.no_finish),
            // The operator that had none is the one after the last value
            // the run defined: Sema appends a body's instructions in order.
            error.NoValue => refusal.raise(.{ .no_value = if (run.last + 1 < air.instructions.len) @tagName(air.instructions.items(.tag)[run.last + 1]) else "an operator" }),
            // `host` names the callee it declines in `why`; a `path_*`
            // reads 0 under `paths_zero`.
            error.Unsupported => refusal.raise(.undefined_value),
        };
    }

    /// Whether slot `slot`'s last value this run is nonzero.
    fn truth(run: *const Run, slot: Air.Inst.Index) bool {
        return switch (run.vals[@backingInt(slot)]) {
            .int => |i| i != 0,
            .real => |f| f != 0,
            .str, .array => true,
        };
    }

    /// Slot `slot`'s last value this run, as a real.
    fn real(run: *const Run, slot: Air.Inst.Index) f64 {
        return switch (run.vals[@backingInt(slot)]) {
            .int => |i| @floatFromInt(i),
            .real => |f| f,
            .str, .array => std.math.nan(f64),
        };
    }

    fn delayOf(run: *const Run, ref: Air.Inst.Ref) f64 {
        const i = ref.toIndex() orelse return 0;
        return run.d[@backingInt(i)];
    }

    fn intOf(run: *const Run, ref: Air.Inst.Ref) i64 {
        if (ref.toIndex()) |i| return switch (run.vals[@backingInt(i)]) {
            .int => |k| k,
            else => 0, // else: a condition is an integer (Verify)
        };
        return switch (run.model.ip.indexToKey(ref.toInterned().?)) {
            .int => |x| if (x.storage == .small) x.storage.small else 1,
            else => 0, // else: a condition is an integer (Verify)
        };
    }

    fn refuse(run: *Run, why: Refusal) void {
        if (run.why == null) run.why = why;
    }

    /// `Air.interp.Observer.seen`: the value and its delay, from the
    /// operands' (the old `Interp.op`'s `later` over them).
    fn seen(ctx: *anyopaque, inst: Air.Inst.Index, v: interp.Value) void {
        const run: *Run = @ptrCast(@alignCast(ctx));
        const air = run.model.air;
        const i = @backingInt(inst);
        run.last = i;
        const data = air.instructions.items(.data)[i];
        const tag = air.instructions.items(.tag)[i];
        switch (tag) {
            .assign => {
                const slot = @backingInt(data.bin_op.lhs.toIndex().?);
                run.vals[slot] = v;
                run.d[slot] = run.delayOf(data.bin_op.rhs);
                return;
            },
            .probe => {
                const k = data.ty_index.index;
                if (std.math.isNan(run.volts[k])) run.refuse(.{ .unknown_net = run.model.names[k] });
                run.d[i] = 0;
            },
            .arg => run.d[i] = 0,
            .load => run.d[i] = run.d[@backingInt(data.un_op.toIndex().?)],
            .select => {
                const bin = air.extraData(Air.Bin, data.pl_op.payload).data;
                run.d[i] = run.delayOf(if (run.intOf(data.pl_op.operand) != 0) bin.lhs else bin.rhs);
            },
            .block => {
                var d: f64 = 0;
                for (run.brs.operands[run.brs.starts[i]..run.brs.starts[i + 1]]) |o| d = later(d, run.delayOf(o));
                run.d[i] = d;
            },
            .anew, .fload, .iload, .store => run.refuse(.runtime_array),
            .call => run.d[i] = run.callDelay(data),
            .path_prev, .path_acc => run.d[i] = 0,
            else => run.d[i] = switch (Air.tag_info.getPtrConst(tag).class) { // else: every other Air instruction takes the general case
                .un_op => run.delayOf(data.un_op),
                .bin_op => later(run.delayOf(data.bin_op.lhs), run.delayOf(data.bin_op.rhs)),
                else => 0, // else: no operand (a class with a prong above)
            },
        }
        run.vals[i] = v;
    }

    /// A call's delay: §4.5.7/§4.5.8 its first argument's plus `td`; a
    /// `slew` or `limexp` its argument's; every other answer is static.
    fn callDelay(run: *Run, data: Air.Inst.Data) f64 {
        const air = run.model.air;
        const x = air.extraData(Air.Call, data.ty_pl.payload);
        const refs: []const Air.Inst.Ref = @ptrCast(air.extra[x.end..][0..x.data.args_len]);
        if (x.data.callee > std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type)) return 0;
        const tag: SysFn.Tag = @fromBackingInt(@intCast(x.data.callee));
        return switch (tag) {
            // A NaN td stays NaN (`@max` would drop it to 0) so `settle`
            // refuses it; `later` carries it through every operator.
            .transition, .absdelay => run.delayOf(refs[0]) + if (std.math.isNan(run.td)) run.td else @max(run.td, 0),
            .slew, .limexp => run.delayOf(refs[0]),
            else => 0, // else: a static answer (`host`)
        };
    }

    /// `Air.interp.Calls.value`: the old interpreter's static answers.
    fn host(ctx: *anyopaque, callee: u32, args: []const interp.Value) interp.Error!interp.Value {
        const run: *Run = @ptrCast(@alignCast(ctx));
        if (callee > std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type)) {
            const names = run.model.device.systf.items(.name);
            run.refuse(.{ .not_static = if (names.len != 0) run.model.ip.stringToSlice(names[0]) else "a user function" });
            return error.Unsupported;
        }
        const tag: SysFn.Tag = @fromBackingInt(@intCast(callee));
        switch (tag) {
            // §4.5.8/§4.5.7: the settled value, `td` later.
            .transition, .absdelay => {
                run.td = if (args.len > 1) realOf(args[1]) else 0;
                return args[0];
            },
            // §4.5.9: the settled value; a slew's time depends on the swing.
            .slew => return args[0],
            .limexp => return .{ .real = @exp(realOf(args[0])) },
            // A transient's point, not its DC solve.
            .@"op$static" => return .{ .int = 0 },
            .@"$mfactor" => return .{ .real = 1 },
            .@"$temperature" => return .{ .real = 300.15 },
            .@"$vt" => return .{ .real = 1.380649e-23 * (if (args.len > 0) realOf(args[0]) else 300.15) / 1.602176634e-19 },
            // Every other callee is time-dependent, an event, a noise or
            // host query, or a task: none has one static value per
            // assignment.
            else => { // else: refused until it is given a static value here
                run.refuse(.{ .not_static = spellings.get(tag) });
                return error.Unsupported;
            },
        }
    }
};

/// Each callee as the old interpreter named it: a VerA-synthetic tag
/// (`display$width`) under the old lowering's `$` spelling
/// (`SysFn.reserved`'s `$display$width`), `analog$initial` as the old
/// `analog_initial`, every other its own.
const spellings = blk: {
    @setEvalBranchQuota(100_000);
    var t: std.enums.EnumArray(SysFn.Tag, []const u8) = undefined;
    for (std.enums.values(SysFn.Tag)) |tag| {
        const name = @tagName(tag);
        t.set(tag, if (tag == .@"analog$initial") "analog_initial" else if (name[0] != '$' and std.mem.findScalar(u8, name, '$') != null) "$" ++ name else name);
    }
    break :blk t;
};

fn realOf(v: interp.Value) f64 {
    return switch (v) {
        .int => |i| @floatFromInt(i),
        .real => |f| f,
        .str, .array => std.math.nan(f64),
    };
}

test later {
    // #47: a NaN on either side survives; otherwise the larger delay.
    try std.testing.expect(std.math.isNan(later(std.math.nan(f64), 1)));
    try std.testing.expect(std.math.isNan(later(1, std.math.nan(f64))));
    try std.testing.expectEqual(@as(f64, 2e-9), later(2e-9, 1e-9));
    try std.testing.expectEqual(std.math.inf(f64), later(0, std.math.inf(f64)));
}
