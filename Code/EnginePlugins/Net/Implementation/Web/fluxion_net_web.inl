/* SPDX-License-Identifier: BSD-2-Clause */
/* The client's half in a browser: starting a fetch, asking after it, and
 * copying its answer out. */
enum { WEB_RUNNING, WEB_ANSWERED, WEB_BAD_URL, WEB_CONNECT, WEB_CANCELLED, WEB_BROKEN };

static void stop(fx_net_client *c, job *j) {
    (void)c;
    atomic_store_explicit(&j->stopping, 1, memory_order_release);
    if (j->fetch) fx_net_web_cancel(j->fetch);
}

static void drop_answer(job *j) {
    if (!j->storage) return;
    free(((answer_block *)j->storage)->body);
    free(j->storage);
    j->storage = NULL;
    memset(&j->response, 0, sizeof j->response);
}

static void finished(job *j, int error) {
    if (job_stopping(j)) drop_answer(j), error = fail(j, FX_NET_CANCELLED, "cancelled");
    else if (error) drop_answer(j);
    j->error = error;
    atomic_store_explicit(&j->state, DONE, memory_order_release);
}

static void web_start(fx_net_client *c, job *j) {
    fx_net_request *r = &j->req;
    url_parts u;
    int error = parse_url(r->url, &u, c->options.allow_plain_http, j);
    if (error) return finished(j, error);
    int has_body = r->body_len > 0 || method_has_body(r->method);
    size_t size = 64 + (r->content_type ? strlen(r->content_type) : 24);
    for (size_t i = 0; i < r->header_count; i++) size += strlen(r->headers[i].name) + strlen(r->headers[i].value) + 3;
    char *lines = malloc(size), *p = lines;
    if (!lines) return finished(j, fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory"));
    for (size_t i = 0; i < r->header_count; i++) p += sprintf(p, "%s: %s\n", r->headers[i].name, r->headers[i].value);
    if (has_body) p += sprintf(p, "content-type: %s\n", r->content_type ? r->content_type : "application/octet-stream");
    j->fetch = fx_net_web_start(r->method, strlen(r->method), r->url, strlen(r->url), lines, (size_t)(p - lines), r->body, r->body_len, !has_body && r->redirects > 0);
    free(lines);
}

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
        web_start(c, j);
    }
}

/* Written as <path>.part and renamed, as a body streamed to a file is. */
static int web_save(job *j, const char *path, const uint8_t *bytes, size_t len) {
    if (!file_make_parents(path)) return fail(j, FX_NET_CANNOT_SAVE, file_error());
    size_t n = strlen(path);
    char *part = malloc(n + 6);
    if (!part) return fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
    memcpy(part, path, n), memcpy(part + n, ".part", 6);
    file_t f = file_create(part);
    int error = f ? FX_NET_OK : fail(j, FX_NET_CANNOT_SAVE, file_error());
    if (f) {
        int written = file_write(f, bytes, len);
        if (!file_close(f) || !written) error = fail(j, FX_NET_CANNOT_SAVE, "the file could not be written");
    }
    if (!error && !file_rename(part, path)) error = fail(j, FX_NET_CANNOT_SAVE, file_error());
    if (error && f) file_delete(part);
    free(part);
    return error;
}

static int web_answer(job *j) {
    fx_net_request *r = &j->req;
    uint32_t status = fx_net_web_status(j->fetch);
    int saving = r->save_to && status >= 200 && status < 300;
    size_t size = fx_net_web_body_length(j->fetch), head_len = fx_net_web_headers_length(j->fetch);
    if (!saving && size > r->max_body) return fail(j, FX_NET_TOO_LARGE, "the body is longer than the request allows");
    size_t lines = 0;
    char *head = malloc(head_len + 1);
    uint8_t *body = malloc(size ? size : 1);
    if (!head || !body) return free(head), free(body), fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
    if (!fx_net_web_copy(j->fetch, head, body)) return free(head), free(body), fail(j, FX_NET_BROKEN, "the answer could not be copied in");
    head[head_len] = 0;
    for (size_t i = 0; i < head_len; i++) lines += head[i] == '\n';
    answer_block *block = malloc(sizeof *block + (lines + 1) * sizeof(fx_net_header) + head_len + 1);
    if (!block) return free(head), free(body), fail(j, FX_NET_OUT_OF_MEMORY, "OutOfMemory");
    fx_net_header *headers = (fx_net_header *)(block + 1);
    char *text = (char *)(headers + lines + 1);
    memcpy(text, head, head_len + 1);
    free(head);
    uint32_t count = 0;
    for (char *line = text; *line;) {
        char *eol = strchr(line, '\n'), *next = eol ? eol + 1 : line + strlen(line);
        if (eol) *eol = 0;
        char *colon = strchr(line, ':');
        if (colon) {
            *colon = 0;
            char *v = colon + 1;
            while (*v == ' ') v++;
            headers[count].name = line, headers[count].value = v, count++;
        }
        line = next;
    }
    block->body = NULL;
    j->storage = block;
    j->response.status = status;
    j->response.headers = headers;
    j->response.header_count = count;
    j->response.size = size;
    atomic_store_explicit(&j->received, size, memory_order_release);
    if (saving) {
        int error = web_save(j, r->save_to, body, size);
        free(body);
        return error;
    }
    block->body = body;
    j->response.body = body;
    j->response.body_len = size;
    return FX_NET_OK;
}

static void web_poll(fx_net_client *c, job *j) {
    (void)c;
    switch (fx_net_web_state(j->fetch)) {
    case WEB_RUNNING: {
        double total = fx_net_web_total(j->fetch);
        atomic_store_explicit(&j->received, (uint64_t)fx_net_web_received(j->fetch), memory_order_release);
        if (total >= 0) atomic_store_explicit(&j->total, (uint64_t)total, memory_order_release);
        break;
    }
    case WEB_ANSWERED: finished(j, web_answer(j)); break;
    case WEB_BAD_URL: finished(j, fail(j, FX_NET_BAD_URL, "the browser did not take the URL")); break;
    case WEB_CONNECT: finished(j, fail(j, FX_NET_CONNECT, "the host could not be reached, or did not allow this page to ask it")); break;
    case WEB_CANCELLED: finished(j, fail(j, FX_NET_CANCELLED, "cancelled")); break;
    default: finished(j, fail(j, FX_NET_BROKEN, "the answer broke off")); break;
    }
}

void fx_net_destroy(fx_net_client *c) {
    if (!c) return;
    for (size_t i = 0; i < c->count; i++) job_free(c->jobs[i]);
    free(c->jobs);
    free(c);
}
