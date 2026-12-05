//! Contributions in, the model's logic variables out: which `nodes` rows a
//! contribution drives, the undriven signal ports (inputs) and driven rows
//! (states) whose 0/VDD assignments the truth tables enumerate, and each
//! state's potential source. Cites Verilog-AMS §5.6 (contributions),
//! §5.6.1.3 (retention), §5.6.7 (indirect assignments).
//!
//! Contents:
//! - `pub const vars_max: u8`
//! - `pub const Contrib = enum(u32)`
//! - `pub const Drive = struct`
//! - `pub const Error = error{ OutOfMemory, Refused }`
//! - `pub fn scan(scratch: Allocator, air: *const Air, ip: *const InternPool, device: *const Device, names: []const []const u8, pins: []const Pin, refusal: *Refusal) Error!Drive`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Air = @import("air");
const Device = Air.Device;
const InternPool = @import("intern_pool");
const Node = Device.Node;
const ports = @import("ports.zig");
const Pin = ports.Pin;
const Refusal = @import("refusal.zig").Refusal;

/// The largest pins-plus-driven-nodes count the truth tables enumerate: the
/// analog block runs 2^n times and every table is indexed by an n-bit mask.
pub const vars_max: u8 = 20;

comptime {
    // A mask over the variables is a `u32`, and `1 << vars_max` counts them.
    assert(vars_max > 0);
    assert(vars_max < 32);
}

/// Handle to a `Device.contributions` row; `.none` is "no such row".
pub const Contrib = enum(u32) { none = std.math.maxInt(u32), _ };

/// The variables of the abstraction, allocated in the caller's scratch.
/// `vars.len <= vars_max` and `inputs_len <= vars.len`.
pub const Drive = struct {
    /// One bit per `nodes` row: a contribution drives it.
    driven: std.DynamicBitSetUnmanaged,
    /// `nodes` rows: the inputs (undriven signal ports, in port order), then
    /// the states (driven rows, in row order). Bit `k` of a run's mask is
    /// `vars[k]` at VDD.
    vars: []const u32,
    inputs_len: u8,
    /// Per state (`vars[inputs_len..]`): the `V(n) <+` row that may set it,
    /// the last one written, or `.none`.
    potential: []const Contrib,

    /// Returns the driven rows, `vars[inputs_len..]`.
    pub fn states(d: *const Drive) []const u32 {
        assert(d.inputs_len <= d.vars.len);
        assert(d.potential.len == d.vars.len - d.inputs_len);
        return d.vars[d.inputs_len..];
    }
};

/// Every way `scan` fails; `refusal` holds the reason of `Refused`.
pub const Error = error{ OutOfMemory, Refused };

