#include "sunstone_fs.h"
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

struct ss_fs_file {
    struct fwr_file file;
    struct fwr_cursor cursor;
    struct ss_fs_file *next_writer;
    size_t pool_slot;
    uint64_t position;
    uint8_t writable, readable, append;
    char path[];
};

int ss_errno(int s)
{
    switch (s) {
    case FWR_OK: return 0;
    case FWR_IS_DIR: return EISDIR;
    case FWR_NOT_FOUND: return ENOENT;
    case FWR_EXISTS: return EEXIST;
    case FWR_FULL: return ENOSPC;
    case FWR_INVALID: return EINVAL;
    case FWR_BUSY: return EBUSY;
    case FWR_REFUSED: return EACCES;
    case FWR_NOT_EMPTY: return ENOTEMPTY;
    case FWR_NOMEM: return ENOMEM;
    case FWR_TOO_LARGE: return EFBIG;
    case FWR_NAME_TOO_LONG: return ENAMETOOLONG;
    case FWR_UNSUPPORTED: return ENOTSUP;
    default: return EIO;
    }
}
#define FAIL(s) (-ss_errno(s))

int ss_fs_init_files(struct ss_fs *fs, struct fwr_volume *v, uint8_t *pool, size_t buffer_bytes, unsigned pool_buffers)
{
    if (!fs || !v || (pool == NULL) != (pool_buffers == 0) || buffer_bytes < FWR_SECTOR ||
        buffer_bytes % FWR_SECTOR || pool_buffers > SIZE_MAX / buffer_bytes) return -EINVAL;
    *fs = (struct ss_fs){.volume = v, .pool = pool, .pool_buffers = pool_buffers, .buffer_bytes = buffer_bytes};
    return 0;
}

#define FD_BASE 3
static struct ss_fs_file *get(struct ss_fs *fs, int fd)
{
    return fs && fd >= FD_BASE && (size_t)(fd - FD_BASE) < fs->file_slots ? fs->files[fd - FD_BASE] : NULL;
}

static int open_slot(struct ss_fs *fs)
{
    size_t i = 0;
    while (i < fs->file_slots && fs->files[i]) ++i;
    if (i == fs->file_slots) {
        const size_t fd_count = (size_t)INT_MAX - FD_BASE + 1;
        const size_t memory_count = SIZE_MAX / sizeof *fs->files;
        const size_t limit = fd_count < memory_count ? fd_count : memory_count;
        if (i == limit) return limit == fd_count ? -EMFILE : -ENOMEM;
        size_t slots = i ? (i > limit / 2 ? limit : i * 2) : 1;
        struct ss_fs_file **files = realloc(fs->files, slots * sizeof *files);
        if (!files) return -ENOMEM;
        memset(files + i, 0, (slots - i) * sizeof *files);
        fs->files = files;
        fs->file_slots = slots;
    }
    return (int)i + FD_BASE;
}

static void free_idle_slots(struct ss_fs *fs)
{
    if (fs->open_files) return;
    free(fs->files);
    fs->files = NULL;
    fs->file_slots = 0;
}

