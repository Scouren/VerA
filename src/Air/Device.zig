//! The device tables Sema writes beside the analysed `Air` body (the
//! per-instance half of the old `old-final:src/ir/Lowered.zig`): what codegen reads
//! that is not an instruction. The solver unknowns (`nodes`, ports first),
//! the named branches, the model card (`params`, one `arg` each), the
//! contributions with the slots that accumulate them, the §5.6.1.2 charge
//! sites, the §3.2.2 declared arrays, the §5.10 held slots, the §9.17.3 limit slots, the §4.6 noise
//! sources, the §9.17 kernel-control slots and the §9.4 display calls.
//! Every row is appended by Sema's lowering, which owns every write; a
//! later stage reads them through `*const Device`. Every name is an
//! `InternPool.String`; every slot is the `alloc` instruction in the `Air`
//! body that holds the value. The design is lowered flat (one body for the
//! instance tree), so each unknown, parameter, branch and contribution row
//! keeps the `Instance` it was declared in: codegen and VPI recover the
//! hierarchy from it, never by splitting a name.
//!
//! The data, by `data-oriented-design`'s six questions:
//! 1. In: Sema's lowering of one design. Out: these rows, read by codegen.
//! 2. One device per compilation; tens to thousands of rows per table.
//! 3. Every handle is a `u32` (`Node`, `Branch`, `Param`, `Contribution`);
//!    a table holds at most `rows_max` rows.
//! 4. Each table is read by column (codegen emits one array per column).
//! 5. As long as the `Air` it indexes; freed together.
//! 6. Rows are written in one lowering pass, in source order.
//! Cites: VAMS-2023 §1.3.1 (unknowns), §3.4 (parameters), §3.4.2 (ranges),
//! §3.12 (branches), §4.4, §5.4.2, §5.4.3, §5.6, §5.6.1.2, §5.6.1.3,
//! §5.6.7, §5.10, §9.4, §9.17.3.
//!
//! Contents:
//! - fields `nodes`, `num_ports`, `branches`, `params`, `ranges`, `shapes`, `card_checks`, `output_vars`, `contributions`, `charge_sites`, `arrays`, `held`, `limit_slots`, `limit_sites`, `limit_seed`, `flows`, `table_samples`, `shares`, `noise`, `kernel`, `systf`, `displays`, `name`, `str_caps`
//! - `pub const Instance`, `pub const Node` (`Index`, `Kind`), `pub const Branch` (`Index`), `pub const Param` (`Index`, `Type`), `pub const Range`
//! - `pub const Access`, `pub const Contribution` (`Index`, `Kind`), `pub const Share`, `pub const ChargeSite`, `pub const Nodeset`, `pub const Alias`, `pub const DeclMeta` (`Kind`), `pub const CardCheck` (`Kind`), `pub const OutputVar`, `pub const Array`, `pub const Held`, `pub const Flow` (`Kind`), `pub const LimitSlot`, `pub const LimitSite` (`Alg`, `Emit`), `pub const SeedStep`, `pub const Noise` (`Kind`), `pub const Kernel`, `pub const Display`
//! - `pub const rows_max: u32`, `pub const str_row: u64`, `pub const str_row_max: u64`
//! - `pub fn deinit(d: *Device, gpa: Allocator) void`
//! - `pub fn paramRanges(d: *const Device, p: Param.Index) []const Range`
//! - `pub fn nodeName(d: *const Device, ip: *const InternPool, n: Node.Index) []const u8`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const InternPool = @import("intern_pool");
const Air = @import("../Air.zig");
const String = InternPool.String;

