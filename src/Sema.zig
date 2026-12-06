//! Elaboration, the cross-unit half of Zig's Sema for Verilog-AMS: every
//! file's `Vir` in a `Zcu` and a `Config` in; the `Zcu`'s namespace,
//! instance tree, defparams and failures out. One elaborator for analog
//! and digital designs. Nothing is cloned: an instance is a key (module,
//! folded parameters) and its module's Vir is re-read under that key, as
//! Zig instantiates a generic function (InternPool `GetFuncInstanceKey`).
//! The spine, one pass over a table each: the namespace (`namespace`),
//! the roots (`pickRoots`), the instance walk (`walk.zig`: overrides,
//! defparams, generate schemes, instance arrays, ports), then Annex F and
//! connect-module insertion over the finished table (`connect.zig`).
//! Cites: VAMS-2023 §6.2.2, §6.3, §6.4, §6.6, §7.6; IEEE 1364-2005 §12.1.1,
//! §12.8.1, §13.2.1.1.
//!
//! Contents:
//! - `pub const Config = struct` (`Roots`, `Override`)
//! - `pub fn elaborate(zcu: *Zcu, config: Config) Allocator.Error!void`
//! - `pub const Analysis = struct` (`Src`, `deinit`), `pub const Vpi`, `pub const VpiUnit` (`bindOf`), `pub const VpiCall`
//! - lowering's types: `pub const Type`, `pub const Value`, `pub const Slot`, `pub const Bind`, `pub const Unit`, `pub const Bridged`, `pub const PrimBridge`, `pub const AliasChoice`, `pub const ContribKey`, `pub const Block` (`Loop`, `Label`, `restricted`, `child`)
//! - `pub fn analyze(zcu: *Zcu) Allocator.Error!?Analysis`
//! - `pub fn addInst(s: *Sema, b: *Block, inst: Air.Inst) Allocator.Error!Air.Inst.Ref`
//! - `pub fn setSrc(s: *Sema, i: Air.Inst.Index, file: Zcu.File.Index, src: Inst.Ref) Allocator.Error!void`
//! - `pub fn fail(s: *Sema, code: Diag.Code, file: Zcu.File.Index, src: Vir.Inst.Ref, comptime fmt: []const u8, args: anytype) Allocator.Error!void`
//! - `pub const Why = struct`
//! - `pub fn failRule(s: *Sema, why: Why, code: Diag.Code, file: Zcu.File.Index, src: Vir.Inst.Ref, comptime fmt: []const u8, args: anytype) Allocator.Error!void`
//! - `pub fn failArg(s: *Sema, code: Diag.Code, file: Zcu.File.Index, call: Inst.Ref, args: []const Inst.Ref, k: usize, comptime fmt: []const u8, fmt_args: anytype) Allocator.Error!void`
//! - `pub fn bound(s: *Sema, cell: InternPool.String, path: []const u8) InternPool.String`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Zcu = @import("Zcu.zig");
const netlist = @import("Sema/netlist.zig");
const walk = @import("Sema/walk.zig");
const paramset = @import("Sema/paramset.zig");
const checks = @import("Sema/checks.zig");
const subset = @import("Sema/subset.zig");
const connect = @import("Sema/connect.zig");
const defparam = @import("Sema/defparam.zig");
const library = @import("Sema/library.zig");
const lower_decl = @import("Sema/decl.zig");
const Vir = vams.Vir;
const Diag = vams.Diag;
const Inst = Vir.Inst;
const ruleWords = library.ruleWords;
const cellOf = library.cellOf;

zcu: *Zcu,
gpa: Allocator,
/// Scratch that lives for one `elaborate`.
arena: Allocator,
config: Config,
/// IEEE 1364-2005 §13.3.1.6 the root configuration's `use` clauses:
/// instance paths and cell names to the cell each binds instead.
uses: std.StringHashMapUnmanaged(InternPool.String) = .empty,
/// §13.3 under a library map (`library.zig`): the configurations, and each
/// instance path's binding context.
lib_configs: []const library.ConfigRef = &.{},
lib_ctx: std.StringHashMapUnmanaged(library.Ctx) = .empty,

