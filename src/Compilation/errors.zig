//! The errors job (lib/TODO.md §3, Zig's `Compilation.getAllErrorsAlloc`):
//! every stage's diagnostics in, one `Diag` bundle out, each location moved
//! from the stage's own text (the preprocessed text, a Vir instruction, a
//! netlist file, a library map) to the original file the user wrote, then
//! sorted in source order by `Wip.toOwnedBundle`. The file table it
//! indexes is `sources`: the preprocessor's files, then the netlist's,
//! then the library maps' (IEEE 1364-2005 §13.2, read before preprocessing).
//!
//! Cites no LRM clause: the stages cite theirs.
//!
//! Contents:
//! - `pub const unbuilt_status: u8`, `pub fn status(d: Diag) u8`
//! - `pub fn bundle(comp: *Compilation) Allocator.Error!Diag`
//! - `pub fn sources(comp: *Compilation) Allocator.Error![]const Diag.Source`
//! - `pub fn relocate(out: vams.Preprocessor.Output, start: u32, end: u32) Diag.Loc`
//! - `pub fn airLoc(comp: *Compilation, an: *const sema.Sema.Analysis, i: Air.Inst.Index) Diag.Loc`
//! - `pub fn instLoc(out: vams.Preprocessor.Output, u: *const Compilation.Unit, src: Inst.Ref) Diag.Loc`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const sema = @import("sema");
const Compilation = @import("../Compilation.zig");
const Diag = vams.Diag;
const Inst = vams.Vir.Inst;
const legacy = @import("legacy.zig");
const libmap = @import("vams").libmap;

/// The codes of an input that needs a stage not built yet (AA12). A bundle
/// whose errors are all among them exits `unbuilt_status`; FX17 widens
/// this to every `unsup` and `limit` row and deletes the set.
const unbuilt = [_]Diag.Code{ .E1106, .E1107, .E1108, .E1109, .E1110 };

/// Above 125, which the conformance harness reads as "the tool could not
/// run the command", so a `//! reject` fixture never passes on a stage
/// VerA lacks (a status in 1..125 is a diagnosed refusal there).
pub const unbuilt_status: u8 = 126;

comptime {
    for (unbuilt) |c| assert(Diag.spec(c).kind == .unsup);
}

/// The exit status of a failed `d`: `unbuilt_status` when every error is
/// one of `unbuilt`, else 1. The only place a bundle's status is set.
pub fn status(d: Diag) u8 {
    assert(d.failed());
    var errs: u32 = 0;
    for (d.messages()) |i| {
        const t = d.message(i).tag;
        if (t.severity != .err) continue;
        if (std.mem.findScalar(Diag.Code, &unbuilt, t.code) == null) return 1;
        errs += 1;
    }
    // A suppressed error is not seen, so it is not known to be unbuilt.
    assert(errs <= d.header().err_count);
    return if (errs == d.header().err_count) unbuilt_status else 1;
}

/// Every diagnostic of `comp`, relocated and sorted; owned by the caller.
pub fn bundle(comp: *Compilation) Allocator.Error!Diag {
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
    // lib/sim/digital stopped at its first refusal: the 1364 route reports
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
            if (label != .empty) b.label(instLoc(out, u, label_src), "{s}", .{ip.stringToSlice(label)});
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
    // A snapshot: `getAllErrors` may be called again (diff-float asks per unit).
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
fn asWritten(a: Allocator, u: *const Compilation.Unit, src: Inst.Ref, code: Diag.Code, message: []const u8) Allocator.Error![]const u8 {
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
    const map: []const libmap.File = if (comp.libmap) |m| m.files else &.{};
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
pub fn airLoc(comp: *Compilation, an: *const sema.Sema.Analysis, i: @import("air").Inst.Index) Diag.Loc {
    const at = an.srcs[@backingInt(i)];
    return if (at.src == .none) .none else instLoc(comp.pp.output(), &comp.units.items[@backingInt(at.file)], at.src);
}

/// Where Vir instruction `src` of unit `u` was written, as the old
/// compiler located it: a statement `<+` at its target's first byte (no
/// width), a call at its callee's name, anything else at its main token.
pub fn instLoc(out: vams.Preprocessor.Output, u: *const Compilation.Unit, src: Inst.Ref) Diag.Loc {
    const span = sema.locate.inst(&u.tree, &u.vir, src) orelse return .none;
    const r = span.bytes(&u.tree);
    return relocate(out, r.start, r.end);
}

// ---- private ----

/// Where part `part` of instruction `src` was written (`sema.locate.part`).
fn partLoc(out: vams.Preprocessor.Output, u: *const Compilation.Unit, src: Inst.Ref, part: sema.Zcu.Part) Diag.Loc {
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