/// Classifies every contribution in row order and lists the variables.
/// Refuses, at the first contribution that is one: an indirect assignment, a
/// row between unknowns that are not nets, a potential source from a rail
/// to a signal or between two signals; then more variables than `vars_max`.
/// `pins` has one entry per port; `names` one per `device.nodes` row.
pub fn scan(scratch: Allocator, air: *const Air, ip: *const InternPool, device: *const Device, names: []const []const u8, pins: []const Pin, refusal: *Refusal) Error!Drive {
    assert(pins.len == device.num_ports);
    assert(device.num_ports <= device.nodes.len);
    assert(names.len == device.nodes.len);
    const n_nodes = device.nodes.len;
    const kinds = device.nodes.items(.kind);
    const ground = @backingInt(Node.Index.ground);

    var driven: std.DynamicBitSetUnmanaged = try .initEmpty(scratch, n_nodes);
    // The `V(n) <+` row per `nodes` row, until the states are known.
    const source = try scratch.alloc(Contrib, n_nodes);
    @memset(source, .none);
    const cs = device.contributions.slice();
    for (cs.items(.kind), cs.items(.access), cs.items(.hi), cs.items(.lo), cs.items(.wrote), 0..) |kind, access, hi, lo, wrote, ci| {
        if (kind != .direct) return refusal.raise(.indirect_branch);
        for ([_]u32{ @backingInt(hi), @backingInt(lo) }) |r| {
            if (r == ground) continue;
            if (kinds[r] != .net) return refusal.raise(.{ .not_a_net = names[r] });
        }
        if (access == .flow) {
            for ([_]u32{ @backingInt(hi), @backingInt(lo) }) |r| {
                if (r != ground and !ports.isSupply(pins, r)) driven.set(r);
            }
            continue;
        }
        // §5.6.1.3: a row discarded on every path is no source; the flow
        // rows over its pair govern.
        if (!(staticRetention(air, ip, wrote) orelse true)) continue;
        const hi_rail = hi == .ground or ports.isSupply(pins, @backingInt(hi));
        const lo_rail = lo == .ground or ports.isSupply(pins, @backingInt(lo));
        // A rail against a rail is the supply itself.
        if (hi_rail and lo_rail) continue;
        if (hi_rail) return refusal.raise(.{ .potential_from_first = .{ .hi = if (hi == .ground) "gnd" else names[@backingInt(hi)], .lo = names[@backingInt(lo)] } });
        if (!lo_rail) return refusal.raise(.{ .potential_not_rail = .{ .hi = names[@backingInt(hi)], .lo = names[@backingInt(lo)] } });
        source[@backingInt(hi)] = @fromBackingInt(@intCast(ci));
        driven.set(@backingInt(hi));
    }

    var vars: std.ArrayList(u32) = .empty;
    for (0..device.num_ports) |r| {
        if (!driven.isSet(r) and !ports.isSupply(pins, @intCast(r))) try vars.append(scratch, @intCast(r));
    }
    const inputs_len = vars.items.len;
    for (0..n_nodes) |r| {
        if (driven.isSet(r)) try vars.append(scratch, @intCast(r));
    }
    if (vars.items.len > vars_max) return refusal.raise(.{ .too_many_vars = .{ .count = @intCast(vars.items.len), .max = vars_max } });
    const potential = try scratch.alloc(Contrib, vars.items.len - inputs_len);
    for (potential, vars.items[inputs_len..]) |*p, r| p.* = source[r];

    const d: Drive = .{ .driven = driven, .vars = vars.items, .inputs_len = @intCast(inputs_len), .potential = potential };
    assert(d.states().len == d.vars.len - d.inputs_len);
    return d;
}

// ---- private ----

/// §5.6.1.3 a direct row's retention when it is the same on every path, or
/// null when it is decided per evaluation (the old `staticRetention` over
/// the MIR's SSA value, read off Air's slot): no `assign` to `wrote` is
/// false; the last `assign` the body always runs, constant, with none under
/// a `cond_br` or `loop` after it, is that constant; else null.
fn staticRetention(air: *const Air, ip: *const InternPool, wrote: Air.Inst.Index) ?bool {
    var r: Retention = .none;
    retentionIn(air, ip, wrote, air.mainBody(), false, &r, 0);
    return switch (r) {
        .none => false,
        .known => |b| b,
        .varies => null,
    };
}

const Retention = union(enum) { none, known: bool, varies };

fn retentionIn(air: *const Air, ip: *const InternPool, wrote: Air.Inst.Index, insts: []const Air.Inst.Index, ctl: bool, r: *Retention, depth: u32) void {
    assert(depth <= Air.nesting_max);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (insts) |inst| {
        const i = @backingInt(inst);
        switch (tags[i]) {
            .assign => {
                if (datas[i].bin_op.lhs.toIndex() != wrote) continue;
                const c: ?bool = if (datas[i].bin_op.rhs.toInterned()) |k| switch (ip.indexToKey(k)) {
                    .int => |x| if (x.storage == .small) x.storage.small != 0 else true,
                    .float => |x| x != 0,
                    else => null, // else: no number
                } else null;
                r.* = if (ctl or c == null) .varies else .{ .known = c.? };
            },
            .block => {
                const x = air.extraData(Air.Block, datas[i].ty_pl.payload);
                retentionIn(air, ip, wrote, air.body(x.end, x.data.body_len), ctl, r, depth + 1);
            },
            .loop => {
                const x = air.extraData(Air.Block, datas[i].ty_pl.payload);
                retentionIn(air, ip, wrote, air.body(x.end, x.data.body_len), true, r, depth + 1);
            },
            .cond_br => {
                const x = air.extraData(Air.CondBr, datas[i].pl_op.payload);
                retentionIn(air, ip, wrote, air.body(x.end, x.data.then_body_len + x.data.else_body_len), true, r, depth + 1);
            },
            else => {}, // else: no body, no write to a slot
        }
    }
}