// ---- analog lowering (`analyze`): each table's one writer is a file under `Sema/` ----
/// The body being written.
air: Air.Builder = .{},
/// The device tables beside it.
device: Air.Device = .{},
/// The main body's slots, placed ahead of its statements so every body
/// below may read them (decl.zig).
prologue: std.ArrayList(Air.Inst.Index) = .empty,
/// One per instance lowered, in `zcu.instances` order (decl.zig).
units: std.ArrayList(Unit) = .empty,
/// A net's flat name to its `device.nodes` row (decl.zig).
node_rows: std.AutoHashMapUnmanaged(InternPool.String, Air.Device.Node.Index) = .empty,
/// §9.20 every analog_net_reference an alias call named so far, by unit
/// instance and declaration (alias.zig).
alias_home: std.AutoHashMapUnmanaged(struct { Zcu.Instance.Index, Vir.Inst.Index }, void) = .empty,
/// §9.20 a net's declared node to the aliases a parameter chooses among,
/// in call order, over `base` (alias.zig writes, access.zig `probeOf` reads).
alias_runtime: std.AutoHashMapUnmanaged(Air.Device.Node.Index, AliasChoice) = .empty,
/// §5.4.2 a node pair to its flow unknown (access.zig).
flow_rows: std.AutoHashMapUnmanaged([2]Air.Device.Node.Index, Air.Device.Node.Index) = .empty,
/// §7.8.4 each bridged child port to its bridge's lower net and (once
/// bound) its connection's net (net.zig).
bridged: std.AutoHashMapUnmanaged(struct { Zcu.Instance.Index, Vir.Inst.Index }, Bridged) = .empty,
/// §7.8.5.1 one row per bridged primitive terminal: the bridge, the
/// instance holding the primitive, and the net the terminal names there
/// (portbind.zig's `bridgeNets` writes, `bindBridges` reads).
prim_bridges: std.ArrayList(PrimBridge) = .empty,
/// §5.4.3 a port's row to its port flow unknown (access.zig).
port_rows: std.AutoHashMapUnmanaged(Air.Device.Node.Index, Air.Device.Node.Index) = .empty,
/// §5.4.3 the (child instance, port declaration) pairs whose port flow is
/// read, below the root (access.zig `markPortReads`): each keeps a node of
/// its own, an ammeter to the net it binds.
/// §9.21 an array-source `$table_model` site's snapshot number, by
/// (instance, call): a function's site is one site at every call.
/// §7.3.4 one `__d2a<k>` card row per explicit D2A site, by (instance,
/// event term); its count is the next site number (discrete.zig `sites`).
d2a_sites: std.AutoArrayHashMapUnmanaged(D2aKey, Air.Device.Param.Index) = .empty,
table_sites: std.AutoHashMapUnmanaged(struct { Zcu.Instance.Index, Vir.Inst.Ref }, usize) = .empty,
port_reads: std.AutoHashMapUnmanaged(struct { Zcu.Instance.Index, Vir.Inst.Index }, void) = .empty,
/// The ammeters `portbind.bindChild` made: the port's own node, the net it
/// binds, and the child's unit (by position in `units`).
ammeters: std.ArrayList(struct { internal: Air.Device.Node.Index, bound: Air.Device.Node.Index, unit: u32 }) = .empty,
/// Every spelling handed to a `device.nodes` row, so `net.appendNode` can
/// keep them unique (a net literally named `gnd` against the reference
/// node's own spelling, §2.7). Not an identity table: two different
/// unknowns may want one spelling.
spellings: std.StringHashMapUnmanaged(void) = .empty,
/// §5.6 a contribution target to its row (contrib.zig).
contrib_rows: std.AutoHashMapUnmanaged(ContribKey, Air.Device.Contribution.Index) = .empty,
/// §3.2 the `device.params` rows declared `integer` (param.zig,
/// param_paramset.zig write; derive.zig wraps their run-time value to 32 bits).
int32_rows: std.AutoHashMapUnmanaged(Air.Device.Param.Index, void) = .empty,
/// §3.4.4 each array parameter's element slot to its row's `arg`
/// (param.zig writes; array.load reads a constant-index element as its
/// row, so a default over it re-derives, derive.zig).
param_slots: std.AutoHashMapUnmanaged(Air.Inst.Index, Air.Inst.Ref) = .empty,
/// Each `device.params` row's `arg` in the prologue, by row (decl.zig).
param_args: std.ArrayList(Value) = .empty,
/// How deep the expression being lowered nests (expr.zig).
expr_depth: u32 = 0,
/// The Vir expression being lowered (expr.zig's `lower`), and each Air
/// instruction's, by index (`addInst`): `Analysis.srcs`.
expr_src: Inst.Ref = .none,
inst_srcs: std.ArrayList(Analysis.Src) = .empty,
/// A unit has a digital half (`Analysis.mixed`).
mixed: bool = false,
/// Each node row's one `probe`, in the prologue (access.zig).
probes: std.AutoHashMapUnmanaged(Air.Device.Node.Index, Air.Inst.Ref) = .empty,
/// §3.6.2 every access function name and the quantity it reads under a
/// discipline that binds it; each discipline's two names (access.zig).
access_kind: std.StringHashMapUnmanaged(Air.Device.Access) = .empty,
disc_access: std.StringHashMapUnmanaged([2][]const u8) = .empty,
disciplines_loaded: bool = false,
/// Access names more than one discipline binds, to different quantities.
access_both: std.StringHashMapUnmanaged(void) = .empty,
/// Every nature's `access` name, whether a discipline binds it or not
/// (access.zig `loadDisciplines`).
nature_access: std.StringHashMapUnmanaged(void) = .empty,
/// §9.4.1 the unconditional prints, minted at the end (syscall.zig).
deferred: std.ArrayList(@import("Sema/syscall.zig").Deferred) = .empty,
/// §5.10.3.3 the timers whose controls are read again at the end, and the
/// calls that run once while one's start or period is lowered (timer.zig).
timers: std.ArrayList(@import("Sema/timer.zig").Site) = .empty,
timer_once: ?*@import("Sema/timer.zig").Once = null,
/// §9.4.1 the `$monitor`/`$fmonitor` statements lowered so far (`monitor$arm`).
monitors: u32 = 0,
/// The target of the `<+` whose right-hand side is being lowered (contrib.zig).
contrib_target: ?@import("Sema/contrib.zig").Target = null,
/// The `$limit` call of each `device.limit_sites` row, same index
/// (limit.zig: `finish` and the seed plan report at it).
limit_srcs: std.ArrayList(Analysis.Src) = .empty,
/// §4.5.2 operator unknowns minted so far, the `<k>` of `ddt$<k>` (op.zig).
op_states: u32 = 0,
/// The slots whose last assignment so far is a static value, and the
/// `load`s of them (op.zig's `isStatic`).
static_slots: std.AutoHashMapUnmanaged(Air.Inst.Index, void) = .empty,
static_loads: std.AutoHashMapUnmanaged(Air.Inst.Index, void) = .empty,
/// §5.8.1 a short-circuit `&&`/`||` or `?:` block (`expr.zig`) whose two
/// operands are fixed for the analysis: true when both are param-static too
/// (`op.isParamStatic`), false when one reads a §4.6.1/§9.19 query.
static_blocks: std.AutoHashMapUnmanaged(Air.Inst.Index, bool) = .empty,
/// §7.3.2.1 each slot's last unconditional assignment, for finite.zig's
/// constant walk (written by control.zig `assignTo`).
slot_consts: std.AutoHashMapUnmanaged(Air.Inst.Index, Air.Inst.Ref) = .empty,
/// §9.4.3 each string slot's last unconditional constant assignment
/// (control.zig `assignTo`, func.zig's formals): `%s` of it records its
/// text (`control.knownString`).
str_consts: std.AutoHashMapUnmanaged(Air.Inst.Index, StrConst) = .empty,
/// Assignments run at the main body's entry, after the prologue (op.zig).
entry: std.ArrayList(Air.Inst.Index) = .empty,
/// §5.3.2 every named block's local, by its flat name (`u1.blk.x`), for a
/// hierarchical read (control.zig).
block_locals: std.StringHashMapUnmanaged(Slot) = .empty,
/// §6.7 a named block's or a generate block's parameter, by its flat name
/// (`myscope.p2`, `gb.k`): what a hierarchical name of it binds.
block_params: std.StringHashMapUnmanaged(struct { unit: *Unit, bind: Bind }) = .empty,
/// §5.4.1 each instance's own share of an unnamed-branch flow row several
/// instances write (contrib.zig `unitShare`): its resistive slot.
/// §5.6.8.1 every unnamed-branch potential source (source_check.zig).
potential_edges: std.ArrayList(@import("Sema/source_check.zig").Edge) = .empty,
unit_sums: std.AutoHashMapUnmanaged(struct { row: Air.Device.Contribution.Index, instance: Zcu.Instance.Index }, Air.Inst.Index) = .empty,
/// Whether some source reads a flow (contrib.zig `flowRead`): only then can
/// a `unit_sums` share be read, so only then is one kept.
flow_read: bool = true,
/// The slot ordering §9.21 array-source snapshots (table.zig).
table_effect: ?Air.Inst.Index = null,
/// Each `device.limit_slots` row's `limit$old` seed, by row (kernel.zig).
limit_seeds: std.ArrayList(Air.Inst.Ref) = .empty,
/// The user functions being inlined, outermost first (func.zig).
inlining: std.ArrayList(Inst.Index) = .empty,
/// §3.4.7 the card row an `aliasparam` of each hierarchical system
/// parameter made on the root (param.zig); the root's reads read it.
sys_alias: std.EnumArray(Zcu.SystemParam, ?Air.Device.Param.Index) = .initFill(null),
/// §9.7.3 (D2-L) the slot `$error` in an `analog initial` body sets, read
/// right after that body by a guarded synthetic `$fatal` (decl.zig,
/// syscall.zig): `.none` for a design with no such `$error`, which then
/// pays for neither the slot nor the guard. A sentinel, not `?Air.Inst.Index`:
/// `Air.Inst.Index` has no spare bit for one, so an optional of it costs a
/// second field; `Air.Inst.Ref` already reserves `.none`.
init_error: Air.Inst.Ref = .none,
/// §1.3.1 every access read: its quantity and node pair, in order
/// (contrib.zig's `checkProbes`).
branch_reads: std.ArrayList(struct { access: Air.Device.Access, hi: Air.Device.Node.Index, lo: Air.Device.Node.Index, file: Zcu.File.Index, src: Inst.Ref }) = .empty,
/// The contribution rows a reactive term was added to (contrib.zig).
react_written: std.AutoHashMapUnmanaged(Air.Device.Contribution.Index, void) = .empty,
/// §6.4.3 each paramset instance's output variables by flat name, and the
/// module variables an undescribed paramset variable hides (simprobe.zig).
ps_outputs: std.StringHashMapUnmanaged(Slot) = .empty,
ps_hidden: std.StringHashMapUnmanaged(void) = .empty,
/// §9.15 Table 9-28 "path": enclosing generate-block scopes in `decl.eachItem`
/// (`genblk1`, `g1[0].genblk1`).
gen_path: []const u8 = "",
/// §6.6.1 current `gen_for` iteration index, consumed by its immediate
/// `gen_block` to form `name[i]`.
gen_iter: ?i64 = null,
/// §12 each user system task or function call, in `device.systf` order,
/// when `zcu.vpi` (syscall.zig; `Analysis.vpi.calls`).
vpi_calls: std.ArrayList(VpiCall) = .empty,

