// SPDX-License-Identifier: MIT OR Apache-2.0

//! JSON one token at a time, from text, from CBOR, or from a `Value` already
//! in memory, with the same calls every way.
//!
//! ```zig
//! var reader: json.Reader = .init(gpa, text, .{});
//! defer reader.deinit();
//! while (try reader.next()) |token| switch (token) {
//!     .key => |name| std.debug.print("{s}: ", .{name}),
//!     .number => |n| total += n.asFloat(f64),
//!     else => {},
//! };
//! ```

const std = @import("std");
const Allocator = std.mem.Allocator;
const testing = std.testing;

const c = @import("c_api");
const Diagnostics = @import("Diagnostics.zig").Diagnostics;
const number = @import("number.zig");
const Number = number.Number;
const Value = @import("value.zig").Value;

const Reader = @This();

/// What the bytes are.
pub const Format = enum {
    /// JSON text, in the syntax `syntax` names.
    json,
    /// CBOR (RFC 8949): the same values in binary. Maps with text keys are
    /// objects, byte strings are base64url text as RFC 8949 converts them,
    /// and tags are passed over to what they tag.
    cbor,
};

pub const Syntax = enum {
    /// RFC 8259 and nothing more: what every other program accepts.
    json,
    /// Also `//` and `/* */` comments and trailing commas, as in VS Code's
    /// settings files.
    jsonc,
    /// All of JSON5: what jsonc allows, and unquoted keys, 'single quotes',
    /// hex, `.5` and `5.`, a leading `+`, `Infinity` and `NaN`, and strings
    /// continued across lines with a backslash.
    json5,
};

pub const Options = struct {
    syntax: Syntax = .json,
    /// JSON text or CBOR. Null tells them apart by the CBOR self-described
    /// tag, which the `Writer` puts at the start of all it writes as CBOR;
    /// CBOR from elsewhere, without one, has to be named.
    format: ?Format = null,
    /// Nesting deeper than this is refused with `error.TooDeep` instead of
    /// being followed. At most `max_depth_limit`.
    max_depth: u16 = 512,
    diagnostics: ?*Diagnostics = null,
};

pub const max_depth_limit = 1024;

/// What reading CBOR keeps for its open maps and arrays, at the deepest
/// nesting there can be: room enough for a fixed buffer to read with.
pub const CborFrames = [max_depth_limit]c.fx_json_cbor_frame;

pub const Token = union(enum) {
    object_begin,
    object_end,
    array_begin,
    array_end,
    /// An object member's name, escapes decoded. Valid until the next call.
    key: []const u8,
    /// Escapes decoded. Valid until the next call.
    string: []const u8,
    number: Number,
    bool: bool,
    null,
};

pub const Kind = std.meta.Tag(Token);

pub const Error = error{ SyntaxError, TooDeep, OutOfMemory };

pub const Location = Diagnostics.Location;


gpa: Allocator,
diagnostics: ?*Diagnostics,
max_depth: u16,
/// How many objects and arrays are open.
depth: u16 = 0,
input: []const u8 = "",
/// Where the last token read or peeked begins in `input`.
token_start: usize = 0,
/// Set when walking a `Value`; text and CBOR are read by the C core.
tree: ?Tree = null,
core: c.fx_json_reader = undefined,

/// Read `input`. `gpa` holds strings whose escapes had to be decoded - and
/// for CBOR, what each open map and array has left in it - and nothing else.
pub fn init(gpa: Allocator, input: []const u8, options: Options) Reader {
    var r: Reader = .{
        .gpa = gpa,
        .diagnostics = options.diagnostics,
        .max_depth = @min(options.max_depth, max_depth_limit),
        .input = input,
    };
    const o: c.fx_json_reader_options = .{
        .syntax = @intFromEnum(options.syntax),
        .format = if (options.format) |f| @intFromEnum(f) else c.FX_JSON_FORMAT_AUTO,
        .max_depth = options.max_depth,
        .diagnostics = if (options.diagnostics) |d| d.raw() else null,
    };
    c.fx_json_reader_init(&r.core, input.ptr, input.len, &o, reallocBytes, null);
    return r;
}

/// Walk `value` as if it had been read from text. Only `max_depth` and
/// `diagnostics` of the options apply.
pub fn initValue(gpa: Allocator, value: Value, options: Options) Reader {
    return .{
        .gpa = gpa,
        .diagnostics = options.diagnostics,
        .max_depth = @min(options.max_depth, max_depth_limit),
        .tree = .{ .root = value },
    };
}

