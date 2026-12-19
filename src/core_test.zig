// SPDX-License-Identifier: MIT OR Apache-2.0

//! The C core's CBOR and string escaping, seen through the Zig API, and the
//! `hex` the other tests write bytes with.

const std = @import("std");
const testing = std.testing;

const Reader = @import("Reader.zig");
const Writer = @import("Writer.zig");

/// Bytes from hex digits, with spaces between them if that reads better: for
/// tests, `hex("d9d9f7 83 01 02 03")`.
pub fn hex(comptime text: []const u8) [std.mem.replacementSize(u8, text, " ", "") / 2]u8 {
    return comptime blk: {
        @setEvalBranchQuota(100_000);
        var digits: [std.mem.replacementSize(u8, text, " ", "")]u8 = undefined;
        _ = std.mem.replace(u8, text, " ", "", &digits);
        var bytes: [digits.len / 2]u8 = undefined;
        _ = std.fmt.hexToBytes(&bytes, &digits) catch unreachable;
        break :blk bytes;
    };
}

/// `value` written as CBOR, without the self-described tag before it.
fn expectCbor(comptime expected_hex: []const u8, value: anytype) !void {
    var buf: [64]u8 = undefined;
    var out: std.Io.Writer = .fixed(&buf);
    var w: Writer = .init(&out, .{ .format = .cbor, .non_finite = .literal });
    try w.write(value);
    try testing.expectEqualSlices(u8, &hex("d9d9f7"), out.buffered()[0..3]);
    try testing.expectEqualSlices(u8, &hex(expected_hex), out.buffered()[3..]);
}

test "integers take the fewest bytes, as RFC 8949's examples do" {
    try expectCbor("00", 0);
    try expectCbor("01", 1);
    try expectCbor("0a", 10);
    try expectCbor("17", 23);
    try expectCbor("1818", 24);
    try expectCbor("1819", 25);
    try expectCbor("1864", 100);
    try expectCbor("1903e8", 1000);
    try expectCbor("1a000f4240", 1000000);
    try expectCbor("1b000000e8d4a51000", 1000000000000);
    try expectCbor("1bffffffffffffffff", @as(u64, std.math.maxInt(u64)));
    try expectCbor("20", -1);
    try expectCbor("29", -10);
    try expectCbor("3863", -100);
    try expectCbor("3903e7", -1000);
    try expectCbor("3bffffffffffffffff", @as(i128, -18446744073709551616));
    try expectCbor("fadf800000", @as(i128, -18446744073709551617));
    try expectCbor("fa5f800000", @as(u128, 18446744073709551616));
}

test "floats take the fewest bytes that hold them exactly" {
    try expectCbor("f90000", @as(f64, 0.0));
    try expectCbor("f98000", @as(f64, -0.0));
    try expectCbor("f93c00", @as(f64, 1.0));
    try expectCbor("fb3ff199999999999a", @as(f64, 1.1));
    try expectCbor("f93e00", @as(f64, 1.5));
    try expectCbor("f97bff", @as(f64, 65504.0));
    try expectCbor("fa47c35000", @as(f64, 100000.0));
    try expectCbor("fa7f7fffff", @as(f64, 3.4028234663852886e+38));
    try expectCbor("fb7e37e43c8800759c", @as(f64, 1.0e+300));
    try expectCbor("f90001", @as(f64, 5.960464477539063e-8));
    try expectCbor("f90400", @as(f64, 0.00006103515625));
    try expectCbor("f9c400", @as(f64, -4.0));
    try expectCbor("fbc010666666666666", @as(f64, -4.1));
    try expectCbor("f97c00", std.math.inf(f64));
    try expectCbor("f97e00", std.math.nan(f64));
    try expectCbor("f9fc00", -std.math.inf(f64));
    try expectCbor("fa3dcccccd", @as(f32, 0.1));
    try expectCbor("f97c00", std.math.floatMax(f80));
}

