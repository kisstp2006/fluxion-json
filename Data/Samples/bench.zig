// SPDX-License-Identifier: MIT OR Apache-2.0

//! Reading and writing timed against `std.json`, on three documents shaped
//! like what a game keeps in JSON: a tile map (numbers), a list of records
//! (strings and small objects) and a string table (one very wide object).
//! Then the same three as CBOR against the same three as text, and a
//! thousand small documents read one after another, as a scene's prefabs or
//! an editor's project files are.
//!
//!   zig build bench                          timings, printed
//!   zig build bench -- --out json.json       and written as fluxion-bench-v1
//!   zig build bench -- --only records        the cases whose name has this in it
//!   zig build bench -- --rounds 15           more rounds (9 by default)
//!
//! Every document is made by this program from a fixed seed, so every run
//! reads the same bytes. Each round repeats the operation until it has taken
//! at least 30 ms; the median and the 95th percentile of the rounds are kept,
//! per operation.

const std = @import("std");
const builtin = @import("builtin");
const json = @import("fluxion_json");

const Allocator = std.mem.Allocator;
const Io = std.Io;

const Map = struct {
    width: u32,
    height: u32,
    tilewidth: u32,
    layers: []const Layer,
    objects: []const MapObject,

    const Layer = struct { name: []const u8, data: []const u32, opacity: f32, visible: bool };
    const MapObject = struct {
        id: u32,
        name: []const u8,
        x: f32,
        y: f32,
        properties: struct { hp: i32, team: []const u8 },
    };
};

const Record = struct {
    id: u32,
    name: []const u8,
    email: []const u8,
    tags: []const []const u8,
    active: bool,
    score: f64,
    address: struct { city: []const u8, zip: []const u8 },
    bio: []const u8,
};

/// What one small file in a project holds: an entity with a transform, a few
/// components, and some properties - a prefab, or a material.
const Prefab = struct {
    name: []const u8,
    position: [3]f32,
    rotation: [4]f32,
    scale: [3]f32,
    mesh: []const u8,
    material: []const u8,
    tags: []const []const u8,
    light: ?struct { color: [3]f32, intensity: f32, range: f32 } = null,
    collider: struct { kind: enum { box, sphere, capsule }, size: [3]f32 },
};

const lib_name = "json";

