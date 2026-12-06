// SPDX-License-Identifier: BSD-2-Clause

//! Requests timed against a server this program runs on 127.0.0.1: nothing
//! leaves the machine.
//!
//!   zig build bench                          timings, printed
//!   zig build bench -- --out net.json        and written as fluxion-bench-v1
//!   zig build bench -- --only burst          only the cases whose name has it
//!   zig build bench -- --rounds 15           more rounds (at most 64)
//!
//! Every round repeats the operation until it has taken at least 30 ms;
//! the numbers are per operation. The server answers from memory on threads
//! of its own, one per connection, and keeps connections alive, so what is
//! timed is the client: copying the request, handing it to a thread,
//! collecting the answer in `update`, and the HTTP on either side.
//!
//! The library has no message format of its own to serialise - a request is
//! a URL, headers and bytes - so the nearest thing, queuing a request with
//! its headers copied, is timed with nothing sent (`net-send-cancel-queued`).

const std = @import("std");
const builtin = @import("builtin");
const net = @import("fluxion_net");

const Allocator = std.mem.Allocator;
const Io = std.Io;
const http = std.http;

const lib_name = "net";
const min_round_ns: u64 = 30 * std.time.ns_per_ms;

const small_body = "hi there";
const large_body_len = 1 << 20;
const echo_body_len = 1024;
const burst_len = 64;

pub fn main(init: std.process.Init) void {
    // Any failure ends the process at once: the server's threads would
    // keep a returning `main` waiting for them.
    runAll(init) catch |err| {
        std.debug.print("bench failed: {t}\n", .{err});
        std.process.exit(1);
    };
}

fn runAll(init: std.process.Init) !void {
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
            rounds = std.math.clamp(try std.fmt.parseInt(usize, value, 10), 1, 64);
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

    // ------------------------------------------------------------- server
    const large = try arena.alloc(u8, large_body_len);
    var prng = std.Random.DefaultPrng.init(0x5eed_0e7);
    prng.random().bytes(large);
    const echo_payload = try arena.alloc(u8, echo_body_len);
    for (echo_payload, 0..) |*b, k| b.* = 'a' + @as(u8, @intCast(k % 26));

    var server: LoopbackServer = undefined;
    try server.start(io, large);

    var url_small_buffer: [64]u8 = undefined;
    var url_echo_buffer: [64]u8 = undefined;
    var url_large_buffer: [64]u8 = undefined;
    const url_small = try server.url(&url_small_buffer, "/small");
    const url_echo = try server.url(&url_echo_buffer, "/echo");
    const url_large = try server.url(&url_large_buffer, "/large");

    var results: std.ArrayList(Result) = .empty;
    try out.print("{s:<36}{s:>12}{s:>12}{s:>8}\n", .{ "case", "median", "p95", "spread" });

    // One small GET, sent and collected; the caller spins on `update` the
    // way a frame loop with nothing else to do would.
    {
        var client: net.Client = .init(gpa, io, .{ .allow_plain_http = true });
        defer client.deinit();
        var ctx: RoundTrip = .{ .client = &client, .request = .{ .url = url_small }, .expect_len = small_body.len };
        if (selected(only, "net-get-small-roundtrip")) {
            const t = try measure(io, gpa, rounds, &ctx, RoundTrip.run);
            try report(arena, out, &results, "net-get-small-roundtrip", t, small_body.len, &.{
                .{ .key = "latency_us", .value = nsToUs(t.ns_median) },
                .{ .key = "requests_per_s", .value = perSecond(t.ns_median, 1) },
            });
        }

        ctx.request = .{ .method = .POST, .url = url_echo, .body = echo_payload, .content_type = "application/octet-stream" };
        ctx.expect_len = echo_body_len;
        if (selected(only, "net-post-1k-echo-roundtrip")) {
            const t = try measure(io, gpa, rounds, &ctx, RoundTrip.run);
            try report(arena, out, &results, "net-post-1k-echo-roundtrip", t, 2 * echo_body_len, &.{
                .{ .key = "latency_us", .value = nsToUs(t.ns_median) },
                .{ .key = "requests_per_s", .value = perSecond(t.ns_median, 1) },
            });
        }

        ctx.request = .{ .url = url_large };
        ctx.expect_len = large_body_len;
        if (selected(only, "net-get-1mib-body")) {
            const t = try measure(io, gpa, rounds, &ctx, RoundTrip.run);
            try report(arena, out, &results, "net-get-1mib-body", t, large_body_len, &.{
                .{ .key = "latency_us", .value = nsToUs(t.ns_median) },
                .{ .key = "mib_per_s", .value = perSecond(t.ns_median, 1) },
            });
        }
    }

    // Sixty-four small GETs sent at once, four on their way at a time, all
    // collected: throughput rather than latency.
    if (selected(only, "net-burst-64-get-small")) {
        var client: net.Client = .init(gpa, io, .{ .allow_plain_http = true, .max_running = 4 });
        defer client.deinit();
        var ctx: Burst = .{ .client = &client, .url = url_small };
        const t = try measure(io, gpa, rounds, &ctx, Burst.run);
        try report(arena, out, &results, "net-burst-64-get-small", t, burst_len * small_body.len, &.{
            .{ .key = "requests", .value = burst_len },
            .{ .key = "requests_per_s", .value = perSecond(t.ns_median, burst_len) },
            .{ .key = "us_per_request", .value = nsToUs(t.ns_median) / burst_len },
        });
    }

    // The same small GET through `std.http.Client` on this thread: what the
    // HTTP and the loopback cost without the library's thread and queue.
    if (selected(only, "net-baseline-std-http-get-small")) {
        var client: http.Client = .{ .allocator = gpa, .io = io };
        defer client.deinit();
        var ctx: StdBaseline = .{ .client = &client, .uri = try std.Uri.parse(url_small) };
        const t = try measure(io, gpa, rounds, &ctx, StdBaseline.run);
        try report(arena, out, &results, "net-baseline-std-http-get-small", t, small_body.len, &.{
            .{ .key = "latency_us", .value = nsToUs(t.ns_median) },
            .{ .key = "requests_per_s", .value = perSecond(t.ns_median, 1) },
        });
    }

    // What a frame pays for `update` with nothing on its way.
    if (selected(only, "net-update-idle")) {
        var client: net.Client = .init(gpa, io, .{});
        defer client.deinit();
        var ctx: Idle = .{ .client = &client };
        const t = try measure(io, gpa, rounds, &ctx, Idle.run);
        try report(arena, out, &results, "net-update-idle", t, 0, &.{});
    }

    // A request with eight headers queued (copied into its own arena) and
    // cancelled before it starts, then collected: the bookkeeping alone.
    if (selected(only, "net-send-cancel-queued")) {
        var client: net.Client = .init(gpa, io, .{ .allow_plain_http = true, .max_running = 0 });
        defer client.deinit();
        var ctx: Queued = .{ .client = &client, .url = url_echo, .body = echo_payload };
        const t = try measure(io, gpa, rounds, &ctx, Queued.run);
        try report(arena, out, &results, "net-send-cancel-queued", t, echo_body_len, &.{
            .{ .key = "headers", .value = Queued.headers.len },
        });
    }

    if (out_path) |path| {
        try writeJson(gpa, io, path, rounds, results.items);
        try out.print("wrote {s}\n", .{path});
    }
    try out.flush();
    // The server's threads are blocked in `accept` and `read`; the process
    // ending is what stops them.
    std.process.exit(0);
}

