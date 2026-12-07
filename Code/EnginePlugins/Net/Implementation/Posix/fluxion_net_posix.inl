/* SPDX-License-Identifier: BSD-2-Clause */
/* Linux, Android and the other POSIX systems: BSD sockets and pthreads. */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef int sock_t;
typedef pthread_mutex_t fx_mutex;
typedef pthread_cond_t fx_cond;
typedef pthread_t fx_thread;
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static void mutex_init(fx_mutex *m) { pthread_mutex_init(m, NULL); }
static void mutex_destroy(fx_mutex *m) { pthread_mutex_destroy(m); }
static void mutex_lock(fx_mutex *m) { pthread_mutex_lock(m); }
static void mutex_unlock(fx_mutex *m) { pthread_mutex_unlock(m); }
static void cond_init(fx_cond *c) { pthread_cond_init(c, NULL); }
static void cond_destroy(fx_cond *c) { pthread_cond_destroy(c); }
static void cond_wait(fx_cond *c, fx_mutex *m) { pthread_cond_wait(c, m); }
static void cond_signal(fx_cond *c) { pthread_cond_signal(c); }
static void cond_broadcast(fx_cond *c) { pthread_cond_broadcast(c); }

static void cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("yield");
#endif
}

static void *thread_entry(void *arg) {
    worker_main(arg);
    return NULL;
}

static int thread_start(fx_thread *t, void *arg) { return pthread_create(t, NULL, thread_entry, arg) == 0; }
static void thread_join(fx_thread t) { pthread_join(t, NULL); }

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static int net_startup(void) { return 1; }
static void net_cleanup(void) {}

static long sock_recv(sock_t s, void *dst, size_t cap) {
    ssize_t n = recv(s, dst, cap, 0);
    if (n >= 0) return (long)n;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -2 : -1;
}

static long sock_send(sock_t s, const void *src, size_t len) {
    ssize_t n = send(s, src, len, MSG_NOSIGNAL);
    if (n >= 0) return (long)n;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -2 : -1;
}

static int sock_wait(sock_t s, int for_write, int ms) {
    struct pollfd p = {s, (short)(for_write ? POLLOUT : POLLIN), 0};
    int r = poll(&p, 1, ms);
    return r > 0 ? 1 : r == 0 || errno == EINTR ? 0 : -1;
}

static void sock_close(sock_t s) { close(s); }

static int sock_alive(sock_t s) {
    char b;
    ssize_t n = recv(s, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}

static const char *errno_reason(int e) {
    switch (e) {
    case ECONNREFUSED: return "ConnectionRefused";
    case ENETUNREACH: return "NetworkUnreachable";
    case EHOSTUNREACH: return "HostUnreachable";
    case ETIMEDOUT: return "ConnectionTimedOut";
    case EADDRNOTAVAIL: return "AddressUnavailable";
    case ENETDOWN: return "NetworkDown";
    default: return "ConnectionRefused";
    }
}

static int sock_connect(const char *host, uint16_t port, job *j, sock_t *out, const char **reason) {
    char service[8];
    snprintf(service, sizeof service, "%u", port);
    struct addrinfo hints, *found = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int r = getaddrinfo(host, service, &hints, &found);
    if (r != 0) {
        *reason = r == EAI_AGAIN ? "TemporaryNameServerFailure" : r == EAI_NONAME ? "UnknownHostName" : "NameServerFailure";
        return FX_NET_DNS;
    }
    int last = ECONNREFUSED;
    for (struct addrinfo *a = found; a; a = a->ai_next) {
        int s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s < 0) continue;
        int on = 1;
        fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        if (connect(s, a->ai_addr, a->ai_addrlen) == 0) {
            freeaddrinfo(found);
            *out = s;
            return FX_NET_OK;
        }
        if (errno != EINPROGRESS) {
            last = errno;
            close(s);
            continue;
        }
        uint64_t began = now_ns();
        for (;;) {
            int ready = sock_wait(s, 1, SLICE_MS);
            if (job_stopping(j)) {
                close(s);
                freeaddrinfo(found);
                return FX_NET_CANCELLED;
            }
            /* Another address to try: this one gets two seconds, so an
             * address that never answers (IPv6 with no route) does not
             * take all of the request's time. */
            if (ready == 0 && a->ai_next && now_ns() - began > 2000000000u) {
                last = ETIMEDOUT;
                sock_close(s);
                break;
            }
            if (ready == 0) continue;
            int err = 0;
            socklen_t len = sizeof err;
            getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
            if (ready > 0 && !err) {
                freeaddrinfo(found);
                *out = s;
                return FX_NET_OK;
            }
            last = err ? err : ECONNREFUSED;
            close(s);
            break;
        }
    }
    freeaddrinfo(found);
    *reason = errno_reason(last);
    return FX_NET_CONNECT;
}

#include "fluxion_net_posix_files.inl"
