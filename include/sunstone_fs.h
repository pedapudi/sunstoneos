#ifndef SUNSTONE_FS_H
#define SUNSTONE_FS_H
/* POSIX-like file calls for applications (docs/sd-card.md). They sit on the FAT32
 * write service (fat32_rw.h): writes go to a RAM buffer, the buffer flushes in allocation-unit
 * writes, and fsync is the durability point. Every call returns a non-negative value or a negated
 * errno value.
 *
 * Files are append-only: a file opened for writing continues at its end. Existing data is not
 * overwritten in place (O_TRUNC replaces the file; see rename and the replace rules below). */
#include <stddef.h>
#include <sys/types.h>
#include <stdint.h>
#include "fat32_rw.h"
#include "fat32_dir.h"

/* The first size of a write buffer that comes from the heap; it grows with what the file buffers, up to buffer_bytes. */
#define SS_FS_FIRST_BUFFER 4096u

/* Number of buffers supplied to the legacy ss_fs_init entry point. */
#define SS_FS_MAX_FILES 8u

/* open flags (the values newlib uses on AArch64 bare metal) */
#define SS_O_RDONLY 0x0000
#define SS_O_WRONLY 0x0001
#define SS_O_RDWR   0x0002
#define SS_O_APPEND 0x0008
#define SS_O_CREAT  0x0200
#define SS_O_TRUNC  0x0400
#define SS_O_EXCL   0x0800
#define SS_SEEK_SET 0
#define SS_SEEK_CUR 1
#define SS_SEEK_END 2

struct ss_fs_file;

struct ss_fs {
    struct fwr_volume *volume;
    struct ss_fs_file **files;
    struct ss_fs_file *writers;
    size_t file_slots, open_files;
    uint8_t *pool;
    size_t pool_buffers;
    size_t buffer_bytes;
    size_t writer_bytes;         /* the capacity of every open writer's buffer, which a stop may have to flush */
    uint64_t prealloc_default;   /* clusters reserved when a file is created, in bytes; 0: none */
};

struct ss_stat { uint64_t size; int is_directory; };

/* Legacy initializer for a pool of SS_FS_MAX_FILES buffers. */
int ss_fs_init(struct ss_fs *, struct fwr_volume *, uint8_t *pool, size_t buffer_bytes);
/* Supply an optional pool of pool_buffers write buffers, each buffer_bytes long.
 * Write opens use the pool first, then allocate from the heap. A pool buffer is buffer_bytes
 * long; a heap buffer starts at SS_FS_FIRST_BUFFER and grows as the file buffers more, up to
 * buffer_bytes, so a file costs memory in proportion to what it holds. Read-only opens
 * allocate only their descriptor and path. Close all descriptors before
 * reinitializing the filesystem. The buffer size is a multiple of 512.
 * To sustain a producer while a flush is in flight, allow one allocation unit
 * plus the bytes produced during its slowest write. See docs/sd-card.md §11. */
int ss_fs_init_files(struct ss_fs *, struct fwr_volume *, uint8_t *pool, size_t buffer_bytes, unsigned pool_buffers);

/* The FAT directory format stores up to 255 UTF-16 units per long component.
 * The path is walked one component at a time and retained in the open record.
 * See Microsoft FAT Specification, p. 33.
 * https://academy.cba.mit.edu/classes/networking_communications/SD/FAT.pdf#page=33 */
int ss_open(struct ss_fs *, const char *path, int flags);
/* Blocking write that flushes as the buffer fills. Returns a short write if the
 * FAT file size field can represent only part of the request. */
ssize_t ss_write(struct ss_fs *, int fd, const void *data, size_t n);
/* Real-time write: copies into the buffer and returns the number accepted (0 when full, which a
 * caller treats as would-block). It never touches the card. */
ssize_t ss_write_nowait(struct ss_fs *, int fd, const void *data, size_t n);
/* Writer task: flush every file whose buffer holds at least one allocation unit. Returns bytes flushed. */
int64_t ss_fs_service(struct ss_fs *);
/* Reads at the descriptor's position. A writable descriptor's position is the end of its file, so it reads nothing: open the
 * file again to read it. */
ssize_t ss_read(struct ss_fs *, int fd, void *out, size_t n);
int ss_fsync(struct ss_fs *, int fd);
int ss_close(struct ss_fs *, int fd);
/* The same, then wipe the writer's buffer, which held a secret: the descriptor may have had any of the pool's buffers. */
int ss_close_secret(struct ss_fs *, int fd);
/* Only position queries and SEEK_END on read descriptors: a writable descriptor stays at its end. */
int64_t ss_lseek(struct ss_fs *, int fd, int64_t offset, int whence);
int ss_ftruncate(struct ss_fs *, int fd, uint64_t size);
/* posix_fallocate: space for [offset, offset + length) is reserved and the size extends to the end
 * with zero bytes. ss_fallocate_keep reserves clusters and leaves the size alone (Linux
 * FALLOC_FL_KEEP_SIZE); that is the wear-friendly form. */
int ss_posix_fallocate(struct ss_fs *, int fd, uint64_t offset, uint64_t length);
int ss_fallocate_keep(struct ss_fs *, int fd, uint64_t length);
/* Atomic replace within one directory (-EXDEV across directories). */
int ss_rename(struct ss_fs *, const char *from, const char *to);
int ss_unlink(struct ss_fs *, const char *path);
int ss_mkdir(struct ss_fs *, const char *path);
int ss_stat(struct ss_fs *, const char *path, struct ss_stat *);
/* A directory listing (opendir and readdir): the caller holds the position, so a listing takes no descriptor and needs
 * no close. ss_readdir gives the next entry other than "." and ".." with its name and status: 1, 0 at the end, or a negated
 * errno value (-ENAMETOOLONG when the name does not fit cap bytes with its NUL). */
struct ss_dir { struct fwr_dir position; };
int ss_opendir(struct ss_fs *, const char *path, struct ss_dir *);
int ss_readdir(struct ss_fs *, struct ss_dir *, char *name, size_t cap, struct ss_stat *);
/* Removes an empty directory (ss_unlink removes an empty directory as well as a file). */
int ss_rmdir(struct ss_fs *, const char *path);
int ss_fstat(struct ss_fs *, int fd, struct ss_stat *);
const struct fwr_wear *ss_wear(const struct ss_fs *);
int ss_errno(int fwr_status);
#endif