pub fn main(init: std.process.Init) !void {
    const gpa = init.gpa;
    const io = init.io;
    const arena = init.arena.allocator();
    const args = try init.minimal.args.toSlice(arena);

    var out_path: ?[]const u8 = null;
    var rounds: usize = 9;
    var only: ?[]const u8 = null;
    var i: usize = 1;
    while (i < args.len) : (i += 1) {
        const a = args[i];
        const value = if (i + 1 < args.len) args[i + 1] else "";
        if (std.mem.eql(u8, a, "--out")) {
            out_path = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--only")) {
            only = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--rounds")) {
            rounds = try std.fmt.parseInt(usize, value, 10);
            i += 1;
        } else if (std.mem.eql(u8, a, "--quick")) {
            rounds = 5;
        } else {
            std.debug.print("unknown argument: {s}\n", .{a});
            return error.BadArgument;
        }
    }

    var stdout_buffer: [4096]u8 = undefined;
    var stdout: Io.File.Writer = .init(.stdout(), io, &stdout_buffer);
    const out = &stdout.interface;
    defer out.flush() catch {};

    var prng = std.Random.DefaultPrng.init(42);
    const random = prng.random();

    const map = try makeMap(arena, random);
    const records = try makeRecords(arena, random);
    const strings = try makeStrings(arena, random);
    const prefabs = try makePrefabs(arena, random);

    const map_text = try json.stringify(arena, map, .{});
    const records_text = try json.stringify(arena, records, .{});
    const strings_text = try json.stringify(arena, strings, .{});
    const map_cbor = try json.stringify(arena, map, .{ .format = .cbor });
    const records_cbor = try json.stringify(arena, records, .{ .format = .cbor });
    const strings_cbor = try json.stringify(arena, strings, .{ .format = .cbor });

    // A thousand small files, laid out as a person would save them.
    const prefab_texts = try arena.alloc([]const u8, prefabs.len);
    var prefab_bytes: u64 = 0;
    for (prefabs, prefab_texts) |p, *t| {
        t.* = try json.stringify(arena, p, .{ .indent = 2 });
        prefab_bytes += t.len;
    }

    var h: Harness = .{ .gpa = gpa, .io = io, .arena = arena, .out = out, .rounds = rounds, .only = only };
    try h.header();

    // Each pair: this library, then std.json on the same input.
    try h.run("text-tilemap-parse-tree", map_text.len, 0, parseTree, .{ gpa, map_text });
    try h.run("std-text-tilemap-parse-tree", map_text.len, 0, parseStdTree, .{ gpa, map_text });
    try h.run("text-tilemap-parse-typed", map_text.len, 0, parseTyped, .{ gpa, Map, map_text });
    try h.run("std-text-tilemap-parse-typed", map_text.len, 0, parseStdTyped, .{ gpa, Map, map_text });
    try h.run("text-tilemap-write-compact", map_text.len, 0, writeOurs, .{ gpa, map, false });
    try h.run("std-text-tilemap-write-compact", map_text.len, 0, writeStd, .{ gpa, map, false });
    try h.run("text-tilemap-write-indented", map_text.len, 0, writeOurs, .{ gpa, map, true });
    try h.run("std-text-tilemap-write-indented", map_text.len, 0, writeStd, .{ gpa, map, true });

    try h.run("text-records-parse-tree", records_text.len, records.len, parseTree, .{ gpa, records_text });
    try h.run("std-text-records-parse-tree", records_text.len, records.len, parseStdTree, .{ gpa, records_text });
    try h.run("text-records-parse-typed", records_text.len, records.len, parseTyped, .{ gpa, []const Record, records_text });
    try h.run("std-text-records-parse-typed", records_text.len, records.len, parseStdTyped, .{ gpa, []const Record, records_text });
    try h.run("text-records-write-compact", records_text.len, records.len, writeOurs, .{ gpa, records, false });
    try h.run("std-text-records-write-compact", records_text.len, records.len, writeStd, .{ gpa, records, false });
    try h.run("text-records-write-indented", records_text.len, records.len, writeOurs, .{ gpa, records, true });
    try h.run("std-text-records-write-indented", records_text.len, records.len, writeStd, .{ gpa, records, true });

    try h.run("text-strings-parse-tree", strings_text.len, strings.count(), parseTree, .{ gpa, strings_text });
    try h.run("std-text-strings-parse-tree", strings_text.len, strings.count(), parseStdTree, .{ gpa, strings_text });
    try h.run("text-strings-lookup-every-key", strings_text.len, strings.count(), lookupOurs, .{ gpa, strings_text });
    try h.run("std-text-strings-lookup-every-key", strings_text.len, strings.count(), lookupStd, .{ gpa, strings_text });

    try h.run("text-prefabs-1000-parse-typed", prefab_bytes, prefab_texts.len, parseEachTyped, .{ gpa, Prefab, prefab_texts });
    try h.run("std-text-prefabs-1000-parse-typed", prefab_bytes, prefab_texts.len, parseEachStdTyped, .{ gpa, Prefab, prefab_texts });
    try h.run("text-prefabs-1000-parse-tree", prefab_bytes, prefab_texts.len, parseEachTree, .{ gpa, prefab_texts });
    try h.run("std-text-prefabs-1000-parse-tree", prefab_bytes, prefab_texts.len, parseEachStdTree, .{ gpa, prefab_texts });

    // The same values as CBOR; their text twins are the cases above.
    try h.run("cbor-tilemap-parse-tree", map_cbor.len, 0, parseTree, .{ gpa, map_cbor });
    try h.run("cbor-tilemap-parse-typed", map_cbor.len, 0, parseTyped, .{ gpa, Map, map_cbor });
    try h.run("cbor-tilemap-write", map_cbor.len, 0, writeFormat, .{ gpa, map, json.Format.cbor });
    try h.run("cbor-records-parse-tree", records_cbor.len, records.len, parseTree, .{ gpa, records_cbor });
    try h.run("cbor-records-parse-typed", records_cbor.len, records.len, parseTyped, .{ gpa, []const Record, records_cbor });
    try h.run("cbor-records-write", records_cbor.len, records.len, writeFormat, .{ gpa, records, json.Format.cbor });
    try h.run("cbor-strings-parse-tree", strings_cbor.len, strings.count(), parseTree, .{ gpa, strings_cbor });

    // How each compares, as a ratio of medians: above 1 means faster here.
    for (h.results.items) |*r| {
        if (std.mem.startsWith(u8, r.name, "std-")) continue;
        if (std.mem.startsWith(u8, r.name, "text-")) {
            const twin = try std.fmt.allocPrint(arena, "std-{s}", .{r.name});
            if (h.find(twin)) |s| r.addExtra("speedup_vs_std", ratio(s.ns_median, r.ns_median));
        } else if (std.mem.startsWith(u8, r.name, "cbor-")) {
            const rest = r.name["cbor-".len..];
            const twin = if (std.mem.endsWith(u8, rest, "-write"))
                try std.fmt.allocPrint(arena, "text-{s}-compact", .{rest})
            else
                try std.fmt.allocPrint(arena, "text-{s}", .{rest});
            if (h.find(twin)) |t| {
                r.addExtra("speedup_vs_text", ratio(t.ns_median, r.ns_median));
                r.addExtra("size_vs_text_pct", 100 * ratio(r.bytes, t.bytes));
            }
        }
    }

    try out.print("\n{s:<36} {s:>12} {s:>12} {s:>8}\n", .{ "fluxion-json against std.json", "fluxion", "std.json", "ratio" });
    for (h.results.items) |r| {
        if (!std.mem.startsWith(u8, r.name, "text-")) continue;
        const twin = try std.fmt.allocPrint(arena, "std-{s}", .{r.name});
        const s = h.find(twin) orelse continue;
        try out.print("{s:<36} {d:>7.0} MB/s {d:>7.0} MB/s {d:>7.2}x\n", .{ r.name["text-".len..], r.mbPerSecond(), s.mbPerSecond(), ratio(s.ns_median, r.ns_median) });
    }
    try out.print("\n{s:<36} {s:>12} {s:>12} {s:>8}\n", .{ "CBOR against JSON text", "CBOR", "text", "ratio" });
    for (h.results.items) |r| {
        if (!std.mem.startsWith(u8, r.name, "cbor-")) continue;
        const rest = r.name["cbor-".len..];
        const twin = if (std.mem.endsWith(u8, rest, "-write"))
            try std.fmt.allocPrint(arena, "text-{s}-compact", .{rest})
        else
            try std.fmt.allocPrint(arena, "text-{s}", .{rest});
        const t = h.find(twin) orelse continue;
        try out.print("{s:<36} {d:>9.3} ms {d:>9.3} ms {d:>7.2}x\n", .{ rest, millis(r.ns_median), millis(t.ns_median), ratio(t.ns_median, r.ns_median) });
    }
    try out.print("\nsizes: tile map {d} bytes ({d} as CBOR), records {d} ({d}), string table {d} ({d}), 1000 prefabs {d}\n", .{
        map_text.len, map_cbor.len, records_text.len, records_cbor.len, strings_text.len, strings_cbor.len, prefab_bytes,
    });

    if (out_path) |path| try h.writeJson(path);
}

