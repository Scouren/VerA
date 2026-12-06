//! #134 `field_use` (the old `src/codegen/device/codegen/field_use.zig`):
//! the rendered device and its Air in, one `contract.FieldUse` per
//! `Instance` field, in declaration order, out. A superset by contract
//! (`lib/std/contract/sim_state.zig`'s doc on `FieldUse`): a set bit costs a host
//! a stale replay, a clear one it trusts.
//!
//! - The read bits (`res`, `jac`, `q`, `limit`, `state`) of a field are a
//!   text scan, as the old emitter's: a field the device text names outside
//!   `initState`, `setupInstance`, `stateCtl` and the `Instance`/`State`
//!   declarations is read, all five set; one it does not name, none.
//! - A §5.6.1.2 path latch (`pb__<k>`, `pq__<k>`) is narrowed over Air, as
//!   the old `field_taint.zig` narrowed it: its `path_prev`/`path_acc` value
//!   tainted forward through data and control, `res` when it reaches a
//!   contribution's resistive sum, a switch flag or an effect call, `q` when
//!   it reaches a charge site (or an effect call), `jac` when either.
//! - `w_update`/`w_commit` are which entry point's text assigns the field:
//!   `updateState` (`inst.<f> =`, `inst.<f>[`), `stateCtl`'s `.commit` arm.
//! Cites: VAMS-2023 §5.6.1.2, §5.10.
//!
//! Contents:
//! - `pub fn gen(dg: *DeclGen, out: *std.Io.Writer.Allocating) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const contract = @import("contract");
const DeclGen = @import("DeclGen.zig");
const Liveness = @import("Liveness.zig");
const Inst = Air.Inst;
const Ref = Inst.Ref;
const Error = DeclGen.Error;

/// Appends `field_use` to the device text `out` holds; nothing when the
/// device has no `Instance`.
pub fn gen(dg: *DeclGen, out: *std.Io.Writer.Allocating) Error!void {
    const text = try dg.arena.dupe(u8, out.written());
    const decl = structBody(text, "pub const Instance = struct {\n") orelse return;
    var fields: std.ArrayList([]const u8) = .empty;
    var lines = std.mem.splitScalar(u8, decl, '\n');
    while (lines.next()) |line| if (fieldName(line)) |n| try fields.append(dg.arena, n);
    // The text a read may be in: all but the bookkeeping entry points and
    // the declarations.
    var scan: std.ArrayList(u8) = .empty;
    try scan.appendSlice(dg.arena, text);
    for ([_][]const u8{ "pub fn initState(", "pub fn setupInstance(", "pub fn stateCtl(" }) |head| blank(scan.items, fnBody(scan.items, head));
    blank(scan.items, structBody(scan.items, "pub const Instance = struct {\n"));
    blank(scan.items, structBody(scan.items, "pub const State = struct {\n"));
    const whole = std.mem.find(u8, scan.items, "inst.*") != null;
    const update = fnBody(text, "pub fn updateState(") orelse "";
    const accept = fnBody(text, "pub fn acceptQ(") orelse "";
    const commit = commitArm(text);
    const w = &out.writer;
    try dg.print(w, "\n/// #134 per `Instance` field, in declaration order: the outputs a read\n/// of it can reach, and which entry point writes it (`contract.FieldUse`).\npub const field_use = [_]contract.FieldUse{{", .{});
    for (fields.items) |name| {
        var u: contract.FieldUse = .{};
        const read = whole or mentions(scan.items, name);
        u.res = read;
        u.jac = read;
        u.q = read;
        u.limit = read;
        u.state = read;
        if (read) if (try latchReach(dg, name)) |r| {
            u.res = r.res;
            u.q = r.q;
            u.jac = r.res or r.q;
        };
        u.w_update = writes(update, name) or writes(accept, name);
        u.w_commit = writes(commit, name);
        try dg.print(w, " .{{ .res = {s}, .jac = {s}, .q = {s}, .limit = {s}, .state = {s}, .w_update = {s}, .w_commit = {s} }},", .{ tf(u.res), tf(u.jac), tf(u.q), tf(u.limit), tf(u.state), tf(u.w_update), tf(u.w_commit) });
    }
    try dg.print(w, " }};\n", .{});
}

// ---- private ----