/// §1.3.1 one row per solver unknown, in the order the device's `U` enum
/// numbers them: the ports (§6.5) first, then the nets, then each flow and
/// operator unknown as lowering first needs it. Row `i` is the `probe`
/// index `i`.
nodes: std.MultiArrayList(Node) = .empty,
/// The port rows are `nodes[0..num_ports]`.
num_ports: u32 = 0,
/// §3.12 the named branches, in declaration order; `Branch.Index` 0 is the
/// node pair's one unnamed branch (§5.4.1), so row `i` is branch `i + 1`.
branches: std.MultiArrayList(Branch) = .empty,
/// §3.4 the model card: row `i` is the `arg` index `i`.
params: std.MultiArrayList(Param) = .empty,
/// §3.4.2 every parameter's value ranges, a run per parameter.
ranges: std.ArrayList(Range) = .empty,
/// §3.4 the root parameters an elaboration-time value read (a generate
/// scheme, an array bound: `Zcu.shape_params`), in card order: the device
/// is laid out for their defaults, so a card that moves one is refused
/// (codegen's `checkShape`).
shapes: std.ArrayList(Param.Index) = .empty,
/// §9.18 Table 9-29 each system parameter value a card can move out of
/// its domain: an instance's specified `$angle`, `$hflip`, `$mfactor` or
/// `$vflip` that reads a parameter (its instructions in the prologue),
/// then the root's alias of one (its `arg`), for codegen's `checkCard`.
card_checks: std.MultiArrayList(CardCheck) = .empty,
/// §5.6 one row per (access, branch) target, in first-contribution order.
contributions: std.MultiArrayList(Contribution) = .empty,
/// §5.4.1 each instance's own share of a contribution row several
/// instances wrote (an unnamed branch over one node pair), in first-write
/// order; written only when `zcu.vpi` (`Sema/vpi.zig`): a VPI quantity's
/// flow is its own instance's branch (VAMS §11.6.7).
shares: std.MultiArrayList(Share) = .empty,
/// §5.6.1.2 every `ddt` that charges a contribution, in source order.
charge_sites: std.MultiArrayList(ChargeSite) = .empty,
/// §3.2.2 every declared array of two or more elements, in declaration
/// order: codegen gives each one slot (DV1, research/codegen.md T40).
arrays: std.ArrayList(Array) = .empty,
/// §5.10 the variables that keep their value between evaluations.
held: std.MultiArrayList(Held) = .empty,
/// §9.17.3 one row per access function a user-function `$limit` limits.
limit_slots: std.MultiArrayList(LimitSlot) = .empty,
/// §4.5.15/§9.17.3 the honoured string-form `$limit` sites, in source
/// order: what the device's `limit` clamps (Sema's `kernel.finishLimits`).
limit_sites: std.MultiArrayList(LimitSite) = .empty,
/// SPICE `MODEINITJCT`, the seed tree over `limit_sites` when any site
/// names a seed or is a `pnjlimds` leg: root first per component, each
/// node after the one it hangs off. `null` when no site does: then `seed`
/// is the per-junction vcrit bias of each `pnjlim` site.
limit_seed: ?[]const SeedStep = null,
/// §5.4.2.1/§5.4.3 every flow unknown and what it measures, in minting order.
flows: std.MultiArrayList(Flow) = .empty,
/// §9.21.1 each array-source `$table_model` site's sample count (its
/// `site` operand is the row's ordinal plus one).
table_samples: std.ArrayList(u32) = .empty,
/// §4.6.4 every noise source call and §4.6.3 `ac_stim`, in source order.
noise: std.MultiArrayList(Noise) = .empty,
/// §9.17 the kernel-control slots the host reads after an accepted step.
kernel: Kernel = .{},
/// §3.6.3.2 each net initializer's value (a nodeset), in declaration order;
/// a later row for the same node wins (the clause leaves the race open).
nodesets: std.MultiArrayList(Nodeset) = .empty,
/// §3.4.7 the root's aliases of its own parameters, in declaration order:
/// each another card name of `param`.
aliases: std.MultiArrayList(Alias) = .empty,
/// VerA's `vera_timepoint` (§2.9): the `block` each such statement lowers
/// into, in source order (E0531's regions, `Air.Setup.timepoint`).
timepoints: std.ArrayList(Air.Inst.Index) = .empty,
/// VerA's `vera_scratch = "uninit"` (§2.9): each such variable's first
/// slot. Under runtime safety it starts every evaluation as NaN (minInt for
/// an integer), value and every derivative lane, so a read before a write
/// shows.
uninit: std.ArrayList(Air.Inst.Index) = .empty,
/// §2.9.2 `desc`/`units` of the root module's own declarations: its
/// parameters, variables, ports, then nets (the old `collectDeclMeta`).
decl_meta: std.MultiArrayList(DeclMeta) = .empty,
/// The root's parameters marked `(* type = "instance" *)` (OpenVAF's
/// convention, which §2.9.2 does not fix), by name, in source order: the
/// only ones an OSDI host lists as instance parameters (`instance_params`).
instance_params: std.ArrayList(InternPool.String) = .empty,
/// §3.2.1 the output variables: each scalar module variable with a `desc`
/// or `units` (a `decl_meta` variable row), and its slot, whose value at the
/// end of the body a host reports (codegen's `opVars`).
output_vars: std.MultiArrayList(OutputVar) = .empty,
/// §5.10.3.3 the timers whose start or period something assigns after the
/// event was judged.
timers: std.ArrayList(Timer) = .empty,
/// §12 every user system function or task call (a VPI systf), in source
/// order: its name and its `call` (whose callee is `user_callee`).
systf: std.MultiArrayList(Display) = .empty,
/// §9.4 the display and file tasks, in source order.
displays: std.MultiArrayList(Display) = .empty,
/// §2.9 `vera_pin` and `vera_delay` on the top module's net or port
/// declarations, in source order (`--emit-verilog` reads them). Cold.
decl_attrs: std.ArrayList(DeclAttr) = .empty,
/// The top module's name: what §9.4.3's `%m` prints and `%l` names after
/// `work.` (`.empty` before Sema sets it).
name: String = .empty,
/// §3.3 per instruction, the most bytes the string it yields (a run-time
/// string's call site, a string slot) can hold, never below `str_row` for
/// a run-time one; 0 for a value that is no string. Sema's `string.caps`
/// writes it (the old `cg_strcap.cap`); codegen sizes each row and held
/// field by it. Empty when the body holds no string.
str_caps: []const u64 = &.{},

