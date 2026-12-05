//! The reject half of VerA's analog plug: one `vera --lint` child per fixture,
//! its stderr read as the headlines the driver renders (`error[E0313]: ...`,
//! one block each), judged against the fixture's `//! reject` and
//! `//! reject-only` patterns (`verifyRejected`). The expected behavior is a
//! diagnostic, never a transcript; `Analog.zig` owns the run half and the
//! command line.
//!
//! Oracle: `tests/canary/EXPECT.tsv` rows `reject_*`.
//!
//! Contents:
//! - `pub fn verifyRejected(arena: std.mem.Allocator, io: Io, argv: []const []const u8, f: Fixture, d: tb.Spec, w: *Io.Writer) !Result`

const std = @import("std");
const tb = @import("codegen").bench;
const harness = Fixtures;
const Fixtures = @import("Fixtures.zig");
const Child = @import("Child.zig");

const Io = std.Io;
const Fixture = harness.Fixture;
const Result = harness.Result;

/// Runs `argv` (a `vera --lint` line) and holds its refusal to the fixture's
/// `//! reject` patterns: each names a block of the output (a code, or a
/// substring of the rendered text), and under `//! reject-only` every error
/// block is named by some pattern. Exit 0 is an acceptance; any status but 1
/// (the compile's refusal) FAILs naming it, so a crash is never a reject.
pub fn verifyRejected(arena: std.mem.Allocator, io: Io, argv: []const []const u8, f: Fixture, d: tb.Spec, w: *Io.Writer) !Result {
    const got = Child.capture(arena, io, argv) catch |err| {
        try w.print("FAIL {s}: spawning vera: {t}\n", .{ f.path, err });
        return .unmet;
    };
    if (got.exit == 0) {
        try w.print("FAIL {s}: expected a diagnostic, but it compiled cleanly\n", .{f.path});
        return .unmet;
    }
    if (got.exit != 1) {
        try w.print("FAIL {s}: vera --lint exited {d}, not a refusal:\n{s}\n", .{ f.path, got.exit, got.stderr });
        return .unmet;
    }
    const bs = try blocks(arena, got.stderr);

    for (d.harness.reject) |pattern| {
        if (anySays(bs, pattern)) continue;
        try w.print("FAIL {s}: diagnostic substring not found: \"{s}\"\n{s}\n", .{ f.path, pattern, got.stderr });
        return .unmet;
    }
    // `//! reject-only`: the refusal is the named rule's alone. An error no
    // pattern names is a second refusal riding inside this one, which a plain
    // `reject` cannot see.
    if (harness.probe_reject_only) {
        for (bs) |b| if (!named(b, d.harness.reject)) {
            try w.print("ONLY-NO {s}: {s}\n", .{ f.path, b.code });
            return .met;
        };
        try w.print("ONLY-OK {s}\n", .{f.path});
        return .met;
    }
    if (d.harness.reject_only) for (bs) |b| if (!named(b, d.harness.reject)) {
        try w.print("FAIL {s}: `//! reject-only`, and a second error fired: {s}\n{s}\n", .{ f.path, b.code, got.stderr });
        return .unmet;
    };
    return .met;
}

// ---- private ----

/// One rendered diagnostic: its headline's code and the text up to the next
/// headline (snippet, carets, notes).
const Block = struct { code: []const u8, is_error: bool, text: []const u8 };

/// The blocks of a rendered stream. A headline is a line `error[CODE]: ...`
/// or `warning[CODE]: ...` (the bracketed spelling, never a fixed width); a
/// block ends at the next line that starts with `error`, `warning` or `===`,
/// which also cuts off the driver's `error: could not compile` footer.
fn blocks(arena: std.mem.Allocator, text: []const u8) ![]const Block {
    var list: std.ArrayList(Block) = .empty;
    var at: usize = 0;
    var start: ?usize = null;
    var code: []const u8 = "";
    var is_error = false;
    while (at <= text.len) {
        const end = std.mem.findScalarPos(u8, text, at, '\n') orelse text.len;
        const line = text[at..end];
        const err = std.mem.startsWith(u8, line, "error");
        if (err or std.mem.startsWith(u8, line, "warning") or std.mem.startsWith(u8, line, "===")) {
            if (start) |s| try list.append(arena, .{ .code = code, .is_error = is_error, .text = text[s..at] });
            start = null;
            const open = std.mem.findScalar(u8, line, '[');
            const close = std.mem.findScalar(u8, line, ']');
            if (open != null and close != null and open.? < close.? and std.mem.startsWith(u8, line[close.? + 1 ..], ":")) {
                start = at;
                code = line[open.? + 1 .. close.?];
                is_error = err;
            }
        }
        at = end + 1;
    }
    if (start) |s| try list.append(arena, .{ .code = code, .is_error = is_error, .text = text[s..] });
    return list.items;
}

/// Whether block `b` says `pattern`: its code when `pattern` is one, any
/// block for the two phase labels the in-process judge derived from a stage
/// (the driver does not print stages), else a substring of the rendered text.
fn says(b: Block, pattern: []const u8) bool {
    if (isCode(pattern)) return std.mem.eql(u8, b.code, pattern);
    if (std.mem.eql(u8, pattern, "DiagnosticsReported") or std.mem.eql(u8, pattern, "ParseError")) return true;
    return std.mem.find(u8, b.text, pattern) != null;
}

fn anySays(bs: []const Block, pattern: []const u8) bool {
    for (bs) |b| if (says(b, pattern)) return true;
    return false;
}

/// Whether some pattern names error block `b` (warnings are not second errors).
fn named(b: Block, patterns: []const []const u8) bool {
    if (!b.is_error) return true;
    for (patterns) |p| if (says(b, p)) return true;
    return false;
}

/// `E0313`, `W0650`: a letter and digits.
fn isCode(pattern: []const u8) bool {
    if (pattern.len < 2 or (pattern[0] != 'E' and pattern[0] != 'W')) return false;
    for (pattern[1..]) |c| if (!std.ascii.isDigit(c)) return false;
    return true;
}

test "blocks split at headlines and drop the footer" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const bs = try blocks(arena_state.allocator(), "warning[W0650]: slow\n  --> a:1\n\nerror[E0517]: bad `x`\n  | x\n\nerror: could not compile due to 1 previous error(s)\n");
    try std.testing.expectEqual(@as(usize, 2), bs.len);
    try std.testing.expectEqualStrings("E0517", bs[1].code);
    try std.testing.expect(bs[1].is_error and !bs[0].is_error);
    try std.testing.expect(says(bs[1], "bad `x`") and !says(bs[1], "could not compile"));
    try std.testing.expect(says(bs[1], "E0517") and !says(bs[1], "E0501"));
    try std.testing.expect(named(bs[0], &.{}) and !named(bs[1], &.{"E0501"}));
}
