/* SPDX-License-Identifier: GPL-2.0-only */
/* An input file under /input/ on the volume (include/sunstone_storage.h), whole, in memory taken from the ledger for its
 * length (ss_memory_acquire, CPU-only: the NPU service copies a graph into memory of its own before it admits it). The
 * application declares its descriptors (ss_storage_files) before the first call. Reads go 8 MiB at a time, with the
 * supervision record stored between them. 0, or the negated errno (or ss_memory_status) of the step that failed. */
#ifndef CPU_NPU_INPUT_H
#define CPU_NPU_INPUT_H
#include "sunstone_app.h"

#define INPUT_READ_BYTES (8u << 20)

static inline int input_load(const char *path, struct ss_span *span)
{
    uint64_t size = 0;
    int directory = 0;
    int rc = ss_file_stat(path, &size, &directory);
    if (rc) return rc;
    if (directory || !size || size > SIZE_MAX) return -22;
    void *base = 0;
    if ((rc = ss_memory_acquire(size, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY, &base)) != SS_MEMORY_OK) return rc;
    const int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) return fd;
    for (uint64_t at = 0; at < size;) {
        const size_t want = size - at < INPUT_READ_BYTES ? (size_t)(size - at) : INPUT_READ_BYTES;
        const long got = ss_file_read(fd, at, (uint8_t *)base + at, want);
        if (got <= 0) { (void)ss_file_close(fd); return got ? (int)got : -5; }
        at += (uint64_t)got;
        ss_progress();
    }
    (void)ss_file_close(fd);
    *span = (struct ss_span){base, (size_t)size};
    return 0;
}
#endif