// -------------------------------------------------------------------------
// The operations
// -------------------------------------------------------------------------

fn parseTree(gpa: Allocator, text: []const u8) !void {
    const doc = try json.parse(gpa, text, .{});
    std.mem.doNotOptimizeAway(&doc.root);
    doc.deinit();
}

fn parseStdTree(gpa: Allocator, text: []const u8) !void {
    const parsed = try std.json.parseFromSlice(std.json.Value, gpa, text, .{});
    std.mem.doNotOptimizeAway(&parsed.value);
    parsed.deinit();
}

fn parseTyped(gpa: Allocator, comptime T: type, text: []const u8) !void {
    const parsed = try json.parseAs(T, gpa, text, .{});
    std.mem.doNotOptimizeAway(&parsed.value);
    parsed.deinit();
}

fn parseStdTyped(gpa: Allocator, comptime T: type, text: []const u8) !void {
    const parsed = try std.json.parseFromSlice(T, gpa, text, .{});
    std.mem.doNotOptimizeAway(&parsed.value);
    parsed.deinit();
}

fn parseEachTyped(gpa: Allocator, comptime T: type, texts: []const []const u8) !void {
    for (texts) |text| try parseTyped(gpa, T, text);
}

fn parseEachStdTyped(gpa: Allocator, comptime T: type, texts: []const []const u8) !void {
    for (texts) |text| try parseStdTyped(gpa, T, text);
}

fn parseEachTree(gpa: Allocator, texts: []const []const u8) !void {
    for (texts) |text| try parseTree(gpa, text);
}

fn parseEachStdTree(gpa: Allocator, texts: []const []const u8) !void {
    for (texts) |text| try parseStdTree(gpa, text);
}

