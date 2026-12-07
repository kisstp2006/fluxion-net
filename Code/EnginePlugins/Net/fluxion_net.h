/* SPDX-License-Identifier: BSD-2-Clause */
/* Fluxion Net: web requests for games and the tools around them. Each request
 * runs on a worker thread of the client's, a few at a time, and the answers
 * are collected on the thread that asked, once a frame, so a game never waits
 * for the network.
 *
 *     fx_net_client *net = fx_net_create(NULL);
 *     fx_net_request r;
 *     fx_net_request_init(&r, "https://example.com/scores?game=1");
 *     uint32_t asked = fx_net_send(net, &r);
 *
 *     // Each frame:
 *     fx_net_done done[8];
 *     size_t n = fx_net_update(net, done, 8);
 *     for (size_t i = 0; i < n; i++) {
 *         if (done[i].error) log(fx_net_error_name(done[i].error), done[i].reason);
 *         else use(done[i].response.status, done[i].response.body, done[i].response.body_len);
 *         fx_net_done_free(&done[i]);
 *     }
 *
 * HTTP/1.1 is the library's own, over the system's sockets, with connections
 * kept alive and reused; HTTPS is the system's TLS (Schannel on Windows). A URL
 * goes out as it is written: its path and query are not encoded again, so a
 * request signed over its URL arrives with the URL it was signed over. */
#ifndef FLUXION_NET_H
#define FLUXION_NET_H

#include <stddef.h>
#include <stdint.h>

#include "fluxion_basics.h"

#define FX_NET_ABI_VERSION 1u

#if !defined(FX_NET_SHARED)
#define FX_NET_API
#elif defined(FX_NET_BUILD)
#define FX_NET_API FX_EXPORT
#else
#define FX_NET_API FX_IMPORT
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Why there is no answer; FX_NET_OK for an answer, whatever its status (a 404
 * is an answer, not a failure). fx_net_done.reason says more. */
typedef enum fx_net_error {
    FX_NET_OK = 0,
    FX_NET_BAD_URL,       /* not a URL, or not an http or https one */
    FX_NET_NOT_SECURE,    /* an http:// URL the client was not allowed to ask */
    FX_NET_DNS,           /* the host's name was not found */
    FX_NET_CONNECT,       /* the host was found but could not be reached */
    FX_NET_TLS,           /* no secure connection: a certificate not trusted, or out of date */
    FX_NET_TIMEOUT,       /* longer than fx_net_request.timeout_ms */
    FX_NET_CANCELLED,     /* fx_net_cancel ended it */
    FX_NET_TOO_LARGE,     /* the body was longer than fx_net_request.max_body */
    FX_NET_BROKEN,        /* the connection broke, or what came back was not HTTP */
    FX_NET_CANNOT_SAVE,   /* the file the body was saved to could not be written */
    FX_NET_OUT_OF_MEMORY,
} fx_net_error;

typedef struct fx_net_header {
    const char *name;
    const char *value;
} fx_net_header;

typedef struct fx_net_options {
    /* How many requests are on their way at once; the rest wait their turn. */
    uint32_t max_running;
    /* Whether http:// URLs are asked for. Off, only https:// are: a game's
     * requests carry keys and scores, and plain HTTP hands them to anyone on
     * the way. */
    uint32_t allow_plain_http;
    const char *user_agent;
} fx_net_options;

typedef struct fx_net_request {
    const char *method;            /* "GET" when NULL */
    const char *url;
    const fx_net_header *headers;
    size_t header_count;
    const void *body;
    size_t body_len;
    /* What the body is; application/octet-stream for a body without one. */
    const char *content_type;
    /* How long it may take, from when it starts to its last byte; 0 for as
     * long as it takes. */
    uint32_t timeout_ms;
    /* How many redirects a request without a body follows. A request with
     * one gives the redirect back as its answer. */
    uint32_t redirects;
    /* The longest body read into memory; a longer one fails with
     * FX_NET_TOO_LARGE. One saved to a file has no limit. */
    uint64_t max_body;
    /* The file the body goes into instead of memory, when the answer is a
     * success; any other's body is read into memory, to say why. It is written
     * as <path>.part and renamed when it is whole, so a file at the path is
     * never half of one; its folders are made. */
    const char *save_to;
} fx_net_request;

/* An answer: whatever its status. */
typedef struct fx_net_response {
    uint32_t status;
    uint32_t header_count;
    const fx_net_header *headers;
    /* Empty when the body went to a file. */
    const uint8_t *body;
    uint64_t body_len;
    /* How many bytes the body had, after any compression was undone. */
    uint64_t size;
} fx_net_response;

/* A request that has ended, one way or another: the caller's to free. */
typedef struct fx_net_done {
    uint32_t id;
    int32_t error;               /* an fx_net_error */
    const char *reason;          /* "" for an answer */
    fx_net_response response;    /* zero unless error is FX_NET_OK */
    void *storage;
} fx_net_done;

typedef struct fx_net_progress {
    uint32_t started;            /* on its way, rather than waiting its turn */
    uint32_t has_total;
    uint64_t received;           /* the body's bytes received so far */
    /* How long the body is, when the answer said; when it came compressed,
     * how long it is compressed. */
    uint64_t total;
} fx_net_progress;

typedef struct fx_net_client fx_net_client;

FX_NET_API uint32_t fx_net_abi_version(void);
/* max_running 4, plain HTTP refused, user agent "fluxion-net". */
FX_NET_API fx_net_options fx_net_options_default(void);
/* GET, no headers or body, 30 s, 64 MiB into memory, 5 redirects. */
FX_NET_API void fx_net_request_init(fx_net_request *request, const char *url);

/* NULL for the defaults. NULL when out of memory. */
FX_NET_API fx_net_client *fx_net_create(const fx_net_options *options);
/* Stops every request still on its way and drops every answer not collected. */
FX_NET_API void fx_net_destroy(fx_net_client *client);

/* Asks: the request is copied, so what it points at may go once this returns.
 * It starts at once if fewer than max_running are on their way, else when its
 * turn comes in fx_net_update. Its id; 0 when out of memory. */
FX_NET_API uint32_t fx_net_send(fx_net_client *client, const fx_net_request *request);
/* One waiting its turn never starts, one on its way stops where it is (its
 * done comes in a later update). Its done says FX_NET_CANCELLED; one already
 * done keeps its answer. */
FX_NET_API void fx_net_cancel(fx_net_client *client, uint32_t id);
/* How far a request not yet collected has come; 0 when there is none. */
FX_NET_API int fx_net_get_progress(const fx_net_client *client, uint32_t id, fx_net_progress *out);
/* How many requests are not yet collected: waiting, on their way, or done. */
FX_NET_API size_t fx_net_pending(const fx_net_client *client);
/* Ends what has run past its time, gives what has ended (as many as fit, in
 * the order they were sent, each the caller's to free) and starts what waits.
 * Once a frame. */
FX_NET_API size_t fx_net_update(fx_net_client *client, fx_net_done *into, size_t capacity);
FX_NET_API void fx_net_done_free(fx_net_done *done);

/* The value of the first header of the name, whatever its case; NULL. */
FX_NET_API const char *fx_net_header_find(const fx_net_response *response, const char *name);
/* "BadUrl", "Timeout"...; NULL for a number that is none. */
FX_NET_API const char *fx_net_error_name(int error);

#ifdef __cplusplus
}
#endif

#endif
