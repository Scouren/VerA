//! Verilog-AMS Intermediate Representation (Zig's `lib/std/zig/Zir.zig`):
//! the untyped output of `AstGen` for one file, its only input that file's
//! `Ast`. Names the file resolves alone (ports, nets, variables,
//! parameters, genvars, functions, block and generate scopes) are
//! `decl_ref`s to the declaring instruction; every other name (a module, a
//! nature, a discipline, a hierarchical path's head) is a `str_ref` Sema
//! resolves. Nothing is folded and no generate scheme is unrolled.
//!
//! Layout: `instructions` (tag + 8-byte `Data`), `extra` (payloads and
//! bodies, `u32` words), `string_bytes` (NUL-terminated names, byte 0 the
//! empty string). `extra[0..2]` is the declaration table (`decls`), the
//! only thing Sema reads to build `Zcu.modules`. Every payload is an
//! `extern struct` of 4-byte words, read by a pointer cast (`extraData`);
//! a `Body` or `List` field names a run of `extra` written before it.
//! A body's value, where it has one, is its last instruction.
//! Cites: VAMS-2023 annex A (the constructs each tag lowers); IEEE
//! 1364-2005 §12.4.3 (generate scope names).
//!
//! Contents:
//! - fields `instructions`, `extra`, `string_bytes`, `diag`
//! - `pub const String`, `pub const Body`, `pub fn List(comptime T: type) type` (`Elem`, `empty`), `pub const F64` (`init`, `get`)
//! - `pub const reserved_extra`, `pub const ExtraIndex`, `pub const TransitionDefault`, `pub fn transitionDefault(vir: *const Vir, i: Inst.Index) ?f64`
//! - `pub const CallAttrs`, `pub fn callAttrs(vir: *const Vir, i: Inst.Index) List(Inst.Attr)`
//! - `pub const Decl` (`Decl.Kind`, `Decl.Index`)
//! - `pub const Inst` (`Inst.Index`, `Inst.Ref`, `Inst.Tag`, `Inst.Data`, `Inst.DataKind`, `Inst.dataKind`, `Inst.Payload`) and the payloads in `Vir/Inst.zig`
//! - `pub const print`
//! - `pub fn deinit(vir: *Vir, gpa: Allocator) void`
//! - `pub fn decls(vir: *const Vir) []const Decl`
//! - `pub fn extraData(vir: *const Vir, comptime T: type, index: u32) T`
//! - `pub fn body(vir: *const Vir, b: Body) []const Inst.Index`
//! - `pub fn list(vir: *const Vir, comptime T: type, l: List(T)) []const T`
//! - `pub fn string(vir: *const Vir, s: String) [:0]const u8`
//! - `pub const Reach`, `pub const Bodies` (`next`), `pub fn bodies(vir: *const Vir, i: Inst.Index, reach: Reach) Bodies`
//! - `pub const Operands` (`next`), `pub fn operands(vir: *const Vir, i: Inst.Index) Operands`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Diag = @import("Diag.zig");
/// The instruction table's row type, its tags and every payload.
pub const Inst = @import("Vir/Inst.zig");
/// The text dump (Zig's `print_zir.zig`).
pub const print = @import("Vir/print.zig");

instructions: std.MultiArrayList(Inst).Slice,

/// Payloads and bodies; `extra[0..reserved_extra]` is the declaration table
/// and the `default_transition` table.
extra: []u32,

/// NUL-terminated strings; byte 0 is NUL so `String.empty` is "".
string_bytes: []u8,

/// The per-file checks' diagnostics, located in the tree's source text.
diag: Diag,

/// An offset into `string_bytes`, NUL-terminated (Zig's
/// `NullTerminatedString`). A string literal with a NUL inside is a
/// `str` instruction carrying its length instead.
pub const String = enum(u32) { empty = 0, _ };

/// `len` instruction indices at `extra[start..]`, in evaluation order.
pub const Body = List(Inst.Index);

/// An `f64` split across two `extra` words (an `extern struct` field may
/// not need 8-byte alignment in a `[]u32`).
pub const F64 = extern struct {
    lo: u32,
    hi: u32,

    pub fn init(v: f64) F64 {
        const bits: u64 = @bitCast(v);
        return .{ .lo = @truncate(bits), .hi = @truncate(bits >> 32) };
    }

    pub fn get(f: F64) f64 {
        return @bitCast(@as(u64, f.hi) << 32 | f.lo);
    }
};