fn selected(only: ?[]const u8, name: []const u8) bool {
    const o = only orelse return true;
    return std.mem.indexOf(u8, name, o) != null;
}

// -------------------------------------------------------------------------
// The operations
// -------------------------------------------------------------------------

/// Updates until the one request on its way is done, spinning.
fn awaitOne(client: *net.Client) net.Done {
    var into: [1]net.Done = undefined;
    while (true) {
        const done = client.update(&into);
        if (done.len == 1) return done[0];
        std.atomic.spinLoopHint();
    }
}

const RoundTrip = struct {
    client: *net.Client,
    request: net.Request,
    expect_len: usize,

    fn run(ctx: *RoundTrip) !void {
        _ = try ctx.client.send(ctx.request);
        var done = awaitOne(ctx.client);
        defer done.deinit();
        const answer = done.result catch |err| {
            std.debug.print("request failed: {t} ({s})\n", .{ err, done.reason });
            return err;
        };
        if (answer.status != 200 or answer.body.len != ctx.expect_len) return error.UnexpectedAnswer;
        std.mem.doNotOptimizeAway(answer.body[answer.body.len - 1]);
    }
};

const Burst = struct {
    client: *net.Client,
    url: []const u8,

    fn run(ctx: *Burst) !void {
        for (0..burst_len) |_| _ = try ctx.client.send(.{ .url = ctx.url });
        var collected: usize = 0;
        var into: [burst_len]net.Done = undefined;
        while (collected < burst_len) {
            const done = ctx.client.update(&into);
            if (done.len == 0) std.atomic.spinLoopHint();
            for (done) |*d| {
                defer d.deinit();
                const answer = d.result catch |err| return err;
                if (answer.body.len != small_body.len) return error.UnexpectedAnswer;
            }
            collected += done.len;
        }
    }
};

