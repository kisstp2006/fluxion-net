// SPDX-License-Identifier: BSD-2-Clause

const std = @import("std");

const c_flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror" };
const c_shared_flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror", "-DFX_NET_SHARED", "-DFX_NET_BUILD" };
const core_dir = "Code/EnginePlugins/Net/";

/// Mbed TLS's own sources (library/*.c of 3.6.8), built as its project does,
/// with Fluxion Net's changes to its configuration.
const mbedtls_config = "-DMBEDTLS_USER_CONFIG_FILE=\"fluxion_net_mbedtls_config.h\"";
const mbedtls_flags = &.{ "-std=c99", "-O2", mbedtls_config };
const mbedtls_sources = [_][]const u8{
    "aes.c",
    "aesce.c",
    "aesni.c",
    "aria.c",
    "asn1parse.c",
    "asn1write.c",
    "base64.c",
    "bignum.c",
    "bignum_core.c",
    "bignum_mod.c",
    "bignum_mod_raw.c",
    "block_cipher.c",
    "camellia.c",
    "ccm.c",
    "chacha20.c",
    "chachapoly.c",
    "cipher.c",
    "cipher_wrap.c",
    "cmac.c",
    "constant_time.c",
    "ctr_drbg.c",
    "debug.c",
    "des.c",
    "dhm.c",
    "ecdh.c",
    "ecdsa.c",
    "ecjpake.c",
    "ecp.c",
    "ecp_curves.c",
    "ecp_curves_new.c",
    "entropy.c",
    "entropy_poll.c",
    "error.c",
    "gcm.c",
    "hkdf.c",
    "hmac_drbg.c",
    "lmots.c",
    "lms.c",
    "md.c",
    "md5.c",
    "memory_buffer_alloc.c",
    "mps_reader.c",
    "mps_trace.c",
    "net_sockets.c",
    "nist_kw.c",
    "oid.c",
    "padlock.c",
    "pem.c",
    "pk.c",
    "pk_ecc.c",
    "pk_wrap.c",
    "pkcs12.c",
    "pkcs5.c",
    "pkcs7.c",
    "pkparse.c",
    "pkwrite.c",
    "platform.c",
    "platform_util.c",
    "poly1305.c",
    "psa_crypto.c",
    "psa_crypto_aead.c",
    "psa_crypto_cipher.c",
    "psa_crypto_client.c",
    "psa_crypto_driver_wrappers_no_static.c",
    "psa_crypto_ecp.c",
    "psa_crypto_ffdh.c",
    "psa_crypto_hash.c",
    "psa_crypto_mac.c",
    "psa_crypto_pake.c",
    "psa_crypto_random.c",
    "psa_crypto_rsa.c",
    "psa_crypto_se.c",
    "psa_crypto_slot_management.c",
    "psa_crypto_storage.c",
    "psa_its_file.c",
    "psa_util.c",
    "ripemd160.c",
    "rsa.c",
    "rsa_alt_helpers.c",
    "sha1.c",
    "sha256.c",
    "sha3.c",
    "sha512.c",
    "ssl_cache.c",
    "ssl_ciphersuites.c",
    "ssl_client.c",
    "ssl_cookie.c",
    "ssl_debug_helpers_generated.c",
    "ssl_msg.c",
    "ssl_ticket.c",
    "ssl_tls.c",
    "ssl_tls12_client.c",
    "ssl_tls12_server.c",
    "ssl_tls13_client.c",
    "ssl_tls13_generic.c",
    "ssl_tls13_keys.c",
    "ssl_tls13_server.c",
    "threading.c",
    "timing.c",
    "version.c",
    "version_features.c",
    "x509.c",
    "x509_create.c",
    "x509_crl.c",
    "x509_crt.c",
    "x509_csr.c",
    "x509write.c",
    "x509write_crt.c",
    "x509write_csr.c",
};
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
    const posix_tls = target.result.os.tag != .windows and !target.result.cpu.arch.isWasm();
    const flags: []const []const u8 = if (linkage == .dynamic)
        (if (posix_tls) &.{ "-std=c11", "-Wall", "-Wextra", "-Werror", "-DFX_NET_SHARED", "-DFX_NET_BUILD", mbedtls_config } else c_shared_flags)
    else
        (if (posix_tls) &.{ "-std=c11", "-Wall", "-Wextra", "-Werror", mbedtls_config } else c_flags);
    m.addCSourceFile(.{ .file = b.path(core_dir ++ "Implementation/fluxion_net.c"), .flags = flags });
    if (target.result.os.tag == .windows) {
        m.linkSystemLibrary("ws2_32", .{});
        m.linkSystemLibrary("secur32", .{});
    } else if (!target.result.cpu.arch.isWasm()) {
        // HTTPS on Linux and Android: Mbed TLS, built into the core. Fetched
        // only for these targets.
        if (b.lazyDependency("mbedtls", .{})) |mbedtls| {
            m.addIncludePath(mbedtls.path("include"));
            m.addIncludePath(b.path(core_dir ++ "Implementation/Posix"));
            m.addCSourceFiles(.{ .root = mbedtls.path("library"), .files = &mbedtls_sources, .flags = mbedtls_flags });
        }
    }
    const lib = b.addLibrary(.{ .name = name, .linkage = linkage, .root_module = m });
    // Its stack probes (__chkstk_ms on Windows) come from compiler-rt, which a
    // C3 or C program linking this library does not otherwise have.
    if (linkage == .static) lib.bundle_compiler_rt = true;
    lib.installHeader(b.path(core_dir ++ "fluxion_net.h"), "fluxion_net.h");
    lib.installHeader(b.dependency("fluxion_foundation", .{}).path("Code/Foundation/Basics/fluxion_basics.h"), "fluxion_basics.h");
    return lib;
}
