//! Where a Vir instruction, or a part of one (`Zcu.Part`), was written:
//! a token of the unit's tree, as the old compilers placed a report. One
//! answer for the driver (`src/next/Compilation/errors.zig`) and for the
//! oracles that compare a report's byte (diff-sim).
//! Cites no LRM clause: the reports cite theirs.
//!
//! Contents:
//! - `pub const Span = struct` (`bytes`)
//! - `pub fn inst(tree: *const Ast, vir: *const Vir, src: Inst.Ref) ?Span`
//! - `pub fn part(tree: *const Ast, vir: *const Vir, src: Inst.Ref, p: Zcu.Part) ?Span`
//! - `pub fn hasToken(vir: *const Vir, r: Inst.Ref) bool`
//! - `pub const Place = struct`, `pub fn placeDisplays(gpa: std.mem.Allocator, ip: *InternPool, device: *Air.Device, srcs: []const Sema.Analysis.Src, where: anytype) std.mem.Allocator.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const vams = @import("vams");
const Zcu = @import("../Zcu.zig");
const Sema = @import("../Sema.zig");
const Air = @import("air");
const InternPool = @import("intern_pool");
const Ast = vams.Ast;
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Token = Ast.TokenIndex;

/// A report's place: a token, its whole text or (`point`) its first byte.
pub const Span = struct {
    token: Token,
    point: bool = false,

    /// The span's byte range in the tree's source.
    pub fn bytes(s: Span, tree: *const Ast) struct { start: u32, end: u32 } {
        const at = tree.tokenStart(s.token);
        return .{ .start = at, .end = if (s.point) at else at + @as(u32, @intCast(tree.tokenSlice(s.token).len)) };
    }
};

/// Where instruction `src` was written, as the old compiler located it: a
/// statement `<+` at its target's first byte, a call at its callee's name,
/// anything else at its main token; null for none or a literal.
pub fn inst(tree: *const Ast, vir: *const Vir, src: Inst.Ref) ?Span {
    const i = src.toIndex() orelse return null;
    const tag = vir.instructions.items(.tag)[@backingInt(i)];
    if (tag == .contrib or tag == .contrib_indirect) {
        const at_payload = vir.instructions.items(.data)[@backingInt(i)].pl_node.payload_index;
        const lhs = if (tag == .contrib) vir.extraData(Inst.Bin, at_payload).lhs else vir.extraData(Inst.Triple, at_payload).a;
        return .{ .token = instToken(tree, vir, lhs) orelse return null, .point = true };
    }
    return .{ .token = instToken(tree, vir, src) orelse return null };
}

/// Whether `r` is an instruction with a token of its own (a literal has
/// none: `inst` locates it nowhere).
pub fn hasToken(vir: *const Vir, r: Inst.Ref) bool {
    const i = r.toIndex() orelse return false;
    return switch (Inst.dataKind(vir.instructions.items(.tag)[@backingInt(i)])) {
        .int, .float, .str => false,
        else => true, // else: a node or a name
    };
}

