// SPDX-License-Identifier: MIT OR Apache-2.0

//! JSON written a piece at a time into a `std.Io.Writer`, as text or as
//! CBOR.
//!
//! ```zig
//! var writer: json.Writer = .init(out, .{ .indent = 2 });
//! try writer.beginObject();
//! try writer.field("name", "Ada");
//! try writer.key("scores");
//! try writer.write(&[_]u32{ 90, 85 });
//! try writer.endObject();
//! ```
//!
//! Indented output is laid out, not just broken into lines: an object or an
//! array that fits on one line stays on one, `"position": { "x": 1.0, "y": 2.0 }`,
//! and a long list of plain values is wrapped at the line width instead of
//! taking a line for every number.

const std = @import("std");
const assert = std.debug.assert;
const testing = std.testing;

const c = @import("c_api");
const number = @import("number.zig");
const Number = number.Number;
const value_mod = @import("value.zig");
const Value = value_mod.Value;
const Builder = value_mod.Builder;
const encode = @import("encode.zig");
const Reader = @import("Reader.zig");

const Writer = @This();

pub const Format = Reader.Format;

pub const Options = struct {
    /// `.cbor` writes CBOR (RFC 8949) rather than text: the same values in
    /// fewer bytes. The layout options do not apply to it; `sort_keys`,
    /// `skip_nulls`, `skip_defaults` and `non_finite` do.
    format: Format = .json,
    /// Spaces for each level of nesting. 0 writes everything on one line and
    /// without spaces, as `JSON.stringify` does without its third argument.
    indent: u8 = 0,
    /// Indent with a tab for each level rather than spaces. Takes effect
    /// when `indent` is not 0.
    use_tabs: bool = false,
    /// With `indent`, an object or array that fits in this many columns
    /// stays on one line, and a list of plain values too long for one line is
    /// wrapped at it. 0 puts every item on its own line, as JavaScript does.
    /// At most 240.
    line_width: u16 = 80,
    /// Write every object's members in alphabetical order, as Python's
    /// `sort_keys` does. A Zig hash map has no order of its own and is
    /// always written sorted.
    sort_keys: bool = false,
    /// Write every character past ASCII as a `\u` escape.
    escape_unicode: bool = false,
    /// Leave out struct fields that are `null`.
    skip_nulls: bool = false,
    /// Leave out struct fields that hold their default value, so a settings
    /// file lists only what was changed.
    skip_defaults: bool = false,
    /// What NaN and infinity become, since JSON has no number for them. In
    /// CBOR, `.literal` writes them as the floats they are.
    non_finite: NonFinite = .null,
};

pub const NonFinite = enum {
    /// `null`, as JavaScript writes them.
    null,
    /// `NaN`, `Infinity` and `-Infinity`, as JSON5 and Python write them.
    literal,
    /// Refuse with `error.NonFiniteNumber`.
    fail,
};

pub const Error = error{ WriteFailed, OutOfMemory, TooDeep, NonFiniteNumber };

options: Options,
target: union(enum) { out: *std.Io.Writer, tree: *Builder },
/// How many objects and arrays a tree being built has open.
depth: u16 = 0,
/// Text and CBOR are written by the C core into `sink`, which is `out`'s
/// buffer.
core: c.fx_json_writer = undefined,
sink: c.fx_json_sink = undefined,

pub fn init(out: *std.Io.Writer, options: Options) Writer {
    var w: Writer = .{ .options = options, .target = .{ .out = out } };
    c.fx_json_writer_init(&w.core, &w.sink, &.{
        .format = @intFromEnum(options.format),
        .indent = options.indent,
        .use_tabs = @intFromBool(options.use_tabs),
        .escape_unicode = @intFromBool(options.escape_unicode),
        .non_finite = @intFromEnum(options.non_finite),
        .line_width = options.line_width,
    });
    return w;
}

/// A writer that builds a `Value` tree rather than text.
pub fn initTree(builder: *Builder) Writer {
    return .{ .options = .{}, .target = .{ .tree = builder } };
}

pub fn beginObject(w: *Writer) Error!void {
    return w.open(true);
}

