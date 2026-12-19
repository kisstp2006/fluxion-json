// SPDX-License-Identifier: MIT OR Apache-2.0

//! Where reading went wrong and why, in words a person can act on. Pass one
//! in the options of any read, and print it with `{f}` when the read fails:
//!
//! ```
//! config.json:3:14: expected ',' or '}' after an object member
//!     "volume": 0.8
//!              ^
//! ```
//!
//! Everything is held inside the struct, so it can be copied and outlives
//! both the text and the file name it describes.

const std = @import("std");
const testing = std.testing;
const c = @import("c_api");

/// The C core's `fx_json_diagnostics`, field for field, so it fills one in
/// directly.
pub const Diagnostics = extern struct {
    /// 1-based. Zero when the problem has no place in text, as when a `Value`
    /// already in memory is being converted.
    line: u32 = 0,
    column: u32 = 0,
    /// Bytes from the start of the text.
    offset: usize = 0,
    /// Whether the place is a byte of CBOR, which has no lines to show.
    binary: bool = false,

    message_len: u16 = 0,
    path_len: u16 = 0,
    file_len: u16 = 0,
    snippet_len: u16 = 0,
    caret: u16 = 0,
    message_buf: [240]u8 = undefined,
    path_buf: [240]u8 = undefined,
    file_buf: [240]u8 = undefined,
    snippet_buf: [120]u8 = undefined,

    comptime {
        std.debug.assert(@sizeOf(Diagnostics) == @sizeOf(c.fx_json_diagnostics));
        std.debug.assert(@offsetOf(Diagnostics, "snippet_buf") == @offsetOf(c.fx_json_diagnostics, "snippet_buf"));
    }

    /// What went wrong.
    pub fn message(d: *const Diagnostics) []const u8 {
        return d.message_buf[0..d.message_len];
    }

    /// Where in the document, as a JSON Pointer such as `/enemies/3/health`.
    /// Empty for the document as a whole, and for mistakes in the text itself.
    pub fn path(d: *const Diagnostics) []const u8 {
        return d.path_buf[0..d.path_len];
    }

    /// The file being read, when there was one.
    pub fn file(d: *const Diagnostics) []const u8 {
        return d.file_buf[0..d.file_len];
    }

    /// The line of text the problem is on, cut down to fit around it.
    pub fn sourceLine(d: *const Diagnostics) []const u8 {
        return d.snippet_buf[0..d.snippet_len];
    }

    pub fn format(d: Diagnostics, w: *std.Io.Writer) std.Io.Writer.Error!void {
        var buf: [c.FX_JSON_MAX_DIAGNOSTICS_TEXT]u8 = undefined;
        try w.writeAll(buf[0..c.fx_json_diagnostics_format(d.raw(), &buf)]);
    }

    pub const Location = struct {
        line: u32,
        column: u32,
    };

    /// The 1-based line and column of `offset` in `source`, counting columns in
    /// characters. It reads from the start, so it costs as much as the offset is far.
    pub fn locate(source: []const u8, offset: usize) Location {
        var at: Location = undefined;
        c.fx_json_locate(source.ptr, source.len, offset, &at.line, &at.column);
        return at;
    }

    /// Point at `offset` in `source`: line, column and the text around it.
    pub fn setPlace(d: *Diagnostics, source: []const u8, offset: usize) void {
        c.fx_json_diagnostics_place(d.raw(), source.ptr, source.len, offset);
    }

    /// Clear the place, for a problem that has none.
    pub fn setNoPlace(d: *Diagnostics) void {
        c.fx_json_diagnostics_place_nowhere(d.raw());
    }

    /// Point at a byte of CBOR.
    pub fn setByte(d: *Diagnostics, offset: usize) void {
        c.fx_json_diagnostics_place_byte(d.raw(), offset);
    }

    pub fn setMessage(d: *Diagnostics, comptime fmt: []const u8, args: anytype) void {
        var buf: [1024]u8 = undefined;
        var w: std.Io.Writer = .fixed(&buf);
        w.print(fmt, args) catch {};
        // One past the room says it did not all fit, and gets the "...".
        c.fx_json_diagnostics_set_message(d.raw(), &buf, @min(w.end, d.message_buf.len + 1));
    }

    pub fn setPath(d: *Diagnostics, text: []const u8) void {
        c.fx_json_diagnostics_set_path(d.raw(), text.ptr, text.len);
    }

    pub fn setFile(d: *Diagnostics, name: []const u8) void {
        c.fx_json_diagnostics_set_file(d.raw(), name.ptr, name.len);
    }

    /// As the C core's own struct, which it is.
    pub fn raw(d: *const Diagnostics) *c.fx_json_diagnostics {
        return @ptrCast(@constCast(d));
    }
};

