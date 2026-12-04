//! The `diff-render` oracle: `vams.render.expr` (the new vpiDecompile text)
//! against old `src/vpi/decompile.zig` (IEEE 1364-2005 §26.6.26 b),
//! §26.6.19 g): "the same precedence and associativity as the source") on
//! every expression of every `.v`, `.va` and `.vams` fixture under
//! `VERA_FIXTURE_ROOT`. Both parsers run over the one preprocessed text; an
//! old expression and a new node are the same expression when their main
//! tokens start at the same byte (a call's at its callee's name, as old's
//! parser keys it) and each is the only one there. Each such pair's two
//! texts must be equal; a pair left after the in-code rulings stands only
//! when a line of `tests/differential/render.rulings` pins both its texts
//! (`<fixture> <clause>: old `<old>` new `<new>``; a line no pair uses fails,
//! STALE); a fixture whose pairs still differ fails unless a line of
//! `tests/differential/render.xfail` names it (an unexpected pass fails).
//!
//! Contents: none public; tests only.

const std = @import("std");
const Io = std.Io;
const vams = @import("vams");
const frontend = @import("frontend");
const diag = @import("diag");
const decompile = @import("vpi").decompile;
const sema = @import("sema");
const std_sim = @import("std_sim");
const options = @import("repo_env");
const Ast = vams.Ast;
const clause = @import("clause.zig");

/// Differences printed per fixture.
const examples_max = 3;

test "vpiDecompile: vams.render == old decompile on every fixture expression" {
    var result: anyerror!void = {};
    const t = try std.Thread.spawn(.{ .stack_size = 256 << 20 }, run, .{&result});
    t.join();
    return result;
}

// ---- private ----

const Tally = struct { fixtures: u32 = 0, skipped: u32 = 0, pairs: u64 = 0, ruled: u32 = 0, by_file: u32 = 0, differ: u32 = 0, xfailed: u32 = 0, failed: u32 = 0 };

/// One `render.rulings` line: a differing pair's two texts, byte for byte.
const Rule = struct { line: u32, clause: []const u8, old: []const u8, new: []const u8, used: bool = false };

/// `render.rulings` by fixture: `<fixture> <clause>: old `<old>` new `<new>``,
/// `#` comments and blank lines skipped.
fn readRulings(arena: std.mem.Allocator, text: []const u8) !std.StringArrayHashMapUnmanaged(std.ArrayList(Rule)) {
    var map: std.StringArrayHashMapUnmanaged(std.ArrayList(Rule)) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    var n: u32 = 0;
    while (lines.next()) |line| {
        n += 1;
        if (line.len == 0 or line[0] == '#') continue;
        const sp = std.mem.findScalar(u8, line, ' ') orelse return error.RulingHasNoClause;
        const o = std.mem.find(u8, line, ": old `") orelse return error.RulingHasNoOld;
        const m = std.mem.findLast(u8, line, "` new `") orelse return error.RulingHasNoNew;
        if (m < o or line[line.len - 1] != '`') return error.RulingMalformed;
        const gop = try map.getOrPut(arena, line[0..sp]);
        if (!gop.found_existing) gop.value_ptr.* = .empty;
        try gop.value_ptr.append(arena, .{ .line = n, .clause = line[sp + 1 .. o + 1], .old = line[o + ": old `".len .. m], .new = line[m + "` new `".len .. line.len - 1] });
    }
    return map;
}

test readRulings {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const map = try readRulings(arena.allocator(), "# c\nv/a.v §5.1: old `{2{a}}` new `{a, a}`\n\nv/a.v §5.2: old `x` new `y`\n");
    try std.testing.expectEqual(1, map.count());
    const rs = map.get("v/a.v").?.items;
    try std.testing.expectEqual(2, rs.len);
    try std.testing.expectEqualStrings("{2{a}}", rs[0].old);
    try std.testing.expectEqualStrings("{a, a}", rs[0].new);
    try std.testing.expectEqual(4, rs[1].line);
}

fn run(result: *anyerror!void) void {
    result.* = runAll();
}

