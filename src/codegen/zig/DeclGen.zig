//! What lives for the whole device (Zig's `codegen/c.zig` `DeclGen`): the
//! inputs (`Air`, the pool, `Air.Device`, the float verdict, `Lanes`)
//! and the file-scope declarations of the emitted device, in the order a
//! reader meets them: the imports, the unknowns (`U`), the card (`Model`),
//! the instance, the lane tables, the charge sites, `core` (the one body,
//! `Function`), its versioned entry (§11.9), the entry points `eval` and
//! `q` over it, and the OSDI host's tables as data (`host.zig`). The
//! device imports `std_kernels` for every kernel; no kernel text is
//! written. `comptime contract.validate(Self)` closes it.
//! Cites: VAMS-2023 §1.3.1, §3.4, §3.4.2, §4.4, §5.6, §5.6.1.2, §9.10.
//!
//! Contents:
//! - fields `gpa`, `arena`, `air`, `ip`, `device`, `verdict`, `live`, `options`, `failure`
//! - `pub const Options = codegen.Options`, `pub const Error = error{ OutOfMemory, CodegenFail }`
//! - `pub fn genFile(dg: *DeclGen, out: *std.Io.Writer.Allocating) Error!void`
//! - `pub fn genReturn(dg: *DeclGen, f: *Function) Error!void`
//! - `pub fn paramName(dg: *const DeclGen, k: u32) []const u8`
//! - `pub fn nU(dg: *const DeclGen) u32`, `pub fn acDynCols(dg: *DeclGen) Error!?[]const u64`
//! - `pub fn qPattern(dg: *DeclGen, p: *const stamps.Plan) Error![]u64`, `pub fn acDynAt(cols: []const u64, row: []const u64, q_row: []const u64, c: usize) bool`
//! - `pub fn voltage(dg: *DeclGen, w: *std.Io.Writer, u: u32) Error!void`
//! - `pub fn fail(dg: *DeclGen, comptime fmt: []const u8, args: anytype) Error`, `pub fn failCode`
//! - `pub fn versions(air: Air, verdict: ?*const Air.Float.Verdict) bool`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Air = @import("air");
const InternPool = @import("intern_pool");
const contract = @import("contract");
const Function = @import("Function.zig");
const Lanes = @import("Lanes.zig");
const Ident = @import("Ident.zig");
const SysFn = @import("vams").SysFn;
const stamps = @import("stamps.zig");
const switch_row = @import("switch_row.zig");
const collapse = @import("collapse.zig");
const state = @import("state.zig");
const calls = @import("calls.zig");
const say = @import("say.zig");
const emit = @import("emit.zig");
const status = @import("status.zig");
const systf = @import("systf.zig");
const vpi = @import("vpi.zig");
const random = @import("random.zig");
const ops = @import("ops.zig");
const paths = @import("paths.zig");
const noise = @import("noise.zig");
const array = @import("array.zig");
const host = @import("host.zig");
const limit = @import("limit.zig");
const setup = @import("setup.zig");
const Device = Air.Device;
const Real = Function.Real;

gpa: Allocator,
/// Scratch for one `generate`.
arena: Allocator,
air: *const Air,
ip: *const InternPool,
device: *const Device,
/// Per contribution: its mode and guard box; null rates every root `.strict`.
verdict: ?*const Air.Float.Verdict,
/// `air`'s backend-independent liveness (`codegen.Input.liveness`).
liveness: *const Air.Liveness,
/// `air`'s data invariance (`codegen.Input.setup`): what a `$limit` seed may read.
invariance: *const Air.Setup.Result,
live: Lanes,
options: Options,
/// Why `generate` failed, once it has (`fail`).
failure: ?[]const u8 = null,
/// The catalogue code and instruction of that failure (`failCode`).
failure_code: ?@import("vams").Diag.Code = null,
failure_inst: ?Air.Inst.Index = null,
/// Further refusals of `failure_code` (`codegen.Failure.also`), arena-owned.
failure_also: []const struct { inst: Air.Inst.Index, msg: []const u8 } = &.{},
/// Per parameter, its §9.19 `$param_given` bit in `Model.given__`, or
/// `no_bit`: every parameter the body asks about or `derive` fills.
given_bit: []u32 = &.{},
/// §3.4.7 alias `k`'s bit in `Model.given__` is `alias_bit + k`: after
/// every parameter's (the old device's order).
alias_bit: u32 = 0,
/// Every unknown's source spelling, `U`'s order: `nodes`, then the branch
/// currents codegen mints (`stamps.unknowns`).
u_names: []const []const u8 = &.{},
/// Per contribution: its branch-current unknown, or `none` for a flow row.
branch_u: []u32 = &.{},
/// Per contribution: `core` returns its §5.6.1.3 retention flag (`w<k>`),
/// which a switch row selects on (`stamps.plan`, `switch_row.zig`).
switch_flag: []bool = &.{},
/// §5.6.5 collapsible zero-short switch branches (`collapse.plan`).
collapse_pairs: []const collapse.Pair = &.{},
/// Bit k: the body reads `calls.host_params[k]` (a `Model` field).
host_params: u8 = 0,
/// §9.15 the body reads the host's Table 9-28 strings (`strings.zig`).
host_strings: bool = false,
/// §9.19 the body reads `Model.port_connected__` (`$port_connected`).
port_connected: bool = false,
/// §9.12 the body searches `Instance.plusargs` (`$test$plusargs`,
/// `$value$plusargs`).
plusargs: bool = false,
/// Per instruction: an `alloc`'s `Instance` field when §5.10 holds it (a
/// held array's on its first slot only: one `[n]` field).
held_field: []?[]const u8 = &.{},
/// Per instruction: at a held array's first slot, its store sites when
/// it is patched in place (#82, `state.planPatches`), else null.
held_sites: []?[]const Air.Inst.Index = &.{},
/// Per instruction: a patched store site's index in its array's sites, or
/// `state.no_site`.
held_site_of: []u8 = &.{},
/// Per instruction: the §3.2.2 array an `alloc` is an element of, and how
/// `Function` writes it (one indexed read or write per chain, `array.zig`).
group: []array.Group = &.{},
fuse: []array.Fuse = &.{},
fused: []const array.Fused = &.{},
/// §9.4 the display tasks `say` records (`say.plan`), and the liveness
/// of its body.
say_sites: []const say.Site = &.{},
say_live: Lanes = undefined,
/// §9.4 the device performs its tasks (`emit.plan`): `say`'s body is the
/// display body.
says: bool = false,
/// The display body runs once per `contract.SayPass` (`emit.gate`).
passes: bool = false,
/// The task calls an `analog initial` block makes (§5.2.1).
init_calls: []const Air.Inst.Index = &.{},
/// §9.4.1 the `$monitor`/`$fmonitor` calls, by latch.
monitors: []const Air.Inst.Index = &.{},
/// §4.6.4/§4.6.3 the noise generators and `ac_stim` placed on a branch
/// (`noise.plan`), split by kind; the §4.6.4.3/.4 folded/parametric tables;
/// and the liveness of `noise.genBody`'s second body (roots: every assigned
/// resist slot).
noise_rows: []const noise.Row = &.{},
ac_rows: []const noise.Row = &.{},
noise_tables: []const noise.Table = &.{},
noise_table_idx: []const ?u16 = &.{},
/// `air` as `noiseCore` computes it: deterministic addends are 0
/// (`noise.linearAir`).
noise_air: Air = undefined,
noise_live: Lanes = undefined,
/// `noise_air` with the addends a §4.6 call's argument reads kept: the
/// body `noiseArgs` captures those arguments from; null where it is
/// `noise_air` (`noise.plan`).
noise_args_air: ?Air = null,
noise_args_live: Lanes = undefined,
/// §4.5.14 the lanes a `ddx` reads (`calls.zig`), in `core` or `say`:
/// `live.mw` words.
ddx_reads: []u64 = &.{},
/// CP3b, per instruction: a slot `core`'s return names (`retSlot`), the
/// roots `Lanes.prune` keeps `core`'s statements for.
ret_slot: []bool = &.{},
/// CP4 (`setup.zig`), per instruction: the evaluation bodies read it from
/// `Model.su`; its control is one `setup` spells; its `Model.su` index
/// (`setup.none` until a body writes it).
hoist: []bool = &.{},
setup_ctl: []const bool = &.{},
su_idx: []u32 = &.{},
/// The hoisted values the bodies read, in first-use order; of them
/// `su_n_r` reals and `su_n_i` integers.
su_vals: std.ArrayList(Air.Inst.Index) = .empty,
su_n_r: u32 = 0,
su_n_i: u32 = 0,
/// CP6: the versioned unit's guard box (`box`), null for one strict body;
/// its `.arg` guards `setup` tests once into `Model.su.box`.
guards: ?[]const Air.Float.Guard = null,
/// The unknowns some probe of the unpruned `core` reads (`live.mw` words):
/// `deriv_reads` keeps their lanes whatever `prune` leaves unwritten.
probe_reads: []u64 = &.{},
/// DV3 (`Function.planFlow`): per instruction, how many operands read it
/// (saturating at 2) and its last reader.
reads: []u8 = &.{},
reader: []u32 = &.{},
/// Per instruction: a value `Function.genBody` writes at its one reader
/// instead of as a `const`, set per body as it is written.
sunk: []bool = &.{},
/// Per `br`: the last statement on every path to its block's end, so not
/// written. Per `block`: some written `br` names its label.
omit_br: []bool = &.{},
need_label: []bool = &.{},
/// K6: `Model`'s and `Instance`'s bytes as codegen lays them out, one
/// entry per field it writes (`lay`), asserted against `@sizeOf`.
layout: [2]Layout = .{ .{}, .{} },

/// Per §9.21.1 snapshot site (a `$table_model` call's `site - 1`): its
/// sample count, the length of `Instance.table_<k>` (`state.plan`).
table_len: []u32 = &.{},
/// §4.5 the operator call sites (`ops.plan`).
op_sites: []const ops.Site = &.{},
/// §5.6.1.2 the path-latch sites (`paths.plan`).
path_sites: []const paths.Site = &.{},
/// §9.7.3 the `$fatal`/`$error` status sites (`status.plan`).
status_sites: []const status.Site = &.{},
/// `status.reads`: the operands a `$fatal`/`$error` message reads in
/// `core` and `say`.
status_reads: []const bool = &.{},
/// §12.32 the user system function and task sites (`systf.plan`).
systf_sites: []const systf.Site = &.{},
/// §9.13 the random/distribution call sites (`random.plan`).
rng_sites: []const random.Site = &.{},

/// The two structs K6 sizes.
pub const Struct = enum(u1) { model, instance };

/// One struct's fields as sizes: bytes codegen knows, slices (pointer
/// width), and the types other tables name (`@sizeOf` of their text).
pub const Layout = struct {
    bytes: u64 = 0,
    slices: u32 = 0,
    terms: std.ArrayList([]const u8) = .empty,
};

/// A parameter with no `given__` bit.
pub const no_bit: u32 = std.math.maxInt(u32);

/// The choices the caller makes beyond the inputs.
pub const Options = @import("../../codegen.zig").Options;

