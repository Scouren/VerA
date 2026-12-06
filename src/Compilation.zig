//! The compilation (Zig's `src/Compilation.zig`, docs/ARCHITECTURE.md): a
//! `Config` in; the artifact it names, the text `main` prints and one
//! diagnostic bundle out. The only place that reads files, owns threads,
//! divides the work into jobs and decides how many run at once. Every
//! stage is a merged module called as a pure function over one input:
//! the `vams` Preprocessor, Parse and AstGen, `vams.spice`, `sema`'s
//! elaboration and its analog and digital lowering, the `Air` passes,
//! `codegen`, `link`, `std_sim`. A stage that needs a file raises a
//! request; `read` answers every one.
//!
//! ```zig
//! var comp = try Compilation.create(gpa, io, config);
//! defer comp.destroy();
//! try comp.update();
//! var errors = try comp.getAllErrors();
//! defer errors.deinit(gpa);
//! ```
//!
//! Cites: VAMS-2023 §10 (preprocessing is serial over the units, §3.1 of
//! the plan), annex E.2; IEEE 1364-2005 §13.4.1, §13.2 (`libmap`,
//! `unit_libs`, `lib_order`). Each stage cites its own.
//!
//! Contents:
//! - fields `gpa`, `io`, `arena_state`, `config`, `queue`, `next_job`, `reads`, `real_paths`, `pp`, `netlist`, `libmap`, `unit_libs`, `lib_order`, `units`, `zcu`, `analysis`, `float`, `liveness`, `setup`, `device`, `bench`, `lowered`, `wip`, `outputs`, `stopped`
//! - `pub const Config`, `pub const Job`, `pub const Unit`, `pub const Read`, `pub const RealPath`, `pub const Outputs`, `pub const jobs_max`
//! - `pub fn create(gpa: Allocator, io: Io, config: Config) Allocator.Error!*Compilation`
//! - `pub fn destroy(comp: *Compilation) void`
//! - `pub fn update(comp: *Compilation) UpdateError!void`, `pub const UpdateError`
//! - `pub fn getAllErrors(comp: *Compilation) Allocator.Error!Diag`
//! - `pub fn sources(comp: *Compilation) Allocator.Error![]const Diag.Source`
//! - `pub fn read(comp: *Compilation, path: []const u8) Allocator.Error!Read`
//! - `pub fn realPath(comp: *Compilation, path: []const u8) Allocator.Error!RealPath`
//! - `pub fn arena(comp: *Compilation) Allocator`
//! - `pub fn reportRun(comp: *Compilation, s: *const std_sim.State, result: std_sim.State.Error!void) !void`
//! - `pub fn relocate(out: vams.Preprocessor.Output, start: u32, end: u32) Diag.Loc`
//! - `pub fn instLocs(a: Allocator, comp: *Compilation) Allocator.Error![]const vams.Diag.Loc`
//! - `pub fn exitStatus(d: Diag) u8`
//! - `pub fn disciplineResolution`, `pub fn scratchDir`, `pub fn verifyAir`: reached by `tests/unit/compilation_tests.zig`
//!
//! Below `// ---- private ----` the jobs sit in the order they run: read,
//! spice, preprocess, astgen, sema, air passes, codegen, link, digital,
//! errors.

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Io = std.Io;
const vams = @import("vams");
const sema = @import("sema");
const Air = @import("air");
const link = @import("link");
const codegen = @import("codegen");
const InternPool = @import("intern_pool");
const libmap_reader = vams.libmap;
const std_sim = @import("std_sim");
const Inst = vams.Vir.Inst;
const legacy = @import("Compilation/legacy.zig");
const Diag = vams.Diag;
const Zcu = sema.Zcu;

/// The compilation's settings, resolved.
pub const Config = @import("Compilation/Config.zig");

gpa: Allocator,
io: Io,
/// Everything that lives as long as the compilation: read bytes, paths,
/// the preprocessed texts, the outputs' slices.
arena_state: std.heap.ArenaAllocator,
config: Config,
/// The jobs in the order they run; each job queues its successors.
queue: std.ArrayList(Job) = .empty,
/// The first job of `queue` not run yet.
next_job: u32 = 0,
/// Every file the compilation read, by the path asked: the one reader.
reads: std.StringArrayHashMapUnmanaged(Read) = .empty,
/// Every path the compilation resolved (`realPath`), by the path asked:
/// the only other filesystem touch (symlink resolution).
real_paths: std.StringArrayHashMapUnmanaged(RealPath) = .empty,
pp: vams.Preprocessor,
/// Annex E.2's netlist (`--spice`), read before preprocessing.
netlist: ?vams.spice.Netlist = null,
/// IEEE 1364-2005 §13.2: the library maps read, when `config.libmaps` or
/// `config.search` named any (`libraries`).
libmap: ?libmap_reader.Output = null,
/// §13.2.1.1: the library each of `config.paths` placed into, by index,
/// in the arena; borrowed by `zcu.decl_lib` through `assignLibraries`.
unit_libs: []const InternPool.String = &.{},
/// §13.5.1/§13.7.1: the search order, in the arena; borrowed by
/// `zcu.lib_order`.
lib_order: []const InternPool.String = &.{},
/// The texts AstGen ran over, one per `Zcu` file, in file order.
units: std.ArrayList(Unit) = .empty,
zcu: Zcu,
analysis: ?sema.Sema.Analysis = null,
float: ?Air.Float = null,
/// `airPasses`' liveness of the analysed body, in the arena.
liveness: ?Air.Liveness = null,
/// `airPasses`' data invariance of the analysed body, in the arena.
setup: ?Air.Setup.Result = null,
/// The device `codegen` wrote; its text on `gpa`.
device: ?link.Output = null,
/// `--emit-exe`/`--run`: the input's `//!` testbench directives.
bench: ?codegen.exe.Spec = null,
lowered: ?sema.digital.Lowered = null,
/// The diagnostics of the stages that report through a `Wip` (the SPICE
/// reader, the float verdict) and of the compilation itself.
wip: Diag.Wip,
outputs: Outputs = .{},
/// A job found an error: no successor was queued.
stopped: bool = false,

/// One step of `update`, run in queue order (docs/ARCHITECTURE.md's fixed order).
pub const Job = union(enum) {
    read_inputs,
    spice,
    preprocess,
    /// Parse and AstGen of `units[i]`; the jobs of one batch run at once.
    astgen: u32,
    sema_top,
    sema_analog,
    sema_digital,
    air_passes,
    codegen: codegen.Backend,
    link: enum { check, so },
    run_digital,
};

/// Most jobs one update queues: one per stage and one per unit, so a
/// longer queue is a loop.
pub const jobs_max: u32 = 1 << 16;

/// One AstGen'd text: the preprocessor's output (borrowed from `pp`), its
/// tree and its Vir, and how many of its leading modules are built in.
pub const Unit = struct {
    text: [:0]const u8,
    tree: vams.Ast,
    vir: vams.Vir,
    builtins: u32,
};

/// A read's outcome: the bytes, or the error that stopped it.
pub const Read = union(enum) { bytes: []const u8, failed: anyerror };

/// A `realPath` outcome: the resolved path, or the error that stopped it.
pub const RealPath = union(enum) { path: []const u8, failed: anyerror };

/// What `main` prints and returns; every slice in the arena.
pub const Outputs = struct {
    /// stdout: device text, a transcript, an artifact's path.
    out: std.ArrayList(u8) = .empty,
    /// Plain lines printed on stderr ahead of the diagnostics.
    err: std.ArrayList(u8) = .empty,
    /// The exit status when the diagnostics hold no error: 0, or 1/2 for a
    /// refusal written on `err` (a failed bundle's is `exitStatus`).
    status: u8 = 0,
    /// `--emit-exe`/`--run`: the built testbench, which `main` prints or
    /// runs with `plusargs` (IEEE 1364-2005 §17.10).
    exe: ?[]const u8 = null,
    plusargs: []const []const u8 = &.{},
};

/// Every way `update` fails rather than reports.
pub const UpdateError = Allocator.Error || Io.Writer.Error || std.Thread.SpawnError || error{TooManyJobs};

const Compilation = @This();

/// A compilation of `config`, nothing read yet. `config`'s slices are
/// borrowed until `destroy`.
pub fn create(gpa: Allocator, io: Io, config: Config) Allocator.Error!*Compilation {
    assert(config.paths.len != 0);
    assert(config.thread_limit >= 1);
    const comp = try gpa.create(Compilation);
    errdefer gpa.destroy(comp);
    comp.* = .{
        .gpa = gpa,
        .io = io,
        .arena_state = .init(gpa),
        .config = config,
        .pp = undefined,
        .zcu = try .init(gpa),
        .wip = .init(gpa),
    };
    comp.wip.levels = config.levels;
    comp.pp = .init(gpa, .{
        .include_dirs = config.include_dirs,
        .defines = config.defines,
        .std_defs = config.std_defs and !config.digital(),
        .spice_primitives = !config.digital(),
        .require_std_includes = true,
        .std_1364 = @backingInt(config.language) < @backingInt(vams.Ast.KeywordSet.vams_2_3),
    });
    return comp;
}

/// Frees everything the compilation owns.
pub fn destroy(comp: *Compilation) void {
    const gpa = comp.gpa;
    for (comp.units.items) |*u| {
        u.tree.deinit(gpa);
        u.vir.deinit(gpa);
    }
    comp.units.deinit(gpa);
    if (comp.analysis) |*a| a.deinit(gpa);
    if (comp.float) |*f| f.deinit(gpa);
    if (comp.device) |d| gpa.free(d.text);
    if (comp.netlist) |*n| n.deinit();
    comp.zcu.deinit();
    comp.pp.deinit();
    comp.wip.deinit();
    comp.queue.deinit(gpa);
    comp.reads.deinit(gpa);
    comp.real_paths.deinit(gpa);
    comp.arena_state.deinit();
    gpa.destroy(comp);
}

/// The compilation's arena.
pub fn arena(comp: *Compilation) Allocator {
    return comp.arena_state.allocator();
}

/// Runs every job (Zig's `performAllTheWork`): reading, preprocessing
/// (serial, command-line order), then one AstGen job per unit (at most
/// `thread_limit` at once, each on a `Config.stack_size` worker), the
/// elaboration, the analog or digital lowering, the passes, the backend
/// and the link. A stage that reports an error stops the queue; what it
/// reported is `getAllErrors`'. Runs once.
pub fn update(comp: *Compilation) UpdateError!void {
    assert(comp.queue.items.len == 0);
    try comp.queue.append(comp.gpa, .read_inputs);
    var n: u32 = 0;
    while (comp.next_job < comp.queue.items.len) : (n += 1) {
        if (n == jobs_max) return error.TooManyJobs;
        const job = comp.queue.items[comp.next_job];
        comp.next_job += 1;
        switch (job) {
            .astgen => try comp.astgenBatch(),
            else => try comp.runJob(job),
        }
    }
    assert(comp.next_job == comp.queue.items.len);
}

/// The diagnostics of every stage, merged into one bundle in source order
/// (Zig's `getAllErrorsAlloc`); owned by the caller (`Diag.deinit(gpa)`).
pub fn getAllErrors(comp: *Compilation) Allocator.Error!Diag {
    return bundle(comp);
}

/// The bytes at `path`, read once: the compilation's one reader, which
/// every request of every stage goes through.
pub fn read(comp: *Compilation, path: []const u8) Allocator.Error!Read {
    if (comp.reads.get(path)) |r| return r;
    for (comp.config.overlays) |o| if (std.mem.eql(u8, o.path, path)) return .{ .bytes = o.bytes };
    const a = comp.arena();
    const r: Read = if (path.len == 0) .{ .failed = error.FileNotFound } else if (Io.Dir.cwd().readFileAlloc(comp.io, path, a, .limited(std.math.maxInt(u32)))) |b|
        .{ .bytes = b }
    else |e|
        .{ .failed = e };
    try comp.reads.put(comp.gpa, try a.dupe(u8, path), r);
    assert(comp.reads.contains(path));
    return r;
}

/// `path` resolved (symlinks included), once: the only other filesystem
/// touch. §13.2.1 matches a map's specifications against a command-line
/// path by comparing both sides resolved alike.
pub fn realPath(comp: *Compilation, path: []const u8) Allocator.Error!RealPath {
    if (comp.real_paths.get(path)) |r| return r;
    const a = comp.arena();
    const r: RealPath = if (Io.Dir.cwd().realPathFileAlloc(comp.io, path, a)) |p|
        .{ .path = p }
    else |e|
        .{ .failed = e };
    try comp.real_paths.put(comp.gpa, try a.dupe(u8, path), r);
    assert(comp.real_paths.contains(path));
    return r;
}

// ---- private ----