pub fn deinit(r: *Reader) void {
    if (r.tree) |*t| t.stack.deinit(r.gpa) else c.fx_json_reader_free(r.sync());
    r.* = undefined;
}

/// The next token, or null after the last one. Text after the value that is
/// not white space is an error, not ignored.
pub fn next(r: *Reader) Error!?Token {
    if (r.tree != null) return r.treeAdvance();
    var t: c.fx_json_token = undefined;
    try r.done(c.fx_json_reader_next(r.sync(), &t));
    return switch (t.kind) {
        c.FX_JSON_OBJECT_BEGIN => .object_begin,
        c.FX_JSON_OBJECT_END => .object_end,
        c.FX_JSON_ARRAY_BEGIN => .array_begin,
        c.FX_JSON_ARRAY_END => .array_end,
        c.FX_JSON_KEY => .{ .key = t.text[0..t.length] },
        c.FX_JSON_STRING => .{ .string = t.text[0..t.length] },
        c.FX_JSON_NUMBER => .{ .number = .{ .text = t.text[0..t.length] } },
        c.FX_JSON_BOOL => .{ .bool = t.boolean },
        c.FX_JSON_NULL => .null,
        else => null,
    };
}

/// What the next token is, without taking it. In text this is told from its
/// first character, so a token that starts well and then goes wrong is
/// reported by the `next` that takes it.
pub inline fn peek(r: *Reader) Error!?Kind {
    if (r.tree != null) return r.treePeek();
    var kind: u8 = undefined;
    try r.done(c.fx_json_reader_peek(r.sync(), &kind));
    return if (kind == c.FX_JSON_END) null else @enumFromInt(kind);
}

/// Pass over the next value, however deep, without decoding its strings.
pub fn skipValue(r: *Reader) Error!void {
    if (r.tree == null) return r.done(c.fx_json_reader_skip(r.sync()));
    const first = try r.treeAdvance() orelse return;
    switch (first) {
        .object_begin, .array_begin => {
            _ = r.tree.?.stack.pop();
            r.depth -= 1;
        },
        else => {},
    }
}

/// Line and column of the last token. Zero for a reader walking a `Value`,
/// and for CBOR, which has no lines: there `token_start` is the byte.
pub fn location(r: *const Reader) Location {
    var at: Location = .{ .line = 0, .column = 0 };
    if (r.tree == null) c.fx_json_reader_location(&r.core, &at.line, &at.column);
    return at;
}

/// Describe a problem with the last token, for code that reads tokens and
/// finds the wrong one. Returns nothing: the caller picks the error.
pub fn report(r: *Reader, comptime fmt: []const u8, args: anytype) void {
    r.reportAt(r.token_start, fmt, args);
}

/// Describe a problem at `offset` in the text.
pub fn reportAt(r: *Reader, offset: usize, comptime fmt: []const u8, args: anytype) void {
    const d = r.diagnostics orelse return;
    if (r.tree == null) c.fx_json_reader_place(&r.core, d.raw(), offset) else d.setNoPlace();
    d.setMessage(fmt, args);
    d.path_len = 0;
}

/// The C reader, told where its allocator is now: a `Reader` is a value
/// and moves.
inline fn sync(r: *Reader) *c.fx_json_reader {
    r.core.context = @ptrCast(&r.gpa);
    return &r.core;
}

inline fn done(r: *Reader, status: c.fx_json_status) Error!void {
    r.depth = r.core.depth;
    r.token_start = r.core.token_start;
    return switch (status) {
        c.FX_JSON_OK => {},
        c.FX_JSON_TOO_DEEP => error.TooDeep,
        c.FX_JSON_OUT_OF_MEMORY => error.OutOfMemory,
        else => error.SyntaxError,
    };
}

/// The C core's allocator: `context` is a `*const Allocator`. Blocks are
/// aligned for anything it keeps in them.
pub fn reallocBytes(context: ?*anyopaque, ptr: ?*anyopaque, old_size: usize, new_size: usize) callconv(.c) ?*anyopaque {
    const gpa: *const Allocator = @ptrCast(@alignCast(context));
    const Block = []align(16) u8;
    if (ptr) |p| {
        const old: Block = @as([*]align(16) u8, @ptrCast(@alignCast(p)))[0..old_size];
        if (new_size == 0) {
            gpa.free(old);
            return null;
        }
        return (gpa.realloc(old, new_size) catch return null).ptr;
    }
    if (new_size == 0) return null;
    return (gpa.alignedAlloc(u8, .@"16", new_size) catch return null).ptr;
}

