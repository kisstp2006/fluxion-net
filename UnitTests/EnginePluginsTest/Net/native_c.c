/* SPDX-License-Identifier: BSD-2-Clause */
/* The C API against a server on this machine (no internet needed): answers,
 * statuses, redirects, a URL kept as it was written, a body and its type,
 * plain HTTP refused, what takes too long, what is too large, what is
 * cancelled, a file saved whole, compressed and chunked bodies, and kept
 * connections. HTTPS against the internet where it can be reached. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "fluxion_test.h"
#include "fluxion_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compressed_bodies.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock;
static void nap(int ms) { Sleep((DWORD)ms); }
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
#define CLOSE closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
typedef int sock;
static void nap(int ms) {
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000};
    nanosleep(&t, NULL);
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
#define CLOSE close
#endif

/* ------------------------------------------------------------- the server */

static sock listener;
static unsigned short port;
static char last_target[256];
static char last_body[256];
static volatile int accepted;
static char plain_text[PLAIN_LEN + 1];

static int send_all(sock s, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        int put = send(s, c, (int)n, 0);
        if (put <= 0) return 0;
        c += put, n -= (size_t)put;
    }
    return 1;
}

static void respond(sock s, int status, const char *extra, const void *body, size_t len) {
    char head[512];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\ncontent-length: %zu\r\n%s\r\n", status, status == 200 ? "OK" : "Other", len, extra);
    send_all(s, head, (size_t)n);
    if (len) send_all(s, body, len);
}

static const char *header_of(const char *head, const char *name, char *out, size_t cap) {
    size_t n = strlen(name);
    for (const char *p = strstr(head, "\r\n"); p && p[2] != '\r'; p = strstr(p + 2, "\r\n")) {
        const char *line = p + 2;
        if (strncmp(line, name, n) == 0 && line[n] == ':') {
            const char *v = line + n + 1, *e = strstr(v, "\r\n");
            while (*v == ' ') v++;
            size_t len = (size_t)(e - v) < cap - 1 ? (size_t)(e - v) : cap - 1;
            memcpy(out, v, len), out[len] = 0;
            return out;
        }
    }
    return NULL;
}

static void serve(void *arg) {
    sock s = (sock)(size_t)arg;
    enum { BUF = 256 * 1024 };
    char *buf = malloc(BUF);
    size_t have = 0;
    for (;;) {
        char *end;
        while (!(have >= 4 && (end = strstr(buf, "\r\n\r\n")))) {
            int n = recv(s, buf + have, (int)(BUF - 1 - have), 0);
            if (n <= 0) {
                CLOSE(s);
                free(buf);
                return;
            }
            have += (size_t)n;
            buf[have] = 0;
        }
        size_t head_len = (size_t)(end + 4 - buf);
        char head[4096];
        memcpy(head, buf, head_len < sizeof head - 1 ? head_len : sizeof head - 1);
        head[head_len < sizeof head - 1 ? head_len : sizeof head - 1] = 0;
        char length[32], type[64];
        size_t body_len = header_of(head, "content-length", length, sizeof length) ? (size_t)atol(length) : 0;
        while (have < head_len + body_len) {
            int n = recv(s, buf + have, (int)(BUF - 1 - have), 0);
            if (n <= 0) {
                CLOSE(s);
                free(buf);
                return;
            }
            have += (size_t)n;
        }
        const char *t = strchr(head, ' ') + 1;
        size_t tl = (size_t)(strchr(t, ' ') - t);
        memcpy(last_target, t, tl < 255 ? tl : 255), last_target[tl < 255 ? tl : 255] = 0;
        memcpy(last_body, buf + head_len, body_len < 255 ? body_len : 255), last_body[body_len < 255 ? body_len : 255] = 0;
        if (!header_of(head, "content-type", type, sizeof type)) type[0] = 0;
        char path[256];
        snprintf(path, sizeof path, "%.*s", (int)strcspn(last_target, "?"), last_target);
        int close_after = 0;
        if (!strcmp(path, "/hello")) respond(s, 200, "x-test: yes\r\n", "hi there", 8);
        else if (!strcmp(path, "/echo")) {
            char extra[128];
            snprintf(extra, sizeof extra, "x-type: %s\r\n", type);
            respond(s, 200, extra, buf + head_len, body_len);
        } else if (!strcmp(path, "/big")) {
            static char x[4096];
            memset(x, 'x', sizeof x);
            respond(s, 200, "", x, sizeof x);
        } else if (!strcmp(path, "/moved")) respond(s, 302, "location: /hello\r\n", "", 0);
        else if (!strcmp(path, "/relative/moved")) respond(s, 301, "location: ../hello\r\n", "", 0);
        else if (!strcmp(path, "/loop")) respond(s, 302, "location: /loop\r\n", "", 0);
        else if (!strcmp(path, "/never")) {
            nap(30000);
            close_after = 1;
        } else if (!strcmp(path, "/gzip")) respond(s, 200, "content-encoding: gzip\r\n", gzip_body, sizeof gzip_body);
        else if (!strcmp(path, "/stored")) respond(s, 200, "content-encoding: deflate\r\n", stored_body, sizeof stored_body);
        else if (!strcmp(path, "/fixed")) respond(s, 200, "content-encoding: deflate\r\n", fixed_body, sizeof fixed_body);
        else if (!strcmp(path, "/broken-gzip")) {
            unsigned char bad[sizeof gzip_body];
            memcpy(bad, gzip_body, sizeof bad);
            bad[sizeof bad - 5] ^= 1;
            respond(s, 200, "content-encoding: gzip\r\n", bad, sizeof bad);
        } else if (!strcmp(path, "/chunked")) {
            static const char r[] = "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n3;x=1\r\nhi \r\n5\r\nthere\r\n0\r\nx-trailer: 1\r\n\r\n";
            send_all(s, r, sizeof r - 1);
        } else if (!strcmp(path, "/until-close")) {
            static const char r[] = "HTTP/1.1 200 OK\r\nconnection: close\r\n\r\nuntil the end";
            send_all(s, r, sizeof r - 1);
            close_after = 1;
        } else respond(s, 404, "", "no", 2);
        memmove(buf, buf + head_len + body_len, have - head_len - body_len);
        have -= head_len + body_len;
        buf[have] = 0;
        if (close_after) {
            CLOSE(s);
            free(buf);
            return;
        }
    }
}

