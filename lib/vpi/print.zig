//! The output channels: §12.24-§12.28's multichannel descriptors (the
//! predefined three and the files an application opens) over the HDL's own
//! §17.2 descriptor table, and the printf family's writes. The variadic
//! entry points are C, in `varargs.c`, which formats with libc's
//! `vsnprintf` and hands the text to `vera_vpi_emit`.
//! Cites: VAMS-2023 §12.24-§12.28; IEEE 1364-2005 §17.2.1, §27.22-§27.26.
//!
//! Channels: mcd bit 0 is stdout (fd 1, unbuffered), bit 1 stderr, bit 2 the
//! product log; bits 3..30 are rows 2..29 of one `kernels.file_table.ZfTable`,
//! the attached run's own (`State.files`) once a digital design runs, so an
//! HDL `$fopen` mcd and a `vpi_mcd_open` one share numbering (§27.25).
//!
//! ponytail: an HDL write to mcd bits 1 and 2 is dropped under VPI (old:
//! stderr and the log, print.zig hdlPut); add a State file hook when a
//! fixture writes there. Open until G0 (research/plan/vpi.md §4 Q4).
//!
//! Contents:
//! - `pub fn setLogFile(path: []const u8) error{OutOfMemory}!void`
//! - `pub fn table() *ZfTable`
//! - `pub fn attach(files: *ZfTable, arena: Allocator) Allocator.Error!void`, `pub fn detach(files: *ZfTable, arena: Allocator) void`
//! - `pub fn reset() void`
//! - `pub fn vpi_mcd_open(file: [*c]const u8) c_uint`
//! - `pub fn vpi_mcd_close(mcd: c_uint) c_uint`
//! - `pub fn vpi_mcd_name(cd: c_uint) [*c]u8`
//! - `pub fn vpi_flush() c_int`
//! - `pub fn vpi_mcd_flush(mcd: c_uint) c_int`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Io = std.Io;
const ZfTable = @import("kernels").file_table.ZfTable;
const session = @import("session.zig");
const status = @import("status.zig");

const EOF: c_int = -1;
const fd_bit: c_uint = 1 << 31;
/// Bits 0..30 of an mcd; bit 31 marks an fd (IEEE 1364-2005 §27.26).
const channel_count = 31;
/// Bits 1 and 2 are the host's (stderr, the log): rows 0 and 1, reserved.
const reserved_rows = 2;

/// The table before a digital run attaches (an analog design's, and every
/// test's); `table` picks it or the run's.
var own: ZfTable = .{};
/// The name of each table mcd row this library opened (§12.25), by row.
var names: [ZfTable.mcd_max]?[:0]u8 = @splat(null);
/// §12.26 "Descriptor 3 is the current log file": its name, owned by the
/// session's gpa, and the file once the first write created it.
var log_name: ?[:0]u8 = null;
var log_file: ?Io.File = null;
/// §12.25's buffer: "This routine shall overwrite the returned value on
/// subsequent calls."
var name_buf: [1024]u8 = undefined;
/// The run's table while one is attached.
var attached: ?*ZfTable = null;

/// Names the product log file channel 3 writes, in the working directory
/// unless `path` says otherwise (a host picks the name: the application's
/// with `.log`). No file is created until the first write.
pub fn setLogFile(path: []const u8) error{OutOfMemory}!void {
    const gpa = session.s.gpa;
    const name = try gpa.dupeSentinel(u8, path, 0);
    if (log_file) |f| f.close(io());
    log_file = null;
    if (log_name) |n| gpa.free(n);
    log_name = name;
    assert(log_name.?.len == path.len);
}

/// The descriptor table channels 4..31 live in.
pub fn table() *ZfTable {
    return attached orelse &own;
}

/// A digital run's table takes over the channels: what `own` holds moves
/// into `files`, and its first two mcd rows are reserved.
pub fn attach(files: *ZfTable, arena: Allocator) Allocator.Error!void {
    assert(attached == null);
    if (own.slots.items.len != 0) {
        files.* = own;
        own = .{};
    }
    try files.reserve(arena, reserved_rows);
    attached = files;
}

