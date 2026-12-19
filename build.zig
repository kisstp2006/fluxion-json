// SPDX-License-Identifier: MIT OR Apache-2.0

const std = @import("std");

const c_flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror" };
const c_shared_flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror", "-DFX_JSON_SHARED", "-DFX_JSON_BUILD" };

/// Where the C core, its C3 module and its C# binding live.
const module_dir = "Code/Foundation/Serialization";
const tests_dir = "UnitTests/FoundationTest/Serialization";

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    // The C core, always optimised: it is every token's hot loop, and a Debug
    // build of a program that loads a scene should not pay -O0 for each byte
    // of it. Small stays small.
    const core_optimize: std.lang.Optimize = if (optimize == .small) .small else .fast;
    const core = coreLibrary(b, target, core_optimize, "fluxion_json_static", .static);

    const mod = library(b, target, optimize, core);

    const test_step = b.step("test", "Run the test suite");
    test_step.dependOn(&b.addRunArtifact(b.addTest(.{
        .name = "fluxion-json-tests",
        .root_module = mod,
    })).step);
    test_step.dependOn(&wasmCheck(b).step);

    const docs_lib = b.addLibrary(.{ .name = "fluxion-json", .root_module = mod });
    const install_docs = b.addInstallDirectory(.{
        .source_dir = docs_lib.getEmittedDocs(),
        .install_dir = .prefix,
        .install_subdir = "docs",
    });
    b.step("docs", "Generate API documentation into zig-out/docs").dependOn(&install_docs.step);

    const demo_mod = b.createModule(.{
        .root_source_file = b.path("Data/Samples/demo.zig"),
        .target = target,
        .optimize = optimize,
        .imports = &.{.{ .name = "fluxion_json", .module = mod }},
    });
    const demo = b.addExecutable(.{ .name = "fluxion-json-demo", .root_module = demo_mod });
    b.installArtifact(demo);

    const run_demo = b.addRunArtifact(demo);
    run_demo.step.dependOn(b.getInstallStep());
    run_demo.addPassthruArgs();
    b.step("example", "A tour: read, change, write, load and save").dependOn(&run_demo.step);

    test_step.dependOn(&b.addRunArtifact(b.addTest(.{
        .name = "fluxion-json-demo-tests",
        .root_module = demo_mod,
    })).step);

    // zig build bench [-- --out json.json]: against std.json and CBOR against
    // text, written as fluxion-bench-v1 when asked. Always optimised, the
    // library too: an imported module keeps its own mode, so it gets a copy
    // built the bench's way (the C core already is).
    const bench_optimize: std.lang.Optimize = if (optimize == .debug) .fast else optimize;
    const bench_mod = b.createModule(.{
        .root_source_file = b.path("Data/Samples/bench.zig"),
        .target = target,
        .optimize = bench_optimize,
        .imports = &.{.{ .name = "fluxion_json", .module = library(b, target, bench_optimize, core) }},
    });
    const bench = b.addExecutable(.{ .name = "fluxion-json-bench", .root_module = bench_mod });
    const run_bench = b.addRunArtifact(bench);
    run_bench.addPassthruArgs();
    b.step("bench", "Time reading and writing against std.json").dependOn(&run_bench.step);
    b.step("bench-exe", "Build the bench program into zig-out/bin").dependOn(&b.addInstallArtifact(bench, .{}).step);

    addNative(b, target, optimize, core_optimize, core, test_step);
}

/// The Zig API: `src/` on the C core. Consumers do
///   const json = @import("fluxion_json");
/// (`b.addModule` once, for them; the bench's own copy is not exported.)
fn library(
    b: *std.Build,
    target: std.Build.ResolvedTarget,
    optimize: std.lang.Optimize,
    core: *std.Build.Step.Compile,
) *std.Build.Module {
    const options: std.Build.Module.CreateOptions = .{
        .root_source_file = b.path("src/root.zig"),
        .target = target,
        .optimize = optimize,
        .imports = &.{.{ .name = "c_api", .module = cApi(b, target, optimize) }},
    };
    const mod = if (b.modules.get("fluxion_json") == null) b.addModule("fluxion_json", options) else b.createModule(options);
    mod.linkLibrary(core);
    return mod;
}

/// The C core as a library of its own, so it keeps its optimisation
/// whatever the module that links it is built as.
fn coreLibrary(
    b: *std.Build,
    target: std.Build.ResolvedTarget,
    optimize: std.lang.Optimize,
    name: []const u8,
    linkage: std.builtin.LinkMode,
) *std.Build.Step.Compile {
    // The core needs nothing from the C library but memcpy, memmove, memset
    // and memcmp, which the program it is linked into (or the compiler's
    // runtime, bundled into the shared library) supplies. So it is built
    // without one: a consumer's C library settings (the Android NDK's libc
    // file) do not reach a dependency's own library, and with no C library
    // to find there is nothing for them to miss. A Windows DLL is the
    // exception: its entry point comes from the C runtime.
    const static = linkage == .static;
    const m = b.createModule(.{
        .target = target,
        .optimize = optimize,
        .link_libc = !static and target.result.os.tag == .windows,
        .pic = true,
    });
    m.addIncludePath(b.path(module_dir));
    useFoundation(b, m);
    m.addIncludePath(b.dependency("fluxion_foundation", .{}).path("Code/Foundation/Basics/freestanding"));
    m.addCSourceFile(.{
        .file = b.path(module_dir ++ "/Implementation/fluxion_json.c"),
        .flags = if (static) c_flags else c_shared_flags,
    });
    const lib = b.addLibrary(.{ .name = name, .linkage = linkage, .root_module = m });
    lib.installHeader(b.path(module_dir ++ "/fluxion_json.h"), "fluxion_json.h");
    lib.installHeader(b.dependency("fluxion_foundation", .{}).path("Code/Foundation/Basics/fluxion_basics.h"), "fluxion_basics.h");
    return lib;
}