static void accept_loop(void *arg) {
    (void)arg;
    for (;;) {
        sock s = accept(listener, NULL, NULL);
#ifdef _WIN32
        if (s == INVALID_SOCKET) return;
#else
        if (s < 0) return;
#endif
        accepted++;
        spawn(serve, (void *)(size_t)s);
    }
}

static void start_server(void) {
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
    listen(listener, 64);
    socklen_t len = sizeof a;
    getsockname(listener, (struct sockaddr *)&a, &len);
    port = ntohs(a.sin_port);
    spawn(accept_loop, NULL);
}

/* --------------------------------------------------------------- helpers */

static const char *url(const char *path) {
    static char buffers[4][160];
    static int next;
    char *b = buffers[next++ & 3];
    snprintf(b, 160, "http://127.0.0.1:%u%s", port, path);
    return b;
}

/* Updates until something is done, for as long as fifteen seconds. */
static size_t wait_for(fx_net_client *c, fx_net_done *into, size_t cap) {
    for (int tries = 0; tries < 3000; tries++) {
        size_t n = fx_net_update(c, into, cap);
        if (n) return n;
        nap(5);
    }
    FX_CHECK(!"timed out");
    return 0;
}

static fx_net_done only(fx_net_client *c) {
    fx_net_done d;
    memset(&d, 0, sizeof d);
    wait_for(c, &d, 1);
    return d;
}

static fx_net_done get(fx_net_client *c, const char *path) {
    fx_net_request r;
    fx_net_request_init(&r, url(path));
    FX_CHECK(fx_net_send(c, &r) != 0);
    return only(c);
}

#ifdef _WIN32
#include <direct.h>
static int remove_dir(const char *path) { return _rmdir(path); }
#else
static int remove_dir(const char *path) { return rmdir(path); }
#endif

static int file_size(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    int n = (int)ftell(f);
    fclose(f);
    return n;
}

/* ----------------------------------------------------------------- tests */