/// The `Zcu.Instance.Index` a row was declared in, by its backing integer
/// (`Air` sits below the `Zcu`); `none` for a row no instance declares.
pub const Instance = enum(u32) { none = std.math.maxInt(u32), _ };

/// One solver unknown.
pub const Node = struct {
    /// Its unique spelling (`p`, `bus[3]`, `flow(p,n)`, `flow(<p>)`).
    name: String,
    kind: Kind,
    /// The node a flow unknown's tolerance comes from (`.none` for a net).
    of: Index,
    /// §3.6.2 its discipline's name, `.empty` when undeclared.
    discipline: String,
    /// The instance that declared it (a flow or operator unknown: the one
    /// whose access or operator minted it).
    instance: Instance,
    /// §3.6.1.2 the largest value of its quantity a host may treat as zero:
    /// a net's smallest potential `abstol` over the disciplines its segments
    /// declare (§7.2.4), a flow's smallest flow `abstol` at `of`, an
    /// operator unknown's abstol argument; annex D's 1e-6 when none applies.
    abstol: f64 = 1e-6,
    /// §1.3.4.2 true for a directional (`input`/`output`) root port whose
    /// discipline binds flow only (no potential): its single unknown carries
    /// its flow, so `I(out) <+ e` defines `x[n] - e = 0` rather than KCL.
    flow_only: bool = false,
    /// §1.3.4.2 a net whose discipline binds flow only: its unknown is that
    /// flow (`u_kinds`' `.current`, the old `isFlowUnknown`).
    flow_net: bool = false,

    /// A row of `nodes`; `ground` is the reference node, never a row.
    pub const Index = enum(u32) { ground = std.math.maxInt(u32) - 1, none = std.math.maxInt(u32), _ };
    /// §3.6 a net, §5.4.2 a branch's flow, §5.4.3 a port's flow, §4.5.2 an
    /// analog operator's own unknown.
    pub const Kind = enum(u8) { net, branch_flow, port_flow, op_state };
};

/// §3.12 a named branch: its name and its terminals.
pub const Branch = struct {
    name: String,
    hi: Node.Index,
    lo: Node.Index,
    instance: Instance,

    /// 0 is the unnamed branch of a node pair; `i + 1` is `branches` row `i`.
    pub const Index = enum(u32) { unnamed = 0, _ };
};

/// §3.4 one model-card parameter.
pub const Param = struct {
    name: String,
    ty: Type,
    /// §3.4.5 a localparam: not on the card.
    local: bool,
    /// Its value under the declared defaults, or `.undef` when it does not fold.
    default: InternPool.Index,
    /// Its run of `ranges`.
    ranges_start: u32,
    ranges_len: u32,
    instance: Instance,
    /// Its default as an expression over earlier rows' `arg`s (its
    /// instructions in the body's prologue), for a host that moves a row
    /// it depends on; `.none` when the default reads no parameter.
    derive: Air.Inst.Ref,
    /// §3.2/§3.4.1 a host-written value keeps its low 32 bits: a declared
    /// `integer` (an untyped one keeps all 64, VD-089).
    int32: bool = false,

    /// A `params` row: the `arg` index the body reads it by.
    pub const Index = enum(u32) { _ };
    /// §3.4.1 the declared type; `unspecified` takes its default's.
    pub const Type = enum(u8) { real, integer, string, unspecified };
};

