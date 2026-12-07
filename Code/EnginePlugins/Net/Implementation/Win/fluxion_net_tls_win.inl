/* SPDX-License-Identifier: BSD-2-Clause */
/* HTTPS on Windows: Schannel, the system's own TLS, checking the server's
 * certificate against the system's trusted roots and the host's name. */
#define SECURITY_WIN32
#include <schannel.h>
#include <security.h>
#include <sspi.h>

enum { TLS_IN = 16 * 1024 + 512 };

typedef struct tls_state {
    CtxtHandle context;
    SecPkgContext_StreamSizes sizes;
    uint8_t *plain;              /* decrypted, not yet given, inside in */
    size_t plain_len;
    size_t extra_at, extra_len;  /* the next record's bytes, after plain */
    size_t in_len;
    uint8_t *out;                /* one record being written */
    uint8_t in[TLS_IN];
} tls_state;

static CredHandle tls_credentials;
static INIT_ONCE tls_credentials_once = INIT_ONCE_STATIC_INIT;
static BOOL tls_credentials_ok;

static BOOL CALLBACK tls_acquire(PINIT_ONCE once, PVOID parameter, PVOID *context) {
    (void)once, (void)parameter, (void)context;
    SCHANNEL_CRED cred = {0};
    cred.dwVersion = SCHANNEL_CRED_VERSION;
    cred.dwFlags = SCH_CRED_AUTO_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
    tls_credentials_ok = AcquireCredentialsHandleA(NULL, (char *)UNISP_NAME_A, SECPKG_CRED_OUTBOUND, NULL, &cred, NULL, NULL, &tls_credentials, NULL) == SEC_E_OK;
    return TRUE;
}

static const char *tls_reason(SECURITY_STATUS s) {
    switch (s) {
    case SEC_E_UNTRUSTED_ROOT: return "CertificateIssuerNotFound";
    case SEC_E_CERT_EXPIRED: return "CertificateExpired";
    case SEC_E_WRONG_PRINCIPAL: return "CertificateHostMismatch";
    case CERT_E_CN_NO_MATCH: return "CertificateHostMismatch";
    case SEC_E_ILLEGAL_MESSAGE: return "TlsAlert";
    case SEC_E_ALGORITHM_MISMATCH: return "TlsHandshakeFailure";
    default: return "TlsInitializationFailed";
    }
}

static const DWORD tls_flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_EXTENDED_ERROR;

static int tls_send_token(conn *k, job *j, SecBuffer *token) {
    int ok = 1;
    if (token->cbBuffer && token->pvBuffer) ok = sock_write(k->s, j, token->pvBuffer, token->cbBuffer) == 0;
    if (token->pvBuffer) FreeContextBuffer(token->pvBuffer);
    token->pvBuffer = NULL, token->cbBuffer = 0;
    return ok;
}

/* The handshake from where t->in stands (a renegotiation passes the bytes
 * it came with). first: no context yet. */
static int tls_handshake(conn *k, job *j, tls_state *t, const char *host, int first, const char **reason) {
    DWORD attributes;
    SECURITY_STATUS s;
    if (first) {
        SecBuffer out = {0, SECBUFFER_TOKEN, NULL};
        SecBufferDesc out_desc = {SECBUFFER_VERSION, 1, &out};
        s = InitializeSecurityContextA(&tls_credentials, NULL, (char *)host, tls_flags, 0, 0, NULL, 0, &t->context, &out_desc, &attributes, NULL);
        if (s != SEC_I_CONTINUE_NEEDED) return *reason = tls_reason(s), FX_NET_TLS;
        if (!tls_send_token(k, j, &out)) return *reason = "the connection broke in the handshake", FX_NET_TLS;
    }
    for (;;) {
        if (t->in_len == 0 || first) {
            if (t->in_len == sizeof t->in) return *reason = "TlsRecordOverflow", FX_NET_TLS;
            long n = sock_read(k->s, j, t->in + t->in_len, sizeof t->in - t->in_len);
            if (n <= 0) return *reason = "the connection broke in the handshake", FX_NET_TLS;
            t->in_len += (size_t)n;
            first = 0;
        }
        SecBuffer in[2] = {{(unsigned long)t->in_len, SECBUFFER_TOKEN, t->in}, {0, SECBUFFER_EMPTY, NULL}};
        SecBuffer out[1] = {{0, SECBUFFER_TOKEN, NULL}};
        SecBufferDesc in_desc = {SECBUFFER_VERSION, 2, in}, out_desc = {SECBUFFER_VERSION, 1, out};
        s = InitializeSecurityContextA(&tls_credentials, &t->context, (char *)host, tls_flags, 0, 0, &in_desc, 0, NULL, &out_desc, &attributes, NULL);
        if (s == SEC_E_INCOMPLETE_MESSAGE) {
            first = 1; /* read more before trying again */
            continue;
        }
        if (s != SEC_E_OK && s != SEC_I_CONTINUE_NEEDED) {
            if (out[0].pvBuffer) FreeContextBuffer(out[0].pvBuffer);
            return *reason = tls_reason(s), FX_NET_TLS;
        }
        if (!tls_send_token(k, j, &out[0])) return *reason = "the connection broke in the handshake", FX_NET_TLS;
        if (in[1].BufferType == SECBUFFER_EXTRA && in[1].cbBuffer) {
            memmove(t->in, t->in + t->in_len - in[1].cbBuffer, in[1].cbBuffer);
            t->in_len = in[1].cbBuffer;
        } else {
            t->in_len = 0;
        }
        if (s == SEC_E_OK) return FX_NET_OK;
    }
}