const StdBaseline = struct {
    client: *http.Client,
    uri: std.Uri,

    fn run(ctx: *StdBaseline) !void {
        var req = try ctx.client.request(.GET, ctx.uri, .{});
        defer req.deinit();
        try req.sendBodiless();
        var response = try req.receiveHead(&.{});
        var transfer: [4096]u8 = undefined;
        const reader = response.reader(&transfer);
        var body: [64]u8 = undefined;
        const n = try reader.readSliceShort(&body);
        if (n != small_body.len) return error.UnexpectedAnswer;
        std.mem.doNotOptimizeAway(body[n - 1]);
    }
};

const Idle = struct {
    client: *net.Client,

    fn run(ctx: *Idle) !void {
        var into: [4]net.Done = undefined;
        const done = ctx.client.update(&into);
        std.mem.doNotOptimizeAway(done.len);
    }
};

const Queued = struct {
    client: *net.Client,
    url: []const u8,
    body: []const u8,

    const headers = [_]net.Header{
        .{ .name = "authorization", .value = "Bearer 0123456789abcdef0123456789abcdef" },
        .{ .name = "accept", .value = "application/json" },
        .{ .name = "x-game", .value = "fluxion-bench" },
        .{ .name = "x-build", .value = "1.2.3-bench" },
        .{ .name = "x-session", .value = "5f1e0c3a-7d2b-4e8f-9a6c-1b2d3e4f5a6b" },
        .{ .name = "x-player", .value = "player-0042" },
        .{ .name = "x-region", .value = "eu-central" },
        .{ .name = "cache-control", .value = "no-cache" },
    };

    fn run(ctx: *Queued) !void {
        const id = try ctx.client.send(.{
            .method = .POST,
            .url = ctx.url,
            .headers = &headers,
            .body = ctx.body,
            .content_type = "application/json",
        });
        ctx.client.cancel(id);
        var into: [1]net.Done = undefined;
        const done = ctx.client.update(&into);
        if (done.len != 1) return error.NotCollected;
        done[0].deinit();
    }
};

// -------------------------------------------------------------------------
// The server on 127.0.0.1
// -------------------------------------------------------------------------

const LoopbackServer = struct {
    io: Io,
    listener: Io.net.Server,
    port: u16,
    large: []const u8,
    tasks: Io.Group = .init,

    fn start(s: *LoopbackServer, io: Io, large: []const u8) !void {
        const address = try Io.net.IpAddress.parse("127.0.0.1", 0);
        s.* = .{ .io = io, .listener = try address.listen(io, .{ .reuse_address = true }), .port = 0, .large = large };
        s.port = s.listener.socket.address.getPort();
        try s.tasks.concurrent(io, acceptLoop, .{s});
    }

    fn url(s: *const LoopbackServer, buffer: []u8, path: []const u8) ![]const u8 {
        return std.fmt.bufPrint(buffer, "http://127.0.0.1:{d}{s}", .{ s.port, path });
    }

    fn acceptLoop(s: *LoopbackServer) void {
        while (true) {
            const stream = s.listener.accept(s.io) catch return;
            s.tasks.concurrent(s.io, serveConnection, .{ s, stream }) catch {
                stream.close(s.io);
            };
        }
    }

    fn serveConnection(s: *LoopbackServer, stream: Io.net.Stream) void {
        defer stream.close(s.io);
        var in_buffer: [16 * 1024]u8 = undefined;
        var out_buffer: [16 * 1024]u8 = undefined;
        var reader = stream.reader(s.io, &in_buffer);
        var writer = stream.writer(s.io, &out_buffer);
        var server = http.Server.init(&reader.interface, &writer.interface);
        while (true) {
            var request = server.receiveHead() catch return;
            answer(s, &request) catch return;
        }
    }

    fn answer(s: *LoopbackServer, request: *http.Server.Request) !void {
        const target = request.head.target;
        if (std.mem.eql(u8, target, "/small")) return request.respond(small_body, .{});
        if (std.mem.eql(u8, target, "/large")) return request.respond(s.large, .{});
        if (std.mem.eql(u8, target, "/echo")) {
            var body: [echo_body_len * 2]u8 = undefined;
            var body_buffer: [4096]u8 = undefined;
            const n = try (try request.readerExpectContinue(&body_buffer)).readSliceShort(&body);
            return request.respond(body[0..n], .{});
        }
        return request.respond("no", .{ .status = .not_found });
    }
};

// -------------------------------------------------------------------------
// Timing and the fluxion-bench-v1 file
// -------------------------------------------------------------------------

const Timing = struct { ns_median: u64, ns_p95: u64, iters: u64 };

const Extra = struct { key: []const u8, value: f64 };

const Result = struct {
    case: []const u8,
    ns_median: u64,
    ns_p95: u64,
    iters: u64,
    bytes: u64,
    extra: []const Extra,
};

