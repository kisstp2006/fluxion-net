/* SPDX-License-Identifier: BSD-2-Clause */
/* Files where there is a C library: POSIX systems, and WASI in a browser. */
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

typedef FILE *file_t;

static _Thread_local int file_last_error;

static const char *file_error(void) {
    switch (file_last_error) {
    case EACCES:
    case EPERM: return "AccessDenied";
    case ENOENT: return "FileNotFound";
    case ENOSPC: return "NoSpaceLeft";
    default: return "Unexpected";
    }
}

static int file_make_parents(const char *path) {
    size_t n = strlen(path);
    char *p = malloc(n + 1);
    if (!p) return file_last_error = ENOMEM, 0;
    memcpy(p, path, n + 1);
    int ok = 1;
    for (size_t i = 1; i < n && ok; i++) {
        if (p[i] != '/') continue;
        p[i] = 0;
        if (mkdir(p, 0777) != 0 && errno != EEXIST) ok = 0, file_last_error = errno;
        p[i] = '/';
    }
    free(p);
    return ok;
}

static file_t file_create(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) file_last_error = errno;
    return f;
}

static int file_write(file_t f, const void *src, size_t len) { return fwrite(src, 1, len, f) == len || (file_last_error = errno, 0); }
static int file_close(file_t f) { return fclose(f) == 0; }
static int file_rename(const char *from, const char *to) { return rename(from, to) == 0 || (file_last_error = errno, 0); }
static void file_delete(const char *path) { unlink(path); }