int ss_open(struct ss_fs *fs, const char *path, int flags)
{
    if (!fs || !path) return -EINVAL;
    int access = flags & 3;
    if (access == 3) return -EINVAL;
    int writable = access != SS_O_RDONLY;
    struct fwr_cursor cursor = {0};
    unsigned mode = 0;
    int r;
    if (!writable) {
        r = fwr_cursor_refresh(fs->volume, &cursor, path);
        if (r) return FAIL(r);
    } else {
        int is_dir = 0;
        r = fwr_exists(fs->volume, path, NULL, &is_dir);
        if (r != FWR_OK && r != FWR_NOT_FOUND) return FAIL(r);
        int exists = r == FWR_OK;
        if (is_dir) return -EISDIR;
        if (exists && (flags & SS_O_CREAT) && (flags & SS_O_EXCL)) return -EEXIST;
        if (flags & SS_O_TRUNC) {
            if (!(flags & SS_O_CREAT) && !exists) return -ENOENT;
            mode = FWR_O_REPLACE;
        } else if (exists) {
            mode = FWR_O_APPEND;
        } else {
            if (!(flags & SS_O_CREAT)) return -ENOENT;
            mode = FWR_O_CREATE | ((flags & SS_O_APPEND) ? FWR_O_APPEND : 0);
        }
    }

    size_t len = strlen(path);
    if (len >= SIZE_MAX - sizeof(struct ss_fs_file)) return -ENOMEM;
    struct ss_fs_file *f = calloc(1, sizeof *f + len + 1);
    if (!f) return -ENOMEM;
    f->cursor = cursor;
    f->writable = writable;
    f->readable = access != SS_O_WRONLY;
    memcpy(f->path, path, len + 1);
    int fd = open_slot(fs);
    if (fd < 0) { free(f); return fd; }

    if (writable) {
        /* The writer list holds pool-backed files in slot order, then heap-backed files. */
        struct ss_fs_file **writer = &fs->writers;
        size_t slot = 0;
        while (*writer && (*writer)->pool_slot == slot) {
            writer = &(*writer)->next_writer;
            ++slot;
        }
        f->pool_slot = slot < fs->pool_buffers ? slot : SIZE_MAX;
        /* A heap buffer starts small and grows with what is written (grow); a pool buffer is the size the pool was given. */
        const size_t bytes = f->pool_slot != SIZE_MAX || fs->buffer_bytes < SS_FS_FIRST_BUFFER ? fs->buffer_bytes : SS_FS_FIRST_BUFFER;
        uint8_t *buffer = f->pool_slot == SIZE_MAX ? malloc(bytes) : fs->pool + slot * fs->buffer_bytes;
        r = buffer ? FAIL(fwr_open(fs->volume, &f->file, path, mode, fs->prealloc_default, buffer, bytes)) : -ENOMEM;
        if (r) {
            if (f->pool_slot == SIZE_MAX) free(buffer);
            free(f);
            free_idle_slots(fs);
            return r;
        }
        f->append = !!(flags & SS_O_APPEND);
        if (f->append) f->position = f->file.size;
        f->next_writer = *writer;
        *writer = f;
        fs->writer_bytes += f->file.capacity;
    }
    fs->files[fd - FD_BASE] = f;
    ++fs->open_files;
    return fd;
}

/* A heap-backed writer's buffer is the size of what the file has buffered: before n more bytes are accepted it doubles until
 * the buffered bytes would stay below half of it, the point (fwr_service) at which a flush starts, so that a file the buffer
 * holds whole is written once, at its close or sync, and a file that outgrows an allocation unit has the full buffer by then.
 * A pool buffer and a buffer at the largest size stay as they are. A buffer that cannot grow, for want of memory or because
 * the card is reading the old one, stays: the buffer then flushes in smaller pieces and the file is still correct. */
static void grow(struct ss_fs *fs, struct ss_fs_file *f, size_t n)
{
    if (f->pool_slot != SIZE_MAX || f->file.capacity >= fs->buffer_bytes) return;
    const uint64_t buffered = f->file.size - (f->file.written_to & ~(uint64_t)(FWR_SECTOR - 1));
    const uint64_t want = 2 * (buffered + n) + 1;
    size_t capacity = f->file.capacity;
    while (capacity < want && capacity < fs->buffer_bytes)
        capacity = capacity > fs->buffer_bytes / 2 ? fs->buffer_bytes : capacity * 2;
    if (capacity == f->file.capacity) return;
    uint8_t *buffer = malloc(capacity), *old = f->file.buffer;
    if (!buffer) return;
    const size_t old_bytes = f->file.capacity;
    if (fwr_rebuffer(&f->file, buffer, capacity)) { free(buffer); return; }
    volatile uint8_t *wipe = old;               /* the old buffer may have held a secret (ss_close_secret) */
    for (size_t i = 0; i < old_bytes; ++i) wipe[i] = 0;
    free(old);
    fs->writer_bytes += capacity - old_bytes;
}

ssize_t ss_write_nowait(struct ss_fs *fs, int fd, const void *data, size_t n)
{
    struct ss_fs_file *f = get(fs, fd);
    if (!f || !f->writable) return -EBADF;
    if (f->file.failed) return -EIO;
    if (!data && n) return -EINVAL;
    if (f->position != f->file.size) return -ENOTSUP;
    if (n && f->file.size == UINT32_MAX) return -EFBIG;
    if (n > UINT32_MAX - f->file.size) n = (size_t)(UINT32_MAX - f->file.size);
    grow(fs, f, n);
    size_t k = fwr_write(&f->file, data, n);
    f->position = f->file.size;
    return (ssize_t)k;
}

