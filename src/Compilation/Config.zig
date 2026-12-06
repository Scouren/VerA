//! One compilation's configuration, resolved: what `vera`'s command
//! line (or the LSP, or a test) decides before any file is read. Replaces
//! the old `Cli` + `Settings` + `Request` (old-final:lib/TODO.md §3.2, Appendix A.2):
//! one flat value, every slice borrowed for the `Compilation`'s life. Zig's
//! `Compilation/Config.zig` resolved options.
//!
//! Cites: §3.4 (`overrides`), §3.6.2 (`std_defs`), §7.4.4
//! (`discipline_resolution`), §9.4 (`display`), §10 (`defines`,
//! `include_dirs`), annex C (`sim`), annex E.2 (`spice_path`); IEEE
//! 1364-2005 §13.2 (`libmaps`, `search`), §28 (`protect_keys`).
//!
//! Contents:
//! - fields, each with a default
//! - `pub const ZigBackend`, `pub const Sim`, `pub const Display`, `pub const Override`, `pub const Verilog`, `pub const Overlay`, `pub const Target`
//! - `pub const stack_size: usize`
//! - `pub fn digital(c: Config) bool`

const std = @import("std");
const vams = @import("vams");
const codegen = @import("codegen");

/// The inputs; `paths[0]` is the one compiled, the rest are `.v` units
/// after it in command-line order (IEEE 1364-2005 §13.4.1).
paths: []const []const u8 = &.{},
/// Searched in order for an `include, ahead of the built-in annex D files.
include_dirs: []const []const u8 = &.{},
/// `-D`: `NAME` or `NAME=TEXT`, defined before the sources.
defines: []const []const u8 = &.{},
/// Prepends annex D (§3.6.2); the Table E.1 primitives come either way.
std_defs: bool = true,
language: vams.Ast.KeywordSet = .vams_2023,
sim: Sim = .verilog_ams,
/// `--allow=`/`--warn=`/`--deny=`/`--forbid=`.
levels: vams.Diag.Levels = .empty,
/// §3.4 `--param`, in order.
overrides: []const Override = &.{},
discipline_resolution: enum { basic, detail } = .basic,
display: Display = .record,
/// The solver's compliance bound (`--unknown-bound`); null is
/// `Air.Float.default_unknown_bound`.
unknown_bound: ?f64 = null,
/// `--spice`: an annex E.2 netlist read beside the source.
spice_path: ?[]const u8 = null,
/// `--protect-keys`: IEEE 1364-2005 §28's key file.
protect_keys: ?[]const u8 = null,
libmaps: []const []const u8 = &.{},
search: []const []const u8 = &.{},
/// A `.v` design's events at one time step before a zero-delay loop is
/// refused (`--event-budget=`).
event_budget: u64 = 10_000_000,
negative_timing: bool = false,
/// A VPI application watches the design (`src/vpi_host.zig`): the digital
/// lowering keeps its object model's side tables (`sema.digital.Vpi`).
vpi: bool = false,
/// IEEE 1364-2005 §26.1.1 the application's registered system tasks and
/// functions, looked up before the built-in ones.
user_systfs: ?@import("sema").digital.UserSystfs = null,
/// VAMS §12.32.1 the analog system functions an application registered
/// vpiIntFunc (`src/vpi_host.zig`): a call of one is an `integer`.
int_systfs: []const []const u8 = &.{},
/// What the compilation builds.
target: Target = .lint,
/// `--emit-verilog`'s own flags; null for every other target.
verilog: ?Verilog = null,
/// `--validate-contract`: an `--emit-exe`/`--run` runner declares
/// `vera_validate_contract`, which turns the contract's checks on.
validate_contract: bool = false,
/// `--check` beside another target (`--emit-zig -o x --check`).
check: bool = false,
/// `--emit-zig` or `-o` beside `--check`/`--emit-so`: the device text too.
zig: bool = false,
/// `--expect-module=`: refuses a top module of another name.
expect_module: ?[]const u8 = null,
/// `-o`.
out_path: ?[]const u8 = null,
/// Where a `zig` child's files go; null: `.zig-cache/vera-tb`.
work_dir: ?[]const u8 = null,
/// The `contract` module root a `zig` child compiles the device against.
contract: ?[]const u8 = null,
/// The tree the compiler's own `std_kernels`, `std_sim`, `vams` and Gompute
/// math are read from (`<tree>/lib/std/…`, `<tree>/gompute/math.zig`);
/// null: the tree `contract` sits in.
runtime: ?[]const u8 = null,
/// `--emit-osdi`: a directory of finished `.osdi` libraries shared by every
/// work directory (`vera-osdi` in Zig's global cache); null builds always.
artifact_cache: ?[]const u8 = null,
/// `--dyn`: the `dyn` module root an `--emit-so` library exports through.
dyn: ?[]const u8 = null,
zig_exe: []const u8 = "zig",
/// `--zig-backend=`: the backend every `zig` child builds with; null is
/// `ZigBackend.auto` for the optimize mode.
zig_backend: ?ZigBackend = null,
optimize: std.lang.Optimize = .fast,
debug_info: bool = false,
/// Every unit `.strict`, ignoring the float verdict (`DeclGen.Options.strict`).
strict_units: bool = false,
/// `--certify`: an `--emit-exe`/`--run` runner runs its finite-difference,
/// finite-value and state gates (`std_sim.bench`'s `fd_certify`), unless the
/// fixture is `//! fd-exempt`.
certify: bool = false,
jac_f32: bool = false,
jac_f32_host: bool = false,
/// `-j`/`--jobs=`: sizes every `Io.Group` and the `link.Queue`.
thread_limit: u32 = 1,
/// The process environment, passed to the `zig` children (`link.Server.environ`).
environ: std.process.Environ = .empty,
/// Test hook (`--test-check-pause-ms=`): `link.File.check_pause` of a
/// `--check`, so a test overlaps two checks deterministically.
check_pause: std.Io.Duration = .zero,
/// Files whose bytes are given instead of read (the LSP's open documents);
/// borrowed.
overlays: []const Overlay = &.{},

