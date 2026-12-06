//! An expression of a syntax tree -> its vpiDecompile text: operators with
//! only the parentheses precedence needs, one space around a binary
//! operator, a literal spelled from its value as the old VPI library spelled
//! it (`old-final:src/vpi/decompile.zig`), a call as `name(a, b)`.
//! Cites: IEEE 1364-2005 §5.1.2 (precedence), §26.6.19 g), §26.6.26 b).
//!
//! Contents:
//! - `pub fn expr(w: *std.Io.Writer, tree: *const Ast, node: Ast.Node.Index) std.Io.Writer.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Writer = std.Io.Writer;
const Ast = @import("Ast.zig");
const Parse = @import("Parse.zig");
const number_literal = @import("number_literal.zig");
const full = Ast.full;
const Node = Ast.Node;

/// IEEE 1364-2005 §5.1.2 Table 5-4, highest first; every binary operator
/// associates left to right, the conditional right to left.
const unary_prec: u8 = 12;

/// Writes expression `node` of `tree` as old `decompile` spells it: operators
/// with their precedence-minimal parentheses, one space around a binary
/// operator, literals from their value (`4'hF` is `4'hf`), a call as
/// `name(a, b)`. Recursion is bounded by `Parse.max_depth`, as the parser's.
pub fn expr(w: *Writer, tree: *const Ast, node: Node.Index) Writer.Error!void {
    try sub(w, tree, node, 0, false, 0);
}

// ---- private ----

