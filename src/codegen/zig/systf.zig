//! §2.8.3/§12.32 user system function and task calls over `Air.Device.systf`
//! (the old `old-final:src/codegen/device/codegen/call_systf.zig`): the `systf_calls`
//! table (`[_]contract.Systf`), the `Instance.systf` host slot, the inline
//! VPI hand-off (`inst.systf.?.call(ctx, k, &zsv, &zsp)`) with family-lane
//! reconstruction (`arg.addC(-zsv[j]).scale(zsp[j])`), and §12.22.2 task
//! output arguments (`systf$out` through `SystfHost.output`).
//!
//! Data layout (six questions):
//! 1. In: `Air.Device.systf` and `Air`'s `systf$out` calls. Out: `Site` slice
//!    indexed by `k` (matching `systf_calls[k]`).
//! 2. One slice per device; 0 to hundreds of call sites.
//! 3. Narrow `u32` handles (`Air.Inst.Index`, `InternPool.String`), `u64`
//!    output bitmask, `bool` task flag (`@sizeOf(Site) <= 24`).
//! 4. Written once in `plan`, read during `genTable` and `genCall`.
//! 5. Lives in `DeclGen.arena` for one `generate`.
//! 6. Emitted hot path uses fixed stack arrays `zsv`/`zsp` with zero heap
//!    allocations.
//! Cites: VAMS-2023 §2.8.3, §12.22.1, §12.22.2, §12.32, §12.32.1.
//!
//! Contents:
//! - `pub const Site = struct`
//! - `pub fn hasSystf(dg: *const DeclGen) bool`
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genTable(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genCall(f: *Function, inst: Air.Inst.Index, args: []const Air.Inst.Ref, used: bool) DeclGen.Error!void`
//! - `pub fn genOut(f: *Function, inst: Air.Inst.Index, args: []const Air.Inst.Ref) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const InternPool = @import("intern_pool");
const SysFn = @import("vams").SysFn;
const DeclGen = @import("DeclGen.zig");
const Function = @import("Function.zig");
const state = @import("state.zig");
const strings = @import("strings.zig");
const Ref = Air.Inst.Ref;
const Error = DeclGen.Error;

/// One §12.32 user system function or task call site (`Device.systf[k]`).
/// Position `k` in `DeclGen.systf_sites` is the index `systf_calls[k]`
/// exports and the device passes to `Instance.systf.?.call` / `.output`.
pub const Site = struct {
    /// §12.22.2 output argument mask: bit `j - 1` is set when a `systf$out`
    /// reads back 1-based argument `j` after this task call.
    outs: u64 = 0,
    /// The `call` instruction in `Air` (callee `user_callee`).
    call: Air.Inst.Index,
    /// Source spelling with its leading `$` (`$sampler`, `$resistor`).
    name: InternPool.String,
    /// True for a system task statement (`ty == .none`); false for a function.
    task: bool,
    /// A task one of whose output arguments the device reads afterwards:
    /// the call the old device kept, and warned of (W0852, `codegen.Facts`).
    read: bool = false,
};

comptime {
    assert(@sizeOf(Site) <= 24);
}

/// Whether the device calls any §12.32 user system function or task.
pub fn hasSystf(dg: *const DeclGen) bool {
    return dg.systf_sites.len != 0;
}

/// Fills `dg.systf_sites` from `Device.systf` in source order and gathers
/// each task's §12.22.2 `.outs` bitmask from every `systf$out` call in `Air`.
pub fn plan(dg: *DeclGen) Error!void {
    const d = dg.device;
    const n = d.systf.len;
    if (n == 0) {
        dg.systf_sites = &.{};
        return;
    }
    const sites = try dg.arena.alloc(Site, n);
    for (d.systf.items(.name), d.systf.items(.call), sites) |name, call, *s| {
        assert(@backingInt(call) < dg.air.instructions.len);
        const spelling = dg.ip.stringToSlice(name);
        assert(spelling.len >= 2);
        assert(spelling[0] == '$');
        s.* = .{
            .call = call,
            .name = name,
            .task = dg.air.typeOfIndex(dg.ip, call) == .none,
        };
    }
    const out_callee: u32 = @backingInt(SysFn.Tag.@"systf$out");
    const tags = dg.air.instructions.items(.tag);
    const datas = dg.air.instructions.items(.data);
    // Each output's slot (the `assign` of its `systf$out`) and whether a
    // `load` reads that slot other than as a user call's argument (a task's
    // own input, or the next call's).
    const slot_of = try dg.arena.alloc(?u32, tags.len);
    @memset(slot_of, null);
    const to_systf = try dg.arena.alloc(bool, tags.len);
    @memset(to_systf, false);
    for (tags, datas) |tag, data| {
        if (tag != .call) continue;
        const x = dg.air.extraData(Air.Call, data.ty_pl.payload);
        if (x.data.callee <= std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type) and x.data.callee != out_callee) continue;
        for (@as([]const Ref, @ptrCast(dg.air.extra[x.end..][0..x.data.args_len]))) |a| if (a.toIndex()) |ai| {
            to_systf[@backingInt(ai)] = true;
        };
    }
    const loaded = try dg.arena.alloc(bool, tags.len);
    @memset(loaded, false);
    for (tags, datas, 0..) |tag, data, i| switch (tag) {
        .assign => if (data.bin_op.rhs.toIndex()) |r| if (data.bin_op.lhs.toIndex()) |l| {
            slot_of[@backingInt(r)] = @backingInt(l);
        },
        .load => if (data.un_op.toIndex()) |l| {
            if (!to_systf[i]) loaded[@backingInt(l)] = true;
        },
        // An element read reads every element; an element write keeps each
        // one it does not name (`Air.Elem`, `Air.ElemAssign`: base, count).
        .eload, .eassign => {
            const x = dg.air.extra[data.pl_op.payload..][0..2];
            @memset(loaded[x[0]..][0..Air.arraySlots(x[1])], true);
        },
        else => {}, // else: neither writes nor reads a slot
    };
    for (tags, datas, 0..) |tag, data, i| {
        if (tag != .call) continue;
        const x = dg.air.extraData(Air.Call, data.ty_pl.payload);
        if (x.data.callee != out_callee or x.data.args_len < 2) continue;
        const args: []const Ref = @ptrCast(dg.air.extra[x.end..][0..x.data.args_len]);
        const k = state.intConst(dg, args[0]) orelse continue;
        const j = state.intConst(dg, args[1]) orelse continue;
        if (k >= sites.len or j == 0 or j > 64) continue;
        assert(sites[k].task);
        sites[k].outs |= @as(u64, 1) << @intCast(j - 1);
        if (slot_of[i]) |slot| sites[k].read = sites[k].read or loaded[slot];
    }
    dg.systf_sites = sites;
    assert(dg.systf_sites.len == n);
}

