#ifndef SUNSTONE_SSH_FILE_REQUEST_H
#define SUNSTONE_SSH_FILE_REQUEST_H
#include "ssh.h"

enum ssh_file_op {
    SSH_FILE_OPEN, SSH_FILE_READ, SSH_FILE_WRITE, SSH_FILE_CLOSE, SSH_FILE_STAT,
    SSH_FILE_FSTAT, SSH_FILE_OPENDIR, SSH_FILE_READDIR, SSH_FILE_CLOSEDIR,
    SSH_FILE_REMOVE, SSH_FILE_MKDIR, SSH_FILE_RMDIR, SSH_FILE_RENAME, SSH_FILE_SYNC
};

/* An OPEN with path2 makes path a replacement for path2: closing the descriptor renames the file over path2. If the
 * close or the rename fails, or the descriptor is abandoned instead, or its open is canceled, the file is removed and
 * path2 stays as it was.
 * Paths are absolute, rooted at the served volume. UINT64_MAX uses the descriptor's current position.
 * READDIR returns 1 with a NUL-terminated name in data and metadata in st, or 0 at the end. */
struct ssh_file_request {
    enum ssh_file_op op;
    const char *path, *path2;
    int fd;
    unsigned flags;
    uint64_t offset;
    void *data;
    size_t bytes;
    struct ssh_fs_stat st;
};

/* submit copies its operands and returns 0 with a ticket, or a negative errno. poll returns 0 while pending,
 * or 1 with a result (including negative errno) and consumes the ticket. The caller supplies the result buffer
 * in out->data and its capacity in out->bytes. cancel consumes a ticket even when its operation is in flight.
 * An undelivered successful open closes on cancel. An explicit close proceeds even when canceled.
 * For a descriptor already delivered to the caller, abandon queues a close without allocating or waiting. */
struct ssh_file_ops {
    void *ctx;
    int (*submit)(void *ctx, const struct ssh_file_request *request, void **ticket);
    int (*poll)(void *ctx, void *ticket, struct ssh_file_request *out, long *result);
    void (*cancel)(void *ctx, void *ticket);
    void (*abandon)(void *ctx, int fd, bool directory);
};
#endif