/// Words `extra` reserves before any payload: the declaration table's
/// `List(Decl)`, the `List(TransitionDefault)` and the `List(CallAttrs)`,
/// written last.
pub const reserved_extra = 6;

/// The fixed places in `extra` (Zig's `Zir.ExtraIndex`).
pub const ExtraIndex = enum(u32) {
    /// `extra[0..2]`: a `List(Decl)`.
    decls = 0,
    /// `extra[2..4]`: a `List(TransitionDefault)`, by instruction.
    transitions = 2,
    /// `extra[4..6]`: a `List(CallAttrs)`, by instruction.
    call_attrs = 4,
    _,
};

/// One row of the declaration table: a design unit of the file, in source
/// order. Sema reads only this table to build `Zcu.modules`.
pub const Decl = extern struct {
    kind: Kind,
    name: String,
    /// The `module`, `nature`, ... instruction whose payload is the unit.
    inst: Inst.Index,

    /// A.1.2's descriptions.
    pub const Kind = enum(u32) { module, macromodule, connectmodule, paramset, primitive, nature, discipline, connectrules, config };

    /// A row of the table, as `Zcu.modules` names a unit.
    pub const Index = enum(u32) { _ };
};

comptime {
    assert(@sizeOf(Decl) == 12);
    assert(@sizeOf(Body) == 8);
    assert(@sizeOf(F64) == 8);
}

/// §10.3 the `default_transition` in force at one `transition` call.
pub const TransitionDefault = extern struct { inst: Inst.Index, value: F64 };

/// §2.9 the attribute specs of expression `inst`: between a call's name and
/// its `(` (`absdelay (* vera_interp = 2 *) (...)`), or after an operator
/// (`a + (* x *) b`, at the `add`).
pub const CallAttrs = extern struct { inst: Inst.Index, attrs: List(Inst.Attr) };

comptime {
    assert(@sizeOf(CallAttrs) == 12);
}

const Vir = @This();

/// `len` records of `T` at `extra[start..]`, each `@sizeOf(T) / 4` words.
pub fn List(comptime T: type) type {
    return extern struct {
        start: u32,
        len: u32,

        /// The record type, for a reader that walks payloads generically.
        pub const Elem = T;
        pub const empty: @This() = .{ .start = 0, .len = 0 };
    };
}

/// Frees every table `AstGen.generate` allocated with `gpa`.
pub fn deinit(vir: *Vir, gpa: Allocator) void {
    vir.instructions.deinit(gpa);
    gpa.free(vir.extra);
    gpa.free(vir.string_bytes);
    vir.diag.deinit(gpa);
    vir.* = undefined;
}

/// §10.3 the `default_transition` in force at `transition` call `i`
/// ("the directive which immediately precedes the transition filter"),
/// or null when none is.
pub fn transitionDefault(vir: *const Vir, i: Inst.Index) ?f64 {
    assert(vir.extra.len >= reserved_extra);
    const rows = vir.list(TransitionDefault, vir.extraData(List(TransitionDefault), @backingInt(ExtraIndex.transitions)));
    // Appended in instruction order.
    const k = std.sort.binarySearch(TransitionDefault, rows, i, struct {
        fn order(key: Inst.Index, r: TransitionDefault) std.math.Order {
            return std.math.order(@backingInt(key), @backingInt(r.inst));
        }
    }.order) orelse return null;
    return rows[k].value.get();
}

/// The §2.9 attribute specs of expression `i`: between a call's (`call_sys`
/// or `call`) name and its `(`, or after an operator's token; empty when it
/// has none.
pub fn callAttrs(vir: *const Vir, i: Inst.Index) List(Inst.Attr) {
    assert(vir.extra.len >= reserved_extra);
    const rows = vir.list(CallAttrs, vir.extraData(List(CallAttrs), @backingInt(ExtraIndex.call_attrs)));
    // Appended in instruction order.
    const k = std.sort.binarySearch(CallAttrs, rows, i, struct {
        fn order(key: Inst.Index, r: CallAttrs) std.math.Order {
            return std.math.order(@backingInt(key), @backingInt(r.inst));
        }
    }.order) orelse return .empty;
    assert(rows[k].inst == i);
    return rows[k].attrs;
}