/// The run is over: every channel it holds closes and its table empties
/// (`arena` is the run's, which grew it).
pub fn detach(files: *ZfTable, arena: Allocator) void {
    assert(attached == files);
    files.freeAll(arena, io());
    attached = null;
    freeNames();
}

/// Closes every channel this library holds and forgets the log file.
pub fn reset() void {
    assert(attached == null);
    own.freeAll(session.s.gpa, io());
    freeNames();
    if (log_file) |f| f.close(io());
    log_file = null;
}

/// §12.26 "shall open a file for writing and return a corresponding
/// multichannel descriptor number ... shall return a zero (0) on error. If the
/// file is already opened, vpi_mcd_open() shall return the descriptor number."
pub export fn vpi_mcd_open(file: [*c]const u8) c_uint {
    if (status.refused("vpi_mcd_open")) return 0;
    if (file == null) {
        status.fail("BADNAME", "vpi_mcd_open: the file name is NULL", .{});
        return 0;
    }
    const want = std.mem.span(file);
    for (names, 0..) |n, row| if (n) |name| if (std.mem.eql(u8, name, want)) return bitOfRow(row);
    const t = table();
    // IEEE 1364-2005 §27.25 "If the file is already opened": by the HDL's
    // $fopen too, whose channel the table holds without its name.
    if (hdlRow(t, want)) |row| return bitOfRow(row);
    t.reserve(session.s.gpa, reserved_rows) catch {
        status.fail("NOMEM", "vpi_mcd_open: out of memory", .{});
        return 0;
    };
    const name = session.s.gpa.dupeSentinel(u8, want, 0) catch {
        status.fail("NOMEM", "vpi_mcd_open: out of memory", .{});
        return 0;
    };
    const d = t.open(session.s.gpa, io(), want, "w", true);
    if (d == 0) {
        session.s.gpa.free(name);
        switch (t.err(0)) {
            24 => status.fail("NOCHANNEL", "vpi_mcd_open: all 28 user channels are open", .{}),
            12 => status.fail("NOMEM", "vpi_mcd_open: out of memory", .{}),
            // ponytail: the table keeps an errno, not the old Zig error name.
            else => |e| status.fail("NOOPEN", "vpi_mcd_open: cannot open `{s}`: errno {d}", .{ want, e }),
        }
        return 0;
    }
    const cd: c_uint = @intCast(d);
    const row = @ctz(cd) - 1;
    assert(row >= reserved_rows);
    assert(names[row] == null);
    names[row] = name;
    assert(@popCount(cd) == 1);
    return cd;
}

/// §12.24 "On success this routine returns a zero (0); on error it returns the
/// mcd value of the unclosed channels." The predefined three "can not be
/// closed", and a channel that is not open cannot be closed either: both come
/// back in the return value, and both are an error. IEEE 1364-2005 §27.22: it
/// "can also be used to close file descriptors that were opened using the
/// system function $fopen()".
pub export fn vpi_mcd_close(mcd: c_uint) c_uint {
    if (status.refused("vpi_mcd_close")) return mcd;
    const t = table();
    if (mcd & fd_bit != 0) {
        if (!isOpen(mcd)) {
            status.fail("NOCLOSE", "vpi_mcd_close: 0x{x} is no file descriptor $fopen opened", .{mcd});
            return mcd;
        }
        _ = t.close(io(), mcd);
        return 0;
    }
    var unclosed: c_uint = 0;
    for (0..channel_count) |i| {
        const b = bit(i);
        if (mcd & b == 0) continue;
        if (i <= reserved_rows or !isOpen(b)) {
            unclosed |= b;
            continue;
        }
        _ = t.close(io(), b);
        if (names[i - 1]) |n| session.s.gpa.free(n);
        names[i - 1] = null;
    }
    assert(unclosed & ~mcd == 0);
    if (unclosed != 0) status.fail("NOCLOSE", "vpi_mcd_close: channels 0x{x} are predefined or not open", .{unclosed});
    return unclosed;
}