static void answers(void) {
    fx_net_options o = fx_net_options_default();
    o.allow_plain_http = 1;
    fx_net_client *c = fx_net_create(&o);
    fx_net_done d = get(c, "/hello");
    FX_CHECK(d.error == FX_NET_OK && d.response.status == 200);
    FX_CHECK(d.response.body_len == 8 && memcmp(d.response.body, "hi there", 8) == 0 && d.response.size == 8);
    FX_CHECK(fx_net_header_find(&d.response, "X-Test") && strcmp(fx_net_header_find(&d.response, "X-Test"), "yes") == 0);
    FX_CHECK(strcmp(d.reason, "") == 0);
    fx_net_done_free(&d);

    d = get(c, "/nothing");
    FX_CHECK(d.error == FX_NET_OK && d.response.status == 404);
    fx_net_done_free(&d);

    d = get(c, "/moved");
    FX_CHECK(d.error == FX_NET_OK && d.response.body_len == 8 && memcmp(d.response.body, "hi there", 8) == 0);
    fx_net_done_free(&d);
    d = get(c, "/relative/moved");
    FX_CHECK(d.error == FX_NET_OK && d.response.status == 200 && strcmp(last_target, "/hello") == 0);
    fx_net_done_free(&d);
    d = get(c, "/loop");
    FX_CHECK(d.error == FX_NET_BROKEN && strcmp(d.reason, "TooManyHttpRedirects") == 0);
    fx_net_done_free(&d);
    FX_CHECK(fx_net_pending(c) == 0);

    /* Kept connections: one at a time, the same one each time. */
    int before = accepted;
    for (int i = 0; i < 5; i++) {
        d = get(c, "/hello");
        fx_net_done_free(&d);
    }
    FX_CHECK(accepted - before <= 1);
    fx_net_destroy(c);
}

static void as_written(void) {
    fx_net_options o = fx_net_options_default();
    o.allow_plain_http = 1;
    fx_net_client *c = fx_net_create(&o);
    fx_net_done d = get(c, "/hello?b=%41b&a=c%2Bd&signature=0f#fragment");
    FX_CHECK(strcmp(last_target, "/hello?b=%41b&a=c%2Bd&signature=0f") == 0);
    fx_net_done_free(&d);

    fx_net_request r;
    fx_net_request_init(&r, url("/echo"));
    r.method = "POST", r.body = "data=1&key=two", r.body_len = 14, r.content_type = "application/x-www-form-urlencoded";
    fx_net_header h[1] = {{"x-extra", "1"}};
    r.headers = h, r.header_count = 1;
    fx_net_send(c, &r);
    d = only(c);
    FX_CHECK(d.error == FX_NET_OK && d.response.body_len == 14 && memcmp(d.response.body, "data=1&key=two", 14) == 0);
    FX_CHECK(strcmp(fx_net_header_find(&d.response, "x-type"), "application/x-www-form-urlencoded") == 0);
    fx_net_done_free(&d);

    /* A large body goes after the head rather than with it. */
    static char large[100000];
    for (size_t i = 0; i < sizeof large; i++) large[i] = (char)('a' + i % 26);
    r.body = large, r.body_len = sizeof large;
    fx_net_send(c, &r);
    d = only(c);
    FX_CHECK(d.error == FX_NET_OK && d.response.body_len == sizeof large && memcmp(d.response.body, large, sizeof large) == 0);
    fx_net_done_free(&d);
    fx_net_destroy(c);
}

static void refused(void) {
    fx_net_client *secure = fx_net_create(NULL);
    fx_net_done d = get(secure, "/hello");
    FX_CHECK(d.error == FX_NET_NOT_SECURE);
    fx_net_done_free(&d);
    fx_net_request r;
    fx_net_request_init(&r, "not a url");
    fx_net_send(secure, &r);
    d = only(secure);
    FX_CHECK(d.error == FX_NET_BAD_URL);
    fx_net_done_free(&d);
    fx_net_request_init(&r, "ftp://example.com/file");
    fx_net_send(secure, &r);
    d = only(secure);
    FX_CHECK(d.error == FX_NET_BAD_URL);
    fx_net_done_free(&d);
    fx_net_destroy(secure);

    fx_net_options o = fx_net_options_default();
    o.allow_plain_http = 1, o.max_running = 1;
    fx_net_client *c = fx_net_create(&o);
    fx_net_request_init(&r, url("/big"));
    r.max_body = 100;
    fx_net_send(c, &r);
    d = only(c);
    FX_CHECK(d.error == FX_NET_TOO_LARGE);
    fx_net_done_free(&d);

    /* Nothing listens on a port just closed. */
    fx_net_request_init(&r, "http://127.0.0.1:1/");
    fx_net_send(c, &r);
    d = only(c);
    FX_CHECK(d.error == FX_NET_CONNECT);
    fx_net_done_free(&d);

    /* One at a time: the second waits for the first, and is cancelled
     * before it starts. */
    fx_net_request_init(&r, url("/never"));
    r.timeout_ms = 200;
    fx_net_send(c, &r);
    fx_net_request_init(&r, url("/hello"));
    uint32_t second = fx_net_send(c, &r);
    fx_net_progress p;
    FX_CHECK(fx_net_get_progress(c, second, &p) && !p.started);
    fx_net_cancel(c, second);
    fx_net_done into[2];
    size_t n = wait_for(c, into, 2);
    FX_CHECK(n >= 1 && into[0].id == second && into[0].error == FX_NET_CANCELLED);
    fx_net_done_free(&into[0]);
    if (n == 1) n = wait_for(c, into, 1);
    else into[0] = into[1];
    FX_CHECK(into[0].error == FX_NET_TIMEOUT);
    fx_net_done_free(&into[0]);

    /* One on its way, cancelled. */
    fx_net_request_init(&r, url("/never"));
    uint32_t id = fx_net_send(c, &r);
    nap(50);
    fx_net_cancel(c, id);
    d = only(c);
    FX_CHECK(d.id == id && d.error == FX_NET_CANCELLED);
    fx_net_done_free(&d);
    fx_net_destroy(c);
}