/// `node` as an operand of an operator of precedence `parent`,
/// parenthesized when it binds looser (or as loose, on the right of a
/// left-associative one); `parent` 0 never parenthesizes.
fn sub(w: *Writer, tree: *const Ast, node: Node.Index, parent: u8, right: bool, depth: u32) Writer.Error!void {
    assert(depth <= 2 * Parse.max_depth);
    const tag = tree.nodeTag(node);
    const data = tree.nodeData(node);
    // `( e )` is `e`: the parentheses are re-derived from precedence.
    if (tag == .grouped) return sub(w, tree, data.node_and_token[0], parent, right, depth + 1);
    const p = precOf(tree, node);
    const paren = p < parent or (right and p == parent);
    if (paren) try w.writeByte('(');
    const d = depth + 1;
    switch (tag) {
        .identifier => try w.writeAll(name(tree, tree.nodeMainToken(node))),
        .number_literal => try number(w, tree.tokenSlice(tree.nodeMainToken(node))),
        .string_literal => try string(w, tree.tokenSlice(tree.nodeMainToken(node))),
        .unary => {
            // Old's `-inf` is one literal (`neg_inf`), not a negation.
            if (std.mem.eql(u8, tree.tokenSlice(tree.nodeMainToken(node)), "-") and tree.nodeTag(data.node) == .identifier and std.mem.eql(u8, name(tree, tree.nodeMainToken(data.node)), "inf")) {
                try w.writeAll("-inf");
                if (paren) try w.writeByte(')');
                return;
            }
            try w.writeAll(operator(tree.tokenSlice(tree.nodeMainToken(node))));
            try w.writeByte(' ');
            try sub(w, tree, data.node, unary_prec, false, d);
        },
        .binary => {
            const bp = p;
            try sub(w, tree, data.node_and_node[0], bp, false, d);
            try w.print(" {s} ", .{operator(tree.tokenSlice(tree.nodeMainToken(node)))});
            try sub(w, tree, data.node_and_node[1], bp, true, d);
        },
        .ternary => {
            const t = tree.extraData(data.node_and_extra[1], Node.Ternary);
            try sub(w, tree, data.node_and_extra[0], 0, true, d);
            try w.writeAll(" ? ");
            try sub(w, tree, t.then, 0, false, d);
            try w.writeAll(" : ");
            try sub(w, tree, t.@"else", 0, false, d);
        },
        .mintypmax => {
            const m = tree.extraData(data.node_and_extra[1], Node.MinTypMax);
            try sub(w, tree, data.node_and_extra[0], 0, false, d);
            try w.writeByte(':');
            try sub(w, tree, m.typ, 0, false, d);
            try w.writeByte(':');
            try sub(w, tree, m.max, 0, false, d);
        },
        .field_access => {
            try sub(w, tree, data.node_and_token[0], unary_prec + 1, false, d);
            try w.print(".{s}", .{name(tree, data.node_and_token[1])});
        },
        .index => {
            try sub(w, tree, data.node_and_node[0], unary_prec + 1, false, d);
            try w.writeByte('[');
            try sub(w, tree, data.node_and_node[1], 0, false, d);
            try w.writeByte(']');
        },
        .range_select, .indexed_select_up, .indexed_select_down => {
            const pair = tree.extraData(data.node_and_extra[1], Node.Pair);
            try sub(w, tree, data.node_and_extra[0], unary_prec + 1, false, d);
            try w.writeByte('[');
            try sub(w, tree, pair.a, 0, false, d);
            try w.writeAll(switch (tag) {
                .range_select => ":",
                .indexed_select_up => " +: ",
                else => " -: ", // else: the arm names three tags
            });
            try sub(w, tree, pair.b, 0, false, d);
            try w.writeByte(']');
        },
        .call => {
            try sub(w, tree, data.node_and_extra[0], unary_prec + 1, false, d);
            const slots = tree.extraDataSlice(tree.extraData(data.node_and_extra[1], Node.SubRange), Node.OptionalIndex);
            // A system call with no argument is its name alone (old's
            // `sys_call`); a user function keeps its `()`.
            const callee = data.node_and_extra[0];
            const system = tree.nodeTag(callee) == .identifier and tree.tokenSlice(tree.nodeMainToken(callee))[0] == '$';
            if (slots.len != 0 or !system) try list(w, tree, "(", slots, ")", d);
        },
        .port_branch => {
            try w.writeByte('<');
            try sub(w, tree, data.node, 0, false, d);
            try w.writeByte('>');
        },
        .concat => try list(w, tree, "{", @ptrCast(full.list(tree, node)), "}", d),
        .assign_pattern => try list(w, tree, "'{", tree.extraDataSlice(data.extra_range, Node.OptionalIndex), "}", d),
        .multi_concat, .pattern_repl => {
            try w.writeAll(if (tag == .multi_concat) "{" else "'{");
            try sub(w, tree, data.node_and_node[0], 0, false, d);
            // Old's `{n{{a, b}}}` collapse: a concatenation holding one
            // concatenation is that one.
            var inner = data.node_and_node[1];
            const items = full.list(tree, inner);
            if (items.len == 1 and tree.nodeTag(items[0]) == .concat) inner = items[0];
            try sub(w, tree, inner, 0, false, d);
            try w.writeByte('}');
        },
        .event_or => {
            try sub(w, tree, data.node_and_node[0], 0, false, d);
            try w.writeAll(" or ");
            try sub(w, tree, data.node_and_node[1], 0, false, d);
        },
        .edge_event => {
            try w.print("{s} ", .{tree.tokenSlice(tree.nodeMainToken(node))});
            try sub(w, tree, data.node, 0, false, d);
        },
        .step_event => try stepEvent(w, tree, node),
        // §6.4.3 a paramset statement's `.module_output_variable`.
        .paramset_output => try w.print(".{s}", .{std.mem.trimEnd(u8, tree.tokenSlice(data.token), " \t\r\n")}),
        else => unreachable, // else: every other tag is a declaration, item or statement, never an operand
    }
    if (paren) try w.writeByte(')');
}

/// `open`, the slots separated by `, ` (an empty slot writes nothing), `close`.
fn list(w: *Writer, tree: *const Ast, open: []const u8, slots: []const Node.OptionalIndex, close: []const u8, depth: u32) Writer.Error!void {
    try w.writeAll(open);
    for (slots, 0..) |s, k| {
        if (k != 0) try w.writeAll(", ");
        if (s.unwrap()) |n| try sub(w, tree, n, 0, false, depth);
    }
    try w.writeAll(close);
}