/// Queues `job` after the ones queued so far.
fn queueJob(comp: *Compilation, job: Job) Allocator.Error!void {
    assert(comp.queue.items.len < jobs_max);
    try comp.queue.append(comp.gpa, job);
}

fn runJob(comp: *Compilation, job: Job) UpdateError!void {
    assert(!comp.stopped);
    const next: ?Job = switch (job) {
        .read_inputs => if (try readInputs(comp)) (if (comp.config.spice_path != null or comp.netlist != null) .spice else .preprocess) else null,
        .spice => if (try spiceJob(comp)) .preprocess else null,
        .preprocess => if (try preprocessJob(comp)) .{ .astgen = 0 } else null,
        .astgen => unreachable, // `update` runs these in batches.
        .sema_top => if (try semaTop(comp)) (if (comp.config.digital()) .sema_digital else .sema_analog) else null,
        .sema_analog => if (try semaAnalog(comp)) .air_passes else null,
        .sema_digital => try semaDigital(comp),
        .air_passes => if (try airPassesJob(comp)) try analogBackend(comp) else null,
        .codegen => |b| try codegenJob(comp, b),
        .link => |t| try linkJob(comp, t),
        .run_digital => try runDigital(comp),
    };
    if (next) |j| try comp.queueJob(j) else comp.stopped = true;
}

/// Runs every `astgen` job queued from the current one on, up to
/// `thread_limit` at once, then queues `sema_top`.
fn astgenBatch(comp: *Compilation) UpdateError!void {
    const first = comp.next_job - 1;
    while (comp.next_job < comp.queue.items.len and comp.queue.items[comp.next_job] == .astgen) comp.next_job += 1;
    const jobs = comp.queue.items[first..comp.next_job];
    assert(jobs.len == comp.units.items.len);
    var group: Io.Group = .init;
    var failed: std.atomic.Value(bool) = .init(false);
    var oom: std.atomic.Value(bool) = .init(false);
    // Io.Threaded's limits (`thread_limit - 1` workers, as Zig's main sets
    // them) bound how many run at once; past them a job runs here.
    for (jobs) |j| group.concurrent(comp.io, astgenJob, .{ comp, j.astgen, &failed, &oom }) catch
        astgenJob(comp, j.astgen, &failed, &oom);
    group.await(comp.io) catch {};
    if (oom.load(.monotonic)) return error.OutOfMemory;
    if (failed.load(.monotonic)) {
        comp.stopped = true;
        return;
    }
    try comp.queueJob(.sema_top);
}

test {
    _ = Config;
    _ = libmap_reader;
}

// -- frontend --

/// Most file requests one reader raises before the compilation gives up
/// on it: each answer is a distinct path, so past this the input names
/// more files than any design (the preprocessor's own `files_max`).
const requests_max: u32 = vams.Preprocessor.files_max;

/// A unit's Vir before AstGen (and after a parse error): nothing to free.
const empty_vir: vams.Vir = .{ .instructions = .empty, .extra = &.{}, .string_bytes = &.{}, .diag = .empty };

/// The SPICE netlist unit's name, as `__FILE__` and a diagnostic print it.
const netlist_unit = "spice_netlist.vams";

/// Reads every input and the `--protect-keys` file. A source that cannot
/// be read is the old driver's line and status: 2 for the compiled one,
/// 1 for a `.v` library unit after it. IEEE 1364-2005 §13.2: with a
/// `--libmap` or `-L`, `libraries` places every path and resolves the
/// search order between the first path and the rest, as the old driver
/// read them in that order too.
fn readInputs(comp: *Compilation) !bool {
    const c = comp.config;
    assert(c.paths.len != 0);
    switch (try comp.read(c.paths[0])) {
        .bytes => {},
        .failed => |e| {
            try readFailed(comp, c.paths[0], e);
            comp.outputs.status = 2;
            return false;
        },
    }
    if (c.libmaps.len != 0 or c.search.len != 0) {
        if (!try libraries(comp)) {
            comp.outputs.status = 1;
            return false;
        }
    }
    for (c.paths[1..]) |p| switch (try comp.read(p)) {
        .bytes => {},
        .failed => |e| {
            try readFailed(comp, p, e);
            comp.outputs.status = 1;
            return false;
        },
    };
    if (c.protect_keys) |p| {
        const text = switch (try comp.read(p)) {
            .bytes => |b| b,
            .failed => |e| {
                try readFailed(comp, p, e);
                comp.outputs.status = 1;
                return false;
            },
        };
        comp.pp.options.protect_keys = vams.Preprocessor.protect.parseKeys(comp.arena(), text) catch |e| {
            try comp.outputs.err.print(comp.arena(), "error: --protect-keys {s}: not a key file ({t})\n", .{ p, e });
            comp.outputs.status = 1;
            return false;
        };
    }
    // The testbench's `//!` directives, read up front as the old spine
    // does: a malformed one refuses before anything is analysed.
    if ((c.target == .exe or c.target == .run or c.target == .vpi_lib) and !c.digital()) {
        comp.bench = codegen.exe.Spec.parse(comp.arena(), (try comp.read(c.paths[0])).bytes, null) catch |e| {
            if (e == error.OutOfMemory) return error.OutOfMemory;
            try comp.outputs.err.print(comp.arena(), "error: {s}: `//!` directive: {t}\n", .{ c.paths[0], e });
            comp.outputs.status = 2;
            return false;
        };
    }
    // E.1.1: without `--spice`, a testbench's own `//! spice` cards are the
    // netlist, read beside the source (the old spine's `harness.spice`).
    if (c.spice_path == null and (c.target == .exe or c.target == .run) and !c.digital()) {
        const cards = try spiceCards(comp.arena(), (try comp.read(c.paths[0])).bytes);
        if (cards.len != 0) comp.netlist = .init(comp.gpa, c.paths[0], cards);
    }
    return true;
}

/// Annex E.2: reads the netlist (`--spice`'s file, or the `//! spice`
/// cards), answering its `.INCLUDE`/`.LIB` requests. A refusal stops the
/// compilation (reported by `errors`).
fn spiceJob(comp: *Compilation) !bool {
    if (comp.netlist == null) {
        const path = comp.config.spice_path.?;
        const text = switch (try comp.read(path)) {
            .bytes => |b| b,
            .failed => |e| {
                try readFailed(comp, path, e);
                comp.outputs.status = 2;
                return false;
            },
        };
        comp.netlist = .init(comp.gpa, path, text);
    }
    const n = &comp.netlist.?;
    var asked: u32 = 0;
    while (try n.run()) |req| : (asked += 1) {
        if (asked == requests_max) return error.OutOfMemory;
        switch (req) {
            .file => |want| try n.answer(switch (try comp.read(want.path)) {
                .bytes => |b| b,
                .failed => |e| e,
            }),
        }
    }
    return n.output().refusals.len == 0;
}

/// Preprocesses the units in command-line order: the netlist's modules
/// first (they are built in), then each input, then each `.HDL` source.
/// Answers every `include request; an error ends it.
fn preprocessJob(comp: *Compilation) !bool {
    const pp = &comp.pp;
    if (comp.netlist) |*n| {
        const out = n.output();
        if (out.modules != 0) try pp.addUnit(netlist_unit, out.text);
    }
    for (comp.config.paths) |p| try pp.addUnit(p, (try comp.read(p)).bytes);
    if (comp.netlist) |*n| for (n.output().hdl) |p| switch (try comp.read(p)) {
        .bytes => |b| try pp.addUnit(p, b),
        .failed => |e| {
            try readFailed(comp, p, e);
            comp.outputs.status = 2;
            return false;
        },
    };
    var asked: u32 = 0;
    while (try pp.run()) |req| : (asked += 1) {
        if (asked == requests_max) return error.OutOfMemory;
        switch (req) {
            .file => |want| try pp.answer(switch (try comp.read(want.path)) {
                .bytes => |b| b,
                .failed => null,
            }),
        }
    }
    const out = pp.output();
    if (out.failed) return false;
    // Annex C.4: Verilog-A has no `default_discipline (a `resetall resets
    // one); each is refused where it stands, and the parse still runs.
    if (comp.config.sim == .verilog_a) for (out.directives.disciplines) |d|
        try comp.wip.add(.parse, .E0250, relocate(out, d.at, d.at), "`default_discipline under --sim=verilogA", .{});
    // ponytail: one unit per compilation. The preprocessor writes one text
    // whose directive events are positions in it; a unit per input waits
    // for `Directives` per unit (old-final:docs/rewrite/comp.md, "decisions").
    // Empty, not undefined: `destroy` frees every unit, also one whose
    // parse or AstGen ran out of memory.
    const text = try comp.arena().dupeSentinel(u8, out.text, 0);
    try comp.units.append(comp.gpa, .{ .text = text, .tree = .{ .source = text, .tokens = .empty, .nodes = .empty, .extra_data = &.{}, .errors = &.{} }, .vir = empty_vir, .builtins = 0 });
    assert(comp.units.items.len == 1);
    return true;
}

/// Parse and AstGen of `units[unit]`, on a worker: a parse error sets
/// `failed` (the tree's errors are reported), running out of memory `oom`.
fn astgenJob(comp: *Compilation, unit: u32, failed: *std.atomic.Value(bool), oom: *std.atomic.Value(bool)) void {
    astgenUnit(comp, unit) catch {
        oom.store(true, .monotonic);
        return;
    } orelse failed.store(true, .monotonic);
}

/// Elaborates the units: a device has one root (VAMS §6.2.2), a `.v`
/// simulation every uninstantiated module (IEEE 1364-2005 §12.1.1).
/// Stops on an AstGen or elaboration error.
fn semaTop(comp: *Compilation) !bool {
    if (comp.wip.failed()) return false;
    var netlist: std.ArrayList(sema.Zcu.Decl) = .empty;
    for (comp.units.items) |*u| {
        if (u.vir.diag.failed()) return false;
        const file = try comp.zcu.addFile(comp.config.paths[0], u.vir, u.builtins);
        comp.zcu.files.items(.decl_files)[@backingInt(file)] = try declFiles(comp, u);
        comp.zcu.files.items(.annex_d_included)[@backingInt(file)] = comp.pp.output().annex_d_included;
        if (comp.unit_libs.len != 0) try assignLibraries(comp, file, u);
        for (u.vir.decls()[0..u.builtins], 0..) |d, k| if (d.kind == .module and std.mem.eql(u8, declSource(comp, u, d), netlist_unit))
            try netlist.append(comp.arena(), .{ .file = file, .index = @fromBackingInt(@intCast(k)) });
    }
    // §6.2: a build needs a module to elaborate (a connect module is placed by
    // §7.6 insertion, never a root); a check or a lint of none builds nothing.
    const c = &comp.config;
    if (!c.digital() and c.target != .lint and c.target != .check and !hasModule(comp)) {
        try comp.wip.add(.lower, .E1001, .none, "", .{});
        return false;
    }
    comp.zcu.netlist_modules = netlist.items;
    if (comp.netlist) |*n| comp.zcu.netlist_unsupported = n.output().unsupported;
    const overrides = try comp.arena().alloc(sema.Sema.Config.Override, comp.config.overrides.len);
    const ip = &comp.zcu.intern_pool;
    for (overrides, comp.config.overrides) |*o, typed| o.* = .{
        .name = typed.name,
        // IEEE 1364-2005 §12.2: an untyped parameter takes its final
        // value's type, so a card written as an integer is an integer.
        .value = if (std.math.isNan(typed.value))
            try ip.get(comp.gpa, .{ .str = try ip.getString(comp.gpa, typed.text) })
        else if (std.fmt.parseInt(i64, typed.text, 10)) |n|
            try ip.get(comp.gpa, .{ .int = .{ .ty = .integer_type, .storage = .{ .small = n } } })
        else |_|
            try ip.get(comp.gpa, .{ .float = typed.value }),
    };
    try sema.Sema.elaborate(&comp.zcu, .{ .roots = if (comp.config.digital()) .all else .first, .overrides = overrides, .ieee1364 = comp.config.digital(), .verilog_a = comp.config.sim == .verilog_a, .discipline_resolution = disciplineResolution(comp) });
    for (comp.zcu.failed.items(.code)) |code| if (severity(comp, code) == .err) return false;
    if (comp.zcu.instances.len != 0) return true;
    // IEEE 1364-2005 §12.1.1: a simulation needs a top, a module no other
    // instantiates; with none it is refused, as old-final:lib/sim/digital did, at the
    // unit's first token. An analog unit with no module of its own got
    // E1001 above unless it is only checked, which builds nothing (§6.2).
    if (comp.config.digital()) {
        const u = &comp.units.items[0];
        const at = u.tree.tokenStart(0);
        try comp.wip.add(.lower, .E1100, relocate(comp.pp.output(), at, at), "digital execution found no top-level module", .{});
    }
    return false;
}

