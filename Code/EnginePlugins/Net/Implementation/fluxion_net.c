/* SPDX-License-Identifier: BSD-2-Clause */
/* The client: requests copied into one block each, handed to worker threads a
 * few at a time, and collected in the order they were sent. HTTP/1.1 is ours,
 * over non-blocking sockets that wait in short slices, so a request being
 * stopped never needs another thread to touch its socket. The platform's half
 * (sockets, threads, files, TLS) is in Win/, Posix/ and Web/. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1
#endif
#include "fluxion_net.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__wasm__)
#define FX_NET_WEB 1
#else
#define FX_NET_WEB 0
#endif

enum { WAITING, RUNNING, DONE };
enum { POOL_MAX = 16, READ_BUFFER = 16 * 1024, MAX_HEADERS = 128, SLICE_MS = 20 };
#define UNKNOWN_TOTAL UINT64_MAX

typedef struct job job;
typedef struct conn conn;

typedef struct fx_net_client fx_net_client;
static int job_stopping(const job *j);
#if !FX_NET_WEB
static void worker_main(void *arg);
#endif
static void stop(fx_net_client *c, job *j);
static void start_waiting(fx_net_client *c);

#if FX_NET_WEB
#include "Web/fluxion_net_web_platform.inl"
#elif FX_PLATFORM_WINDOWS
#include "Win/fluxion_net_win.inl"
#else
#include "Posix/fluxion_net_posix.inl"
#endif

#if !FX_NET_WEB
#include "fluxion_net_inflate.inl"
#endif

struct job {
    uint32_t id;
    _Atomic int state;
    _Atomic int stopping;
    _Atomic uint64_t received;
    _Atomic uint64_t total;
    int timed_out;
    uint64_t started_ns;
    fx_net_request req;
    int error;
    const char *reason;
    fx_net_response response;
    void *storage;
    job *next_queued;
    uint32_t fetch;
};

#if !FX_NET_WEB
static void tls_close(conn *k);

struct conn {
    sock_t s;
    int https;
    uint16_t port;
    char host[256];
    void *tls;
    size_t pos, len;
    uint8_t buf[READ_BUFFER];
};
#endif

struct fx_net_client {
    fx_net_options options;
    job **jobs;
    size_t count, cap;
    uint32_t next_id;
#if !FX_NET_WEB
    fx_mutex lock;
    fx_cond wake;
    job *queue_head, *queue_tail;
    _Atomic size_t queued;
    size_t sleeping;
    int quit;
    fx_thread threads[255];
    size_t thread_count;
    conn *idle[POOL_MAX];
    size_t idle_count;
    int net_ok;
#endif
    char user_agent[];
};

static int job_stopping(const job *j) { return atomic_load_explicit(&j->stopping, memory_order_acquire); }

static int fail(job *j, int error, const char *reason) {
    j->reason = reason;
    return error;
}

/* ------------------------------------------------------------------ text */

static int lower(int ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }

static int same_text(const char *a, size_t an, const char *b, size_t bn) {
    if (an != bn) return 0;
    for (size_t i = 0; i < an; i++)
        if (lower((unsigned char)a[i]) != lower((unsigned char)b[i])) return 0;
    return 1;
}

/* A string's length a word at a time. The C library's strlen and memcpy are
 * calls of several nanoseconds each, and a request's headers are many short
 * strings. Aligned words never cross into a page the string is not in. */
typedef uint64_t __attribute__((may_alias)) word_alias;

static inline size_t text_len(const char *s) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    const word_alias *w = (const word_alias *)((uintptr_t)s & ~(uintptr_t)7);
    unsigned skip = (unsigned)((uintptr_t)s & 7) * 8;
    uint64_t v = *w | (skip ? (1ull << skip) - 1 : 0);
    for (;;) {
        uint64_t zero = (v - 0x0101010101010101ull) & ~v & 0x8080808080808080ull;
        if (zero) return (size_t)((const char *)w + (__builtin_ctzll(zero) >> 3) - s);
        v = *++w;
    }
#else
    return strlen(s);
#endif
}

/* n bytes, n known: overlapping fixed-size moves for short ones. */
static inline void copy_bytes(void *dst, const void *src, size_t n) {
    char *d = dst;
    const char *s = src;
    uint64_t a, b;
    uint32_t x, y;
    if (n >= 8 && n <= 16) {
        __builtin_memcpy(&a, s, 8), __builtin_memcpy(&b, s + n - 8, 8);
        __builtin_memcpy(d, &a, 8), __builtin_memcpy(d + n - 8, &b, 8);
    } else if (n > 16 && n <= 32) {
        uint64_t c, e;
        __builtin_memcpy(&a, s, 8), __builtin_memcpy(&b, s + 8, 8), __builtin_memcpy(&c, s + n - 16, 8), __builtin_memcpy(&e, s + n - 8, 8);
        __builtin_memcpy(d, &a, 8), __builtin_memcpy(d + 8, &b, 8), __builtin_memcpy(d + n - 16, &c, 8), __builtin_memcpy(d + n - 8, &e, 8);
    } else if (n >= 4 && n < 8) {
        __builtin_memcpy(&x, s, 4), __builtin_memcpy(&y, s + n - 4, 4);
        __builtin_memcpy(d, &x, 4), __builtin_memcpy(d + n - 4, &y, 4);
    } else if (n < 4) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else {
        memcpy(d, s, n);
    }
}

static int has_line_break(const char *s) { return s && strpbrk(s, "\r\n") != NULL; }

/* ------------------------------------------------------------------- URL */

typedef struct url_parts {
    int https;
    char host[256];
    uint16_t port;
    const char *scheme, *authority, *target, *userinfo;
    size_t scheme_len, authority_len, target_len, userinfo_len;
} url_parts;