/// The precedence `node` binds at as an operand: its operator's, or above
/// every operator for a primary.
fn precOf(tree: *const Ast, node: Node.Index) u8 {
    return switch (tree.nodeTag(node)) {
        .unary => unary_prec,
        .binary => binaryPrec(tree.tokenSlice(tree.nodeMainToken(node))),
        .ternary, .mintypmax => 0,
        .grouped => precOf(tree, tree.nodeData(node).node_and_token[0]),
        else => unary_prec + 1, // else: a primary (literal, name, call, select, concatenation, event)
    };
}

/// Table 5-4's binary ranks, by the operator's spelling.
fn binaryPrec(op: []const u8) u8 {
    const ranks = std.StaticStringMap(u8).initComptime(.{
        .{ "**", 11 }, .{ "*", 10 }, .{ "/", 10 },  .{ "%", 10 },  .{ "+", 9 },   .{ "-", 9 },
        .{ "<<", 8 },  .{ ">>", 8 }, .{ "<<<", 8 }, .{ ">>>", 8 }, .{ "<", 7 },   .{ "<=", 7 },
        .{ ">", 7 },   .{ ">=", 7 }, .{ "==", 6 },  .{ "!=", 6 },  .{ "===", 6 }, .{ "!==", 6 },
        .{ "&", 5 },   .{ "^", 4 },  .{ "~^", 4 },  .{ "^~", 4 },  .{ "|", 3 },   .{ "&&", 2 },
        .{ "||", 1 },
    });
    const p = ranks.get(op) orelse unreachable; // the parser makes a binary node of these operators only
    assert(p < unary_prec);
    return p;
}

/// A §2.6.1 integer or §2.6.2 real, spelled from its value as old's
/// `writeLeaf`: an unsized decimal plainly, a based one in its own base, one
/// with x/z digits or wider than 64 bits in binary, digit by digit.
fn number(w: *Writer, text: []const u8) Writer.Error!void {
    switch (number_literal.parseNumberLiteral(text)) {
        .real => {
            // A literal may hold any number of digits (§2.6.2 bounds none).
            var buf: [4096]u8 = undefined;
            const v = number_literal.parseReal(&buf, text) catch return w.writeAll(text);
            var out: [400]u8 = undefined;
            const t = std.fmt.bufPrint(&out, "{d}", .{v}) catch unreachable; // 400 bytes hold any f64
            try w.writeAll(t);
            // A real stays a real: `2.0`, not the integer `2`.
            if (std.mem.findAny(u8, t, ".eEni") == null) try w.writeAll(".0");
        },
        .failure => try w.writeAll(text),
        .int => |int| {
            const plain = std.mem.findAny(u8, int.digits, "xXzZ?") == null;
            // Old's parser keeps a sized literal's value modulo 2^64 (then its
            // width): `8'd18446744073709551617` is `8'd1`.
            // Past 64 bits old kept a `logic_literal`, spelled in binary.
            if (plain and int.size <= 64) if (number_literal.intValue(int) orelse if (int.size != 0 and int.size <= 64) wrapping(int) else null) |v| {
                if (int.size == 0 and int.radix == 10) return w.print("{d}", .{v});
                const bits = if (int.size == 0 or int.size >= 64) v else v & ((@as(u64, 1) << @intCast(int.size)) - 1);
                if (int.size != 0) try w.print("{d}", .{int.size});
                try w.writeAll(if (int.signed) "'s" else "'");
                return switch (int.radix) {
                    2 => w.print("b{b}", .{bits}),
                    8 => w.print("o{o}", .{bits}),
                    16 => w.print("h{x}", .{bits}),
                    else => w.print("d{d}", .{bits}),
                };
            };
            try logic(w, int);
        },
    }
}