/// The declaration table, in source order, borrowed from `extra`.
pub fn decls(vir: *const Vir) []const Decl {
    assert(vir.extra.len >= reserved_extra);
    return vir.list(Decl, vir.extraData(List(Decl), @backingInt(ExtraIndex.decls)));
}

/// Reads the payload `T` (an `extern struct` of 4-byte words) at `index`.
/// Asserts it lies inside `extra`.
pub fn extraData(vir: *const Vir, comptime T: type, index: u32) T {
    comptime assert(@sizeOf(T) % 4 == 0);
    assert(index + @sizeOf(T) / 4 <= vir.extra.len);
    return @as(*align(4) const T, @ptrCast(vir.extra[index..][0 .. @sizeOf(T) / 4])).*;
}

/// The instructions of `b`, borrowed from `extra`.
pub fn body(vir: *const Vir, b: Body) []const Inst.Index {
    return vir.list(Inst.Index, b);
}

/// The records of `l`, borrowed from `extra`. Asserts the run is inside it.
pub fn list(vir: *const Vir, comptime T: type, l: List(T)) []const T {
    comptime assert(@sizeOf(T) % 4 == 0);
    const words = l.len * (@sizeOf(T) / 4);
    assert(l.start + words <= vir.extra.len);
    return @ptrCast(vir.extra[l.start..][0..words]);
}

/// The bytes of `s`, borrowed from `string_bytes`; `.empty` is "".
pub fn string(vir: *const Vir, s: String) [:0]const u8 {
    const start: usize = @backingInt(s);
    assert(start < vir.string_bytes.len);
    const end = std.mem.findScalarPos(u8, vir.string_bytes, start, 0).?;
    return vir.string_bytes[start..end :0];
}

/// Which bodies `bodies` yields besides a payload's own `Body` fields and
/// its case arms' statement bodies (every walker wants those).
pub const Reach = packed struct(u8) {
    /// A case arm's `labels` (its label expressions), before its `body`.
    labels: bool = false,
    /// An `Exprs` field's body (a delay, a path's terminals).
    exprs: bool = false,
    /// A body in a list element other than an arm (`Attr.value`,
    /// `Arg.value`, `DisciplineItem.value`). One level: an element's own
    /// lists (an `Arg`'s `attrs`) are not followed.
    elems: bool = false,
    _: u5 = 0,
};

/// The child bodies of one instruction, in payload field order (Zig's
/// `Zir` exports its own walks the same way: the IR owner, not each pass,
/// knows a payload's shape). Built by `bodies`.
pub const Bodies = struct {
    vir: *const Vir,
    inst: Inst.Index,
    reach: Reach,
    field: u32 = 0,
    elem: u32 = 0,
    sub: u32 = 0,

    /// The next body, or null after the last.
    pub fn next(it: *Bodies) ?Body {
        @setEvalBranchQuota(8000);
        const vir = it.vir;
        const data = vir.instructions.items(.data)[@backingInt(it.inst)];
        switch (vir.instructions.items(.tag)[@backingInt(it.inst)]) {
            // else: every tag, its payload's fields at comptime.
            inline else => |t| {
                if (comptime Inst.dataKind(t) != .pl_node) return null;
                const P = Inst.Payload(t);
                if (comptime P == void or P == Inst.Refs) return null; // a bare operand list holds no body
                const p = vir.extraData(P, data.pl_node.payload_index);
                inline for (@typeInfo(P).@"struct".field_names, 0..) |name, k| if (it.field == k) {
                    const F = @FieldType(P, name);
                    if (F == Body) {
                        it.field += 1;
                        return @field(p, name);
                    }
                    if (F == Inst.Exprs and it.reach.exprs) {
                        it.field += 1;
                        return @field(p, name).body;
                    }
                    if (comptime isRecordList(F)) if (it.elemBody(F.Elem, vir.list(F.Elem, @field(p, name)))) |b| return b;
                    it.field += 1;
                };
                return null;
            },
        }
    }

    /// The next wanted body among the elements of one list field; null
    /// (and `elem` reset) after its last.
    fn elemBody(it: *Bodies, comptime E: type, elems: []const E) ?Body {
        if (E != Inst.Arm and !it.reach.elems) return null;
        while (it.elem < elems.len) : ({
            it.elem += 1;
            it.sub = 0;
        }) {
            inline for (@typeInfo(E).@"struct".field_names, 0..) |name, j| if (it.sub == j) {
                it.sub += 1;
                if (@FieldType(E, name) == Body) {
                    const want = if (E == Inst.Arm) (comptime std.mem.eql(u8, name, "body")) or it.reach.labels else true;
                    if (want) return @field(elems[it.elem], name);
                }
            };
        }
        it.elem = 0;
        it.sub = 0;
        return null;
    }

    fn isRecordList(comptime F: type) bool {
        return @typeInfo(F) == .@"struct" and @hasDecl(F, "Elem") and @typeInfo(F.Elem) == .@"struct";
    }
};

