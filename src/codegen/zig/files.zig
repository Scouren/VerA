//! §9.5 file I/O performed by a printing device (`codegen.Display.emit`):
//! each instance's own descriptor table (`Instance.zf__`, `K.file`), every
//! §9.5 call performed in the display body in its place among the prints,
//! and its integer result latched in the instance (`zf_res__<i>`), which
//! every other body reads (§9.5.9: the call belongs to the accepted point's
//! I/O phase). A recording or dropping device has no table, and its calls
//! answer §9.5.1's zero (`calls.fileZero`). The spellings are the old
//! device's (`old-final:src/codegen/device/cg_file_io.zig`, `codegen/call_gate.zig`).
//! Cites: VAMS-2023 §9.4.1, §9.5.1, §9.5.2, §9.5.4.1, §9.5.4.2, §9.5.5,
//! §9.5.6, §9.5.7, §9.5.8, §9.5.9.
//!
//! Contents:
//! - `pub fn active(dg: *const DeclGen) bool`
//! - `pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn task(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag, args: []const Air.Inst.Ref) DeclGen.Error!void`
//! - `pub fn value(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag, args: []const Air.Inst.Ref) DeclGen.Error!void`
//! - `pub fn line(f: *Function, call: Air.Inst.Index) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const SysFn = @import("vams").SysFn;
const DeclGen = @import("DeclGen.zig");
const Function = @import("Function.zig");
const emit = @import("emit.zig");
const strings = @import("strings.zig");
const Inst = Air.Inst;
const Ref = Inst.Ref;
const Error = DeclGen.Error;

/// Whether the device performs §9.5 calls: a printing device with one.
pub fn active(dg: *const DeclGen) bool {
    if (dg.options.display != .emit) return false;
    for (dg.device.displays.items(.name)) |n| switch (SysFn.get(SysFn.Tag.fromName(dg.ip.stringToSlice(n)) orelse continue).family) {
        .file_out, .file_func => return true,
        else => {}, // else: a print or a simulation control
    };
    return false;
}

/// `zf__` (the table and each reader's latched line) and each call's
/// latched result.
pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    if (!active(dg)) return;
    try dg.layTerm(.instance, "ZfFields");
    try dg.print(w, "    zf__: ZfFields = .{{}},\n", .{});
    const rows = dg.device.displays.slice();
    for (rows.items(.name), rows.items(.call)) |n, call| {
        const tag = SysFn.Tag.fromName(dg.ip.stringToSlice(n)) orelse continue;
        if (SysFn.get(tag).family != .file_func) continue;
        dg.lay(.instance, 8);
        try dg.print(w, "    zf_res__{d}: i64 = 0,\n", .{@backingInt(call)});
    }
}

/// `ZfFields`, `fileIo` and `deinitInstance` (`contract.FileIo`).
pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    if (!active(dg)) return;
    try dg.print(w, "\n/// §9.5.1.2 the instance's descriptor table, and the line each read latched.\nconst ZfFields = struct {{\n    t: K.file.ZfTable = .{{}},\n", .{});
    const rows = dg.device.displays.slice();
    for (rows.items(.name), rows.items(.call)) |n, call| {
        const tag = SysFn.Tag.fromName(dg.ip.stringToSlice(n)) orelse continue;
        if (tag == .@"$fgets" or tag == .@"$fscanf") try dg.print(w, "    line__{d}: []const u8 = \"\",\n", .{@backingInt(call)});
    }
    try dg.print(w,
        \\}};
        \\
        \\/// §9.5 the instance's descriptor table, for a host's second context.
        \\pub fn fileIo(inst: *Instance) contract.FileIo {{
        \\    return .{{ .ctx = &inst.zf__.t, .open = K.file.zFOpen, .close = K.file.zFClose, .put = K.file.zFPut, .getc = K.file.zFGetc, .ungetc = K.file.zFUngetc, .tell = K.file.zFTell, .seek = K.file.zFSeek, .eof = K.file.zFEof, .err = K.file.zFError, .new_analysis = K.file.zFNewAnalysis }};
        \\}}
        \\
        \\/// Closes the instance's files and frees its table.
        \\pub fn deinitInstance(inst: *Instance) void {{
        \\    K.file.zFFreeAll(&inst.zf__.t);
        \\}}
        \\
    , .{});
}

/// Writes §9.5.1/§9.5.2/§9.5.6 task `inst`'s statement in the display body.
pub fn task(f: *Function, inst: Inst.Index, tag: SysFn.Tag, args: []const Ref) Error!void {
    assert(f.phase == .say);
    assert(active(f.dg));
    try f.line();
    try emit.gate(f, inst, tag);
    try f.print("{{ ", .{});
    const fd = if (args.len != 0) args[0] else Ref.fromIntern(.zero);
    switch (tag) {
        .@"$fclose" => {
            try f.print("_ = K.file.zFClose(", .{});
            try ctx(f);
            try f.int(fd);
            try f.print("); ", .{});
        },
        .@"$fflush" => {
            try f.print("_ = K.file.zFFlush(", .{});
            try f.int(fd);
            try f.print("); ", .{});
        },
        else => { // else: §9.5.2's five output tasks
            // §9.5.2: `$fwrite`, like `$write`, does not end the line.
            const t = try strings.text(f, "", args[@min(args.len, 1)..], if (tag == .@"$fwrite") "" else "\n");
            try strings.scratch(f, t);
            if (tag == .@"$fmonitor") {
                // §9.5.2 "just like" `$monitor`, into the file.
                try f.print("if (", .{});
                try emit.monitor(f, inst, t);
                try f.print(") |zt| {{ _ = K.file.zFPut(", .{});
                try ctx(f);
                try f.int(fd);
                try f.print(", zt); }} ", .{});
            } else {
                try f.print("_ = K.file.zFPut(", .{});
                try ctx(f);
                try f.int(fd);
                try f.print(", ", .{});
                try strings.format(f, @backingInt(inst), t);
                try f.print("); ", .{});
            }
        },
    }
    try f.print("}}", .{});
}