fn nanosSince(io: Io, start: Io.Timestamp) u64 {
    const elapsed = start.durationTo(Io.Timestamp.now(io, .awake));
    return @intCast(@max(0, elapsed.nanoseconds));
}

/// Runs `op` once to warm up, finds how many runs make a round of at least
/// 30 ms, and times `rounds` such rounds; the figures are per run.
fn measure(io: Io, gpa: Allocator, rounds: usize, ctx: anytype, comptime op: fn (@TypeOf(ctx)) anyerror!void) !Timing {
    try op(ctx);

    var batch: u64 = 1;
    const per_op: u64 = while (true) {
        const t = Io.Timestamp.now(io, .awake);
        for (0..batch) |_| try op(ctx);
        const ns = nanosSince(io, t);
        if (ns >= 3 * std.time.ns_per_ms) break @max(1, ns / batch);
        batch *= if (ns < 100 * std.time.ns_per_us) 10 else 2;
    };
    const reps: u64 = @max(1, std.math.divCeil(u64, min_round_ns, per_op) catch unreachable);

    const samples = try gpa.alloc(u64, rounds);
    defer gpa.free(samples);
    for (samples) |*sample| {
        const t = Io.Timestamp.now(io, .awake);
        for (0..reps) |_| try op(ctx);
        sample.* = nanosSince(io, t) / reps;
    }
    std.mem.sort(u64, samples, {}, std.sort.asc(u64));
    const p95_index = @min(samples.len - 1, (samples.len * 95 + 99) / 100 - 1);
    return .{ .ns_median = samples[samples.len / 2], .ns_p95 = samples[p95_index], .iters = reps * rounds };
}

fn spreadPct(t: Timing) f64 {
    const median: f64 = @floatFromInt(@max(t.ns_median, 1));
    return 100.0 * @as(f64, @floatFromInt(t.ns_p95 - t.ns_median)) / median;
}

fn nsToUs(ns: u64) f64 {
    return @as(f64, @floatFromInt(ns)) / 1000.0;
}

/// How many of something an operation of `ns` does in a second.
fn perSecond(ns: u64, count: f64) f64 {
    return count * 1e9 / @as(f64, @floatFromInt(@max(ns, 1)));
}

fn report(arena: Allocator, out: *Io.Writer, results: *std.ArrayList(Result), case: []const u8, t: Timing, bytes: u64, extra: []const Extra) !void {
    const all = try arena.alloc(Extra, extra.len + 1);
    all[0] = .{ .key = "spread_pct", .value = spreadPct(t) };
    @memcpy(all[1..], extra);
    try results.append(arena, .{ .case = case, .ns_median = t.ns_median, .ns_p95 = t.ns_p95, .iters = t.iters, .bytes = bytes, .extra = all });
    try out.print("{s:<36}{d:>9.3} us{d:>9.3} us{d:>7.1}%", .{ case, nsToUs(t.ns_median), nsToUs(t.ns_p95), spreadPct(t) });
    for (extra) |e| try out.print("  {s}={d:.2}", .{ e.key, e.value });
    try out.writeAll("\n");
    try out.flush();
}

fn writeJson(gpa: Allocator, io: Io, path: []const u8, rounds: usize, results: []const Result) !void {
    var j: Io.Writer.Allocating = .init(gpa);
    defer j.deinit();
    const w = &j.writer;
    try w.print("{{\"schema\": \"fluxion-bench-v1\", \"lib\": \"{s}\", \"machine\": {{\"cpu\": \"{s}\", \"arch\": \"{s}\", \"os\": \"{s}\"}}, \"optimize\": \"{s}\", \"rounds\": {d},\n \"results\": [\n", .{
        lib_name, builtin.cpu.model.name, @tagName(builtin.cpu.arch), @tagName(builtin.os.tag), @tagName(builtin.mode), rounds,
    });
    for (results, 0..) |r, k| {
        try w.print("  {{\"lib\": \"{s}\", \"case\": \"{s}\", \"better\": \"lower\", \"ns_median\": {d}, \"ns_p95\": {d}, \"bytes\": {d}, \"iters\": {d}, \"extra\": {{", .{
            lib_name, r.case, r.ns_median, r.ns_p95, r.bytes, r.iters,
        });
        for (r.extra, 0..) |e, n| try w.print("{s}\"{s}\": {d:.3}", .{ if (n == 0) "" else ", ", e.key, e.value });
        try w.print("}}}}{s}\n", .{if (k + 1 < results.len) "," else ""});
    }
    try w.writeAll(" ]}\n");
    try Io.Dir.cwd().writeFile(io, .{ .sub_path = path, .data = j.written() });
}