/// The bodies instruction `i`'s payload holds: its `Body` fields and each
/// case arm's `body`, plus what `reach` adds. A body is not an operand.
pub fn bodies(vir: *const Vir, i: Inst.Index, reach: Reach) Bodies {
    assert(@backingInt(i) < vir.instructions.len);
    return .{ .vir = vir, .inst = i, .reach = reach };
}

/// The instructions one instruction reads as operands, in payload field
/// order, a none operand skipped. Built by `operands`.
pub const Operands = struct {
    vir: *const Vir,
    inst: Inst.Index,
    field: u32 = 0,
    elem: u32 = 0,

    /// The next operand, or null after the last.
    pub fn next(it: *Operands) ?Inst.Index {
        @setEvalBranchQuota(8000);
        const vir = it.vir;
        const data = vir.instructions.items(.data)[@backingInt(it.inst)];
        switch (vir.instructions.items(.tag)[@backingInt(it.inst)]) {
            // else: every tag, its payload's fields at comptime.
            inline else => |t| switch (comptime Inst.dataKind(t)) {
                .un_node => {
                    if (it.field != 0) return null;
                    it.field = 1;
                    return data.un_node.operand.toIndex();
                },
                .pl_node => {
                    const P = Inst.Payload(t);
                    if (P == void) return null;
                    const p = vir.extraData(P, data.pl_node.payload_index);
                    // §4.2.12/§4.2.14 a concat or pattern's whole payload is
                    // the operand list: no wrapping field to find it through.
                    if (P == Inst.Refs) {
                        if (it.field != 0) return null;
                        if (it.fromList(p)) |o| return o;
                        it.field = 1;
                        return null;
                    }
                    inline for (@typeInfo(P).@"struct".field_names, 0..) |name, k| if (it.field == k) {
                        const F = @FieldType(P, name);
                        if (F == Inst.Ref) {
                            it.field += 1;
                            if (@field(p, name).toIndex()) |o| return o;
                        } else if (F == Inst.Refs) {
                            if (it.fromList(@field(p, name))) |o| return o;
                            it.field += 1;
                        } else it.field += 1;
                    };
                    return null;
                },
                .str_tok, .decl_tok, .int, .float, .str => return null,
            },
        }
    }

    /// The next operand in list `l`; null (and `elem` reset) after its last.
    fn fromList(it: *Operands, l: Inst.Refs) ?Inst.Index {
        const refs = it.vir.list(Inst.Ref, l);
        while (it.elem < refs.len) {
            const r = refs[it.elem];
            it.elem += 1;
            if (r.toIndex()) |o| return o;
        }
        it.elem = 0;
        return null;
    }
};

/// The operands of instruction `i`: a `un_node`'s operand, and each `Ref`
/// and `List(Ref)` field of its payload (a concat's or pattern's whole
/// payload). A body is not an operand (`bodies`), and neither is a `Ref`
/// inside a list element (a case arm's `values`) or an `Exprs`.
pub fn operands(vir: *const Vir, i: Inst.Index) Operands {
    assert(@backingInt(i) < vir.instructions.len);
    return .{ .vir = vir, .inst = i };
}

test {
    _ = Inst;
    _ = print;
}