/// §7.4.4 Annex F.2.2's mode Sema elaborates in: a testbench's
/// `//! discipline-resolution detail`, else the command line's.
pub fn disciplineResolution(comp: *const Compilation) @FieldType(sema.Sema.Config, "discipline_resolution") {
    if (comp.bench) |spec| if (spec.harness.discipline_resolution == .detail) return .detail;
    return if (comp.config.discipline_resolution == .detail) .detail else .basic;
}

// ---- private ----

/// IEEE 1364-2005 §13.2: runs the library-map reader over `config.libmaps`
/// (`comp.libmap` holds its output either way, so a refusal is reported by
/// `errors`), places each `config.paths[k]` (§13.2.1.1, E0244 on a tie),
/// checks each `-L` name (§13.7.1, E0244 on an unknown one), then interns
/// `comp.unit_libs` and `comp.lib_order` (§13.5.1) and appends A.1.1's
/// `-incdir` lists to the include path (every unit gets every library's,
/// the old `ponytail:` carried forward: per-library paths need
/// `Unit` to carry its own library).
fn libraries(comp: *Compilation) !bool {
    const c = comp.config;
    var r: libmap_reader.Reader = .init(comp.arena(), c.libmaps);
    while (try r.run()) |req| switch (req) {
        .file => |want| try r.answer(switch (try comp.read(want.path)) {
            .failed => |e| .{ .unreadable = e },
            .bytes => |b| switch (try comp.realPath(want.path)) {
                .failed => |e| .{ .unresolvable = e },
                .path => |real| .{ .file = .{ .bytes = b, .real = real } },
            },
        }),
    };
    const map = r.output();
    comp.libmap = map;
    if (map.refusal != null) return false;
    const ip = &comp.zcu.intern_pool;
    const unit_libs = try comp.arena().alloc(InternPool.String, c.paths.len);
    for (unit_libs, c.paths) |*ul, p| {
        const real = switch (try comp.realPath(p)) {
            .path => |real| real,
            .failed => |e| {
                try comp.outputs.err.print(comp.arena(), "error: cannot read `{s}`: {t}\n", .{ p, e });
                return false;
            },
        };
        const name = switch (map.libraryOf(real)) {
            .lib => |l| l,
            .ambiguous => |two| {
                try comp.wip.add(.parse, .E0244, .none, "`{s}` matches file path specifications of libraries `{s}` and `{s}` (IEEE 1364-2005 §13.2.1.1)", .{ p, two[0], two[1] });
                return false;
            },
        };
        ul.* = try ip.getString(comp.gpa, name);
    }
    for (c.search) |l| if (map.declares(l) == null and !std.mem.eql(u8, l, "work")) {
        try comp.wip.add(.parse, .E0244, .none, "-L {s}: no library map declares library `{s}` (IEEE 1364-2005 §13.7.1)", .{ l, l });
        return false;
    };
    const order_names = if (c.search.len != 0) c.search else try map.order(comp.arena());
    const lib_order = try comp.arena().alloc(InternPool.String, order_names.len);
    for (lib_order, order_names) |*lo, n| lo.* = try ip.getString(comp.gpa, n);
    comp.unit_libs = unit_libs;
    comp.lib_order = lib_order;
    if (map.incdirs.len != 0) comp.pp.options.include_dirs = try std.mem.concat(comp.arena(), []const u8, &.{ comp.pp.options.include_dirs, map.incdirs });
    return true;
}

fn astgenUnit(comp: *Compilation, unit: u32) Allocator.Error!?void {
    const gpa = comp.gpa;
    const u = &comp.units.items[unit];
    u.tree = try vams.Ast.parse(gpa, u.text, .{ .keywords = comp.config.language, .discrete = comp.config.digital(), .verilog_a = comp.config.sim == .verilog_a });
    if (u.tree.errors.len != 0) return null;
    u.vir = try vams.AstGen.generate(gpa, &u.tree, .{ .directives = comp.pp.output().directives, .ieee1364 = comp.config.digital() });
    u.builtins = builtinModules(comp, u);
}

/// Whether a unit declares a module or macromodule of its own (not
/// shipped text).
fn hasModule(comp: *const Compilation) bool {
    for (comp.units.items) |*u| for (u.vir.decls()[u.builtins..]) |d| {
        if (d.kind == .module or d.kind == .macromodule) return true;
    };
    return false;
}

/// The leading modules of `u` that come from shipped text: Table E.1's
/// primitives and the netlist's subcircuits (annex E.2).
fn builtinModules(comp: *const Compilation, u: *const Unit) u32 {
    var n: u32 = 0;
    for (u.vir.decls()) |d| {
        if (d.kind != .module) continue;
        const name = declSource(comp, u, d);
        if (!std.mem.eql(u8, name, "spice_primitives.vams") and !std.mem.eql(u8, name, netlist_unit)) break;
        n += 1;
    }
    return n;
}

/// The preprocessed-text offset of declaration `d` of `u`'s main token
/// (its `module`/`paramset`/... keyword).
fn declStart(u: *const Unit, d: vams.Vir.Decl) u32 {
    const data = u.vir.instructions.items(.data)[@backingInt(d.inst)];
    return u.tree.tokenStart(u.tree.nodeMainToken(data.pl_node.src_node));
}

/// The name of the file declaration `d` of `u` was written in.
fn declSource(comp: *const Compilation, u: *const Unit, d: vams.Vir.Decl) []const u8 {
    const out = comp.pp.output();
    const at = declStart(u, d);
    return out.files[@backingInt(out.resolve(at).file)].name;
}

/// §3.13.1 each declaration-table row's source file (`Zcu.File.decl_files`):
/// 0 for the prelude the preprocessor ran before the first unit (annex D,
/// Table E.1), else 1 + the file its main token was written in.
fn declFiles(comp: *Compilation, u: *const Unit) Allocator.Error![]const u32 {
    const out = comp.pp.output();
    const decls = u.vir.decls();
    // The first unit is file 0 and its text follows the prelude's.
    const prelude_end = for (out.source_map) |m| {
        if (m.file == @as(vams.Preprocessor.File.Index, @fromBackingInt(0))) break m.out;
    } else 0;
    const files = try comp.arena().alloc(u32, decls.len);
    for (decls, files) |d, *f| {
        const at = declStart(u, d);
        f.* = if (at < prelude_end) 0 else 1 + @backingInt(out.resolve(at).file);
    }
    assert(files.len == decls.len);
    assert(prelude_end <= out.text.len);
    return files;
}

/// IEEE 1364-2005 §13.2.1.1/§13.5.1: places every decl of `file` from
/// `u.builtins` on (a shipped primitive carries no library) into
/// `zcu.decl_lib`, keyed by the command-line unit its main token's offset
/// falls in (the partition point of `pp.output().unit_starts`), and sets
/// `zcu.lib_order`. Mirrors the old `old-final:lib/sim/digital/bind.zig:41
/// libraries` (`unitOf(more_starts, main_tok)`).
fn assignLibraries(comp: *Compilation, file: sema.Zcu.File.Index, u: *const Unit) Allocator.Error!void {
    assert(comp.unit_libs.len == comp.config.paths.len);
    const out = comp.pp.output();
    assert(out.unit_starts.len + 1 == comp.unit_libs.len);
    const zcu = &comp.zcu;
    zcu.lib_order = comp.lib_order;
    const decls = u.vir.decls();
    for (decls[u.builtins..], u.builtins..) |d, k| {
        const offset = declStart(u, d);
        const unit = std.sort.partitionPoint(u32, out.unit_starts, offset, unitStartAtOrBefore);
        try zcu.decl_lib.put(comp.gpa, .{ .file = file, .index = @fromBackingInt(@intCast(k)) }, comp.unit_libs[unit]);
    }
}

fn unitStartAtOrBefore(offset: u32, start: u32) bool {
    return start <= offset;
}

/// The `//! spice CARD` lines of `source`, each card verbatim (a leading
/// `+` continuation kept), joined with `\n` in source order.
fn spiceCards(alloc: Allocator, text: []const u8) Allocator.Error![]const u8 {
    var out: std.ArrayList(u8) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |raw| {
        const line = std.mem.trim(u8, raw, " \t\r");
        const rest = std.mem.trimStart(u8, std.mem.cutPrefix(u8, line, "//!") orelse continue, " \t");
        const card = std.mem.cutPrefix(u8, rest, "spice") orelse continue;
        if (card.len == 0 or (card[0] != ' ' and card[0] != '\t')) continue;
        if (out.items.len != 0) try out.append(alloc, '\n');
        try out.appendSlice(alloc, std.mem.trim(u8, card, " \t"));
    }
    return out.items;
}

fn severity(comp: *const Compilation, code: vams.Diag.Code) vams.Diag.Severity {
    return switch (comp.config.levels.get(code)) {
        .allow, .warn => vams.Diag.severityOf(code),
        .deny, .forbid => .err,
    };
}

/// The old driver's line for a file that cannot be read.
fn readFailed(comp: *Compilation, path: []const u8, e: anyerror) !void {
    const w = &comp.outputs.err;
    if (e == error.StreamTooLong)
        try w.print(comp.arena(), "error[E1013]: `{s}` is larger than {d} bytes; see `vera --explain E1013`\n", .{ path, vams.Preprocessor.max_text_bytes })
    else
        try w.print(comp.arena(), "error: cannot read `{s}`: {t}\n", .{ path, e });
}

// -- backend --

/// Lowers the root and everything below it (old-final:docs/rewrite/lower.md),
/// answering each data file it asks for: the name as written, then each
/// include directory. Checks `--param` and `--expect-module` against it.
fn semaAnalog(comp: *Compilation) !bool {
    const zcu = &comp.zcu;
    zcu.vpi = comp.config.vpi;
    zcu.int_systfs = comp.config.int_systfs;
    var asked: u32 = 0;
    const a = while (asked <= requests_max) : (asked += 1) {
        if (try sema.Sema.analyze(zcu)) |a| break a;
        const want = zcu.data_want orelse return false;
        try zcu.answerData(try findData(comp, want));
    } else return error.OutOfMemory;
    comp.analysis = a;
    if (!try checkTop(comp)) return false;
    // §3.4 a testbench card of a shape parameter is a compile-time value
    // (the old spine's `shapeCards`): elaborate again with it as a
    // `--param`, which a `--param` of the same name beats. Once: the
    // second pass finds every such card already given.
    if (try shapeCards(comp)) {
        comp.analysis.?.deinit(comp.gpa);
        comp.analysis = null;
        comp.zcu.deinit();
        comp.zcu = try .init(comp.gpa);
        if (!try semaTop(comp)) return false;
        return semaAnalog(comp);
    }
    try warnDropped(comp);
    // VAMS §7, §8: a mixed design's digital half, for the §8 runner.
    if (a.mixed and (comp.config.target == .exe or comp.config.target == .run)) {
        const srcs = try comp.arena().alloc(sema.digital.Source, comp.units.items.len);
        const out = try comp.arena().create(vams.Preprocessor.Output);
        out.* = comp.pp.output();
        for (srcs, comp.units.items) |*s, *u| s.* = .{ .tree = &u.tree, .pp = out };
        var why: sema.digital.Why = .{};
        comp.analysis.?.digital = sema.digital.lower(comp.arena(), zcu, .{ .sources = srcs, .mixed = true, .negative_timing = comp.config.negative_timing }, &why) catch |e| switch (e) {
            // The §8 runner has no digital half to run: not built, named.
            error.Unsupported => {
                try comp.wip.add(.lower, .E1107, .none, "{s}", .{why.text});
                return false;
            },
            error.Rejected => {
                try comp.wip.add(.lower, why.code, relocate(out.*, why.at, why.at), "{s}", .{why.text});
                return false;
            },
            error.OutOfMemory => return error.OutOfMemory,
        };
    }
    return true;
}

/// The backend the target names (`--lint` stops here).
fn analogBackend(comp: *Compilation) !?Job {
    return switch (comp.config.target) {
        .lint => null,
        .zig, .check, .so, .osdi => .{ .codegen = .zig },
        .exe, .run, .vpi_lib => .{ .codegen = .exe },
        .verilog => .{ .codegen = .verilog },
        .elab, .rtlil => unreachable, // `main` refuses these for a `.va`.
    };
}

/// `sema.locate.placeDisplays`' answer for the driver: the call's
/// diagnostic location (`unitInstLoc`) in the preprocessor's files.
const DriverPlace = struct {
    comp: *Compilation,

    pub fn place(d: DriverPlace, file: sema.Zcu.File.Index, src: vams.Vir.Inst.Ref) ?sema.locate.Place {
        const out = d.comp.pp.output();
        const loc = unitInstLoc(out, &d.comp.units.items[@backingInt(file)], src);
        if (loc.isNone() or @backingInt(loc.file) >= out.files.len) return null;
        const f = out.files[@backingInt(loc.file)];
        return .{ .name = f.name, .text = f.source, .offset = loc.start };
    }
};

