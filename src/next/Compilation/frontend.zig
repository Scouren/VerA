//! The jobs before the design exists: the command line's files read, the
//! annex E.2 netlist read, the units preprocessed in command-line order
//! (serial, VAMS §10's macro state carries across them), each text parsed
//! and AstGen'd (one job per text, on a worker), then the elaboration into
//! `Zcu`. Every request a stage raises (`include, `.INCLUDE`/`.LIB`/`.HDL`)
//! is answered by `Compilation.read`. Each job returns whether its
//! successors may run; what stopped it is in the diagnostics or
//! `Compilation.outputs`.
//!
//! Cites: VAMS-2023 §10 (`include, `define), annex E.2 (the netlist);
//! IEEE 1364-2005 §13.4.1 (the units' order), §13.2/§13.5.1/§13.7.1
//! (library maps, `-L`, the search order), §28 (`--protect-keys`).
//!
//! Contents:
//! - `pub fn readInputs(comp: *Compilation) !bool`
//! - `pub fn spice(comp: *Compilation) !bool`
//! - `pub fn preprocess(comp: *Compilation) !bool`
//! - `pub fn astgen(comp: *Compilation, unit: u32, failed: *std.atomic.Value(bool), oom: *std.atomic.Value(bool)) void`
//! - `pub fn semaTop(comp: *Compilation) !bool`
//! - `pub fn notBuilt(comp: *Compilation, b: Compilation.Backend, what: []const u8) !void`
//! - `pub const requests_max: u32`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const sema = @import("sema");
const InternPool = @import("intern_pool");
const bench = @import("codegen").bench;
const Compilation = @import("../Compilation.zig");
const errors = @import("errors.zig");
const libmap = @import("libmap.zig");
const Zcu = sema.Zcu;

/// Most file requests one reader raises before the compilation gives up
/// on it: each answer is a distinct path, so past this the input names
/// more files than any design (the preprocessor's own `files_max`).
pub const requests_max: u32 = vams.Preprocessor.files_max;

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
pub fn readInputs(comp: *Compilation) !bool {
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
        comp.bench = bench.Spec.parse(comp.arena(), (try comp.read(c.paths[0])).bytes, null) catch |e| {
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
pub fn spice(comp: *Compilation) !bool {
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
pub fn preprocess(comp: *Compilation) !bool {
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
        try comp.wip.add(.parse, .E0250, errors.relocate(out, d.at, d.at), "`default_discipline under --sim=verilogA", .{});
    // ponytail: one unit per compilation. The preprocessor writes one text
    // whose directive events are positions in it; a unit per input waits
    // for `Directives` per unit (docs/rewrite/comp.md, "decisions").
    // Empty, not undefined: `destroy` frees every unit, also one whose
    // parse or AstGen ran out of memory.
    const text = try comp.arena().dupeSentinel(u8, out.text, 0);
    try comp.units.append(comp.gpa, .{ .text = text, .tree = .{ .source = text, .tokens = .empty, .nodes = .empty, .extra_data = &.{}, .errors = &.{} }, .vir = empty_vir, .builtins = 0 });
    assert(comp.units.items.len == 1);
    return true;
}

/// Parse and AstGen of `units[unit]`, on a worker: a parse error sets
/// `failed` (the tree's errors are reported), running out of memory `oom`.
pub fn astgen(comp: *Compilation, unit: u32, failed: *std.atomic.Value(bool), oom: *std.atomic.Value(bool)) void {
    astgenUnit(comp, unit) catch {
        oom.store(true, .monotonic);
        return;
    } orelse failed.store(true, .monotonic);
}

/// Elaborates the units: a device has one root (VAMS §6.2.2), a `.v`
/// simulation every uninstantiated module (IEEE 1364-2005 §12.1.1).
/// Stops on an AstGen or elaboration error.
pub fn semaTop(comp: *Compilation) !bool {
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
    // instantiates; with none it is refused, as lib/sim/digital did, at the
    // unit's first token. An analog unit with no module of its own got
    // E1001 above unless it is only checked, which builds nothing (§6.2).
    if (comp.config.digital()) {
        const u = &comp.units.items[0];
        const at = u.tree.tokenStart(0);
        try comp.wip.add(.lower, .E1100, errors.relocate(comp.pp.output(), at, at), "digital execution found no top-level module", .{});
    }
    return false;
}

/// Writes the "not built" refusal for `b` and sets `not_built_status`: the fixture
/// needs a backend `vera-next` does not have yet.
pub fn notBuilt(comp: *Compilation, b: Compilation.Backend, what: []const u8) !void {
    assert(comp.outputs.not_built == null);
    try comp.outputs.err.print(comp.arena(), "error: {s}: {s} is not built in vera-next yet (backend `{t}`)\n", .{ comp.config.paths[0], what, b });
    comp.outputs.not_built = b;
    comp.outputs.status = Compilation.not_built_status;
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
/// `Compilation.Unit` to carry its own library).
fn libraries(comp: *Compilation) !bool {
    const c = comp.config;
    var r: libmap.Reader = .init(comp.arena(), c.libmaps);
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
fn builtinModules(comp: *const Compilation, u: *const Compilation.Unit) u32 {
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
fn declStart(u: *const Compilation.Unit, d: vams.Vir.Decl) u32 {
    const data = u.vir.instructions.items(.data)[@backingInt(d.inst)];
    return u.tree.tokenStart(u.tree.nodeMainToken(data.pl_node.src_node));
}

/// The name of the file declaration `d` of `u` was written in.
fn declSource(comp: *const Compilation, u: *const Compilation.Unit, d: vams.Vir.Decl) []const u8 {
    const out = comp.pp.output();
    const at = declStart(u, d);
    return out.files[@backingInt(out.resolve(at).file)].name;
}

/// §3.13.1 each declaration-table row's source file (`Zcu.File.decl_files`):
/// 0 for the prelude the preprocessor ran before the first unit (annex D,
/// Table E.1), else 1 + the file its main token was written in.
fn declFiles(comp: *Compilation, u: *const Compilation.Unit) Allocator.Error![]const u32 {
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
/// `zcu.lib_order`. Mirrors the old `lib/sim/digital/bind.zig:41
/// libraries` (`unitOf(more_starts, main_tok)`).
fn assignLibraries(comp: *Compilation, file: sema.Zcu.File.Index, u: *const Compilation.Unit) Allocator.Error!void {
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
fn spiceCards(arena: Allocator, source: []const u8) Allocator.Error![]const u8 {
    var out: std.ArrayList(u8) = .empty;
    var lines = std.mem.splitScalar(u8, source, '\n');
    while (lines.next()) |raw| {
        const line = std.mem.trim(u8, raw, " \t\r");
        const rest = std.mem.trimStart(u8, std.mem.cutPrefix(u8, line, "//!") orelse continue, " \t");
        const card = std.mem.cutPrefix(u8, rest, "spice") orelse continue;
        if (card.len == 0 or (card[0] != ' ' and card[0] != '\t')) continue;
        if (out.items.len != 0) try out.append(arena, '\n');
        try out.appendSlice(arena, std.mem.trim(u8, card, " \t"));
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
pub fn readFailed(comp: *Compilation, path: []const u8, e: anyerror) !void {
    const w = &comp.outputs.err;
    if (e == error.StreamTooLong)
        try w.print(comp.arena(), "error[E1013]: `{s}` is larger than {d} bytes; see `vera --explain E1013`\n", .{ path, vams.Preprocessor.max_text_bytes })
    else
        try w.print(comp.arena(), "error: cannot read `{s}`: {t}\n", .{ path, e });
}
