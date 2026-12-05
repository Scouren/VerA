//! §3.4 the judgements of a parameter's default: its expression in, the
//! first read of the operating point or the simulation state it makes out
//! (E0363 at the caller).
//! Cites: VAMS-2023 §3.4, §4.5, §5.10.3, §9.
//!
//! Contents:
//! - `pub const Read = struct`
//! - `pub fn stateRead(s: *Sema, vir: *const Vir, b: Vir.Body) Allocator.Error!?Read`
//! - `pub fn forwardRead(vir: *const Vir, b: Vir.Body, self: Inst.Index) ?Read`

const std = @import("std");
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Unit = Sema.Unit;

/// §3.4 a default is a constant expression over "constant numbers and
/// previously defined parameters": the first read in `b` of the operating
/// point or the simulation state (an access, an analog operator, a noise
/// source, an event, `$abstime` and the like, a module variable), or null.
pub fn stateRead(s: *Sema, vir: *const Vir, b: Vir.Body) Allocator.Error!?Read {
    for (vir.body(b)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .call => {
            const callee = decl.payloadOf(vir, Inst.Call, i).callee.toIndex() orelse continue;
            if (vir.instructions.items(.tag)[@backingInt(callee)] != .str_ref) continue;
            const name = vir.string(vir.instructions.items(.data)[@backingInt(callee)].str_tok.start);
            try @import("access.zig").loadDisciplines(s);
            if (s.access_kind.contains(name)) return .{ .name = name, .at = i.toRef() };
        },
        .call_sys => {
            const name = vir.string(decl.payloadOf(vir, Inst.SysCall, i).name);
            const t = vams.SysFn.Tag.fromName(name) orelse continue;
            switch (vams.SysFn.get(t).family) {
                .analog_op, .event => return .{ .name = name, .at = i.toRef() },
                else => {}, // else: by name below
            }
            for ([_][]const u8{ "$abstime", "$realtime", "$temperature", "$vt", "$random", "$arandom", "analysis" }) |n| if (std.mem.eql(u8, n, name)) return .{ .name = name, .at = i.toRef() };
            if (std.mem.startsWith(u8, name, "$dist_") or std.mem.startsWith(u8, name, "$rdist_")) return .{ .name = name, .at = i.toRef() };
        },
        .decl_ref => {
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
            if (vir.instructions.items(.tag)[@backingInt(d)] == .variable) return .{ .name = vir.string(decl.nameOf(vir, d)), .variable = true, .at = i.toRef() };
        },
        else => {}, // else: an operator over its operands, walked in the body
    };
    return null;
}

/// What `stateRead` found: its name, where it is read, and whether it is a module variable
/// (a name a default cannot see at all, E0314 beside E0363).
pub const Read = struct { name: []const u8, variable: bool = false, at: Inst.Ref = .none };

/// §3.4 "previously defined parameters": the first parameter `b` reads
/// that is declared after `self` (its read), or null.
pub fn forwardRead(vir: *const Vir, b: Vir.Body, self: Inst.Index) ?Read {
    for (vir.body(b)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) continue;
        const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
        if (vir.instructions.items(.tag)[@backingInt(d)] != .param) continue;
        if (@backingInt(d) > @backingInt(self)) return .{ .name = vir.string(decl.nameOf(vir, d)), .at = i.toRef() };
    }
    return null;
}