/// What elaboration reads besides the files.
pub const Config = struct {
    roots: Roots = .all,
    /// §6.3 `--param name=value`: values for the roots' parameters.
    overrides: []const Override = &.{},
    /// An IEEE 1364 simulation (the digital lowering's): §12.2.2.1 values
    /// past an ordered list's parameters are ignored with W1161, as
    /// iverilog and old-final:lib/sim/digital do, instead of refused (E0907).
    ieee1364: bool = false,
    /// Annex C's Verilog-A subset (`--sim=verilogA`): a use of a discrete
    /// discipline is E0250 (`Sema/subset.zig`), and nothing elaborates
    /// after one.
    verilog_a: bool = false,
    /// §7.4.4 how an undeclared net's discipline resolves: Annex F.2.1
    /// (basic) or F.2.2 (detail, step 5 pushes a continuous parent's
    /// discipline down).
    discipline_resolution: enum { basic, detail } = .basic,

    /// Which uninstantiated modules elaborate. A device has one root
    /// (VAMS §6.2.2: the first such module); a simulation has every one
    /// (IEEE 1364-2005 §12.1.1).
    pub const Roots = enum { first, all };
    /// A root parameter's value given on the command line.
    pub const Override = struct { name: []const u8, value: InternPool.Index };
};

/// One analysed analog design: its body and its device tables. The caller
/// frees both with `deinit`.
/// An explicit D2A site: an instance and its event term.
pub const D2aKey = struct { instance: Zcu.Instance.Index, term: Vir.Inst.Index };
comptime {
    assert(@sizeOf(D2aKey) == 8);
}

pub const Analysis = struct {
    air: Air,
    device: Air.Device,
    /// One per `air` instruction: where it was written, for a later
    /// stage's diagnostic (`Air.Float`'s `Input.locs`); `.none` for one no
    /// expression wrote. Rule: an `alloc` or `arg` points at the
    /// declaration that made it; anything else, the Vir expression being
    /// lowered when `addInst` appended it.
    srcs: []const Src,
    /// §7.2.2 a module of the design has a digital half the analog blocks
    /// read (discrete.zig): its testbench is the mixed-signal one (§8).
    mixed: bool = false,
    /// The digital half of a `mixed` design, lowered by `digital.lower`
    /// in mixed mode (the driver fills it: the lowering reads the trees);
    /// arena-owned, so `deinit` leaves it.
    digital: ?@import("Sema/digital.zig").Lowered = null,
    /// §7.3.4 the explicit D2A sites in `__d2a<k>` order: the digital
    /// value each waits on (its flat path) and the edge; gpa-owned.
    d2a_events: []const D2aEvent = &.{},
    /// §8.5.3.6 the held variables only explicit D2A event statements
    /// assign, by flat name; gpa-owned (the names in the intern pool).
    d2a_held: []const InternPool.String = &.{},
    /// What a VPI object model reads beside the device (`zcu.vpi` only):
    /// each instance's bindings and each user call's source.
    vpi: ?Vpi = null,

    /// One explicit D2A site for the mixed runner.
    pub const D2aEvent = struct { path: InternPool.String, edge: enum(u2) { any, posedge, negedge } };

    /// A source: a file and a Vir instruction in it.
    pub const Src = struct { file: Zcu.File.Index, src: Inst.Ref };

    pub fn deinit(a: *Analysis, gpa: Allocator) void {
        gpa.free(a.d2a_events);
        gpa.free(a.d2a_held);
        a.air.deinit(gpa);
        a.device.deinit(gpa);
        gpa.free(a.srcs);
        if (a.vpi) |v| v.arena.promote(gpa).deinit();
        a.* = undefined;
    }
};