/// The library's C API as Zig sees it: its header translated.
fn cApi(b: *std.Build, target: std.Build.ResolvedTarget, optimize: std.lang.Optimize) *std.Build.Module {
    const translate = b.addTranslateC(.{
        .root_source_file = b.path(module_dir ++ "/fluxion_json.h"),
        .target = target,
        .optimize = optimize,
        // The header needs only the compiler's own stdint, stddef and stdbool.
        .link_libc = false,
    });
    useFoundation(b, translate);
    return translate.createModule();
}

/// The library built for a browser, so a change that would not compile for
/// `wasm32-freestanding` fails the suite rather than a page. See
/// `src/wasm_check.zig`.
fn wasmCheck(b: *std.Build) *std.Build.Step.Compile {
    const target = b.resolveTargetQuery(.{ .cpu_arch = .wasm32, .os_tag = .freestanding });
    const json = b.createModule(.{
        .root_source_file = b.path("src/root.zig"),
        .target = target,
        .optimize = .small,
        .imports = &.{.{ .name = "c_api", .module = cApi(b, target, .small) }},
    });
    json.linkLibrary(coreLibrary(b, target, .small, "fluxion_json_wasm", .static));
    const check = b.addExecutable(.{
        .name = "fluxion-json-wasm-check",
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/wasm_check.zig"),
            .target = target,
            .optimize = .small,
            .imports = &.{.{ .name = "fluxion_json", .module = json }},
        }),
    });
    check.entry = .disabled;
    check.rdynamic = true;
    return check;
}

/// The C core for everything that is not Zig: a shared library (C#, C3,
/// anything with a C ABI), a static one, and the tests that use them.
fn addNative(
    b: *std.Build,
    target: std.Build.ResolvedTarget,
    optimize: std.lang.Optimize,
    core_optimize: std.lang.Optimize,
    static: *std.Build.Step.Compile,
    test_step: *std.Build.Step,
) void {
    const shared = coreLibrary(b, target, core_optimize, "fluxion_json", .dynamic);
    const native = b.step("native", "Build the C core as a shared and a static library, with its header");
    native.dependOn(&b.addInstallArtifact(static, .{}).step);
    native.dependOn(&b.addInstallArtifact(shared, .{}).step);
    b.getInstallStep().dependOn(native);

    // zig build test-native: the C API from C.
    const c_test_mod = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = true });
    c_test_mod.addIncludePath(b.path(module_dir));
    useFoundation(b, c_test_mod);
    c_test_mod.addCSourceFile(.{ .file = b.path(tests_dir ++ "/fluxion_json_test.c"), .flags = c_flags });
    c_test_mod.linkLibrary(static);
    const c_test = b.addExecutable(.{ .name = "fluxion-json-c-tests", .root_module = c_test_mod });
    const run_c_test = b.addRunArtifact(c_test);
    run_c_test.expectExitCode(0);
    const native_tests = b.step("test-native", "Run the C API tests");
    native_tests.dependOn(&run_c_test.step);
    test_step.dependOn(native_tests);

    // zig build test-managed: the C# binding against the shared library.
    const dotnet = b.option([]const u8, "dotnet", "Path to the .NET SDK's dotnet") orelse "dotnet";
    const managed = b.addSystemCommand(&.{ dotnet, "run", "--project" });
    managed.addFileArg(b.path(tests_dir ++ "/Managed/Fluxion.Json.Tests.csproj"));
    managed.addArgs(&.{ "--configuration", "Release" });
    // The directory the shared library was built into, wherever that is.
    managed.addDirectoryArg2(shared.getEmittedBin().dirname(), .{ .prefix = "--property:FluxionJsonNativeDir=", .make_absolute = true });
    b.step("test-managed", "Run the C# binding's tests (.NET 10)").dependOn(&managed.step);

    // zig build test-c3: the C3 module's tests, linked against the static
    // library. c3c is looked for on PATH unless -Dc3c says where.
    const c3c = b.option([]const u8, "c3c", "Path to the C3 compiler (c3c)") orelse "c3c";
    const c3 = b.addSystemCommand(&.{ c3c, "compile-test", "--test-quiet" });
    c3.addFileArg2(b.path(module_dir ++ "/C3/fluxion_json.c3"), .{ .make_absolute = true });
    c3.addFileArg2(b.path(tests_dir ++ "/fluxion_json_test.c3"), .{ .make_absolute = true });
    c3.addArg("-l");
    c3.addFileArg2(static.getEmittedBin(), .{ .make_absolute = true });
    c3.addArg("--obj-out");
    _ = c3.addOutputDirectoryArg2("c3-obj", .{ .make_absolute = true });
    c3.addArg("-o");
    _ = c3.addOutputFileArg2("fluxion-json-c3-tests", .{ .make_absolute = true });
    // c3c leaves a build/ directory wherever it runs; somewhere that is not
    // the source tree.
    const c3_scratch = b.addWriteFiles();
    _ = c3_scratch.add("README", "c3c working directory");
    c3.setCwd(c3_scratch.getDirectory());
    b.step("test-c3", "Run the C3 module's tests").dependOn(&c3.step);
}

/// The Fluxion Foundation's headers: fluxion_basics.h, which the C header
/// includes, and fluxion_test.h, which the C tests do.
fn useFoundation(b: *std.Build, m: anytype) void {
    const foundation = b.dependency("fluxion_foundation", .{});
    m.addIncludePath(foundation.path("Code/Foundation/Basics"));
    m.addIncludePath(foundation.path("Code/Foundation/Testing"));
}