/// The `Instance.systf` host slot (`contract.host_callbacks.systfError`),
/// laid out via `layTerm` so the K6 `@sizeOf(Instance)` check holds on both
/// 32-bit and 64-bit targets.
pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    if (!hasSystf(dg)) return;
    try dg.layTerm(.instance, "?*const contract.SystfHost");
    try dg.print(w, "    /// §12.32 the VPI application bound by the host (`systf_calls`).\n    systf: ?*const contract.SystfHost = null,\n", .{});
}

/// Writes `systf_calls`, one `contract.Systf` per §12.32 user call site in
/// source order; position `k` is what `Instance.systf.?.call` receives.
pub fn genTable(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    if (!hasSystf(dg)) return;
    assert(dg.systf_sites.len == dg.device.systf.len);
    try dg.print(w, "\n/// §2.8.3/§12.32 user system calls this device leaves to a VPI\n/// application, one per call site.\npub const systf_calls = [_]contract.Systf{{\n", .{});
    for (dg.systf_sites) |s| {
        const name = dg.ip.stringToSlice(s.name);
        assert(name.len >= 2);
        assert(name[0] == '$');
        try dg.print(w, "    .{{ .name = \"{f}\"", .{std.zig.fmtString(name)});
        if (s.outs != 0) try dg.print(w, ", .outs = 0x{x}", .{s.outs});
        if (s.task) try dg.print(w, ", .task = true", .{});
        try dg.print(w, " }},\n", .{});
    }
    try dg.print(w, "}};\n", .{});
}