/* FX_NET_OK, or why it cannot be asked. */
static int parse_url(const char *url, url_parts *u, int allow_plain, job *j) {
    memset(u, 0, sizeof *u);
    for (const char *p = url; *p; p++)
        if ((unsigned char)*p <= ' ' || *p == 0x7f) return fail(j, FX_NET_BAD_URL, "the URL does not parse");
    const char *colon = strchr(url, ':');
    if (!colon || colon == url) return fail(j, FX_NET_BAD_URL, "the URL does not parse");
    for (const char *p = url; p < colon; p++) {
        char ch = *p;
        int ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (p > url && ((ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.'));
        if (!ok) return fail(j, FX_NET_BAD_URL, "the URL does not parse");
    }
    u->scheme = url, u->scheme_len = (size_t)(colon - url);
    if (same_text(url, u->scheme_len, "https", 5)) u->https = 1;
    else if (!same_text(url, u->scheme_len, "http", 4)) return fail(j, FX_NET_BAD_URL, "only http and https URLs are asked");
    if (colon[1] != '/' || colon[2] != '/') return fail(j, FX_NET_BAD_URL, "the URL does not parse");
    const char *a = colon + 3, *end = a + strcspn(a, "/?#");
    const char *at = NULL;
    for (const char *p = a; p < end; p++)
        if (*p == '@') at = p;
    if (at) u->userinfo = a, u->userinfo_len = (size_t)(at - a), a = at + 1;
    u->authority = a, u->authority_len = (size_t)(end - a);
    const char *host = a, *host_end = end, *port = NULL;
    if (*a == '[') {
        const char *close = memchr(a, ']', (size_t)(end - a));
        if (!close) return fail(j, FX_NET_BAD_URL, "the URL does not parse");
        host = a + 1, host_end = close;
        if (close + 1 < end) {
            if (close[1] != ':') return fail(j, FX_NET_BAD_URL, "the URL does not parse");
            port = close + 2;
        }
    } else {
        const char *c = memchr(a, ':', (size_t)(end - a));
        if (c) host_end = c, port = c + 1;
    }
    size_t host_len = (size_t)(host_end - host);
    if (host_len == 0 || host_len >= sizeof u->host) return fail(j, FX_NET_BAD_URL, "the URL has no host");
    memcpy(u->host, host, host_len);
    u->port = u->https ? 443 : 80;
    if (port && port < end) {
        unsigned long v = 0;
        for (const char *p = port; p < end; p++) {
            if (*p < '0' || *p > '9' || (v = v * 10 + (unsigned long)(*p - '0')) > 65535) return fail(j, FX_NET_BAD_URL, "the URL's port is not a port");
        }
        u->port = (uint16_t)v;
    }
    u->target = end;
    u->target_len = strcspn(end, "#");
    if (!u->https && !allow_plain) return fail(j, FX_NET_NOT_SECURE, "plain http is not allowed: ask over https");
    return FX_NET_OK;
}

#if !FX_NET_WEB
/* A path's "." and ".." taken out, in place: what follows the authority, up
 * to its query. */
static void remove_dots(char *url) {
    char *start = strstr(url, "://");
    if (!start || !(start = strchr(start + 3, '/'))) return;
    size_t len = strcspn(start, "?#");
    char *out = start, *in = start, *end = start + len;
    while (in < end) {
        char *seg = in + 1, *next = seg + strcspn(seg, "/?#");
        if (next > end) next = end;
        size_t n = (size_t)(next - seg);
        if (n == 1 && seg[0] == '.') {
            if (next == end) *out++ = '/';
        } else if (n == 2 && seg[0] == '.' && seg[1] == '.') {
            while (out > start && *--out != '/') {}
            if (next == end) *out++ = '/';
        } else {
            memmove(out, in, (size_t)(next - in));
            out += next - in;
        }
        in = next;
    }
    if (out == start) *out++ = '/';
    memmove(out, end, strlen(end) + 1);
}

static char *resolve_location_raw(const url_parts *u, const char *loc, size_t loc_len) {
    const char *slash = memchr(loc, '/', loc_len);
    const char *colon = memchr(loc, ':', loc_len);
    char *out;
    if (colon && (!slash || colon < slash)) {
        out = malloc(loc_len + 1);
        if (out) memcpy(out, loc, loc_len), out[loc_len] = 0;
        return out;
    }
    size_t base_len;
    if (loc_len >= 2 && loc[0] == '/' && loc[1] == '/') base_len = u->scheme_len + 1;
    else if (loc_len && loc[0] == '/') base_len = u->scheme_len + 3 + u->authority_len + (u->userinfo ? u->userinfo_len + 1 : 0);
    else {
        size_t path = strcspn(u->target, "?#");
        while (path && u->target[path - 1] != '/') path--;
        base_len = (size_t)(u->target - u->scheme) + path;
        if (path == 0) {
            out = malloc(base_len + 1 + loc_len + 1);
            if (!out) return NULL;
            memcpy(out, u->scheme, base_len);
            out[base_len] = '/';
            memcpy(out + base_len + 1, loc, loc_len);
            out[base_len + 1 + loc_len] = 0;
            return out;
        }
    }
    out = malloc(base_len + loc_len + 1);
    if (!out) return NULL;
    memcpy(out, u->scheme, base_len);
    memcpy(out + base_len, loc, loc_len);
    out[base_len + loc_len] = 0;
    return out;
}

/* Where a redirect's location points, against the URL that was asked. */
static char *resolve_location(const url_parts *u, const char *loc, size_t loc_len) {
    char *out = resolve_location_raw(u, loc, loc_len);
    if (out) remove_dots(out);
    return out;
}

#endif

static int method_has_body(const char *m) { return !strcmp(m, "POST") || !strcmp(m, "PUT") || !strcmp(m, "PATCH"); }

/* -------------------------------------------------------- the public API */

uint32_t fx_net_abi_version(void) { return FX_NET_ABI_VERSION; }

fx_net_options fx_net_options_default(void) {
    fx_net_options o = {4, 0, "fluxion-net"};
    return o;
}

void fx_net_request_init(fx_net_request *r, const char *url) {
    memset(r, 0, sizeof *r);
    r->method = "GET";
    r->url = url;
    r->timeout_ms = 30000;
    r->redirects = 5;
    r->max_body = 64u * 1024 * 1024;
}

static const char *const error_names[] = {"Ok", "BadUrl", "NotSecure", "Dns", "Connect", "Tls", "Timeout", "Cancelled", "TooLarge", "Broken", "CannotSave", "OutOfMemory"};

const char *fx_net_error_name(int error) {
    return error >= 0 && error < (int)(sizeof error_names / sizeof *error_names) ? error_names[error] : NULL;
}

const char *fx_net_header_find(const fx_net_response *r, const char *name) {
    size_t n = strlen(name);
    for (uint32_t i = 0; i < r->header_count; i++)
        if (same_text(r->headers[i].name, strlen(r->headers[i].name), name, n)) return r->headers[i].value;
    return NULL;
}

/* The storage behind an answer: the body, then its headers and their text. */
typedef struct answer_block {
    uint8_t *body;
} answer_block;

void fx_net_done_free(fx_net_done *d) {
    if (d->storage) {
        free(((answer_block *)d->storage)->body);
        free(d->storage);
    }
    memset(d, 0, sizeof *d);
}

fx_net_client *fx_net_create(const fx_net_options *options) {
    fx_net_options o = options ? *options : fx_net_options_default();
    const char *ua = o.user_agent ? o.user_agent : "fluxion-net";
    if (has_line_break(ua)) ua = "fluxion-net";
    size_t ua_len = strlen(ua);
    fx_net_client *c = calloc(1, sizeof *c + ua_len + 1);
    if (!c) return NULL;
    memcpy(c->user_agent, ua, ua_len + 1);
    o.user_agent = c->user_agent;
    if (o.max_running > 255) o.max_running = 255;
    c->options = o;
    c->next_id = 1;
#if !FX_NET_WEB
    mutex_init(&c->lock);
    cond_init(&c->wake);
    c->net_ok = net_startup();
#endif
    return c;
}

static void job_free(job *j) {
    if (j->storage) {
        free(((answer_block *)j->storage)->body);
        free(j->storage);
    }
#if FX_NET_WEB
    if (j->fetch) web_release(j->fetch);
#endif
    free(j);
}

uint32_t fx_net_send(fx_net_client *c, const fx_net_request *r) {
    const char *method = r->method && *r->method ? r->method : "GET";
    const char *url = r->url ? r->url : "";
    /* Every string's length once, for the size and then the copy. */
    size_t small[2 * 16], *lens = r->header_count <= 16 ? small : malloc(2 * r->header_count * sizeof *lens);
    if (!lens) return 0;
    size_t size = sizeof(job) + r->header_count * sizeof(fx_net_header);
    size_t url_len = text_len(url) + 1, method_len = text_len(method) + 1;
    size_t type_len = r->content_type ? text_len(r->content_type) + 1 : 0, save_len = r->save_to ? text_len(r->save_to) + 1 : 0;
    size += url_len + method_len + type_len + save_len + r->body_len;
    for (size_t i = 0; i < r->header_count; i++) {
        lens[2 * i] = text_len(r->headers[i].name) + 1, lens[2 * i + 1] = text_len(r->headers[i].value) + 1;
        size += lens[2 * i] + lens[2 * i + 1];
    }
    job *j = NULL;
    if (c->count == c->cap) {
        size_t cap = c->cap ? c->cap * 2 : 16;
        job **grown = realloc(c->jobs, cap * sizeof *grown);
        if (!grown) goto out;
        c->jobs = grown, c->cap = cap;
    }
    if (!(j = malloc(size))) goto out;
    memset(j, 0, sizeof *j);
    atomic_init(&j->total, UNKNOWN_TOTAL);
    j->req = *r;
    fx_net_header *headers = (fx_net_header *)(j + 1);
    char *p = (char *)(headers + r->header_count);
#define COPY(field, text, len) (copy_bytes(p, text, len), j->req.field = p, p += len)
    COPY(url, url, url_len);
    COPY(method, method, method_len);
    if (type_len) COPY(content_type, r->content_type, type_len);
    if (save_len) COPY(save_to, r->save_to, save_len);
#undef COPY
    for (size_t i = 0; i < r->header_count; i++) {
        size_t n = lens[2 * i], v = lens[2 * i + 1];
        copy_bytes(p, r->headers[i].name, n), headers[i].name = p, p += n;
        copy_bytes(p, r->headers[i].value, v), headers[i].value = p, p += v;
    }
    j->req.headers = headers;
    if (r->body_len) memcpy(p, r->body, r->body_len);
    j->req.body = p;
    j->id = c->next_id++;
    if (c->next_id == 0) c->next_id = 1;
    c->jobs[c->count++] = j;
    start_waiting(c);
out:
    if (lens != small) free(lens);
    return j ? j->id : 0;
}

static job *find(const fx_net_client *c, uint32_t id) {
    for (size_t i = 0; i < c->count; i++)
        if (c->jobs[i]->id == id) return c->jobs[i];
    return NULL;
}

void fx_net_cancel(fx_net_client *c, uint32_t id) {
    job *j = find(c, id);
    if (!j) return;
    switch (atomic_load_explicit(&j->state, memory_order_acquire)) {
    case WAITING:
        j->error = fail(j, FX_NET_CANCELLED, "cancelled");
        atomic_store_explicit(&j->state, DONE, memory_order_release);
        break;
    case RUNNING: stop(c, j); break;
    default: break;
    }
}

int fx_net_get_progress(const fx_net_client *c, uint32_t id, fx_net_progress *out) {
    const job *j = find(c, id);
    if (!j) return 0;
    uint64_t total = atomic_load_explicit(&j->total, memory_order_acquire);
    out->started = atomic_load_explicit(&j->state, memory_order_acquire) != WAITING;
    out->received = atomic_load_explicit(&j->received, memory_order_acquire);
    out->has_total = total != UNKNOWN_TOTAL;
    out->total = out->has_total ? total : 0;
    return 1;
}

size_t fx_net_pending(const fx_net_client *c) { return c->count; }

size_t fx_net_update(fx_net_client *c, fx_net_done *into, size_t capacity) {
    if (c->count == 0) return 0;
    uint64_t now = 0;
    for (size_t i = 0; i < c->count; i++) {
        job *j = c->jobs[i];
#if FX_NET_WEB
        if (atomic_load_explicit(&j->state, memory_order_acquire) == RUNNING) web_poll(c, j);
#endif
        if (!j->req.timeout_ms || j->timed_out || atomic_load_explicit(&j->state, memory_order_acquire) != RUNNING) continue;
        if (!now) now = now_ns();
        if (now - j->started_ns < (uint64_t)j->req.timeout_ms * 1000000u) continue;
        j->timed_out = 1;
        stop(c, j);
    }
    size_t n = 0, i = 0;
    while (i < c->count && n < capacity) {
        job *j = c->jobs[i];
        if (atomic_load_explicit(&j->state, memory_order_acquire) != DONE) {
            i++;
            continue;
        }
        fx_net_done *d = &into[n++];
        d->id = j->id;
        d->error = j->error;
        d->reason = j->error ? j->reason : "";
        if (j->error && j->timed_out) d->error = FX_NET_TIMEOUT, d->reason = "the time it was given ran out";
        d->response = j->response;
        d->storage = j->storage;
        j->storage = NULL;
        memmove(&c->jobs[i], &c->jobs[i + 1], (c->count - i - 1) * sizeof *c->jobs);
        c->count--;
        job_free(j);
    }
    start_waiting(c);
    return n;
}

#if FX_NET_WEB
#include "Web/fluxion_net_web.inl"
#else

/* ------------------------------------------------------- workers, queue */

static void stop(fx_net_client *c, job *j) {
    (void)c;
    /* Its worker sees this within a slice of its waiting, and gives up. */
    atomic_store_explicit(&j->stopping, 1, memory_order_release);
}

static void perform(fx_net_client *c, job *j);

static void start_waiting(fx_net_client *c) {
    size_t running = 0;
    for (size_t i = 0; i < c->count; i++)
        if (atomic_load_explicit(&c->jobs[i]->state, memory_order_acquire) == RUNNING) running++;
    for (size_t i = 0; i < c->count && running < c->options.max_running; i++) {
        job *j = c->jobs[i];
        if (atomic_load_explicit(&j->state, memory_order_relaxed) != WAITING) continue;
        atomic_store_explicit(&j->state, RUNNING, memory_order_release);
        j->started_ns = now_ns();
        running++;
        if (c->thread_count < running && c->thread_count < c->options.max_running) {
            if (thread_start(&c->threads[c->thread_count], c)) c->thread_count++;
        }
        if (c->thread_count == 0) {
            /* Nowhere else to run it: it runs here, now. */
            perform(c, j);
            atomic_store_explicit(&j->state, DONE, memory_order_release);
            running--;
            continue;
        }
        mutex_lock(&c->lock);
        j->next_queued = NULL;
        if (c->queue_tail) c->queue_tail->next_queued = j;
        else c->queue_head = j;
        c->queue_tail = j;
        atomic_fetch_add_explicit(&c->queued, 1, memory_order_release);
        if (c->sleeping) cond_signal(&c->wake);
        mutex_unlock(&c->lock);
    }
}

static void worker_main(void *arg) {
    fx_net_client *c = arg;
    for (;;) {
        /* A moment's spin first: the next request of a game's frame usually
         * comes right after the last answer, and a sleeping thread takes
         * microseconds to wake. */
        for (int spin = 0; spin < 4000 && !atomic_load_explicit(&c->queued, memory_order_acquire) && !c->quit; spin++) cpu_relax();
        mutex_lock(&c->lock);
        while (!c->queue_head && !c->quit) {
            c->sleeping++;
            cond_wait(&c->wake, &c->lock);
            c->sleeping--;
        }
        job *j = c->queue_head;
        if (!j) {
            mutex_unlock(&c->lock);
            return;
        }
        c->queue_head = j->next_queued;
        if (!c->queue_head) c->queue_tail = NULL;
        atomic_fetch_sub_explicit(&c->queued, 1, memory_order_relaxed);
        mutex_unlock(&c->lock);
        perform(c, j);
        atomic_store_explicit(&j->state, DONE, memory_order_release);
    }
}

void fx_net_destroy(fx_net_client *c) {
    if (!c) return;
    for (size_t i = 0; i < c->count; i++) stop(c, c->jobs[i]);
    mutex_lock(&c->lock);
    c->quit = 1;
    cond_broadcast(&c->wake);
    mutex_unlock(&c->lock);
    for (size_t i = 0; i < c->thread_count; i++) thread_join(c->threads[i]);
    for (size_t i = 0; i < c->count; i++) job_free(c->jobs[i]);
    free(c->jobs);
    for (size_t i = 0; i < c->idle_count; i++) {
        conn *k = c->idle[i];
        if (k->tls) tls_close(k);
        sock_close(k->s);
        free(k);
    }
    mutex_destroy(&c->lock);
    cond_destroy(&c->wake);
    if (c->net_ok) net_cleanup();
    free(c);
}

/* ---------------------------------------------------- socket I/O, waiting */

/* Bytes from the socket: n, 0 at its end, -1 when it broke or was stopped. */
static long sock_read(sock_t s, job *j, void *dst, size_t cap) {
    for (;;) {
        long n = sock_recv(s, dst, cap);
        if (n >= 0) return n;
        if (n == -1 || job_stopping(j)) return -1;
        if (sock_wait(s, 0, SLICE_MS) < 0) return -1;
    }
}

static int sock_write(sock_t s, job *j, const void *src, size_t len) {
    const uint8_t *p = src;
    while (len) {
        long n = sock_send(s, p, len);
        if (n > 0) {
            p += n, len -= (size_t)n;
            continue;
        }
        if (n == -1 || job_stopping(j)) return -1;
        if (sock_wait(s, 1, SLICE_MS) < 0) return -1;
    }
    return 0;
}

#if FX_PLATFORM_WINDOWS
#include "Win/fluxion_net_tls_win.inl"
#elif defined(FX_NET_NO_TLS)
#include "NoImpl/fluxion_net_tls_noimpl.inl"
#else
#include "Posix/fluxion_net_tls_mbedtls.inl"
#endif

static long conn_raw_read(conn *k, job *j, void *dst, size_t cap) {
    return k->tls ? tls_read(k, j, dst, cap) : sock_read(k->s, j, dst, cap);
}

static int conn_write(conn *k, job *j, const void *src, size_t len) {
    return k->tls ? tls_write(k, j, src, len) : sock_write(k->s, j, src, len);
}

/* More bytes into the read buffer: how many, 0 at the end, -1 broken. */
static long conn_fill(conn *k, job *j) {
    if (k->pos == k->len) k->pos = k->len = 0;
    else if (k->pos) memmove(k->buf, k->buf + k->pos, k->len - k->pos), k->len -= k->pos, k->pos = 0;
    if (k->len == sizeof k->buf) return -1;
    long n = conn_raw_read(k, j, k->buf + k->len, sizeof k->buf - k->len);
    if (n > 0) k->len += (size_t)n;
    return n;
}

/* Bytes, buffered first and then straight from the connection. */
static long conn_read(conn *k, job *j, void *dst, size_t cap) {
    if (k->pos < k->len) {
        size_t n = k->len - k->pos < cap ? k->len - k->pos : cap;
        memcpy(dst, k->buf + k->pos, n);
        k->pos += n;
        return (long)n;
    }
    return conn_raw_read(k, j, dst, cap);
}

static void conn_close(conn *k) {
    if (k->tls) tls_close(k);
    sock_close(k->s);
    free(k);
}

static const char *connect_reason(int error) {
    return error == FX_NET_DNS ? "UnknownHostName" : "ConnectionRefused";
}

/* A connection to the URL's host: one kept from before, or a new one. */
static int acquire(fx_net_client *c, job *j, const url_parts *u, conn **out, int *reused) {
    *reused = 0;
    mutex_lock(&c->lock);
    for (size_t i = c->idle_count; i-- > 0;) {
        conn *k = c->idle[i];
        if (k->https != u->https || k->port != u->port || strcmp(k->host, u->host) != 0) continue;
        c->idle[i] = c->idle[--c->idle_count];
        mutex_unlock(&c->lock);
        if (sock_alive(k->s)) {
            *out = k, *reused = 1;
            return FX_NET_OK;
        }
        conn_close(k);
        mutex_lock(&c->lock);
        i = c->idle_count;
    }
    mutex_unlock(&c->lock);
    conn *k = malloc(sizeof *k);
    if (!k) return fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
    k->https = u->https, k->port = u->port, k->tls = NULL, k->pos = k->len = 0;
    memcpy(k->host, u->host, sizeof k->host);
    const char *reason = NULL;
    int error = sock_connect(u->host, u->port, j, &k->s, &reason);
    if (error) {
        free(k);
        return fail(j, job_stopping(j) ? FX_NET_CANCELLED : error, job_stopping(j) ? "cancelled" : reason ? reason : connect_reason(error));
    }
    if (u->https && (error = tls_open(k, j, u->host, &reason)) != FX_NET_OK) {
        sock_close(k->s);
        free(k);
        return fail(j, job_stopping(j) ? FX_NET_CANCELLED : error, job_stopping(j) ? "cancelled" : reason);
    }
    *out = k;
    return FX_NET_OK;
}

static void release(fx_net_client *c, conn *k) {
    mutex_lock(&c->lock);
    if (c->idle_count < POOL_MAX && !c->quit) {
        c->idle[c->idle_count++] = k;
        k = NULL;
    }
    mutex_unlock(&c->lock);
    if (k) conn_close(k);
}

/* -------------------------------------------------------------- the head */

typedef struct head {
    unsigned status;
    int keep_alive, chunked, has_length, encoding;
    uint64_t length;
    const char *location;
    size_t location_len;
    size_t count, end;
    struct { uint32_t name, name_len, value, value_len; } h[MAX_HEADERS];
} head;

enum { ENC_IDENTITY, ENC_GZIP, ENC_DEFLATE, ENC_OTHER };

static size_t find_head_end(const uint8_t *b, size_t from, size_t len) {
    for (size_t i = from; i + 3 < len; i++)
        if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n') return i + 4;
    return 0;
}

/* The answer's head, read into the buffer and taken apart there. -2 when the
 * connection ended before a byte of it came. */
static int read_head(conn *k, job *j, head *h) {
    for (;;) {
        size_t end, scanned = 0;
        while (!(end = find_head_end(k->buf + k->pos, scanned, k->len - k->pos))) {
            scanned = k->len - k->pos > 3 ? k->len - k->pos - 3 : 0;
            long n = conn_fill(k, j);
            if (n <= 0 && k->len == 0) return -2;
            if (n <= 0) return fail(j, FX_NET_BROKEN, k->len == sizeof k->buf ? "the answer's head is too long" : "the connection broke before the answer came");
        }
        const char *b = (const char *)k->buf + k->pos;
        memset(h, 0, offsetof(head, h));
        h->end = end;
        if (end < 12 || memcmp(b, "HTTP/1.", 7) != 0 || b[8] != ' ') return fail(j, FX_NET_BROKEN, "what came back was not HTTP");
        h->keep_alive = b[7] == '1';
        for (int i = 9; i < 12; i++) {
            if (b[i] < '0' || b[i] > '9') return fail(j, FX_NET_BROKEN, "what came back was not HTTP");
            h->status = h->status * 10 + (unsigned)(b[i] - '0');
        }
        const char *p = memchr(b, '\n', end) + 1;
        while (p < b + end - 2) {
            const char *eol = memchr(p, '\n', (size_t)(b + end - p));
            const char *line_end = eol[-1] == '\r' ? eol - 1 : eol;
            const char *colon = memchr(p, ':', (size_t)(line_end - p));
            if (!colon || h->count == MAX_HEADERS) return fail(j, FX_NET_BROKEN, "the answer's headers do not parse");
            const char *v = colon + 1, *ve = line_end;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            size_t nl = (size_t)(colon - p), vl = (size_t)(ve - v);
            h->h[h->count].name = (uint32_t)(p - b), h->h[h->count].name_len = (uint32_t)nl;
            h->h[h->count].value = (uint32_t)(v - b), h->h[h->count].value_len = (uint32_t)vl;
            h->count++;
            if (same_text(p, nl, "content-length", 14)) {
                h->has_length = 1, h->length = 0;
                for (const char *d = v; d < ve; d++) {
                    if (*d < '0' || *d > '9') return fail(j, FX_NET_BROKEN, "the answer's length is not a number");
                    h->length = h->length * 10 + (uint64_t)(*d - '0');
                }
            } else if (same_text(p, nl, "transfer-encoding", 17)) {
                h->chunked = vl >= 7 && same_text(ve - 7, 7, "chunked", 7);
            } else if (same_text(p, nl, "content-encoding", 16)) {
                h->encoding = vl == 0 || same_text(v, vl, "identity", 8) ? ENC_IDENTITY : same_text(v, vl, "gzip", 4) || same_text(v, vl, "x-gzip", 6) ? ENC_GZIP : same_text(v, vl, "deflate", 7) ? ENC_DEFLATE : ENC_OTHER;
            } else if (same_text(p, nl, "connection", 10)) {
                if (same_text(v, vl, "close", 5)) h->keep_alive = 0;
                else if (same_text(v, vl, "keep-alive", 10)) h->keep_alive = 1;
            } else if (same_text(p, nl, "location", 8)) {
                h->location = v, h->location_len = vl;
            }
            p = eol + 1;
        }
        /* An interim answer (100 Continue) is not the answer. */
        if (h->status >= 100 && h->status < 200 && h->status != 101) {
            k->pos += end;
            continue;
        }
        return FX_NET_OK;
    }
}

/* ------------------------------------------------------------- the body */

typedef struct body {
    int kind; /* 0 none, 1 length, 2 chunked, 3 until close, 4 ended */
    uint64_t left;
    int chunk_started;
} body;

static int read_line(conn *k, job *j, char *line, size_t cap) {
    for (;;) {
        uint8_t *nl = memchr(k->buf + k->pos, '\n', k->len - k->pos);
        if (nl) {
            size_t n = (size_t)(nl - (k->buf + k->pos));
            if (n && nl[-1] == '\r') n--;
            if (n >= cap) return fail(j, FX_NET_BROKEN, "the answer's chunks do not parse");
            memcpy(line, k->buf + k->pos, n);
            line[n] = 0;
            k->pos = (size_t)(nl + 1 - k->buf);
            return FX_NET_OK;
        }
        if (conn_fill(k, j) <= 0) return fail(j, FX_NET_BROKEN, "the connection broke in the middle of the answer");
    }
}

/* The body's next bytes: n, 0 at its end, -1 failed (j->error set). */
static long body_read(conn *k, job *j, body *b, void *dst, size_t cap) {
    if (b->kind == 0 || b->kind == 4) return 0;
    if (b->kind == 2 && b->left == 0) {
        char line[128];
        if (b->chunk_started && (j->error = read_line(k, j, line, sizeof line)) != FX_NET_OK) return -1;
        if ((j->error = read_line(k, j, line, sizeof line)) != FX_NET_OK) return -1;
        uint64_t size = 0;
        const char *p = line;
        int digits = 0;
        for (;; p++, digits++) {
            int ch = lower((unsigned char)*p), d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
            if (d < 0) break;
            size = size << 4 | (uint64_t)d;
        }
        if (!digits) return j->error = fail(j, FX_NET_BROKEN, "the answer's chunks do not parse"), -1;
        b->chunk_started = 1;
        if (size == 0) {
            do {
                if ((j->error = read_line(k, j, line, sizeof line)) != FX_NET_OK) return -1;
            } while (line[0]);
            b->kind = 4;
            return 0;
        }
        b->left = size;
    }
    if ((b->kind == 1 || b->kind == 2) && cap > b->left) cap = (size_t)b->left;
    if (b->kind == 1 && cap == 0) {
        b->kind = 4;
        return 0;
    }
    long n = conn_read(k, j, dst, cap);
    if (n == 0 && b->kind == 3) {
        b->kind = 4;
        return 0;
    }
    if (n <= 0) return j->error = fail(j, FX_NET_BROKEN, "the connection broke in the middle of the answer"), -1;
    if (b->kind != 3) b->left -= (uint64_t)n;
    atomic_fetch_add_explicit(&j->received, (uint64_t)n, memory_order_release);
    return n;
}

/* The whole body into memory, up to max. */
static int body_to_memory(conn *k, job *j, body *b, uint64_t max, uint8_t **out, uint64_t *out_len) {
    size_t len = 0;
    if (b->kind == 1) {
        /* Its length known: read straight into a buffer of that size. */
        if (b->left > max) return fail(j, FX_NET_TOO_LARGE, "the body is longer than the request allows");
        size_t want = (size_t)b->left;
        uint8_t *buf = malloc(want ? want : 1);
        if (!buf) return fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
        while (len < want) {
            long n = body_read(k, j, b, buf + len, want - len);
            if (n <= 0) return free(buf), n < 0 ? j->error : fail(j, FX_NET_BROKEN, "the connection broke in the middle of the answer");
            len += (size_t)n;
        }
        b->kind = 4;
        *out = buf, *out_len = len;
        return FX_NET_OK;
    }
    size_t cap = max < 16 * 1024 ? (size_t)max : 16 * 1024;
    uint8_t *buf = malloc(cap ? cap : 1);
    if (!buf) return fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
    for (;;) {
        if (len == cap) {
            if (cap >= max) {
                uint8_t probe;
                long n = body_read(k, j, b, &probe, 1);
                if (n == 0) break;
                free(buf);
                return n < 0 ? j->error : fail(j, FX_NET_TOO_LARGE, "the body is longer than the request allows");
            }
            size_t grown = cap * 2 > max ? (size_t)max : cap * 2;
            uint8_t *g = realloc(buf, grown);
            if (!g) return free(buf), fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
            buf = g, cap = grown;
        }
        long n = body_read(k, j, b, buf + len, cap - len);
        if (n < 0) return free(buf), j->error;
        if (n == 0) break;
        len += (size_t)n;
    }
    *out = buf, *out_len = len;
    return FX_NET_OK;
}

static int save_bytes(job *j, const char *path, const uint8_t *bytes, size_t len, conn *k, body *b, uint64_t *size) {
    if (!file_make_parents(path)) return fail(j, FX_NET_CANNOT_SAVE, file_error());
    size_t path_len = strlen(path);
    char *part = malloc(path_len + 6);
    if (!part) return fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
    memcpy(part, path, path_len), memcpy(part + path_len, ".part", 6);
    file_t f = file_create(part);
    if (!f) return free(part), fail(j, FX_NET_CANNOT_SAVE, file_error());
    int error = FX_NET_OK;
    uint64_t n = 0;
    if (bytes) {
        if (!file_write(f, bytes, len)) error = fail(j, FX_NET_CANNOT_SAVE, "the file could not be written");
        n = len;
    } else {
        static _Thread_local uint8_t chunk[64 * 1024];
        for (;;) {
            long got = body_read(k, j, b, chunk, sizeof chunk);
            if (got < 0) {
                error = j->error;
                break;
            }
            if (got == 0) break;
            if (!file_write(f, chunk, (size_t)got)) {
                error = fail(j, FX_NET_CANNOT_SAVE, "the file could not be written");
                break;
            }
            n += (uint64_t)got;
        }
    }
    if (!file_close(f) && !error) error = fail(j, FX_NET_CANNOT_SAVE, "the file could not be written");
    if (!error && !file_rename(part, path)) error = fail(j, FX_NET_CANNOT_SAVE, file_error());
    if (error) file_delete(part);
    free(part);
    *size = n;
    return error;
}

/* --------------------------------------------------------- the request */

static void base64(const uint8_t *in, size_t n, char *out) {
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0;
    for (; i + 2 < n; i += 3, out += 4) {
        uint32_t v = (uint32_t)in[i] << 16 | (uint32_t)in[i + 1] << 8 | in[i + 2];
        out[0] = a[v >> 18], out[1] = a[v >> 12 & 63], out[2] = a[v >> 6 & 63], out[3] = a[v & 63];
    }
    if (i < n) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0);
        out[0] = a[v >> 18], out[1] = a[v >> 12 & 63], out[2] = i + 1 < n ? a[v >> 6 & 63] : '=', out[3] = '=';
        out += 4;
    }
    *out = 0;
}

/* The request's head (and its body, when small) written into one buffer. */
static char *build_request(fx_net_client *c, job *j, const url_parts *u, int has_body, size_t *len, int *body_inline) {
    const fx_net_request *r = &j->req;
    size_t size = 256 + strlen(r->method) + u->target_len + u->authority_len + strlen(c->user_agent) + u->userinfo_len * 2;
    size += r->content_type ? strlen(r->content_type) : 24;
    for (size_t i = 0; i < r->header_count; i++) size += strlen(r->headers[i].name) + strlen(r->headers[i].value) + 4;
    *body_inline = has_body && r->body_len <= 16 * 1024;
    if (*body_inline) size += r->body_len;
    char *out = malloc(size), *p = out;
    if (!out) return NULL;
#define PUT(text, n) (memcpy(p, text, n), p += (n))
#define PUTS(text) PUT(text, strlen(text))
    PUTS(r->method);
    *p++ = ' ';
    if (u->target_len == 0 || u->target[0] != '/') *p++ = '/';
    PUT(u->target, u->target_len);
    PUTS(" HTTP/1.1\r\nhost: ");
    PUT(u->authority, u->authority_len);
    if (u->userinfo) {
        PUTS("\r\nauthorization: Basic ");
        base64((const uint8_t *)u->userinfo, u->userinfo_len, p);
        p += strlen(p);
    }
    PUTS("\r\nuser-agent: ");
    PUTS(c->user_agent);
    PUTS("\r\nconnection: keep-alive\r\naccept-encoding: gzip, deflate\r\n");
    if (has_body) {
        p += sprintf(p, "content-length: %llu\r\ncontent-type: ", (unsigned long long)r->body_len);
        PUTS(r->content_type ? r->content_type : "application/octet-stream");
        PUTS("\r\n");
    }
    for (size_t i = 0; i < r->header_count; i++) {
        PUTS(r->headers[i].name);
        PUTS(": ");
        PUTS(r->headers[i].value);
        PUTS("\r\n");
    }
    PUTS("\r\n");
    if (*body_inline) PUT(r->body, r->body_len);
#undef PUT
#undef PUTS
    *len = (size_t)(p - out);
    return out;
}

static int redirect_status(unsigned s) { return s == 301 || s == 302 || s == 303 || s == 307 || s == 308; }

/* One request, start to end, on a worker. */
static int attempt(fx_net_client *c, job *j, const url_parts *u, int has_body, conn **kept, head *h) {
    int reused, error;
    for (int round = 0;; round++) {
        if ((error = acquire(c, j, u, kept, &reused)) != FX_NET_OK) return error;
        conn *k = *kept;
        size_t len;
        int body_inline;
        char *req = build_request(c, j, u, has_body, &len, &body_inline);
        if (!req) return fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
        int sent = conn_write(k, j, req, len) == 0 && (body_inline || !has_body || conn_write(k, j, j->req.body, j->req.body_len) == 0);
        free(req);
        error = sent ? read_head(k, j, h) : -2;
        /* A kept connection the server had closed: once more, on a new one. */
        if (error == -2 && reused && round == 0 && !job_stopping(j)) {
            conn_close(k);
            *kept = NULL;
            continue;
        }
        if (error == -2) error = fail(j, FX_NET_BROKEN, "the connection broke before the answer came");
        if (error) {
            conn_close(k);
            *kept = NULL;
        }
        return error;
    }
}

static int build_answer(job *j, conn *k, const head *h) {
    size_t size = sizeof(answer_block) + h->count * sizeof(fx_net_header);
    for (size_t i = 0; i < h->count; i++) size += h->h[i].name_len + h->h[i].value_len + 2;
    answer_block *block = malloc(size);
    if (!block) return fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
    block->body = NULL;
    fx_net_header *headers = (fx_net_header *)(block + 1);
    char *p = (char *)(headers + h->count);
    const char *b = (const char *)k->buf + k->pos;
    for (size_t i = 0; i < h->count; i++) {
        headers[i].name = p;
        memcpy(p, b + h->h[i].name, h->h[i].name_len), p += h->h[i].name_len, *p++ = 0;
        headers[i].value = p;
        memcpy(p, b + h->h[i].value, h->h[i].value_len), p += h->h[i].value_len, *p++ = 0;
    }
    j->storage = block;
    j->response.status = h->status;
    j->response.header_count = (uint32_t)h->count;
    j->response.headers = headers;
    return FX_NET_OK;
}

static int perform_on(fx_net_client *c, job *j) {
    fx_net_request *r = &j->req;
    for (size_t i = 0; i < r->header_count; i++)
        if (has_line_break(r->headers[i].name) || has_line_break(r->headers[i].value)) return fail(j, FX_NET_BAD_URL, "a header holds a line break");
    if (has_line_break(r->content_type) || strspn(r->method, "ABCDEFGHIJKLMNOPQRSTUVWXYZ") != strlen(r->method)) return fail(j, FX_NET_BAD_URL, "the method or content type is not one");
    int has_body = r->body_len > 0 || method_has_body(r->method);
    int head_only = !strcmp(r->method, "HEAD");
    uint32_t redirects_left = r->redirects;
    char *owned = NULL;
    const char *url = r->url;
    int error;
    for (;;) {
        url_parts u;
        conn *k = NULL;
        head h;
        if ((error = parse_url(url, &u, c->options.allow_plain_http, j)) != FX_NET_OK) break;
        if (!c->net_ok) {
            error = fail(j, FX_NET_CONNECT, "the system's sockets could not be started");
            break;
        }
        if ((error = attempt(c, j, &u, has_body, &k, &h)) != FX_NET_OK) break;
        body b = {0, 0, 0};
        if (!head_only && h.status >= 200 && h.status != 204 && h.status != 304) {
            b.kind = h.chunked ? 2 : h.has_length ? 1 : 3;
            b.left = h.has_length && !h.chunked ? h.length : 0;
        }
        if (b.kind == 1) atomic_store_explicit(&j->total, h.length, memory_order_release);
        if (b.kind == 3) h.keep_alive = 0;
        if (!has_body && redirect_status(h.status) && h.location) {
            if (redirects_left == 0) {
                conn_close(k);
                error = fail(j, FX_NET_BROKEN, "TooManyHttpRedirects");
                break;
            }
            redirects_left--;
            char *next = resolve_location(&u, h.location, h.location_len);
            k->pos += h.end;
            uint8_t sink[4096];
            long n;
            while ((n = body_read(k, j, &b, sink, sizeof sink)) > 0) {}
            if (n < 0 || !h.keep_alive) conn_close(k);
            else release(c, k);
            free(owned);
            if (!next) return fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
            owned = next, url = next;
            atomic_store_explicit(&j->received, 0, memory_order_release);
            atomic_store_explicit(&j->total, UNKNOWN_TOTAL, memory_order_release);
            continue;
        }
        if ((error = build_answer(j, k, &h)) != FX_NET_OK) {
            conn_close(k);
            break;
        }
        k->pos += h.end;
        if (h.encoding == ENC_OTHER) {
            conn_close(k);
            error = fail(j, FX_NET_BROKEN, "the answer is compressed in a way that is not read");
            break;
        }
        answer_block *block = j->storage;
        int saving = r->save_to && h.status >= 200 && h.status < 300;
        uint64_t limit = saving ? UINT64_MAX : r->max_body;
        if (h.encoding == ENC_IDENTITY && saving) {
            error = save_bytes(j, r->save_to, NULL, 0, k, &b, &j->response.size);
        } else if (h.encoding == ENC_IDENTITY) {
            error = body_to_memory(k, j, &b, limit, &block->body, &j->response.body_len);
            j->response.body = block->body;
            j->response.size = j->response.body_len;
        } else {
            uint8_t *raw;
            uint64_t raw_len;
            uint64_t raw_limit = limit == UINT64_MAX ? limit : limit + limit / 8 + 4096;
            error = body_to_memory(k, j, &b, raw_limit, &raw, &raw_len);
            if (!error) {
                uint8_t *plain = NULL;
                size_t plain_len = 0;
                int z = fx_net_inflate(raw, (size_t)raw_len, h.encoding == ENC_GZIP, limit, &plain, &plain_len);
                free(raw);
                if (z == INFLATE_TOO_LARGE) error = fail(j, FX_NET_TOO_LARGE, "the body is longer than the request allows");
                else if (z == INFLATE_NO_MEMORY) error = fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
                else if (z) error = fail(j, FX_NET_BROKEN, "the answer's compressed body is broken");
                else {
                    atomic_store_explicit(&j->received, plain_len, memory_order_release);
                    if (saving) {
                        error = save_bytes(j, r->save_to, plain, plain_len, NULL, NULL, &j->response.size);
                        free(plain);
                    } else {
                        block->body = plain;
                        j->response.body = plain;
                        j->response.body_len = j->response.size = plain_len;
                    }
                }
            }
        }
        if (!error && h.keep_alive && b.kind != 3 && k->pos == k->len) release(c, k);
        else conn_close(k);
        break;
    }
    free(owned);
    return error;
}

static void perform(fx_net_client *c, job *j) {
    int error = job_stopping(j) ? fail(j, FX_NET_CANCELLED, "cancelled") : perform_on(c, j);
    if (error && job_stopping(j)) error = fail(j, FX_NET_CANCELLED, "cancelled");
    if (error && j->storage) {
        free(((answer_block *)j->storage)->body);
        free(j->storage);
        j->storage = NULL;
        memset(&j->response, 0, sizeof j->response);
    }
    j->error = error;
}

#endif
