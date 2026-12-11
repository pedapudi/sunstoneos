#ifndef SUNSTONE_FS_H
#define SUNSTONE_FS_H
/* POSIX-like file calls for applications (docs/sd-card.md). They sit on the FAT32
 * write service (fat32_rw.h): writes go to a RAM buffer, the buffer flushes in allocation-unit
 * writes, and fsync is the durability point. Every call returns a non-negative value or a negated
 * errno value. The newlib system calls in sunstone_fs_syscalls.c wrap these, so fopen, fwrite,
 * fflush and fclose work on the same files.
 *
 * Files are append-only: a file opened for writing continues at its end. Existing data is not
 * overwritten in place (O_TRUNC replaces the file; see rename and the replace rules below). */
#include <stddef.h>
#include <sys/types.h>
#include <stdint.h>
#include "fat32_rw.h"
#include "fat32_dir.h"

#define SS_FS_MAX_FILES 8u
#define SS_FS_PATH_MAX 256u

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

struct ss_fs_file {
    struct fwr_file file;
    struct fwr_cursor cursor;    /* the read position: sequential reads do not rescan the directory or the chain */
    char path[SS_FS_PATH_MAX];
    uint64_t position;
    uint8_t *buffer;
    uint8_t used, writable, readable;
};

struct ss_fs {
    struct fwr_volume *volume;
    struct ss_fs_file files[SS_FS_MAX_FILES];
    uint8_t *pool;               /* SS_FS_MAX_FILES buffers of buffer_bytes each */
    size_t buffer_bytes;
    unsigned file_limit;         /* descriptors that can be open at once: SS_FS_MAX_FILES, or fewer to need fewer buffers */
    uint64_t prealloc_default;   /* clusters reserved when a file is created, in bytes; 0: none */
};

struct ss_stat { uint64_t size; int is_directory; };

/* pool holds SS_FS_MAX_FILES buffers of buffer_bytes (a multiple of 512, two allocation units advised). */
int ss_fs_init(struct ss_fs *, struct fwr_volume *, uint8_t *pool, size_t buffer_bytes);
/* The same for a pool of `files` buffers (1 to SS_FS_MAX_FILES): at most that many descriptors are open at once, and a descriptor opened
 * only for reading takes one too. Size buffer_bytes so that the caller never fills it while the card writes the run before it: a
 * flush run is one allocation unit, the card takes 0.35 to 0.75 s for a 4 MiB unit (measured, docs/sd-card.md section 11), so
 * buffer_bytes >= unit + producer_rate * 0.75 s; 16 MiB holds an 8 MB/s producer through the slowest run measured. */
int ss_fs_init_files(struct ss_fs *, struct fwr_volume *, uint8_t *pool, size_t buffer_bytes, unsigned files);

int ss_open(struct ss_fs *, const char *path, int flags);
/* Blocking write for a task that may wait for the card: accepts all n bytes, flushing as the buffer fills. */
ssize_t ss_write(struct ss_fs *, int fd, const void *data, size_t n);
/* Real-time write: copies into the buffer and returns the number accepted (0 when full, which a
 * caller treats as would-block). It never touches the card. */
ssize_t ss_write_nowait(struct ss_fs *, int fd, const void *data, size_t n);
/* Writer task: flush every file whose buffer holds at least one allocation unit. Returns bytes flushed. */
int64_t ss_fs_service(struct ss_fs *);
/* Reads durable bytes at the descriptor position. On a writable descriptor, unsynced data is synced first. */
ssize_t ss_read(struct ss_fs *, int fd, void *out, size_t n);
int ss_fsync(struct ss_fs *, int fd);
int ss_close(struct ss_fs *, int fd);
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