/// Where part `p` of instance `src` was written, as the old elaborators
/// located it: the first token of its k-th connection or parameter value
/// (a named one's `.`; `value` its expression), a defparam's target name
/// or value,
/// an attribute spec's name; the instruction itself for `.whole`, or when
/// the part cannot be found.
pub fn part(tree: *const Ast, vir: *const Vir, src: Inst.Ref, p: Zcu.Part) ?Span {
    const k: u32, const list_open: ?Token = switch (p) {
        .whole => return inst(tree, vir, src),
        .target => return .{ .token = target(tree, vir, src) orelse return inst(tree, vir, src) },
        .scaled => return .{ .token = scaled(tree, vir, src) orelse return inst(tree, vir, src) },
        .scaled_point => return .{ .token = scaled(tree, vir, src) orelse return inst(tree, vir, src), .point = true },
        .rule => |k| return .{ .token = rule(tree, vir, src, k) orelse return inst(tree, vir, src), .point = true },
        .rhs => {
            const eq = instToken(tree, vir, src) orelse return null;
            return if (tree.tokenTag(eq) == .equal) .{ .token = eq + 1 } else inst(tree, vir, src);
        },
        .attr => |k| return .{ .token = attr(tree, vir, src, k) orelse return inst(tree, vir, src) },
        .conn => |k| .{ k, connOpen(tree, vir, src) },
        .param, .value => |k| .{ k, paramOpen(tree, vir, src) },
        .arg => |k| .{ k, argOpen(tree, vir, src) },
        .event => {
            const t = instToken(tree, vir, src) orelse return null;
            return if (tree.tokenTag(t) == .at_sign and tree.tokenTag(t + 1) == .l_paren) .{ .token = t + 2 } else inst(tree, vir, src);
        },
        .item => |k| return .{ .token = item(tree, vir, src, k) orelse return inst(tree, vir, src) },
        .first => {
            const i = src.toIndex() orelse return null;
            const data = vir.instructions.items(.data)[@backingInt(i)];
            return switch (Inst.dataKind(vir.instructions.items(.tag)[@backingInt(i)])) {
                .pl_node => .{ .token = tree.firstToken(data.pl_node.src_node) },
                .un_node => .{ .token = tree.firstToken(data.un_node.src_node) },
                else => inst(tree, vir, src),
            };
        },
        .bound => |k| return .{ .token = bound(tree, vir, src, k) orelse return inst(tree, vir, src) },
        .interp => return .{ .token = named(tree, instToken(tree, vir, src) orelse return null, "vera_interp") orelse return inst(tree, vir, src) },
        // The token before argument k: the `,` that opened it.
        .before_arg => |k| {
            const t = itemStart(tree, argOpen(tree, vir, src) orelse return inst(tree, vir, src), k) orelse return inst(tree, vir, src);
            return .{ .token = t - 1 };
        },
    };
    var t = itemStart(tree, list_open orelse return inst(tree, vir, src), k) orelse return inst(tree, vir, src);
    if (p == .value and tree.tokenTag(t) == .period) t += 3;
    return .{ .token = t };
}

/// Where a source position is: the name the file was given and its text
/// (newlines as written), and the byte offset into it.
pub const Place = struct { name: []const u8, text: []const u8, offset: u32 };

/// Fills each `Device.displays` row's `file` and `line` (§9.4's
/// `say_sites`, §9.7.3's `status_sites`) from where its call was written:
/// `where.place(file, src)` answers a `Analysis.Src` with its `Place` or
/// null, each pipeline through its own preprocessor's map (the driver's,
/// diff-codegen's `sides.zig`). A row whose call has no place keeps "" and 0.
pub fn placeDisplays(gpa: std.mem.Allocator, ip: *InternPool, device: *Air.Device, srcs: []const Sema.Analysis.Src, where: anytype) std.mem.Allocator.Error!void {
    for (device.displays.items(.call), device.displays.items(.file), device.displays.items(.line)) |call, *file, *line| {
        assert(@backingInt(call) < srcs.len);
        const at = srcs[@backingInt(call)];
        if (at.src == .none) continue;
        const p = where.place(at.file, at.src) orelse continue;
        assert(p.offset <= p.text.len);
        file.* = try ip.getString(gpa, p.name);
        line.* = @intCast(std.mem.count(u8, p.text[0..p.offset], "\n") + 1);
    }
}

// ---- private ----

/// The token instruction `ref` names: its main token, or for a call (whose
/// main token is its `(`) the callee's name; null for a literal.
fn instToken(tree: *const Ast, vir: *const Vir, ref: Inst.Ref) ?Token {
    const i = ref.toIndex() orelse return null;
    const data = vir.instructions.items(.data)[@backingInt(i)];
    const tok: Token = switch (Inst.dataKind(vir.instructions.items(.tag)[@backingInt(i)])) {
        .pl_node => tree.nodeMainToken(data.pl_node.src_node),
        .un_node => tree.nodeMainToken(data.un_node.src_node),
        .decl_tok => data.decl_tok.src_tok,
        .str_tok => data.str_tok.src_tok,
        .int, .float, .str => return null,
    };
    return if (tok > 0 and tree.tokenTag(tok) == .l_paren) tok - 1 else tok;
}

/// A defparam's target name (the lhs before its `=`), from its first
/// token; null when `src` is not one.
fn target(tree: *const Ast, vir: *const Vir, src: Inst.Ref) ?Token {
    const eq = instToken(tree, vir, src) orelse return null;
    if (tree.tokenTag(eq) != .equal) return null;
    var t = eq;
    var depth: u32 = 0;
    // Bounded by `eq`: each turn moves one token back.
    while (t > 0) : (t -= 1) switch (tree.tokenTag(t - 1)) {
        .r_bracket => depth += 1,
        .l_bracket => depth -|= 1,
        .comma, .keyword_defparam => if (depth == 0) break,
        else => {}, // else: no other token has what `target` looks for
    };
    return t;
}