/// Writes §9.5 function `inst`'s value: in the display body the call,
/// latched (and, gated, the latch when this pass does not perform it);
/// in every other body the latch.
pub fn value(f: *Function, inst: Inst.Index, tag: SysFn.Tag, args: []const Ref) Error!void {
    assert(active(f.dg));
    const i = @backingInt(inst);
    f.uses.inst = true;
    if (f.phase != .say) return f.print("M.zInstI(S, inst, \"zf_res__{d}\")", .{i});
    const gated = f.dg.passes;
    if (gated) {
        try f.print("(", .{});
        try emit.gate(f, inst, tag);
    }
    try f.print("K.file.zFKeep(&inst.zf_res__{d}, ", .{i});
    const fd = if (args.len != 0) args[0] else Ref.fromIntern(.zero);
    switch (tag) {
        // §9.5.1 Syntax 9-2: one argument is a multichannel descriptor.
        .@"$fopen" => {
            try f.print("K.file.zFOpen(", .{});
            try ctx(f);
            try strings.operand(f, args[0]);
            try f.print(", ", .{});
            if (args.len > 1) try strings.operand(f, args[1]) else try f.print("\"\"", .{});
            try f.print(", {})", .{args.len == 1});
        },
        // §9.5.4.1/§9.5.4.2 a read's line is copied when it runs, so its
        // destinations read it wherever they are (`line`).
        .@"$fgets" => {
            try latchOpen(f, i);
            try f.print("K.file.zFGets(", .{});
            try ctx(f);
            try f.int(fd);
            try f.print("), ", .{});
            try f.int(fd);
            try f.print(")", .{});
        },
        // §9.5.4.2 the unread window, widened until the scan stops inside
        // it, then exactly what the scan used ("the offending input
        // character is left unread").
        .@"$fscanf" => {
            try latchOpen(f, i);
            try f.print("zk{d}: while (true) {{ const zw = K.file.zFWindow(", .{i});
            try ctx(f);
            try f.int(fd);
            try f.print("); const zr = K.str.zScan(zw, ", .{});
            try strings.operand(f, args[1]);
            try f.print(", -1); if (K.file.zFMore(", .{});
            try ctx(f);
            try f.int(fd);
            try f.print(", zr.used)) continue; break :zk{d} K.file.zFTake(", .{i});
            try ctx(f);
            try f.int(fd);
            try f.print(", zr.n, @intCast(zr.used)); }}, ", .{});
            try f.int(fd);
            try f.print(")", .{});
        },
        .@"$ftell", .@"$feof", .@"$ferror", .@"$rewind" => {
            try f.print("K.file.{s}(", .{switch (tag) {
                .@"$ftell" => "zFTell",
                .@"$feof" => "zFEof",
                .@"$ferror" => "zFError",
                else => "zFSeek", // else: §9.5.5 `$rewind`, "equivalent to $fseek (fd,0,0)"
            }});
            try ctx(f);
            try f.int(fd);
            try f.print("{s})", .{if (tag == .@"$rewind") ", 0, 0" else ""});
        },
        .@"$fseek" => {
            try f.print("K.file.zFSeek(", .{});
            try ctx(f);
            for (args[0..3], 0..) |a, k| {
                if (k != 0) try f.print(", ", .{});
                try f.int(a);
            }
            try f.print(")", .{});
        },
        else => return f.dg.fail("the §9.5 call `{s}`", .{@tagName(tag)}), // else: no other file function reaches a device
    }
    try f.print(")", .{});
    if (gated) try f.print(" else M.zInstI(S, inst, \"zf_res__{d}\"))", .{i});
}

/// The line read `call` (a `$fgets`/`$fscanf`) latched: what its
/// destinations read, "" when its count says nothing was transferred.
pub fn line(f: *Function, call: Inst.Index) Error!void {
    f.uses.inst = true;
    try f.print("K.file.zFLineAt(inst.zf__.line__{d}, v{d})", .{ @backingInt(call), @backingInt(call) });
}

// ---- private ----

/// The instance's table as a kernel's first argument.
fn ctx(f: *Function) Error!void {
    f.uses.inst = true;
    try f.print("K.file.zFCtx(&inst.zf__.t), ", .{});
}

fn latchOpen(f: *Function, i: u32) Error!void {
    try f.print("K.file.zFLatch(", .{});
    try ctx(f);
    try f.print("&inst.zf__.line__{d}, ", .{i});
}
