/* SPDX-License-Identifier: BSD-2-Clause */
/* Requests timed against a server on 127.0.0.1: nothing leaves the machine.
 *
 *   zig build bench                          timings, printed
 *   zig build bench -- --out net.json        and written as fluxion-bench-v1
 *   zig build bench -- --only burst          only the cases whose name has it
 *   zig build bench -- --rounds 15           more rounds (at most 64)
 *   fluxion-net-bench --serve                only the server, its URL printed
 *   fluxion-net-bench --server URL           timed against a server already
 *                                            running (one --serve started), so
 *                                            two clients meet the same server
 *
 * Every round repeats the operation until it has taken at least 30 ms; the
 * numbers are per operation. The server answers from memory on a thread per
 * connection and keeps connections alive, so what is timed is the client:
 * copying the request, handing it to a thread, collecting the answer in
 * update, and the HTTP on either side. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "fluxion_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock;
static uint64_t now_ns(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (uint64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}
static void spawn(void (*fn)(void *), void *arg);
typedef struct { void (*fn)(void *); void *arg; } tramp;
static DWORD WINAPI tramp_entry(LPVOID p) {
    tramp t = *(tramp *)p;
    free(p);
    t.fn(t.arg);
    return 0;
}
static void spawn(void (*fn)(void *), void *arg) {
    tramp *t = malloc(sizeof *t);
    t->fn = fn, t->arg = arg;
    CloseHandle(CreateThread(NULL, 0, tramp_entry, t, 0, NULL));
}
static void relax(void) { YieldProcessor(); }
static void nap_forever(void) { Sleep(INFINITE); }
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef int sock;
static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
typedef struct { void (*fn)(void *); void *arg; } tramp;
static void *tramp_entry(void *p) {
    tramp t = *(tramp *)p;
    free(p);
    t.fn(t.arg);
    return NULL;
}
static void spawn(void (*fn)(void *), void *arg) {
    tramp *t = malloc(sizeof *t);
    t->fn = fn, t->arg = arg;
    pthread_t th;
    pthread_create(&th, NULL, tramp_entry, t);
    pthread_detach(th);
}
static void relax(void) {}
static void nap_forever(void) { for (;;) sleep(1000); }
#endif

enum { SMALL_LEN = 8, LARGE_LEN = 1 << 20, ECHO_LEN = 1024, BURST = 64 };
static const char small_body[] = "hi there";
static uint8_t *large_body;

/* ------------------------------------------------------------- the server */

static int send_all(sock s, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        int put = send(s, c, (int)(n > 1 << 30 ? 1 << 30 : n), 0);
        if (put <= 0) return 0;
        c += put, n -= (size_t)put;
    }
    return 1;
}

static void answer(sock s, int status, const void *body, size_t len) {
    char head[128];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\ncontent-length: %zu\r\n\r\n", status, status == 200 ? "OK" : "Not Found", len);
    if (len <= 64 * 1024) {
        /* Head and body in one write, as a server that buffers does. */
        char *all = malloc((size_t)n + len);
        memcpy(all, head, (size_t)n), memcpy(all + n, body, len);
        send_all(s, all, (size_t)n + len);
        free(all);
        return;
    }
    send_all(s, head, (size_t)n);
    send_all(s, body, len);
}

static void serve(void *arg) {
    sock s = (sock)(size_t)arg;
    int on = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof on);
    enum { BUF = 64 * 1024 };
    char *buf = malloc(BUF + 1);
    size_t have = 0;
    for (;;) {
        char *end = NULL;
        while (!(have >= 4 && (end = strstr(buf, "\r\n\r\n")))) {
            int n = recv(s, buf + have, (int)(BUF - have), 0);
            if (n <= 0) goto done;
            have += (size_t)n;
            buf[have] = 0;
        }
        size_t head_len = (size_t)(end + 4 - buf), body_len = 0;
        for (char *p = buf; p < end; p++) {
            if ((*p == 'c' || *p == 'C') && p > buf && p[-1] == '\n' && strncmp(p + 1, "ontent-length:", 14) == 0) body_len = (size_t)atol(p + 15);
        }
        while (have < head_len + body_len) {
            int n = recv(s, buf + have, (int)(BUF - have), 0);
            if (n <= 0) goto done;
            have += (size_t)n;
        }
        const char *target = strchr(buf, ' ') + 1;
        if (!strncmp(target, "/small ", 7)) answer(s, 200, small_body, SMALL_LEN);
        else if (!strncmp(target, "/large ", 7)) answer(s, 200, large_body, LARGE_LEN);
        else if (!strncmp(target, "/echo ", 6)) answer(s, 200, buf + head_len, body_len);
        else answer(s, 404, "no", 2);
        memmove(buf, buf + head_len + body_len, have - head_len - body_len + 1);
        have -= head_len + body_len;
    }
