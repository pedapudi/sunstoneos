#ifndef SUNSTONE_FAT32_RW_H
#define SUNSTONE_FAT32_RW_H
/* General FAT32 write service for a microSD card (docs/sd-card.md).
 *
 * Applications write through a RAM buffer. The service flushes data in writes that end on
 * allocation-unit boundaries, reserves clusters in memory (the FAT does not change until a
 * sync), and updates the FAT, the directory entry and the volume flags only at sync points,
 * in an order that leaves a recoverable volume after a power cut. In-place edits can survive
 * a cut in part. Sectors are 512 bytes. The format follows the Microsoft FAT32
 * File System Specification (2000-12-06). One task owns a volume; calls do not nest. */
#include <stddef.h>
#include <stdint.h>

enum fwr_status {
    FWR_OK = 0,
    FWR_IO = -1,
    FWR_BAD_VOLUME = -2,       /* boot sector, FAT or FSInfo disagree with themselves */
    FWR_UNSUPPORTED = -3,
    FWR_NOT_FOUND = -4,
    FWR_EXISTS = -5,
    FWR_FULL = -6,             /* no free cluster or directory space */
    FWR_INVALID = -7,          /* argument error or an unusable name */
    FWR_REFUSED = -8,          /* a sector outside the FAT, FSInfo, directory and data areas */
    FWR_BUSY = -9,             /* the file or volume has open files */
    FWR_NEEDS_RECOVERY = -10,  /* dirty volume and no recovery scratch supplied */
    FWR_CORRUPT = -11,         /* recovery found a structure it cannot repair */
    FWR_NOT_EMPTY = -12,
    FWR_FAILED = -13,          /* an earlier error latched on the file */
    FWR_NOMEM = -14,           /* unable to allocate reservation metadata */
    FWR_TOO_LARGE = -15,       /* exceeds the directory entry's file-size field */
    FWR_NAME_TOO_LONG = -16,
    FWR_IS_DIR = -17
};

#define FWR_SECTOR 512u
/* Microsoft FAT Specification, page 33. Supported names are ASCII. */
#define FWR_NAME_MAX 255u
#define FWR_FAT_WINDOW_SECTORS 128u
#define FWR_HIST 16u

/* Optional owner certification. Events and classified writes use the same
 * synchronous device queue. A token identifies one outer metadata operation. */
enum fwr_operation { FWR_OP_MOUNT=1, FWR_OP_CHECKPOINT, FWR_OP_SYNC,
    FWR_OP_TRUNCATE, FWR_OP_MKDIR, FWR_OP_UNLINK, FWR_OP_RENAME };
enum fwr_transaction_event { FWR_TX_BEGIN=1, FWR_TX_COMMIT, FWR_TX_ABORT };
enum fwr_write_phase { FWR_PHASE_DATA=0, FWR_PHASE_UNVERIFIED,
    FWR_PHASE_FAT1, FWR_PHASE_FAT2, FWR_PHASE_DIRECTORY, FWR_PHASE_FSINFO,
    FWR_PHASE_DIRTY1, FWR_PHASE_DIRTY2, FWR_PHASE_CLEAN1, FWR_PHASE_CLEAN2,
    FWR_PHASE_RAW, FWR_PHASE_FAILED, FWR_PHASE_PROTOCOL };

struct fwr_device {
    void *context;
    /* Both return 1 on success. A write of count sectors persists in ascending sector order. */
    int (*read)(void *, uint64_t sector, uint32_t count, uint8_t *buffer);
    /* NULL for a read-only device, with all write hooks omitted. */
    int (*write)(void *, uint64_t sector, uint32_t count, const uint8_t *buffer);
    /* Optional: called before each write piece so a pending read can run first. */
    void (*yield)(void *);
    uint64_t sectors;
    /* Allocation unit in sectors from the SD Status register (ACMD13), absolute to the card;
     * 0 when unknown, which selects FWR_DEFAULT_AU_SECTORS. */
    uint32_t au_sectors;
    /* Largest single write (one CMD25 with descriptor DMA). 0 selects 256 sectors. */
    uint32_t max_write_sectors;
    /* Supply both hooks or neither. BEGIN returns a nonzero token; COMMIT and
     * ABORT echo it. A failed event refuses the filesystem operation. */
    int (*transaction)(void *, unsigned event, unsigned operation, uint32_t *token);
    int (*write_classified)(void *, uint64_t sector, uint32_t count,
                            const uint8_t *buffer, unsigned phase, uint32_t token);
    /* Optional write-behind for file data. write_start hands the device one run of sectors to write from `buffer`, which the
     * caller leaves untouched until write_status returns nonzero, and returns 1 when the run is under way, 0 when the device
     * cannot take it now (the service then writes it synchronously). write_status returns 0 while the run is being written,
     * 1 when it is written, -1 when it failed; with wait nonzero it first blocks until the run has finished. One run is under
     * way at a time, and no other device call is made until it has finished. Supply both hooks or neither. */
    int (*write_start)(void *, uint64_t sector, uint32_t count, const uint8_t *buffer, uint32_t token);
    int (*write_status)(void *, int wait);
};
#define FWR_DEFAULT_AU_SECTORS 128u