pub fn endObject(w: *Writer) Error!void {
    assert(w.target == .tree or (w.inObject() and w.core.awaiting_value == 0));
    return w.close(c.fx_json_write_end_object);
}

pub fn beginArray(w: *Writer) Error!void {
    return w.open(false);
}

pub fn endArray(w: *Writer) Error!void {
    assert(w.target == .tree or (w.core.depth > 0 and !w.inObject()));
    return w.close(c.fx_json_write_end_array);
}

/// The name of the next object member. Its value comes next.
pub fn key(w: *Writer, name: []const u8) Error!void {
    assert(w.target == .tree or (w.inObject() and w.core.awaiting_value == 0));
    switch (w.target) {
        .tree => |b| try b.key(name),
        .out => try w.call(c.fx_json_write_key, .{ name.ptr, name.len }),
    }
}

/// Any value: a `Value`, or a Zig value of any type JSON can hold. See
/// `json.stringify` for how each type is written.
pub fn write(w: *Writer, value: anytype) Error!void {
    return encode.write(w, value);
}

/// A key and its value.
pub fn field(w: *Writer, name: []const u8, value: anytype) Error!void {
    try w.key(name);
    try w.write(value);
}

pub fn writeNull(w: *Writer) Error!void {
    w.expectValue();
    switch (w.target) {
        .tree => |b| try b.add(.null),
        .out => try w.call(c.fx_json_write_null, .{}),
    }
}

pub fn writeBool(w: *Writer, b: bool) Error!void {
    w.expectValue();
    switch (w.target) {
        .tree => |builder| try builder.add(.{ .bool = b }),
        .out => try w.call(c.fx_json_write_bool, .{b}),
    }
}

pub fn writeString(w: *Writer, s: []const u8) Error!void {
    w.expectValue();
    switch (w.target) {
        .tree => |b| try b.string(s),
        .out => try w.call(c.fx_json_write_string, .{ s.ptr, s.len }),
    }
}

/// A string written a part at a time, for one too long to hold whole - a
/// file's base64, say - between `beginString` and `endString`, with nothing
/// else written in between. A part may end inside a character; the next part
/// brings the rest of it. Indented output cannot measure such a string, so
/// the object or array it is in gets a line for each member or item.
pub fn beginString(w: *Writer) Error!void {
    w.expectValue();
    if (w.target == .out) try w.call(c.fx_json_write_begin_string, .{});
}

pub fn writeStringPart(w: *Writer, part: []const u8) Error!void {
    assert(w.target == .tree or w.core.in_string != 0);
    switch (w.target) {
        .tree => |b| try b.stringPart(part),
        .out => try w.call(c.fx_json_write_string_part, .{ part.ptr, part.len }),
    }
}

pub fn endString(w: *Writer) Error!void {
    assert(w.target == .tree or w.core.in_string != 0);
    switch (w.target) {
        .tree => |b| try b.endString(),
        .out => try w.call(c.fx_json_write_end_string, .{}),
    }
}

/// An integer of any width, written in full. In CBOR one past what it holds,
/// -2^64 to 2^64 - 1, is written as a float, as a tree holds one past i64.
pub fn writeInt(w: *Writer, value: anytype) Error!void {
    w.expectValue();
    const T = @TypeOf(value);
    if (w.target == .tree) return w.target.tree.add(if (std.math.cast(i64, value)) |i| .{ .int = i } else .{ .float = @floatFromInt(value) });
    if (T == comptime_int) return w.writeInt(@as(std.math.IntFittingRange(value, value), value));
    if (@typeInfo(T).int.bits <= 64) {
        return if (@typeInfo(T).int.signedness == .signed) w.call(c.fx_json_write_i64, .{value}) else w.call(c.fx_json_write_u64, .{value});
    }
    if (std.math.cast(u128, @abs(value))) |magnitude|
        return w.call(c.fx_json_write_int128, .{ value < 0, @as(u64, @truncate(magnitude)), @as(u64, @intCast(magnitude >> 64)) });
    if (w.options.format == .cbor) return w.writeFloat(@as(f64, @floatFromInt(value)));
    var buf: [number.maxIntLen(T)]u8 = undefined;
    const digits = number.formatInt(&buf, value);
    return w.call(c.fx_json_write_raw_number, .{ digits.ptr, digits.len });
}