/// The lines between `head` (ending in `\n`) and its closing `};` at
/// column 0, or null. The search starts at `head`'s own `\n`: an empty
/// struct's `};` follows it directly.
fn structBody(text: []const u8, head: []const u8) ?[]const u8 {
    assert(head[head.len - 1] == '\n');
    const at = std.mem.find(u8, text, head) orelse return null;
    const start = at + head.len;
    const end = std.mem.findPos(u8, text, start - 1, "\n};") orelse return null;
    assert(end + 1 >= start);
    return text[start .. end + 1];
}

/// The body of the top-level function whose header starts with `head`, to
/// its closing `}` at column 0, or null.
fn fnBody(text: []const u8, head: []const u8) ?[]const u8 {
    const at = std.mem.find(u8, text, head) orelse return null;
    const end = std.mem.findPos(u8, text, at, "\n}\n") orelse return null;
    return text[at..end];
}

/// `stateCtl`'s `.commit` arm, or "".
fn commitArm(text: []const u8) []const u8 {
    const body = fnBody(text, "pub fn stateCtl(") orelse return "";
    const at = std.mem.find(u8, body, ".commit => {") orelse return "";
    const end = std.mem.findPos(u8, body, at, ".revert => {") orelse body.len;
    return body[at..end];
}

/// Overwrites `part` (a slice of `buf`) with spaces.
fn blank(buf: []u8, part: ?[]const u8) void {
    const p = part orelse return;
    const start = @intFromPtr(p.ptr) - @intFromPtr(buf.ptr);
    @memset(buf[start..][0..p.len], ' ');
}

/// A field declaration line's name (`    name: T = v,`), or null.
fn fieldName(line: []const u8) ?[]const u8 {
    if (!std.mem.startsWith(u8, line, "    ") or line.len < 5 or line[4] == ' ' or line[4] == '/') return null;
    const rest = line[4..];
    if (std.mem.startsWith(u8, rest, "pub ")) return null;
    const colon = std.mem.findScalar(u8, rest, ':') orelse return null;
    return rest[0..colon];
}

/// Whether `text` names field `name`: `inst.<name>` or `"<name>"`.
fn mentions(text: []const u8, name: []const u8) bool {
    var at: usize = 0;
    // Each pass moves past one occurrence.
    while (std.mem.findPos(u8, text, at, name)) |k| : (at = k + name.len) {
        const after = k + name.len;
        const end_ok = after == text.len or !isIdent(text[after]);
        if (!end_ok) continue;
        if (k >= 5 and std.mem.eql(u8, text[k - 5 .. k], "inst.")) return true;
        if (k >= 1 and text[k - 1] == '"' and after < text.len and text[after] == '"') return true;
    }
    return false;
}

/// Whether `text` assigns field `name`: `inst.<name> =` or `inst.<name>[`.
fn writes(text: []const u8, name: []const u8) bool {
    var at: usize = 0;
    // Each pass moves past one occurrence.
    while (std.mem.findPos(u8, text, at, name)) |k| : (at = k + name.len) {
        if (k < 5 or !std.mem.eql(u8, text[k - 5 .. k], "inst.")) continue;
        const rest = text[k + name.len ..];
        if (std.mem.startsWith(u8, rest, " = ") or std.mem.startsWith(u8, rest, "[") or std.mem.startsWith(u8, rest, " += ")) return true;
    }
    return false;
}

fn tf(b: bool) []const u8 {
    return if (b) "true" else "false";
}

fn isIdent(c: u8) bool {
    return std.ascii.isAlphanumeric(c) or c == '_';
}

/// What a path latch's value reaches.
const Reach = struct { res: bool, q: bool };

