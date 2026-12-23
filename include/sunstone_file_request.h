#ifndef SUNSTONE_FILE_REQUEST_H
#define SUNSTONE_FILE_REQUEST_H
#include "sunstone_storage.h"
#include <stdbool.h>

/* Blocking file operations use SS_FILE_* open flags. Paths are absolute and normalized, with no dot components
 * or repeated or trailing slash except for the root itself. Failures return a negated errno. A writable file
 * accepts bytes only at its end and returns -ENOTSUP at any other offset. */
struct os_file_stat {
    uint64_t size;
    uint64_t mtime;             /* Seconds since 1970, when has_mtime. */
    bool directory, has_mtime;
};
struct os_file_system {
    int (*open)(void *ctx, const char *path, unsigned flags);          /* A descriptor. */
    long (*read)(void *ctx, int fd, uint64_t offset, void *data, size_t n);   /* Bytes read; 0 at the end. */
    long (*write)(void *ctx, int fd, uint64_t offset, const void *data, size_t n);
    int (*close)(void *ctx, int fd);
    int (*stat)(void *ctx, const char *path, struct os_file_stat *st);
    int (*fstat)(void *ctx, int fd, struct os_file_stat *st);
    int (*opendir)(void *ctx, const char *path);                        /* A directory descriptor. */
    /* The next entry other than "." and "..": 1 with its name (at most cap - 1 bytes and a NUL) and status, 0 at
     * the end. */
    int (*readdir)(void *ctx, int dir, char *name, size_t cap, struct os_file_stat *st);
    int (*closedir)(void *ctx, int dir);
    int (*remove)(void *ctx, const char *path);
    int (*mkdir)(void *ctx, const char *path);
    int (*rmdir)(void *ctx, const char *path);
    int (*rename)(void *ctx, const char *from, const char *to);        /* May replace to. */
    void *ctx;
};

enum os_file_op {
    OS_FILE_OPEN, OS_FILE_READ, OS_FILE_WRITE, OS_FILE_CLOSE, OS_FILE_STAT,
    OS_FILE_FSTAT, OS_FILE_OPENDIR, OS_FILE_READDIR, OS_FILE_CLOSEDIR,
    OS_FILE_REMOVE, OS_FILE_MKDIR, OS_FILE_RMDIR, OS_FILE_RENAME, OS_FILE_SPACE, OS_FILE_SYNC
};

/* An OPEN with path2 makes path a replacement for path2: closing the descriptor renames the file over path2. If the
 * close or the rename fails, or the descriptor is abandoned instead, or its open is canceled, the file is removed and
 * path2 stays as it was.
 * Paths are absolute, rooted at the served volume. UINT64_MAX uses the descriptor's current position.
 * READDIR returns 1 with a NUL-terminated name in data and metadata in st, or 0 at the end. */
struct os_file_request {
    enum os_file_op op;
    const char *path, *path2;
    int fd;
    unsigned flags;
    uint64_t offset;
    void *data;
    size_t bytes;
    union {
        struct os_file_stat st;
        struct ss_volume_space space;  /* OS_FILE_SPACE takes no operands. */
    };
};

/* submit copies its operands and returns 0 with a ticket, or a negative errno. poll returns 0 while pending,
 * or 1 with a result (including negative errno) and consumes the ticket. The caller supplies the result buffer
 * in out->data and its capacity in out->bytes. cancel consumes a ticket even when its operation is in flight.
 * An undelivered successful open closes on cancel. An explicit close proceeds even when canceled.
 * For a descriptor already delivered to the caller, abandon queues a close without allocating or waiting. */
struct os_file_ops {
    void *ctx;
    int (*submit)(void *ctx, const struct os_file_request *request, void **ticket);
    int (*poll)(void *ctx, void *ticket, struct os_file_request *out, long *result);
    void (*cancel)(void *ctx, void *ticket);
    void (*abandon)(void *ctx, int fd, bool directory);
};
#endif