/// A float of any width, in the fewest digits that read back as it - or in
/// CBOR, the fewest bytes.
pub fn writeFloat(w: *Writer, value: anytype) Error!void {
    w.expectValue();
    const T = @TypeOf(value);
    if (w.target == .tree) return w.target.tree.add(.{ .float = faithful(value) });
    switch (T) {
        f64, comptime_float => return w.call(c.fx_json_write_f64, .{value}),
        f32 => return w.call(c.fx_json_write_f32, .{value}),
        f16 => return w.call(c.fx_json_write_f16, .{@as(u16, @bitCast(value))}),
        else => {},
    }
    // Wider than a double: finite, it is written in its own digits, or in
    // CBOR as the double nearest it even when that is an infinity.
    if (!std.math.isFinite(value)) return w.call(c.fx_json_write_f64, .{@as(f64, @floatCast(value))});
    if (w.options.format == .cbor) {
        w.core.options.non_finite = c.FX_JSON_NON_FINITE_LITERAL;
        defer w.core.options.non_finite = @intFromEnum(w.options.non_finite);
        return w.call(c.fx_json_write_f64, .{@as(f64, @floatCast(value))});
    }
    var buf: [number.max_float_len]u8 = undefined;
    const text = number.formatFloat(&buf, value);
    return w.call(c.fx_json_write_raw_number, .{ text.ptr, text.len });
}

/// A number from a `Reader`, as it was written if that is valid JSON, and
/// converted if it is JSON5 that JSON would not accept.
pub fn writeNumber(w: *Writer, n: Number) Error!void {
    w.expectValue();
    if (w.target == .tree) return w.target.tree.add(value_mod.numberValue(n));
    if (w.options.format == .json and number.isJson(n.text)) return w.call(c.fx_json_write_raw_number, .{ n.text.ptr, n.text.len });
    if (n.isInteger()) {
        if (n.asInt(i128)) |i| return w.writeInt(i);
    }
    return w.writeFloat(n.asFloat(f64));
}

/// A float of any width as the f64 nearest its shortest decimal form, so an
/// f32 0.1 becomes the f64 0.1 and not 0.10000000149011612.
fn faithful(value: anytype) f64 {
    const T = @TypeOf(value);
    if (T == f64 or T == comptime_float) return value;
    if (@bitSizeOf(T) > 64 or !std.math.isFinite(value)) return @floatCast(value);
    var buf: [number.max_float_len]u8 = undefined;
    return (Number{ .text = number.formatFloat(&buf, value) }).asFloat(f64);
}

fn open(w: *Writer, comptime is_object: bool) Error!void {
    w.expectValue();
    switch (w.target) {
        .tree => |b| {
            if (w.depth >= Reader.max_depth_limit) return error.TooDeep;
            try b.begin(is_object, 0);
            w.depth += 1;
        },
        .out => try w.call(if (is_object) c.fx_json_write_begin_object else c.fx_json_write_begin_array, .{}),
    }
}

fn close(w: *Writer, comptime end: anytype) Error!void {
    switch (w.target) {
        .tree => |b| {
            b.end() catch |err| switch (err) {
                error.OutOfMemory => return error.OutOfMemory,
                error.DuplicateKey => unreachable,
            };
            w.depth -= 1;
        },
        .out => try w.call(end, .{}),
    }
}

/// Where a value may go: anywhere but straight into an object, where a key
/// comes first, or into a string being written in parts. Checked in debug
/// builds of text and CBOR; a tree is only ever built by this library.
fn expectValue(w: *const Writer) void {
    assert(w.target == .tree or (w.core.in_string == 0 and (!w.inObject() or w.core.awaiting_value != 0)));
}

fn inObject(w: *const Writer) bool {
    const depth = w.core.depth;
    if (depth == 0) return false;
    return w.core.objects[(depth - 1) / 64] >> @intCast((depth - 1) % 64) & 1 != 0;
}