/// One backend over the analysed device; only `zig` is merged.
fn codegenJob(comp: *Compilation, b: codegen.Backend) !?Job {
    const c = comp.config;
    switch (b) {
        .zig, .exe => {},
        .verilog => return verilog(comp),
        .rtlil => return rtlilText(comp),
        .digital_device => return digitalDevice(comp),
        .digital_exe => return digitalExe(comp),
    }
    const an = &comp.analysis.?;
    // VAMS §8 under a VPI host: refused by name (research/plan/vpi.md Q5).
    if (c.target == .vpi_lib and an.mixed) return unbuilt(comp, .E1108);
    // §8: the mixed runner has the digital half `semaAnalog` lowered (E1107 when it could not).
    assert(!(b == .exe and an.mixed and an.digital == null));
    // An OSDI 0.4 library has no slot for a step-rejection request.
    if (c.target == .osdi and an.device.kernel.reject_step != null) {
        try comp.wip.add(.codegen, .E1099, .none, "`$vera_reject_step` asks the host to reject a step, and an OSDI 0.4 library has no slot to carry the request", .{});
        return null;
    }
    try sema.locate.placeDisplays(comp.gpa, &comp.zcu.intern_pool, &an.device, an.srcs, DriverPlace{ .comp = comp });
    var facts: codegen.Facts = .{};
    // CP6 Q2 (research/plan/codegen-perf.md F6): an OSDI library versions
    // nothing. On the OSDI host the versioned diode ran 16 ns against 14 strict
    // (dv0.py versions, ReleaseFast): callgrind counts 178 Ir per `eval` against
    // 147, because with two bodies LLVM no longer inlines `exp` (46 Ir out of
    // line), and fast-math buys the math kernels nothing. mos_exp 24/18 and
    // tanh_amp 33/30 lose too. Gompute in the fast body changed no checksum
    // and won nothing (diode 16/14, mos_exp 19/19).
    var r = try codegen.generate(comp.gpa, .zig, .{
        .air = &an.air,
        .ip = &comp.zcu.intern_pool,
        .device = &an.device,
        .liveness = &comp.liveness.?,
        .setup = &comp.setup.?,
        .verdict = &comp.float.?.verdict,
    }, .{ .strict = c.strict_units or c.target == .osdi, .display = displayMode(comp), .jac_f32 = c.jac_f32, .jac_f32_host = c.jac_f32_host, .facts = &facts, .vpi_contribs = c.target == .vpi_lib });
    switch (r) {
        .fail => |why| {
            defer r.deinit(comp.gpa);
            try comp.outputs.err.print(comp.arena(), "error: {s}: codegen refused a construct; generated output is not usable\n", .{c.paths[0]});
            // A refusal the catalogue names is reported with its code at
            // the instruction (the old backend's `abort`).
            if (why.code) |code| {
                try comp.wip.add(.codegen, code, if (why.inst) |i| airLoc(comp, an, i) else .none, "{s}", .{why.msg});
                for (why.also) |a| try comp.wip.add(.codegen, code, airLoc(comp, an, a.inst), "{s}", .{a.msg});
            }
            comp.outputs.status = 1;
            return null;
        },
        .ok => |out| comp.device = out,
    }
    // §12.32.3 a user task the device keeps is left to a VPI host, as a
    // function call is (Sema's W0852), where the old device warned of it.
    defer comp.gpa.free(facts.live_tasks);
    for (facts.live_tasks) |call| {
        const name = for (an.device.systf.items(.call), an.device.systf.items(.name)) |site, n| {
            if (site == call) break comp.zcu.intern_pool.stringToSlice(n);
        } else unreachable; // a live task is a `Device.systf` row
        try comp.wip.add(.codegen, .W0852, airLoc(comp, an, call), "`{s}` is not a system function this compiler defines, so it is exported in `systf_calls` for a VPI application to supply; a host that binds none will not build", .{name});
    }
    if (comp.wip.failed()) return null;
    // VD-102: OSDI 0.4 has no slot for two rows' correlation.
    if (c.target == .osdi and facts.shared_noise) {
        try comp.wip.add(.codegen, .W1098, .none, "two noise rows share one generator (§4.6.4.6), and OSDI 0.4 has no slot for their correlation: this library's noise analysis treats them as independent sources", .{});
        if (comp.wip.failed()) return null;
    }
    if (b == .exe) return if (c.target == .vpi_lib) vpiLib(comp) else testbench(comp);
    if (c.check or c.target == .check) return .{ .link = .check };
    if (c.target == .so or c.target == .osdi) return .{ .link = .so };
    try writeText(comp);
    return null;
}

/// `--check` or `--emit-so` of the device, through a `link.Queue` of
/// `thread_limit` slots.
fn linkJob(comp: *Compilation, task: @FieldType(Job, "link")) !?Job {
    const c = comp.config;
    const a = comp.arena();
    const slots = try a.alloc(link.Server, c.thread_limit);
    var q: link.Queue = .init(slots, c.environ);
    const engine = try deviceModules(comp);
    switch (task) {
        .check => {
            const dir = scratchDir(comp) catch |e| switch (e) {
                error.OutOfMemory => return error.OutOfMemory,
                else => |io_error| {
                    try comp.outputs.err.print(a, "error: {s}: cannot create the check's scratch directory: {t}\n", .{ c.paths[0], io_error });
                    comp.outputs.status = 1;
                    return null;
                },
            };
            defer Io.Dir.cwd().deleteTree(comp.io, dir) catch {};
            var err: Io.Writer.Allocating = .init(a);
            const f: link.File = .{ .kind = .check, .work_dir = dir, .name = "check", .optimize = c.optimize, .modules = engine, .zig_exe = c.zig_exe, .check_pause = c.check_pause, .backend = c.zig_backend };
            const v = link.typeCheck(f, comp.gpa, comp.io, &q, comp.device.?.text, c.paths[0], &err.writer) catch |e| {
                try comp.outputs.err.print(a, "error: {s}: type check failed: {t}\n", .{ c.paths[0], e });
                comp.outputs.status = 1;
                return null;
            };
            try comp.outputs.err.appendSlice(a, err.written());
            if (v == .fails) {
                comp.outputs.status = 1;
                return null;
            }
            if (c.target == .so or c.target == .osdi) return .{ .link = .so };
            if (c.target == .zig) try writeText(comp);
            return null;
        },
        .so => {
            // `--emit-osdi`: the library under `lib/std/osdi.zig`, built in
            // the default work directory, its finished bytes cached for every
            // work directory (`artifact_cache`), copied to `-o`.
            const osdi = c.target == .osdi;
            const wd = c.work_dir orelse if (osdi) ".zig-cache/vera-tb" else return refuse(comp, 2, "error: --emit-so needs --work-dir DIR\n");
            const dyn = c.dyn orelse return refuse(comp, 2, "error: --emit-so needs --dyn PATH\n");
            const top = comp.zcu.intern_pool.stringToSlice(comp.zcu.instances.items(.name)[0]);
            const mods = try std.mem.concat(a, link.Module, &.{ engine, &.{.{ .name = "dyn", .root = dyn, .deps = &.{"contract"} }} });
            const f: link.File = .{ .kind = if (osdi) .osdi else .so, .work_dir = wd, .name = try link.fileStem(a, top), .optimize = c.optimize, .modules = mods, .zig_exe = c.zig_exe, .debug_info = c.debug_info, .backend = c.zig_backend, .cache_dir = if (osdi and comp.lowered == null) c.artifact_cache else null };
            var built = f.flush(comp.gpa, comp.io, &q, comp.device.?, 1) catch |e| {
                try comp.outputs.err.print(a, "error: {s}: building the device failed: {t}\n", .{ c.paths[0], e });
                comp.outputs.status = 1;
                return null;
            };
            defer built.deinit(comp.gpa);
            switch (built) {
                .ok => |p| if (osdi) {
                    const dest = c.out_path orelse try a.print("{s}.osdi", .{top});
                    Io.Dir.cwd().copyFile(p, Io.Dir.cwd(), dest, comp.io, .{}) catch |e| {
                        try comp.outputs.err.print(a, "error: cannot write `{s}`: {t}\n", .{ dest, e });
                        comp.outputs.status = 1;
                        return null;
                    };
                    try comp.outputs.out.print(a, "{s}\n", .{dest});
                } else try comp.outputs.out.print(a, "{s}\n", .{p}),
                .failed => |bd| {
                    var w: Io.Writer.Allocating = .init(a);
                    try link.printDoesNotCompile(&w.writer, c.paths[0]);
                    try bd.renderToWriter(.{}, &w.writer);
                    try comp.outputs.err.appendSlice(a, w.written());
                    comp.outputs.status = 1;
                },
            }
            if (c.zig) try writeText(comp);
            return null;
        },
    }
}

/// The digital lowering (old-final:docs/rewrite/dlower.md) of the elaborated
/// design, then the target's job: `--run` runs it, `--elab` stops.
fn semaDigital(comp: *Compilation) !?Job {
    const srcs = try comp.arena().alloc(sema.digital.Source, comp.units.items.len);
    const out = try comp.arena().create(vams.Preprocessor.Output);
    out.* = comp.pp.output();
    for (srcs, comp.units.items) |*s, *u| s.* = .{ .tree = &u.tree, .pp = out };
    if (comp.config.target == .rtlil and try rtlilRefused(comp, out.*)) return null;
    var why: sema.digital.Why = .{};
    comp.lowered = sema.digital.lower(comp.arena(), &comp.zcu, .{ .sources = srcs, .std_1364 = @backingInt(comp.config.language) < @backingInt(vams.Ast.KeywordSet.vams_2_3), .negative_timing = comp.config.negative_timing, .vpi = comp.config.vpi, .user_systfs = comp.config.user_systfs }, &why) catch |e| switch (e) {
        error.Unsupported => {
            // FX16c splits this one row by construct.
            try comp.wip.add(.lower, .E1106, .none, "{s}", .{why.text});
            return null;
        },
        error.Rejected => {
            // A refusal before the run: a compile error, under the summary.
            try comp.wip.add(.lower, why.code, relocate(out.*, why.at, why.at), "{s}", .{why.text});
            return null;
        },
        error.OutOfMemory => return error.OutOfMemory,
    };
    // §15.5.1 the checks whose limits no delays could meet, relaxed (N1).
    for (comp.lowered.?.tchk_relaxed) |i| {
        const at = comp.lowered.?.check_sites[i];
        try comp.wip.add(.lower, .W1162, relocate(out.*, at, at), "the limits of the timing checks on this instance's signals cannot all be met by delayed signals; the most negative one is set to 0 (IEEE 1364-2005 §15.5.1)", .{});
    }
    return switch (comp.config.target) {
        .run => .run_digital,
        // `.lint` stops after the analysis: an in-process caller (test-float)
        // reaches here with a design that has no analog half.
        .elab, .lint => null,
        .exe => .{ .codegen = .digital_exe },
        .zig, .check, .so, .osdi => .{ .codegen = .digital_device },
        .rtlil => .{ .codegen = .rtlil },
        .verilog, .vpi_lib => unreachable, // `main` (and the VPI host) refuse these for a `.v`.
    };
}

/// Runs the lowered program in `std_sim` (IEEE 1364-2005 §17's
/// transcript on stdout) on a 1 GiB stack, as the activations nest; a
/// run-time error is E1100, a violated timing check W1199.
fn runDigital(comp: *Compilation) !?Job {
    const l = &comp.lowered.?;
    var out: Io.Writer.Allocating = .init(comp.arena());
    var s: std_sim.State = std_sim.State.init(comp.arena(), &l.program, &out.writer) catch |e| switch (e) {
        error.SimFailed => unreachable, // `init` lays out tables; only a run fails.
        error.OutOfMemory, error.WriteFailed => |x| return x,
    };
    s.budget = comp.config.event_budget;
    s.io = comp.io;
    const result = std_sim.exe.run(&s);
    try comp.outputs.out.appendSlice(comp.arena(), out.written());
    try reportRun(comp, &s, result);
    return null;
}

/// A run's diagnostics (`std_sim.exe.report`) into the compilation's, each
/// blamed where the user wrote it: `--run`'s, and a VPI host's run of the
/// lowered program (`src/vpi_host.zig`).
pub fn reportRun(comp: *Compilation, s: *const std_sim.State, result: std_sim.State.Error!void) !void {
    const sites = try runSites(comp);
    // A failure no instruction raised (`State.pc` none: a VPI host's own
    // refusal of the run) is the design's, blamed at its `module` keyword.
    if (s.failure) |f| if (f.of == .pc and f.at == std.math.maxInt(u32)) {
        try std_sim.exe.report(s, {}, &comp.wip, sites.pc, sites.check);
        const at = comp.lowered.?.top_at;
        try comp.wip.add(.run, f.code, relocate(comp.pp.output(), at, at), "{s}", .{f.text});
        return;
    };
    try std_sim.exe.report(s, result, &comp.wip, sites.pc, sites.check);
}