/// §3.4.2 one `from` or `exclude` range; a bound is null when it does not
/// fold over literals (or is a string set's). Such a bound that reads the
/// card (`from (a:inf)`) is `lo_ref`/`hi_ref`: a real expression over the
/// card rows in the prologue, `.none` when it has none.
pub const Range = struct {
    exclude: bool,
    lo: ?f64,
    hi: ?f64,
    lo_closed: bool,
    hi_closed: bool,
    strings: bool,
    lo_ref: Air.Inst.Ref = .none,
    hi_ref: Air.Inst.Ref = .none,
};

/// §4.4 the access a contribution targets.
pub const Access = enum(u8) { potential, flow };

/// §5.6 one contribution target and the slots its `<+`s accumulate into.
pub const Contribution = struct {
    access: Access,
    kind: Kind,
    branch: Branch.Index,
    hi: Node.Index,
    lo: Node.Index,
    /// The `alloc`s of the resistive and reactive (§5.6.1.2) sums and the
    /// §5.6.1.3 retention flag (1 when a `<+` ran).
    resist: Air.Inst.Index,
    react: Air.Inst.Index,
    wrote: Air.Inst.Index,
    /// The instance whose `<+` opened the row (§5.4.1: whose branch it is).
    instance: Instance,
    /// §5.4.2 the unknown carrying the branch's current (a potential or
    /// indirect row's), `.none` when lowering minted none.
    flow: Node.Index,

    pub const Index = enum(u32) { _ };
    /// A `<+` or a §5.6.7 indirect assignment.
    pub const Kind = enum(u8) { direct, indirect };
};

/// One instance's share of contribution row `row`: the slots its own `<+`s
/// to the row accumulate into (resistive, reactive), beside the row's.
pub const Share = struct { row: Contribution.Index, instance: Instance, resist: Air.Inst.Index, react: Air.Inst.Index };

/// §5.6.1.2 one `ddt` whose argument charges `contrib`, `sign` its sign in
/// the sum; `slot` holds the charge at the end of the body.
/// `lte`: whether the site joins the host's local-truncation-error check
/// (VerA's `vera_lte` attribute; true unless the source says otherwise).
pub const ChargeSite = struct { contrib: Contribution.Index, sign: f64, slot: Air.Inst.Index, lte: bool = true };

/// §3.4.7 `aliasparam name = <param>;`.
pub const Alias = struct { name: String, param: Param.Index };

/// §3.6.3.2 a node's initial guess.
pub const Nodeset = struct { node: Node.Index, value: f64 };

/// §2.9.2 one declaration's `desc` and `units` (`.empty` when absent; a net
/// has no `units`).
pub const DeclMeta = struct {
    kind: Kind,
    name: String,
    desc: String,
    units: String,

    pub const Kind = enum(u8) { parameter, variable, net };
};

/// §3.2.1 one `output_vars` row: the variable's name and its `alloc`.
pub const OutputVar = struct { name: String, slot: Air.Inst.Index };

/// §9.18 one `card_checks` row: the name a refusal gives (`<path>.$<kind>`
/// or the alias), the kind whose domain judges it, and its value (real).
pub const CardCheck = struct {
    name: String,
    kind: Kind,
    value: Air.Inst.Ref,

    /// Table 9-29's constrained kinds.
    pub const Kind = enum(u8) { angle, hflip, mfactor, vflip };
};

/// §3.2.2 one declared array: `count` consecutive `alloc`s from `slot`, its
/// elements in declaration order (`Sema/decl.zig`'s `declareArray`). Read
/// whole (both fields at once), so a row, not two columns.
pub const Array = struct { slot: Air.Inst.Index, count: u32 };

/// §5.10 a variable kept between evaluations and its slot.
/// A §3.2.2 array is one row: `count` consecutive slots from `slot`, its
/// elements in declaration order (a scalar's `count` is 1). `init` is the
/// §3.2 declaration initializer the host seeds before the first evaluation
/// (`.undef` when there is none or it does not fold; the slot's zero then).
/// `prunable`: only the analog block observes it (no §7.3.6.4 digital read,
/// no `$assigned` counter), so a backend may drop the row when
/// `Setup.pruneHeld` finds no evaluation can (the old `prove.held.prune`).
/// `event`: an `@(...)` body writes it, so a `cross`/`above` that flips it
/// rejects the step (`stateCtl(.query)`).
pub const Held = struct { name: String, slot: Air.Inst.Index, count: u32, init: InternPool.Index, prunable: bool = false, event: bool = false };

