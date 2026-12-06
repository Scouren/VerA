//! The Zig backend (Zig's `codegen/c.zig`, named for the language it
//! emits): one analysed device in, its Zig source out. `DeclGen` numbers
//! the unknowns, builds `Lanes` over them (the lanes and uses of every
//! value), then writes the file, and `Function` the one body. Cites the clauses its files cite.
//!
//! Contents:
//! - `pub const DeclGen`, `pub const Function`, `pub const Lanes`, `pub const Ident`, `pub const say`
//! - `pub fn generate(gpa: Allocator, in: codegen.Input, options: codegen.Options) Allocator.Error!codegen.Result`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const codegen = @import("../codegen.zig");
const Air = @import("air");
/// The device-lifetime state and the file's declarations.
pub const DeclGen = @import("zig/DeclGen.zig");
/// One body's statements.
pub const Function = @import("zig/Function.zig");
/// The lanes and uses of every value.
pub const Lanes = @import("zig/Lanes.zig");
/// A Verilog-A name as the ABI's Zig identifier.
pub const Ident = @import("zig/Ident.zig");
/// §9.4 the display tasks as records.
pub const say = @import("zig/say.zig");

/// Writes `in`'s device. The text in `.ok` is `gpa`'s; a `.fail` names
/// what this backend does not spell yet, also in `gpa`.
pub fn generate(gpa: Allocator, in: codegen.Input, options: codegen.Options) Allocator.Error!codegen.Result {
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    var dg: DeclGen = .{
        .gpa = gpa,
        .arena = arena,
        .air = in.air,
        .ip = in.ip,
        .device = in.device,
        .liveness = in.liveness,
        .invariance = in.setup,
        .verdict = in.verdict,
        .live = undefined, // `genFile` builds it once `U` is known
        .options = options,
    };
    var out: std.Io.Writer.Allocating = .init(gpa);
    defer out.deinit();
    dg.genFile(&out) catch |e| switch (e) {
        error.OutOfMemory => return error.OutOfMemory,
        error.CodegenFail => {
            const also = try gpa.alloc(codegen.Failure.Also, dg.failure_also.len);
            var made: usize = 0;
            errdefer {
                for (also[0..made]) |a| gpa.free(a.msg);
                gpa.free(also);
            }
            for (also, dg.failure_also) |*a, x| {
                a.* = .{ .inst = x.inst, .msg = try gpa.dupe(u8, x.msg) };
                made += 1;
            }
            return .{ .fail = .{ .msg = try gpa.dupe(u8, dg.failure.?), .code = dg.failure_code, .inst = dg.failure_inst, .also = also } };
        },
    };
    if (options.facts) |x| {
        x.shared_noise = @import("zig/noise.zig").sharesGenerator(dg.noise_rows);
        var n: usize = 0;
        for (dg.systf_sites) |s| n += @intFromBool(s.task and s.read);
        x.live_tasks = try gpa.alloc(Air.Inst.Index, n);
        n = 0;
        for (dg.systf_sites) |s| if (s.task and s.read) {
            x.live_tasks[n] = s.call;
            n += 1;
        };
    }
    const text = try out.toOwnedSlice();
    assert(text.len != 0);
    return .{ .ok = .{ .text = text } };
}

test {
    _ = DeclGen;
    _ = Function;
    _ = Lanes;
    _ = Ident;
    _ = @import("zig/stamps.zig");
    _ = @import("zig/state.zig");
    _ = say;
    _ = @import("zig/calls.zig");
    _ = @import("zig/host.zig");
    _ = @import("zig/vpi.zig");
    _ = @import("zig/field_use.zig");
}
