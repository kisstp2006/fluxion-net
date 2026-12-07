/* SPDX-License-Identifier: BSD-2-Clause */
/* Windows: Winsock, slim reader/writer locks, files by their UTF-16 names. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

typedef SOCKET sock_t;
typedef SRWLOCK fx_mutex;
typedef CONDITION_VARIABLE fx_cond;
typedef HANDLE fx_thread;
typedef HANDLE file_t;

static void mutex_init(fx_mutex *m) { InitializeSRWLock(m); }
static void mutex_destroy(fx_mutex *m) { (void)m; }
static void mutex_lock(fx_mutex *m) { AcquireSRWLockExclusive(m); }
static void mutex_unlock(fx_mutex *m) { ReleaseSRWLockExclusive(m); }
static void cond_init(fx_cond *c) { InitializeConditionVariable(c); }
static void cond_destroy(fx_cond *c) { (void)c; }
static void cond_wait(fx_cond *c, fx_mutex *m) { SleepConditionVariableSRW(c, m, INFINITE, 0); }
static void cond_signal(fx_cond *c) { WakeConditionVariable(c); }
static void cond_broadcast(fx_cond *c) { WakeAllConditionVariable(c); }
static void cpu_relax(void) { YieldProcessor(); }

static DWORD WINAPI thread_entry(LPVOID arg) {
    worker_main(arg);
    return 0;
}

static int thread_start(fx_thread *t, void *arg) {
    *t = CreateThread(NULL, 0, thread_entry, arg, 0, NULL);
    return *t != NULL;
}

static void thread_join(fx_thread t) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}

static uint64_t now_ns(void) {
    static LARGE_INTEGER frequency;
    LARGE_INTEGER t;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&t);
    return (uint64_t)((double)t.QuadPart * 1e9 / (double)frequency.QuadPart);
}

static int net_startup(void) {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
}

static void net_cleanup(void) { WSACleanup(); }

static long sock_recv(sock_t s, void *dst, size_t cap) {
    int n = recv(s, dst, cap > 0x40000000 ? 0x40000000 : (int)cap, 0);
    if (n >= 0) return n;
    return WSAGetLastError() == WSAEWOULDBLOCK ? -2 : -1;
}

static long sock_send(sock_t s, const void *src, size_t len) {
    int n = send(s, src, len > 0x40000000 ? 0x40000000 : (int)len, 0);
    if (n >= 0) return n;
    return WSAGetLastError() == WSAEWOULDBLOCK ? -2 : -1;
}

/* 1 when it can go on, 0 when the time ran out, -1 when it broke. */
static int sock_wait(sock_t s, int for_write, int ms) {
    WSAPOLLFD p = {s, for_write ? POLLWRNORM : POLLRDNORM, 0};
    int r = WSAPoll(&p, 1, ms);
    return r > 0 ? 1 : r == 0 ? 0 : -1;
}

static void sock_close(sock_t s) { closesocket(s); }

/* Whether a kept connection is still open: nothing to read from it yet,
 * rather than its end. */
static int sock_alive(sock_t s) {
    char b;
    int n = recv(s, &b, 1, MSG_PEEK);
    return n < 0 && WSAGetLastError() == WSAEWOULDBLOCK;
}

static const char *wsa_reason(int e) {
    switch (e) {
    case WSAECONNREFUSED: return "ConnectionRefused";
    case WSAENETUNREACH: return "NetworkUnreachable";
    case WSAEHOSTUNREACH: return "HostUnreachable";
    case WSAETIMEDOUT: return "ConnectionTimedOut";
    case WSAEADDRNOTAVAIL: return "AddressUnavailable";
    case WSAENETDOWN: return "NetworkDown";
    default: return "ConnectionRefused";
    }
}