/// §12.25 "the name of a file represented by a single-channel descriptor ...
/// On error, the routine shall return NULL." IEEE 1364-2005 §27.24: "The
/// channel descriptor cd could be an fd file descriptor returned from $fopen".
pub export fn vpi_mcd_name(cd: c_uint) [*c]u8 {
    if (status.refused("vpi_mcd_name")) return null;
    // A channel or fd the HDL's $fopen opened: the table keeps its path.
    const single = cd & fd_bit != 0 or (cd != 0 and cd & (cd - 1) == 0);
    if (single and namesRow(cd) == null) if (table().pathOf(cd)) |p| return copyName(p);
    if (cd & fd_bit != 0) {
        status.fail("BADMCD", "vpi_mcd_name: 0x{x} is no file descriptor $fopen opened", .{cd});
        return null;
    }
    if (cd == 0 or cd & (cd - 1) != 0) {
        status.fail("BADMCD", "vpi_mcd_name: 0x{x} is not a single-channel descriptor", .{cd});
        return null;
    }
    const i = @ctz(cd);
    const s: []const u8 = switch (i) {
        0 => "stdout",
        1 => "stderr",
        2 => log_name orelse {
            status.fail("NOLOG", "vpi_mcd_name: this host names no product log file", .{});
            return null;
        },
        else => if (i < channel_count and names[i - 1] != null) names[i - 1].? else {
            status.fail("BADMCD", "vpi_mcd_name: channel {d} is not open", .{i + 1});
            return null;
        },
    };
    return copyName(s);
}

/// `s` into §12.25's buffer, "overwritten on subsequent calls".
fn copyName(s: []const u8) [*c]u8 {
    const n = @min(s.len, name_buf.len - 1);
    @memcpy(name_buf[0..n], s[0..n]);
    name_buf[n] = 0;
    return &name_buf;
}

/// The `names` row single-channel mcd `cd` names when this library opened
/// it, or null.
fn namesRow(cd: c_uint) ?usize {
    if (cd & fd_bit != 0 or cd == 0 or cd & (cd - 1) != 0) return null;
    const i = @ctz(cd);
    if (i == 0 or i > names.len) return null;
    return if (names[i - 1] != null) i - 1 else null;
}

/// IEEE 1364-2005 §27.4: "0 if successful; nonzero if unsuccessful". Every
/// write here is unbuffered, so there is nothing to flush.
pub export fn vpi_flush() c_int {
    if (status.refused("vpi_flush")) return 1;
    return 0;
}

/// IEEE 1364-2005 §27.23: 0 when every channel `mcd` names is open (writes
/// are unbuffered, so an open channel is already flushed); nonzero and an
/// error when a user channel it names is not open.
pub export fn vpi_mcd_flush(mcd: c_uint) c_int {
    if (status.refused("vpi_mcd_flush")) return 1;
    if (mcd & fd_bit != 0) {
        status.fail("BADMCD", "vpi_mcd_flush: 0x{x} is a $fopen file descriptor, not an mcd", .{mcd});
        return 1;
    }
    for (reserved_rows + 1..channel_count) |i| {
        if (mcd & bit(i) != 0 and !isOpen(bit(i))) {
            status.fail("BADMCD", "vpi_mcd_flush: channel {d} is not open", .{i + 1});
            return 1;
        }
    }
    return 0;
}

// ---- private ----