fn runAll() !void {
    const io = std.testing.io;
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const xfail_path = try std.fs.path.join(arena, &.{ options.repoRoot(), "tests/differential/render.xfail" });
    const xfail_text = try Io.Dir.cwd().readFileAlloc(io, xfail_path, arena, .limited(1 << 20));
    var xfail: std.StringHashMapUnmanaged(void) = .empty;
    var lines = std.mem.splitScalar(u8, xfail_text, '\n');
    while (lines.next()) |line| {
        if (line.len == 0 or line[0] == '#') continue;
        try xfail.put(arena, line[0 .. std.mem.findScalar(u8, line, ' ') orelse line.len], {});
    }
    const rulings_path = try std.fs.path.join(arena, &.{ options.repoRoot(), "tests/differential/render.rulings" });
    var rulings = try readRulings(arena, try Io.Dir.cwd().readFileAlloc(io, rulings_path, arena, .limited(1 << 20)));
    // A ruling's clause must be one its fixture cites (`clause.uncited`).
    for (rulings.keys(), rulings.values()) |rel, l| {
        const fx = try Io.Dir.cwd().readFileAlloc(io, try std.fs.path.join(arena, &.{ options.fixtureRoot(), rel }), arena, .limited(1 << 26));
        for (l.items) |r| if (clause.uncited(r.clause, fx)) |c| {
            std.debug.print("RULING render.rulings:{d} {s} cites {s}, which the fixture's //! lrm and //! inherited lines do not\n", .{ r.line, rel, c });
            return error.RulingCitesAnotherClause;
        };
    }
    var out: Io.Writer.Allocating = .init(arena);
    var tally: Tally = .{};
    var seen: std.StringHashMapUnmanaged(void) = .empty;
    var per: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer per.deinit();
    for (try collect(arena, io)) |rel| {
        _ = per.reset(.retain_capacity);
        const rules: []Rule = if (rulings.getPtr(rel)) |l| l.items else &.{};
        const why = try checkFixture(per.allocator(), io, rel, rules, &tally) orelse {
            tally.skipped += 1;
            continue;
        };
        tally.fixtures += 1;
        const listed = xfail.contains(rel);
        if (listed) try seen.put(arena, rel, {});
        if (why.len != 0) {
            tally.differ += 1;
            if (listed) tally.xfailed += 1 else {
                tally.failed += 1;
                try out.writer.print("FAIL {s}:\n{s}", .{ rel, why });
            }
        } else if (listed) {
            tally.failed += 1;
            try out.writer.print("XPASS {s}: agrees now; delete its render.xfail line\n", .{rel});
        }
    }
    for (rulings.keys(), rulings.values()) |rel, l| for (l.items) |r| if (!r.used) {
        tally.failed += 1;
        try out.writer.print("STALE render.rulings:{d} {s}: no differing pair of the fixture is old `{s}` new `{s}`\n", .{ r.line, rel, r.old, r.new });
    };
    var it = xfail.keyIterator();
    while (it.next()) |k| if (!seen.contains(k.*)) {
        tally.failed += 1;
        try out.writer.print("STALE {s}: render.xfail names a fixture that was not compared\n", .{k.*});
    };
    std.debug.print("{s}diff-render: {d} fixtures, {d} expression pairs ({d} ruled: old folded them; {d} ruled by file), {d} fixtures differ ({d} listed), {d} skipped (a parser refused), {d} failures\n", .{ out.written(), tally.fixtures, tally.pairs, tally.ruled, tally.by_file, tally.differ, tally.xfailed, tally.skipped, tally.failed });
    if (tally.failed != 0) return error.DiffRenderFailed;
}

/// Every `.v`, `.va` and `.vams` fixture, relative to the root, sorted.
fn collect(arena: std.mem.Allocator, io: Io) ![]const []const u8 {
    var dir = try Io.Dir.cwd().openDir(io, options.fixtureRoot(), .{ .iterate = true });
    defer dir.close(io);
    var walker = try dir.walk(arena);
    defer walker.deinit();
    var list: std.ArrayList([]const u8) = .empty;
    while (try walker.next(io)) |entry| {
        if (entry.kind != .file) continue;
        const ext = std.fs.path.extension(entry.path);
        if (!std.mem.eql(u8, ext, ".va") and !std.mem.eql(u8, ext, ".vams") and !std.mem.eql(u8, ext, ".v")) continue;
        try list.append(arena, try arena.dupe(u8, entry.path));
    }
    std.mem.sort([]const u8, list.items, {}, struct {
        fn lt(_: void, a: []const u8, b: []const u8) bool {
            return std.mem.order(u8, a, b) == .lt;
        }
    }.lt);
    return list.items;
}