/// The bindings a VPI object model reads (`src/Sema/vpi.zig` writes them):
/// one unit per instance lowered, in `zcu.instances` order, and one call
/// per `device.systf` row. Every slice lives in `arena`.
pub const Vpi = struct {
    arena: std.heap.ArenaAllocator.State,
    units: []const VpiUnit,
    calls: []const VpiCall,
};

/// One instance's declarations and what each binds to (`Unit.binds`,
/// sorted by declaration).
pub const VpiUnit = struct {
    instance: Zcu.Instance.Index,
    /// Each declaration's first instruction (its `prev` chain's root), ascending.
    decls: []const Inst.Index,
    /// Parallel to `decls`.
    binds: []const Bind,
    vec_rows: []const Air.Device.Node.Index,
    /// §2.9 the unit's attribute specs folded in its scope, each with the
    /// item it decorates, in source order (`Sema/vpi.zig` `unitAttrs`).
    attrs: []const VpiAttr = &.{},

    /// What declaration `first` binds to, or null.
    pub fn bindOf(u: *const VpiUnit, first: Inst.Index) ?Bind {
        const at = std.sort.binarySearch(Inst.Index, u.decls, first, struct {
            fn order(key: Inst.Index, d: Inst.Index) std.math.Order {
                return std.math.order(@backingInt(key), @backingInt(d));
            }
        }.order) orelse return null;
        return u.binds[at];
    }
};

/// §2.9 one attribute spec of item `key` (a module's declaration, an
/// instance, a declaration, a process or statement block): its value
/// folded, null when it does not fold. A spec with no value is 1.
pub const VpiAttr = struct { key: Inst.Index, value: ?@import("Sema/eval.zig").Const };

/// §12 one user system task or function call: the instance that calls it,
/// its `call_sys` instruction, and whether it is a task enable.
pub const VpiCall = struct { instance: Zcu.Instance.Index, src: Inst.Index, task: bool };

/// A §3.2 value type as lowering tracks it (the `Air` operand types plus
/// §2.7 strings, which only system tasks read).
pub const Type = @import("Type.zig");

/// A lowered expression: its operand and its type.
pub const Value = struct {
    ref: Air.Inst.Ref,
    ty: Type,
};

/// §9.20 the aliases of one net that parameters choose among: the node it
/// reads when no entry's conditions hold, then each entry's target under
/// the `if` arms (of `unit`'s Vir) that enclose its call.
pub const AliasChoice = struct {
    base: Air.Device.Node.Index,
    entries: std.ArrayList(struct { target: Air.Device.Node.Index, unit: *Unit, conds: []const Block.Cond }) = .empty,
};

/// A variable's slot: its `alloc` and its type.
pub const Slot = struct { alloc: Air.Inst.Index, ty: Type };

/// What a declaration of an analysed module stands for in one instance.
pub const Bind = union(enum) {
    /// A scalar net or port: its node row (or `ground`).
    node: Air.Device.Node.Index,
    /// A §3.6.3 vector net: `len` rows from `first` in `Unit.vec_rows`,
    /// declaration order (msb first).
    vector: struct { first: u32, len: u32, msb: i64, lsb: i64 },
    /// A §3.4 parameter: its card row.
    param: Air.Device.Param.Index,
    /// A §3.2 variable.
    slot: Slot,
    /// A §3.12 named branch.
    branch: Air.Device.Branch.Index,
    /// §3.12 a vector branch or a branch array: `len` rows from `first`
    /// (the 1-based `Device.Branch.Index`) in `device.branches`, element
    /// `msb` first.
    branches: struct { first: u32, len: u32, msb: i64, lsb: i64 },
    /// A §3.12.1 port branch (`branch (<p>) pb;`): its port's node.
    port: Air.Device.Node.Index,
    /// A §6.6.1 genvar's current value, or another name with one constant.
    constant: InternPool.Index,
    /// A §3.2.2 array: `len` elements, row-major (the last subscript
    /// fastest), in `Air.arraySlots(len)` slots (one per element, or one
    /// buffer), and each dimension's `[msb, lsb]`.
    array: struct { slots: []const Air.Inst.Index, len: u32, dims: []const [2]i64, ty: Type },
};