test "a float reads back as the value written, whatever width it took" {
    const values = [_]f64{ 65504.0, @as(f32, 0.1), 5.960464477539063e-8, 1.1, -4.0, 1.0e+300, -0.0, std.math.inf(f64), std.math.nan(f64) };
    for (values) |value| {
        var buf: [16]u8 = undefined;
        var out: std.Io.Writer = .fixed(&buf);
        var w: Writer = .init(&out, .{ .format = .cbor, .non_finite = .literal });
        try w.writeFloat(value);
        var r: Reader = .init(testing.allocator, out.buffered(), .{});
        defer r.deinit();
        const back = (try r.next()).?.number.asFloat(f64);
        if (std.math.isNan(value)) try testing.expect(std.math.isNan(back)) else try testing.expectEqual(@as(u64, @bitCast(value)), @as(u64, @bitCast(back)));
    }
}

test "a head reads back as it was written, and a short or reserved one is refused" {
    for ([_]u64{ 0, 23, 24, 255, 256, 65535, 65536, 0xFFFF_FFFF, 0x1_0000_0000, std.math.maxInt(u64) }) |argument| {
        var buf: [16]u8 = undefined;
        var out: std.Io.Writer = .fixed(&buf);
        var w: Writer = .init(&out, .{ .format = .cbor });
        try w.writeInt(argument);
        var r: Reader = .init(testing.allocator, out.buffered(), .{});
        defer r.deinit();
        try testing.expectEqual(argument, (try r.next()).?.number.asInt(u64).?);
        try testing.expectEqual(@as(?Reader.Token, null), try r.next());
    }
    for ([_][]const u8{ &hex("1903"), &hex("1c") }) |bytes| {
        var r: Reader = .init(testing.allocator, bytes, .{ .format = .cbor });
        defer r.deinit();
        try testing.expectError(error.SyntaxError, r.next());
    }
}

fn expectWritten(comptime format: Writer.Format, escape_unicode: bool, comptime expected: []const u8, text: []const u8) !void {
    var buf: [64]u8 = undefined;
    var out: std.Io.Writer = .fixed(&buf);
    var w: Writer = .init(&out, .{ .format = format, .escape_unicode = escape_unicode });
    try w.writeString(text);
    const written = if (format == .cbor) out.buffered()[3..] else out.buffered();
    try testing.expectEqualSlices(u8, if (format == .cbor) &hex(expected) else expected, written);
}

test "text that is not UTF-8 is written with U+FFFD in its place, as JSON text is" {
    try expectWritten(.cbor, false, "6449455446", "IETF");
    try expectWritten(.cbor, false, "6561efbfbd62", "a\xffb");
    try expectWritten(.cbor, false, "6ce6b0b4efbfbdefbfbdefbfbd", "水\xed\xa0\x80");
}

test "quoting escapes what JSON requires and nothing more" {
    try expectWritten(.json, false, "\"plain\"", "plain");
    try expectWritten(.json, false, "\"a\\\"b\\\\c\"", "a\"b\\c");
    try expectWritten(.json, false, "\"\\n\\r\\t\\b\\f\\u0001\\u001f\"", "\n\r\t\x08\x0c\x01\x1f");
    try expectWritten(.json, false, "\"/ stays /\"", "/ stays /");
    try expectWritten(.json, false, "\"café 中 😀\"", "café 中 😀");
}

test "ascii escapes everything past U+007F, astral characters as surrogate pairs" {
    try expectWritten(.json, true, "\"caf\\u00e9 \\u4e2d \\ud83d\\ude00\"", "café 中 😀");
}

test "bytes that are not UTF-8 become U+FFFD" {
    try expectWritten(.json, false, "\"a\u{FFFD}b\"", "a\xffb");
    try expectWritten(.json, true, "\"a\\ufffdb\"", "a\xffb");
    try expectWritten(.json, false, "\"\u{FFFD}\u{FFFD}\u{FFFD}\"", "\xed\xa0\x80");
    try expectWritten(.json, false, "\"\u{FFFD}\"", "\xe4");
    try expectWritten(.json, false, "\"\u{FFFD}\u{FFFD}\"", "\xc0\xaf");
    try expectWritten(.json, false, "\"\u{FFFD}\u{FFFD}\u{FFFD}\u{FFFD}\"", "\xf4\x90\x80\x80");
}