done:
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
    free(buf);
}

static sock listener;

static void accept_loop(void *arg) {
    (void)arg;
    for (;;) {
        sock s = accept(listener, NULL, NULL);
#ifdef _WIN32
        if (s == INVALID_SOCKET) return;
#else
        if (s < 0) return;
#endif
        spawn(serve, (void *)(size_t)s);
    }
}

static unsigned start_server(void) {
#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
#endif
    listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7f000001);
    bind(listener, (struct sockaddr *)&a, sizeof a);
    listen(listener, 128);
    socklen_t len = sizeof a;
    getsockname(listener, (struct sockaddr *)&a, &len);
    spawn(accept_loop, NULL);
    return ntohs(a.sin_port);
}

/* ------------------------------------------------------- the operations */

typedef int (*op_fn)(void *ctx);

static fx_net_done await_one(fx_net_client *c) {
    fx_net_done d;
    while (fx_net_update(c, &d, 1) == 0) relax();
    return d;
}

typedef struct round_trip {
    fx_net_client *client;
    fx_net_request request;
    size_t expect_len;
} round_trip;

static int round_trip_run(void *p) {
    round_trip *ctx = p;
    if (!fx_net_send(ctx->client, &ctx->request)) return 0;
    fx_net_done d = await_one(ctx->client);
    int ok = d.error == FX_NET_OK && d.response.status == 200 && d.response.body_len == ctx->expect_len;
    if (!ok) fprintf(stderr, "request failed: %s (%s)\n", fx_net_error_name(d.error), d.reason);
    else {
        volatile uint8_t last = d.response.body[d.response.body_len - 1];
        (void)last;
    }
    fx_net_done_free(&d);
    return ok;
}

typedef struct burst {
    fx_net_client *client;
    fx_net_request request;
} burst;

static int burst_run(void *p) {
    burst *ctx = p;
    for (int i = 0; i < BURST; i++)
        if (!fx_net_send(ctx->client, &ctx->request)) return 0;
    int collected = 0, ok = 1;
    fx_net_done into[BURST];
    while (collected < BURST) {
        size_t n = fx_net_update(ctx->client, into, BURST);
        if (!n) relax();
        for (size_t i = 0; i < n; i++) {
            ok &= into[i].error == FX_NET_OK && into[i].response.body_len == SMALL_LEN;
            fx_net_done_free(&into[i]);
        }
        collected += (int)n;
    }
    return ok;
}

static int idle_run(void *p) {
    fx_net_done into[4];
    volatile size_t n = fx_net_update(p, into, 4);
    (void)n;
    return 1;
}

static const fx_net_header queued_headers[8] = {
    {"authorization", "Bearer 0123456789abcdef0123456789abcdef"},
    {"accept", "application/json"},
    {"x-game", "fluxion-bench"},
    {"x-build", "1.2.3-bench"},
    {"x-session", "5f1e0c3a-7d2b-4e8f-9a6c-1b2d3e4f5a6b"},
    {"x-player", "player-0042"},
    {"x-region", "eu-central"},
    {"cache-control", "no-cache"},
};

static int queued_run(void *p) {
    round_trip *ctx = p;
    uint32_t id = fx_net_send(ctx->client, &ctx->request);
    fx_net_cancel(ctx->client, id);
    fx_net_done d;
    if (fx_net_update(ctx->client, &d, 1) != 1) return 0;
    fx_net_done_free(&d);
    return 1;
}

/* ---------------------------------------------------------------- timing */

typedef struct timing {
    uint64_t median, p95, iters;
} timing;