/// `CodegenFail`: the body holds something this backend does not spell;
/// `failure` says what.
pub const Error = error{ OutOfMemory, CodegenFail };

/// `fast`, a versioned unit's fast body: `core` under `.optimized` on the
/// family's `Fast` twin (the contract's optional trait), whose primitives
/// carry the fast flags, each field brought back by `fromFast`; on `S`
/// itself for a family without it. `@setFloatMode` reaches only the
/// operators of its own function body, so the mode lives in the family
/// whose methods hold the arithmetic. A `Core(S)` field is the family's own
/// value type (`F.zOf`, named by its `mask` decl) when it needs `fromFast`;
/// a plain field (`st__`, `sa__`, an operator's own scalar) does not depend
/// on `S` and is the same type on both twins, so it is just copied. A held
/// array's field is mapped element by element.
const fast =
    \\
    \\inline fn fast(comptime S: type, x: *const [n_u]S.V, xs: D.zX(S), model: *const Model, inst: InstancePtr, sim: contract.SimState) Core(S) {
    \\    if (comptime !@hasDecl(S, "Fast")) return @call(.always_inline, core, .{ S, .optimized, xs, model, inst, sim });
    \\    const f = @call(.always_inline, core, .{ S.Fast, .optimized, D.zProbe(S.Fast, x), model, inst, sim });
    \\    const info = @typeInfo(Core(S)).@"struct";
    \\    var out: Core(S) = undefined;
    \\    inline for (info.field_names, info.field_types) |name, T| @field(out, name) = switch (@typeInfo(T)) {
    \\        .@"struct" => if (@hasDecl(T, "mask")) S.fromFast(@field(f, name)) else @field(f, name),
    \\        .array => |a| if (@typeInfo(a.child) == .@"struct" and @hasDecl(a.child, "mask")) blk: {
    \\            var o: T = undefined;
    \\            for (&o, @field(f, name)) |*e, v| e.* = S.fromFast(v);
    \\            break :blk o;
    \\        } else @field(f, name),
    \\        else => @field(f, name),
    \\    };
    \\    return out;
    \\}
    \\
;

/// `zIn`, the entry check of one input: 1 inside `[lo, hi]` (each end open
/// or closed, 0 excluded under `nonzero`), so NaN fails it; every point of a
/// batch must pass. A bit, so the guards `&` together into one branch
/// (`bench-fast`: eleven short-circuit `and`s doubled a MOSFET's eval).
const zin =
    \\
    \\inline fn zIn(v: anytype, comptime lo: f64, comptime lo_open: bool, comptime hi: f64, comptime hi_open: bool, comptime nonzero: bool) u1 {
    \\    const T = @TypeOf(v);
    \\    const vec = @typeInfo(T) == .vector;
    \\    const l: T = if (vec) @splat(lo) else lo;
    \\    const h: T = if (vec) @splat(hi) else hi;
    \\    const z: T = if (vec) @splat(0.0) else 0.0;
    \\    const a = if (lo_open) v > l else v >= l;
    \\    const b = if (hi_open) v < h else v <= h;
    \\    if (vec) return @intFromBool(@reduce(.And, a)) & @intFromBool(@reduce(.And, b)) & @intFromBool(!nonzero or @reduce(.And, v != z));
    \\    return @intFromBool(a) & @intFromBool(b) & @intFromBool(!nonzero or v != z);
    \\}
    \\
;

const header =
    \\//! A VerA device (codegen's Zig backend, src/codegen/zig.zig): the
    \\//! contract's entry points over one `core`; every kernel is `std_kernels`.
    \\
    \\const std = @import("std");
    \\const contract = @import("contract");
    \\const K = @import("std_kernels");
    \\const M = K.math;
    \\const F = K.Family(n_u, deriv_reads);
    \\const D = K.family.Device(Self);
    \\const Self = @This();
    \\const n_u = contract.nU(Self);
    \\const InstancePtr = contract.InstancePtr(Self);
    \\
    \\pub const vera_version = "
++ contract.vera_version ++
    \\";
    \\
;

/// `--jac-f32`'s declaration.
const jac_f32 =
    \\
    \\/// This device permits a single-precision DERIVATIVE half in the
    \\/// host's scalar S. The residual stays f64 — see `--jac-f32`.
    \\/// Permission, not order: a host may take it on one instantiation
    \\/// (its GPU kernel) and decline it on another (its CPU path).
    \\pub const jac_f32 = true;
    \\
;

/// `--jac-f32-host`'s declaration, after `jac_f32`.
const jac_f32_host =
    \\
    \\/// ...and the host should take that permission on its CPU path too,
    \\/// not only where f32 is free. See `--jac-f32-host`.
    \\pub const jac_f32_host = true;
    \\
;

const DeclGen = @This();

/// Writes the whole device to `out` (allocating: `field_use` reads the
/// text written before it).
pub fn genFile(dg: *DeclGen, out: *std.Io.Writer.Allocating) Error!void {
    const w = &out.writer;
    try stamps.unknowns(dg);
    // The masks span every unknown, the branch currents `unknowns` minted too.
    dg.status_reads = try status.reads(dg);
    dg.live = try Lanes.init(dg.arena, dg.air.*, dg.nU(), .{
        .phase = .core,
        .core = dg.liveness,
        .ip = dg.ip,
        .arrays = dg.device.arrays.items,
        .status_reads = dg.status_reads,
    });
    dg.ddx_reads = try dg.arena.alloc(u64, dg.live.mw);
    @memset(dg.ddx_reads, 0);
    try dg.givenBits();
    try array.plan(dg);
    try state.plan(dg);
    try state.planPatches(dg);
    try collapse.plan(dg);
    const p = try stamps.plan(dg);
    try ops.plan(dg);
    try paths.plan(dg);
    try status.plan(dg);
    try systf.plan(dg);
    try random.plan(dg);
    try setup.plan(dg);
    try dg.prune();
    try Function.planFlow(dg);

    // The body first: its uses decide `core`'s signature.
    var body: std.Io.Writer.Allocating = .init(dg.arena);
    var f: Function = .{ .dg = dg, .w = &body.writer };
    try f.genTop(dg.air.mainBody());
    switch (dg.options.display) {
        .record => try say.plan(dg),
        .emit => try emit.plan(dg),
        .drop => {}, // no site: `say` is not written
    }
    // `say`'s body before the tables: its `ddx` lanes join `deriv_reads`.
    const say_text = try say.genBody(dg);
    try noise.plan(dg);
    const noise_text = try noise.genBody(dg);
    const setup_text = try setup.genBody(dg);
    dg.guards = try dg.box();

    try dg.print(w, "{s}", .{header});
    if (dg.options.jac_f32 or dg.options.jac_f32_host) try dg.print(w, "{s}", .{jac_f32});
    if (dg.options.jac_f32_host) try dg.print(w, "{s}", .{jac_f32_host});
    try dg.genUnknowns(w);
    try dg.genModel(w);
    try dg.genTables(w, p);
    try dg.genHostTables(w);
    try dg.genCore(w, f.uses, body.written());
    try setup.genEntries(dg, w, setup_text);
    try dg.genEntries(w, p);
    try dg.genFacts(w, p);
    try dg.genOpVars(w);
    try dg.genAcDyn(w, p);
    try collapse.genEntries(dg, w);
    try state.genEntries(dg, w);
    try limit.genEntries(dg, w);
    try ops.genBreakpoints(dg, w);
    try status.genEntries(dg, w);
    try status.genSetupInstance(dg, w);
    try systf.genTable(dg, w);
    if (dg.options.vpi_contribs) try vpi.gen(dg, w);
    try say.genEntries(dg, w, say_text);
    try emit.genEntries(dg, w, say_text);
    try @import("files.zig").genEntries(dg, w);
    try noise.genTables(dg, w);
    try noise.genEntries(dg, w, noise_text);
    try host.genTables(dg, w, &p);
    try @import("field_use.zig").gen(dg, out);
    try dg.print(w, "\ncomptime {{\n    contract.validate(Self);\n}}\n", .{});
}

/// Writes `core`'s `return`: each contribution's resistive sum and each
/// charge site's charge, read from their slots.
pub fn genReturn(dg: *DeclGen, f: *Function) Error!void {
    const d = dg.device;
    if (f.phase == .say) return dg.print(f.w, "return;", .{});
    if (f.phase == .noise) return noise.genReturn(dg, f);
    try dg.print(f.w, "return .{{", .{});
    for (d.contributions.items(.resist), 0..) |slot, k| if (dg.live.assigned[@backingInt(slot)]) try dg.retSlot(f.w, " .r{d} = s{d},", .{ k, @backingInt(slot) }, slot);
    for (d.contributions.items(.wrote), dg.switch_flag, 0..) |slot, on, k| if (on) try dg.retSlot(f.w, " .w{d} = s{d},", .{ k, @backingInt(slot) }, slot);
    for (d.charge_sites.items(.slot), 0..) |slot, k| try dg.retSlot(f.w, " .c{d} = s{d},", .{ k, @backingInt(slot) }, slot);
    if (dg.options.vpi_contribs) try vpi.genReturn(dg, f.w);
    for (dg.held_field, 0..) |h, i| if (h != null) {
        const slot: Air.Inst.Index = @fromBackingInt(@as(u32, @intCast(i)));
        // #82: a patched array returns its sites' triples, not itself.
        if (dg.held_sites[i]) |sites| {
            for (0..sites.len) |j| try dg.retSlot(f.w, " .h{0d}_w{1d} = s{0d}_w{1d}, .h{0d}_k{1d} = s{0d}_k{1d}, .h{0d}_v{1d} = s{0d}_v{1d},", .{ i, j }, slot);
        } else if (!state.isWork(dg, i)) try dg.retSlot(f.w, " .h{d} = s{d},", .{ i, i }, slot);
    };
    for (d.limit_slots.items(.slot), 0..) |slot, k| try dg.retSlot(f.w, " .l{d} = s{d},", .{ k, @backingInt(slot) }, slot);
    try limit.genReturn(dg, f.w);
    try ops.genReturn(dg, f.w);
    try paths.genReturn(dg, f.w);
    try status.genReturn(dg, f.w);
    try random.genReturn(dg, f.w);
    for (d.output_vars.items(.slot), 0..) |slot, k| if (dg.outputType(slot) != .other) try dg.retSlot(f.w, " .ov{d} = s{d},", .{ k, @backingInt(slot) }, slot);
    try dg.print(f.w, " }};", .{});
}

/// Writes one field of `core`'s return that names `slot` (`fmt`, `args`)
/// and records the slot as a root of `Lanes.prune`: the one path every
/// `genReturn` names a slot through. Asserts the slot is declared: what
/// `prune` keeps and what the return reads are the same set.
pub fn retSlot(dg: *DeclGen, w: *std.Io.Writer, comptime fmt: []const u8, args: anytype, slot: Air.Inst.Index) Error!void {
    const i = @backingInt(slot);
    assert(dg.air.instructions.items(.tag)[i] == .alloc);
    dg.ret_slot[i] = true;
    assert(dg.live.slot_read[i]);
    try dg.print(w, fmt, args);
}