/// One instance being lowered: its module's file and Vir, the flat-name
/// prefix the old flattener gave its declarations (`u1.`), and what each
/// of its declarations binds to.
pub const Unit = struct {
    instance: Zcu.Instance.Index,
    file: Zcu.File.Index,
    vir: *const Vir,
    module: Inst.Module,
    /// "" for the root; else the instance path below it and a `.`.
    prefix: []const u8,
    /// Keyed by a declaration's first instruction (its `prev` chain's root).
    binds: std.AutoHashMapUnmanaged(Inst.Index, Bind) = .empty,
    /// The rows of every vector net (`Bind.vector`).
    vec_rows: std.ArrayList(Air.Device.Node.Index) = .empty,
    /// §5.10 the held variables, by declaration (held.zig).
    held: std.AutoHashMapUnmanaged(Inst.Index, @import("Sema/held.zig").Why) = .empty,
    /// §7.3.1 the digital-owned values the analog blocks read, each a card
    /// row (discrete.zig).
    discrete: std.ArrayList(Inst.Index) = .empty,
    /// §7.3.6.1 the event-assigned variables a digital process reads:
    /// declaration to its assignment counter's slot (variable.zig writes,
    /// control.assignTo reads). Only a counted variable has an entry.
    counted: std.AutoHashMapUnmanaged(Inst.Index, Air.Inst.Index) = .empty,
    /// `discrete`'s runs by `discrete.Kind`, in the old flattened order:
    /// run k is `discrete.items[ends[k-1]..ends[k]]` (discrete.zig).
    discrete_ends: [5]u32 = @splat(0),
    /// §7.3.2 the digital inputs read only four-state ways, each to its
    /// `<name>__xz` row (`discrete.xz_pending` until `declare` makes it).
    xz: std.AutoHashMapUnmanaged(Vir.Inst.Index, Air.Device.Param.Index) = .empty,
    /// §7.3.4 the unit's digital set: every digital-owned value and every
    /// event a digital process triggers (discrete.zig `mark`).
    owned: std.AutoHashMapUnmanaged(Vir.Inst.Index, void) = .empty,
    /// Its explicit D2A site terms, in source order.
    d2a_terms: std.ArrayList(Vir.Inst.Index) = .empty,
    /// A declaration read inside a D2A-guarded body, to whether it is also
    /// read outside one.
    guarded: std.AutoHashMapUnmanaged(Vir.Inst.Index, bool) = .empty,
    /// A guarded value's region-1b snapshot row (`<name>__1b`).
    snaps: std.AutoHashMapUnmanaged(Vir.Inst.Index, Air.Device.Param.Index) = .empty,
    /// §7.3.1 a digital `reg` the analog block reads: its packed range and
    /// word rows (regsel.zig).
    regs: std.AutoHashMapUnmanaged(Vir.Inst.Index, @import("Sema/regsel.zig").Reg) = .empty,
    /// §7.3.1 a one-dimensional digital array's element rows (regsel.zig).
    discrete_arrays: std.AutoHashMapUnmanaged(Vir.Inst.Index, @import("Sema/regsel.zig").Array) = .empty,
    /// §7.3.4 the variables a D2A-guarded statement writes: the runner
    /// flips their guard per tick, so none is a prunable held value.
    d2a_writes: std.AutoHashMapUnmanaged(Vir.Inst.Index, void) = .empty,
    /// Its analog blocks are lowered (decl.zig).
    lowered: bool = false,
    /// A paramset instance's paramset scope: its declarations bound to
    /// their rows (param.zig).
    paramset: ?*Unit = null,
    /// The last (far) level's scope, whose `.name = expr` statements give
    /// the module its values (param_paramset.zig, mfactor.zig).
    paramset_last: ?*Unit = null,
    /// A.6.2 a non-mixed instance's constant `initial` values, by variable
    /// (discrete.zig).
    initial: std.AutoHashMapUnmanaged(Inst.Index, @import("Sema/eval.zig").Const) = .empty,
    /// A paramset scope's instance unit, whose module §6.4.3's `.name`
    /// reads (simprobe.zig).
    owner: ?*Unit = null,
    /// The variables whose value an `analog initial` or `@(...)` body
    /// leaves for a later evaluation's read (held.zig).
    carried: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty,
    /// Its module's parameter layout, built by the first `decl.envOf`
    /// (in `Sema.arena`) and borrowed by every later one.
    layout: ?@import("Sema/eval.zig").Layout = null,
    /// Its instance's folded parameter values, copied (in `Sema.arena`)
    /// beside `layout`: every `decl.envOf` starts from them.
    values: []const InternPool.Index = &.{},
};

/// `Sema.prim_bridges`' row.
pub const PrimBridge = struct { bridge: Zcu.Instance.Index, unit: Zcu.Instance.Index, net: Inst.Index };

comptime {
    assert(@sizeOf(PrimBridge) == 12);
}

/// One bridged port's two sides (`Sema.bridged`).
pub const Bridged = struct { lower: Air.Device.Node.Index, upper: Air.Device.Node.Index, bridge: Zcu.Instance.Index };

/// §5.6 what makes two contributions one row.
pub const ContribKey = struct {
    access: Air.Device.Access,
    branch: Air.Device.Branch.Index,
    hi: Air.Device.Node.Index,
    lo: Air.Device.Node.Index,
};

/// The context one body is lowered in (Zig's `Sema.Block`): the
/// instructions it collects, the instance it reads, and what the statements
/// around it restrict. A child is made for each nested body and dropped
/// when it closes, so nothing is restored by hand.
/// A string slot's constant (`str_consts`): the interned value, the Air
/// length after its `assign` (a later write to the slot voids it), and
/// whether the write was in an `analog initial` block.
pub const StrConst = struct { ref: Air.Inst.Ref, at: u32, initial: bool };

pub const Block = struct {
    parent: ?*Block,
    unit: *Unit,
    /// The body's instructions, in order.
    insts: std.ArrayList(Air.Inst.Index) = .empty,
    /// The innermost `loop` around this body (control.zig).
    loop: ?Loop = null,
    /// How many runtime conditions enclose this body (§5.8.1).
    conditional: u32 = 0,
    /// How many of them change during the analysis (not static, §5.8.1).
    runtime: u32 = 0,
    /// Inside an `analog initial` block (§5.2.1).
    analog_initial: bool = false,
    /// A `break` or `continue` ended the body: nothing more is appended.
    dead: bool = false,
    /// Inside an `@(...)` body (§5.10).
    in_event: bool = false,
    /// Inside a statement an explicit D2A site guards (§7.3.4): a digital
    /// value reads its region-1b snapshot.
    in_d2a: bool = false,
    /// The enclosing named blocks' names, each with a `.` (§5.3.2).
    path: []const u8 = "",
    /// Inside an inlined function: the `block` a `return` leaves (func.zig).
    function: ?Air.Inst.Index = null,
    /// The innermost enclosing named block (control.zig).
    label: ?*const Label = null,
    /// VerA's `vera_nodiff` (§2.9) is on here: an assigned real carries no
    /// derivative (control.zig).
    nodiff: bool = false,
    /// Inside a VerA `vera_timepoint` statement (§2.9): what it may not
    /// hold is E0530 (control.zig).
    timepoint: bool = false,
    /// VerA's `vera_interp` (§2.9) of the nearest enclosing statement that
    /// has one: true for 2 (quadratic `absdelay`), false for 1, null for
    /// none (op.zig).
    interp: ?bool = null,
    /// VerA's `vera_lte` (§2.9) of the nearest enclosing statement that has
    /// one: whether its charge sites join the host's truncation-error check
    /// (op.zig `siteLte`); null for none.
    lte: ?bool = null,
    /// Inside an unrolled analog `for` over a genvar, with no run-time loop
    /// nearer (genfor.zig): a jump is E0440.
    analog_for: bool = false,
    /// How many of `conditional` read only constants and parameters, which
    /// elaboration folds (`op.isParamStatic`; §5.6.7's test).
    param_static: u32 = 0,
    /// Inside `analog initial`: the static `if` arms enclosing this body,
    /// outermost first (condbr.zig), for a §9.20 alias a parameter chooses.
    conds: []const Cond = &.{},

    /// A loop's targets: the `block` a `break` leaves and the one a
    /// `continue` leaves (the step follows it).
    pub const Loop = struct { exit: Air.Inst.Index, cont: Air.Inst.Index };
    /// A §5.3.2 named block: its name, the `block` a `disable` leaves, and
    /// whether one does.
    pub const Label = struct { name: []const u8, exit: Air.Inst.Index, up: ?*const Label, disabled: *bool };
    /// An `if` arm: its condition, and whether the arm is its `then`.
    pub const Cond = struct { e: Inst.Ref, pol: bool };

    /// The context §4.7.1 and §5.2.1 restrict (an analog function, an
    /// analog initial block), or null.
    pub fn restricted(b: *const Block) ?[]const u8 {
        if (b.function != null) return "an analog function";
        if (b.analog_initial) return "an analog initial block";
        return null;
    }

    /// A child of `parent`: the same instance and restrictions, no instructions.
    pub fn child(parent: *Block) Block {
        return .{ .parent = parent, .unit = parent.unit, .loop = parent.loop, .conditional = parent.conditional, .runtime = parent.runtime, .analog_initial = parent.analog_initial, .in_event = parent.in_event, .path = parent.path, .function = parent.function, .label = parent.label, .nodiff = parent.nodiff, .timepoint = parent.timepoint, .interp = parent.interp, .lte = parent.lte, .analog_for = parent.analog_for, .param_static = parent.param_static, .in_d2a = parent.in_d2a, .conds = parent.conds };
    }
};