/* Split a flush at the device's command capacity and card allocation-unit
 * edges. The command grid starts at each allocation unit, including when the
 * final command in a unit is shorter than the controller can carry. */
static inline uint32_t fwr_write_piece_sectors(uint64_t sector, uint32_t remaining,
                                               uint32_t command_sectors, uint32_t au_sectors)
{
    uint32_t unit = au_sectors ? au_sectors : FWR_DEFAULT_AU_SECTORS;
    uint32_t offset = (uint32_t)(sector % unit);
    uint32_t count = command_sectors - offset % command_sectors;
    if (count > unit - offset) count = unit - offset;
    return count < remaining ? count : remaining;
}

struct fwr_config {
    struct fwr_device device;
    uint64_t base, sectors;            /* the partition inside the device */
    /* Filesystem buffers reside in Normal memory. */
    uint8_t *cluster_buffer;           /* at least one cluster, 64-byte aligned */
    size_t cluster_buffer_bytes;
    uint8_t *fat_window;               /* 2 * FWR_FAT_WINDOW_SECTORS * 512 bytes: window and compare area */
    uint8_t *recovery_bitmap;          /* (clusters + 2 + 7) / 8 bytes; NULL disables recovery */
    size_t recovery_bitmap_bytes;
    uint32_t (*now)(void *);           /* FAT date << 16 | FAT time; NULL selects 1980-01-01 */
    void *now_context;
    uint64_t grow_bytes;               /* reservation step; 0 selects 16 MiB */
    /* Optional narrowing of the writable data area to the clusters at or after this absolute
     * sector (for the board's bounded plan); 0 = whole partition. */
    uint64_t write_floor;
};

struct fwr_wear {
    uint64_t bytes_written, data_bytes, metadata_bytes;
    uint64_t writes, flushes, syncs;
    uint64_t au_aligned_writes, unaligned_writes;
    uint64_t size_histogram[FWR_HIST];     /* bucket i: writes of 2^(i-1)+1 .. 2^i sectors; 0: one sector */
    uint64_t recoveries, recovered_clusters;
    uint64_t read_resolves, read_chain_steps;   /* fwr_read: path resolutions and FAT links followed to reach a read position */
};

struct fwr_file;
struct fwr_run { uint32_t start, length; };

struct fwr_volume {
    struct fwr_config cfg;
    uint64_t data_start, fat1, fat2, fsinfo, total_end;
    uint32_t spc, csize, reserved, fat_sectors, root, clusters, au, max_write;
    uint32_t free_clusters, next_hint;     /* 0xffffffff: unknown */
    uint8_t fsinfo_valid, dirty_set, fats;
    uint8_t align_ok;                      /* some cluster starts on an allocation unit boundary (data_start is a multiple of gcd(spc, au)) */
    uint32_t window_first;                 /* FAT sector index of the window start; ~0u: none */
    uint32_t window_valid_sectors;
    uint8_t in_recovery;
    uint8_t metadata_touched;              /* this transaction has tried to write the FAT or a directory */
    uint8_t incomplete;                    /* such a transaction failed: the volume stays marked dirty, so the next mount recovers it */
    unsigned transaction_depth, transaction_operation, transaction_failed;
    uint32_t transaction_token;
    unsigned flag_write;            /* 0 ordinary FAT, 1 dirty flag, 2 clean flag */
    uint8_t window_dirty[FWR_FAT_WINDOW_SECTORS / 8];
    uint64_t dir_cached;
    uint8_t dir_sector[FWR_SECTOR];
    struct fwr_file *files;
    struct fwr_file *flushing;             /* the file whose data the device is writing behind the caller (write_start) */
    struct fwr_wear wear;
    uint32_t volume_flag_fat1;             /* last FAT[1] value written */
    uint64_t dir_generation;               /* counts directory sector writes; a read cursor older than this re-resolves */
};