fn writeOurs(gpa: Allocator, value: anytype, indented: bool) !void {
    const text = try json.stringify(gpa, value, .{ .indent = if (indented) 2 else 0 });
    std.mem.doNotOptimizeAway(text.ptr);
    gpa.free(text);
}

fn writeFormat(gpa: Allocator, value: anytype, format: json.Format) !void {
    const bytes = try json.stringify(gpa, value, .{ .format = format });
    std.mem.doNotOptimizeAway(bytes.ptr);
    gpa.free(bytes);
}

fn writeStd(gpa: Allocator, value: anytype, indented: bool) !void {
    const text = try std.json.Stringify.valueAlloc(gpa, value, .{ .whitespace = if (indented) .indent_2 else .minified });
    std.mem.doNotOptimizeAway(text.ptr);
    gpa.free(text);
}

fn lookupOurs(gpa: Allocator, text: []const u8) !void {
    const doc = try json.parse(gpa, text, .{});
    defer doc.deinit();
    var found: usize = 0;
    for (doc.root.keys()) |key| found += @intFromBool(doc.root.get(key) != .null);
    if (found != doc.root.len()) return error.Lost;
    std.mem.doNotOptimizeAway(found);
}

fn lookupStd(gpa: Allocator, text: []const u8) !void {
    const parsed = try std.json.parseFromSlice(std.json.Value, gpa, text, .{});
    defer parsed.deinit();
    var found: usize = 0;
    for (parsed.value.object.keys()) |key| found += @intFromBool(parsed.value.object.get(key) != null);
    if (found != parsed.value.object.count()) return error.Lost;
    std.mem.doNotOptimizeAway(found);
}

// -------------------------------------------------------------------------
// The documents
// -------------------------------------------------------------------------

fn makeMap(arena: Allocator, random: std.Random) !Map {
    const size = 256;
    const layers = try arena.alloc(Map.Layer, 4);
    for (layers, 0..) |*layer, i| {
        const data = try arena.alloc(u32, size * size);
        for (data) |*tile| tile.* = if (random.uintLessThan(u8, 4) == 0) random.uintLessThan(u32, 400) else 0;
        layer.* = .{ .name = try arena.print("layer {d}", .{i}), .data = data, .opacity = 1, .visible = i != 3 };
    }
    const objects = try arena.alloc(Map.MapObject, 2000);
    for (objects, 0..) |*object, i| object.* = .{
        .id = @intCast(i),
        .name = try arena.print("spawn_{d}", .{i}),
        .x = random.float(f32) * 4096,
        .y = random.float(f32) * 4096,
        .properties = .{ .hp = random.intRangeAtMost(i32, 1, 500), .team = if (random.boolean()) "red" else "blue" },
    };
    return .{ .width = size, .height = size, .tilewidth = 16, .layers = layers, .objects = objects };
}

fn makeRecords(arena: Allocator, random: std.Random) ![]const Record {
    const cities = [_][]const u8{ "Budapest", "Szeged", "Debrecen", "Zürich", "東京", "São Paulo" };
    const records = try arena.alloc(Record, 20_000);
    for (records, 0..) |*record, i| record.* = .{
        .id = @intCast(i),
        .name = try arena.print("Player {d}", .{i}),
        .email = try arena.print("player{d}@example.com", .{i}),
        .tags = if (random.boolean()) &.{ "mage", "healer" } else &.{"rogue"},
        .active = random.boolean(),
        .score = @round(random.float(f64) * 100_000) / 100,
        .address = .{ .city = cities[random.uintLessThan(usize, cities.len)], .zip = try arena.print("{d:0>5}", .{random.uintLessThan(u32, 99999)}) },
        .bio = "Likes \"quoted\" things,\nnew lines, and café au lait.",
    };
    return records;
}

fn makeStrings(arena: Allocator, random: std.Random) !std.array_hash_map.String([]const u8) {
    var table: std.array_hash_map.String([]const u8) = .empty;
    const words = [_][]const u8{ "Start", "the", "game", "Options", "Quit", "Continue", "Load", "Save", "Volume", "Inventory" };
    for (0..20_000) |i| {
        const key = try arena.print("ui.screen{d}.label{d}", .{ i / 50, i % 50 });
        const value = try arena.print("{s} {s} {s}", .{
            words[random.uintLessThan(usize, words.len)],
            words[random.uintLessThan(usize, words.len)],
            words[random.uintLessThan(usize, words.len)],
        });
        try table.put(arena, key, value);
    }
    return table;
}