/// CP3b: `core`'s return written once to nowhere collects its slots
/// (`retSlot`), then `Lanes.prune` keeps only what they read.
fn prune(dg: *DeclGen) Error!void {
    const n = dg.air.instructions.len;
    dg.ret_slot = try dg.arena.alloc(bool, n);
    @memset(dg.ret_slot, false);
    var sink: std.Io.Writer.Discarding = .init(&.{});
    var f: Function = .{ .dg = dg, .w = &sink.writer };
    try dg.genReturn(&f);
    dg.probe_reads = try dg.arena.alloc(u64, dg.live.mw);
    @memset(dg.probe_reads, 0);
    for (dg.air.instructions.items(.tag), dg.air.instructions.items(.data), dg.live.used) |tag, data, used| {
        if (tag != .probe or !used) continue;
        const u = data.ty_index.index;
        assert(u < dg.nU());
        dg.probe_reads[u / 64] |= @as(u64, 1) << @intCast(u % 64);
    }
    try dg.live.prune(dg.arena, dg.air.*, .{ .phase = .core, .ip = dg.ip, .roots = dg.ret_slot, .arrays = dg.device.arrays.items, .leaf = dg.hoist, .status_reads = dg.status_reads, .safe = dg.safe() });
}

/// Parameter `k`'s name: its `Model` field.
pub fn paramName(dg: *const DeclGen, k: u32) []const u8 {
    assert(k < dg.device.params.len);
    return dg.ip.stringToSlice(dg.device.params.items(.name)[k]);
}

/// The unknowns' count, `U`'s fields (`stamps.unknowns` has run).
pub fn nU(dg: *const DeclGen) u32 {
    assert(dg.u_names.len >= dg.device.nodes.len);
    assert(dg.u_names.len <= Lanes.unknowns_max);
    return @intCast(dg.u_names.len);
}

/// Records why the device cannot be written and returns `error.CodegenFail`.
pub fn fail(dg: *DeclGen, comptime fmt: []const u8, args: anytype) Error {
    assert(dg.failure == null);
    dg.failure = try std.fmt.allocPrint(dg.arena, fmt, args);
    return error.CodegenFail;
}

/// `fail` for a refusal the catalogue names: `code`, at instruction `inst`.
pub fn failCode(dg: *DeclGen, code: @import("vams").Diag.Code, inst: Air.Inst.Index, comptime fmt: []const u8, args: anytype) Error {
    assert(dg.failure_code == null);
    dg.failure_code = code;
    dg.failure_inst = inst;
    return dg.fail(fmt, args);
}

// ---- private ----

fn genUnknowns(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const d = dg.device;
    try dg.print(w, "\n/// §1.3.1 the unknowns, ports first, then the branch currents codegen mints.\npub const U = enum(u{d}) {{\n", .{if (dg.u_names.len <= 256) @as(u32, 8) else 32});
    for (dg.u_names) |n| try dg.print(w, "    {f},\n", .{Ident{ .name = n }});
    // §6.2 a module with no ports or nets: Zig spells the empty `U` `_`.
    if (dg.u_names.len == 0) try dg.print(w, "    _,\n", .{});
    try dg.print(w, "}};\npub const num_ports: usize = {d};\n", .{d.num_ports});
}

fn genModel(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const d = dg.device;
    // Render `derive` first: a default reading `$simparam("gmin")` etc. sets
    // `dg.host_params`, whose fields belong on `Model` and in K6's `@sizeOf`.
    var derive_buf: std.Io.Writer.Allocating = .init(dg.arena);
    try dg.genDerive(&derive_buf.writer);
    try dg.print(w, "\n/// §3.4 the card.\npub const Model = struct {{\n", .{});
    for (d.params.items(.name), d.params.items(.default), d.params.items(.derive), d.params.items(.ty)) |n, def, der, ty| {
        if ((def == InternPool.Index.undef or def == .none) and der != .none) {
            // `derive` computes it from the card before any reader.
            if (ty == .string) dg.laySlices(.model, 1) else dg.lay(.model, 8);
            try dg.print(w, "    {f}: {s},\n", .{
                Ident{ .name = dg.ip.stringToSlice(n) },
                switch (ty) {
                    .integer => "i64 = 0",
                    .string => "[]const u8 = \"\"",
                    else => "f64 = 0", // else: a real, or one typed by its default
                },
            });
            continue;
        }
        if (def == InternPool.Index.undef or def == .none) return dg.fail("parameter `{s}`'s default does not fold", .{dg.ip.stringToSlice(n)});
        try dg.print(w, "    {f}: ", .{Ident{ .name = dg.ip.stringToSlice(n) }});
        if (dg.ip.indexToKey(def) == .str) dg.laySlices(.model, 1) else dg.lay(.model, 8);
        try dg.print(w, "{s} = ", .{switch (dg.ip.indexToKey(def)) {
            .float => "f64",
            .str => "[]const u8",
            else => "i64", // else: an integer (`literal` refuses anything else)
        }});
        try dg.literal(w, n, def);
        try dg.print(w, ",\n", .{});
    }
    // §3.4.7 each alias, a card field of its original's type (and default:
    // nothing reads it unless the card wrote it, `derive`).
    for (d.aliases.items(.name), d.aliases.items(.param)) |n, p| {
        const ty = d.params.items(.ty)[@backingInt(p)];
        if (ty == .string) dg.laySlices(.model, 1) else dg.lay(.model, 8);
        try dg.print(w, "    {f}: {s}, // §3.4.7 alias of `{s}`\n", .{
            Ident{ .name = dg.ip.stringToSlice(n) },
            switch (ty) {
                .integer => "i64 = 0",
                .string => "[]const u8 = \"\"",
                else => "f64 = 0", // else: a real, or one typed by its default
            },
            dg.ip.stringToSlice(d.params.items(.name)[@backingInt(p)]),
        });
    }
    for (calls.host_params, 0..) |h, k| if (dg.host_params & (@as(u8, 1) << @intCast(k)) != 0) {
        dg.lay(.model, 8);
        try dg.print(w, "    /// §9.15 `$simparam(\"{s}\")`, host-written.\n    {s}: f64 = {f},\n", .{ h.name, h.field, Real{ .x = h.default } });
    };
    dg.lay(.model, 8);
    try dg.print(w, "    temperature__: f64 = 300.15,\n", .{});
    // §9.15 Table 9-28 through the GPU-safe channel: indices into the host's
    // `contract.host_strings`, 0 ("not written") unless the host writes them.
    if (dg.host_strings) {
        dg.lay(.model, 8);
        try dg.print(w, "    cwd_idx__: u32 = 0,\n    analysis_name_idx__: u32 = 0,\n", .{});
    }
    // §9.19 bit k: the host's card connects port k; all ones unless it
    // writes the mask (the old device's field).
    if (dg.port_connected) {
        dg.lay(.model, 8);
        try dg.print(w, "    port_connected__: u64 = std.math.maxInt(u64),\n", .{});
    }
    // §4.6.4.3 the row's own sorted copy of the card's noise-table knots
    // (`contract.noiseTable`), written by `derive`.
    if (noise.hasCardKnots(dg)) try noise.genModelField(dg, w);
    // `given__` is the last field: `genGiven` writes declarations after it.
    try setup.genModelFields(dg, w);
    try dg.genGiven(w);
    try dg.print(w, "}};\n", .{});
    dg.lay(.instance, 8);
    try dg.print(w, "\n/// §6.3.6 the instance.\npub const Instance = struct {{\n    mfactor: f64 = 1.0,\n", .{});
    // §9.15 where a CPU host writes its working directory and analysis name.
    if (dg.host_strings) {
        dg.laySlices(.instance, 2);
        try dg.print(w, "    cwd: []const u8 = \"\",\n    analysis_name: []const u8 = \"\",\n", .{});
    }
    // §9.12 the invocation's arguments in supplied order, host-written.
    if (dg.plusargs) {
        dg.laySlices(.instance, 1);
        try dg.print(w, "    plusargs: []const [:0]const u8 = &.{{}},\n", .{});
    }
    try state.genInstanceFields(dg, w);
    try status.genInstanceFields(dg, w);
    try systf.genInstanceFields(dg, w);
    try dg.print(w, "}};\n", .{});
    try state.genWorkFns(dg, w);
    try dg.genLayout(w);
    try dg.print(w, "{s}", .{derive_buf.written()});
    try dg.genCheckShape(w);
    try dg.genCheckCard(w);
    try dg.genCheckRange(w);
}

/// `checkShape`, §3.4: the first shape parameter (`Device.shapes`) the card
/// (after `derive`) sets to another value than the one this device was laid
/// out for, or null (the old `card_checks.zig`). Only when one exists.
fn genCheckShape(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const d = dg.device;
    var body: std.Io.Writer.Allocating = .init(dg.arena);
    const b = &body.writer;
    for (d.shapes.items) |p| {
        const k = @backingInt(p);
        assert(k < d.params.len);
        const name = dg.paramName(k);
        const id = Ident{ .name = name };
        switch (dg.ip.indexToKey(d.params.items(.default)[k])) {
            .float => |x| try dg.print(b, "    if (model.{f} != {f}) return \"{f}\";\n", .{ id, Real{ .x = x }, std.zig.fmtString(name) }),
            .int => |i| switch (i.storage) {
                .small => |v| try dg.print(b, "    if (model.{f} != {d}) return \"{f}\";\n", .{ id, v, std.zig.fmtString(name) }),
                .big => continue, // a wide constant: no row compares it (`genModel` refuses it)
            },
            .str => |t| try dg.print(b, "    if (!std.mem.eql(u8, model.{f}, \"{f}\")) return \"{f}\";\n", .{ id, std.zig.fmtString(dg.ip.stringToSlice(t)), std.zig.fmtString(name) }),
            else => continue, // else: a default `derive` computes, which elaboration did not lay out by
        }
    }
    if (body.written().len == 0) return;
    try dg.print(w, "\n/// §3.4 the first shape parameter the card moves off the value this\n/// device was laid out for, or null.\npub fn checkShape(model: *const Model) ?[]const u8 {{\n{s}    return null;\n}}\n", .{body.written()});
}

/// `checkCard`, §9.18 Table 9-29: the first system parameter value the card
/// (after `derive`) puts outside its domain (`Device.card_checks`), or null
/// (the old `card_checks.zig`). Each value is rendered over `Model` on a
/// value-only family. Only when one exists.
fn genCheckCard(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const c = dg.device.card_checks.slice();
    if (c.len == 0) return;
    var body: std.Io.Writer.Allocating = .init(dg.arena);
    const b = &body.writer;
    var f: Function = .{ .dg = dg, .w = b };
    for (c.items(.name), c.items(.kind), c.items(.value)) |n, kind, v| {
        try dg.print(b, "\n    {{", .{});
        f.indent = 2;
        _ = try f.genTree(v);
        try dg.print(b, "\n        const v: f64 = ", .{});
        try f.valueOf(v);
        try dg.print(b, ";\n        if (!({s})) return \"{f}\";\n    }}", .{ switch (kind) {
            .angle => "v >= 0.0 and v < 360.0",
            .hflip, .vflip => "v == 1.0 or v == -1.0",
            .mfactor => "v > 0.0",
        }, std.zig.fmtString(dg.ip.stringToSlice(n)) });
    }
    const text = body.written();
    try dg.print(w, "\n/// §9.18 Table 9-29 the first system parameter the card puts outside its\n/// domain, or null.\npub fn checkCard({s}: *const Model) ?[]const u8 {{{s}{s}\n    return null;\n}}\n", .{
        if (namesIdent(text, "model")) "model" else "_",
        if (namesIdent(text, "S")) "\n    const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});" else "",
        text,
    });
}