/// Call the C writer with `out`'s buffer as its room, and take back what it
/// wrote there.
fn call(w: *Writer, comptime f: anytype, args: anytype) Error!void {
    const out = w.target.out;
    w.sink = .{ .buffer = out.buffer.ptr, .end = out.end, .capacity = out.buffer.len, .write = drain, .context = out };
    w.core.sink = &w.sink;
    const status = @call(.auto, f, .{&w.core} ++ args);
    out.end = w.sink.end;
    return switch (status) {
        c.FX_JSON_OK => {},
        c.FX_JSON_WRITE_FAILED => error.WriteFailed,
        c.FX_JSON_TOO_DEEP => error.TooDeep,
        c.FX_JSON_NON_FINITE_NUMBER => error.NonFiniteNumber,
        else => error.OutOfMemory,
    };
}

/// More than the buffer has room for: through `out` itself, which drains.
pub fn drain(sink: [*c]c.fx_json_sink, bytes: [*c]const u8, len: usize) callconv(.c) c_int {
    const s = &sink[0];
    const out: *std.Io.Writer = @ptrCast(@alignCast(s.context));
    out.end = s.end;
    defer s.* = .{ .buffer = out.buffer.ptr, .end = out.end, .capacity = out.buffer.len, .write = drain, .context = out };
    out.writeAll(bytes[0..len]) catch return 1;
    return 0;
}

const hex = @import("core_test.zig").hex;

fn expectWritten(options: Options, expected: []const u8, comptime build: fn (*Writer) Error!void) !void {
    var buf: [4096]u8 = undefined;
    var out: std.Io.Writer = .fixed(&buf);
    var writer: Writer = .init(&out, options);
    try build(&writer);
    try testing.expectEqualStrings(expected, out.buffered());
}

fn sample(w: *Writer) Error!void {
    try w.beginObject();
    try w.key("name");
    try w.writeString("Ada");
    try w.key("pos");
    try w.beginObject();
    try w.key("x");
    try w.writeFloat(@as(f32, 1.5));
    try w.key("y");
    try w.writeFloat(@as(f32, -2));
    try w.endObject();
    try w.key("tags");
    try w.beginArray();
    try w.endArray();
    try w.key("inventory");
    try w.beginArray();
    try w.beginObject();
    try w.key("item");
    try w.writeString("sword");
    try w.key("count");
    try w.writeInt(@as(u8, 1));
    try w.endObject();
    try w.writeNull();
    try w.endArray();
    try w.key("alive");
    try w.writeBool(true);
    try w.endObject();
}

test "compact output has no spaces at all" {
    try expectWritten(.{},
        \\{"name":"Ada","pos":{"x":1.5,"y":-2.0},"tags":[],"inventory":[{"item":"sword","count":1},null],"alive":true}
    , sample);
}

test "indented output keeps on one line whatever fits there" {
    try expectWritten(.{ .indent = 2 },
        \\{
        \\  "name": "Ada",
        \\  "pos": { "x": 1.5, "y": -2.0 },
        \\  "tags": [],
        \\  "inventory": [{ "item": "sword", "count": 1 }, null],
        \\  "alive": true
        \\}
    , sample);
    try expectWritten(.{ .indent = 2, .line_width = 140 },
        \\{ "name": "Ada", "pos": { "x": 1.5, "y": -2.0 }, "tags": [], "inventory": [{ "item": "sword", "count": 1 }, null], "alive": true }
    , sample);
}

test "a line width of zero puts every item on its own line, as JavaScript does" {
    try expectWritten(.{ .indent = 4, .line_width = 0 },
        \\{
        \\    "name": "Ada",
        \\    "pos": {
        \\        "x": 1.5,
        \\        "y": -2.0
        \\    },
        \\    "tags": [],
        \\    "inventory": [
        \\        {
        \\            "item": "sword",
        \\            "count": 1
        \\        },
        \\        null
        \\    ],
        \\    "alive": true
        \\}
    , sample);
}