/// The `zig` backends (`link.ZigBackend`).
pub const ZigBackend = @import("link").ZigBackend;
/// `--sim=`: the language family.
pub const Sim = enum { verilog_ams, verilog_a, verilog };
/// §9.4's display modes.
pub const Display = codegen.Display;
/// One `--param NAME=VALUE`: its text (a string parameter's value) and the
/// number, NaN when the text is not one.
pub const Override = struct { name: []const u8, text: []const u8, value: f64 };

/// `--emit-verilog`: `--digital-pins` (a file of port names when one exists,
/// else the list), `--power-pins`, `--vdd=`.
pub const Verilog = struct { digital_pins: ?[]const u8 = null, power_pins: bool = false, vdd: f64 = 1.8 };

/// One file's bytes as an editor holds them.
pub const Overlay = struct { path: []const u8, bytes: []const u8 };

/// The one artifact a compilation ends in. `lint` stops after the
/// analysis; the rest name a backend (`codegen.Backend`).
pub const Target = enum {
    lint,
    /// A `.v` design elaborated, then stopped (IEEE 1364-2005 §12.1.3).
    elab,
    /// The device text (`--emit-zig`; with `check`, type-checked too).
    zig,
    /// `--check` alone.
    check,
    so,
    osdi,
    exe,
    run,
    verilog,
    rtlil,
    /// The Clause 12 analog host library a VPI host loads (`src/vpi_host.zig`):
    /// the device with its contribution rows, and `std_sim.bench.vpi`.
    vpi_lib,
};

/// Every worker's stack, lazily committed (Zig's `main.zig` thread stack;
/// docs/ARCHITECTURE.md decision 2): the stages recurse with the source's nesting, up to
/// `vams.Parse.max_depth`.
pub const stack_size: usize = 256 << 20;

const Config = @This();

/// Whether the design is IEEE 1364 (a `.v` input): it runs in `std_sim`
/// instead of becoming a device.
pub fn digital(c: Config) bool {
    std.debug.assert(c.paths.len != 0);
    return std.mem.eql(u8, std.fs.path.extension(c.paths[0]), ".v");
}