static void saved(void) {
    fx_net_options o = fx_net_options_default();
    o.allow_plain_http = 1;
    fx_net_client *c = fx_net_create(&o);
    const char *tmp = getenv("TEMP") ? getenv("TEMP") : getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp";
    char dir[200], deep[230], path[256], part[256];
    snprintf(dir, sizeof dir, "%s/fluxion-net-test-files", tmp);
    snprintf(deep, sizeof deep, "%s/deep", dir);
    snprintf(path, sizeof path, "%s/deep/big.bin", dir);
    snprintf(part, sizeof part, "%s.part", path);
    remove(path);
    fx_net_request r;
    fx_net_request_init(&r, url("/big"));
    r.save_to = path, r.max_body = 10;
    fx_net_send(c, &r);
    fx_net_done d = only(c);
    FX_CHECK(d.error == FX_NET_OK && d.response.size == 4096 && d.response.body_len == 0);
    FX_CHECK(file_size(path) == 4096 && file_size(part) == -1);
    fx_net_done_free(&d);

    /* What is not a success is not saved: its body says why. */
    char missing[256];
    snprintf(missing, sizeof missing, "%s/missing.bin", dir);
    fx_net_request_init(&r, url("/nothing"));
    r.save_to = missing;
    fx_net_send(c, &r);
    d = only(c);
    FX_CHECK(d.error == FX_NET_OK && d.response.status == 404 && d.response.body_len == 2 && memcmp(d.response.body, "no", 2) == 0);
    FX_CHECK(file_size(missing) == -1);
    fx_net_done_free(&d);

    /* A compressed one is saved plain. */
    char plain[256];
    snprintf(plain, sizeof plain, "%s/plain.txt", dir);
    fx_net_request_init(&r, url("/gzip"));
    r.save_to = plain;
    fx_net_send(c, &r);
    d = only(c);
    FX_CHECK(d.error == FX_NET_OK && d.response.size == PLAIN_LEN && file_size(plain) == PLAIN_LEN);
    fx_net_done_free(&d);
    remove(path), remove(plain);
    FX_CHECK(remove_dir(deep) == 0 && remove_dir(dir) == 0);
    fx_net_destroy(c);
}

static void bodies(void) {
    fx_net_options o = fx_net_options_default();
    o.allow_plain_http = 1;
    fx_net_client *c = fx_net_create(&o);
    fx_net_done d = get(c, "/gzip");
    FX_CHECK(d.error == FX_NET_OK && d.response.body_len == PLAIN_LEN && memcmp(d.response.body, plain_text, PLAIN_LEN) == 0);
    fx_net_done_free(&d);
    d = get(c, "/stored");
    FX_CHECK(d.error == FX_NET_OK && d.response.body_len == STORED_PLAIN_LEN && memcmp(d.response.body, plain_text, STORED_PLAIN_LEN) == 0);
    fx_net_done_free(&d);
    d = get(c, "/fixed");
    FX_CHECK(d.error == FX_NET_OK && d.response.body_len == PLAIN_LEN && memcmp(d.response.body, plain_text, PLAIN_LEN) == 0);
    fx_net_done_free(&d);
    d = get(c, "/broken-gzip");
    FX_CHECK(d.error == FX_NET_BROKEN);
    fx_net_done_free(&d);
    fx_net_request r;
    fx_net_request_init(&r, url("/gzip"));
    r.max_body = 1000;
    fx_net_send(c, &r);
    d = only(c);
    FX_CHECK(d.error == FX_NET_TOO_LARGE);
    fx_net_done_free(&d);
    d = get(c, "/chunked");
    FX_CHECK(d.error == FX_NET_OK && d.response.body_len == 8 && memcmp(d.response.body, "hi there", 8) == 0);
    fx_net_done_free(&d);
    d = get(c, "/until-close");
    FX_CHECK(d.error == FX_NET_OK && d.response.body_len == 13 && memcmp(d.response.body, "until the end", 13) == 0);
    fx_net_done_free(&d);
    d = get(c, "/hello");
    FX_CHECK(d.error == FX_NET_OK && d.response.status == 200);
    fx_net_done_free(&d);
    fx_net_destroy(c);
}