test "tabs indent a level each" {
    try expectWritten(.{ .indent = 1, .use_tabs = true, .line_width = 0 }, "[\n\t[\n\t\t1\n\t]\n]", struct {
        fn build(w: *Writer) Error!void {
            try w.beginArray();
            try w.beginArray();
            try w.writeInt(@as(u8, 1));
            try w.endArray();
            try w.endArray();
        }
    }.build);
}

test "a long list of numbers is wrapped at the line width" {
    try expectWritten(.{ .indent = 2, .line_width = 40 },
        \\{
        \\  "tiles": [
        \\    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
        \\    11, 12, 13, 14, 15, 16, 17, 18, 19
        \\  ],
        \\  "rows": [[0, 1], [2, 3]]
        \\}
    , struct {
        fn build(w: *Writer) Error!void {
            try w.beginObject();
            try w.key("tiles");
            try w.beginArray();
            for (0..20) |i| try w.writeInt(i);
            try w.endArray();
            try w.key("rows");
            try w.beginArray();
            for (0..2) |row| {
                try w.beginArray();
                try w.writeInt(row * 2);
                try w.writeInt(row * 2 + 1);
                try w.endArray();
            }
            try w.endArray();
            try w.endObject();
        }
    }.build);
}

test "an object too wide for one line gets a line per member" {
    try expectWritten(.{ .indent = 2, .line_width = 30 },
        \\{
        \\  "name": "Ada Lovelace",
        \\  "title": "Countess"
        \\}
    , struct {
        fn build(w: *Writer) Error!void {
            try w.beginObject();
            try w.field("name", "Ada Lovelace");
            try w.field("title", "Countess");
            try w.endObject();
        }
    }.build);
}

test "a container that does not fit is opened out, and what is inside it gets its own chance" {
    try expectWritten(.{ .indent = 2, .line_width = 12 },
        \\[
        \\  1,
        \\  "two",
        \\  [3],
        \\  4
        \\]
    , struct {
        fn build(w: *Writer) Error!void {
            try w.beginArray();
            try w.writeInt(@as(u8, 1));
            try w.writeString("two");
            try w.beginArray();
            try w.writeInt(@as(u8, 3));
            try w.endArray();
            try w.writeInt(@as(u8, 4));
            try w.endArray();
        }
    }.build);
    try expectWritten(.{ .indent = 2, .line_width = 40 },
        \\[
        \\  { "type": "tree", "at": [3, 4] },
        \\  {
        \\    "type": "rock",
        \\    "at": [5, 6],
        \\    "tags": ["heavy", "grey", "old"]
        \\  },
        \\  { "type": "bush", "at": [7, 8] }
        \\]
    , struct {
        fn build(w: *Writer) Error!void {
            try w.beginArray();
            try w.write(.{ .type = "tree", .at = .{ 3, 4 } });
            try w.write(.{ .type = "rock", .at = .{ 5, 6 }, .tags = .{ "heavy", "grey", "old" } });
            try w.write(.{ .type = "bush", .at = .{ 7, 8 } });
            try w.endArray();
        }
    }.build);
}

test "non-finite floats follow the option" {
    const build = struct {
        fn build(w: *Writer) Error!void {
            try w.beginArray();
            try w.writeFloat(std.math.nan(f64));
            try w.writeFloat(-std.math.inf(f32));
            try w.endArray();
        }
    }.build;
    try expectWritten(.{}, "[null,null]", build);
    try expectWritten(.{ .non_finite = .literal }, "[NaN,-Infinity]", build);
    try testing.expectError(error.NonFiniteNumber, expectWritten(.{ .non_finite = .fail }, "", build));
}

test "keys and strings are escaped, and ASCII-only output escapes the rest" {
    const build = struct {
        fn build(w: *Writer) Error!void {
            try w.beginObject();
            try w.field("naïve \"key\"", "line\nbreak ✓");
            try w.endObject();
        }
    }.build;
    try expectWritten(.{}, "{\"naïve \\\"key\\\"\":\"line\\nbreak ✓\"}", build);
    try expectWritten(.{ .escape_unicode = true }, "{\"na\\u00efve \\\"key\\\"\":\"line\\nbreak \\u2713\"}", build);
}