/// Returns 1 when the startup gate refuses the variadic routine `which`, with
/// the error recorded, else 0. `varargs.c`'s wrappers cannot name a routine
/// to the comptime `status.refused`, so they pass its number: 0 vpi_printf,
/// 1 vpi_mcd_printf, 2 vpi_vprintf, 3 vpi_mcd_vprintf, anything else
/// vpi_control (vpi_sim_control too).
export fn vera_vpi_refused(which: c_int) c_int {
    assert(which >= 0);
    assert(which <= 4);
    return @intFromBool(switch (which) {
        0 => status.refused("vpi_printf"),
        1 => status.refused("vpi_mcd_printf"),
        2 => status.refused("vpi_vprintf"),
        3 => status.refused("vpi_mcd_vprintf"),
        else => status.refused("vpi_control"),
    });
}

/// The body of `varargs.c`'s vpi_printf (mcd 1 | 4: stdout and the log),
/// vpi_mcd_printf and their `v` forms, over the `text` C formatted.
/// §12.28 "shall return the number of characters printed or EOF if an error
/// occurred"; the count is of ONE expansion, however many channels receive it.
export fn vera_vpi_emit(mcd: c_uint, text: [*]const u8, len: usize) c_int {
    status.clearError();
    if (!notFd(mcd)) return EOF;
    const bytes = text[0..len];
    for (0..channel_count) |i| {
        if (mcd & bit(i) == 0) continue;
        writeChannel(i, bytes) catch |e| {
            if (e == error.NotOpen)
                status.fail("BADMCD", "vpi_mcd_printf: channel {d} is not open", .{i + 1})
            else
                status.fail("NOWRITE", "vpi_mcd_printf: write to channel {d} failed", .{i + 1});
            return EOF;
        };
    }
    assert(status.vpi_chk_error(null) == 0);
    return std.math.cast(c_int, len) orelse std.math.maxInt(c_int);
}

/// `varargs.c`'s refusal of a format it will not expand: NULL (`why` 0) or
/// holding a `%n` conversion (`why` 1). EOF, with the error recorded.
export fn vera_vpi_emit_refused(mcd: c_uint, why: c_int) c_int {
    status.clearError();
    if (!notFd(mcd)) return EOF;
    if (why == 0)
        status.fail("BADFORMAT", "vpi_printf: the format is NULL", .{})
    else
        status.fail("BADFORMAT", "vpi_printf: a %n conversion writes through a pointer; VerA refuses it", .{});
    return EOF;
}

/// Formatting into memory failed (`varargs.c`'s heap retry). EOF.
export fn vera_vpi_emit_nomem() c_int {
    status.fail("NOMEM", "vpi_printf: out of memory", .{});
    return EOF;
}

fn io() Io {
    if (session.s.state) |st| if (st.io) |i| return i;
    return Io.Threaded.global_single_threaded.io();
}

/// The open mcd row the HDL's $fopen opened by the name `path`, or null.
fn hdlRow(t: *ZfTable, path: []const u8) ?usize {
    for (reserved_rows..ZfTable.mcd_max) |row| {
        if (names[row] != null) continue;
        const p = t.pathOf(@as(i64, 1) << @intCast(row + 1)) orelse continue;
        if (std.mem.eql(u8, p, path)) return row;
    }
    return null;
}

/// The mcd of channel number `i + 1`, never the fd bit.
fn bit(i: usize) c_uint {
    assert(i < channel_count);
    return @as(c_uint, 1) << @intCast(i);
}

fn bitOfRow(row: usize) c_uint {
    return bit(row + 1);
}

/// Whether table descriptor `d` (one fd, or one mcd bit above bit 2) is open.
fn isOpen(d: c_uint) bool {
    return table().tell(d) >= 0;
}

/// IEEE 1364-2005 §27.26: vpi_mcd_printf "shall not write to" an fd.
fn notFd(mcd: c_uint) bool {
    if (mcd & fd_bit == 0) return true;
    status.fail("BADMCD", "vpi_mcd_printf: 0x{x} is a $fopen file descriptor, not an mcd", .{mcd});
    return false;
}