fn makePrefabs(arena: Allocator, random: std.Random) ![]const Prefab {
    const meshes = [_][]const u8{ "meshes/crate.mesh", "meshes/barrel.mesh", "meshes/tree_oak.mesh", "meshes/rock_large.mesh", "meshes/lamp_post.mesh" };
    const all_tags = [_][]const u8{ "static", "navmesh", "shadow", "pickup", "destructible" };
    const prefabs = try arena.alloc(Prefab, 1000);
    for (prefabs, 0..) |*p, i| {
        const n_tags = random.uintLessThan(usize, all_tags.len);
        p.* = .{
            .name = try arena.print("prefab_{d}", .{i}),
            .position = .{ random.float(f32) * 200 - 100, random.float(f32) * 20, random.float(f32) * 200 - 100 },
            .rotation = .{ 0, random.float(f32), 0, 1 },
            .scale = .{ 1, 1, 1 },
            .mesh = meshes[random.uintLessThan(usize, meshes.len)],
            .material = try arena.print("materials/m_{d}.mat", .{random.uintLessThan(u32, 64)}),
            .tags = all_tags[0..n_tags],
            .light = if (random.uintLessThan(u8, 4) == 0) .{ .color = .{ 1, 0.9, 0.7 }, .intensity = random.float(f32) * 10, .range = 12 } else null,
            .collider = .{ .kind = random.enumValue(@FieldType(@FieldType(Prefab, "collider"), "kind")), .size = .{ 1, 2, 1 } },
        };
    }
    return prefabs;
}

// -------------------------------------------------------------------------
// Timing, and fluxion-bench-v1
// -------------------------------------------------------------------------

fn millis(ns: u64) f64 {
    return @as(f64, @floatFromInt(ns)) / std.time.ns_per_ms;
}

/// A duration in the unit that suits it, twelve columns wide.
const Duration = struct {
    ns: u64,

    pub fn format(d: Duration, w: *Io.Writer) Io.Writer.Error!void {
        const ns: f64 = @floatFromInt(d.ns);
        if (d.ns < 10_000) {
            try w.print("{d:>9} ns", .{d.ns});
        } else if (d.ns < 10 * std.time.ns_per_ms) {
            try w.print("{d:>9.2} us", .{ns / std.time.ns_per_us});
        } else {
            try w.print("{d:>9.2} ms", .{ns / std.time.ns_per_ms});
        }
    }
};

fn ratio(a: u64, b: u64) f64 {
    return @as(f64, @floatFromInt(a)) / @as(f64, @floatFromInt(@max(b, 1)));
}

const Extra = struct { key: []const u8, value: f64 };

const Result = struct {
    name: []const u8,
    ns_median: u64,
    ns_p95: u64,
    iters: u64,
    /// Bytes read or written per operation, for MB/s; 0 where that means nothing.
    bytes: u64,
    /// Things handled per operation (records, keys, files), for a rate of those.
    items: u64,
    extras: [4]Extra = undefined,
    extra_count: usize = 0,

    fn addExtra(r: *Result, key: []const u8, value: f64) void {
        r.extras[r.extra_count] = .{ .key = key, .value = value };
        r.extra_count += 1;
    }

    fn spreadPercent(r: Result) f64 {
        return 100 * @as(f64, @floatFromInt(r.ns_p95 - r.ns_median)) / @as(f64, @floatFromInt(@max(r.ns_median, 1)));
    }

    fn mbPerSecond(r: Result) f64 {
        return @as(f64, @floatFromInt(r.bytes)) / (1024 * 1024) / (@as(f64, @floatFromInt(@max(r.ns_median, 1))) / std.time.ns_per_s);
    }

    fn perSecond(r: Result, count: u64) f64 {
        return @as(f64, @floatFromInt(count)) / (@as(f64, @floatFromInt(@max(r.ns_median, 1))) / std.time.ns_per_s);
    }
};