/// Null when either side refuses the fixture; else the differences' text
/// ("" when every pair agrees).
fn checkFixture(arena: std.mem.Allocator, io: Io, rel: []const u8, rules: []Rule, tally: *Tally) !?[]const u8 {
    const path = try std.fs.path.join(arena, &.{ options.fixtureRoot(), rel });
    const digital = std.mem.eql(u8, std.fs.path.extension(rel), ".v");
    const source = try Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 26));
    const bag = try arena.create(diag.Bag);
    bag.* = .init(arena);
    var files: frontend.Files = .init(io, arena);
    const include = try std.fs.path.join(arena, &.{ options.fixtureRoot(), "include" });
    const pp = frontend.preprocessor.process(arena, source, .{
        .include_dirs = &.{ std.fs.path.dirname(path).?, include },
        .file_name = path,
        .std_defs = !digital,
        .spice_primitives = !digital,
        .bag = bag,
        .files = &files,
    }) catch |e| switch (e) {
        error.OutOfMemory => return e,
        error.PreprocessFailed => return null,
    };
    const text = try arena.dupeSentinel(u8, pp.text, 0);
    var old_tokens = try frontend.lexer.tokenize(arena, text, null);
    const starts = old_tokens.items(.start);
    var p = frontend.Parser.Parser.init(arena, text, old_tokens.items(.tag), starts, bag);
    p.digital = digital;
    p.setLanguage(if (digital) .v1364_2005 else .vams_2023);
    const file = p.parseSourceFile() catch |e| switch (e) {
        error.OutOfMemory => return e,
        error.ParseError => return null,
    };
    const tree = try Ast.parse(arena, text, .{ .keywords = if (digital) .v1364_2005 else .vams_2023 });
    if (tree.errors.len != 0) return null;

    // Old expressions by their main token's byte; `maxInt` marks a byte two share.
    const none = std.math.maxInt(u32);
    var old_at: std.AutoHashMapUnmanaged(u32, u32) = .empty;
    for (0..file.exprs.len()) |k| {
        const id: frontend.Ast.ExprId = @fromBackingInt(@as(u32, @intCast(k)));
        const tok = file.exprs.mainTok(id);
        if (tok >= starts.len) continue;
        const gop = try old_at.getOrPut(arena, starts[tok]);
        gop.value_ptr.* = if (gop.found_existing) none else @intCast(k);
    }
    var new_at: std.AutoHashMapUnmanaged(u32, u32) = .empty;
    const tags = tree.nodes.items(.tag);
    for (tags, 0..) |tag, n| {
        if (!isExpression(tag)) continue;
        const node: Ast.Node.Index = @fromBackingInt(@as(u32, @intCast(n)));
        const gop = try new_at.getOrPut(arena, tree.tokenStart(keyToken(&tree, node)));
        if (!gop.found_existing) {
            gop.value_ptr.* = @intCast(n);
            continue;
        }
        // Old keys a hierarchical name and a call as one expression at their
        // first name: the whole (`a.b`, `f(x)`) wins over the name inside
        // it, whichever node the parser made first.
        const held = gop.value_ptr.*;
        if (held == none) continue;
        const outer = struct {
            fn rank(t: Ast.Node.Tag) u8 {
                return switch (t) {
                    .identifier => 0,
                    .field_access => 1,
                    .call => 2,
                    else => 3, // else: no other node shares a name's token
                };
            }
        }.rank;
        const new_rank, const held_rank = .{ outer(tag), outer(tags[held]) };
        gop.value_ptr.* = if (new_rank > held_rank and new_rank != 3)
            @intCast(n)
        else if (held_rank > new_rank and held_rank != 3)
            held
        else if (new_rank == 1 and held_rank == 1)
            @intCast(@max(n, held)) // the outer of two hierarchical names
        else
            none;
    }
    // Old decompile writes into vpi_get_str's fixed buffer and bounds its
    // work stack by it (`Todo.init`): a fixed writer of that size, both sides.
    var want_buf: [4095]u8 = undefined;
    var got_buf: [4095]u8 = undefined;
    const Pair = struct { at: u32, old: []const u8, new: []const u8 };
    var differ: std.ArrayList(Pair) = .empty;
    var keys: std.ArrayList(u32) = .empty;
    var kit = old_at.keyIterator();
    while (kit.next()) |k| try keys.append(arena, k.*);
    std.mem.sort(u32, keys.items, {}, std.sort.asc(u32));
    for (keys.items) |key| {
        const o = old_at.get(key).?;
        if (o == none) continue;
        const n = new_at.get(key) orelse continue;
        if (n == none) continue;
        var want: Io.Writer = .fixed(&want_buf);
        var got: Io.Writer = .fixed(&got_buf);
        // An expression past the buffer is cut, as vpi_get_str cuts it.
        decompile.decompile(&want, &file, @fromBackingInt(o)) catch continue;
        vams.render.expr(&got, &tree, @fromBackingInt(n)) catch continue;
        tally.pairs += 1;
        if (std.mem.eql(u8, want.buffered(), got.buffered())) continue;
        try differ.append(arena, .{ .at = key, .old = try arena.dupe(u8, want.buffered()), .new = try arena.dupe(u8, got.buffered()) });
    }
    // Ruling: old's parser folded a constant expression (a concatenation,
    // a replication, a mintypmax) before decompile saw it. A pair stands
    // when the new front end evaluates both texts to the same value; a pair
    // around one stands when the new text, each ruled operand's new text
    // replaced by its old, is the old text. So a wrong render still differs.
    var ruled: std.ArrayList(Pair) = .empty;
    var left: std.ArrayList(Pair) = .empty;
    for (differ.items) |d| (if (try sameValue(arena, d.old, d.new) or try lostIndex(arena, d.old, d.new)) &ruled else &left).append(arena, d) catch return error.OutOfMemory;
    var changed = true;
    while (changed) {
        changed = false;
        var k: usize = 0;
        while (k < left.items.len) {
            const d = left.items[k];
            var swapped: []const u8 = d.new;
            for (ruled.items) |r| swapped = try std.mem.replaceOwned(u8, arena, swapped, r.new, r.old);
            if (std.mem.eql(u8, swapped, d.old)) {
                try ruled.append(arena, d);
                _ = left.orderedRemove(k);
                changed = true;
            } else k += 1;
        }
    }
    tally.ruled += @intCast(ruled.items.len);
    // A pair the code cannot rule stands when a `render.rulings` line of the
    // fixture pins both its texts, byte for byte.
    var at: usize = 0;
    while (at < left.items.len) {
        const d = left.items[at];
        const hit = for (rules) |*r| {
            if (std.mem.eql(u8, r.old, d.old) and std.mem.eql(u8, r.new, d.new)) break r;
        } else null;
        if (hit) |r| {
            r.used = true;
            tally.by_file += 1;
            _ = left.orderedRemove(at);
        } else at += 1;
    }
    var why: Io.Writer.Allocating = .init(arena);
    for (left.items, 0..) |d, k| {
        if (k == examples_max) {
            try why.writer.print("  ... {d} more\n", .{left.items.len - examples_max});
            break;
        }
        try why.writer.print("  @{d}: old `{s}`, new `{s}`\n", .{ d.at, d.old, d.new });
    }
    return why.written();
}