test "numbers from a JSON5 reader come out as JSON" {
    const build = struct {
        fn build(w: *Writer) Error!void {
            try w.beginArray();
            for ([_][]const u8{ "1.50", "-0", "1e2", "0x1F", "+3", ".5", "5.", "-Infinity" }) |text| {
                try w.writeNumber(.{ .text = text });
            }
            try w.endArray();
        }
    }.build;
    try expectWritten(.{}, "[1.50,-0,1e2,31,3,0.5,5.0,null]", build);
}

test "integers of any width are written in full" {
    try expectWritten(.{}, "[340282366920938463463374607431768211455,-170141183460469231731687303715884105728]", struct {
        fn build(w: *Writer) Error!void {
            try w.beginArray();
            try w.writeInt(@as(u128, std.math.maxInt(u128)));
            try w.writeInt(@as(i128, std.math.minInt(i128)));
            try w.endArray();
        }
    }.build);
}

test "strings too long to hold back are written straight out" {
    var long: [400]u8 = undefined;
    @memset(&long, 'x');
    var buf: [1024]u8 = undefined;
    var out: std.Io.Writer = .fixed(&buf);
    var writer: Writer = .init(&out, .{ .indent = 2 });
    try writer.beginObject();
    try writer.field("short", 1);
    try writer.field(&long, @as([]const u8, &long));
    try writer.endObject();
    const text = out.buffered();
    try testing.expect(std.mem.startsWith(u8, text, "{\n  \"short\": 1,\n  \"xxx"));
    try testing.expect(std.mem.endsWith(u8, text, "xxx\"\n}"));
}

fn expectCbor(options: Options, comptime expected_hex: []const u8, comptime build: fn (*Writer) Error!void) !void {
    var buf: [4096]u8 = undefined;
    var out: std.Io.Writer = .fixed(&buf);
    var with_cbor = options;
    with_cbor.format = .cbor;
    var writer: Writer = .init(&out, with_cbor);
    try build(&writer);
    try testing.expectEqualSlices(u8, &hex(expected_hex), out.buffered());
}

test "CBOR is the same values in binary, after the tag that says it is CBOR" {
    const expected = "d9d9f7 bf 646e616d65 63416461 63706f73 bf 6178 f93e00 6179 f9c000 ff 6474616773 9fff" ++
        " 69696e76656e746f7279 9f bf 646974656d 6573776f7264 65636f756e74 01 ff f6 ff 65616c697665 f5 ff";
    try expectCbor(.{}, expected, sample);
    try expectCbor(.{ .indent = 2, .line_width = 20 }, expected, sample);
}

test "non-finite floats in CBOR follow the option, and are floats when literal" {
    const build = struct {
        fn build(w: *Writer) Error!void {
            try w.beginArray();
            try w.writeFloat(std.math.nan(f64));
            try w.writeFloat(-std.math.inf(f32));
            try w.endArray();
        }
    }.build;
    try expectCbor(.{}, "d9d9f7 9f f6 f6 ff", build);
    try expectCbor(.{ .non_finite = .literal }, "d9d9f7 9f f97e00 f9fc00 ff", build);
    try testing.expectError(error.NonFiniteNumber, expectCbor(.{ .non_finite = .fail }, "", build));
}

test "an integer past what CBOR holds is written as the float nearest it" {
    try expectCbor(.{}, "d9d9f7 9f 1bffffffffffffffff 3bffffffffffffffff fb47f0000000000000 faff000000 ff", struct {
        fn build(w: *Writer) Error!void {
            try w.beginArray();
            try w.writeInt(@as(u64, std.math.maxInt(u64)));
            try w.writeInt(@as(i128, -18446744073709551616));
            try w.writeInt(@as(u128, std.math.maxInt(u128)));
            try w.writeInt(@as(i128, std.math.minInt(i128)));
            try w.endArray();
        }
    }.build);
}