const Tree = struct {
    root: Value,
    started: bool = false,
    stack: std.ArrayList(Frame) = .empty,
    peeked: union(enum) { none, token: Token, end } = .none,
    number_buf: [number.max_float_len]u8 = undefined,

    const Frame = struct {
        container: Value,
        index: usize = 0,
        key_given: bool = false,
    };
};

noinline fn treePeek(r: *Reader) Error!?Kind {
    const t = &r.tree.?;
    switch (t.peeked) {
        .token => |token| return token,
        .end => return null,
        .none => {},
    }
    if (try r.treeAdvance()) |token| {
        t.peeked = .{ .token = token };
        return token;
    }
    t.peeked = .end;
    return null;
}

fn treeAdvance(r: *Reader) Error!?Token {
    const t = &r.tree.?;
    switch (t.peeked) {
        .token => |token| {
            t.peeked = .none;
            return token;
        },
        .end => return null,
        .none => {},
    }
    if (!t.started) {
        t.started = true;
        return try r.treeEmit(t.root);
    }
    if (t.stack.items.len == 0) return null;
    const top = &t.stack.items[t.stack.items.len - 1];
    switch (top.container) {
        .array => |array| {
            if (top.index < array.list.items.len) {
                top.index += 1;
                return try r.treeEmit(array.list.items[top.index - 1]);
            }
            _ = t.stack.pop();
            r.depth -= 1;
            return .array_end;
        },
        .object => |object| {
            if (top.index < object.map.count()) {
                if (!top.key_given) {
                    top.key_given = true;
                    return .{ .key = object.map.keys()[top.index] };
                }
                top.key_given = false;
                top.index += 1;
                return try r.treeEmit(object.map.values()[top.index - 1]);
            }
            _ = t.stack.pop();
            r.depth -= 1;
            return .object_end;
        },
        else => unreachable,
    }
}

fn treeEmit(r: *Reader, value: Value) Error!Token {
    const t = &r.tree.?;
    switch (value) {
        .null => return .null,
        .bool => |b| return .{ .bool = b },
        .int => |i| return .{ .number = .{ .text = number.formatInt(&t.number_buf, i) } },
        .float => |f| return .{ .number = .{ .text = floatText(&t.number_buf, f) } },
        .string => |s| return .{ .string = s },
        .array, .object => {
            if (r.depth >= r.max_depth) {
                if (r.diagnostics) |d| {
                    d.setNoPlace();
                    d.setMessage("nested deeper than {d} levels", .{r.max_depth});
                    d.path_len = 0;
                }
                return error.TooDeep;
            }
            try t.stack.append(r.gpa, .{ .container = value });
            r.depth += 1;
            return if (value == .array) .array_begin else .object_begin;
        },
    }
}

fn floatText(buf: *[number.max_float_len]u8, f: f64) []const u8 {
    if (std.math.isNan(f)) return "NaN";
    if (std.math.isInf(f)) return if (f > 0) "Infinity" else "-Infinity";
    return number.formatFloat(buf, f);
}

const hex = @import("core_test.zig").hex;

fn expectTokens(syntax: Syntax, text: []const u8, expected: []const Token) !void {
    return expectRead(.{ .syntax = syntax }, text, expected);
}

fn expectRead(options: Options, input: []const u8, expected: []const Token) !void {
    var reader: Reader = .init(testing.allocator, input, options);
    defer reader.deinit();
    for (expected) |want| {
        const got = (try reader.next()) orelse return error.TestUnexpectedEnd;
        try testing.expectEqual(std.meta.activeTag(want), std.meta.activeTag(got));
        switch (want) {
            .key => |s| try testing.expectEqualStrings(s, got.key),
            .string => |s| try testing.expectEqualStrings(s, got.string),
            .number => |n| try testing.expectEqualStrings(n.text, got.number.text),
            .bool => |b| try testing.expectEqual(b, got.bool),
            else => {},
        }
    }
    try testing.expectEqual(@as(?Token, null), try reader.next());
}

fn expectFailure(syntax: Syntax, text: []const u8, expected_error: Error, message: []const u8) !void {
    const diagnostics = try readToError(.{ .syntax = syntax }, text, expected_error);
    try testing.expectEqualStrings(message, diagnostics.message());
}