/// What `failRule` records beside the message (`Zcu.Failure`'s fields).
pub const Why = struct {
    rule: Zcu.Rule = .none,
    name: []const u8 = "",
    nums: [2]u32 = .{ 0, 0 },
    part: Zcu.Part = .whole,
    note: []const u8 = "",
    help: []const u8 = "",
    /// The did-you-mean that rewrites the report's span (`Failure.suggest`).
    suggest: []const u8 = "",
    /// A second location, in the failure's file, and its words
    /// (`Failure.label_src`, `Failure.label`).
    label_src: Inst.Ref = .none,
    label: []const u8 = "",
    /// The words beside the caret, and the text to insert at the report
    /// (`Failure.point`, `Failure.insert`).
    point: []const u8 = "",
    insert: []const u8 = "",
};

const Sema = @This();

/// Elaborates every file of `zcu` into its namespace and instance tree.
/// Diagnostics go to `zcu.failed`; only running out of memory fails.
/// Asserts that nothing was elaborated before.
pub fn elaborate(zcu: *Zcu, config: Config) Allocator.Error!void {
    assert(zcu.instances.len == 0);
    assert(zcu.modules.count() == 0);
    var arena_state: std.heap.ArenaAllocator = .init(zcu.gpa);
    defer arena_state.deinit();
    var s: Sema = .{ .zcu = zcu, .gpa = zcu.gpa, .arena = arena_state.allocator(), .config = config };
    try netlist.shadows(&s);
    try namespace(&s);
    if (config.verilog_a) {
        const before = zcu.failed.len;
        try subset.run(&s);
        if (zcu.failed.len != before) return;
    }
    try checks.run(&s);
    const roots = try pickRoots(&s);
    const waiting = try walk.run(&s, roots);
    try defparam.scoped(&s, waiting);
    try connect.run(&s, waiting);
    try defparam.reportUnused(&s, waiting);
    assert(zcu.instances.len >= roots.len);
}

/// Lowers the elaborated design under `zcu.instances[0]` (its first root
/// and every instance below it) into one `Air` body and its device tables
/// (old-final:docs/rewrite/lower.md). Diagnostics go to `zcu.failed`; null when one
/// of them is an error, or when the design reads a data file not answered
/// yet: `zcu.data_want` names it, and after `zcu.answerData` this runs
/// again (each pass from the start, its diagnostics dropped). Asserts that
/// `zcu` was elaborated and no request is pending.
pub fn analyze(zcu: *Zcu) Allocator.Error!?Analysis {
    assert(zcu.instances.len != 0);
    assert(zcu.data_want == null);
    var arena_state: std.heap.ArenaAllocator = .init(zcu.gpa);
    defer arena_state.deinit();
    var s: Sema = .{ .zcu = zcu, .gpa = zcu.gpa, .arena = arena_state.allocator(), .config = .{}, .air = try Air.Builder.init(zcu.gpa) };
    defer s.air.deinit(zcu.gpa);
    errdefer s.device.deinit(zcu.gpa);
    const failed_before = zcu.failed.len;
    const main = try lower_decl.run(&s);
    if (zcu.data_want != null) {
        zcu.failed.shrinkRetainingCapacity(failed_before);
        s.device.deinit(zcu.gpa);
        return null;
    }
    for (zcu.failed.items(.code)[failed_before..]) |c| if (@tagName(c)[0] == 'E') {
        s.device.deinit(zcu.gpa);
        return null;
    };
    try @import("Sema/limit.zig").finish(&s);
    var air = try s.air.finish(zcu.gpa, main);
    errdefer air.deinit(zcu.gpa);
    assert(air.mainBody().len == main.len);
    try @import("Sema/string.zig").finish(&s, &air);
    const srcs = try zcu.gpa.alloc(Analysis.Src, air.instructions.len);
    errdefer zcu.gpa.free(srcs);
    @memset(srcs, .{ .file = @fromBackingInt(0), .src = .none });
    const n = @min(srcs.len, s.inst_srcs.items.len);
    @memcpy(srcs[0..n], s.inst_srcs.items[0..n]);
    const d2a = try @import("Sema/discrete.zig").exportD2a(&s);
    const vpi = if (zcu.vpi) try @import("Sema/vpi.zig").exportUnits(&s, zcu.gpa) else null;
    return .{ .air = air, .device = s.device, .srcs = srcs, .mixed = s.mixed, .d2a_events = d2a.events, .d2a_held = d2a.held, .vpi = vpi };
}

/// Appends `inst` to `b`'s body and returns it as an operand.
pub fn addInst(s: *Sema, b: *Block, inst: Air.Inst) Allocator.Error!Air.Inst.Ref {
    const i = try s.air.addInst(s.gpa, inst);
    try s.setSrc(i, b.unit.file, s.expr_src);
    try b.insts.append(s.arena, i);
    assert(b.insts.items[b.insts.items.len - 1] == i);
    return .fromIndex(i);
}