test "numbers from a reader keep their kind in CBOR" {
    try expectCbor(.{}, "d9d9f7 9f f93e00 00 181f f95640 1bffffffffffffffff fa5f800000 f6 ff", struct {
        fn build(w: *Writer) Error!void {
            try w.beginArray();
            for ([_][]const u8{ "1.50", "-0", "0x1F", "1e2", "18446744073709551615", "18446744073709551616", "-Infinity" }) |text| {
                try w.writeNumber(.{ .text = text });
            }
            try w.endArray();
        }
    }.build);
}

fn writeInParts(w: *Writer, parts: []const []const u8) Error!void {
    try w.beginString();
    for (parts) |part| try w.writeStringPart(part);
    try w.endString();
}

fn expectSameText(options: Options, text: []const u8, parts: []const []const u8) !void {
    var whole_buf: [2048]u8 = undefined;
    var whole: std.Io.Writer = .fixed(&whole_buf);
    var at_once: Writer = .init(&whole, options);
    try at_once.writeString(text);
    var parts_buf: [2048]u8 = undefined;
    var in_parts: std.Io.Writer = .fixed(&parts_buf);
    var piecewise: Writer = .init(&in_parts, options);
    try writeInParts(&piecewise, parts);
    try testing.expectEqualStrings(whole.buffered(), in_parts.buffered());
}

fn expectSameCbor(text: []const u8, parts: []const []const u8) !void {
    var whole_buf: [1024]u8 = undefined;
    var whole: std.Io.Writer = .fixed(&whole_buf);
    var at_once: Writer = .init(&whole, .{ .format = .cbor });
    try at_once.writeString(text);
    var parts_buf: [1024]u8 = undefined;
    var in_parts: std.Io.Writer = .fixed(&parts_buf);
    var piecewise: Writer = .init(&in_parts, .{ .format = .cbor });
    try writeInParts(&piecewise, parts);

    var expected: Reader = .init(testing.allocator, whole.buffered(), .{});
    defer expected.deinit();
    var actual: Reader = .init(testing.allocator, in_parts.buffered(), .{});
    defer actual.deinit();
    try testing.expectEqualStrings((try expected.next()).?.string, (try actual.next()).?.string);
    try testing.expectEqual(null, try actual.next());
}

fn expectSameTree(text: []const u8, parts: []const []const u8) !void {
    var arena: std.heap.ArenaAllocator = .init(testing.allocator);
    defer arena.deinit();
    var builder: Builder = .{ .arena = &arena };
    defer builder.deinit();
    var writer: Writer = .initTree(&builder);
    try writeInParts(&writer, parts);
    try testing.expectEqualStrings(text, builder.root.?.string);
}

test "a string written in parts is the string written whole, wherever it is cut" {
    const pieces = [_][]const u8{ "a", " ", "é", "中", "😀", "\"", "\\", "\n", "\x01", "\xff", "\xe4", "\xed\xa0\x80", "\xf0\x9f" };
    var prng: std.Random.DefaultPrng = .init(0x5eed_0f_9a47);
    const random = prng.random();
    var text_buf: [256]u8 = undefined;
    var cuts: [12]usize = undefined;
    var parts: [cuts.len + 1][]const u8 = undefined;
    for (0..2000) |_| {
        var len: usize = 0;
        for (0..random.uintLessThan(usize, 48)) |_| {
            const piece = pieces[random.uintLessThan(usize, pieces.len)];
            if (len + piece.len > text_buf.len) break;
            @memcpy(text_buf[len..][0..piece.len], piece);
            len += piece.len;
        }
        const text = text_buf[0..len];
        const count = random.uintAtMost(usize, cuts.len);
        for (cuts[0..count]) |*cut| cut.* = random.uintAtMost(usize, len);
        std.mem.sort(usize, cuts[0..count], {}, std.sort.asc(usize));
        var from: usize = 0;
        for (cuts[0..count], 0..) |cut, i| {
            parts[i] = text[from..cut];
            from = cut;
        }
        parts[count] = text[from..];

        for ([_]Options{ .{}, .{ .escape_unicode = true }, .{ .indent = 2 } }) |options| {
            try expectSameText(options, text, parts[0 .. count + 1]);
        }
        try expectSameCbor(text, parts[0 .. count + 1]);
        try expectSameTree(text, parts[0 .. count + 1]);
    }
}