/// The name of the k-th attribute spec in the `(* ... *)` instances just
/// before the declaration or instance `src` (no `;` between); null when
/// there is none.
fn attr(tree: *const Ast, vir: *const Vir, src: Inst.Ref, k: u32) ?Token {
    var t = instToken(tree, vir, src) orelse return null;
    // Bounded by `t`: back to the last `*)` before the item.
    while (t > 0 and tree.tokenTag(t) != .asterisk_r_paren) : (t -= 1) {
        if (tree.tokenTag(t) == .semicolon) return null;
    }
    if (t == 0) return null;
    // Back over the run of instances, to the first `(*`.
    var first = t;
    // Bounded by `t`: each turn moves one token back.
    while (first > 0) : (first -= 1) {
        if (tree.tokenTag(first) == .l_paren_asterisk and (first == 0 or tree.tokenTag(first - 1) != .asterisk_r_paren)) break;
    }
    var n: u32 = 0;
    var depth: u32 = 0;
    var i = first;
    // Bounded by `t`: each turn moves one token on.
    while (i < t) : (i += 1) switch (tree.tokenTag(i)) {
        .l_paren_asterisk => if (n == k) return i + 1,
        .asterisk_r_paren => n += 1,
        .l_paren, .l_bracket, .l_brace => depth += 1,
        .r_paren, .r_bracket, .r_brace => depth -|= 1,
        .comma => if (depth == 0) {
            n += 1;
            if (n == k) return i + 1;
        },
        else => {}, // else: no other token has what `attr` looks for
    };
    return null;
}

/// The first token of configuration `src`'s k-th rule: the statement after
/// its `config name;` and its `design` statement; null past `endconfig`.
fn rule(tree: *const Ast, vir: *const Vir, src: Inst.Ref, k: u32) ?Token {
    var t = instToken(tree, vir, src) orelse return null;
    var semis: u32 = 0;
    // Bounded by the token count: each turn moves one token on.
    while (tree.tokenTag(t) != .eof and tree.tokenTag(t) != .keyword_endconfig) : (t += 1) {
        if (tree.tokenTag(t) != .semicolon) continue;
        semis += 1;
        if (semis == k + 2) return t + 1;
    }
    return null;
}

/// The first number literal with a §2.6.2 scale factor (`2u`) in instance
/// `src`'s `#(...)`, or null.
fn scaled(tree: *const Ast, vir: *const Vir, src: Inst.Ref) ?Token {
    const open = paramOpen(tree, vir, src) orelse return null;
    var t = open + 1;
    var depth: u32 = 0;
    // Bounded by the token count: each turn moves one token on.
    while (tree.tokenTag(t) != .eof) : (t += 1) switch (tree.tokenTag(t)) {
        .l_paren => depth += 1,
        .r_paren => if (depth == 0) return null else {
            depth -= 1;
        },
        .number_literal => {
            const text = tree.tokenSlice(t);
            if (std.mem.findScalar(u8, "TGMKkmunpfa", text[text.len - 1]) != null and std.mem.findScalar(u8, text, '\'') == null) return t;
        },
        else => {}, // else: no other token has what `scaled` looks for
    };
    return null;
}

/// The `instance` node of Vir instance `src`, or null.
fn instanceNode(tree: *const Ast, vir: *const Vir, src: Inst.Ref) ?Ast.Node.Index {
    const i = src.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .instance) return null;
    const n = vir.instructions.items(.data)[@backingInt(i)].pl_node.src_node;
    return if (tree.nodeTag(n) == .instance) n else null;
}

/// The `(` of instance `src`'s connection list: past its name and range.
fn connOpen(tree: *const Ast, vir: *const Vir, src: Inst.Ref) ?Token {
    const n = instanceNode(tree, vir, src) orelse return null;
    var t = tree.nodeMainToken(n) + 1;
    var depth: u32 = 0;
    // Bounded by the token count: each turn moves one token on.
    while (tree.tokenTag(t) != .eof) : (t += 1) switch (tree.tokenTag(t)) {
        .l_bracket => depth += 1,
        .r_bracket => depth -|= 1,
        .l_paren => if (depth == 0) return t,
        else => {}, // else: no other token has what `connOpen` looks for
    };
    return null;
}