/// `checkRange`, §3.4.2: the first card parameter the card (after `derive`)
/// puts outside its declared ranges, or null: out when no `from` row admits
/// the value or an `exclude` row does (the old `card_checks.zig`). A bound
/// that reads the card (`from (a:inf)`, `Range.lo_ref`) is evaluated over
/// the final card, rendered on a value-only family as `checkCard`'s values
/// are. Only when a parameter has a numeric range.
fn genCheckRange(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const d = dg.device;
    var body: std.Io.Writer.Allocating = .init(dg.arena);
    const b = &body.writer;
    var f: Function = .{ .dg = dg, .w = b };
    f.indent = 2;
    for (d.params.items(.local), d.params.items(.ty), 0..) |local, ty, k| {
        // ponytail: a string parameter's ranges (§3.4.6) are not checked
        // here; Sema judges the default, the card's would need the set.
        if (local or ty == .string) continue;
        const rows = d.paramRanges(@fromBackingInt(@intCast(k)));
        if (rows.len == 0) continue;
        const strings = for (rows) |r| {
            if (r.strings) break true;
        } else false;
        if (strings) continue;
        // A bound with neither a literal nor a card expression (one Sema
        // could not lower alone): a `from` row with one may admit any
        // value, so the parameter goes unchecked; an `exclude` row with one
        // excludes nothing known.
        const open = for (rows) |r| {
            if (!r.exclude and !bounded(r)) break true;
        } else false;
        if (open) continue;
        var froms: u32 = 0;
        var excludes: u32 = 0;
        for (rows) |r| {
            froms += @intFromBool(!r.exclude);
            excludes += @intFromBool(r.exclude and bounded(r));
        }
        if (froms == 0 and excludes == 0) continue;
        const name = dg.paramName(@intCast(k));
        try dg.print(b, "    {{", .{});
        var refs: std.ArrayList(Air.Inst.Ref) = .empty;
        for (rows) |r| if (bounded(r)) try refs.appendSlice(dg.arena, &.{ r.lo_ref, r.hi_ref });
        _ = try f.genTrees(refs.items);
        try dg.print(b, "\n        const v: f64 = {s}model.{f}{s};\n        if (", .{ if (ty == .integer) "@floatFromInt(" else "", Ident{ .name = name }, if (ty == .integer) ")" else "" });
        if (froms != 0) {
            try dg.print(b, "!(", .{});
            var first = true;
            for (rows) |r| if (!r.exclude) {
                try dg.print(b, "{s}", .{if (first) "" else " or "});
                try rangeTest(&f, r);
                first = false;
            };
            try dg.print(b, ")", .{});
        } else try dg.print(b, "false", .{});
        for (rows) |r| if (r.exclude and bounded(r)) {
            try dg.print(b, " or ", .{});
            try rangeTest(&f, r);
        };
        try dg.print(b, ") return \"{f}\";\n    }}\n", .{std.zig.fmtString(name)});
    }
    const text = body.written();
    if (text.len == 0) return;
    try dg.print(w, "\n/// §3.4.2 the first card parameter outside its ranges, or null.\npub fn checkRange(model: *const Model) ?[]const u8 {{{s}\n{s}    return null;\n}}\n", .{
        if (namesIdent(text, "S")) "\n    const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});" else "",
        text,
    });
}

/// Whether range row `r` has both bounds, each a literal or a card expression.
fn bounded(r: Device.Range) bool {
    return (r.lo != null or r.lo_ref != .none) and (r.hi != null or r.hi_ref != .none);
}

/// `(lo < v and v <= hi)`-style membership of `v` in range row `r`, a
/// bound read from the card (`lo_ref`) as `f` renders it.
fn rangeTest(f: *Function, r: Device.Range) Error!void {
    assert(!r.strings and bounded(r));
    try f.print("(v {s} ", .{if (r.lo_closed) ">=" else ">"});
    if (r.lo) |lo| try f.print("{f}", .{Real{ .x = lo }}) else try f.valueOf(r.lo_ref);
    try f.print(" and v {s} ", .{if (r.hi_closed) "<=" else "<"});
    if (r.hi) |hi| try f.print("{f}", .{Real{ .x = hi }}) else try f.valueOf(r.hi_ref);
    try f.print(")", .{});
}

/// K6: adds a field of `bytes` to struct `s`.
pub fn lay(dg: *DeclGen, s: Struct, bytes: u64) void {
    assert(bytes != 0);
    assert(bytes % 4 == 0 or bytes < 8);
    dg.layout[@backingInt(s)].bytes += bytes;
}

/// K6: adds `n` slice fields to struct `s`.
pub fn laySlices(dg: *DeclGen, s: Struct, n: u32) void {
    assert(n != 0);
    assert(n <= 3);
    dg.layout[@backingInt(s)].slices += n;
}

/// K6: adds a field typed by another table's text `ty` to struct `s`.
pub fn layTerm(dg: *DeclGen, s: Struct, ty: []const u8) Error!void {
    assert(ty.len != 0);
    assert(std.mem.indexOfScalar(u8, ty, '\n') == null);
    try dg.layout[@backingInt(s)].terms.append(dg.arena, ty);
}

/// K6: asserts `Model`'s and `Instance`'s sizes against the fields codegen
/// laid out, so a field whose width changes without its table fails the
/// device's build. Every field's size is a multiple of its alignment, and
/// Zig orders an auto-layout struct by alignment, so the only padding is
/// at the end, to `f64`'s alignment (each struct holds an `f64`).
fn genLayout(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    assert(dg.layout[0].bytes >= 8 and dg.layout[1].bytes >= 8);
    try dg.print(w, "\n// K6: the sizes codegen laid out.\ncomptime {{\n", .{});
    for (dg.layout, [2][]const u8{ "Model", "Instance" }) |l, name| {
        try dg.print(w, "    std.debug.assert(@sizeOf({s}) == std.mem.alignForward(usize, {d}", .{ name, l.bytes });
        if (l.slices != 0) try dg.print(w, " + {d} * @sizeOf([]const u8)", .{l.slices});
        for (l.terms.items) |t| try dg.print(w, " + @sizeOf({s})", .{t});
        try dg.print(w, ", @alignOf(f64)));\n", .{});
    }
    try dg.print(w, "}}\n", .{});
}

/// Numbers `given_bit`: each parameter the body reads through
/// `$param_given`, or whose default `derive` computes, in card order.
fn givenBits(dg: *DeclGen) Error!void {
    const d = dg.device;
    const asked = try dg.arena.alloc(bool, d.params.len);
    @memset(asked, false);
    const tags = dg.air.instructions.items(.tag);
    const datas = dg.air.instructions.items(.data);
    for (tags, datas) |tag, data| {
        if (tag != .call) continue;
        const x = dg.air.extraData(Air.Call, data.ty_pl.payload);
        if (x.data.callee != @backingInt(SysFn.Tag.@"$param_given") or x.data.args_len != 1) continue;
        const arg: Air.Inst.Ref = @fromBackingInt(dg.air.extra[x.end]);
        const i = arg.toIndex() orelse continue;
        if (tags[@backingInt(i)] == .arg) asked[datas[@backingInt(i)].ty_index.index] = true;
    }
    // `derive` marks an alias's original given.
    for (d.aliases.items(.param)) |p| asked[@backingInt(p)] = true;
    dg.given_bit = try dg.arena.alloc(u32, d.params.len);
    var next: u32 = 0;
    for (dg.given_bit, asked, d.params.items(.derive), d.params.items(.local)) |*b, a, der, loc| {
        b.* = no_bit;
        if (!a and (der == .none or loc)) continue;
        b.* = next;
        next += 1;
    }
    dg.alias_bit = next;
}

/// `Model.given__`, `given_params` and `setGiven`: §9.19 which card entries
/// the host named (the old device's names and layout).
fn genGiven(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    var n: u32 = @intCast(dg.device.aliases.len);
    for (dg.given_bit) |b| n += @intFromBool(b != no_bit);
    if (n == 0) return;
    assert(dg.alias_bit + dg.device.aliases.len == n);
    try dg.layTerm(.model, try std.fmt.allocPrint(dg.arena, "std.StaticBitSet({d})", .{n}));
    try dg.print(w, "    /// §9.19 bit k: the host's card named `given_params[k]` (`setGiven`).\n    given__: std.StaticBitSet({d}) = .empty,\n    pub const given_params = [_][]const u8{{", .{n});
    for (dg.given_bit, dg.device.params.items(.name)) |b, name| if (b != no_bit) try dg.print(w, " \"{f}\",", .{Ident{ .name = dg.ip.stringToSlice(name) }});
    for (dg.device.aliases.items(.name)) |name| try dg.print(w, " \"{f}\",", .{Ident{ .name = dg.ip.stringToSlice(name) }});
    try dg.print(w,
        \\ }};
        \\    /// Marks field `name` given; a name without a bit is a no-op.
        \\    pub fn setGiven(model: *Model, name: []const u8) void {{
        \\        for (given_params, 0..) |g, k| if (std.mem.eql(u8, g, name)) return model.given__.set(k);
        \\    }}
        \\
    , .{});
}

/// The local rows with a `derive`, each after every such row its
/// expression reads (Kahn's order; card order among the ready ones). In
/// `dg.arena`. Asserts the reads have no cycle (Sema derives a row only
/// from rows that already have values).
fn localDeriveOrder(dg: *DeclGen) Error![]const u32 {
    const d = dg.device;
    const n = d.params.len;
    const derive = d.params.items(.derive);
    const local = d.params.items(.local);
    const derived = try dg.arena.alloc(bool, n);
    for (derived, derive, local) |*x, der, loc| x.* = loc and der != .none;
    // reads[k]: the derived local rows row k's expression reads.
    const reads = try dg.arena.alloc([]const u32, n);
    const pending = try dg.arena.alloc(u32, n);
    const seen = try dg.arena.alloc(bool, dg.air.instructions.len);
    const rows = try dg.arena.alloc(bool, n);
    for (reads, pending, derive, derived) |*r, *p, der, is| {
        r.* = &.{};
        p.* = 0;
        if (!is) continue;
        @memset(seen, false);
        @memset(rows, false);
        if (der.toIndex()) |root| dg.rowsRead(root, seen, rows);
        var list: std.ArrayList(u32) = .empty;
        for (rows, derived, 0..) |read, other, j| if (read and other) try list.append(dg.arena, @intCast(j));
        r.* = list.items;
        p.* = @intCast(list.items.len);
    }
    var order: std.ArrayList(u32) = .empty;
    const done = try dg.arena.alloc(bool, n);
    @memset(done, false);
    // Each pass places at least one row, or the reads have a cycle.
    var left: usize = std.mem.count(bool, derived, &.{true});
    while (left > 0) {
        var placed = false;
        for (0..n) |k| {
            if (!derived[k] or done[k] or pending[k] != 0) continue;
            done[k] = true;
            placed = true;
            left -= 1;
            try order.append(dg.arena, @intCast(k));
            for (0..n) |j| if (derived[j] and !done[j]) for (reads[j]) |r| {
                if (r == k) pending[j] -= 1;
            };
        }
        assert(placed); // no cycle
    }
    return order.items;
}

