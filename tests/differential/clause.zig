//! A ruling's cited clause against its fixture's own: every section number
//! the ruling cites before its first `:` (`12.2.1`, `§9.6`, `A.1.3`) must be
//! a prefix, at a `.` or whole, of a section the fixture cites on a
//! `//! lrm` or `//! inherited` line (`6.3.1` matches `6.3.1:4` and
//! `6.3.1.2`). A ruling that cites none is not judged. The oracle is the
//! fixture's own citation: a ruling may not settle a fixture by a clause the
//! fixture does not test.
//! Not applied to `digital_device.rulings`: its lines rule by VAMS §7.8,
//! the contract device's own rule, not a clause of the fixture (the lead).
//!
//! Contents:
//! - `pub fn uncited(clause: []const u8, fixture: []const u8) ?[]const u8`

const std = @import("std");
const assert = std.debug.assert;

/// The first section `clause` (a ruling's text after the fixture path)
/// cites that `fixture` (its source text) does not, or null.
pub fn uncited(clause: []const u8, fixture: []const u8) ?[]const u8 {
    const head = clause[0 .. std.mem.findScalar(u8, clause, ':') orelse clause.len];
    var want = Sections{ .text = head };
    while (want.next()) |c| {
        if (!cites(fixture, c)) return c;
    }
    return null;
}

// ---- private ----

/// Whether a `//! lrm` or `//! inherited` line of `fixture` cites `c` or a
/// subsection of it.
fn cites(fixture: []const u8, c: []const u8) bool {
    var lines = std.mem.splitScalar(u8, fixture, '\n');
    while (lines.next()) |line| {
        const rest = std.mem.cutPrefix(u8, line, "//! lrm") orelse std.mem.cutPrefix(u8, line, "//! inherited") orelse continue;
        var have = Sections{ .text = rest };
        while (have.next()) |h| {
            if (std.mem.startsWith(u8, h, c) and (h.len == c.len or h[c.len] == '.')) return true;
        }
    }
    return false;
}

/// The section numbers of `text`: a run of digits and dots, after an
/// optional annex letter, that starts after a space, `(`, `,` or `§` and
/// holds a dot or follows `§` (so `1364-2005` and a page number are not).
const Sections = struct {
    text: []const u8,
    at: usize = 0,

    fn next(s: *Sections) ?[]const u8 {
        while (s.at < s.text.len) {
            const i = s.at;
            s.at += 1;
            const prev: u8 = if (i == 0) ' ' else s.text[i - 1];
            const section_sign = prev == 0xa7; // the second byte of `§`
            if (!(prev == ' ' or prev == '(' or prev == ',' or section_sign)) continue;
            var j = i;
            if (j + 1 < s.text.len and std.ascii.isUpper(s.text[j]) and s.text[j + 1] == '.') j += 1;
            if (j == i and (j >= s.text.len or !std.ascii.isDigit(s.text[j]))) continue;
            while (j < s.text.len and (std.ascii.isDigit(s.text[j]) or s.text[j] == '.')) j += 1;
            var end = j;
            while (end > i and s.text[end - 1] == '.') end -= 1;
            const tok = s.text[i..end];
            if (tok.len == 0 or !std.ascii.isDigit(tok[tok.len - 1])) continue;
            if (std.mem.findScalar(u8, tok, '.') == null and !section_sign) continue;
            assert(end <= s.text.len);
            s.at = j;
            return tok;
        }
        return null;
    }
};

test uncited {
    const fixture = "// text 12.1 here\n//! inherited IEEE 1364-2005 12.2.1 11.4\n//! lrm 6.3.1:4\n//! lrm A.1.3\n";
    try std.testing.expectEqual(null, uncited("IEEE 1364-2005 12.2.1: why", fixture));
    try std.testing.expectEqualStrings("12.1", uncited("IEEE 1364-2005 12.1: why", fixture).?);
    try std.testing.expectEqual(null, uncited("IEEE 1364-2005 §11.4 and 6.3.1: why", fixture));
    try std.testing.expectEqual(null, uncited("VAMS-2023 §6.3: why", fixture));
    try std.testing.expectEqualStrings("6.3.2", uncited("VAMS-2023 §6.3.2: why", fixture).?);
    try std.testing.expectEqual(null, uncited("annex A.1: a prefix", fixture));
    try std.testing.expectEqual(null, uncited("build remark: no section", fixture));
    try std.testing.expectEqualStrings("12.2", uncited("§12.2: a prefix that is not one", "//! lrm 12.22\n").?);
}
