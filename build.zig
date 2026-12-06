// SPDX-License-Identifier: BSD-2-Clause

const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    const mod = b.addModule("fluxion_net", .{
        .root_source_file = b.path("src/root.zig"),
        .target = target,
        .optimize = optimize,
    });

    // The page's half, for a program that runs in a browser: installed beside
    // its module as `fluxion-net.js`. Taken by name:
    //   dep.namedLazyPath("fluxion-net.js")
    b.addNamedLazyPath("fluxion-net.js", b.path("src/fluxion-net.js"));

    const tests = b.addTest(.{ .name = "fluxion-net-tests", .root_module = mod });
    b.step("test", "Run the tests").dependOn(&b.addRunArtifact(tests).step);

    // zig build bench [-- --out net.json]: requests timed against a server
    // the bench runs on 127.0.0.1. Always optimised: a debug build's timings
    // say nothing, so the library is built again for it, optimised too.
    const bench_optimize: @TypeOf(optimize) = if (optimize == .debug) .fast else optimize;
    const bench_lib = b.createModule(.{
        .root_source_file = b.path("src/root.zig"),
        .target = target,
        .optimize = bench_optimize,
    });
    const bench_mod = b.createModule(.{
        .root_source_file = b.path("bench/bench.zig"),
        .target = target,
        .optimize = bench_optimize,
        .imports = &.{.{ .name = "fluxion_net", .module = bench_lib }},
    });
    const bench = b.addExecutable(.{ .name = "fluxion-net-bench", .root_module = bench_mod });
    const run_bench = b.addRunArtifact(bench);
    run_bench.addPassthruArgs();
    b.step("bench", "Time requests over loopback").dependOn(&run_bench.step);
}