/// Writes user system call `inst` (a `user_callee` call): a task statement
/// (or a function whose result nothing reads in this phase) invokes
/// `inst.systf.?.call` and discards the return value; a read function binds
/// `const v<i> = zs<i>: { ... };` with every argument's derivative lane
/// reconstructed from `zsp`.
pub fn genCall(f: *Function, inst: Air.Inst.Index, args: []const Ref, used: bool) Error!void {
    const k = siteIndex(f.dg, inst) orelse return f.dg.fail("a user system call absent from `Device.systf`", .{});
    assert(k < f.dg.systf_sites.len);
    const is_task = f.dg.air.typeOfIndex(f.dg.ip, inst) == .none;
    if (is_task or !used) return genTaskCall(f, inst, k, args);
    var host_buf: [64]u8 = undefined;
    const host = std.fmt.bufPrint(&host_buf, "zsh.call(zsh.ctx, {d}, &zsv, &zsp)", .{k}) catch return error.OutOfMemory;
    try f.line();
    try f.print("const v{d} = ", .{@backingInt(inst)});
    try genHostCall(f, inst, args, host);
    try f.print(";", .{});
}

/// Writes §12.22.2 output argument `j` (1-based) of user system task `k`:
/// `args` is `(k, j, task_args...)`. Rebuilds the family value over
/// `task_args` through `zsh.output(k, j, &zsv, &zsp)`.
pub fn genOut(f: *Function, inst: Air.Inst.Index, args: []const Ref) Error!void {
    if (args.len < 3) return f.dg.fail("a malformed `systf$out` call", .{});
    const k = state.intConst(f.dg, args[0]) orelse return f.dg.fail("a `systf$out` with no constant site index", .{});
    const j = state.intConst(f.dg, args[1]) orelse return f.dg.fail("a `systf$out` with no constant argument position", .{});
    const task_args = args[2..];
    if (k >= f.dg.systf_sites.len or j == 0 or j > task_args.len) return f.dg.fail("a `systf$out` out of range (site {d}, arg {d})", .{ k, j });
    assert(j >= 1);
    assert(j <= task_args.len);
    var host_buf: [64]u8 = undefined;
    const host = std.fmt.bufPrint(&host_buf, "zsh.output({d}, {d}, &zsv, &zsp)", .{ k, j }) catch return error.OutOfMemory;
    try genHostCall(f, inst, task_args, host);
}

// ---- private ----

/// Site index `k` for Air instruction `inst`, or null when not recorded.
fn siteIndex(dg: *const DeclGen, inst: Air.Inst.Index) ?u32 {
    for (dg.systf_sites, 0..) |s, k| {
        if (s.call == inst) return @intCast(k);
    }
    return null;
}

/// Statement form for a task call (or a function whose value nothing reads):
/// invokes `inst.systf.?.call` over stack-allocated `zsv`/`zsp` and discards
/// the result.
fn genTaskCall(f: *Function, inst: Air.Inst.Index, k: u32, args: []const Ref) Error!void {
    assert(k < f.dg.systf_sites.len);
    f.uses.inst = true;
    try f.line();
    try f.print("{{ const zsh = inst.systf.?; const zsv = [_]f64{{", .{});
    for (args, 0..) |a, j| {
        if (j != 0) try f.print(", ", .{});
        try argVal(f, inst, j, a);
    }
    try f.print("}}; var zsp: [{d}]f64 = undefined; _ = zsh.call(zsh.ctx, {d}, &zsv, &zsp); }}", .{ args.len, k });
}