/// A directory no other invocation uses: `<base>/vera-<16 hex>`, under the
/// `-o` output's directory, else under `--work-dir` (default
/// `.zig-cache/vera-tb`). Created here; the caller removes it.
pub fn scratchDir(comp: *Compilation) ![]const u8 {
    const c = comp.config;
    const base = if (c.out_path) |o| (std.fs.path.dirname(o) orelse ".") else c.work_dir orelse ".zig-cache/vera-tb";
    var bytes: [8]u8 = undefined;
    comp.io.random(&bytes);
    const dir = try std.fs.path.join(comp.arena(), &.{ base, &std.fmt.bytesToHex(bytes, .lower) });
    try Io.Dir.cwd().createDirPath(comp.io, dir);
    assert(dir.len > base.len);
    return dir;
}

// ---- private ----

/// `.v --emit-exe`: an executable that runs the lowered Program through
/// `std_sim.exe`, as `--run` does (`codegen.digital.writeExe`), built
/// through `link` under `--work-dir` (default `.zig-cache/vera-tb`), named
/// for the input's stem; `main` prints its path.
fn digitalExe(comp: *Compilation) !?Job {
    const c = comp.config;
    const a = comp.arena();
    const all = try comp.sources();
    const srcs = try a.alloc(std_sim.exe.Source, all.len);
    for (srcs, all) |*s, d| s.* = .{ .name = d.name, .text = d.text };
    var root: Io.Writer.Allocating = .init(a);
    const sites = try runSites(comp);
    try codegen.digital.writeExe(&root.writer, a, &comp.lowered.?.program, srcs, sites.pc, sites.check, c.event_budget);
    const slots = try a.alloc(link.Server, c.thread_limit);
    var q: link.Queue = .init(slots, c.environ);
    const mods = try engineModules(a, c) ++ try simModules(a, c);
    const f: link.File = .{ .kind = .exe, .work_dir = c.work_dir orelse ".zig-cache/vera-tb", .name = std.fs.path.stem(c.paths[0]), .optimize = c.optimize, .modules = &mods, .zig_exe = c.zig_exe, .debug_info = c.debug_info, .out_path = c.out_path, .backend = c.zig_backend };
    var built = link.buildExe(f, comp.gpa, comp.io, &q, null, root.written()) catch |e| {
        try comp.outputs.err.print(a, "error: {s}: building the executable failed: {t}\n", .{ c.paths[0], e });
        comp.outputs.status = 1;
        return null;
    };
    defer built.deinit(comp.gpa);
    switch (built) {
        .ok => |p| comp.outputs.exe = try a.dupe(u8, p),
        .failed => |bd| {
            try comp.outputs.err.print(a, "error: {s}: the generated executable does not compile — this is an engine bug, not a problem with the design:\n", .{c.paths[0]});
            var w: Io.Writer.Allocating = .init(a);
            try bd.renderToWriter(.{}, &w.writer);
            try comp.outputs.err.appendSlice(a, w.written());
            comp.outputs.status = 1;
        },
    }
    return null;
}

/// `--emit-rtlil`'s refusal (`codegen.rtlil.refusal`), read from the
/// files' Vir before the lowering as the old emitter read its own parse:
/// reported, and true, when the design is outside the subset.
fn rtlilRefused(comp: *Compilation, out: vams.Preprocessor.Output) !bool {
    const a = comp.arena();
    const trees = try a.alloc(*const vams.Ast, comp.units.items.len);
    for (trees, comp.units.items) |*t, *u| t.* = &u.tree;
    const s = try sema.digital.sites.collect(a, &comp.zcu, trees);
    const r = (try codegen.rtlil.refusal(a, &s)) orelse return false;
    try comp.wip.add(.codegen, r.code, relocate(out, r.at, r.at), "{s}", .{r.detail});
    return true;
}

/// `--emit-rtlil`'s text (`codegen.rtlil.emit`, over the lowered design and
/// `Zcu.instances`' parents and names) to `-o`, else on stdout.
fn rtlilText(comp: *Compilation) !?Job {
    const a = comp.arena();
    const zi = comp.zcu.instances.slice();
    const parent = try a.alloc(u32, zi.len);
    const name = try a.alloc([]const u8, zi.len);
    for (parent, name, zi.items(.parent), zi.items(.name)) |*p, *n, zp, zn| {
        p.* = @backingInt(zp);
        n.* = comp.zcu.intern_pool.stringToSlice(zn);
    }
    var text: Io.Writer.Allocating = .init(a);
    codegen.rtlil.emit(&text.writer, a, .{ .lowered = &comp.lowered.?, .parent = parent, .name = name }) catch |e| switch (e) {
        error.Unsupported => return unbuilt(comp, .E1109),
        error.OutOfMemory, error.WriteFailed => |x| return x,
    };
    comp.device = .{ .text = try comp.gpa.dupe(u8, text.written()) };
    try writeText(comp);
    return null;
}

/// `--emit-verilog` (`codegen.verilog`, the old `Compilation/
/// verilog.zig` `emit`): `--digital-pins` names a file of pins when one
/// exists, else is the list; a pin file that exists and cannot be read is
/// status 2, a model the abstraction cannot take status 1 with nothing
/// written; the module goes to `-o`, else stdout.
fn verilog(comp: *Compilation) !?Job {
    const c = comp.config;
    const v = c.verilog orelse Config.Verilog{};
    const a = comp.arena();
    const an = &comp.analysis.?;
    var digital: std.ArrayList([]const u8) = .empty;
    if (v.digital_pins) |spec| {
        const text = switch (try comp.read(spec)) {
            .bytes => |bytes| bytes,
            .failed => |e| if (e == error.FileNotFound) spec else {
                try readFailed(comp, spec, e);
                comp.outputs.status = 2;
                return null;
            },
        };
        var it = std.mem.tokenizeAny(u8, text, ", \t\r\n");
        while (it.next()) |n| try digital.append(a, n);
    }
    var why: codegen.verilog.Refusal = undefined;
    var text: Io.Writer.Allocating = .init(a);
    codegen.verilog.emit(comp.gpa, .{ .air = &an.air, .ip = &comp.zcu.intern_pool, .device = &an.device }, .{
        .digital = digital.items,
        .power_pins = v.power_pins,
        .vdd = v.vdd,
        .source = std.fs.path.basename(c.paths[0]),
    }, &text.writer, &why) catch |e| switch (e) {
        error.Refused => {
            try comp.outputs.err.print(a, "error: {s}: --emit-verilog: {f}\n", .{ c.paths[0], why });
            comp.outputs.status = 1;
            return null;
        },
        // `Allocating` reports its own allocation failure as `WriteFailed`.
        error.OutOfMemory, error.WriteFailed => return error.OutOfMemory,
    };
    comp.device = .{ .text = try comp.gpa.dupe(u8, text.written()) };
    try writeText(comp);
    return null;
}

/// A `.v` top as a contract device (`codegen.digital.writeDevice`):
/// E1103 when it cannot be one, W1155 when its tick is 1 s, then the
/// target's link (`--check`, `--emit-so`) or the text (`--emit-zig`).
fn digitalDevice(comp: *Compilation) !?Job {
    const c = comp.config;
    const a = comp.arena();
    const dn = codegen.digital;
    if (c.target == .osdi) return unbuilt(comp, .E1110);
    const l = &comp.lowered.?;
    const ports = try topPorts(comp);
    const top = comp.zcu.intern_pool.stringToSlice(comp.zcu.instances.items(.name)[0]);
    const at = topLoc(comp);
    if (dn.deviceRefusal(&l.program, ports)) |why| {
        try comp.wip.add(.lower, .E1103, at, "module `{s}`: {s}", .{ top, why });
        return null;
    }
    if (l.program.finest == 0) try comp.wip.add(.lower, .W1155, at, "module `{s}`: no `timescale sets a finer precision", .{top});
    var text: Io.Writer.Allocating = .init(a);
    try dn.writeDevice(&text.writer, a, &l.program, ports);
    assert(text.written().len != 0);
    comp.device = .{ .text = try comp.gpa.dupe(u8, text.written()) };
    if (c.check or c.target == .check) return .{ .link = .check };
    if (c.target == .so) return .{ .link = .so };
    try writeText(comp);
    return null;
}

/// The root's ports as the device reads them (`Lowered.ports`).
fn topPorts(comp: *Compilation) ![]const codegen.digital.Port {
    const l = &comp.lowered.?;
    const out = try comp.arena().alloc(codegen.digital.Port, l.ports.len);
    for (out, l.ports) |*o, p| o.* = .{ .name = p.name, .dir = switch (p.dir) {
        .input => .input,
        .output => .output,
        .inout => .inout,
    }, .slot = p.slot, .ty = p.ty, .msb = p.msb, .lsb = p.lsb, .scalar = p.scalar, .integer = p.integer };
    return out;
}

/// Where the device's diagnostics point: the root module's `module`
/// keyword (`Lowered.top_at`).
fn topLoc(comp: *Compilation) vams.Diag.Loc {
    const at = comp.lowered.?.top_at;
    return relocate(comp.pp.output(), at, at);
}

/// The modules a device compiles against: `engineModules`, and for a `.v`
/// one `std_sim` and what it imports, from the same tree.
fn deviceModules(comp: *Compilation) ![]const link.Module {
    const a = comp.arena();
    const engine = try engineModules(a, comp.config);
    if (comp.lowered == null) return a.dupe(link.Module, &engine);
    return a.dupe(link.Module, &(engine ++ try simModules(a, comp.config)));
}

/// `std_sim` and the module it imports besides `engineModules`' (`contract`,
/// `std_kernels`), from the compiler's runtime tree (`runtimeTree`). Every
/// build that links `std_sim` takes `engineModules` and this list, so an
/// import `std_sim` gains reaches each of them.
fn simModules(a: Allocator, c: Config) ![2]link.Module {
    const tree = runtimeTree(c);
    return .{
        .{ .name = "std_sim", .root = try std.fs.path.join(a, &.{ tree, "lib", "std", "sim.zig" }), .deps = &.{ "std_kernels", "contract", "vams" } },
        .{ .name = "vams", .root = try std.fs.path.join(a, &.{ tree, "lib", "std", "vams.zig" }) },
    };
}

/// Every run diagnostic's blame, relocated to the file the user wrote:
/// `Lowered.pc_sites` (one per `Program.insts` row, T3) and
/// `Lowered.check_sites` (one per `Program.checks` row, W1199's site).
fn runSites(comp: *Compilation) !struct { pc: []const vams.Diag.Loc, check: []const vams.Diag.Loc } {
    const l = &comp.lowered.?;
    const pp = comp.pp.output();
    const pc = try comp.arena().alloc(vams.Diag.Loc, l.pc_sites.len);
    for (pc, l.pc_sites) |*o, site| o.* = relocate(pp, site, site);
    const check = try comp.arena().alloc(vams.Diag.Loc, l.check_sites.len);
    for (check, l.check_sites) |*o, site| o.* = relocate(pp, site, site);
    return .{ .pc = pc, .check = check };
}

/// The modules a device compiles against: the caller's `contract` first,
/// then `std_kernels` and the Gompute math it imports, from the compiler's
/// runtime tree (`runtimeTree`): the emitted device calls `std_kernels` by
/// name, so they are the compiler's, as `compiler_rt` is Zig's.
/// `Config.runtime`, or the tree `contract` sits in (`<tree>/lib/std/contract.zig`).
fn runtimeTree(c: Config) []const u8 {
    const contract = c.contract.?;
    const std_dir = std.fs.path.dirname(contract) orelse ".";
    const lib_dir = std.fs.path.dirname(std_dir) orelse ".";
    return c.runtime orelse std.fs.path.dirname(lib_dir) orelse ".";
}

fn engineModules(a: Allocator, c: Config) ![3]link.Module {
    const tree = runtimeTree(c);
    return .{
        .{ .name = "contract", .root = c.contract.?, .deps = &.{"gompute_math"} },
        .{ .name = "std_kernels", .root = try std.fs.path.join(a, &.{ tree, "lib", "std", "kernels.zig" }), .deps = &.{ "contract", "gompute_math" } },
        .{ .name = "gompute_math", .root = try std.fs.path.join(a, &.{ tree, "gompute", "math.zig" }) },
    };
}