/// The `(` after `#` of the instantiation that lists instance `src`, or
/// of connect statement `src` (§7.7.3).
fn paramOpen(tree: *const Ast, vir: *const Vir, src: Inst.Ref) ?Token {
    const n = instanceNode(tree, vir, src) orelse {
        const i = src.toIndex() orelse return null;
        if (vir.instructions.items(.tag)[@backingInt(i)] != .connect_insert) return null;
        var t = instToken(tree, vir, src) orelse return null;
        // Bounded by the token count: each turn moves one token on.
        while (tree.tokenTag(t) != .semicolon and tree.tokenTag(t) != .eof) : (t += 1) {
            if (tree.tokenTag(t) == .hash and tree.tokenTag(t + 1) == .l_paren) return t + 1;
        }
        return null;
    };
    const tags = tree.nodes.items(.tag);
    // Bounded by the node count; a refusal's location only.
    for (tags, 0..) |tag, j| if (tag == .module_instantiation) {
        const m: Ast.Node.Index = @fromBackingInt(@intCast(j));
        const x = tree.extraData(tree.nodeData(m).extra, Ast.Node.Instantiation);
        for (tree.extraDataSlice(.{ .start = x.items_start, .end = x.items_end }, Ast.Node.Index)) |it| if (it == n) {
            const hash = tree.nodeMainToken(m) + 1;
            return if (tree.tokenTag(hash) == .hash and tree.tokenTag(hash + 1) == .l_paren) hash + 1 else null;
        };
    };
    return null;
}

/// The `(` of call `src`'s argument list, or null.
fn argOpen(tree: *const Ast, vir: *const Vir, src: Inst.Ref) ?Token {
    const i = src.toIndex() orelse return null;
    if (Inst.dataKind(vir.instructions.items(.tag)[@backingInt(i)]) != .pl_node) return null;
    const t = tree.nodeMainToken(vir.instructions.items(.data)[@backingInt(i)].pl_node.src_node);
    if (tree.tokenTag(t) == .l_paren) return t;
    if (tree.tokenTag(t + 1) == .l_paren and tree.tokenTag(t) != .at_sign) return t + 1;
    // An `@( fn(...) )` statement: the event function's own `(`.
    if (tree.tokenTag(t) == .at_sign and tree.tokenTag(t + 1) == .l_paren and tree.tokenTag(t + 3) == .l_paren) return t + 3;
    return null;
}

/// The identifier `word` nearest token `at` in its statement: back to the
/// `;` before it, then on to the `;` after it; null for none.
fn named(tree: *const Ast, at: Token, word: []const u8) ?Token {
    var t = at;
    // Bounded by `at`: each turn moves one token back.
    while (t > 0 and tree.tokenTag(t) != .semicolon) : (t -= 1) {
        if (tree.tokenTag(t) == .identifier and std.mem.eql(u8, tree.tokenSlice(t), word)) return t;
    }
    t = at;
    // Bounded by the token count: each turn moves one token on.
    while (tree.tokenTag(t) != .eof and tree.tokenTag(t) != .semicolon) : (t += 1) {
        if (tree.tokenTag(t) == .identifier and std.mem.eql(u8, tree.tokenSlice(t), word)) return t;
    }
    return null;
}

/// The first token of bound `k` (0 or 1) of part-select `src`: after its
/// `[`, or after the `:` (of `+:`, `-:` too) at the bracket's own depth.
fn bound(tree: *const Ast, vir: *const Vir, src: Inst.Ref, k: u32) ?Token {
    assert(k < 2);
    var t = instToken(tree, vir, src) orelse return null;
    // Bounded by the token count: each turn moves one token on.
    while (tree.tokenTag(t) != .l_bracket) : (t += 1) if (tree.tokenTag(t) == .eof) return null;
    if (k == 0) return t + 1;
    var depth: u32 = 0;
    t += 1;
    while (tree.tokenTag(t) != .eof) : (t += 1) switch (tree.tokenTag(t)) {
        .l_paren, .l_bracket, .l_brace => depth += 1,
        .r_paren, .r_bracket, .r_brace => if (depth == 0) return null else {
            depth -= 1;
        },
        .colon => if (depth == 0) return t + 1,
        else => {}, // else: an operand's token
    };
    return null;
}