struct fwr_slot { uint64_t sector; uint8_t index; };
struct fwr_loc {
    struct fwr_slot sfn;
    uint8_t lfn_count;
    struct fwr_slot lfn[20];
    uint8_t entry[32];
    uint32_t directory;                    /* first cluster of the containing directory */
};

enum { FWR_O_CREATE = 1, FWR_O_APPEND = 2, FWR_O_REPLACE = 4 };

struct fwr_file {
    struct fwr_volume *volume;
    struct fwr_file *next;
    uint8_t mode, failed, has_entry, closed;
    uint32_t directory;                    /* parent directory first cluster */
    char name[FWR_NAME_MAX + 1];
    struct fwr_loc loc;
    uint32_t first_cluster, tail, chained;       /* chained clusters on disk */
    uint32_t cursor_index, cursor_cluster;       /* position in the chained prefix for reads and edits */
    uint64_t synced_size, size;                  /* size in the directory entry; bytes accepted */
    uint64_t written_to;                         /* logical bytes on the card */
    /* Byte at file offset o resides at buffer[o % capacity]. The sector containing written_to
     * through size is retained, including any run the device is using. Capacity is a sector multiple. */
    uint8_t *buffer;
    size_t capacity;
    struct fwr_run *runs;                        /* reserved, not yet chained, in file order */
    uint32_t run_count, run_capacity, pending_clusters;
    uint32_t lookup_run, lookup_base;            /* cached run and its index among pending clusters */
    uint8_t replace_pending;                     /* loc.entry still owns the chain to replace */
    /* A write-behind run (volume->flushing == this file) ends at file offset flight_to. */
    uint64_t flight_to, flight_sector;
    uint32_t flight_sectors;
};

/* Where a device's one FAT32 volume lies and the memory its mount needs (struct fwr_config): the partition's first sector and
 * length from the MBR (its one entry of type 0x0b or 0x0c), and from the volume's boot sector the cluster size, which
 * cluster_buffer must hold, and the recovery bitmap's bytes. sector is a FWR_SECTOR-byte buffer for the two reads. FWR_OK; FWR_IO;
 * FWR_NOT_FOUND when the MBR does not hold exactly one FAT32 partition; or the status fwr_mount would give for the boot sector. */
int fwr_probe(const struct fwr_device *, uint8_t sector[FWR_SECTOR], uint64_t *base, uint64_t *sectors, size_t *cluster_bytes,
              size_t *recovery_bitmap_bytes);
/* Mount. A volume whose FAT[1] dirty flag is set needs a writable device and recovery_bitmap. */
int fwr_mount(struct fwr_volume *, const struct fwr_config *);
/* Writes the FSInfo hint, then clears the dirty flag. FWR_BUSY while files are open. */
int fwr_unmount(struct fwr_volume *);
/* Writes FSInfo and, when no file has unsynced data, clears the dirty flag. */
int fwr_checkpoint(struct fwr_volume *);
/* Rename within one directory. An existing destination file is replaced: the destination
 * entry switches to the source chain in one sector write, then the source entry is removed. */
int fwr_rename(struct fwr_volume *, const char *from, const char *to);

int fwr_mkdir(struct fwr_volume *, const char *path);
int fwr_unlink(struct fwr_volume *, const char *path);
/* FWR_OK with the entry's size and type; "/" (or "") is the root directory, of size 0. */
int fwr_exists(struct fwr_volume *, const char *path, uint64_t *size, int *is_directory);

/* Open for writing. FWR_O_CREATE fails when the path exists; FWR_O_APPEND continues an
 * existing file (FWR_O_CREATE|FWR_O_APPEND creates when absent); FWR_O_REPLACE writes a new
 * body that replaces the path (created when absent): the first sync makes data and chain
 * durable, then switches the directory entry in one sector write. prealloc_bytes reserves clusters, contiguous where
 * the volume has a run. buffer and capacity (a multiple of 512, at least two allocation
 * units advised) belong to the file until close. The buffer resides in Normal memory. */