/// Marks in `rows` every card row (`arg`) the tree at `i` reads, as
/// `Function.genTree` walks it; `seen` dedups instructions.
fn rowsRead(dg: *DeclGen, i: Air.Inst.Index, seen: []bool, rows: []bool) void {
    const idx = @backingInt(i);
    if (seen[idx]) return;
    seen[idx] = true;
    const air = dg.air;
    const tag = air.instructions.items(.tag)[idx];
    const data = air.instructions.items(.data)[idx];
    if (tag == .arg) {
        rows[data.ty_index.index] = true;
        return;
    }
    if (tag == .block) {
        const x = air.extraData(Air.Block, data.ty_pl.payload);
        for (air.body(x.end, x.data.body_len)) |bi| dg.rowsRead(bi, seen, rows);
        return;
    }
    const operands = Lanes.operands(air.*, tag, data, .core, dg.ip);
    for (operands.slice()) |o| if (o.toIndex()) |oi| dg.rowsRead(oi, seen, rows);
    if (tag == .cond_br) {
        const x = air.extraData(Air.CondBr, data.pl_op.payload);
        for (air.body(x.end, x.data.then_body_len)) |bi| dg.rowsRead(bi, seen, rows);
        for (air.body(x.end + x.data.then_body_len, x.data.else_body_len)) |bi| dg.rowsRead(bi, seen, rows);
    }
}

/// Row `n`'s folded default `def` as a Zig literal: a real, a §3.4.6
/// string's text or an integer.
fn literal(dg: *DeclGen, w: *std.Io.Writer, n: InternPool.String, def: InternPool.Index) Error!void {
    switch (dg.ip.indexToKey(def)) {
        .float => |x| try dg.print(w, "{f}", .{Real{ .x = x }}),
        .str => |t| try dg.print(w, "\"{f}\"", .{std.zig.fmtString(dg.ip.stringToSlice(t))}),
        .int => |i| switch (i.storage) {
            .small => |s| try dg.print(w, "{d}", .{s}),
            .big => return dg.fail("parameter `{s}` wider than 64 bits", .{dg.ip.stringToSlice(n)}),
        },
        else => return dg.fail("parameter `{s}` is not a number", .{dg.ip.stringToSlice(n)}), // else: a string, an array or an aggregate
    }
}

/// `derive`: each host-settable 32-bit `integer` parameter's low 32 bits
/// (§3.4.1: the host writes an `i64`), then each default that reads another
/// parameter (§6.3.4), in card order, unless the card named it. A row that
/// is no card value (`Param.local`) takes its own value whatever the host
/// wrote, as the old device's `derive` gives it.
fn genDerive(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const d = dg.device;
    const card_knots = noise.hasCardKnots(dg);
    var any = card_knots or d.aliases.len != 0;
    for (d.params.items(.local), d.params.items(.default), d.params.items(.derive), d.params.items(.int32)) |loc, def, der, i32_row|
        any = any or loc or der != .none or needsTrunc32(dg, loc, def, i32_row);
    if (!any) return;
    var body: std.Io.Writer.Allocating = .init(dg.arena);
    var f: Function = .{ .dg = dg, .w = &body.writer };
    // §3.4.7 a card value written through an alias is its original's, and
    // names it given (the old `derive`: aliases first).
    for (d.aliases.items(.name), d.aliases.items(.param), 0..) |n, p, k| {
        const orig = Ident{ .name = dg.paramName(@backingInt(p)) };
        try dg.print(&body.writer, "\n    if (model.given__.isSet({d})) {{\n        model.{f} = model.{f};\n        model.given__.set({d});\n    }}", .{ dg.alias_bit + k, orig, Ident{ .name = dg.ip.stringToSlice(n) }, dg.given_bit[@backingInt(p)] });
    }
    for (d.params.items(.name), d.params.items(.local), d.params.items(.default), d.params.items(.int32)) |n, loc, def, i32_row| {
        if (!needsTrunc32(dg, loc, def, i32_row)) continue;
        const name = Ident{ .name = dg.ip.stringToSlice(n) };
        try dg.print(&body.writer, "\n    model.{f} = @as(i32, @truncate(model.{f}));", .{ name, name });
    }
    // §3.4.5 a `localparam`, and a flattened child's row, is no card value:
    // whatever a host wrote there, its own value replaces it, the constant
    // ones first, since a derived row may read one after it in card order
    // (a defparam's right-hand side in a later instance).
    for (d.params.items(.name), d.params.items(.derive), d.params.items(.local), d.params.items(.default)) |n, der, loc, def| {
        if (!loc or der != .none) continue;
        try dg.print(&body.writer, "\n    model.{f} = ", .{Ident{ .name = dg.ip.stringToSlice(n) }});
        try dg.literal(&body.writer, n, def);
        try dg.print(&body.writer, ";", .{});
    }
    // Then the derived ones, each after every local row its expression reads
    // (a defparam's chain may run against card order), then the card's.
    for (try dg.localDeriveOrder()) |k| {
        const der = d.params.items(.derive)[k];
        try dg.print(&body.writer, "\n    {{", .{});
        f.indent = 2;
        _ = try f.genTree(der);
        try dg.print(&body.writer, "\n        model.{f} = ", .{Ident{ .name = dg.ip.stringToSlice(d.params.items(.name)[k]) }});
        try f.valueOf(der);
        try dg.print(&body.writer, ";\n    }}", .{});
    }
    for (d.params.items(.name), d.params.items(.derive), d.params.items(.local), dg.given_bit) |n, der, loc, bit| {
        const name = Ident{ .name = dg.ip.stringToSlice(n) };
        if (der == .none or loc) continue;
        try dg.print(&body.writer, "\n    if (!model.given__.isSet({d})) {{", .{bit});
        f.indent = 2;
        _ = try f.genTree(der);
        try dg.print(&body.writer, "\n        model.{f} = ", .{name});
        try f.valueOf(der);
        try dg.print(&body.writer, ";\n    }}", .{});
    }
    // §4.6.4.3 last, so a knot naming a derived parameter reads its derived value.
    if (card_knots) try dg.print(&body.writer, "\n    model.noise_table_points__ = noiseTablePoints(model);", .{});

    try dg.print(w, "\n/// §3.4.1 each `integer` parameter's low 32 bits; §6.3.4 each default\n/// over other parameters, unless the card named it.\npub fn derive(comptime S: type, model: *Model) void {{{s}{s}\n}}\n", .{ if (namesIdent(body.written(), "S")) "" else "\n    _ = S;", body.written() });
}

/// Whether a card row needs §3.4.1 32-bit truncation in `derive`: a
/// `localparam` is never host-written, a wide (64-bit) constant keeps all
/// its bits (§3.4.1, §9.4.3), and so does an untyped parameter's card value
/// (`int32`: VD-089, `clog2_inferred_parameter_width.va`'s 2^33).
fn needsTrunc32(dg: *const DeclGen, local: bool, def: InternPool.Index, int32: bool) bool {
    if (local or !int32) return false;
    return switch (dg.ip.indexToKey(def)) {
        .int => |i| i.storage == .small and std.math.cast(i32, i.storage.small) != null,
        else => false, // else: no other instruction has what `needsTrunc32` looks for
    };
}

/// Whether Zig text `text` spells identifier `id` as a whole token.
pub fn namesIdent(text: []const u8, id: []const u8) bool {
    var at: usize = 0;
    // Each pass moves `at` past one occurrence.
    while (std.mem.findPos(u8, text, at, id)) |k| : (at = k + id.len) {
        const before = k == 0 or !isIdentByte(text[k - 1]);
        const after = k + id.len == text.len or !isIdentByte(text[k + id.len]);
        if (before and after) return true;
    }
    return false;
}

fn isIdentByte(c: u8) bool {
    return std.ascii.isAlphanumeric(c) or c == '_' or c == '@';
}

test namesIdent {
    try std.testing.expect(namesIdent("S.con(1)", "S"));
    try std.testing.expect(namesIdent("F.zTo(S, 0x3, v)", "S"));
    try std.testing.expect(!namesIdent("model.Sx = @as(i64, 1)", "S"));
    try std.testing.expect(!namesIdent("", "S"));
}

/// The lane tables (`deriv_reads`, `jac_pattern`) and, with a charge site,
/// the §5.6.1.2 charge sites (`n_q`, `q_stamps`, `q_site_pattern`).
fn genTables(dg: *DeclGen, w: *std.Io.Writer, p: stamps.Plan) Error!void {
    const d = dg.device;
    const mw = dg.live.mw;
    assert(p.mw == mw and dg.ddx_reads.len == mw);
    const all = try dg.arena.dupe(u64, dg.ddx_reads);
    for (0..p.pattern.len / mw) |r| for (all, p.row(@intCast(r)).words) |*x, y| {
        x.* |= y;
    };
    for (d.charge_sites.items(.slot)) |slot| for (all, dg.live.mask(@backingInt(slot)).words) |*x, y| {
        x.* |= y;
    };
    // `contract.derivReads`: outside the mask a row may move only by its
    // `jac_const` entry (bench/gates.zig `narrowAssert`, the old differential
    // gate's `checkAffine`). An unknown read only through a comparison (§5.6.5 a
    // switch's condition, §5.10.3 an event's) or an integer conversion moves
    // a row with no derivative lane, so every probe `core` reads keeps its
    // lane, as the old backend did (`renderValue`, `plan/jac.zig`).
    for (all, dg.probe_reads) |*x, y| x.* |= y;
    // `contract.MaskOf(n_u)`: `u64` up to 64 unknowns, `u<n_u>` past them.
    const ty = @max(64, dg.nU());
    try dg.print(w, "\n/// The unknowns whose derivative lane the device reads.\npub const deriv_reads: u{d} = 0x{f};\n/// The lanes a §4.5.14 `ddx` reads.\npub const ddx_reads: u{d} = 0x{f};\n", .{ ty, Lanes.Mask{ .words = all }, ty, Lanes.Mask{ .words = dg.ddx_reads } });
    try dg.print(w, "/// §5.6 bit `c` of row `r`: d eval[r] / d x[c] may be nonzero.\npub const jac_pattern = [n_u]u{d}{{", .{ty});
    for (0..p.pattern.len / mw) |r| try dg.print(w, " 0x{f},", .{p.row(@intCast(r))});
    try dg.print(w, " }};\n", .{});

    // Switch Q6: the charge family only with a charge site.
    if (d.charge_sites.len == 0) return;
    try dg.print(w, "/// §5.6.1.2 the charge sites `q` returns.\npub const n_q: usize = {d};\n", .{d.charge_sites.len});
    try dg.print(w, "pub const q_site_pattern = [n_q]u{d}{{", .{ty});
    for (d.charge_sites.items(.slot)) |slot| try dg.print(w, " 0x{f},", .{dg.live.mask(@backingInt(slot))});
    try dg.print(w, " }};\n", .{});
    try dg.print(w, "pub const q_stamps = [_]contract.QStamp(U){{\n", .{});
    for (p.q) |s| try dg.print(w, "    .{{ .site = {d}, .row = .{f}, .sign = {f} }},\n", .{ s.site, Ident{ .name = dg.nodeName(s.row) }, Real{ .x = s.sign } });
    try dg.print(w, "}};\n", .{});
}