/// Records where instruction `i` was written (`Analysis.srcs`): grows
/// `inst_srcs` with `.none` up to `i`, as `addInst` always did, then
/// writes its entry. A caller that already called `addInst` for `i` calls
/// this again to override the source `addInst` guessed (an `alloc` or
/// `arg`'s declaration, never the expression being lowered when it was
/// minted).
pub fn setSrc(s: *Sema, i: Air.Inst.Index, file: Zcu.File.Index, src: Inst.Ref) Allocator.Error!void {
    const k = @backingInt(i);
    assert(k < s.air.instructions.len);
    if (s.inst_srcs.items.len <= k) try s.inst_srcs.appendNTimes(s.arena, .{ .file = file, .src = .none }, k + 1 - s.inst_srcs.items.len);
    s.inst_srcs.items[k] = .{ .file = file, .src = src };
    assert(s.inst_srcs.items.len > k);
}

/// Appends a diagnostic to `zcu.failed`.
pub fn fail(s: *Sema, code: Diag.Code, file: Zcu.File.Index, src: Inst.Ref, comptime fmt: []const u8, args: anytype) Allocator.Error!void {
    assert(@backingInt(file) < s.zcu.files.len);
    const text = try std.fmt.allocPrint(s.arena, fmt, args);
    const message = try s.zcu.intern_pool.getString(s.gpa, text);
    const before = s.zcu.failed.len;
    try s.zcu.failed.append(s.gpa, .{ .code = code, .file = file, .src = src, .message = message });
    assert(s.zcu.failed.len == before + 1);
}

/// `fail` naming the rule that refused, what its old words quote, and the
/// part of the instance it is about.
pub fn failRule(s: *Sema, why: Why, code: Diag.Code, file: Zcu.File.Index, src: Inst.Ref, comptime fmt: []const u8, args: anytype) Allocator.Error!void {
    assert(why.rule != .none or why.part != .whole or why.note.len + why.help.len + why.suggest.len + why.label.len + why.point.len + why.insert.len != 0);
    assert((why.label_src == .none) == (why.label.len == 0));
    try s.fail(code, file, src, fmt, args);
    const row = s.zcu.failed.len - 1;
    s.zcu.failed.items(.rule)[row] = why.rule;
    s.zcu.failed.items(.name)[row] = try s.zcu.intern_pool.getString(s.gpa, why.name);
    s.zcu.failed.items(.nums)[row] = why.nums;
    s.zcu.failed.items(.part)[row] = why.part;
    s.zcu.failed.items(.note)[row] = try s.zcu.intern_pool.getString(s.gpa, why.note);
    s.zcu.failed.items(.help)[row] = try s.zcu.intern_pool.getString(s.gpa, why.help);
    s.zcu.failed.items(.suggest)[row] = try s.zcu.intern_pool.getString(s.gpa, why.suggest);
    s.zcu.failed.items(.label_src)[row] = why.label_src;
    s.zcu.failed.items(.label)[row] = try s.zcu.intern_pool.getString(s.gpa, why.label);
    s.zcu.failed.items(.point)[row] = try s.zcu.intern_pool.getString(s.gpa, why.point);
    s.zcu.failed.items(.insert)[row] = try s.zcu.intern_pool.getString(s.gpa, why.insert);
}

/// `fail` about argument `k` of call `call`, whose written arguments are
/// `args`: at the argument's own instruction when it has one (its main
/// token, the old `mainTok(arg)`), else at the call with `Part.arg` (a
/// literal has no instruction; `locate.part` finds its token).
pub fn failArg(s: *Sema, code: Diag.Code, file: Zcu.File.Index, call: Inst.Ref, args: []const Inst.Ref, k: usize, comptime fmt: []const u8, fmt_args: anytype) Allocator.Error!void {
    // A literal's instruction carries no token (`locate.inst`).
    const vir = &s.zcu.files.items(.vir)[@backingInt(file)];
    if (k < args.len and @import("Sema/locate.zig").hasToken(vir, args[k])) return s.fail(code, file, args[k], fmt, fmt_args);
    return s.failRule(.{ .part = .{ .arg = @intCast(k) } }, code, file, call, fmt, fmt_args);
}

/// The cell an instance of `cell` at absolute path `path` binds under the
/// root configuration (§13.3.1.6: an `instance` clause first, then a
/// `cell` clause), else `cell`.
pub fn bound(s: *Sema, cell: InternPool.String, path: []const u8) InternPool.String {
    assert(cell != .empty);
    assert(path.len != 0);
    if (s.uses.count() == 0) return cell;
    if (s.uses.get(path)) |c| return c;
    return s.uses.get(s.zcu.intern_pool.stringToSlice(cell)) orelse cell;
}

// ---- private ----

/// IEEE 1364-2005 §13.3.1.1: the root configuration (the one no other
/// names in a `use ...:config` clause) names the top-level cells in its
/// `design` statement (`lib.cell` or `cell`); appends them to `roots` and
/// records its `instance`/`cell ... use` clauses in `s.uses`. Returns
/// whether the design has a configuration naming any cell. Under a library
/// map `library.zig` binds by the configurations' every rule instead.
/// ponytail: without a map, one level of configuration (a `:config` use
/// binds that configuration's first design cell, not its rules), and
/// `liblist` clauses bind nothing.
fn configRoots(s: *Sema, roots: *std.ArrayList(Zcu.Decl)) Allocator.Error!bool {
    assert(roots.items.len == 0);
    const zcu = s.zcu;
    var configs: std.ArrayList(library.ConfigRef) = .empty;
    for (0..zcu.files.len) |f| {
        const file: Zcu.File.Index = @fromBackingInt(@intCast(f));
        const vir = zcu.fileVir(file);
        for (vir.decls(), 0..) |d, k| if (d.kind == .config)
            try configs.append(s.arena, .{ .vir = vir, .c = vir.extraData(Inst.Config, vir.instructions.items(.data)[@backingInt(d.inst)].pl_node.payload_index), .decl = .{ .file = file, .index = @fromBackingInt(@intCast(k)) } });
    }
    if (configs.items.len == 0) return false;
    const root_at = (try library.rootConfig(s, configs.items)) orelse return false;
    const root = configs.items[root_at];
    if (zcu.decl_lib.count() != 0) {
        try library.roots(s, configs.items, @intCast(root_at), roots);
        return roots.items.len != 0;
    }
    for (root.vir.list(Vir.String, root.c.design)) |cell| {
        const text = root.vir.string(cell);
        const m = zcu.modules.get(try zcu.intern_pool.getString(s.gpa, cellOf(text))) orelse {
            try library.designCellMissing(s, root, text);
            continue;
        };
        try roots.append(s.arena, m);
    }
    for (root.vir.list(Vir.String, root.c.rules)) |r| {
        const w = try ruleWords(s, root.vir.string(r));
        if (w.len != 4 or !std.mem.eql(u8, w[2], "use")) continue;
        if (!std.mem.eql(u8, w[0], "instance") and !std.mem.eql(u8, w[0], "cell")) continue;
        var target = cellOf(w[3]);
        if (std.mem.endsWith(u8, w[3], ":config")) for (configs.items) |cfg| {
            if (!std.mem.eql(u8, cfg.vir.string(cfg.c.name), target)) continue;
            const design = cfg.vir.list(Vir.String, cfg.c.design);
            if (design.len != 0) target = cellOf(cfg.vir.string(design[0]));
        };
        const key = if (std.mem.eql(u8, w[0], "cell")) cellOf(w[1]) else w[1];
        try s.uses.put(s.arena, key, try zcu.intern_pool.getString(s.gpa, target));
    }
    return roots.items.len != 0;
}