const Harness = struct {
    gpa: Allocator,
    io: Io,
    arena: Allocator,
    out: *Io.Writer,
    rounds: usize,
    only: ?[]const u8,
    results: std.ArrayList(Result) = .empty,

    const min_round_ns = 30 * std.time.ns_per_ms;
    const max_rounds = 64;

    fn header(h: *Harness) !void {
        try h.out.print("{s:<40}{s:>12}{s:>12}{s:>10}{s:>8}\n", .{ "case", "median", "p95", "MB/s", "spread" });
        try h.out.flush();
    }

    fn find(h: *Harness, name: []const u8) ?Result {
        for (h.results.items) |r| if (std.mem.eql(u8, r.name, name)) return r;
        return null;
    }

    /// Times `f(args...)`, which is one operation. Each round repeats it
    /// until the round has taken at least 30 ms.
    fn run(h: *Harness, name: []const u8, bytes: u64, items: u64, comptime f: anytype, args: anytype) !void {
        if (h.only) |o| if (std.mem.indexOf(u8, name, o) == null) return;
        const rounds = @min(h.rounds, max_rounds);

        // Warm up, then find how many operations fill a round.
        try @call(.auto, f, args);
        var reps: u64 = 1;
        while (true) {
            const t = Io.Timestamp.now(h.io, .awake);
            for (0..reps) |_| try @call(.auto, f, args);
            const took = nanosSince(h.io, t);
            if (took >= min_round_ns) break;
            reps = if (took == 0) reps * 16 else @max(reps + 1, reps * min_round_ns / took + reps / 8);
        }

        var samples: [max_rounds]u64 = undefined;
        for (samples[0..rounds]) |*s| {
            const t = Io.Timestamp.now(h.io, .awake);
            for (0..reps) |_| try @call(.auto, f, args);
            s.* = nanosSince(h.io, t) / reps;
        }
        const sorted = samples[0..rounds];
        std.mem.sort(u64, sorted, {}, std.sort.asc(u64));
        const p95_index = @min(sorted.len - 1, (sorted.len * 95 + 99) / 100 - 1);
        const r: Result = .{
            .name = name,
            .ns_median = sorted[sorted.len / 2],
            .ns_p95 = sorted[p95_index],
            .iters = reps * rounds,
            .bytes = bytes,
            .items = items,
        };
        try h.results.append(h.arena, r);
        try h.out.print("{s:<40}{f}{f}{d:>10.1}{d:>7.1}%\n", .{ name, Duration{ .ns = r.ns_median }, Duration{ .ns = r.ns_p95 }, r.mbPerSecond(), r.spreadPercent() });
        try h.out.flush();
    }

    fn writeJson(h: *Harness, path: []const u8) !void {
        var j: Io.Writer.Allocating = .init(h.gpa);
        defer j.deinit();
        const w = &j.writer;
        try w.print("{{\"schema\": \"fluxion-bench-v1\", \"lib\": \"{s}\", \"machine\": {{\"cpu\": \"{s}\", \"arch\": \"{s}\", \"os\": \"{s}\"}}, \"optimize\": \"{s}\", \"rounds\": {d},\n \"results\": [\n", .{
            lib_name, builtin.cpu.model.name, @tagName(builtin.cpu.arch), @tagName(builtin.os.tag), @tagName(builtin.mode), @min(h.rounds, max_rounds),
        });
        for (h.results.items, 0..) |r, k| {
            try w.print("  {{\"lib\": \"{s}\", \"case\": \"{s}\", \"better\": \"lower\", \"ns_median\": {d}, \"ns_p95\": {d}, \"bytes\": {d}, \"iters\": {d}, \"extra\": {{\"spread_pct\": {d:.2}, \"ops_s\": {d:.2}", .{
                lib_name, r.name, r.ns_median, r.ns_p95, r.bytes, r.iters, r.spreadPercent(), r.perSecond(1),
            });
            if (r.bytes > 0) try w.print(", \"mb_s\": {d:.2}", .{r.mbPerSecond()});
            if (r.items > 0) try w.print(", \"items\": {d}, \"items_s\": {d:.2}", .{ r.items, r.perSecond(r.items) });
            for (r.extras[0..r.extra_count]) |e| try w.print(", \"{s}\": {d:.3}", .{ e.key, e.value });
            try w.print("}}}}{s}\n", .{if (k + 1 < h.results.items.len) "," else ""});
        }
        try w.writeAll(" ]}\n");
        try Io.Dir.cwd().writeFile(h.io, .{ .sub_path = path, .data = j.written() });
        try h.out.print("wrote {s}\n", .{path});
    }
};

fn nanosSince(io: Io, start: Io.Timestamp) u64 {
    const elapsed = start.durationTo(Io.Timestamp.now(io, .awake));
    return @intCast(elapsed.nanoseconds);
}