/// The first token of item `k` of the comma list that `open` opens, past
/// its attribute instances; null past the list's end.
fn itemStart(tree: *const Ast, open: Token, k: u32) ?Token {
    assert(tree.tokenTag(open) == .l_paren);
    var t = open + 1;
    var n: u32 = 0;
    var depth: u32 = 0;
    // Bounded by the token count: each turn moves one token on.
    while (tree.tokenTag(t) != .eof) : (t += 1) {
        if (n == k and depth == 0) {
            // Bounded by the token count, past `(* ... *)` runs.
            while (tree.tokenTag(t) == .l_paren_asterisk) {
                while (tree.tokenTag(t) != .asterisk_r_paren and tree.tokenTag(t) != .eof) t += 1;
                if (tree.tokenTag(t) == .eof) return null;
                t += 1;
            }
            return t;
        }
        switch (tree.tokenTag(t)) {
            .l_paren, .l_bracket, .l_brace, .l_paren_asterisk => depth += 1,
            .r_paren, .r_bracket, .r_brace, .asterisk_r_paren => if (depth == 0) return null else {
                depth -= 1;
            },
            .comma => n += @intFromBool(depth == 0),
            else => {}, // else: no other token has what `itemStart` looks for
        }
    }
    return null;
}

/// The name of statement `k` of the nature or discipline body whose keyword
/// is `src`'s token: the token after the `k + 1`-th `;` (the header's is the
/// first), past `potential.`/`flow.` (`flow.abstol = ...` is `abstol`);
/// null past the body's end.
fn item(tree: *const Ast, vir: *const Vir, src: Inst.Ref, k: u32) ?Token {
    var t = instToken(tree, vir, src) orelse return null;
    var semis: u32 = 0;
    // Bounded by the token count: each turn moves one token on.
    while (true) : (t += 1) switch (tree.tokenTag(t)) {
        .eof, .keyword_endnature, .keyword_enddiscipline => return null,
        .semicolon => {
            semis += 1;
            if (semis != k + 1) continue;
            const at = t + 1;
            const dotted = (tree.tokenTag(at) == .keyword_potential or tree.tokenTag(at) == .keyword_flow) and tree.tokenTag(at + 1) == .period;
            return if (dotted) at + 2 else at;
        },
        else => {}, // else: no other token has what `item` looks for
    };
}

/// The token text `part` gives for the first instruction of `tag` in `src`.
fn partText(src: [:0]const u8, tag: Inst.Tag, p: Zcu.Part) ![]const u8 {
    const gpa = std.testing.allocator;
    var tree = try Ast.parse(gpa, src, .{});
    defer tree.deinit(gpa);
    var vir = try vams.AstGen.generate(gpa, &tree, .{});
    defer vir.deinit(gpa);
    for (vir.instructions.items(.tag), 0..) |t, i| {
        if (t != tag) continue;
        const idx: Inst.Index = @fromBackingInt(@as(u32, @intCast(i)));
        const span = part(&tree, &vir, idx.toRef(), p) orelse return error.TestNoSpan;
        // The token's text outlives `tree`: the source is the caller's.
        return src[tree.tokenStart(span.token)..][0..tree.tokenSlice(span.token).len];
    }
    return error.TestNoInstruction;
}

test "Part.arg, .event, .item and .first point at the old side's token" {
    // Oracle: the old `src/analog` reports' `mainTok(arg)` and the
    // attribute's or target's first token, by hand on each text.
    const m = "module m(p, n); inout p, n; electrical p, n; real x; ";
    try std.testing.expectEqualStrings("-", try partText(m ++ "analog I(p, n) <+ absdelay(V(p, n), -2n); endmodule", .call_sys, .{ .arg = 1 }));
    try std.testing.expectEqualStrings("0.0", try partText(m ++ "analog I(p, n) <+ absdelay(V(p, n), 0.0); endmodule", .call_sys, .{ .arg = 1 }));
    try std.testing.expectEqualStrings("cross", try partText(m ++ "analog @(cross(V(p), 0.5)) x = 1; endmodule", .event_wait, .event));
    try std.testing.expectEqualStrings("0.5", try partText(m ++ "analog @(cross(V(p), 0.5)) x = 1; endmodule", .event_wait, .{ .arg = 1 }));
    try std.testing.expectEqualStrings("abstol", try partText("nature n; units = \"V\"; access = Vn; abstol = 1u; endnature", .nature, .{ .item = 2 }));
    try std.testing.expectEqualStrings("top", try partText(m ++ "analog top.x = 1; endmodule", .field, .first));
}