/// The tables a host reads by name (`lib/std/contract`): §3.6.1.2 `u_abstol`,
/// §3.6.3.2 `u_nodeset`, VerA's `q_lte` and §2.9.2 `decl_meta`, in the old
/// backend's spelling (`codegen/device/codegen/unknowns.zig`, `dispatch_q.zig`).
/// The last three only when a row says something the default does not.
fn genHostTables(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const d = dg.device;
    assert(dg.nU() >= d.nodes.len);
    try dg.print(w, "/// §3.6.1.2 `abstol` per unknown.\npub const u_abstol = [n_u]f64{{", .{});
    for (d.nodes.items(.abstol)) |a| try dg.print(w, " {f},", .{Real{ .x = a }});
    // `stamps.unknowns`' branch currents: annex D's `Current` 1e-12.
    for (d.nodes.len..dg.nU()) |_| try dg.print(w, " 1e-12,", .{});
    try dg.print(w, " }};\n", .{});
    // A §5.4.2 branch flow, a §5.4.3 port flow, a §1.3.4.2 flow-only net and
    // `stamps.unknowns`' branch currents are `.current`; only when one is
    // (the old `unknowns.zig`).
    var flows = dg.nU() > d.nodes.len;
    for (d.nodes.items(.kind), d.nodes.items(.flow_net)) |kind, fo| flows = flows or isFlow(kind, fo);
    if (flows) {
        try dg.print(w, "/// Per unknown: a node potential or a branch flow.\npub const u_kinds = [n_u]contract.UnknownKind{{", .{});
        for (d.nodes.items(.kind), d.nodes.items(.flow_net)) |kind, fo| try dg.print(w, " .{s},", .{if (isFlow(kind, fo)) "current" else "voltage"});
        for (d.nodes.len..dg.nU()) |_| try dg.print(w, " .current,", .{});
        try dg.print(w, " }};\n", .{});
    }
    if (d.nodesets.len != 0) {
        const set = try dg.arena.alloc(?f64, dg.nU());
        @memset(set, null);
        // §3.6.3.2 conflicting initializers race: the last row wins.
        for (d.nodesets.items(.node), d.nodesets.items(.value)) |n, v| set[@backingInt(n)] = v;
        try dg.print(w, "/// §3.6.3.2 nodeset: the initial guess per unknown.\npub const u_nodeset = [n_u]?f64{{", .{});
        for (set) |v| if (v) |x| try dg.print(w, " {f},", .{Real{ .x = x }}) else try dg.print(w, " null,", .{});
        try dg.print(w, " }};\n", .{});
    }
    if (std.mem.findScalar(bool, d.charge_sites.items(.lte), false) != null) {
        try dg.print(w, "/// The charge sites in the host's truncation-error check (`vera_lte`).\npub const q_lte = [n_q]bool{{", .{});
        for (d.charge_sites.items(.lte)) |l| try dg.print(w, " {},", .{l});
        try dg.print(w, " }};\n", .{});
    }
    if (d.decl_meta.len == 0) return;
    try dg.print(w, "/// §2.9.2 `desc`/`units` of the module's own declarations.\npub const decl_meta = [_]contract.DeclMeta{{\n", .{});
    for (d.decl_meta.items(.kind), d.decl_meta.items(.name), d.decl_meta.items(.desc), d.decl_meta.items(.units)) |kind, name, desc, units| {
        try dg.print(w, "    .{{ .kind = .{t}, .name = \"{f}\"", .{ kind, std.zig.fmtString(dg.ip.stringToSlice(name)) });
        if (desc != .empty) try dg.print(w, ", .desc = \"{f}\"", .{std.zig.fmtString(dg.ip.stringToSlice(desc))});
        if (units != .empty) try dg.print(w, ", .units = \"{f}\"", .{std.zig.fmtString(dg.ip.stringToSlice(units))});
        try dg.print(w, " }},\n", .{});
    }
    try dg.print(w, "}};\n", .{});
}

/// Whether an unknown of `kind` carries a flow (`u_kinds`' `.current`).
fn isFlow(kind: Device.Node.Kind, flow_net: bool) bool {
    return switch (kind) {
        .net => flow_net,
        .branch_flow, .port_flow => true,
        .op_state => false,
    };
}

/// `Core(S)`, `core` and its entry `run`: a versioned unit when the verdict
/// rates every root `.optimized` (§11.9: the box checked, then the
/// fast-math body, else the strict body).
fn genCore(dg: *DeclGen, w: *std.Io.Writer, uses: Function.Uses, body: []const u8) Error!void {
    const d = dg.device;
    // The fields typed over `S`: an integer held value is an `i64`.
    var reals = d.charge_sites.len;
    for (dg.held_field, 0..) |h, i| {
        const real = h != null and dg.air.instructions.items(.data)[i].ty == InternPool.Index.real_type;
        // A patched array with no store site carries no field.
        const fields: usize = if (dg.held_sites[i]) |sites| sites.len else if (state.isWork(dg, i)) 0 else 1;
        reals += @intFromBool(real and fields != 0);
    }
    for (d.contributions.items(.resist)) |slot| reals += @intFromBool(dg.live.assigned[@backingInt(slot)]);
    for (dg.switch_flag) |on| reals += @intFromBool(on);
    reals += d.limit_slots.len + dg.op_sites.len + dg.path_sites.len + limit.coreReals(dg);
    for (d.output_vars.items(.slot)) |slot| reals += @intFromBool(dg.outputType(slot) == .real);
    if (dg.options.vpi_contribs) reals += vpi.coreReals(dg);
    try dg.print(w, "\nfn Core(comptime S: type) type {{\n    {s}return struct {{", .{if (reals == 0) "_ = S;\n    " else ""});
    for (d.contributions.items(.resist), 0..) |slot, k| if (dg.live.assigned[@backingInt(slot)]) try dg.print(w, " r{d}: F.zOf(S, 0x{f}),", .{ k, dg.live.mask(@backingInt(slot)) });
    for (d.contributions.items(.wrote), dg.switch_flag, 0..) |slot, on, k| if (on) try dg.print(w, " w{d}: F.zOf(S, 0x{f}),", .{ k, dg.live.mask(@backingInt(slot)) });
    for (d.charge_sites.items(.slot), 0..) |slot, k| try dg.print(w, " c{d}: F.zOf(S, 0x{f}),", .{ k, dg.live.mask(@backingInt(slot)) });
    if (dg.options.vpi_contribs) try vpi.genCoreFields(dg, w);
    for (dg.held_field, 0..) |h, i| if (h != null) {
        if (dg.held_sites[i]) |sites| {
            const ty = dg.air.instructions.items(.data)[i].ty;
            for (0..sites.len) |j| {
                try dg.print(w, " h{0d}_w{1d}: bool, h{0d}_k{1d}: i64, h{0d}_v{1d}: ", .{ i, j });
                if (ty == InternPool.Index.real_type) try dg.print(w, "F.zOf(S, 0x{f}),", .{dg.live.mask(@intCast(i))}) else try dg.print(w, "i64,", .{});
            }
            continue;
        }
        // A work array is its `Instance` field (`state.isWork`).
        if (state.isWork(dg, i)) continue;
        // A held array returns whole: one `[n]` field.
        try dg.print(w, " h{d}: ", .{i});
        if (state.arrayLen(dg, i)) |n| try dg.print(w, "[{d}]", .{n});
        const ty = dg.air.instructions.items(.data)[i].ty;
        if (ty == InternPool.Index.real_type) try dg.print(w, "F.zOf(S, 0x{f}),", .{dg.live.mask(@intCast(i))}) else if (ty == InternPool.Index.string_type) try dg.print(w, "[]const u8,", .{}) else try dg.print(w, "i64,", .{});
    };
    for (d.limit_slots.items(.slot), 0..) |slot, k| try dg.print(w, " l{d}: F.zOf(S, 0x{f}),", .{ k, dg.live.mask(@backingInt(slot)) });
    try limit.genCoreFields(dg, w);
    try ops.genCoreFields(dg, w);
    try paths.genCoreFields(dg, w);
    try status.genCoreFields(dg, w);
    try random.genCoreFields(dg, w);
    for (d.output_vars.items(.slot), 0..) |slot, k| switch (dg.outputType(slot)) {
        .real => try dg.print(w, " ov{d}: F.zOf(S, 0x{f}),", .{ k, dg.live.mask(@backingInt(slot)) }),
        .int => try dg.print(w, " ov{d}: i64,", .{k}),
        .other => {},
    };
    try dg.print(w, " }};\n}}\n", .{});
    // §9.21.1 every evaluation starts from the snapshots an accepted point kept.
    const tables = dg.table_len.len != 0;
    var decls: std.Io.Writer.Allocating = .init(dg.arena);
    try ops.genDecls(dg, &decls.writer);
    try paths.genDecls(dg, &decls.writer);
    try status.genDecls(dg, &decls.writer);
    try random.genDecls(dg, &decls.writer);
    // `noalias` (K4): `model` and `inst` are distinct objects the host owns,
    // and nothing else the body reaches points into them, so LLVM may keep a
    // parameter load in a register across a store through `inst` (a table
    // snapshot, a held array). Same arithmetic, same bits.
    // CP4: a forgotten `setup` panics where the contract's checks are on.
    const su = setup.declared(dg);
    try dg.print(w, "\n/// The whole analog body, once per evaluation.\nfn core(comptime S: type, comptime mode: std.builtin.FloatMode, {s}: D.zX(S), noalias {s}: *const Model, noalias {s}: InstancePtr, {s}: contract.SimState) Core(S) {{\n    @setFloatMode(mode);{s}{s}{s}{s}\n}}\n", .{
        if (uses.x) "x" else "_",
        if (uses.model or su) "model" else "_",
        if (uses.inst or tables or random.hasInternal(dg)) "inst" else "_",
        if (uses.sim) "sim" else "_",
        if (su) "\n    if (std.debug.runtime_safety and contract.validating) std.debug.assert(model.su_ok);" else "",
        if (tables) "\n    inst.table_ready = inst.table_kept;" else "",
        decls.written(),
        body,
    });
    const guards_opt = dg.guards;
    const checked = if (guards_opt) |g| g.len != 0 else false;
    try dg.print(w, "\nfn run(comptime S: type, x: *const [n_u]S.V, xs: D.zX(S), noalias model: *const Model, noalias inst: InstancePtr, sim: contract.SimState) Core(S) {{\n{s}", .{if (guards_opt != null) "" else "    _ = x;\n"});
    if (guards_opt) |guards| {
        if (!checked) {
            // An `.optimized` unit proven on the whole line needs no check.
            try dg.print(w, "    return fast(S, x, xs, model, inst, sim);\n}}\n{s}", .{fast});
            return;
        }
        // CP6: the card's half of the box is `setup`'s, one bit per card.
        try dg.print(w, "    if (({s}", .{if (setup.cardGuards(guards)) "model.su.box" else ""});
        var k: usize = @intFromBool(setup.cardGuards(guards));
        for (guards) |g| {
            if (g.leaf != .probe) continue;
            if (k != 0) try dg.print(w, " & ", .{});
            k += 1;
            try dg.guard(w, g);
        }
        assert(k != 0);
        try dg.print(w, ") != 0) return fast(S, x, xs, model, inst, sim);\n", .{});
    }
    // A versioned unit's strict body is the cold path, out of line, so the
    // fast body is laid out alone (`bench-fast`: inlined beside it, the
    // MOSFET ran at half speed).
    try dg.print(w, "    return @call(.{s}, core, .{{ S, .strict, xs, model, inst, sim }});\n}}\n", .{if (checked) "never_inline" else "always_inline"});
    if (checked) try dg.print(w, "{s}{s}", .{ fast, zin });
}