/// `--emit-exe`/`--run`: the runner over the device (`codegen.exe`),
/// built beside it through `link` as the old spine did (under
/// `--work-dir`, default `.zig-cache/vera-tb`, named for the top module);
/// `main` prints the binary's path or runs it.
fn testbench(comp: *Compilation) !?Job {
    const c = comp.config;
    const a = comp.arena();
    const bench = codegen.exe;
    const spec = &comp.bench.?;
    const an = &comp.analysis.?;
    // The mixed runner places a point at each event; the fixed grid does not.
    if (!an.mixed) if (bench.gridEvent(&an.air)) |i| {
        try comp.wip.add(.codegen, .W0750, instLoc(comp, i), "the testbench inserts no timepoint at it", .{});
        // `--deny=W0750` refuses before anything is built.
        if (comp.wip.failed()) return null;
    };
    var facts = try bench.facts(a, &an.device);
    facts.validate_contract = c.validate_contract;
    facts.report_domain = displayMode(comp) == .emit;
    // The old rule (tests/suite/Analog.zig): a `//! fd-exempt` fixture's gates do not apply.
    facts.certify = c.certify and spec.harness.fd_exempt == null;
    if (an.mixed) {
        const low = &an.digital.?;
        // The mixed runner counts time in ticks of the finest precision, in a
        // `u64` (the old `testbench.build`'s refusal, before the build).
        const tick = std_sim.time.secondsAt(1, low.program.finest);
        const last = spec.bench.times_s[spec.bench.times_s.len - 1];
        if (!(last / tick < 0x1p64)) return refuse(comp, 2, try a.print("error: {s}: `//!` directive: the last time, {e} s, is at or past 2^64 ticks of the design's finest time precision, {e} s\n", .{ c.paths[0], last, tick }));
        const names = try a.alloc(bench.Digital.Name, low.names.len);
        for (names, low.names) |*n, x| n.* = .{ .path = x.path, .slot = x.slot, .real = x.ty.real, .a2d = x.a2d };
        var unresolved: []const u8 = "";
        facts.mixed = bench.digital(a, &low.program, names, &an.device, &comp.zcu.intern_pool, &unresolved) catch |e| {
            if (e == error.UnknownProbe) try comp.wip.add(.lower, .E0901, .none, "`{s}` names no net or branch in the elaborated design", .{unresolved});
            return if (e == error.UnknownProbe) null else error.OutOfMemory;
        };
        // §7.3.4 the explicit D2A sites Sema numbered (`__d2a<k>`): the
        // digital value and edge each waits on, and the variables only D2A
        // statements assign.
        const ip = &comp.zcu.intern_pool;
        if (an.d2a_events.len > 64) {
            try comp.wip.add(.codegen, .E0437, .none, "{d} explicit D2A event terms; the mixed-signal runner holds at most {d}", .{ an.d2a_events.len, 64 });
            return null;
        }
        const events = try a.alloc(bench.Digital.Event, an.d2a_events.len);
        for (events, an.d2a_events) |*e, x| {
            const path = ip.stringToSlice(x.path);
            const named = for (low.names) |n| {
                if (std.mem.eql(u8, n.path, path)) break n;
            } else unreachable; // Sema made the site's value a digital row
            e.* = .{ .slot = named.slot, .edge = switch (x.edge) {
                .any => .any,
                .posedge => .posedge,
                .negedge => .negedge,
            } };
        }
        const held = try a.alloc([]const u8, an.d2a_held.len);
        for (held, an.d2a_held) |*h, x| h.* = ip.stringToSlice(x);
        const params = try a.alloc(bench.Digital.Name, low.params.len);
        for (params, low.params) |*n, x| n.* = .{ .path = x.path, .slot = x.slot, .real = x.ty.real };
        facts.mixed.?.params = params;
        const folded = try a.alloc(bench.Digital.Name, low.folded.len);
        for (folded, low.folded) |*n, x| n.* = .{ .path = x.path, .slot = x.slot, .real = x.ty.real };
        facts.mixed.?.folded = folded;
        facts.mixed.?.events = events;
        facts.mixed.?.d2a_held = held;
    }
    var runner: Io.Writer.Allocating = .init(a);
    bench.writeRunner(&runner.writer, std.fs.path.stem(c.paths[0]), &spec.bench, facts) catch |e| switch (e) {
        error.TooManyPoints => return refuse(comp, 2, try a.print("error: {s}: `//!` directive: the sweeps expand to more than {d} points\n", .{ c.paths[0], bench.points_max })),
        error.OutOfMemory, error.WriteFailed => return error.OutOfMemory,
    };
    const slots = try a.alloc(link.Server, c.thread_limit);
    var q: link.Queue = .init(slots, c.environ);
    const engine = try engineModules(a, c);
    // The runner is `std_sim.bench`, from the same tree as the contract.
    const sim_mods = engine ++ try simModules(a, c);
    const top = comp.zcu.intern_pool.stringToSlice(comp.zcu.instances.items(.name)[0]);
    const f: link.File = .{ .kind = .exe, .work_dir = c.work_dir orelse ".zig-cache/vera-tb", .name = top, .optimize = c.optimize, .modules = &sim_mods, .zig_exe = c.zig_exe, .debug_info = c.debug_info, .out_path = c.out_path, .backend = c.zig_backend };
    var built = link.buildExe(f, comp.gpa, comp.io, &q, comp.device.?.text, runner.written()) catch |e| {
        try comp.outputs.err.print(a, "error: {s}: building the testbench failed: {t}\n", .{ c.paths[0], e });
        comp.outputs.status = 1;
        return null;
    };
    defer built.deinit(comp.gpa);
    switch (built) {
        .ok => |p| {
            comp.outputs.exe = try a.dupe(u8, p);
            comp.outputs.plusargs = spec.harness.plusargs;
        },
        .failed => |bd| {
            try comp.outputs.err.print(a, "error: {s}: the generated testbench does not compile — this is an engine bug, not a problem with the model:\n", .{c.paths[0]});
            var w: Io.Writer.Allocating = .init(a);
            try bd.renderToWriter(.{}, &w.writer);
            try comp.outputs.err.appendSlice(a, w.written());
            comp.outputs.status = 1;
        },
    }
    return null;
}

/// The Clause 12 analog host library (`testbench`'s sibling, old
/// `host.zig` `buildAnalogLib`): `writeVpiLib`'s root over the device,
/// built as a shared library at `<work>/<libPrefix><top><dynamicLibSuffix>`,
/// its path in `outputs.exe`.
fn vpiLib(comp: *Compilation) !?Job {
    const c = comp.config;
    const a = comp.arena();
    const bench = codegen.exe;
    var facts = try bench.facts(a, &comp.analysis.?.device);
    facts.validate_contract = true;
    var root: Io.Writer.Allocating = .init(a);
    bench.writeVpiLib(&root.writer, std.fs.path.stem(c.paths[0]), &comp.bench.?.bench, facts) catch |e| switch (e) {
        error.TooManyPoints => return refuse(comp, 2, try a.print("error: {s}: `//!` directive: the sweeps expand to more than {d} points\n", .{ c.paths[0], bench.points_max })),
        error.OutOfMemory, error.WriteFailed => return error.OutOfMemory,
    };
    const slots = try a.alloc(link.Server, c.thread_limit);
    var q: link.Queue = .init(slots, c.environ);
    const sim_mods = try engineModules(a, c) ++ try simModules(a, c);
    const top = comp.zcu.intern_pool.stringToSlice(comp.zcu.instances.items(.name)[0]);
    const wd = c.work_dir orelse ".zig-cache/vera-vpi";
    const t = @import("builtin").target;
    const out = try a.print("{s}/{s}{s}{s}", .{ wd, t.libPrefix(), top, t.dynamicLibSuffix() });
    const f: link.File = .{ .kind = .so, .work_dir = wd, .name = top, .optimize = c.optimize, .modules = &sim_mods, .zig_exe = c.zig_exe, .debug_info = c.debug_info, .out_path = out };
    var built = link.buildExe(f, comp.gpa, comp.io, &q, comp.device.?.text, root.written()) catch |e| {
        try comp.outputs.err.print(a, "error: {s}: building the analog library failed: {t}\n", .{ c.paths[0], e });
        comp.outputs.status = 1;
        return null;
    };
    defer built.deinit(comp.gpa);
    switch (built) {
        .ok => |p| comp.outputs.exe = try a.dupe(u8, p),
        .failed => |bd| {
            var w: Io.Writer.Allocating = .init(a);
            try bd.renderToWriter(.{}, &w.writer);
            try comp.outputs.err.appendSlice(a, w.written());
            comp.outputs.status = 1;
        },
    }
    return null;
}

/// Appends each `//! param` card naming one of the root's shape
/// parameters (`Zcu.shape_params`), or any card of a mixed design, that no
/// override names to the config's overrides; whether it appended one.
fn shapeCards(comp: *Compilation) Allocator.Error!bool {
    const spec = comp.bench orelse return false;
    const ip = &comp.zcu.intern_pool;
    var all: std.ArrayList(Config.Override) = .empty;
    try all.appendSlice(comp.arena(), comp.config.overrides);
    // VAMS §7: a mixed design's digital half reads its parameters folded
    // (an A2D element's `cross`/`absdelta` arguments), so every card is a
    // compile-time value there, as the old spine's mixed runner made it.
    const mixed = if (comp.analysis) |*an| an.mixed else false;
    for (spec.bench.params) |card| {
        const shape = mixed or for (comp.zcu.shape_params.keys()) |n| {
            if (std.mem.eql(u8, ip.stringToSlice(n), card.name)) break true;
        } else false;
        if (!shape) continue;
        const given = for (all.items) |o| {
            if (std.mem.eql(u8, o.name, card.name)) break true;
        } else false;
        if (!given) try all.append(comp.arena(), .{ .name = card.name, .text = try comp.arena().print("{d}", .{card.value}), .value = card.value });
    }
    assert(all.items.len >= comp.config.overrides.len);
    if (all.items.len == comp.config.overrides.len) return false;
    comp.config.overrides = all.items;
    return true;
}

/// §9.4 what the device does with its display tasks: a testbench file's
/// `//! display record` beats the command line.
fn displayMode(comp: *const Compilation) Config.Display {
    if (comp.bench) |spec| if (spec.harness.display_record) return .record;
    return comp.config.display;
}

/// W0850 for every display or file task a device built for `displayMode`
/// will not perform (the old `warnDroppedDisplays`); `.emit` drops none.
fn warnDropped(comp: *Compilation) !void {
    const mode = displayMode(comp);
    if (mode == .emit) return;
    const displays = comp.analysis.?.device.displays.slice();
    for (displays.items(.name), displays.items(.call)) |n, call| {
        const name = comp.zcu.intern_pool.stringToSlice(n);
        const tag = vams.SysFn.Tag.fromName(name) orelse continue;
        // §9.7.3: a device reports these through its status channel.
        if (tag == .@"$fatal" or tag == .@"$error") continue;
        // §9.4: a `.record` device's `say` records these.
        if (mode == .record and codegen.zig.say.records(tag)) continue;
        const loc = instLoc(comp, call);
        switch (vams.SysFn.get(tag).family) {
            // §9.5: a file task keeps its place, and answers §9.5.1's zero descriptor.
            .file_out, .file_func => try comp.wip.add(.lower, .W0850, loc, "`{s}` — a device has no host file table, so §9.5.1's zero descriptor is the answer", .{name}),
            // else: a print, or a simulation control.
            else => if (mode == .record)
                try comp.wip.add(.lower, .W0850, loc, "`{s}` — a device's `say` records the printing tasks, not this one", .{name})
            else
                try comp.wip.add(.lower, .W0850, loc, "`{s}`", .{name}),
        }
    }
}

/// Where the user wrote what Sema lowered to Air instruction `i`.
fn instLoc(comp: *Compilation, i: Air.Inst.Index) vams.Diag.Loc {
    const s = comp.analysis.?.srcs[@backingInt(i)];
    if (s.src == .none) return .none;
    return unitInstLoc(comp.pp.output(), &comp.units.items[@backingInt(s.file)], s.src);
}

fn refuse(comp: *Compilation, status: u8, line: []const u8) !?Job {
    try comp.outputs.err.appendSlice(comp.arena(), line);
    comp.outputs.status = status;
    return null;
}

/// Raises `code`, a stage not built yet, with its title alone.
fn unbuilt(comp: *Compilation, code: vams.Diag.Code) !?Job {
    var b = comp.wip.build(.codegen, code, .none);
    try b.emit();
    return null;
}

/// `--emit-zig`: the device to `-o`, else on stdout.
fn writeText(comp: *Compilation) !void {
    const text = comp.device.?.text;
    const p = comp.config.out_path orelse return comp.outputs.out.appendSlice(comp.arena(), text);
    Io.Dir.cwd().writeFile(comp.io, .{ .sub_path = p, .data = text }) catch |e| {
        try comp.outputs.err.print(comp.arena(), "error: cannot write `{s}`: {t}\n", .{ p, e });
        comp.outputs.status = 1;
    };
}