static int sock_connect(const char *host, uint16_t port, job *j, sock_t *out, const char **reason) {
    char service[8];
    snprintf(service, sizeof service, "%u", port);
    ADDRINFOA hints = {0}, *found = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    int r = getaddrinfo(host, service, &hints, &found);
    if (r != 0) {
        *reason = r == WSAHOST_NOT_FOUND || r == WSANO_DATA ? "UnknownHostName" : r == WSATRY_AGAIN ? "TemporaryNameServerFailure" : "NameServerFailure";
        return FX_NET_DNS;
    }
    int last = WSAECONNREFUSED;
    for (ADDRINFOA *a = found; a; a = a->ai_next) {
        SOCKET s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        u_long on = 1;
        BOOL nodelay = TRUE;
        ioctlsocket(s, FIONBIO, &on);
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof nodelay);
        if (connect(s, a->ai_addr, (int)a->ai_addrlen) == 0) {
            freeaddrinfo(found);
            *out = s;
            return FX_NET_OK;
        }
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            last = WSAGetLastError();
            closesocket(s);
            continue;
        }
        /* select, not WSAPoll: it is select that says a connect failed. */
        uint64_t began = now_ns();
        for (;;) {
            fd_set w, e;
            FD_ZERO(&w);
            FD_ZERO(&e);
            FD_SET(s, &w);
            FD_SET(s, &e);
            struct timeval tv = {0, SLICE_MS * 1000};
            int ready = select(0, NULL, &w, &e, &tv);
            if (job_stopping(j)) {
                closesocket(s);
                freeaddrinfo(found);
                return FX_NET_CANCELLED;
            }
            /* Another address to try: this one gets two seconds, so an
             * address that never answers (IPv6 with no route) does not
             * take all of the request's time. */
            if (ready == 0 && a->ai_next && now_ns() - began > 2000000000u) {
                last = WSAETIMEDOUT;
                sock_close(s);
                break;
            }
            if (ready == 0) continue;
            int err = 0, len = sizeof err;
            if (ready < 0 || FD_ISSET(s, &e)) getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &len);
            if (ready > 0 && !err && FD_ISSET(s, &w)) {
                freeaddrinfo(found);
                *out = s;
                return FX_NET_OK;
            }
            last = err ? err : WSAECONNREFUSED;
            closesocket(s);
            break;
        }
    }
    freeaddrinfo(found);
    *reason = wsa_reason(last);
    return FX_NET_CONNECT;
}

/* --------------------------------------------------------------- files */

static _Thread_local DWORD file_last_error;

static wchar_t *wide(const char *path) {
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t *w = n > 0 ? malloc((size_t)n * sizeof *w) : NULL;
    if (w) MultiByteToWideChar(CP_UTF8, 0, path, -1, w, n);
    return w;
}

static const char *file_error(void) {
    switch (file_last_error) {
    case ERROR_ACCESS_DENIED: return "AccessDenied";
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return "FileNotFound";
    case ERROR_DISK_FULL: return "NoSpaceLeft";
    case ERROR_SHARING_VIOLATION: return "FileBusy";
    default: return "Unexpected";
    }
}

/* The folders above the file, made where they are not. */
static int file_make_parents(const char *path) {
    wchar_t *w = wide(path);
    if (!w) return file_last_error = ERROR_NOT_ENOUGH_MEMORY, 0;
    size_t n = wcslen(w), start = 0;
    if (n >= 2 && w[1] == L':') start = 3;
    else if (n >= 2 && (w[0] == L'\\' || w[0] == L'/') && (w[1] == L'\\' || w[1] == L'/')) {
        /* \\server\share\: the share is not made. */
        int seps = 0;
        for (start = 2; start < n && seps < 2; start++)
            if (w[start] == L'\\' || w[start] == L'/') seps++;
    }
    int ok = 1;
    for (size_t i = start; i < n && ok; i++) {
        if (w[i] != L'\\' && w[i] != L'/') continue;
        wchar_t keep = w[i];
        w[i] = 0;
        if (i > start && !CreateDirectoryW(w, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) ok = 0, file_last_error = GetLastError();
        w[i] = keep;
    }
    free(w);
    return ok;
}

static file_t file_create(const char *path) {
    wchar_t *w = wide(path);
    HANDLE h = w ? CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) file_last_error = GetLastError();
    free(w);
    return h == INVALID_HANDLE_VALUE ? NULL : h;
}

static int file_write(file_t f, const void *src, size_t len) {
    const uint8_t *p = src;
    while (len) {
        DWORD put, want = len > 0x40000000 ? 0x40000000 : (DWORD)len;
        if (!WriteFile(f, p, want, &put, NULL)) return file_last_error = GetLastError(), 0;
        p += put, len -= put;
    }
    return 1;
}

static int file_close(file_t f) { return CloseHandle(f) != 0; }

static int file_rename(const char *from, const char *to) {
    wchar_t *a = wide(from), *b = wide(to);
    int ok = a && b && MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
    if (!ok) file_last_error = GetLastError();
    free(a), free(b);
    return ok;
}

static void file_delete(const char *path) {
    wchar_t *w = wide(path);
    if (w) DeleteFileW(w);
    free(w);
}