/// §5.4.2/§5.4.3 one flow unknown: a branch's (`hi`, `lo`) or a port's
/// (`hi` the port, `lo` ground).
pub const Flow = struct {
    unknown: Node.Index,
    hi: Node.Index,
    lo: Node.Index,
    kind: Kind,

    pub const Kind = enum(u8) { branch, port };
};

/// §9.17.3 one limited access function: `label` as the source spells it
/// (`V(g,s)`), its target, and `slot`, the value the last site returned this
/// evaluation (seeded at entry with the previous iterate's, a `limit$old`
/// call on the row's ordinal).
pub const LimitSlot = struct {
    label: String,
    access: Access,
    branch: Branch.Index,
    hi: Node.Index,
    lo: Node.Index,
    /// The source spelled the pair reversed (§1.3.1.2).
    neg: bool,
    slot: Air.Inst.Index,
};

/// §4.5.15 one honoured `$limit(V(hi,lo), "alg", argv..., sign, seed)`
/// site. Each argument is an interned constant, `.none` when absent, or
/// the `alloc` slot Sema assigned the argument's value to beside the call,
/// which `limit` and `seed` read off `core` evaluated at their point.
pub const LimitSite = struct {
    alg: Alg,
    /// The probe `V(hi, lo)`; `lo` is `.ground` for `V(hi)`.
    hi: Node.Index,
    lo: Node.Index,
    argv: [2]Air.Inst.Ref,
    sign: Air.Inst.Ref,
    seed: Air.Inst.Ref,
    /// What this row renders in `limit` (`trio` names the rows a ladder or
    /// rung spans).
    emit: Emit,
    trio: [3]u32,

    /// The SPICE limiters the corpus names (devsup.c's spellings) and
    /// VerA's own: `fetlimds`/`pnjlimds` are the MOS mode ladder's and
    /// bulk rung's legs (mos1load.c:351-384), `steplim` an absolute step
    /// clamp (`B4SOIlimit`). §4.5.15 leaves the identifier
    /// implementation-defined; any other is declined.
    pub const Alg = enum(u8) {
        pnjlim,
        fetlim,
        limvds,
        fetlimds,
        pnjlimds,
        steplim,

        /// The numeric arguments after the name.
        pub fn arity(a: Alg) u32 {
            return switch (a) {
                .pnjlim, .pnjlimds => 2,
                .fetlim, .fetlimds, .steplim => 1,
                .limvds => 0,
            };
        }
    };
    /// `clamp`: its own clamp; `ladder`: a `fetlimds` mode ladder, `trio`
    /// = (vgs leg, vgd leg, limvds); `rung`: a `pnjlimds` bulk rung, `trio`
    /// = (vbs leg, vbd leg, limvds); `none`: a partner leg or a claimed
    /// `limvds`, which its ladder or rung speaks for.
    pub const Emit = enum(u8) { clamp, ladder, rung, none };
};

/// One node of the seed tree: `s[node] = s[from] ± value(site)`, the sign by
/// which end of `site`'s probe `node` is; `from` is `.ground` (0 V) at a
/// root's neighbour, and `site == root` is a component root set to 0.
pub const SeedStep = struct {
    node: Node.Index,
    from: Node.Index,
    site: u32,

    /// `site` of a component root.
    pub const root: u32 = std.math.maxInt(u32);
};

/// §4.6.4 one noise generator (one call is one generator, §4.6.4.6), or
/// §4.6.3's `ac_stim`: its kind, its `call` (the PSD operands are its
/// arguments, a table flattened `count, f0, p0, ...`), and its label (`.empty`
/// when none). Which contributions carry it, and by what factor, is read
/// off the body: the call's value reaches their sums.
pub const Noise = struct {
    kind: Kind,
    call: Air.Inst.Index,
    name: String,

    pub const Kind = enum(u8) { thermal, flicker, table, table_log, ac_stim };
};

/// §5.10.3.3 one `timer()` `call`, and the real slots that hold its start and
/// period as they are when the analog blocks end: what its next event is
/// scheduled from. The call's own arguments are what the event was judged by.
pub const Timer = struct { call: Air.Inst.Index, start: Air.Inst.Index, period: Air.Inst.Index };

/// §9.17 each running request's slot, null when the design makes none:
/// `$bound_step`'s smallest step and `$discontinuity`'s smallest degree
/// (+inf when no call ran), VerA's `$vera_reject_step` retry time (+inf),
/// and `$discontinuity(-1)`'s reject-the-iteration flag (0 or 1).
pub const Kernel = struct {
    bound_step: ?Air.Inst.Index = null,
    discontinuity: ?Air.Inst.Index = null,
    reject_step: ?Air.Inst.Index = null,
    reject_iteration: ?Air.Inst.Index = null,
};

