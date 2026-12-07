/* SPDX-License-Identifier: BSD-2-Clause */
/* HTTPS on Linux and Android: Mbed TLS (TLS 1.2 and 1.3), checking the
 * server's certificate against the system's trusted roots and the host's
 * name. The roots are read once, from the first bundle or folder there is. */
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include <pthread.h>

typedef struct tls_state {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context entropy;
    sock_t s;
} tls_state;

static mbedtls_x509_crt tls_roots;
static pthread_once_t tls_once = PTHREAD_ONCE_INIT;
static const char *tls_failure;

static void tls_load_roots(void) {
    /* Where the systems keep them: Debian and Ubuntu, Fedora and RHEL,
     * openSUSE, older Red Hat, Alpine and the BSDs; then Android's folders
     * (the updatable one first) and the hashed folder most Linuxes have. */
    static const char *const bundles[] = {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem", "/etc/pki/tls/cacert.pem", "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", "/etc/ssl/cert.pem"};
    static const char *const folders[] = {"/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts", "/etc/ssl/certs"};
    if (psa_crypto_init() != PSA_SUCCESS) {
        tls_failure = "TlsInitializationFailed";
        return;
    }
    mbedtls_x509_crt_init(&tls_roots);
    for (size_t i = 0; i < sizeof bundles / sizeof *bundles && !tls_roots.raw.len; i++) mbedtls_x509_crt_parse_file(&tls_roots, bundles[i]);
    for (size_t i = 0; i < sizeof folders / sizeof *folders && !tls_roots.raw.len; i++) mbedtls_x509_crt_parse_path(&tls_roots, folders[i]);
    if (!tls_roots.raw.len) tls_failure = "CertificateBundleLoadFailure";
}

static int tls_send_cb(void *ctx, const unsigned char *buf, size_t len) {
    long n = sock_send(((tls_state *)ctx)->s, buf, len);
    return n >= 0 ? (int)n : n == -2 ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
}

static int tls_recv_cb(void *ctx, unsigned char *buf, size_t len) {
    long n = sock_recv(((tls_state *)ctx)->s, buf, len);
    return n >= 0 ? (int)n : n == -2 ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
}

/* Waits for what Mbed TLS asked for: 1 to try again, 0 when it is not
 * something to wait for. */
static int tls_wait(tls_state *t, job *j, int r) {
    if (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) return 1;
    if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
    if (job_stopping(j)) return 0;
    return sock_wait(t->s, r == MBEDTLS_ERR_SSL_WANT_WRITE, SLICE_MS) >= 0;
}

static const char *tls_reason(tls_state *t, int r) {
    if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
        uint32_t flags = mbedtls_ssl_get_verify_result(&t->ssl);
        if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH) return "CertificateHostMismatch";
        if (flags & MBEDTLS_X509_BADCERT_EXPIRED) return "CertificateExpired";
        if (flags & MBEDTLS_X509_BADCERT_FUTURE) return "CertificateNotYetValid";
        return "CertificateIssuerNotFound";
    }
    if (r == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) return "TlsAlert";
    if (r == MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE || r == MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION) return "TlsHandshakeFailure";
    if (r == MBEDTLS_ERR_SSL_CONN_EOF || r == MBEDTLS_ERR_NET_RECV_FAILED || r == MBEDTLS_ERR_NET_SEND_FAILED) return "the connection broke in the handshake";
    return "TlsInitializationFailed";
}

static void tls_free(tls_state *t) {
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_config_free(&t->conf);
    mbedtls_ctr_drbg_free(&t->drbg);
    mbedtls_entropy_free(&t->entropy);
    free(t);
}

static int tls_open(conn *k, job *j, const char *host, const char **reason) {
    pthread_once(&tls_once, tls_load_roots);
    if (tls_failure) return *reason = tls_failure, FX_NET_TLS;
    tls_state *t = calloc(1, sizeof *t);
    if (!t) return *reason = "OutOfMemory", FX_NET_OUT_OF_MEMORY;
    t->s = k->s;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    mbedtls_ctr_drbg_init(&t->drbg);
    mbedtls_entropy_init(&t->entropy);
    int r = mbedtls_ctr_drbg_seed(&t->drbg, mbedtls_entropy_func, &t->entropy, (const unsigned char *)"fluxion-net", 11);
    if (!r) r = mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (!r) {
        mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&t->conf, &tls_roots, NULL);
        mbedtls_ssl_conf_rng(&t->conf, mbedtls_ctr_drbg_random, &t->drbg);
        r = mbedtls_ssl_setup(&t->ssl, &t->conf);
    }
    if (!r) r = mbedtls_ssl_set_hostname(&t->ssl, host);
    if (!r) {
        mbedtls_ssl_set_bio(&t->ssl, t, tls_send_cb, tls_recv_cb, NULL);
        while ((r = mbedtls_ssl_handshake(&t->ssl)) != 0 && tls_wait(t, j, r)) {}
    }
    if (r) {
        *reason = tls_reason(t, r);
        tls_free(t);
        return FX_NET_TLS;
    }
    k->tls = t;
    return FX_NET_OK;
}

static int tls_write(conn *k, job *j, const void *src, size_t len) {
    tls_state *t = k->tls;
    const unsigned char *p = src;
    while (len) {
        int r = mbedtls_ssl_write(&t->ssl, p, len);
        if (r > 0) {
            p += r, len -= (size_t)r;
            continue;
        }
        if (!tls_wait(t, j, r)) return -1;
    }
    return 0;
}

/* Decrypted bytes: n, 0 at the end (the server's close_notify, or the
 * connection's end), -1 broken. */
static long tls_read(conn *k, job *j, void *dst, size_t cap) {
    tls_state *t = k->tls;
    for (;;) {
        int r = mbedtls_ssl_read(&t->ssl, dst, cap > 0x40000000 ? 0x40000000 : cap);
        if (r > 0) return r;
        if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == MBEDTLS_ERR_SSL_CONN_EOF) return 0;
        if (!tls_wait(t, j, r)) return -1;
    }
}

static void tls_close(conn *k) {
    tls_free(k->tls);
    k->tls = NULL;
}