fn expectCborFailure(input: []const u8, message: []const u8, at: usize) !void {
    const diagnostics = try readToError(.{ .format = .cbor }, input, error.SyntaxError);
    try testing.expectEqualStrings(message, diagnostics.message());
    try testing.expect(diagnostics.binary);
    try testing.expectEqual(at, diagnostics.offset);
}

/// Read `input` until it fails, which it must, with `expected_error`: what
/// the diagnostics then say.
fn readToError(options: Options, input: []const u8, expected_error: Error) !Diagnostics {
    var diagnostics: Diagnostics = .{};
    var with_diagnostics = options;
    with_diagnostics.diagnostics = &diagnostics;
    var reader: Reader = .init(testing.allocator, input, with_diagnostics);
    defer reader.deinit();
    while (true) {
        const token = reader.next() catch |err| {
            try testing.expectEqual(expected_error, err);
            return diagnostics;
        };
        if (token == null) return error.TestExpectedError;
    }
}

test "tokens of a document" {
    try expectTokens(.json,
        \\{"name": "Ada", "level": 3, "tags": ["a", true, null], "pos": {"x": -1.5e3}}
    , &.{
        .object_begin,
        .{ .key = "name" },
        .{ .string = "Ada" },
        .{ .key = "level" },
        .{ .number = .{ .text = "3" } },
        .{ .key = "tags" },
        .array_begin,
        .{ .string = "a" },
        .{ .bool = true },
        .null,
        .array_end,
        .{ .key = "pos" },
        .object_begin,
        .{ .key = "x" },
        .{ .number = .{ .text = "-1.5e3" } },
        .object_end,
        .object_end,
    });
    try expectTokens(.json, "  42  ", &.{.{ .number = .{ .text = "42" } }});
    try expectTokens(.json, "\xEF\xBB\xBF[]", &.{ .array_begin, .array_end });
    try expectTokens(.json, "{}", &.{ .object_begin, .object_end });
}

test "escapes are decoded, and a string without any is not copied" {
    const text =
        \\["plain", "tab\tquote\"slash\/", "\u00e9\u4e2d", "\ud83d\ude00", "\ud800 lone"]
    ;
    var reader: Reader = .init(testing.allocator, text, .{});
    defer reader.deinit();
    _ = try reader.next();
    const plain = (try reader.next()).?.string;
    try testing.expect(plain.ptr == text[2..].ptr);
    try testing.expectEqualStrings("tab\tquote\"slash/", (try reader.next()).?.string);
    try testing.expectEqualStrings("é中", (try reader.next()).?.string);
    try testing.expectEqualStrings("😀", (try reader.next()).?.string);
    try testing.expectEqualStrings("\u{FFFD} lone", (try reader.next()).?.string);
}

test "numbers follow the grammar" {
    for ([_][]const u8{ "0", "-0", "12", "-12.5", "1e10", "1E+2", "1.5e-3", "0.0" }) |text| {
        try expectTokens(.json, text, &.{.{ .number = .{ .text = text } }});
    }
    try expectFailure(.json, "01", error.SyntaxError, "JSON numbers cannot have leading zeros: write 1");
    try expectFailure(.json, "-", error.SyntaxError, "expected a digit after '-'");
    try expectFailure(.json, "1.", error.SyntaxError, "expected a digit after the decimal point");
    try expectFailure(.json, "1e", error.SyntaxError, "expected a digit in the exponent");
    try expectFailure(.json, "12abc", error.SyntaxError, "'12abc' is not a number");
    try expectFailure(.json, ".5", error.SyntaxError, "a JSON number needs a digit before the '.': write 0.5, not .5");
    try expectFailure(.json, "+1", error.SyntaxError, "JSON numbers cannot start with '+' (JSON5 ones can)");
    try expectFailure(.json, "NaN", error.SyntaxError, "NaN is not a JSON number (JSON5 allows it)");
    try expectFailure(.json, "-Infinity", error.SyntaxError, "Infinity is not a JSON number (JSON5 allows it)");
}