/// §9.21.1: `name` as written, then under each include directory; null
/// when none is there.
fn findData(comp: *Compilation, name: []const u8) !?[]const u8 {
    switch (try comp.read(name)) {
        .bytes => |b| return b,
        .failed => {},
    }
    for (comp.config.include_dirs) |d| switch (try comp.read(try std.fs.path.join(comp.arena(), &.{ d, name }))) {
        .bytes => |b| return b,
        .failed => {},
    };
    return null;
}

/// The old driver's checks of the analysed root: `--param` names a
/// parameter the card may set and gives a numeric one a number;
/// `--expect-module` names the root. A refusal is written on `err`.
fn checkTop(comp: *Compilation) !bool {
    const c = comp.config;
    const a = comp.arena();
    const ip = &comp.zcu.intern_pool;
    const dev = &comp.analysis.?.device;
    const top = ip.stringToSlice(comp.zcu.instances.items(.name)[0]);
    for (c.overrides) |ov| {
        const k = for (dev.params.items(.name), dev.params.items(.local), 0..) |n, local, k| {
            if (!local and std.mem.eql(u8, ip.stringToSlice(n), ov.name)) break k;
        } else {
            try comp.outputs.err.print(a, "error: --param {s}: `{s}` declares no parameter `{s}` that --param may set\n", .{ ov.name, top, ov.name });
            comp.outputs.status = 2;
            return false;
        };
        if (dev.params.items(.ty)[k] != .string and std.math.isNan(ov.value)) {
            try comp.outputs.err.print(a, "error: --param {s}={s}: `{s}` is not a number\n", .{ ov.name, ov.text, ov.text });
            comp.outputs.status = 2;
            return false;
        }
    }
    // The old spine returned before this check for a lint and for
    // `--emit-verilog`.
    if (c.target != .lint and c.target != .verilog) if (c.expect_module) |want| if (!std.mem.eql(u8, top, want)) {
        try comp.outputs.err.print(a, "error: {s}: Verilog-A module is `{s}` but `{s}` was expected — rename one of them\n", .{ c.paths[0], top, want });
        comp.outputs.status = 1;
        return false;
    };
    return true;
}

// -- errors --

/// The codes of an input that needs a stage not built yet (AA12). A bundle
/// whose errors are all among them exits `unbuilt_status`; FX17 widens
/// this to every `unsup` and `limit` row and deletes the set.
const unbuilt_codes = [_]Diag.Code{ .E1106, .E1107, .E1108, .E1109, .E1110 };

/// Above 125, which the conformance harness reads as "the tool could not
/// run the command", so a `//! reject` fixture never passes on a stage
/// VerA lacks (a status in 1..125 is a diagnosed refusal there).
const unbuilt_status: u8 = 126;

comptime {
    for (unbuilt_codes) |c| assert(Diag.spec(c).kind == .unsup);
}

/// The exit status of a failed `d`: `unbuilt_status` when every error is
/// one of `unbuilt_codes`, else 1. The only place a bundle's status is set.
pub fn exitStatus(d: Diag) u8 {
    assert(d.failed());
    var errs: u32 = 0;
    for (d.messages()) |i| {
        const t = d.message(i).tag;
        if (t.severity != .err) continue;
        if (std.mem.findScalar(Diag.Code, &unbuilt_codes, t.code) == null) return 1;
        errs += 1;
    }
    // A suppressed error is not seen, so it is not known to be unbuilt_codes.
    assert(errs <= d.header().err_count);
    return if (errs == d.header().err_count) unbuilt_status else 1;
}

/// Every diagnostic of `comp`, relocated and sorted; owned by the caller.
fn bundle(comp: *Compilation) Allocator.Error!Diag {
    var w: Diag.Wip = .init(comp.gpa);
    defer w.deinit();
    w.levels = comp.config.levels;
    const out = comp.pp.output();
    const pp_files: u32 = @intCast(out.files.len);
    for (out.diagnostics) |d| {
        const code = std.meta.stringToEnum(Diag.Code, d.code) orelse unreachable; // The preprocessor reports catalogue codes.
        const loc: Diag.Loc = if (d.file == .none) .none else .{ .file = @fromBackingInt(@backingInt(d.file)), .start = source(out, d.file, d.start), .end = source(out, d.file, d.end) };
        var b = w.build(.preprocess, code, loc);
        b.msg("{s}", .{d.message});
        for (d.notes) |n| b.note("{s}", .{n});
        if (d.label) |l| b.label(.{ .file = loc.file, .start = source(out, d.file, l.start), .end = source(out, d.file, l.end) }, "{s}", .{l.text});
        try b.emit();
    }
    if (comp.netlist) |*n| try n.output().report(&w, @fromBackingInt(pp_files));
    const net_files: u32 = if (comp.netlist) |*n| @intCast(n.output().files.len) else 0;
    // IEEE 1364-2005 §13.2: the library-map step runs before preprocessing,
    // so on a refusal `out.files` and the netlist's are both empty and the
    // map files start at index 0.
    if (comp.libmap) |m| try m.report(&w, @fromBackingInt(pp_files + net_files));
    for (comp.units.items) |*u| {
        // The old parser's notices (W0252, W0251, W0253, W0259, W0149), an
        // analog compile's only: the IEEE 1364 route models them all.
        const notices = !comp.config.digital() and u.tree.notices.len != 0;
        if (u.tree.errors.len != 0 or notices) {
            var pw: Diag.Wip = .init(comp.gpa);
            defer pw.deinit();
            if (notices) try vams.Ast.parse_errors.reportNotices(&u.tree, &pw);
            try vams.Ast.parse_errors.report(&u.tree, &pw);
            var parsed = try pw.toOwnedBundle();
            defer parsed.deinit(comp.gpa);
            try copy(&w, parsed, out);
        }
        // On the IEEE 1364 route a code `legacy` rewords takes the old
        // engine's words, naming the unit text under its caret.
        try copyAs(&w, u.vir.diag, out, if (comp.config.digital()) u.text else null, .none);
    }
    const zf = comp.zcu.failed.slice();
    const ip = &comp.zcu.intern_pool;
    // old-final:lib/sim/digital stopped at its first refusal: the 1364 route reports
    // elaboration's first error and every warning.
    var refused = false;
    for (zf.items(.code), zf.items(.file), zf.items(.src), zf.items(.message), zf.items(.rule), zf.items(.name), zf.items(.nums), zf.items(.part), zf.items(.note), zf.items(.help), zf.items(.suggest), zf.items(.label_src), zf.items(.label), zf.items(.point), zf.items(.insert)) |code, file, src, message, rule, name, nums, part, note, help, suggest, label_src, label, point, insert| {
        const u = &comp.units.items[@backingInt(file)];
        const is_error = @tagName(code)[0] == 'E';
        // The old `--emit-rtlil` parsed and never elaborated: no warning of elaboration's.
        if (comp.config.target == .rtlil and !is_error) continue;
        if (comp.config.digital() and is_error) {
            if (refused) continue;
            refused = true;
        }
        const loc = partLoc(out, u, src, part);
        if (rule != .none and comp.config.digital()) {
            try legacy.rule(&w, rule, loc, ip.stringToSlice(name), nums, try legacy.searchOrder(comp.arena(), &comp.zcu));
        } else {
            var b = w.build(.lower, code, loc);
            // The old bag's duplicate: one code at one preprocessed start.
            // Two expansions of one macro argument are two reports at one
            // place (the place alone would keep one).
            if (sema.locate.part(&u.tree, &u.vir, src, part)) |sp| b.at = sp.bytes(&u.tree).start;
            b.msg("{s}", .{try asWritten(comp.arena(), u, src, code, ip.stringToSlice(message))});
            if (point != .empty) b.point("{s}", .{ip.stringToSlice(point)});
            if (label != .empty) b.label(unitInstLoc(out, u, label_src), "{s}", .{ip.stringToSlice(label)});
            // The old `suggestHere` came before the note under it.
            if (suggest != .empty) {
                // The rewrite replaces the report's whole token, even where
                // the report points at its first byte (a contribution).
                const text = ip.stringToSlice(suggest);
                const fix: Diag.Loc = if (sema.locate.part(&u.tree, &u.vir, src, part)) |sp| whole: {
                    const r = (sema.locate.Span{ .token = sp.token }).bytes(&u.tree);
                    break :whole relocate(out, r.start, r.end);
                } else loc;
                b.suggest(.{ .loc = fix, .replacement = text }, "did you mean `{s}`?", .{text});
            }
            if (note != .empty) b.note("{s}", .{ip.stringToSlice(note)});
            if (help != .empty) b.help("{s}", .{ip.stringToSlice(help)});
            if (insert != .empty) {
                const text = ip.stringToSlice(insert);
                b.suggest(.{ .loc = .{ .file = loc.file, .start = loc.start, .end = loc.start }, .replacement = text }, "insert `{s}` after the previous item", .{text});
            }
            try b.emit();
        }
    }
    // The float verdict's own bundle: one W0650 per unit, so its key adds
    // the message (two units at one place are two reports).
    if (comp.float) |f| try copyAs(&w, f.diag, null, null, .place_and_message);
    // A snapshot: `getAllErrors` may be called again (test-float asks per unit).
    var own = try comp.wip.snapshot();
    defer own.deinit(comp.gpa);
    try copyAs(&w, own, null, null, .place);
    return w.toOwnedBundle();
}

/// `message` with its first backquoted text replaced by the source text of
/// `src`'s token, for a code whose message quotes a literal as written
/// (E0130: Vir keeps a based literal's digits normalised, `80'sd?` for
/// `80'sd?__`); any other code's message unchanged. No storage: the token
/// is reached through the location every report already has.
fn asWritten(a: Allocator, u: *const Unit, src: Inst.Ref, code: Diag.Code, message: []const u8) Allocator.Error![]const u8 {
    if (code != .E0130) return message;
    const span = sema.locate.inst(&u.tree, &u.vir, src) orelse return message;
    const open = std.mem.findScalar(u8, message, '`') orelse return message;
    const close = std.mem.findScalarPos(u8, message, open + 1, '`') orelse return message;
    return std.mem.concat(a, u8, &.{ message[0 .. open + 1], u.tree.tokenSlice(span.token), message[close..] });
}

/// The file table `bundle`'s locations index, in the arena.
pub fn sources(comp: *Compilation) Allocator.Error![]const Diag.Source {
    const a = comp.arena();
    const out = comp.pp.output();
    const net: []const vams.spice.File = if (comp.netlist) |*n| n.output().files else &.{};
    const map: []const libmap_reader.File = if (comp.libmap) |m| m.files else &.{};
    const list = try a.alloc(Diag.Source, out.files.len + net.len + map.len);
    for (list[0..out.files.len], out.files) |*s, f| s.* = .{ .name = f.name, .text = f.source, .line_starts = try Diag.lineStarts(a, f.source) };
    for (list[out.files.len..][0..net.len], net) |*s, f| s.* = .{ .name = f.name, .text = f.text, .line_starts = try Diag.lineStarts(a, f.text) };
    for (list[out.files.len + net.len ..], map) |*s, f| s.* = .{ .name = f.name, .text = f.text, .line_starts = try Diag.lineStarts(a, f.text) };
    assert(list.len == out.files.len + net.len + map.len);
    return list;
}

/// A preprocessed-text range as a range of the original file its start
/// came from, as long as it is in the preprocessed text (the old
/// renderer's rule): a range inside a macro expansion sits at the
/// invocation with its own width, and the original file's stripped
/// comments inside it widen it.
pub fn relocate(out: vams.Preprocessor.Output, start: u32, end: u32) Diag.Loc {
    if (out.source_map.len == 0) return .none;
    const s = out.resolve(@min(start, @as(u32, @intCast(out.text.len))));
    const from = source(out, s.file, s.offset);
    const to = source(out, s.file, s.offset +| (@max(start, end) - start));
    return .{ .file = @fromBackingInt(@backingInt(s.file)), .start = from, .end = @max(from, to) };
}

/// Where Air instruction `i`'s diagnostic points: the expression Sema
/// lowered it from (`Analysis.srcs`), or `.none`.
fn airLoc(comp: *Compilation, an: *const sema.Sema.Analysis, i: @import("air").Inst.Index) Diag.Loc {
    const at = an.srcs[@backingInt(i)];
    return if (at.src == .none) .none else unitInstLoc(comp.pp.output(), &comp.units.items[@backingInt(at.file)], at.src);
}

/// Where Vir instruction `src` of unit `u` was written, as the old
/// compiler located it: a statement `<+` at its target's first byte (no
/// width), a call at its callee's name, anything else at its main token.
fn unitInstLoc(out: vams.Preprocessor.Output, u: *const Unit, src: Inst.Ref) Diag.Loc {
    const span = sema.locate.inst(&u.tree, &u.vir, src) orelse return .none;
    const r = span.bytes(&u.tree);
    return relocate(out, r.start, r.end);
}