static int tls_open(conn *k, job *j, const char *host, const char **reason) {
    InitOnceExecuteOnce(&tls_credentials_once, tls_acquire, NULL, NULL);
    if (!tls_credentials_ok) return *reason = "CertificateBundleLoadFailure", FX_NET_TLS;
    tls_state *t = calloc(1, sizeof *t);
    if (!t) return *reason = "OutOfMemory", FX_NET_OUT_OF_MEMORY;
    int error = tls_handshake(k, j, t, host, 1, reason);
    if (!error && QueryContextAttributesA(&t->context, SECPKG_ATTR_STREAM_SIZES, &t->sizes) != SEC_E_OK) error = FX_NET_TLS, *reason = "TlsInitializationFailed";
    if (!error && !(t->out = malloc(t->sizes.cbHeader + t->sizes.cbMaximumMessage + t->sizes.cbTrailer))) error = FX_NET_OUT_OF_MEMORY, *reason = "OutOfMemory";
    if (error) {
        if (t->context.dwLower || t->context.dwUpper) DeleteSecurityContext(&t->context);
        free(t);
        return error;
    }
    k->tls = t;
    return FX_NET_OK;
}

static int tls_write(conn *k, job *j, const void *src, size_t len) {
    tls_state *t = k->tls;
    const uint8_t *p = src;
    while (len) {
        size_t n = len < t->sizes.cbMaximumMessage ? len : t->sizes.cbMaximumMessage;
        memcpy(t->out + t->sizes.cbHeader, p, n);
        SecBuffer b[4] = {
            {t->sizes.cbHeader, SECBUFFER_STREAM_HEADER, t->out},
            {(unsigned long)n, SECBUFFER_DATA, t->out + t->sizes.cbHeader},
            {t->sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, t->out + t->sizes.cbHeader + n},
            {0, SECBUFFER_EMPTY, NULL},
        };
        SecBufferDesc desc = {SECBUFFER_VERSION, 4, b};
        if (EncryptMessage(&t->context, 0, &desc, 0) != SEC_E_OK) return -1;
        if (sock_write(k->s, j, t->out, b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer) != 0) return -1;
        p += n, len -= n;
    }
    return 0;
}

/* Decrypted bytes: n, 0 at the end (the server's close_notify, or the
 * connection's end), -1 broken. */
static long tls_read(conn *k, job *j, void *dst, size_t cap) {
    tls_state *t = k->tls;
    for (;;) {
        if (t->plain_len) {
            size_t n = t->plain_len < cap ? t->plain_len : cap;
            memcpy(dst, t->plain, n);
            t->plain += n, t->plain_len -= n;
            if (!t->plain_len) {
                memmove(t->in, t->in + t->extra_at, t->extra_len);
                t->in_len = t->extra_len, t->extra_len = 0;
            }
            return (long)n;
        }
        if (t->in_len) {
            SecBuffer b[4] = {{(unsigned long)t->in_len, SECBUFFER_DATA, t->in}, {0, SECBUFFER_EMPTY, NULL}, {0, SECBUFFER_EMPTY, NULL}, {0, SECBUFFER_EMPTY, NULL}};
            SecBufferDesc desc = {SECBUFFER_VERSION, 4, b};
            SECURITY_STATUS s = DecryptMessage(&t->context, &desc, 0, NULL);
            if (s == SEC_E_OK || s == SEC_I_RENEGOTIATE) {
                SecBuffer *data = NULL, *extra = NULL;
                for (int i = 0; i < 4; i++) {
                    if (b[i].BufferType == SECBUFFER_DATA) data = &b[i];
                    if (b[i].BufferType == SECBUFFER_EXTRA) extra = &b[i];
                }
                size_t extra_len = extra ? extra->cbBuffer : 0;
                if (s == SEC_I_RENEGOTIATE) {
                    /* TLS 1.3's tickets and key updates: the handshake goes
                     * on with the bytes that came after. */
                    memmove(t->in, t->in + t->in_len - extra_len, extra_len);
                    t->in_len = extra_len;
                    const char *reason;
                    if (tls_handshake(k, j, t, k->host, 0, &reason) != FX_NET_OK) return -1;
                    continue;
                }
                if (data && data->cbBuffer) {
                    t->plain = data->pvBuffer, t->plain_len = data->cbBuffer;
                    t->extra_at = t->in_len - extra_len, t->extra_len = extra_len;
                    continue;
                }
                memmove(t->in, t->in + t->in_len - extra_len, extra_len);
                t->in_len = extra_len;
                continue;
            }
            if (s == SEC_I_CONTEXT_EXPIRED) return 0;
            if (s != SEC_E_INCOMPLETE_MESSAGE) return -1;
        }
        if (t->in_len == sizeof t->in) return -1;
        long n = sock_read(k->s, j, t->in + t->in_len, sizeof t->in - t->in_len);
        if (n <= 0) return n;
        t->in_len += (size_t)n;
    }
}

static void tls_close(conn *k) {
    tls_state *t = k->tls;
    DeleteSecurityContext(&t->context);
    free(t->out);
    free(t);
    k->tls = NULL;
}