/// `bytes` to channel number `i + 1`: stdout and stderr unbuffered, so the
/// application's own stdio and the engine's transcript interleave by flush
/// order as old's did (// tidy: allow(unbuffered-writer) that is why).
fn writeChannel(i: usize, bytes: []const u8) error{ NotOpen, WriteFailed }!void {
    switch (i) {
        0 => Io.File.stdout().writeStreamingAll(io(), bytes) catch return error.WriteFailed,
        1 => Io.File.stderr().writeStreamingAll(io(), bytes) catch return error.WriteFailed,
        2 => if (try logFile()) |f| f.writeStreamingAll(io(), bytes) catch return error.WriteFailed,
        else => {
            if (!isOpen(bit(i))) return error.NotOpen;
            if (table().put(io(), bit(i), bytes) == 0 and bytes.len != 0) return error.WriteFailed;
        },
    }
}

/// The log file, created by the first write; null when no host named one
/// (the write is discarded, as old's).
fn logFile() error{NotOpen}!?Io.File {
    const name = log_name orelse return null;
    if (log_file == null) log_file = Io.Dir.cwd().createFile(io(), name, .{}) catch return error.NotOpen;
    return log_file.?;
}

fn freeNames() void {
    for (&names) |*n| if (n.*) |name| {
        session.s.gpa.free(name);
        n.* = null;
    };
}

extern fn vpi_mcd_printf(mcd: c_uint, format: [*:0]const u8, ...) c_int;
extern fn vpi_printf(format: ?[*:0]const u8, ...) c_int;

test "§12.24-§12.26: channel numbering from 8, reopen, the predefined three, and %n refused" {
    session.init(std.testing.allocator);
    defer reset();
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var path_buf: [Io.Dir.max_path_bytes]u8 = undefined;
    const dir = path_buf[0..try tmp.dir.realPath(std.testing.io, &path_buf)];
    const a_path = try std.testing.allocator.printSentinel("{s}/a.log", .{dir}, 0);
    defer std.testing.allocator.free(a_path);

    try std.testing.expectEqual(@as(c_uint, 0x7), vpi_mcd_close(0x7));
    try std.testing.expect(status.vpi_chk_error(null) != 0);
    const a = vpi_mcd_open(a_path.ptr);
    try std.testing.expectEqual(@as(c_uint, 8), a);
    try std.testing.expectEqual(a, vpi_mcd_open(a_path.ptr));
    try std.testing.expectEqualStrings(a_path, std.mem.span(vpi_mcd_name(a)));
    try std.testing.expectEqualStrings("stdout", std.mem.span(vpi_mcd_name(1)));
    try std.testing.expect(vpi_mcd_name(a | 1) == null);
    try std.testing.expectEqual(@as(c_int, 6), vpi_mcd_printf(a, "alpha\n"));
    try std.testing.expectEqual(@as(c_int, 5), vpi_mcd_printf(a, "%s=%d\n", "x", @as(c_int, 42)));
    var i: c_int = 0;
    try std.testing.expectEqual(EOF, vpi_mcd_printf(a, "ab%n", &i));
    try std.testing.expect(status.vpi_chk_error(null) != 0);
    try std.testing.expectEqual(@as(c_int, 0), i);
    try std.testing.expectEqual(EOF, vpi_printf(null));
    try std.testing.expectEqual(@as(c_uint, 0), vpi_mcd_close(a));
    try std.testing.expectEqual(a, vpi_mcd_close(a));
    try std.testing.expectEqual(EOF, vpi_mcd_printf(a, "x"));
    try std.testing.expectEqual(EOF, vpi_mcd_printf(fd_bit, "x"));
    try std.testing.expectEqual(@as(c_int, 1), vpi_mcd_flush(1 << 20));
    try std.testing.expectEqual(@as(c_int, 0), vpi_mcd_flush(0x7));
    var got: [32]u8 = undefined;
    try std.testing.expectEqualStrings("alpha\nx=42\n", try tmp.dir.readFile(std.testing.io, "a.log", &got));
}