/// The guard box of the versioned unit, or null for one strict body: every
/// root's box when each is `.optimized`, since `core` is shared and
/// `.strict` absorbs (`Float.Mode.strictest`). Only a body that computes a
/// transcendental is versioned: `bench-fast` measured the fast body paying
/// for its entry check there (a diode's exp, an OTA's tanh) and losing to it
/// on polynomial bodies (a square-law MOSFET, abs).
// ponytail: one box for the whole core; per-root bodies (the old
// `plan/jobs.zig` slicing) let an `.optimized` root run fast beside a
// `.strict` one.
fn box(dg: *DeclGen) Error!?[]const Air.Float.Guard {
    if (dg.options.strict) return null;
    if (!versions(dg.air.*, dg.verdict)) return null;
    const v = dg.verdict.?;
    var guards: std.ArrayList(Air.Float.Guard) = .empty;
    for (v.modes, 0..) |mode, r| {
        assert(mode == .optimized);
        // CP6: the roots' boxes repeat a leaf's guard; test each once.
        for (v.box(r)) |g| {
            if (for (guards.items) |h| {
                if (std.meta.eql(g, h)) break true;
            } else false) continue;
            try guards.append(dg.arena, g);
        }
    }
    return guards.items;
}

/// Per instruction, whether its domain holds for every legal input (the
/// verdict's `safe`; null without a verdict or a proof).
fn safe(dg: *const DeclGen) ?[]const bool {
    const v = dg.verdict orelse return null;
    if (v.safe.len == 0) return null;
    assert(v.safe.len == dg.air.instructions.len);
    return v.safe;
}

/// Whether a device of `air` under `verdict` is versioned (unless the
/// options ask for strict): every root rated `.optimized`, and a
/// transcendental for fast-math to pay off on. Otherwise its versioned
/// text is its strict text, so a caller with both in mind builds one (F8).
pub fn versions(air: Air, verdict: ?*const Air.Float.Verdict) bool {
    const v = verdict orelse return false;
    if (v.modes.len == 0 or !transcendental(air)) return false;
    return std.mem.findScalar(Air.Float.Mode, v.modes, .strict) == null;
}

/// Writes guard `g`'s test, `zIn(<leaf>, lo, lo_open, hi, hi_open, nonzero)`.
pub fn guard(dg: *DeclGen, w: *std.Io.Writer, g: Air.Float.Guard) Error!void {
    try dg.print(w, "zIn(", .{});
    switch (g.leaf) {
        .probe => try dg.print(w, "x[{d}]", .{g.index}),
        .arg => {
            const name = Ident{ .name = dg.paramName(g.index) };
            if (dg.device.params.items(.ty)[g.index] == .integer) try dg.print(w, "@as(f64, @floatFromInt(model.{f}))", .{name}) else try dg.print(w, "model.{f}", .{name});
        },
    }
    try dg.print(w, ", {f}, {any}, {f}, {any}, {any})", .{ Real{ .x = g.iv.lo }, g.iv.lo_open, Real{ .x = g.iv.hi }, g.iv.hi_open, g.iv.nonzero });
}

/// Whether `air` computes a §4.3 transcendental (or §4.5.13 `limexp`, an
/// `exp`): the work fast-math's flags pay off on.
fn transcendental(air: Air) bool {
    for (air.instructions.items(.tag), air.instructions.items(.data)) |tag, data| switch (tag) {
        .exp, .expm1, .ln, .ln1p, .log10, .pow, .hypot, .sin, .cos, .tan, .asin, .acos, .atan, .atan2, .sinh, .cosh, .tanh, .asinh, .acosh, .atanh => return true,
        .call => if (air.extraData(Air.Call, data.ty_pl.payload).data.callee == @backingInt(SysFn.Tag.limexp)) return true,
        else => {}, // else: arithmetic, control and the rest of Table 4-14
    };
    return false;
}

/// `eval` over one `run`; with a charge site `q` over one, and `evalQ`,
/// both over one.
fn genEntries(dg: *DeclGen, w: *std.Io.Writer, p: stamps.Plan) Error!void {
    const d = dg.device;
    const st = status.hasStatus(dg);
    try dg.print(w, "\n/// §5.6 the resistive residual: KCL at every unknown.\npub fn eval(comptime S: type, x: *const [n_u]S.V, model: *const Model, inst: InstancePtr, sim: contract.SimState) contract.Rows(Self, S) {{\n", .{});
    // §9.7.3 a latched status (`status.hasStatus`): skip `run` once it is
    // set, then latch any `$fatal`/`$error` this evaluation newly reaches
    // and zero the rows it was about to stamp.
    if (st) try dg.print(w, "    if (inst.vera_status__ != 0) return D.zRowsZero(S);\n", .{});
    try dg.genRun(w, p, .eval);
    try dg.print(w, "    return res;\n}}\n", .{});
    // Switch Q6: `q` and `evalQ` only with a charge site; a host takes the
    // charge-free path by `@hasDecl(D, "q")`.
    if (d.charge_sites.len == 0) return;
    try dg.print(w, "\n/// §5.6.1.2 the charges, one per site.\npub fn q(comptime S: type, x: *const [n_u]S.V, model: *const Model, inst: InstancePtr, sim: contract.SimState) contract.Sites(Self, S) {{\n", .{});
    if (st) try dg.print(w, "    if (inst.vera_status__ != 0) return {f};\n", .{Sites{ .dg = dg, .zero = true }});
    try dg.print(w, "    const m = run(S, x, D.zProbe(S, x), model, inst, sim);\n", .{});
    if (st) try dg.print(w, "    inst.vera_status__ = m.st__;\n    inst.vera_status_args__ = m.sa__;\n    if (inst.vera_status__ != 0) return {f};\n", .{Sites{ .dg = dg, .zero = true }});
    try dg.print(w, "    return {f};\n}}\n", .{Sites{ .dg = dg, .zero = false }});
    // §5.6.1.2 `evalQ`: `eval`'s rows and `q`'s charges from ONE `run`, so
    // a host never pays two evaluations nor pairs rows and charges of two.
    try dg.print(w, "\n/// `eval` and `q` from one evaluation.\npub fn evalQ(comptime S: type, x: *const [n_u]S.V, model: *const Model, inst: InstancePtr, sim: contract.SimState) struct {{ res: contract.Rows(Self, S), q: contract.Sites(Self, S) }} {{\n", .{});
    if (st) try dg.print(w, "    if (inst.vera_status__ != 0) return .{{ .res = D.zRowsZero(S), .q = {f} }};\n", .{Sites{ .dg = dg, .zero = true }});
    try dg.genRun(w, p, .eval_q);
    try dg.print(w, "    return .{{ .res = res, .q = {f} }};\n}}\n", .{Sites{ .dg = dg, .zero = false }});
}

/// §4.5.7/§4.5.11/§4.5.12 `ac_dyn_slots` and `acDyn` (`contract.acDynSlots`):
/// every `jac_pattern` entry whose column a frequency-dependent operator
/// reads (a superset, which the contract allows), and the part of it that
/// flowed through one, from `run` over `K.ac.Ac` (the old backend's
/// spelling). None when the device has no such operator or latches a
/// status (`acDyn` is pure; ponytail: add the status path when one needs it).
/// The facts a host may take for speed, each a superset the contract
/// checks: `sim_reads` (`Lanes.simReads` over `core`), `jac_rows` (the
/// rows a stamp writes or the pattern holds live) and, with a charge site, `q_rows` and `q_pattern`
/// (each row's sites' masks), from `stamps.plan` (the old `jac_tables.zig`).
fn genFacts(dg: *DeclGen, w: *std.Io.Writer, p: stamps.Plan) Error!void {
    const sr = dg.live.simReads(dg.air.*, dg.ip);
    try dg.print(w, "\n/// What `eval`, `q` and `evalQ` read of `SimState`.\npub const sim_reads: contract.SimReads = .{{ .t = {}, .dt = {}, .iteration = {} }};\n", .{ sr.t, sr.dt, sr.iteration });
    const mw = dg.live.mw;
    const ty = @max(64, dg.nU());
    const rows = try dg.arena.alloc(u64, mw);
    @memset(rows, 0);
    for (p.stamps) |st| rows[st.row / 64] |= @as(u64, 1) << @intCast(st.row % 64);
    // A row a column of `jac_pattern` is live in is written (`rowMaskError`).
    for (0..p.pattern.len / mw) |r| if (!p.row(@intCast(r)).isZero()) {
        rows[r / 64] |= @as(u64, 1) << @intCast(r % 64);
    };
    try dg.print(w, "/// The rows `eval` writes.\npub const jac_rows: u{d} = 0x{f};\n", .{ ty, Lanes.Mask{ .words = rows } });
    if (dg.device.charge_sites.len == 0) return;
    @memset(rows, 0);
    const pattern = try dg.arena.alloc(u64, dg.nU() * mw);
    @memset(pattern, 0);
    const sites = dg.device.charge_sites.items(.slot);
    for (p.q) |q| {
        assert(q.row < dg.nU());
        rows[q.row / 64] |= @as(u64, 1) << @intCast(q.row % 64);
        for (pattern[q.row * mw ..][0..mw], dg.live.mask(@backingInt(sites[q.site])).words) |*o, m| o.* |= m;
    }
    try dg.print(w, "/// The rows `q` writes.\npub const q_rows: u{d} = 0x{f};\n/// §5.6.1.2 bit `c` of row `r`: d q[r] / d x[c] may be nonzero.\npub const q_pattern = [n_u]u{d}{{", .{ ty, Lanes.Mask{ .words = rows }, ty });
    for (0..dg.nU()) |r| try dg.print(w, " 0x{f},", .{Lanes.Mask{ .words = pattern[r * mw ..][0..mw] }});
    try dg.print(w, " }};\n", .{});
}

