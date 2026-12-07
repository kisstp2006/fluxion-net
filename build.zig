// SPDX-License-Identifier: BSD-2-Clause

const std = @import("std");

const c_flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror" };
const c_shared_flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror", "-DFX_NET_SHARED", "-DFX_NET_BUILD" };
const core_dir = "Code/EnginePlugins/Net/";
const test_dir = "UnitTests/EnginePluginsTest/Net/";

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    // The core is always optimised: a Debug build of it says nothing.
    const core_optimize: std.lang.Optimize = if (optimize == .debug) .fast else optimize;

    const static = coreLibrary(b, target, core_optimize, "fluxion_net_static", .static);
    const native = b.step("native", "Build the C core as a static library and, but in a browser, a shared one, with its header");
    native.dependOn(&b.addInstallArtifact(static, .{}).step);
    const web = target.result.cpu.arch.isWasm();
    const shared = if (web) null else coreLibrary(b, target, core_optimize, "fluxion_net", .dynamic);
    if (shared) |lib| native.dependOn(&b.addInstallArtifact(lib, .{}).step);
    b.getInstallStep().dependOn(native);

    // The page's half, for a program that runs in a browser: installed beside
    // its module as `fluxion-net.js`. Taken by name:
    //   dep.namedLazyPath("fluxion-net.js")
    b.addNamedLazyPath("fluxion-net.js", b.path(core_dir ++ "Implementation/Web/fluxion-net.js"));

    // zig build test [-- --internet]: the C API against a server on this
    // machine; with --internet, HTTPS against the internet too.
    const c_test_mod = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = true });
    includes(b, c_test_mod);
    c_test_mod.addIncludePath(b.path(test_dir));
    c_test_mod.addCSourceFile(.{ .file = b.path(test_dir ++ "native_c.c"), .flags = c_flags });
    c_test_mod.linkLibrary(static);
    const c_test = b.addExecutable(.{ .name = "fluxion-net-c-tests", .root_module = c_test_mod });
    const run_c_test = b.addRunArtifact(c_test);
    run_c_test.addPassthruArgs();
    run_c_test.expectExitCode(0);
    b.step("test", "Run the C API tests").dependOn(&run_c_test.step);

    // zig build bench [-- --out net.json]: requests timed against a server the
    // bench runs on 127.0.0.1 (or, with --server URL, one already running).
    const bench_mod = b.createModule(.{ .target = target, .optimize = core_optimize, .link_libc = true });
    includes(b, bench_mod);
    bench_mod.addCSourceFile(.{ .file = b.path("Tools/Bench/bench.c"), .flags = c_flags });
    bench_mod.linkLibrary(static);
    const bench = b.addExecutable(.{ .name = "fluxion-net-bench", .root_module = bench_mod });
    b.installArtifact(bench);
    const run_bench = b.addRunArtifact(bench);
    run_bench.addPassthruArgs();
    b.step("bench", "Time requests over loopback").dependOn(&run_bench.step);

    if (shared) |lib| {
        // zig build test-managed: the C# layer against the shared library.
        const dotnet = b.option([]const u8, "dotnet", "Path to the .NET SDK's dotnet") orelse "dotnet";
        const managed = b.addSystemCommand(&.{ dotnet, "run", "--project" });
        managed.addFileArg(b.path(test_dir ++ "Fluxion.Net.Tests/Fluxion.Net.Tests.csproj"));
        managed.addArgs(&.{ "--configuration", "Release" });
        managed.addDirectoryArg2(lib.getEmittedBin().dirname(), .{ .prefix = "--property:FluxionNetNativeDir=", .make_absolute = true });
        b.step("test-managed", "Run the C# layer's tests (.NET 10)").dependOn(&managed.step);
    }

    // zig build test-c3: the C3 module's tests, against the static library.
    const c3c = b.option([]const u8, "c3c", "Path to the C3 compiler (c3c)") orelse "c3c";
    const c3 = b.addSystemCommand(&.{ c3c, "compile-test", "--test-quiet" });
    c3.addFileArg2(b.path(core_dir ++ "C3/fluxion_net.c3"), .{ .make_absolute = true });
    c3.addFileArg2(b.path(test_dir ++ "fluxion_net_test.c3"), .{ .make_absolute = true });
    c3.addArg("-l");
    c3.addFileArg2(static.getEmittedBin(), .{ .make_absolute = true });
    if (target.result.os.tag == .windows) c3.addArgs(&.{ "-l", "ws2_32", "-l", "secur32" });
    c3.addArg("--obj-out");
    _ = c3.addOutputDirectoryArg2("c3-obj", .{ .make_absolute = true });
    c3.addArg("-o");
    _ = c3.addOutputFileArg2("fluxion-net-c3-tests", .{ .make_absolute = true });
    const c3_scratch = b.addWriteFiles();
    _ = c3_scratch.add("README", "c3c working directory");
    c3.setCwd(c3_scratch.getDirectory());
    b.step("test-c3", "Run the C3 module's tests").dependOn(&c3.step);
}

/// The headers the core and everything over it include: its own and the
/// Fluxion Foundation's.
fn includes(b: *std.Build, m: *std.Build.Module) void {
    m.addIncludePath(b.path(core_dir));
    m.addIncludePath(b.path(core_dir ++ "Implementation"));
    const foundation = b.dependency("fluxion_foundation", .{});
    m.addIncludePath(foundation.path("Code/Foundation/Basics"));
    m.addIncludePath(foundation.path("Code/Foundation/Testing"));
}

fn coreLibrary(
    b: *std.Build,
    target: std.Build.ResolvedTarget,
    optimize: std.lang.Optimize,
    name: []const u8,
    linkage: std.builtin.LinkMode,
) *std.Build.Step.Compile {
    const m = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = true, .pic = true });
    includes(b, m);
    m.addCSourceFile(.{ .file = b.path(core_dir ++ "Implementation/fluxion_net.c"), .flags = if (linkage == .dynamic) c_shared_flags else c_flags });
    if (target.result.os.tag == .windows) {
        m.linkSystemLibrary("ws2_32", .{});
        m.linkSystemLibrary("secur32", .{});
    }
    const lib = b.addLibrary(.{ .name = name, .linkage = linkage, .root_module = m });
    // Its stack probes (__chkstk_ms on Windows) come from compiler-rt, which a
    // C3 or C program linking this library does not otherwise have.
    if (linkage == .static) lib.bundle_compiler_rt = true;
    lib.installHeader(b.path(core_dir ++ "fluxion_net.h"), "fluxion_net.h");
    lib.installHeader(b.dependency("fluxion_foundation", .{}).path("Code/Foundation/Basics/fluxion_basics.h"), "fluxion_basics.h");
    return lib;
}