test "a string written in parts in CBOR is text of unknown length, cut between characters" {
    try expectCbor(.{}, "d9d9f7 7f 6161 62c3a9 63e4b8ad ff", struct {
        fn build(w: *Writer) Error!void {
            try writeInParts(w, &.{ "", "a", "\xc3", "", "\xa9\xe4", "\xb8", "\xad" });
        }
    }.build);
}

test "a string written in parts takes its place among the others, in text and in a tree" {
    const build = struct {
        fn build(w: *Writer) Error!void {
            try w.beginArray();
            try writeInParts(w, &.{ "a", "b" });
            try w.writeInt(@as(u8, 1));
            try writeInParts(w, &.{ "e", "f" });
            try w.beginObject();
            try w.key("k");
            try writeInParts(w, &.{ "c", "d" });
            try w.field("n", 2);
            try w.endObject();
            try w.endArray();
        }
    }.build;
    const expected = "[\"ab\",1,\"ef\",{\"k\":\"cd\",\"n\":2}]";
    try expectWritten(.{}, expected, build);

    var arena: std.heap.ArenaAllocator = .init(testing.allocator);
    defer arena.deinit();
    var builder: Builder = .{ .arena = &arena };
    defer builder.deinit();
    var tree: Writer = .initTree(&builder);
    try build(&tree);
    var buf: [64]u8 = undefined;
    var out: std.Io.Writer = .fixed(&buf);
    var again: Writer = .init(&out, .{});
    try again.write(builder.root.?);
    try testing.expectEqualStrings(expected, out.buffered());
}

test "in indented output a string written in parts opens out what it is in" {
    try expectWritten(.{ .indent = 2 },
        \\{
        \\  "name": "Ada",
        \\  "data": "aGk=",
        \\  "pos": { "x": 1, "y": 2 },
        \\  "list": [
        \\    1, 2,
        \\    "x", 3
        \\  ]
        \\}
    , struct {
        fn build(w: *Writer) Error!void {
            try w.beginObject();
            try w.field("name", "Ada");
            try w.key("data");
            try writeInParts(w, &.{ "aG", "k=" });
            try w.field("pos", .{ .x = 1, .y = 2 });
            try w.key("list");
            try w.beginArray();
            try w.writeInt(@as(u8, 1));
            try w.writeInt(@as(u8, 2));
            try writeInParts(w, &.{"x"});
            try w.writeInt(@as(u8, 3));
            try w.endArray();
            try w.endObject();
        }
    }.build);
    try expectWritten(.{ .indent = 2 },
        \\{
        \\  "a": {
        \\    "b": "xy"
        \\  }
        \\}
    , struct {
        fn build(w: *Writer) Error!void {
            try w.beginObject();
            try w.key("a");
            try w.beginObject();
            try w.key("b");
            try writeInParts(w, &.{ "x", "y" });
            try w.endObject();
            try w.endObject();
        }
    }.build);
    try expectWritten(.{ .indent = 2, .line_width = 24 },
        \\{
        \\  "outer": {
        \\    "inner": {
        \\      "data": "0123456789abcdef"
        \\    }
        \\  },
        \\  "list": [
        \\    1,
        \\    "0123456789abcde",
        \\    2
        \\  ]
        \\}
    , struct {
        fn build(w: *Writer) Error!void {
            try w.beginObject();
            try w.key("outer");
            try w.beginObject();
            try w.key("inner");
            try w.beginObject();
            try w.key("data");
            try writeInParts(w, &.{ "01234567", "89abcdef" });
            try w.endObject();
            try w.endObject();
            try w.key("list");
            try w.beginArray();
            try w.writeInt(@as(u8, 1));
            try writeInParts(w, &.{ "0123456789", "abcde" });
            try w.writeInt(@as(u8, 2));
            try w.endArray();
            try w.endObject();
        }
    }.build);
}