/// Expression form `zs<i>: { ... }`: evaluates each argument as a family
/// value, passes concrete `f64` values in stack array `zsv` and uninitialized
/// `zsp` to `host`, then reconstructs every argument's derivative lanes via
/// `arg.addC(-zsv[j]).scale(zsp[j])` (§12.22.1 `derivtf`).
fn genHostCall(f: *Function, inst: Air.Inst.Index, args: []const Ref, host: []const u8) Error!void {
    assert(host.len != 0);
    f.uses.inst = true;
    const label = @backingInt(inst);
    const m = f.dg.live.mask(label);
    try f.print("zs{d}: {{", .{label});
    for (args, 0..) |a, j| {
        try f.print(" const zs{d}a{d} = ", .{ label, j });
        try argAsReal(f, inst, j, a);
        try f.print(";", .{});
    }
    try f.print(" const zsh = inst.systf.?; const zsv = [_]f64{{", .{});
    for (args, 0..) |_, j| try f.print("{s}zs{d}a{d}.val()", .{ if (j == 0) "" else ", ", label, j });
    try f.print("}}; var zsp: [{d}]f64 = undefined;", .{args.len});
    if (args.len == 0) {
        try f.print(" break :zs{d} F.zTo(S, 0x{f}, S.con({s})); }}", .{ label, m, host });
        return;
    }
    try f.print(" var zsr = F.zTo(S, 0x{f}, S.con({s}));", .{ m, host });
    for (args, 0..) |_, j| {
        try f.print(" zsr = F.zTo(S, 0x{f}, zsr.add(zs{d}a{d}.addC(-zsv[{d}]).scale(zsp[{d}])));", .{ m, label, j, j, j });
    }
    try f.print(" break :zs{d} zsr; }}", .{label});
}

/// Writes argument `ref` as a family value (`F.zOf(S, ...)`): a real as-is,
/// an integer wrapped in `S.con`, a string literal via §2.7's integer value
/// and a runtime string read and passed as `S.con(0.0)`.
fn argAsReal(f: *Function, inst: Air.Inst.Index, j: usize, ref: Ref) Error!void {
    assert(ref != .none);
    if (strings.isStr(f, ref)) {
        if (ref.toIndex() == null) return f.real(ref);
        try f.print("zs{d}s{d}: {{ _ = ", .{ @backingInt(inst), j });
        try strings.operand(f, ref);
        try f.print("; break :zs{d}s{d} S.con(0.0); }}", .{ @backingInt(inst), j });
        return;
    }
    if (f.isIntRef(ref)) {
        try f.print("S.con(@as(f64, @floatFromInt(", .{});
        try f.int(ref);
        try f.print(")))", .{});
        return;
    }
    try f.real(ref);
}

/// Writes argument `ref` as a concrete `f64` for a task call's `zsv` array.
fn argVal(f: *Function, inst: Air.Inst.Index, j: usize, ref: Ref) Error!void {
    assert(ref != .none);
    if (strings.isStr(f, ref)) {
        if (ref.toIndex() == null) {
            try f.print("(", .{});
            try f.real(ref);
            try f.print(").val()", .{});
            return;
        }
        try f.print("zs{d}s{d}: {{ _ = ", .{ @backingInt(inst), j });
        try strings.operand(f, ref);
        try f.print("; break :zs{d}s{d} @as(f64, 0.0); }}", .{ @backingInt(inst), j });
        return;
    }
    if (f.isIntRef(ref)) {
        try f.print("@as(f64, @floatFromInt(", .{});
        try f.int(ref);
        try f.print("))", .{});
        return;
    }
    try f.print("(", .{});
    try f.real(ref);
    try f.print(").val()", .{});
}