test "mistakes get messages that say what to write instead" {
    try expectFailure(.json, "[1, 2,]", error.SyntaxError, "JSON does not allow a comma before ']' (.jsonc and .json5 do)");
    try expectFailure(.json, "{\"a\": 1,}", error.SyntaxError, "JSON does not allow a comma before '}' (.jsonc and .json5 do)");
    try expectFailure(.json, "{name: 1}", error.SyntaxError, "keys need double quotes in JSON: \"name\" (unquoted keys are JSON5)");
    try expectFailure(.json, "['x']", error.SyntaxError, "text needs double quotes in JSON, \"like this\" (single quotes are JSON5)");
    try expectFailure(.json, "[True]", error.SyntaxError, "JSON is case-sensitive: write true, not True");
    try expectFailure(.json, "[None]", error.SyntaxError, "JSON has no None: an empty value is written null");
    try expectFailure(.json, "[hello]", error.SyntaxError, "unexpected word 'hello': text needs double quotes, \"hello\"");
    try expectFailure(.json, "// hi\n1", error.SyntaxError, "JSON does not allow comments (.jsonc and .json5 do)");
    try expectFailure(.json, "{\"a\" 1}", error.SyntaxError, "expected ':' after the key, found '1'");
    try expectFailure(.json, "{\"a\": 1 \"b\": 2}", error.SyntaxError, "expected ',' or '}' after an object member, found '\"'");
    try expectFailure(.json, "[1 2]", error.SyntaxError, "expected ',' or ']' after an array item, found '2'");
    try expectFailure(.json, "[1}", error.SyntaxError, "expected ']' to close the array, found '}'");
    try expectFailure(.json, "{\"a\": 1]", error.SyntaxError, "expected '}' to close the object, found ']'");
    try expectFailure(.json, "[,1]", error.SyntaxError, "expected a value, found ','");
    try expectFailure(.json, "{\"a\":}", error.SyntaxError, "expected a value after ':', found '}'");
    try expectFailure(.json, "1 2", error.SyntaxError, "unexpected '2' after the end of the JSON value");
    try expectFailure(.json, "  ", error.SyntaxError, "there is no JSON value here: the text is empty");
    try expectFailure(.json, "\"abc", error.SyntaxError, "this string is never closed: its closing \" is missing");
    try expectFailure(.json, "\"a\nb\"", error.SyntaxError, "a string cannot hold a line break as it is: write \\n");
    try expectFailure(.json, "\"\\x41\"", error.SyntaxError, "'\\x' is not a JSON escape");
    try expectFailure(.json, "\"\\u12G4\"", error.SyntaxError, "expected 4 hex digits in this escape");
    try expectFailure(.json, "\"\xff\"", error.SyntaxError, "this is not UTF-8 text: byte 0xFF cannot be here");
    try expectFailure(.json, "\"\xed\xa0\x80\"", error.SyntaxError, "this is not UTF-8 text: byte 0xED starts a broken character");
}

test "a text that ends too soon says which bracket is still open" {
    try expectFailure(.json, "{\n  \"a\": [1,\n    2", error.SyntaxError, "the text ends before the array opened at line 2, column 8 is closed");
    try expectFailure(.json, "{\"a\":", error.SyntaxError, "the text ends where a value should follow ':'");
    try expectFailure(.json, "{\"a\"", error.SyntaxError, "the text ends after a key, where ':' and a value should follow");
    try expectFailure(.json, "{\"x\": \"}\", \"y\": [", error.SyntaxError, "the text ends before the array opened at line 1, column 17 is closed");
}

test "nesting deeper than the limit is refused" {
    var diagnostics: Diagnostics = .{};
    var reader: Reader = .init(testing.allocator, "[[[[1]]]]", .{ .max_depth = 3, .diagnostics = &diagnostics });
    defer reader.deinit();
    for (0..3) |_| _ = try reader.next();
    try testing.expectError(error.TooDeep, reader.next());
    try testing.expectEqualStrings("nested deeper than 3 levels", diagnostics.message());
}

test "jsonc allows comments and trailing commas, and nothing else" {
    try expectTokens(.jsonc,
        \\// settings
        \\{
        \\  "volume": 0.8, /* loud */
        \\  "keys": [1, 2,],
        \\}
    , &.{
        .object_begin,
        .{ .key = "volume" },
        .{ .number = .{ .text = "0.8" } },
        .{ .key = "keys" },
        .array_begin,
        .{ .number = .{ .text = "1" } },
        .{ .number = .{ .text = "2" } },
        .array_end,
        .object_end,
    });
    try expectFailure(.jsonc, "{a: 1}", error.SyntaxError, "keys need double quotes in JSON: \"a\" (unquoted keys are JSON5)");
    try expectFailure(.jsonc, "[1] /* open", error.SyntaxError, "this comment is never closed: its */ is missing");
    try expectFailure(.jsonc, "[1,,]", error.SyntaxError, "expected a value, found ','");
}

