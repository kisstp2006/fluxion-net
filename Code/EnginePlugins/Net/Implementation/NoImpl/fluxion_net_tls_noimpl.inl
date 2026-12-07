/* SPDX-License-Identifier: BSD-2-Clause */
/* Where the system's TLS is not wired up yet: plain HTTP works, an https://
 * URL fails with FX_NET_TLS and says why. */
static int tls_open(conn *k, job *j, const char *host, const char **reason) {
    (void)k, (void)j, (void)host;
    *reason = "HTTPS is not built for this system yet";
    return FX_NET_TLS;
}

static int tls_write(conn *k, job *j, const void *src, size_t len) {
    (void)k, (void)j, (void)src, (void)len;
    return -1;
}

static long tls_read(conn *k, job *j, void *dst, size_t cap) {
    (void)k, (void)j, (void)dst, (void)cap;
    return -1;
}

static void tls_close(conn *k) { k->tls = NULL; }