/// Whether the new front end evaluates constant expressions `old` and
/// `new` to one value: both the values of parameters of one module, through
/// elaboration and the digital lowering (IEEE 1364 constant folding), then
/// compared bit for bit as the run starts (their widths aside: old sized a
/// folded constant its own way). False when either is no constant.
fn sameValue(arena: std.mem.Allocator, old: []const u8, new: []const u8) !bool {
    const src = try std.fmt.allocPrint(arena, "module m; parameter A = {s}; parameter B = {s}; endmodule\n", .{ old, new });
    var pp: vams.Preprocessor = .init(arena, .{ .std_defs = false });
    try pp.addUnit("ruling.v", src);
    while (try pp.run()) |_| return false;
    const out = try arena.create(vams.Preprocessor.Output);
    out.* = pp.output();
    if (out.failed) return false;
    const tree = try arena.create(Ast);
    tree.* = try Ast.parse(arena, try arena.dupeSentinel(u8, out.text, 0), .{});
    if (tree.errors.len != 0) return false;
    const vir = try vams.AstGen.generate(arena, tree, .{ .directives = out.directives });
    if (vir.diag.failed()) return false;
    var zcu: sema.Zcu = try .init(arena);
    _ = try zcu.addFile("ruling.v", vir, 0);
    try sema.Sema.elaborate(&zcu, .{ .roots = .first });
    for (zcu.failed.items(.code)) |code| if (@tagName(code)[0] == 'E') return false;
    if (zcu.instances.len == 0) return false;
    var why: sema.digital.Why = .{};
    const l = sema.digital.lower(arena, &zcu, .{ .sources = &.{.{ .tree = tree, .pp = out }} }, &why) catch return false;
    var w: Io.Writer.Discarding = .init(&.{});
    var st = std_sim.State.init(arena, &l.program, &w.writer) catch return false;
    var lits: [2]std_sim.logic.Literal = undefined;
    var found: u2 = 0;
    for (l.slot_names, 0..) |name, slot| {
        const k: usize = if (std.mem.eql(u8, name, "A")) 0 else if (std.mem.eql(u8, name, "B")) 1 else continue;
        const lit = std_sim.eval.read(&st, arena, @intCast(slot)) catch return false;
        lits[k] = lit;
        found += 1;
    }
    if (found != 2) return false;
    // Extended to the wider by each one's own sign (old spelled an unsized
    // signed constant from its 64-bit value: `'shffffffff` is
    // `'shffffffffffffffff` there, both -1).
    const width = @max(lits[0].width, lits[1].width);
    for (0..width) |i| if (bitOf(lits[0], i) != bitOf(lits[1], i)) return false;
    return true;
}