ssize_t ss_write(struct ss_fs *fs, int fd, const void *data, size_t n)
{
    struct ss_fs_file *f = get(fs, fd);
    if (!f || !f->writable) return -EBADF;
    if (f->file.failed) return -EIO;
    if (!data && n) return -EINVAL;
    if (n && f->position == UINT32_MAX) return -EFBIG;
    if (n > UINT32_MAX - f->position) n = (size_t)(UINT32_MAX - f->position);
    const uint8_t *p = data;
    size_t done = 0;
    if (n && f->position < f->file.size) {
        done = (size_t)(f->file.size - f->position);
        if (done > n) done = n;
        int r = fwr_overwrite(&f->file, f->position, data, done);
        if (r) return FAIL(r);
        f->position += done;
    }
    if (done == n) return (ssize_t)done;
    grow(fs, f, n - done);
    while (done < n) {
        size_t k = fwr_write(&f->file, p + done, n - done);
        done += k;
        if (f->file.failed) return -EIO;
        /* On a card with write-behind this starts the write of a full unit and returns at once; the caller blocks only when the
         * buffer is full and the card is still writing the unit before it, which means the card is the slower side. */
        int64_t r = fwr_service(&f->file, 0);
        if (r < 0) return FAIL((int)r);
        if (!k) {
            int w = fwr_wait(&f->file);
            if (w) return FAIL(w);
            r = fwr_service(&f->file, 0);
            if (r < 0) return FAIL((int)r);
            if (r == 0 && f->file.size - (f->file.written_to & ~(uint64_t)(FWR_SECTOR - 1)) >= f->file.capacity) {
                r = fwr_service(&f->file, 1);                  /* nothing flushable at an aligned end: write what is buffered */
                if (r < 0) return FAIL((int)r);
            }
        }
    }
    f->position = f->file.size;
    return (ssize_t)done;
}

int64_t ss_fs_service(struct ss_fs *fs)
{
    int64_t total = 0;
    for (struct ss_fs_file *f = fs->writers; f; f = f->next_writer) {
        int64_t r = fwr_service(&f->file, 0);
        if (r < 0) return FAIL((int)r);
        total += r;
    }
    return total;
}

ssize_t ss_read(struct ss_fs *fs, int fd, void *out, size_t n)
{
    struct ss_fs_file *f = get(fs, fd);
    if (!f || !f->readable) return -EBADF;
    size_t got = 0;
    int r;
    if (f->writable) {
        if (f->file.failed) return -EIO;
        if (!n || f->position == f->file.size) return 0;
        got = (size_t)(f->file.size - f->position);
        if (got > n) got = n;
        r = fwr_read_open(&f->file, f->position, out, got);
    } else r = fwr_read_cursor(fs->volume, &f->cursor, f->path, f->position, out, n, &got);
    if (r) return FAIL(r);
    f->position += got;
    return (ssize_t)got;
}

int ss_fsync(struct ss_fs *fs, int fd)
{
    struct ss_fs_file *f = get(fs, fd);
    if (!f) return -EBADF;
    if (!f->writable) return 0;
    int r = fwr_sync(&f->file);
    return r ? FAIL(r) : 0;
}

static int close_file(struct ss_fs *fs, int fd, bool secret)
{
    struct ss_fs_file *f = get(fs, fd);
    if (!f) return -EBADF;
    int r = 0;
    if (f->writable) {
        r = fwr_close(&f->file);
        if (secret) {
            volatile uint8_t *b = f->file.buffer;
            for (size_t i = 0; i < f->file.capacity; ++i) b[i] = 0;
        }
        struct ss_fs_file **writer = &fs->writers;
        while (*writer != f) writer = &(*writer)->next_writer;
        *writer = f->next_writer;
        fs->writer_bytes -= f->file.capacity;
        if (f->pool_slot == SIZE_MAX) free(f->file.buffer);
    }
    fs->files[fd - FD_BASE] = NULL;
    free(f);
    --fs->open_files;
    free_idle_slots(fs);
    return r ? FAIL(r) : 0;
}
int ss_close(struct ss_fs *fs, int fd) { return close_file(fs, fd, false); }
int ss_close_secret(struct ss_fs *fs, int fd) { return close_file(fs, fd, true); }

int64_t ss_lseek(struct ss_fs *fs, int fd, int64_t offset, int whence)
{
    struct ss_fs_file *f = get(fs, fd);
    if (!f) return -EBADF;
    int64_t base;
    switch (whence) {
    case SS_SEEK_SET: base = 0; break;
    case SS_SEEK_CUR: base = (int64_t)f->position; break;
    case SS_SEEK_END: {
        struct ss_stat st;
        int r = ss_fstat(fs, fd, &st);
        if (r) return r;
        base = (int64_t)st.size;
        break;
    }
    default: return -EINVAL;
    }
    if (offset > INT64_MAX - base) return -EOVERFLOW;
    if (offset < -base) return -EINVAL;
    int64_t target = base + offset;
    if (f->writable && ((uint64_t)target > f->file.size || (f->append && (uint64_t)target != f->file.size))) return -ESPIPE;
    f->position = (uint64_t)target;
    return target;
}