/// A path latch field's reach over Air (`taint`), or null for any other
/// field (its text bits stand).
fn latchReach(dg: *DeclGen, name: []const u8) Error!?Reach {
    const kind: @import("paths.zig").Kind = if (std.mem.startsWith(u8, name, "pb__")) .prev else if (std.mem.startsWith(u8, name, "pq__")) .acc else return null;
    const slot = std.fmt.parseInt(u32, name[4..], 10) catch return null;
    const site = for (dg.path_sites) |s| {
        if (s.kind == kind and s.slot == slot) break s;
    } else return null;
    const t = try taint(dg, site.inst);
    const d = dg.device;
    var r: Reach = .{ .res = false, .q = false };
    for (d.contributions.items(.resist), d.contributions.items(.wrote)) |a, b| {
        r.res = r.res or t[@backingInt(a)];
        if (@backingInt(b) < t.len) r.res = r.res or t[@backingInt(b)];
    }
    for (d.charge_sites.items(.slot)) |s| r.q = r.q or t[@backingInt(s)];
    // An effect (a status, a print, an operator's history) it steers: both.
    const tags = dg.air.instructions.items(.tag);
    const datas = dg.air.instructions.items(.data);
    for (tags, datas, t) |tag, data, hit| if (hit and tag == .call and Liveness.effect(dg.air.*, tag, data)) {
        r.res = true;
        r.q = true;
    };
    return r;
}

/// Every instruction whose value, or (for an `alloc` or a `block`) whose
/// written value, may depend on `seed`: data flow through every operand and
/// control flow through a tainted `cond_br`. A fixpoint; each pass only sets
/// bits, so it settles within one pass per instruction.
fn taint(dg: *DeclGen, seed: Inst.Index) Error![]bool {
    const t = try dg.arena.alloc(bool, dg.air.instructions.len);
    @memset(t, false);
    t[@backingInt(seed)] = true;
    var pass: usize = 0;
    while (walk(dg, dg.air.mainBody(), false, t, 0)) : (pass += 1) assert(pass <= t.len + 1);
    return t;
}

/// One pass of `taint` over `body`; true when it set a bit.
fn walk(dg: *DeclGen, body: []const Inst.Index, ctl: bool, t: []bool, depth: u32) bool {
    assert(depth <= Air.nesting_max + 1);
    const air = dg.air;
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    var changed = false;
    for (body) |inst| {
        const i = @backingInt(inst);
        const data = datas[i];
        if (ctl and !t[i]) {
            t[i] = true;
            changed = true;
        }
        switch (tags[i]) {
            .assign => {
                const slot = @backingInt(data.bin_op.lhs.toIndex().?);
                if (!t[slot] and (ctl or on(t, data.bin_op.rhs))) {
                    t[slot] = true;
                    changed = true;
                }
            },
            // An element write taints every element it may write.
            .eassign => {
                const x = air.extraData(Air.ElemAssign, data.pl_op.payload).data;
                if (ctl or on(t, x.value) or on(t, data.pl_op.operand)) for (t[@backingInt(x.base)..][0..Air.arraySlots(x.count)]) |*e| if (!e.*) {
                    e.* = true;
                    changed = true;
                };
            },
            .br => {
                const blk = @backingInt(data.br.block_inst);
                if (!t[blk] and data.br.operand != .none and (ctl or on(t, data.br.operand))) {
                    t[blk] = true;
                    changed = true;
                }
            },
            .block, .loop => {
                const x = air.extraData(Air.Block, data.ty_pl.payload);
                changed = walk(dg, air.body(x.end, x.data.body_len), ctl, t, depth + 1) or changed;
            },
            .cond_br => {
                const x = air.extraData(Air.CondBr, data.pl_op.payload);
                const c = ctl or on(t, data.pl_op.operand);
                changed = walk(dg, air.body(x.end, x.data.then_body_len), c, t, depth + 1) or changed;
                changed = walk(dg, air.body(x.end + x.data.then_body_len, x.data.else_body_len), c, t, depth + 1) or changed;
            },
            else => if (!t[i]) { // else: every other instruction is tainted through its operands
                var ops: Liveness.Operands = .{};
                ops.collect(air.*, tags[i], data, null, null);
                for (ops.slice()) |r| if (on(t, r)) {
                    t[i] = true;
                    changed = true;
                    break;
                };
            },
        }
    }
    return changed;
}

fn on(t: []const bool, r: Ref) bool {
    const i = r.toIndex() orelse return false;
    return t[@backingInt(i)];
}

test "structBody: an empty struct ends at its own `};`, not a later one" {
    const text = "pub const State = struct {\n};\n\npub fn updateState() void {\n    inst.f = 1;\n}\nconst t = .{\n};\n";
    try std.testing.expectEqualStrings("", structBody(text, "pub const State = struct {\n").?);
    try std.testing.expectEqualStrings("    a: u8,\n", structBody("pub const I = struct {\n    a: u8,\n};\n", "pub const I = struct {\n").?);
}