/// §3.2.1 `op_vars` and `opVars`: the output variables a host reports
/// (`Device.output_vars`, a number each), and their values at the end of
/// `core` at `x` (the old `opvars.zig`). `S.V` is `f64`: a host's scalar
/// family. Only when one exists.
fn genOpVars(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const o = dg.device.output_vars.slice();
    var names: std.Io.Writer.Allocating = .init(dg.arena);
    var vals: std.Io.Writer.Allocating = .init(dg.arena);
    for (o.items(.name), o.items(.slot), 0..) |n, slot, k| switch (dg.outputType(slot)) {
        .real => {
            try dg.print(&names.writer, " \"{f}\",", .{std.zig.fmtString(dg.ip.stringToSlice(n))});
            try dg.print(&vals.writer, " m.ov{d}.val(),", .{k});
        },
        .int => {
            try dg.print(&names.writer, " \"{f}\",", .{std.zig.fmtString(dg.ip.stringToSlice(n))});
            try dg.print(&vals.writer, " @as(f64, @floatFromInt(m.ov{d})),", .{k});
        },
        .other => {},
    };
    if (names.written().len == 0) return;
    try dg.print(w, "\n/// §3.2.1 the output variables, in declaration order (`decl_meta`).\npub const op_vars = [_][]const u8{{{s} }};\n", .{names.written()});
    try dg.print(w, "\n/// Each `op_vars[k]`'s value at the end of the analog block at `x`.\npub fn opVars(comptime S: type, x: [n_u]f64, model: *const Model, inst: *const Instance, sim: contract.SimState) [op_vars.len]f64 {{\n    const m = run(S, &x, D.zProbe(S, &x), model, inst, sim);\n    return .{{{s} }};\n}}\n", .{vals.written()});
}

/// An output variable's slot as `Core` carries it: a real, an integer, or
/// neither (a string), which no `op_vars` row reports.
fn outputType(dg: *const DeclGen, slot: Air.Inst.Index) enum { real, int, other } {
    const ty = dg.air.instructions.items(.data)[@backingInt(slot)].ty;
    if (ty == InternPool.Index.real_type) return .real;
    return if (Function.isInt(dg.ip, ty)) .int else .other;
}

fn genAcDyn(dg: *DeclGen, w: *std.Io.Writer, p: stamps.Plan) Error!void {
    const mw = dg.live.mw;
    const cols = try acDynCols(dg) orelse return;
    const n = dg.nU();
    const q_pat = try qPattern(dg, &p);
    var slots: std.Io.Writer.Allocating = .init(dg.arena);
    for (0..n) |r| for (0..n) |c| {
        if (acDynAt(cols, p.row(@intCast(r)).words, q_pat[r * mw ..][0..mw], c)) try dg.print(&slots.writer, " {d},", .{r * n + c});
    };
    // Switch Q6: none when no slot is (an operator whose input reads no unknown).
    if (slots.written().len == 0) return;
    try dg.print(w, "\n/// §4.5.7/§4.5.11/§4.5.12 the slots `row * n_u + col` whose small-signal\n/// value depends on frequency (`contract.acDynSlots`).\npub const ac_dyn_slots = [_]u32{{{s}", .{slots.written()});
    try dg.print(w, " }};\n\n/// Each `ac_dyn_slots` entry's frequency-dependent term at `omega`.\npub fn acDyn(comptime Fw: type, model: *const Model, inst: InstancePtr, x: *const [n_u]f64, sim: contract.SimState, omega: Fw, out: *[ac_dyn_slots.len]std.math.Complex(Fw)) void {{\n    const S = K.ac.Ac(n_u, Fw);\n", .{});
    try dg.genRun(w, p, .ac_dyn);
    if (dg.device.charge_sites.len == 0) {
        try dg.print(w, "    inline for (ac_dyn_slots, 0..) |s, k| out[k] = .{{ .re = res[s / n_u].acRe(s % n_u), .im = res[s / n_u].acIm(s % n_u) }};\n}}\n", .{});
        return;
    }
    // The charge rows' frequency-dependent part enters as jω·q.
    try dg.print(w, "    const qr = contract.qRows(Self, S, {f});\n    inline for (ac_dyn_slots, 0..) |s, k| out[k] = .{{ .re = res[s / n_u].acRe(s % n_u) - omega * qr[s / n_u].acIm(s % n_u), .im = res[s / n_u].acIm(s % n_u) + omega * qr[s / n_u].acRe(s % n_u) }};\n}}\n", .{Sites{ .dg = dg, .zero = false }});
}

/// Each row's charge pattern, `mw` words a row, as `q_pattern` builds it:
/// the union of its charge sites' masks. In `dg.arena`.
pub fn qPattern(dg: *DeclGen, p: *const stamps.Plan) Error![]u64 {
    const mw = dg.live.mw;
    const q_pat = try dg.arena.alloc(u64, dg.nU() * mw);
    @memset(q_pat, 0);
    const sites = dg.device.charge_sites.items(.slot);
    for (p.q) |q| for (q_pat[q.row * mw ..][0..mw], dg.live.mask(@backingInt(sites[q.site])).words) |*o, m| {
        o.* |= m;
    };
    return q_pat;
}

/// Whether (row, `c`) is an `ac_dyn_slots` entry: `c` is an `acDynCols`
/// column that the row's resistive pattern `row` or, §5.6.1.2 a delay (or
/// filter) under `ddt`, its charge pattern `q_row` reads. `genAcDyn` and
/// `host.genTables` both ask this, so the slots and the host's entries agree.
pub fn acDynAt(cols: []const u64, row: []const u64, q_row: []const u64, c: usize) bool {
    assert(row.len == cols.len and q_row.len == cols.len);
    assert(c < 64 * cols.len);
    const b = @as(u64, 1) << @intCast(c % 64);
    return cols[c / 64] & b != 0 and (row[c / 64] | q_row[c / 64]) & b != 0;
}

/// The columns a frequency-dependent operator reads (`mw` words), or null
/// when none does or the device latches a status: `ac_dyn_slots` is every
/// `jac_pattern` or `q_pattern` entry in these columns (`acDynAt`).
pub fn acDynCols(dg: *DeclGen) Error!?[]const u64 {
    const cols = try dg.arena.alloc(u64, dg.live.mw);
    @memset(cols, 0);
    for (dg.op_sites) |s| switch (s.kind) {
        .absdelay, .laplace, .zi => for (cols, dg.live.mask(@backingInt(s.call)).words) |*c, m| {
            c.* |= m;
        },
        else => {}, // else: its small-signal response does not depend on frequency
    };
    if (std.mem.allEqual(u64, cols, 0) or status.hasStatus(dg)) return null;
    return cols;
}

/// `run` at `x` into `m`, then `eval`'s rows into `res`; a status this
/// evaluation latches returns the zero rows (and, under `eval_q`, zero
/// charges). Under `ac_dyn` every probe carries `acDyn`'s `omega`.
fn genRun(dg: *DeclGen, w: *std.Io.Writer, p: stamps.Plan, entry: enum { eval, eval_q, ac_dyn }) Error!void {
    const d = dg.device;
    const st = status.hasStatus(dg);
    const with_q = entry == .eval_q;
    assert(!st or entry != .ac_dyn);
    if (entry == .ac_dyn)
        try dg.print(w, "    var xs = D.zProbe(S, x);\n    inline for (0..n_u) |u| xs[u].w = &omega;\n    const m = run(S, x, xs, model, inst, sim);\n", .{})
    else
        try dg.print(w, "    const xs = D.zProbe(S, x);\n    const m = run(S, x, xs, model, inst, sim);\n", .{});
    if (st) try dg.print(w, "    inst.vera_status__ = m.st__;\n    inst.vera_status_args__ = m.sa__;\n", .{});
    try dg.print(w, "    var res = D.zRowsZero(S);\n    _ = .{{ &m, &res }};\n", .{});
    if (st and with_q) try dg.print(w, "    if (inst.vera_status__ != 0) return .{{ .res = res, .q = {f} }};\n", .{Sites{ .dg = dg, .zero = true }});
    if (st and !with_q) try dg.print(w, "    if (inst.vera_status__ != 0) return res;\n", .{});
    for (p.stamps) |s| {
        if (s.term == .collapsed_switch) {
            try switch_row.genCollapsed(dg, w, s.term.collapsed_switch);
            continue;
        }
        try dg.print(w, "    res[{d}] = D.zRow(S, .{f}, ", .{ s.row, Ident{ .name = dg.nodeName(s.row) } });
        if (s.op != .set) try dg.print(w, "res[{d}].{t}(", .{ s.row, s.op });
        switch (s.term) {
            .resist => |k| try dg.print(w, "m.r{d}", .{k}),
            .x => |u| try dg.print(w, "xs[{d}]", .{u}),
            .branch => |b| {
                try dg.voltage(w, b.hi);
                try dg.print(w, ".sub(", .{});
                try dg.voltage(w, b.lo);
                try dg.print(w, ")", .{});
                if (b.k != std.math.maxInt(u32)) {
                    if (dg.live.assigned[@backingInt(d.contributions.items(.resist)[b.k])]) try dg.print(w, ".sub(m.r{d})", .{b.k}) else try dg.print(w, ".sub(S.con(0.0))", .{});
                }
            },
            .port => |pp| try dg.print(w, "xs[{d}].sub(res[{d}])", .{ pp.u, pp.p }),
            .flow_eq => |fe| {
                try dg.print(w, "xs[{d}]", .{fe.u});
                if (fe.k != std.math.maxInt(u32)) try dg.print(w, ".sub(m.r{d})", .{fe.k});
            },
            .@"switch" => |sw| try switch_row.gen(dg, w, s.row, sw.pot, sw.flow),
            .collapsed_switch => unreachable,
        }
        try dg.print(w, "{s});\n", .{if (s.op != .set) ")" else ""});
    }
}

/// `q`'s `Sites` literal: every charge `m.c<k>` at its site mask, or zero.
const Sites = struct {
    dg: *const DeclGen,
    zero: bool,
    pub fn format(s: Sites, w: *std.Io.Writer) std.Io.Writer.Error!void {
        try w.writeAll(".{");
        for (0..s.dg.device.charge_sites.len) |k| {
            if (s.zero) try w.print(" F.zTo(S, contract.siteMask(Self, {d}), S.con(0.0)),", .{k}) else try w.print(" F.zTo(S, contract.siteMask(Self, {d}), m.c{d}),", .{ k, k });
        }
        try w.writeAll(" }");
    }
};

/// `V(u)`: the unknown's family value, or ground's 0.
pub fn voltage(dg: *DeclGen, w: *std.Io.Writer, u: u32) Error!void {
    if (u == @backingInt(Device.Node.Index.ground)) return dg.print(w, "S.con(0.0)", .{});
    try dg.print(w, "xs[{d}]", .{u});
}

fn nodeName(dg: *const DeclGen, r: u32) []const u8 {
    return dg.u_names[r];
}

pub fn print(dg: *DeclGen, w: *std.Io.Writer, comptime fmt: []const u8, args: anytype) Error!void {
    _ = dg;
    w.print(fmt, args) catch return error.OutOfMemory;
}