/// Fills `modules` (the last unit of each name wins, IEEE 1364-2005
/// §13.2.1.1; W1152 for a user module defined again), `paramsets` (all, in
/// order), `disciplines` and `natures`, in file then source order.
fn namespace(s: *Sema) Allocator.Error!void {
    assert(s.zcu.modules.count() == 0);
    const zcu = s.zcu;
    for (0..zcu.files.len) |f| {
        const file: Zcu.File.Index = @fromBackingInt(@intCast(f));
        const vir = zcu.fileVir(file);
        for (vir.decls(), 0..) |d, k| {
            const decl: Zcu.Decl = .{ .file = file, .index = @fromBackingInt(@intCast(k)) };
            switch (d.kind) {
                .module, .macromodule, .connectmodule, .primitive => {
                    const name = try zcu.intern_pool.getString(s.gpa, vir.string(d.name));
                    const gop = try zcu.modules.getOrPut(s.gpa, name);
                    // §13.2.1.1 a cell defined again in its own library.
                    if (gop.found_existing and !zcu.isBuiltin(gop.value_ptr.*) and !zcu.isBuiltin(decl) and std.mem.eql(u8, zcu.libraryOf(gop.value_ptr.*), zcu.libraryOf(decl)))
                        try s.failRule(.{ .rule = .cell_again, .name = try std.fmt.allocPrint(s.arena, "{s}.{s}", .{ zcu.libraryOf(decl), vir.string(d.name) }) }, .W1152, file, d.inst.toRef(), "`{s}` is defined again; this later definition is the module", .{vir.string(d.name)});
                    gop.value_ptr.* = decl;
                },
                .paramset => try zcu.paramsets.append(s.gpa, decl),
                .discipline => try zcu.disciplines.put(s.gpa, try zcu.intern_pool.getString(s.gpa, vir.string(d.name)), decl),
                .nature => try zcu.natures.put(s.gpa, try zcu.intern_pool.getString(s.gpa, vir.string(d.name)), decl),
                .connectrules, .config => {},
            }
        }
    }
    // §13.2.3 under a library map, each library's cells.
    if (zcu.decl_lib.count() != 0) try library.index(s);
}

/// §6.2.2/IEEE 1364-2005 §12.1.1 the roots: each user module that no
/// instance names (an instance of a paramset names its chain's module), in
/// file then source order, the last of its name. Under `.first`, only the
/// first, or when every module is instantiated the first module, so E0905
/// names the cycle. A connect module is placed by §7.6 insertion, never a
/// root.
fn pickRoots(s: *Sema) Allocator.Error![]const Zcu.Decl {
    assert(s.zcu.instances.len == 0);
    const zcu = s.zcu;
    var named: std.AutoHashMapUnmanaged(InternPool.String, void) = .empty;
    for (0..zcu.files.len) |f| {
        const vir = zcu.fileVir(@fromBackingInt(@intCast(f)));
        for (vir.instructions.items(.tag), vir.instructions.items(.data)) |tag, data| {
            if (tag != .instance) continue;
            const inst = vir.extraData(Inst.Instance, data.pl_node.payload_index);
            const target = try zcu.intern_pool.getString(s.gpa, vir.string(inst.target));
            try named.put(s.arena, target, {});
            try paramset.chainEnds(s, target, &named);
            // E.2.1 a netlist card names a module regardless of case (the
            // walk's `netlist.moduleNamed`); an exact match wins.
            // ponytail: any file's instance, not only a netlist module's; a
            // mis-cased Verilog instance is E0904 in the walk anyway.
            if (zcu.modules.get(target) == null) if (netlist.userModuleNamed(s, vir.string(inst.target))) |m| try named.put(s.arena, m, {});
        }
    }
    var roots: std.ArrayList(Zcu.Decl) = .empty;
    if (s.config.roots == .all) if (try configRoots(s, &roots)) return roots.items;
    var first: ?Zcu.Decl = null;
    for (0..zcu.files.len) |f| {
        const file: Zcu.File.Index = @fromBackingInt(@intCast(f));
        const vir = zcu.fileVir(file);
        for (vir.decls(), 0..) |d, k| {
            if (d.kind != .module and d.kind != .macromodule) continue;
            if (zcu.isBuiltin(.{ .file = file, .index = @fromBackingInt(@intCast(k)) })) continue;
            const name = try zcu.intern_pool.getString(s.gpa, vir.string(d.name));
            const last = zcu.modules.get(name).?;
            if (first == null) first = last;
            if (named.contains(name)) continue;
            const seen = for (roots.items) |r| {
                if (std.meta.eql(r, last)) break true;
            } else false;
            if (!seen) try roots.append(s.arena, last);
        }
    }
    if (roots.items.len == 0 and s.config.roots == .first) if (first) |m| try roots.append(s.arena, m);
    if (s.config.roots == .first and roots.items.len > 1) roots.shrinkRetainingCapacity(1);
    return roots.items;
}