/// Bit `i` of `lit` as its plane pair, sign- or zero-extended past its width.
fn bitOf(lit: std_sim.logic.Literal, i: usize) u2 {
    const at = if (i < lit.width) i else if (lit.signed) lit.width - 1 else return 0;
    const n = lit.planes.len / 2;
    const v: u2 = @intCast((lit.planes[at / 64] >> @intCast(at % 64)) & 1);
    const u: u2 = @intCast((lit.planes[n + at / 64] >> @intCast(at % 64)) & 1);
    return v | (u << 1);
}

/// Ruling: old's parser lost a hierarchical name's index expression
/// (`target[].val` for `target[i].val`): `old` is `new` with every
/// bracket's contents dropped, and has an empty `[]`.
fn lostIndex(arena: std.mem.Allocator, old: []const u8, new: []const u8) !bool {
    if (std.mem.find(u8, old, "[]") == null) return false;
    var out: std.ArrayList(u8) = .empty;
    var depth: u32 = 0;
    for (new) |c| {
        if (c == ']') depth -|= 1;
        if (depth == 0) try out.append(arena, c);
        if (c == '[') depth += 1;
    }
    return std.mem.eql(u8, out.items, old);
}

/// The token old's parser keys `node` at: a call's callee name (its main
/// token is its `(`), a hierarchical name's first component.
fn keyToken(tree: *const Ast, node: Ast.Node.Index) Ast.TokenIndex {
    var n = node;
    var steps: usize = 0;
    // A hierarchical name (`g[1].r`, `c.inc(4)`): its first component's.
    while (steps < tree.nodes.len) : (steps += 1) switch (tree.nodeTag(n)) {
        .field_access => n = tree.nodeData(n).node_and_token[0],
        .call => n = tree.nodeData(n).node_and_extra[0],
        .index => {
            const base = tree.nodeData(n).node_and_node[0];
            if (steps == 0 or !nameLike(tree, base)) break;
            n = base;
        },
        else => break,
    };
    return tree.nodeMainToken(n);
}

/// Whether `n` is a name, or a select of one inside a hierarchical name.
fn nameLike(tree: *const Ast, n: Ast.Node.Index) bool {
    return switch (tree.nodeTag(n)) {
        .identifier, .field_access, .index => true,
        else => false,
    };
}

/// The node tags `vams.render.expr` spells: expressions and event expressions.
fn isExpression(tag: Ast.Node.Tag) bool {
    return switch (tag) {
        .identifier, .number_literal, .string_literal, .unary, .binary, .ternary, .mintypmax, .field_access, .index, .range_select, .indexed_select_up, .indexed_select_down, .call, .port_branch, .concat, .assign_pattern, .multi_concat, .pattern_repl, .paramset_output => true,
        else => false,
    };
}
