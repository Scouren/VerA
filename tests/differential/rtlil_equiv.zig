//! `zig build rtlil-equiv`: diff-rtlil's tiebreaker held to its own
//! canary, and VerA's own `--emit-rtlil` inputs (`tests/rtlil/*.v`)
//! through it. Oracle: Yosys (`comp/yosys.zig`) proves `vera-next`'s RTLIL
//! of each input equivalent to `vera`'s; and the same check refuses a
//! planted fault (the old text of `counter.v` with its `&q` turned into
//! `|q`), so a check that passes everything fails here. The limits the old
//! driver refused and the new one lifted (`lifted`, rest.md NX8/Q13) have
//! no old text: their gold is Yosys's own `read_verilog` of the file from
//! its first `module` (a nature or discipline carries no digital content,
//! VAMS §3.6). Yosys is required:
//! without it the step fails.
//! Clauses: none (an equivalence of two netlists).
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const options = @import("comp_options");
const repo_env = @import("repo_env");
const yosys = @import("comp/yosys.zig");

/// tests/rtlil/lifted: the inputs only vera-next lowers: the old driver's E1243
/// (an out-of-range constant select reads x, IEEE 1364-2005 §5.2.1), E1275
/// (a fold limit) and E1200 (a file with natures and no analog content).
const lifted = [_][]const u8{ "constant_select_out_of_range", "constant_wider_than_fold_limit", "mixed_signal_description" };

// ---- private ----

/// Yosys's RTLIL of `src` from its first `module`, read by its own
/// Verilog frontend.
fn yosysGold(arena: std.mem.Allocator, io: Io, src: []const u8, work: []const u8) ![]const u8 {
    const text = try Io.Dir.cwd().readFileAlloc(io, src, arena, .limited(1 << 20));
    const at = (std.mem.find(u8, text, "\nmodule ") orelse return error.NoModule) + 1; // a line's start, not a comment's word
    try Io.Dir.cwd().createDirPath(io, work);
    const v = try std.fs.path.join(arena, &.{ work, "gold.v" });
    const il = try std.fs.path.join(arena, &.{ work, "gold_v.il" });
    try Io.Dir.cwd().writeFile(io, .{ .sub_path = v, .data = text[at..] });
    const r = try std.process.run(arena, io, .{ .argv = &.{ options.yosys, "-q", "-p", try std.fmt.allocPrint(arena, "read_verilog {s}; write_rtlil {s}", .{ v, il }) } });
    switch (r.term) {
        .exited => |c| if (c == 0) return Io.Dir.cwd().readFileAlloc(io, il, arena, .limited(1 << 24)),
        else => {}, // else: a signal is a failure too
    }
    std.debug.print("yosys read_verilog {s} failed:\n{s}\n", .{ src, r.stderr });
    return error.YosysReadFailed;
}

/// One driver's `--emit-rtlil` of `src`; fails unless it exits 0.
fn emit(arena: std.mem.Allocator, io: Io, exe: []const u8, src: []const u8) ![]const u8 {
    const r = try std.process.run(arena, io, .{ .argv = &.{ exe, "--emit-rtlil", src } });
    switch (r.term) {
        .exited => |c| if (c == 0) return r.stdout,
        else => {}, // else: a signal is a failure too
    }
    std.debug.print("{s} --emit-rtlil {s} failed:\n{s}\n", .{ exe, src, r.stderr });
    return error.EmitFailed;
}

/// `text` with counter.v's `case (q[1:0])` labels 0 and 1 traded: the
/// arms' bodies swapped. Asserts both labels were there.
fn swapArms(arena: std.mem.Allocator, text: []const u8) ![]const u8 {
    const a = try std.mem.replaceOwned(u8, arena, text, "case 2'00\n", "case 2'@@\n");
    const b = try std.mem.replaceOwned(u8, arena, a, "case 2'01\n", "case 2'00\n");
    const c = try std.mem.replaceOwned(u8, arena, b, "case 2'@@\n", "case 2'01\n");
    try std.testing.expect(!std.mem.eql(u8, a, text) and !std.mem.eql(u8, b, a));
    return c;
}

test "rtlil-equiv: vera-next's RTLIL of tests/rtlil is Yosys-equivalent to vera's, and a planted fault is not" {
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const io = std.testing.io;
    const work = try std.fs.path.join(a, &.{ repo_env.repoRoot(), "zig-out", "rtlil-equiv" });
    const old_exe = try Io.Dir.cwd().realPathFileAlloc(io, options.vera, a);
    const new_exe = try Io.Dir.cwd().realPathFileAlloc(io, options.vera_next, a);
    var failed: u32 = 0;
    for ([_][]const u8{ "counter", "fold_1364", "null_ports" }) |stem| {
        const src = try std.fmt.allocPrint(a, "{s}/tests/rtlil/{s}.v", .{ repo_env.repoRoot(), stem });
        const old = try emit(a, io, old_exe, src);
        const new = try emit(a, io, new_exe, src);
        if (try yosys.equivalent(a, io, options.yosys, work, old, new)) |why| {
            std.debug.print("tests/rtlil/{s}.v: not equivalent:\n{s}\n", .{ stem, why });
            failed += 1;
        }
        // The recorded text (tests/rtlil/<stem>.expected.il, written once by the old driver).
        const rec = try Io.Dir.cwd().readFileAlloc(io, try std.fmt.allocPrint(a, "{s}/tests/rtlil/{s}.expected.il", .{ repo_env.repoRoot(), stem }), a, .limited(1 << 24));
        if (try yosys.equivalent(a, io, options.yosys, work, rec, new)) |why| {
            std.debug.print("tests/rtlil/{s}.expected.il: new text not equivalent:\n{s}\n", .{ stem, why });
            failed += 1;
        }
        if (std.mem.eql(u8, stem, "counter")) {
            // A flipped cell type in the recorded file is caught.
            const flipped = try std.mem.replaceOwned(u8, a, rec, "cell $reduce_and $vera$c2", "cell $reduce_or $vera$c2");
            try std.testing.expect(!std.mem.eql(u8, flipped, rec));
            try std.testing.expect(try yosys.equivalent(a, io, options.yosys, work, flipped, new) != null);
            // The canary: `tc = &q` as `|q` is another circuit.
            const fault = try std.mem.replaceOwned(u8, a, old, "cell $reduce_and $vera$c2", "cell $reduce_or $vera$c2");
            try std.testing.expect(!std.mem.eql(u8, fault, old));
            try std.testing.expect(try yosys.equivalent(a, io, options.yosys, work, old, fault) != null);
            // The structural canary: the case's two arms swapped (the
            // shape vera-next rebuilds from pcs), and new's text the same way.
            for ([_][]const u8{ old, new }) |text| {
                const swapped = try swapArms(a, text);
                try std.testing.expect(try yosys.equivalent(a, io, options.yosys, work, old, swapped) != null);
            }
        }
    }
    for (lifted) |stem| {
        const src = try std.fmt.allocPrint(a, "{s}/tests/rtlil/lifted/{s}.v", .{ repo_env.repoRoot(), stem });
        const gold = try yosysGold(a, io, src, work);
        const new = try emit(a, io, new_exe, src);
        if (try yosys.equivalent(a, io, options.yosys, work, gold, new)) |why| {
            std.debug.print("tests/rtlil/lifted/{s}.v: not equivalent to Yosys's own reading:\n{s}\n", .{ stem, why });
            failed += 1;
        }
    }
    try std.testing.expectEqual(@as(u32, 0), failed);
}