/// §9.4 one display or file task: its name, its `call`, and where it is in
/// the source (W1 status latch, research/codegen.md T1): `codegen/zig/say.zig`
/// and `status.zig` cite it in their records and, for `$fatal`/`$error`,
/// in `contract.StatusSite`'s message. `""`/`0` when codegen runs with no
/// diagnostic bag to look the token up in. `analog_initial`: the call was
/// made in an `analog initial` block (§5.2.1), which a printing device
/// reports in place of the time (§9.7.3).
pub const Display = struct { name: String, call: Air.Inst.Index, file: String, line: u32, analog_initial: bool = false };

/// One §2.9 attribute `--emit-verilog` reads: the declared name, the
/// attribute's, and its value (`.none` when it does not fold).
pub const DeclAttr = struct { decl: String, name: String, value: InternPool.Index };

/// The row every run-time string had before rows were sized, and what a
/// piece of run-time length counts (the old `cg_strcap.row`).
pub const str_row: u64 = 4096;
/// The largest row a device can address, 2^47 bytes (`cg_strcap.max_row`).
pub const str_row_max: u64 = 1 << 47;

/// The most rows any table holds: a handle is a `u32` below the sentinels.
pub const rows_max: u32 = std.math.maxInt(u32) - 2;

const Device = @This();

comptime {
    // Hot rows read by column: a handle per column, no padding words.
    assert(@sizeOf(Node.Index) == 4);
    assert(@sizeOf(Branch.Index) == 4);
    assert(@sizeOf(Array) == 8);
    assert(@sizeOf(Timer) == 12);
    assert(@sizeOf(Nodeset) == 16);
    assert(@sizeOf(Alias) == 8);
    assert(@sizeOf(DeclMeta) == 16);
    assert(@sizeOf(CardCheck) == 12);
    assert(@sizeOf(OutputVar) == 8);
}

/// Frees every table.
pub fn deinit(d: *Device, gpa: Allocator) void {
    d.nodes.deinit(gpa);
    d.branches.deinit(gpa);
    d.params.deinit(gpa);
    d.ranges.deinit(gpa);
    d.shapes.deinit(gpa);
    d.card_checks.deinit(gpa);
    d.contributions.deinit(gpa);
    d.shares.deinit(gpa);
    d.charge_sites.deinit(gpa);
    d.arrays.deinit(gpa);
    d.held.deinit(gpa);
    d.limit_slots.deinit(gpa);
    d.limit_sites.deinit(gpa);
    if (d.limit_seed) |t| gpa.free(t);
    d.noise.deinit(gpa);
    d.timers.deinit(gpa);
    d.systf.deinit(gpa);
    d.flows.deinit(gpa);
    d.table_samples.deinit(gpa);
    d.displays.deinit(gpa);
    d.nodesets.deinit(gpa);
    d.decl_meta.deinit(gpa);
    d.instance_params.deinit(gpa);
    d.output_vars.deinit(gpa);
    d.aliases.deinit(gpa);
    d.decl_attrs.deinit(gpa);
    d.timepoints.deinit(gpa);
    d.uninit.deinit(gpa);
    gpa.free(d.str_caps);
    d.* = undefined;
}

/// Parameter `p`'s §3.4.2 ranges, borrowed from `ranges`. Asserts the row exists.
pub fn paramRanges(d: *const Device, p: Param.Index) []const Range {
    const i: usize = @backingInt(p);
    assert(i < d.params.len);
    const start = d.params.items(.ranges_start)[i];
    const len = d.params.items(.ranges_len)[i];
    assert(start + len <= d.ranges.items.len);
    return d.ranges.items[start..][0..len];
}

/// Node `n`'s unique spelling (`p`, `bus[3]`, `flow(p,n)`, `idt$0`);
/// `"gnd"` for the ground reference node, which is no row. The one
/// spelling of ground: every message that names a node reads it here.
/// Asserts that `n` is ground or a row of `nodes`.
pub fn nodeName(d: *const Device, ip: *const InternPool, n: Node.Index) []const u8 {
    if (n == .ground) return "gnd";
    assert(@backingInt(n) < d.nodes.len);
    return ip.stringToSlice(d.nodes.items(.name)[@backingInt(n)]);
}