// ---- private ----

/// Where part `part` of instruction `src` was written (`sema.locate.part`).
fn partLoc(out: vams.Preprocessor.Output, u: *const Unit, src: Inst.Ref, part: sema.Zcu.Part) Diag.Loc {
    const span = sema.locate.part(&u.tree, &u.vir, src, part) orelse return .none;
    const r = span.bytes(&u.tree);
    return relocate(out, r.start, r.end);
}

/// Every message of `d`, located in a unit's preprocessed text, into `w`.
fn copy(w: *Diag.Wip, d: Diag, out: vams.Preprocessor.Output) Allocator.Error!void {
    try copyAs(w, d, out, null, .none);
}

/// Copies each message of `d` with its labels and notes, deduped under
/// `key`; with `out`, every location is a preprocessed-text range and moves
/// to its original file.
fn copyAs(w: *Diag.Wip, d: Diag, out: ?vams.Preprocessor.Output, route: ?[]const u8, key: Diag.Wip.Builder.Key) Allocator.Error!void {
    for (d.messages()) |i| {
        const m = d.message(i);
        if (route) |t| if (legacy.byCode(m.tag.code)) {
            try legacy.code(w, m.tag.code, move(out, m.loc), t[m.loc.start..m.loc.end]);
            continue;
        };
        var b = w.build(m.tag.stage, m.tag.code, move(out, m.loc));
        b.key = key;
        if (m.msg != .none) b.msg("{s}", .{d.string(m.msg)});
        if (m.point != .none) b.point("{s}", .{d.string(m.point)});
        for (d.labels(i)) |l| b.label(move(out, l.loc), "{s}", .{d.string(l.text)});
        for (d.notes(i)) |n| {
            if (n.replacement != .none) {
                b.suggest(.{ .loc = move(out, n.fix), .replacement = d.string(n.replacement) }, "{s}", .{d.string(n.text)});
            } else if (n.kind == .note) b.note("{s}", .{d.string(n.text)}) else b.help("{s}", .{d.string(n.text)});
        }
        try b.emit();
    }
    // The rows `d` itself dropped at its own cap are collected too: they
    // count in `w`, and in its `suppressed`, so the merged bundle caps once.
    var kept_err: u32 = 0;
    var kept_warn: u32 = 0;
    var kept_run: u32 = 0;
    for (d.messages()) |i| {
        const t = d.message(i).tag;
        switch (t.severity) {
            .err => {
                kept_err += 1;
                kept_run += @intFromBool(t.stage == .run);
            },
            .warning => kept_warn += 1,
        }
    }
    const h = d.header();
    assert(h.err_count >= kept_err and h.warn_count >= kept_warn);
    w.suppressed += h.suppressed;
    w.err_count += h.err_count - kept_err;
    w.warn_count += h.warn_count - kept_warn;
    w.run_err_count += h.run_err_count - kept_run;
}

test "bundle caps the merged rows once and counts every dropped one (FX56)" {
    // Oracle: 70 + 70 collected, 64 shown, so 76 not shown; each source
    // already dropped 6 of its own, which the merge must not forget.
    const gpa = std.testing.allocator;
    var srcs: [2]Diag = undefined;
    for (&srcs, 0..) |*d, k| {
        var s: Diag.Wip = .init(gpa);
        defer s.deinit();
        for (0..70) |i| {
            const at: u32 = @intCast(k * 1000 + i);
            var b = s.build(.lower, .W0650, .{ .file = @fromBackingInt(0), .start = at, .end = at });
            b.msg("row {d}", .{at});
            try b.emit();
        }
        d.* = try s.toOwnedBundle();
    }
    defer for (&srcs) |*d| d.deinit(gpa);
    var w: Diag.Wip = .init(gpa);
    defer w.deinit();
    for (srcs) |d| try copyAs(&w, d, null, null, .none);
    var merged = try w.toOwnedBundle();
    defer merged.deinit(gpa);
    try std.testing.expectEqual(@as(u32, Diag.max_entries), merged.header().len);
    try std.testing.expectEqual(@as(u32, 140 - Diag.max_entries), merged.header().suppressed);
    try std.testing.expectEqual(@as(u32, 140), merged.header().warn_count);
}

fn move(out: ?vams.Preprocessor.Output, loc: Diag.Loc) Diag.Loc {
    const o = out orelse return loc;
    if (loc.isNone()) return loc;
    return relocate(o, loc.start, loc.end);
}

/// A stripped-text offset of `file` as an offset of its original bytes.
fn source(out: vams.Preprocessor.Output, file: vams.Preprocessor.File.Index, offset: u32) u32 {
    return vams.Preprocessor.toSourceOffset(out.files[@backingInt(file)].marks, offset);
}

// -- air_passes --

const Device = Air.Device;

/// The float verdict over `Air.Float.roots` (§11.9), each parameter's
/// ranges its box; a §4.3.2 error stops here.
fn airPassesJob(comp: *Compilation) !bool {
    const an = &comp.analysis.?;
    const a = comp.arena();
    const ip = &comp.zcu.intern_pool;
    // §3.2's order: Verify, then Liveness, then Setup, then Float.
    if (try verifyAir(comp)) |v| Air.Verify.fail(an.air, v);
    comp.liveness = try Air.Liveness.analyze(a, an.air);
    if (std.debug.runtime_safety) if (try comp.liveness.?.verify(a, an.air)) |i| std.debug.panic("Air.Liveness: instruction %{d}'s `used` breaks its definition", .{@backingInt(i)});
    comp.setup = try Air.Setup.dataInvariance(a, an.air, ip, &Air.call_facts.table.values);
    const device = &an.device;
    const roots = try Air.Float.roots(a, &an.air, device);
    assert(roots.len == device.contributions.len);
    const locs = try instLocs(a, comp);

    // VerA's `vera_timepoint` (§2.9): a region that reads a value moving
    // between the Newton iterations of one timepoint is E0531 (the old
    // `prepare.reportTimepoints`).
    for (device.timepoints.items) |region| {
        const v = try Air.Setup.timepoint(comp.gpa, an.air, ip, &Air.call_facts.table.values, region) orelse continue;
        // The old backend refused here, after its codegen line (`backend.codegen`'s).
        if (comp.outputs.status == 0) try comp.outputs.err.print(a, "error: {s}: codegen refused a construct; generated output is not usable\n", .{comp.config.paths[0]});
        comp.outputs.status = 1;
        var d = comp.wip.build(.codegen, .E0531, locs[@backingInt(region)]);
        if (!locs[@backingInt(v)].isNone()) d.label(locs[@backingInt(v)], "this value can change between iterations", .{});
        try d.emit();
    }
    try nameRoots(a, roots, device, ip, locs, an.srcs);
    const params = try paramsOf(a, &an.air, device, ip, locs);
    const probe_names = try a.alloc([]const u8, device.nodes.len);
    for (probe_names, 0..) |*n, k| n.* = Device.nodeName(device, ip, @fromBackingInt(@as(u32, @intCast(k))));

    comp.float = try Air.Float.analyze(comp.gpa, an.air, ip, .{
        .params = params,
        .roots = roots,
        .locs = locs,
        .probe_names = probe_names,
        .unknown_bound = comp.config.unknown_bound,
        .calls = &Air.call_facts.table.values,
        .levels = comp.config.levels,
    });
    // The block and the device agree (diag-text Z3): one W0650 per unit
    // compiled `.strict`, when the warning is on and the model is accepted.
    const f = &comp.float.?;
    const h = f.diag.header();
    // A deduplicated row (two units at one place) or a full table drops one.
    if (comp.wip.enabled(.W0650) and f.error_count == 0 and h.deduped == 0 and h.suppressed == 0) {
        var strict: u32 = 0;
        for (f.verdict.modes) |m| strict += @intFromBool(m == .strict);
        var warned: u32 = 0;
        for (f.diag.messages()) |i| warned += @intFromBool(f.diag.message(i).tag.code == .W0650);
        assert(warned == strict);
    }
    return !comp.wip.failed() and !f.diag.failed();
}

/// Sema's Air checked against `Air.zig`'s invariants: the first one
/// broken, or null when every one holds or the build has no runtime
/// safety (a release build skips the walk). A violation is a Sema bug.
pub fn verifyAir(comp: *Compilation) Allocator.Error!?Air.Verify.Violation {
    if (!std.debug.runtime_safety) return null;
    return Air.Verify.verify(comp.gpa, comp.analysis.?.air, &comp.zcu.intern_pool);
}

/// Where each instruction of the analysis points a diagnostic: the
/// expression Sema lowered it from (`Analysis.srcs`'s alloc/arg rule),
/// `.none` where it has none. In `a`.
pub fn instLocs(a: Allocator, comp: *Compilation) Allocator.Error![]const vams.Diag.Loc {
    const an = &comp.analysis.?;
    const locs = try a.alloc(vams.Diag.Loc, an.srcs.len);
    for (locs, an.srcs) |*l, s| l.* = if (s.src == .none) .none else unitInstLoc(comp.pp.output(), &comp.units.items[@backingInt(s.file)], s.src);
    assert(locs.len == an.srcs.len);
    return locs;
}

// ---- private ----

/// Names and locates each contribution root as the user wrote its first
/// `<+` (`V(hi,lo)`/`I(hi,lo)`, ground spelled `gnd` by `Device.nodeName`):
/// W0650's headline. Asserts every root gets one: a pass input built with
/// no name is the bug class `Air.Float.roots` used to leave (airpasses.md §0).
fn nameRoots(a: Allocator, roots: []Air.Float.Root, device: *const Device, ip: *const InternPool, locs: []const vams.Diag.Loc, srcs: []const sema.Sema.Analysis.Src) Allocator.Error!void {
    assert(roots.len == device.contributions.len);
    const access = device.contributions.items(.access);
    const hi = device.contributions.items(.hi);
    const lo = device.contributions.items(.lo);
    const resist = device.contributions.items(.resist);
    for (roots, 0..) |*r, k| {
        r.name = try std.fmt.allocPrint(a, "{s}({s},{s})", .{
            if (access[k] == .potential) "V" else "I",
            Device.nodeName(device, ip, hi[k]),
            Device.nodeName(device, ip, lo[k]),
        });
        r.loc = locs[@backingInt(resist[k])];
    }
    // Roots one source `<+` wrote (instances of one module) share a site.
    var first: std.AutoHashMapUnmanaged(sema.Sema.Analysis.Src, u32) = .empty;
    for (roots, 0..) |*r, k| {
        const at = srcs[@backingInt(resist[k])];
        if (at.src == .none) continue;
        const got = try first.getOrPut(a, at);
        if (!got.found_existing) got.value_ptr.* = @intCast(k);
        r.site = got.value_ptr.*;
    }
    for (roots) |r| assert(r.name.len != 0);
}

/// Each `device.params` row, named and located at its declaration
/// (`Sema/param.zig`'s `setSrc` calls): one pass over every `arg`
/// instruction maps a row to it, since lowering mints exactly one per row.
fn paramsOf(a: Allocator, air: *const Air, device: *const Device, ip: *const InternPool, locs: []const vams.Diag.Loc) Allocator.Error![]Air.Float.Param {
    const n = device.params.len;
    const arg_of = try a.alloc(u32, n);
    @memset(arg_of, std.math.maxInt(u32));
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (tags, datas, 0..) |tag, data, i| {
        if (tag != .arg) continue;
        const k = data.ty_index.index;
        if (k < n) arg_of[k] = @intCast(i);
    }
    const names = device.params.items(.name);
    const params = try a.alloc(Air.Float.Param, n);
    for (params, 0..) |*p, k| {
        assert(arg_of[k] != std.math.maxInt(u32)); // every row gets its `arg`
        p.* = .{
            .ranges = try floatRanges(a, device.paramRanges(@fromBackingInt(@as(u32, @intCast(k))))),
            .name = ip.stringToSlice(names[k]),
            .loc = locs[arg_of[k]],
        };
    }
    assert(params.len == device.params.len);
    return params;
}

/// A parameter's `Device` ranges as `Float` reads them; a bound that does
/// not fold proves nothing.
fn floatRanges(a: Allocator, ranges: []const Device.Range) Allocator.Error![]const Air.Interval.Range {
    var out: std.ArrayList(Air.Interval.Range) = .empty;
    for (ranges) |r| {
        if (r.strings) continue;
        try out.append(a, .{ .kind = if (r.exclude) .exclude else .from, .lo = r.lo, .hi = r.hi, .lo_inclusive = r.lo_closed, .hi_inclusive = r.hi_closed });
    }
    return out.items;
}