int ss_ftruncate(struct ss_fs *fs, int fd, uint64_t size)
{
    struct ss_fs_file *f = get(fs, fd);
    if (!f || !f->writable) return -EBADF;
    if (size > UINT32_MAX) return -EFBIG;
    int r = fwr_truncate(&f->file, size);
    f->position = f->file.size;
    return r ? FAIL(r) : 0;
}

int ss_fallocate_keep(struct ss_fs *fs, int fd, uint64_t length)
{
    struct ss_fs_file *f = get(fs, fd);
    if (!f || !f->writable) return -EBADF;
    if (length > UINT32_MAX) return -EFBIG;
    int r = fwr_preallocate(&f->file, length);
    return r ? FAIL(r) : 0;
}

int ss_posix_fallocate(struct ss_fs *fs, int fd, uint64_t offset, uint64_t length)
{
    struct ss_fs_file *f = get(fs, fd);
    if (!f || !f->writable) return -EBADF;
    if (!length) return -EINVAL;
    if (offset > UINT32_MAX || length > UINT32_MAX - offset) return -EFBIG;
    uint64_t end = offset + length;
    int r = fwr_preallocate(&f->file, end);
    if (r) return FAIL(r);
    return end > f->file.size ? ss_ftruncate(fs, fd, end) : 0;
}

int ss_rename(struct ss_fs *fs, const char *from, const char *to)
{
    int r = fwr_rename(fs->volume, from, to);
    return r == FWR_UNSUPPORTED ? -EXDEV : r ? FAIL(r) : 0;
}
int ss_unlink(struct ss_fs *fs, const char *path) { int r = fwr_unlink(fs->volume, path); return r ? FAIL(r) : 0; }
int ss_opendir(struct ss_fs *fs, const char *path, struct ss_dir *d)
{
    if (!fs || !path || !d) return -EINVAL;
    int r = fwr_opendir(fs->volume, &d->position, path);
    return r == FWR_INVALID && *path ? -ENOTDIR : r ? FAIL(r) : 0;
}
int ss_readdir(struct ss_fs *fs, struct ss_dir *d, char *name, size_t cap, struct ss_stat *st)
{
    if (!fs || !d || !name || !cap) return -EINVAL;
    char entry[FWR_NAME_MAX + 1];
    uint64_t size = 0;
    int is_dir = 0, r = fwr_readdir(fs->volume, &d->position, entry, &size, &is_dir);
    if (r <= 0) return r ? FAIL(r) : 0;
    const size_t n = strlen(entry);
    if (n >= cap) return -ENAMETOOLONG;
    memcpy(name, entry, n + 1);
    if (st) *st = (struct ss_stat){.size = is_dir ? 0 : size, .is_directory = is_dir};
    return 1;
}
int ss_rmdir(struct ss_fs *fs, const char *path)
{
    uint64_t size = 0;
    int is_dir = 0, r = fwr_exists(fs->volume, path, &size, &is_dir);
    if (r) return FAIL(r);
    if (!is_dir) return -ENOTDIR;
    return (r = fwr_unlink(fs->volume, path)) ? FAIL(r) : 0;
}
int ss_mkdir(struct ss_fs *fs, const char *path) { int r = fwr_mkdir(fs->volume, path); return r ? FAIL(r) : 0; }

int ss_stat(struct ss_fs *fs, const char *path, struct ss_stat *st)
{
    uint64_t size; int dir;
    int r = fwr_exists(fs->volume, path, &size, &dir);
    if (r) return FAIL(r);
    st->size = size; st->is_directory = dir;
    return 0;
}
int ss_fstat(struct ss_fs *fs, int fd, struct ss_stat *st)
{
    struct ss_fs_file *f = get(fs, fd);
    if (!f) return -EBADF;
    if (f->writable) { st->size = f->file.size; st->is_directory = 0; return 0; }
    int r = fwr_cursor_refresh(fs->volume, &f->cursor, f->path);
    if (r) return FAIL(r);
    *st = (struct ss_stat){.size = f->cursor.size};
    return 0;
}
const struct fwr_wear *ss_wear(const struct ss_fs *fs) { return fwr_wear(fs->volume); }
