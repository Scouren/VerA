//! The process's one VPI session: the open `Table`, the digital run it
//! watches, the phase and the product's invocation. `open` -> a table the
//! routines answer from; `attachDigital` -> a run they read and drive;
//! `close` -> every registry reset; `runStartupRoutines` -> the
//! application's registrations; `vpi_get_vlog_info` -> the invocation.
//! Cites: VAMS-2023 §12.17, §12.33.2; IEEE 1364-2005 §26.2.4.
//!
//! ponytail: one session per process, in a global, and not thread-safe. No
//! Clause 12 routine takes a context or thread argument, so a per-design
//! context is a parameter no conforming application could pass.
//!
//! Contents:
//! - `pub const Phase`, `pub const Session`, `pub var s: Session`, `pub var version`
//! - `pub fn init(gpa: std.mem.Allocator) void`
//! - `pub fn open(gpa: std.mem.Allocator, table: *const Table) std.mem.Allocator.Error!void`
//! - `pub fn attachDigital(program: *const std_sim.Program, state: *std_sim.State) std.mem.Allocator.Error!void`
//! - `pub fn close() void`
//! - `pub fn runStartupRoutines() void`
//! - `pub fn runStartupTable(table: ?[*]const ?abi.StartupFn) void`
//! - `pub fn setInvocation(argc: c_int, argv: [*c][*c]u8) void`
//! - `pub fn vpi_get_vlog_info(vlog_info_p: ?*abi.VlogInfo) c_int`

const std = @import("std");
const assert = std.debug.assert;
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const abi = @import("abi.zig");
const status = @import("status.zig");
const print = @import("print.zig");
const traverse = @import("traverse.zig");
const callback = @import("callback.zig");
const systf = @import("systf.zig");
const value_put = @import("value_put.zig");
const run = @import("run.zig");
const delays = @import("delays.zig");
const analog = @import("analog.zig");

pub const Phase = enum(u8) { closed, startup, compiled, running, ended };

pub const Session = struct {
    /// `init`'s; the library names no global allocator.
    gpa: std.mem.Allocator = undefined,
    phase: Phase = .closed,
    table: ?*const Table = null,
    /// A digital design's.
    program: ?*const std_sim.Program = null,
    state: ?*std_sim.State = null,
    iters: traverse.Iters = .empty,
    cbs: callback.Registry = .empty,
    systfs: systf.Registry = .empty,
    events: value_put.Events = .empty,
    clock: run.Clock = .{},
    point: analog.Point = .{},
};

/// The C ABI passes no context.
pub var s: Session = .{};

/// Figure 12-12's `version`: the VerA release, set by the host (its
/// `build_options.version`); empty until then.
pub var version: [:0]const u8 = "";

/// Whether `init` ran: `s.gpa` is defined.
var inited = false;

/// The product's invocation, as its `main` received it. Kept by pointer: the
/// C runtime owns `argv` for the life of the process.
var inv_argc: c_int = 0;
var inv_argv: [*c][*c]u8 = null;

/// The most entries `runStartupTable` reads before it stops looking for the
/// 0 terminator.
const startup_routines_max = 1 << 16;

/// The host's first call: every registry allocates from `gpa`.
pub fn init(gpa: std.mem.Allocator) void {
    assert(s.phase == .closed);
    s.gpa = gpa;
    inited = true;
}

/// Makes `table` the one every routine answers from, closing any previous
/// one. `table` is borrowed until `close`. Calls `init(gpa)` if no host did.
pub fn open(gpa: std.mem.Allocator, table: *const Table) std.mem.Allocator.Error!void {
    assert(s.phase != .startup);
    if (s.table != null) close();
    if (!inited) init(gpa);
    table.verify();
    s.table = table;
    s.phase = .compiled;
    assert(s.state == null);
}

/// The digital run `state` of `program` becomes the one the routines read
/// and drive: its descriptor table takes the library's channels, and
/// `run.attach` installs the engine seam (`State.vpi`). Both are borrowed
/// until `close`.
pub fn attachDigital(program: *const std_sim.Program, state: *std_sim.State) std.mem.Allocator.Error!void {
    assert(s.table != null);
    assert(s.state == null);
    assert(state.p == program);
    try print.attach(&state.files, state.arena);
    s.program = program;
    s.state = state;
    try run.attach(state);
    assert(s.state == state);
}

/// Frees every registry and forgets the table and the run; every handle
/// goes stale and the error status clears.
pub fn close() void {
    if (s.state) |st| {
        run.detach();
        print.detach(&st.files, st.arena);
    }
    if (inited) {
        traverse.reset();
        callback.reset();
        value_put.reset();
        systf.reset();
        delays.reset();
        analog.reset();
        print.reset();
    }
    s.table = null;
    s.program = null;
    s.state = null;
    s.phase = .closed;
    status.clearError();
    assert(status.vpi_chk_error(null) == 0);
}

/// Calls each entry of the application's `vlog_startup_routines` once, in
/// order, stopping at the 0 terminator (§12.33.2). A binary that calls this
/// must link a `vlog_startup_routines`; the `@extern` is inside this body,
/// so a binary that never calls it needs none.
pub fn runStartupRoutines() void {
    runStartupTable(@extern(?[*]const ?abi.StartupFn, .{ .name = "vlog_startup_routines" }));
}

/// The loop of `runStartupRoutines` over a given table, phase `.startup`
/// around it. A null table is a no-op: an application that registers
/// nothing at startup is legal.
pub fn runStartupTable(table: ?[*]const ?abi.StartupFn) void {
    assert(s.phase != .startup);
    const entries = table orelse return;
    const was = s.phase;
    s.phase = .startup;
    for (0..startup_routines_max) |i| {
        const f = entries[i] orelse break;
        f();
    }
    s.phase = was;
    assert(s.phase != .startup);
}

/// A host calls this once, from its `main`, before the startup routines run.
/// Asserts the C runtime's `main` contract: `argc` is not negative and
/// `argv` holds it.
pub fn setInvocation(argc: c_int, argv: [*c][*c]u8) void {
    assert(argc >= 0);
    assert(argc == 0 or argv != null);
    inv_argc = argc;
    inv_argv = argv;
}

/// "shall obtain the following information about Verilog-AMS product
/// execution: The number of invocation options (argc), Invocation option
/// values (argv), Product and version strings ... The routine shall return
/// TRUE on success and FALSE on failure."
pub export fn vpi_get_vlog_info(vlog_info_p: ?*abi.VlogInfo) c_int {
    if (status.refused("vpi_get_vlog_info")) return 0;
    const out = vlog_info_p orelse {
        status.fail("BADINFO", "vpi_get_vlog_info: vlog_info_p is NULL", .{});
        return 0;
    };
    assert(inv_argc >= 0);
    assert(inv_argc == 0 or inv_argv != null);
    out.* = .{
        .argc = inv_argc,
        .argv = inv_argv,
        .product = @ptrCast(&status.product_name),
        .version = @constCast(version.ptr),
    };
    return 1;
}