static int compare(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* Runs op once to warm up, finds how many runs make a round of at least
 * 30 ms, and times rounds such rounds; the figures are per run. */
static int measure(int rounds, void *ctx, op_fn op, timing *t) {
    if (!op(ctx)) return 0;
    uint64_t batch = 1, per_op;
    for (;;) {
        uint64_t s = now_ns();
        for (uint64_t i = 0; i < batch; i++)
            if (!op(ctx)) return 0;
        uint64_t ns = now_ns() - s;
        if (ns >= 3000000) {
            per_op = ns / batch ? ns / batch : 1;
            break;
        }
        batch *= ns < 100000 ? 10 : 2;
    }
    uint64_t reps = (30000000 + per_op - 1) / per_op;
    if (!reps) reps = 1;
    uint64_t samples[64];
    for (int r = 0; r < rounds; r++) {
        uint64_t s = now_ns();
        for (uint64_t i = 0; i < reps; i++)
            if (!op(ctx)) return 0;
        samples[r] = (now_ns() - s) / reps;
    }
    qsort(samples, (size_t)rounds, sizeof *samples, compare);
    size_t p95 = ((size_t)rounds * 95 + 99) / 100 - 1;
    if (p95 > (size_t)rounds - 1) p95 = (size_t)rounds - 1;
    t->median = samples[rounds / 2], t->p95 = samples[p95], t->iters = reps * (uint64_t)rounds;
    return 1;
}

typedef struct result {
    const char *name;
    timing t;
    uint64_t bytes;
    char extra[192];
} result;

static result results[16];
static int result_count;

static void report(const char *name, timing t, uint64_t bytes, const char *extra) {
    double spread = 100.0 * (double)(t.p95 - t.median) / (double)(t.median ? t.median : 1);
    printf("%-36s%9.3f us%9.3f us%7.1f%%  %s\n", name, (double)t.median / 1000, (double)t.p95 / 1000, spread, extra);
    fflush(stdout);
    result *r = &results[result_count++];
    r->name = name, r->t = t, r->bytes = bytes;
    snprintf(r->extra, sizeof r->extra, "\"spread_pct\": %.3f%s%s", spread, *extra ? ", " : "", extra);
}

static int selected(const char *only, const char *name) { return !only || strstr(name, only) != NULL; }

int main(int argc, char **argv) {
    const char *out_path = NULL, *only = NULL, *server = NULL;
    int rounds = 9, serve_only = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(a, "--out")) out_path = v, i++;
        else if (!strcmp(a, "--only")) only = v, i++;
        else if (!strcmp(a, "--server")) server = v, i++;
        else if (!strcmp(a, "--rounds")) {
            rounds = atoi(v), i++;
            rounds = rounds < 1 ? 1 : rounds > 64 ? 64 : rounds;
        } else if (!strcmp(a, "--quick")) rounds = 5;
        else if (!strcmp(a, "--serve")) serve_only = 1;
        else {
            fprintf(stderr, "unknown argument: %s\n", a);
            return 1;
        }
    }

    /* The same bytes as the Zig bench's: its PRNG is not this one, so the
     * large body differs, but not in length. */
    large_body = malloc(LARGE_LEN);
    uint64_t x = 0x5eed0e7;
    for (size_t i = 0; i < LARGE_LEN; i++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        large_body[i] = (uint8_t)x;
    }
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    char base[96];
    if (server) snprintf(base, sizeof base, "%s", server);
    else snprintf(base, sizeof base, "http://127.0.0.1:%u", start_server());
    if (serve_only) {
        printf("%s\n", base);
        fflush(stdout);
        nap_forever();
    }
    char url_small[128], url_echo[128], url_large[128];
    snprintf(url_small, sizeof url_small, "%s/small", base);
    snprintf(url_echo, sizeof url_echo, "%s/echo", base);
    snprintf(url_large, sizeof url_large, "%s/large", base);
    char *echo = malloc(ECHO_LEN);
    for (int k = 0; k < ECHO_LEN; k++) echo[k] = (char)('a' + k % 26);

    printf("%-36s%12s%12s%8s\n", "case", "median", "p95", "spread");
    fx_net_options o = fx_net_options_default();
    o.allow_plain_http = 1;
    timing t;
    char extra[160];

    /* One small GET, sent and collected; the caller spins on update the way a
     * frame loop with nothing else to do would. */
    fx_net_client *c = fx_net_create(&o);
    round_trip rt = {c, {0}, SMALL_LEN};
    fx_net_request_init(&rt.request, url_small);
    if (selected(only, "net-get-small-roundtrip") && measure(rounds, &rt, round_trip_run, &t)) {
        snprintf(extra, sizeof extra, "\"latency_us\": %.3f, \"requests_per_s\": %.3f", (double)t.median / 1000, 1e9 / (double)t.median);
        report("net-get-small-roundtrip", t, SMALL_LEN, extra);
    }
    fx_net_request_init(&rt.request, url_echo);
    rt.request.method = "POST", rt.request.body = echo, rt.request.body_len = ECHO_LEN, rt.request.content_type = "application/octet-stream";
    rt.expect_len = ECHO_LEN;
    if (selected(only, "net-post-1k-echo-roundtrip") && measure(rounds, &rt, round_trip_run, &t)) {
        snprintf(extra, sizeof extra, "\"latency_us\": %.3f, \"requests_per_s\": %.3f", (double)t.median / 1000, 1e9 / (double)t.median);
        report("net-post-1k-echo-roundtrip", t, 2 * ECHO_LEN, extra);
    }
    fx_net_request_init(&rt.request, url_large);
    rt.expect_len = LARGE_LEN;
    if (selected(only, "net-get-1mib-body") && measure(rounds, &rt, round_trip_run, &t)) {
        snprintf(extra, sizeof extra, "\"latency_us\": %.3f, \"mib_per_s\": %.3f", (double)t.median / 1000, 1e9 / (double)t.median);
        report("net-get-1mib-body", t, LARGE_LEN, extra);
    }
    fx_net_destroy(c);

    /* Sixty-four small GETs sent at once, four on their way at a time, all
     * collected: throughput rather than latency. */
    if (selected(only, "net-burst-64-get-small")) {
        c = fx_net_create(&o);
        burst b = {c, {0}};
        fx_net_request_init(&b.request, url_small);
        if (measure(rounds, &b, burst_run, &t)) {
            snprintf(extra, sizeof extra, "\"requests\": %d, \"requests_per_s\": %.3f, \"us_per_request\": %.3f", BURST, BURST * 1e9 / (double)t.median, (double)t.median / 1000 / BURST);
            report("net-burst-64-get-small", t, BURST * SMALL_LEN, extra);
        }
        fx_net_destroy(c);
    }

    /* What a frame pays for update with nothing on its way. */
    if (selected(only, "net-update-idle")) {
        c = fx_net_create(NULL);
        if (measure(rounds, c, idle_run, &t)) report("net-update-idle", t, 0, "");
        fx_net_destroy(c);
    }

    /* A request with eight headers queued (copied) and cancelled before it
     * starts, then collected: the bookkeeping alone. */
    if (selected(only, "net-send-cancel-queued")) {
        fx_net_options q = o;
        q.max_running = 0;
        c = fx_net_create(&q);
        round_trip ctx = {c, {0}, 0};
        fx_net_request_init(&ctx.request, url_echo);
        ctx.request.method = "POST", ctx.request.headers = queued_headers, ctx.request.header_count = 8;
        ctx.request.body = echo, ctx.request.body_len = ECHO_LEN, ctx.request.content_type = "application/json";
        if (measure(rounds, &ctx, queued_run, &t)) report("net-send-cancel-queued", t, ECHO_LEN, "\"headers\": 8");
        fx_net_destroy(c);
    }

    if (out_path) {
        FILE *f = fopen(out_path, "w");
        if (!f) return 1;
        fprintf(f, "{\"schema\": \"fluxion-bench-v1\", \"lib\": \"net\", \"machine\": {\"os\": \"%s\"}, \"optimize\": \"ReleaseFast\", \"rounds\": %d,\n \"results\": [\n",
#ifdef _WIN32
                "windows",
#else
                "posix",
#endif
                rounds);
        for (int i = 0; i < result_count; i++) {
            result *r = &results[i];
            fprintf(f, "  {\"lib\": \"net\", \"case\": \"%s\", \"better\": \"lower\", \"ns_median\": %llu, \"ns_p95\": %llu, \"bytes\": %llu, \"iters\": %llu, \"extra\": {%s}}%s\n", r->name, (unsigned long long)r->t.median, (unsigned long long)r->t.p95,
                    (unsigned long long)r->bytes, (unsigned long long)r->t.iters, r->extra, i + 1 < result_count ? "," : "");
        }
        fprintf(f, " ]}\n");
        fclose(f);
        printf("wrote %s\n", out_path);
    }
    fflush(stdout);
    /* The server's threads are blocked in accept and recv; the process ending
     * is what stops them. */
    exit(0);
}
