/* SPDX-License-Identifier: BSD-2-Clause */
/* In a browser (wasm32-wasi): a request is the page's own fetch, which
 * fluxion-net.js runs. No threads, no sockets: fx_net_update asks the page how
 * each is doing. */
#include <time.h>

#define FX_NET_IMPORT(name) __attribute__((import_module("fluxion_net"), import_name(name)))

/* Its headers are "name: value" lines; follow follows redirects, else one is a
 * failure. */
FX_NET_IMPORT("start") uint32_t fx_net_web_start(const char *method, size_t method_len, const char *url, size_t url_len, const char *headers, size_t headers_len, const void *body, size_t body_len, int follow);
FX_NET_IMPORT("state") uint32_t fx_net_web_state(uint32_t fetch);
FX_NET_IMPORT("received") double fx_net_web_received(uint32_t fetch);
/* -1 while the answer has not said. */
FX_NET_IMPORT("total") double fx_net_web_total(uint32_t fetch);
FX_NET_IMPORT("status") uint32_t fx_net_web_status(uint32_t fetch);
FX_NET_IMPORT("headersLength") size_t fx_net_web_headers_length(uint32_t fetch);
FX_NET_IMPORT("bodyLength") size_t fx_net_web_body_length(uint32_t fetch);
/* Its headers, as "name: value" lines, and its body. 0 when the page could not
 * put them there, which breaks the request. */
FX_NET_IMPORT("copy") int fx_net_web_copy(uint32_t fetch, void *headers, void *body);
FX_NET_IMPORT("cancel") void fx_net_web_cancel(uint32_t fetch);
/* Forgets it, stopping it if it is still on its way. */
FX_NET_IMPORT("release") void fx_net_web_release(uint32_t fetch);

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static void web_release(uint32_t fetch) { fx_net_web_release(fetch); }
static void web_poll(fx_net_client *c, job *j);

#include "../Posix/fluxion_net_posix_files.inl"
