/* The storage service's file calls (include/sunstone_storage.h) for a host check, over a mounted SDK file service
 * (include/sunstone_fs.h) as the OS's volume adapter maps them (apps/os/volume.c): a writer refuses gaps,
 * a read is at an offset, and remove refuses a directory (-EISDIR). The queue to the
 * storage worker and the refusal of the private settings directories are not modelled. Set storage_file_volume before
 * the first call. */
#ifndef SUNSTONE_CHECKS_STORAGE_FILE_CALLS_H
#define SUNSTONE_CHECKS_STORAGE_FILE_CALLS_H
#include "sunstone_fs.h"
#include "sunstone_storage.h"
#include <errno.h>
#include <stdint.h>

static struct ss_fs *storage_file_volume;

int ss_file_open(const char *path, unsigned flags)
{
    int o = (flags & SS_FILE_WRITE) ? ((flags & SS_FILE_READ) ? SS_O_RDWR : SS_O_WRONLY) : SS_O_RDONLY;
    if (flags & SS_FILE_CREATE) o |= SS_O_CREAT;
    if (flags & SS_FILE_TRUNCATE) o |= SS_O_TRUNC;
    if (flags & SS_FILE_EXCLUSIVE) o |= SS_O_EXCL;
    if (flags & SS_FILE_APPEND) o |= SS_O_APPEND;
    return ss_open(storage_file_volume, path, o);
}

long ss_file_read(int fd, uint64_t offset, void *data, size_t bytes)
{
    if (offset > INT64_MAX) return -EINVAL;
    const int64_t at = ss_lseek(storage_file_volume, fd, (int64_t)offset, SS_SEEK_SET);
    return at < 0 ? (long)at : (long)ss_read(storage_file_volume, fd, data, bytes);
}

long ss_file_write(int fd, uint64_t offset, const void *data, size_t bytes)
{
    if (offset != UINT64_MAX) {
        if (offset > UINT32_MAX) return -ENOTSUP;
        int64_t at = ss_lseek(storage_file_volume, fd, (int64_t)offset, SS_SEEK_SET);
        if (at < 0) return at == -ESPIPE ? -ENOTSUP : (long)at;
    }
    return (long)ss_write(storage_file_volume, fd, data, bytes);
}

int ss_file_close(int fd) { return ss_close(storage_file_volume, fd); }

int ss_file_stat(const char *path, uint64_t *size, int *directory)
{
    struct ss_stat st;
    const int rc = ss_stat(storage_file_volume, path, &st);
    if (!rc) {
        if (size) *size = st.size;
        if (directory) *directory = st.is_directory != 0;
    }
    return rc;
}

int ss_file_mkdir(const char *path) { return ss_mkdir(storage_file_volume, path); }

int ss_file_remove(const char *path)
{
    struct ss_stat st;
    const int rc = ss_stat(storage_file_volume, path, &st);
    return rc ? rc : st.is_directory ? -EISDIR : ss_unlink(storage_file_volume, path);
}

int ss_file_rename(const char *from, const char *to) { return ss_rename(storage_file_volume, from, to); }
#endif