test "json5 reads everything the JSON5 spec adds" {
    try expectTokens(.json5,
        \\{
        \\  unquoted: 'and you can quote me on that',
        \\  singleQuotes: 'I can use "double quotes" here',
        \\  lineBreaks: "Look, Mom! \
        \\No \\n's!",
        \\  hexadecimal: 0xdecaf,
        \\  leadingDecimalPoint: .8675309, andTrailing: 8675309.,
        \\  positiveSign: +1,
        \\  trailingComma: 'in objects', andIn: ['arrays',],
        \\  "backwardsCompatible": "with JSON",
        \\  $dollar_key: Infinity, nan: -NaN,
        \\  escapes: '\x41\v\0\'',
        \\}
    , &.{
        .object_begin,
        .{ .key = "unquoted" },
        .{ .string = "and you can quote me on that" },
        .{ .key = "singleQuotes" },
        .{ .string = "I can use \"double quotes\" here" },
        .{ .key = "lineBreaks" },
        .{ .string = "Look, Mom! No \\n's!" },
        .{ .key = "hexadecimal" },
        .{ .number = .{ .text = "0xdecaf" } },
        .{ .key = "leadingDecimalPoint" },
        .{ .number = .{ .text = ".8675309" } },
        .{ .key = "andTrailing" },
        .{ .number = .{ .text = "8675309." } },
        .{ .key = "positiveSign" },
        .{ .number = .{ .text = "+1" } },
        .{ .key = "trailingComma" },
        .{ .string = "in objects" },
        .{ .key = "andIn" },
        .array_begin,
        .{ .string = "arrays" },
        .array_end,
        .{ .key = "backwardsCompatible" },
        .{ .string = "with JSON" },
        .{ .key = "$dollar_key" },
        .{ .number = .{ .text = "Infinity" } },
        .{ .key = "nan" },
        .{ .number = .{ .text = "-NaN" } },
        .{ .key = "escapes" },
        .{ .string = "A\x0b\x00'" },
        .object_end,
    });
    try expectTokens(.json5, "{\\u0061b: 1, café: 2}\u{00A0}", &.{
        .object_begin,
        .{ .key = "ab" },
        .{ .number = .{ .text = "1" } },
        .{ .key = "café" },
        .{ .number = .{ .text = "2" } },
        .object_end,
    });
}

test "peek looks without taking, and skipValue passes over a whole value" {
    var reader: Reader = .init(testing.allocator, "{\"skip\": {\"deep\": [1, {\"x\": \"\\n\"}]}, \"keep\": 7}", .{});
    defer reader.deinit();
    try testing.expectEqual(Kind.object_begin, (try reader.peek()).?);
    try testing.expectEqual(Kind.object_begin, (try reader.peek()).?);
    _ = try reader.next();
    try testing.expectEqualStrings("skip", (try reader.next()).?.key);
    try testing.expectEqual(Kind.object_begin, (try reader.peek()).?);
    try reader.skipValue();
    try testing.expectEqualStrings("keep", (try reader.next()).?.key);
    try reader.skipValue();
    try testing.expectEqual(Kind.object_end, std.meta.activeTag((try reader.next()).?));
    try testing.expectEqual(@as(?Kind, null), try reader.peek());
    try testing.expectEqual(@as(?Token, null), try reader.next());
}

test "location is the line and column of the last token" {
    var reader: Reader = .init(testing.allocator, "{\n  \"a\": [\n    true]}", .{});
    defer reader.deinit();
    for (0..4) |_| _ = try reader.next();
    try testing.expectEqual(Location{ .line = 3, .column = 5 }, reader.location());
}

test "CBOR reads as the tokens the same JSON would" {
    // {"a": [1, -2, 1.5, "x", h'fbff', true, null], "ab": {"cd": 1}}, the
    // keys "ab" and "cd" each in two parts and the last map of unknown length.
    try expectRead(.{}, &hex("d9d9f7 a2 6161 87 01 21 f93e00 6178 42fbff f5 f6 7f 6161 6162 ff bf 7f 6163 6164 ff 01 ff"), &.{
        .object_begin,
        .{ .key = "a" },
        .array_begin,
        .{ .number = .{ .text = "1" } },
        .{ .number = .{ .text = "-2" } },
        .{ .number = .{ .text = "1.5" } },
        .{ .string = "x" },
        .{ .string = "-_8" },
        .{ .bool = true },
        .null,
        .array_end,
        .{ .key = "ab" },
        .object_begin,
        .{ .key = "cd" },
        .{ .number = .{ .text = "1" } },
        .object_end,
        .object_end,
    });
}