fn expectPrinted(expected: []const u8, d: Diagnostics) !void {
    var buf: [1024]u8 = undefined;
    var w: std.Io.Writer = .fixed(&buf);
    try w.print("{f}", .{d});
    try testing.expectEqualStrings(expected, w.buffered());
}

test "a place in the text becomes a line, a column and a caret" {
    const source = "{\n  \"volume\": 0.8\n  \"muted\": true\n}";
    var d: Diagnostics = .{};
    d.setPlace(source, std.mem.find(u8, source, "\"muted\"").?);
    d.setMessage("expected ',' or '}}' after an object member", .{});
    try testing.expectEqual(@as(u32, 3), d.line);
    try testing.expectEqual(@as(u32, 3), d.column);
    try expectPrinted(
        \\line 3, column 3: expected ',' or '}' after an object member
        \\      "muted": true
        \\      ^
    , d);

    d.setFile("settings.json");
    d.setPath("/muted");
    try expectPrinted(
        \\settings.json:3:3: expected ',' or '}' after an object member (at /muted)
        \\      "muted": true
        \\      ^
    , d);
}

test "columns count characters, and tabs keep the caret under its place" {
    const source = "\t\"café\": x";
    var d: Diagnostics = .{};
    d.setPlace(source, std.mem.findScalar(u8, source, 'x').?);
    d.setMessage("unexpected word", .{});
    try testing.expectEqual(@as(u32, 10), d.column);
    try expectPrinted("line 1, column 10: unexpected word\n    \t\"café\": x\n    \t        ^", d);
}

test "a long line is cut down to the part around the problem" {
    var source: [4000]u8 = undefined;
    @memset(&source, 'a');
    source[3000] = '!';
    var d: Diagnostics = .{};
    d.setPlace(&source, 3000);
    try testing.expectEqual(@as(u32, 3001), d.column);
    const snippet = d.sourceLine();
    try testing.expect(snippet.len <= d.snippet_buf.len);
    try testing.expect(std.mem.startsWith(u8, snippet, "..."));
    try testing.expect(std.mem.endsWith(u8, snippet, "..."));
    try testing.expectEqual(@as(u8, '!'), snippet[d.caret]);
}

test "the end of the text is a place too" {
    const source = "[1, 2";
    var d: Diagnostics = .{};
    d.setPlace(source, source.len);
    try testing.expectEqual(@as(u32, 6), d.column);
    try testing.expectEqual(@as(u16, 5), d.caret);
}

test "a file with no place in it is named without a line" {
    var d: Diagnostics = .{};
    d.setFile("missing.json");
    d.setMessage("cannot read the file: FileNotFound", .{});
    try expectPrinted("missing.json: cannot read the file: FileNotFound", d);
}

test "a byte of CBOR is a place too, with no line to show" {
    var d: Diagnostics = .{};
    d.setByte(7);
    d.setMessage("this map ends between a key and its value", .{});
    try expectPrinted("byte 7: this map ends between a key and its value", d);

    d.setFile("level.cbor");
    d.setPath("/enemies/3");
    try expectPrinted("level.cbor: byte 7: this map ends between a key and its value (at /enemies/3)", d);

    d.setPlace("[1, x]", 4);
    try testing.expect(!d.binary);
    try testing.expectEqual(@as(u32, 5), d.column);
}

test "a message too long for its buffer ends in an ellipsis" {
    var d: Diagnostics = .{};
    d.setMessage("{s}", .{&@as([400:0]u8, @splat('x'))});
    try testing.expectEqual(d.message_buf.len, d.message().len);
    try testing.expect(std.mem.endsWith(u8, d.message(), "..."));
}

test "a copy keeps its own text" {
    var d: Diagnostics = .{};
    d.setMessage("first", .{});
    const copy = d;
    d.setMessage("second", .{});
    try testing.expectEqualStrings("first", copy.message());
}