static void many(void) {
    fx_net_options o = fx_net_options_default();
    o.allow_plain_http = 1;
    fx_net_client *c = fx_net_create(&o);
    uint32_t ids[64];
    fx_net_request r;
    fx_net_request_init(&r, url("/hello"));
    for (int i = 0; i < 64; i++) ids[i] = fx_net_send(c, &r);
    FX_CHECK(fx_net_pending(c) == 64);
    /* Each once: what has ended comes in the order it was sent, but a later
     * one may end before an earlier one. */
    int got = 0, seen[64] = {0};
    while (got < 64) {
        fx_net_done into[16];
        size_t n = wait_for(c, into, 16);
        for (size_t i = 0; i < n; i++) {
            for (int k = 0; k < 64; k++) seen[k] += into[i].id == ids[k];
            FX_CHECK(into[i].error == FX_NET_OK && into[i].response.body_len == 8);
            fx_net_done_free(&into[i]);
            got++;
        }
    }
    int once = 1;
    for (int k = 0; k < 64; k++) once &= seen[k] == 1;
    FX_CHECK(once && fx_net_pending(c) == 0);
    /* Destroyed with requests still on their way. */
    for (int i = 0; i < 8; i++) fx_net_send(c, &r);
    fx_net_request_init(&r, url("/never"));
    fx_net_send(c, &r);
    fx_net_destroy(c);
}

static void secure(void) {
    fx_net_client *c = fx_net_create(NULL);
    fx_net_request r;
    fx_net_request_init(&r, "https://example.com/");
    r.timeout_ms = 10000;
    fx_net_send(c, &r);
    fx_net_done d = only(c);
    if (d.error == FX_NET_DNS || d.error == FX_NET_CONNECT || d.error == FX_NET_TIMEOUT) {
        printf("https: not reachable from here (%s), not tried\n", d.reason);
    } else {
        printf("https://example.com/: %s %u, %llu bytes (%s)\n", fx_net_error_name(d.error), d.response.status, (unsigned long long)d.response.size, d.reason);
        FX_CHECK(d.error == FX_NET_OK && d.response.status == 200 && d.response.body_len > 100);
    }
    fx_net_done_free(&d);
    /* A certificate for another name. */
    fx_net_request_init(&r, "https://wrong.host.badssl.com/");
    r.timeout_ms = 10000;
    fx_net_send(c, &r);
    d = only(c);
    if (d.error != FX_NET_DNS && d.error != FX_NET_CONNECT && d.error != FX_NET_TIMEOUT) {
        printf("https://wrong.host.badssl.com/: %s (%s)\n", fx_net_error_name(d.error), d.reason);
        FX_CHECK(d.error == FX_NET_TLS);
    }
    fx_net_done_free(&d);
    fx_net_destroy(c);
}

int main(int argc, char **argv) {
    FX_CHECK(fx_net_abi_version() == FX_NET_ABI_VERSION);
    FX_CHECK(strcmp(fx_net_error_name(FX_NET_TIMEOUT), "Timeout") == 0 && fx_net_error_name(99) == NULL);
    char *p = plain_text;
    for (int i = 0; i < 300; i++) {
        p += sprintf(p, "The quick brown fox %d jumps over the lazy dog, ", i);
        for (int k = 0; k < i % 7; k++) *p++ = "abcdefghij"[i % 10];
        p += sprintf(p, ".\n");
    }
    FX_REQUIRE(p - plain_text == PLAIN_LEN);
#ifndef _WIN32
    /* A client gone while the server still writes to it is not a failure. */
    signal(SIGPIPE, SIG_IGN);
#endif
    start_server();
    answers();
    as_written();
    refused();
    saved();
    bodies();
    many();
    if (argc > 1 && strcmp(argv[1], "--internet") == 0) secure();
    return fx_test_result("fluxion_net C API");
}