test "CBOR is told from text by its tag, or read when it is named" {
    const counted: []const Token = &.{ .array_begin, .{ .number = .{ .text = "1" } }, .{ .number = .{ .text = "2" } }, .array_end };
    try expectRead(.{}, &hex("d9d9f7 82 01 02"), counted);
    try expectRead(.{ .format = .cbor }, &hex("82 01 02"), counted);
    _ = try readToError(.{}, &hex("82 01 02"), error.SyntaxError);
    _ = try readToError(.{ .format = .json }, &hex("d9d9f7 82 01 02"), error.SyntaxError);
}

test "CBOR mistakes say what is wrong, and at which byte" {
    try expectCborFailure("", "the CBOR ends before its value is complete", 0);
    try expectCborFailure(&hex("d9d9f7 82 01"), "the CBOR ends before the array opened at byte 3 is closed", 5);
    try expectCborFailure(&hex("a1 6161 63 6263"), "the CBOR ends before the map opened at byte 0 is closed", 6);
    try expectCborFailure(&hex("01 02"), "unexpected byte 0x02 after the end of the CBOR value", 1);
    try expectCborFailure(&hex("1c"), "byte 0x1C starts no CBOR item: additional information 28 is reserved", 0);
    try expectCborFailure(&hex("a1 01 02"), "a key must be text for JSON, and this map has a number as one", 1);
    try expectCborFailure(&hex("bf 6161 ff"), "this map ends between a key and its value", 3);
    try expectCborFailure(&hex("ff"), "a break (0xFF) with nothing open for it to close", 0);
    try expectCborFailure(&hex("82 01 ff"), "a break (0xFF) in an array of known length, which ends without one", 2);
    try expectCborFailure(&hex("62 c328"), "this is not UTF-8 text: byte 0xC3 starts a broken character", 1);
    try expectCborFailure(&hex("7f 6161 4162 ff"), "a text string of unknown length is made of text strings of known length, and this part is not", 3);
    try expectCborFailure(&hex("c2 4101"), "a big number (tag 2) has no JSON form here", 0);
    try expectCborFailure(&hex("f0"), "simple value 16 has no JSON form", 0);
    try expectCborFailure(&hex("1f"), "a number cannot be of indefinite length", 0);
    try expectCborFailure(&hex("df 01"), "a tag cannot be of indefinite length", 0);

    var diagnostics: Diagnostics = .{};
    var reader: Reader = .init(testing.allocator, &hex("81 81 81 81 01"), .{ .format = .cbor, .max_depth = 3, .diagnostics = &diagnostics });
    defer reader.deinit();
    for (0..3) |_| _ = try reader.next();
    try testing.expectError(error.TooDeep, reader.next());
    try testing.expectEqualStrings("nested deeper than 3 levels", diagnostics.message());
    try testing.expectEqual(@as(usize, 3), diagnostics.offset);
}

test "peek and skipValue work on CBOR as they do on text" {
    // {"skip": {"deep": [1, {"x": "\n"}]}, "keep": 7}
    var reader: Reader = .init(testing.allocator, &hex("d9d9f7 bf 64736b6970 a1 6464656570 9f 01 a1 6178 610a ff 646b656570 07 ff"), .{});
    defer reader.deinit();
    try testing.expectEqual(Kind.object_begin, (try reader.peek()).?);
    try testing.expectEqual(Kind.object_begin, (try reader.peek()).?);
    _ = try reader.next();
    try testing.expectEqualStrings("skip", (try reader.next()).?.key);
    try testing.expectEqual(Kind.object_begin, (try reader.peek()).?);
    try reader.skipValue();
    try testing.expectEqualStrings("keep", (try reader.next()).?.key);
    try reader.skipValue();
    try testing.expectEqual(Kind.object_end, std.meta.activeTag((try reader.next()).?));
    try testing.expectEqual(@as(?Kind, null), try reader.peek());
    try testing.expectEqual(@as(?Token, null), try reader.next());
}