/// An integer with x/z digits (or past 64 bits) as old's `logic_literal`:
/// `<width>'b` and one of `01zx` per bit, the width 32 when unsized, the
/// digits extended by §3.5.1 (an x or z leading digit extends with itself).
fn logic(w: *Writer, int: number_literal.Int) Writer.Error!void {
    const per: u32 = switch (int.radix) {
        2 => 1,
        8 => 3,
        16 => 4,
        else => 0, // decimal: a single x or z digit is every bit
    };
    var bits: [4096]u8 = undefined;
    var n: usize = 0;
    for (int.digits) |c| {
        if (c == '_' or c == ' ' or c == '\t') continue;
        const lower = std.ascii.toLower(c);
        const k = if (per == 0) 1 else per;
        if (n + k > bits.len) return w.writeAll("?");
        if (per == 0 and lower != 'x' and lower != 'z' and lower != '?') return decimal(w, int);
        if (lower == 'x' or lower == 'z' or lower == '?') {
            @memset(bits[n..][0..k], if (lower == 'x') 'x' else 'z');
        } else {
            const v = std.fmt.charToDigit(lower, int.radix) catch 0;
            for (0..k) |b| bits[n + b] = if (per == 0) '0' else "01"[(v >> @intCast(k - 1 - b)) & 1];
        }
        n += k;
    }
    // Old's unsized four-state literal is 64 bits, or its digits' when more.
    const width: usize = if (int.size == 0) @max(64, n) else int.size;
    try w.print("{d}{s}b", .{ width, if (int.signed) "'s" else "'" });
    const fill: u8 = if (n != 0 and (bits[0] == 'x' or bits[0] == 'z')) bits[0] else '0';
    if (width > n) {
        try w.splatByteAll(fill, width - n);
        try w.writeAll(bits[0..n]);
    } else try w.writeAll(bits[n - width .. n]);
}

/// A decimal literal past 64 bits as old's `logic_literal`: its value's
/// bits, from the digits by multiply-and-add over 4096 bits.
fn decimal(w: *Writer, int: number_literal.Int) Writer.Error!void {
    var words: [64]u64 = @splat(0);
    for (int.digits) |c| {
        if (c == '_') continue;
        var carry: u128 = std.fmt.charToDigit(c, 10) catch 0;
        for (&words) |*x| {
            const p = @as(u128, x.*) * 10 + carry;
            x.* = @truncate(p);
            carry = p >> 64;
        }
    }
    var top: usize = 64 * words.len;
    while (top > 1 and (words[(top - 1) / 64] >> @intCast((top - 1) % 64)) & 1 == 0) top -= 1;
    const width: usize = if (int.size == 0) @max(64, top) else int.size;
    try w.print("{d}{s}b", .{ width, if (int.signed) "'s" else "'" });
    var k = width;
    while (k > 0) {
        k -= 1;
        const bit = if (k < 64 * words.len) (words[k / 64] >> @intCast(k % 64)) & 1 else 0;
        try w.writeByte("01"[@intCast(bit)]);
    }
}

/// A §2.7 string as old wrote it: its bytes, `\\`, `\"`, `\n`, `\t` escaped
/// and the rest of the unprintables in octal.
fn string(w: *Writer, text: []const u8) Writer.Error!void {
    var buf: [4096]u8 = undefined;
    var fba: std.heap.FixedBufferAllocator = .init(&buf);
    const bytes = number_literal.stringContents(fba.allocator(), text) catch return w.writeAll(text);
    try w.writeByte('"');
    for (bytes) |c| switch (c) {
        '\\' => try w.writeAll("\\\\"),
        '"' => try w.writeAll("\\\""),
        '\n' => try w.writeAll("\\n"),
        '\t' => try w.writeAll("\\t"),
        0x20...0x21, 0x23...0x5b, 0x5d...0x7e => try w.writeByte(c),
        else => try w.print("\\{o:0>3}", .{c}),
    };
    try w.writeByte('"');
}