int fwr_open(struct fwr_volume *, struct fwr_file *, const char *path, unsigned mode,
             uint64_t prealloc_bytes, uint8_t *buffer, size_t capacity);
/* Moves the file's buffered bytes into another buffer of another capacity (a multiple of 512, holding at least the bytes not
 * yet written), which the file then owns; the caller releases the old one. FWR_BUSY while a write-behind run of the file reads
 * the old buffer: the file is unchanged and the caller may try again after fwr_wait. */
int fwr_rebuffer(struct fwr_file *, uint8_t *buffer, size_t capacity);
/* Buffers up to n bytes from Normal memory without touching the card and returns the number accepted. */
size_t fwr_write(struct fwr_file *, const void *data, size_t n);
/* Read or edit an existing range of the open writer, including buffered data.
 * Both can block for device I/O. An edit leaves file length and allocation
 * unchanged. A failure may leave earlier sectors updated. */
int fwr_overwrite(struct fwr_file *, uint64_t offset, const void *data, size_t n);
int fwr_read_open(struct fwr_file *, uint64_t offset, void *out, size_t n);
/* Writer-task call. With force it writes everything buffered and returns when the card has it. Otherwise it flushes aligned
 * data once at least one flush unit is buffered; on a device with write-behind (write_start) it only starts the run, never waits
 * for the card, and finishes an earlier run that the device has completed, so the caller goes on filling the buffer while the
 * card writes. Returns the bytes whose write finished in this call or a negative status. */
int64_t fwr_service(struct fwr_file *, int force);
/* Blocks until the volume's write-behind run, if any, has finished and the buffer space it held is free again. Returns 0 or a
 * negative status (the failed run's file is latched). A caller whose fwr_write took nothing calls this, then fwr_service. */
int fwr_wait(struct fwr_file *);
/* Makes everything written so far durable (data, FAT, directory entry). */
int fwr_sync(struct fwr_file *);
/* Syncs, commits a replace, releases unused reservations. The file object is closed even on error. */
int fwr_close(struct fwr_file *);
/* Sets the final size at or below the written size (ftruncate semantic) after syncing. */
int fwr_truncate(struct fwr_file *, uint64_t size);
/* posix_fallocate semantic: reserve clusters so the file can reach `size` bytes. */
int fwr_preallocate(struct fwr_file *, uint64_t size);

/* Sequential read of a whole file's bytes into Normal memory. */
int fwr_read(struct fwr_volume *, const char *path, uint64_t offset, void *out, size_t n, size_t *got);

/* A read position that makes sequential reads of one open file linear in its size. It caches the file's first cluster and
 * size (so the path is not resolved and the directory not scanned again) and the cluster that holds the last byte read (so
 * the chain is walked forward from there, from the start only for a read behind it). Zero-initialise it, use one cursor for
 * one path, and discard it (or zero it) when switching paths. Any directory write on the volume (a sync, create, unlink,
 * rename, truncate or replace of any file) makes the cursor re-resolve on its next read or refresh, so it never serves a stale size
 * or chain. */
struct fwr_cursor {
    uint64_t stamp;                        /* volume dir_generation + 1 when valid, 0 when not */
    uint64_t size;
    uint64_t index;                        /* cluster index within the file of `cluster` */
    uint32_t first, cluster;
};
/* Resolve the file if needed, leaving its current size in the cursor. A directory returns FWR_IS_DIR. */
int fwr_cursor_refresh(struct fwr_volume *, struct fwr_cursor *, const char *path);
int fwr_read_cursor(struct fwr_volume *, struct fwr_cursor *, const char *path, uint64_t offset, void *out, size_t n, size_t *got);

/* Directory listings: include/fat32_dir.h. */

const struct fwr_wear *fwr_wear(const struct fwr_volume *);
/* 1 when a write of count sectors at an absolute sector lies wholly inside the FAT copies, the
 * FSInfo sector or the writable data area; every service write passes this test first. */
int fwr_write_allowed(const struct fwr_volume *, uint64_t sector, uint32_t count);
#endif