/// An identifier token's name as old interned it: an escaped one without
/// its `\\` (§3.7.1: the escape is not part of the name) unless the name
/// begins with `$` or `\\`, its `.` a space (old's parser's spelling, which
/// its decompile printed), no trailing space. Escaped names are short; one
/// past `name_buf` is returned as written.
fn name(tree: *const Ast, tok: Ast.TokenIndex) []const u8 {
    const text = std.mem.trimEnd(u8, tree.tokenSlice(tok), " \t\r\n");
    if (text.len < 2 or text[0] != '\\') return text;
    const body = if (text[1] == '$' or text[1] == '\\') text else text[1..];
    if (std.mem.findScalar(u8, body, '.') == null or body.len > name_buf.len) return body;
    // ponytail: one static buffer; `sub` writes the name before the next call.
    @memcpy(name_buf[0..body.len], body);
    std.mem.replaceScalar(u8, name_buf[0..body.len], '.', ' ');
    return name_buf[0..body.len];
}

var name_buf: [1024]u8 = undefined;

/// An operator as old spells it: §5.1.10's xnor is `~^` however written.
fn operator(text: []const u8) []const u8 {
    return if (std.mem.eql(u8, text, "^~")) "~^" else text;
}

/// A plain integer literal's digits read modulo 2^64, as old's parser read
/// one past 64 bits; null for a digit the radix lacks.
fn wrapping(int: number_literal.Int) ?u64 {
    var v: u64 = 0;
    for (int.digits) |c| {
        if (c == '_') continue;
        const d = std.fmt.charToDigit(c, int.radix) catch return null;
        v = v *% int.radix +% d;
    }
    return v;
}

/// `initial_step|final_step [( "a", ... )]`.
fn stepEvent(w: *Writer, tree: *const Ast, node: Node.Index) Writer.Error!void {
    const kw = tree.nodeMainToken(node);
    try w.writeAll(tree.tokenSlice(kw));
    if (tree.tokenTag(kw + 1) != .l_paren) return;
    try w.writeByte('(');
    var i = kw + 2;
    var k: usize = 0;
    while (tree.tokenTag(i) == .string_literal) : (i += 2) {
        if (k != 0) try w.writeAll(", ");
        try w.writeAll(tree.tokenSlice(i));
        k += 1;
        if (tree.tokenTag(i + 1) != .comma) break;
    }
    try w.writeByte(')');
}

/// The right-hand side of the `n`th `assign` in `src`'s first module, rendered.
fn rhsText(buf: []u8, src: [:0]const u8, n: usize) ![]const u8 {
    var tree = try Ast.parse(std.testing.allocator, src, .{});
    defer tree.deinit(std.testing.allocator);
    var seen: usize = 0;
    for (0..tree.nodes.len) |i| {
        const node: Node.Index = @fromBackingInt(@as(u32, @intCast(i)));
        if (tree.nodeTag(node) != .net_assign) continue;
        if (seen == n) {
            var w: Writer = .fixed(buf);
            try expr(&w, &tree, tree.nodeData(node).node_and_node[1]);
            return w.buffered();
        }
        seen += 1;
    }
    return error.TestUnexpectedResult;
}

test "§26.6.26 b): parentheses only where precedence needs them, literals from their value" {
    // Oracle: old decompile.zig's two tests, their expected texts.
    const src =
        \\module t;
        \\  assign x = (a + b) * c - (d - a) - b ? {2{a[1:0], 1'b1}} : ~(a & 4'hF) + -2.5;
        \\  assign w1 = a - (b - c);
        \\  assign w2 = a - b - c;
        \\  assign w3 = a ** (b ** c);
        \\  assign w4 = (a ? b : c) ? 8'sd5 : 4'hF;
        \\  assign w5 = a ? b : c ? 4'b1x0z : 42;
        \\endmodule
        \\
    ;
    var buf: [256]u8 = undefined;
    for ([_][]const u8{
        "(a + b) * c - (d - a) - b ? {2{a[1:0], 1'b1}} : ~ (a & 4'hf) + - 2.5",
        "a - (b - c)",
        "a - b - c",
        "a ** (b ** c)",
        "(a ? b : c) ? 8'sd5 : 4'hf",
        "a ? b : c ? 4'b1x0z : 42",
    }, 0..) |want, n| try std.testing.expectEqualStrings(want, try rhsText(&buf, src, n));
}
