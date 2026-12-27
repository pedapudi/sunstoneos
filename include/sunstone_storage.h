#ifndef SUNSTONE_STORAGE_H
#define SUNSTONE_STORAGE_H
/* The volume for an application (docs/sd-card.md). Callable from the application's tasks.
 *
 * The storage service is in every image. It mounts the volume when the OS starts, before the application's main task
 * runs: the FAT32 partition of the microSD card on a card boot, and the FAT32 image the runner placed in memory on a
 * bench boot. An application's inputs are the files under /input/ and its outputs the files it writes under /output/.
 * The card's volume is writable when its partition lies after the card's boot area. Only a boot update or
 * trial confirmation opens a separate write window (a733_storage_fence.h). The bench volume is writable.
 * Paths are absolute, rooted at the volume, without "." or ".." components. The board's private settings
 * (/sunstone/wifi, /sunstone/bt and the SSH identity, apps/os/volume.c) are refused. A negative return is
 * a negated errno value; -ENODEV means there is no mounted volume. Each call waits for the startup mount first. */
#include <stddef.h>
#include <stdint.h>
#include "a733_card_layout.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SS_FILE_READ 1u
#define SS_FILE_WRITE 2u
#define SS_FILE_CREATE 4u
#define SS_FILE_TRUNCATE 8u
#define SS_FILE_EXCLUSIVE 16u
#define SS_FILE_APPEND 32u
/* 2 when the volume is mounted writable, 1 when read-only (the card has no write fence), otherwise negative: the
 * startup step that failed in bits 15:8 of its negation and its status in bits 7:0 (apps/os/storage.c mount_card). */
int ss_storage_mounted(void);
/* FAT32 capacity in whole data clusters, including space used by directories. cluster_bytes is the file allocation
 * unit. available_bytes estimates space for new files after open writers' buffered data and reservations. The FSInfo free count can
 * be stale. A read-only mount has zero available bytes. An unknown estimate sets available_known and available_bytes
 * to zero. The call reserves nothing and returns 0 on success, -EINVAL for NULL or -ENODEV without a mount. */
struct ss_volume_space {
    uint64_t capacity_bytes, available_bytes;
    uint32_t cluster_bytes;
    int available_known;
};
int ss_storage_space(struct ss_volume_space *out);
/* Every open is served at once, with no declaration. A writer's flush buffer is the storage service's. It starts at 4 KiB
 * and grows with what the file has buffered, so a file costs memory in proportion to what it holds, and it is returned at the
 * file's close. The most it takes is this: the 4 MiB allocation unit the card is programming (docs/sd-card.md, "The write
 * order") and 12 MiB behind it, what a 16 MB/s producer sends during the card's slowest unit write, 0.75 s
 * (docs/sd-card.md section 11). An append smaller than a unit can stay buffered until sync or close. A reader needs
 * no buffer. */
#define SS_FILE_WRITE_BUFFER_BYTES (16u << 20)
/* A descriptor, or a negated errno value. SS_FILE_APPEND starts and stays at the end.
 * Other opens start at zero. SS_FILE_TRUNCATE replaces the file at the first sync or close. */
int ss_file_open(const char *path, unsigned flags);
/* Bytes read (0 at the end) or written, or a negated errno value. UINT64_MAX selects
 * the current position. Writes may overwrite and extend in one call. A hole or an
 * explicit offset before the end on SS_FILE_APPEND returns -ENOTSUP. In-place edits
 * may persist in part after an error or power loss. */
long ss_file_read(int fd, uint64_t offset, void *data, size_t bytes);
long ss_file_write(int fd, uint64_t offset, const void *data, size_t bytes);
/* Flushes a writer's data and metadata to the card before it returns. A close that leaves no file open for writing also
 * lets the storage service mark the volume clean once its queue drains, which adds 5 sector writes: FSInfo and the clean
 * flag in both FATs then, and the dirty flag in both FATs at the next write (apps/os/storage.c checkpoint_drained). */
int ss_file_close(int fd);
/* The same flush with the file left open: when it returns, everything written so far is durable. 0 or a negated errno
 * value. Syncing a growing file writes the sector holding its end, the directory sector holding its entry and, when the
 * file has grown into a new cluster, a sector of each FAT copy. A card typically programs a whole flash page of several
 * KiB for each such 512-byte write, so a sync after every small record rewrites the same few sectors over and over and
 * wears the card. Sync only where losing what was written since the last sync would matter, and leave the records in between to
 * the file's buffer, which reaches the card in whole allocation units; a close makes the rest durable. */
int ss_file_sync(int fd);
/* Both calls fill the requested outputs on success (0). Either output may be NULL.
 * ss_file_fstat takes a descriptor from ss_file_open. A writer's size includes buffered bytes. */
int ss_file_stat(const char *path, uint64_t *size, int *directory);
int ss_file_fstat(int fd, uint64_t *size, int *directory);
int ss_file_mkdir(const char *path);
/* Removes a file (-EISDIR for a directory). */
int ss_file_remove(const char *path);
/* Removes an empty directory (-ENOTEMPTY, -ENOTDIR). An open listing or an unpublished child keeps it busy (-EBUSY). */
int ss_file_rmdir(const char *path);
/* Replaces to when it exists. */
int ss_file_rename(const char *from, const char *to);
/* A directory listing. ss_dir_open gives a directory descriptor (a negated errno value: -ENOENT, -ENOTDIR). ss_dir_read
 * returns 1 with the next name, size and directory flag, or 0 at the end. The size and directory outputs may be NULL.
 * A 256-byte buffer fits every FAT name including the NUL. If the name does not fit,
 * ss_dir_read skips the entry and returns -ENAMETOOLONG. The listing omits "." and ".." and follows volume order.
 * Entries created or removed during a listing may or may not appear. ss_dir_close ends the listing.
 * Directory descriptors are separate from file descriptors. */
int ss_dir_open(const char *path);
int ss_dir_read(int dir, char *name, size_t cap, uint64_t *size, int *directory);
int ss_dir_close(int dir);

/* The microSD card as a block device, on a bench boot. There the volume above is the runner's image in DRAM and the OS
 * does not open the card, so an application may: to install files on the card's FAT32 partition with its own FAT32 code
 * (fat32_rw.h), to test that code on the card, or to install a boot slot or the monitor package. The writes go through the
 * card's write fence (include/a733_storage_fence.h): the FAT32 partition alone, and below it only the window that
 * ss_card_boot_begin opens. On a card boot the storage service has the card's partition mounted, and a second writer could
 * not keep that volume consistent: the open returns -EBUSY.
 *
 * ss_card_open opens the card and fills *device for fwr_mount or raw sector reads and writes. region, when not NULL, is a
 * flush buffer (64-byte aligned, at least 4 KiB, a multiple of 512, from ss_memory_acquire) that the controller then
 * writes from without a copy. 2 when the card matches the bench approval and its write fence is bound, 1 for a read-only
 * device with no write callbacks, -ENODEV when
 * the card did not open, -EBUSY on a card boot or a second open, -EINVAL. One open per run; the OS closes the card when
 * it stops, after the application has unmounted what it mounted. */
struct fwr_device;
int ss_card_open(void *region, size_t bytes, struct fwr_device *device);
/* On a bench boot without card write approval, open the physical card for
 * reads only. Include fat32_ro.h for the device. The call sets *limit to
 * the maximum sectors per read command and refuses before opening if the
 * limit is below minimum. A successful open reads sector zero, returns
 * the four CID words (most significant first) and fills the device with
 * the capacity in 512-byte sectors and a synchronous read callback.
 * Supply a writable buffer of count * 512 bytes for each in-range read.
 * The owner splits reads above the command limit. One client until OS
 * shutdown, mutually exclusive with ss_card_open. Returns 1 on success,
 * 0 on refusal or failure. */
struct fat32_device;
int ss_card_open_read_only(struct fat32_device *device, uint32_t cid[4], uint32_t minimum, uint32_t *limit);
/* Largest allocation unit in sectors after ss_card_open, or zero if unknown or unopened.
 * Use it with a733_card_header and a733_card_payload_valid to select a boot layout. */
uint32_t ss_card_boot_unit(void);
/* A boot update opens one target's header and the extent [first, first + sectors) in its payload area.
 * Unknown or unsupported geometry disables boot updates. ss_card_boot_write accepts whole sectors inside
 * the window. ss_card_boot_end closes it. Sector 0 and the first stage at sector 16 are never opened. The boot chain
 * stays recoverable only if the caller writes each header sector last (docs/designs/card-boot.md, "Writing and removing
 * the first stage"); apps/card-install does. Each returns 1 on success, 0 otherwise. */
#define SS_CARD_SLOT_A 0u
#define SS_CARD_SLOT_B 1u
#define SS_CARD_MONITOR 2u
int ss_card_boot_begin(unsigned target, uint64_t first, uint64_t sectors);
int ss_card_boot_write(uint64_t sector, uint32_t count, const void *data);
int ss_card_boot_end(void);
/* On a card boot, the main task can request one boot of a pending image in
 * the other slot. Give its newer generation and a unique nonzero attempt.
 * Returns 0 on refusal. Acceptance ends the application and starts shutdown.
 * The loader verifies both images. A request alone never changes the default. */
int ss_card_boot_trial(unsigned slot, uint64_t generation, uint64_t attempt);
/* After useful work, the trial's main task may confirm once. Returns 1
 * after verifying the new default header and closing the write window,
 * 0 on an ordinary boot, negative on refusal or error. A write or readback
 * failure leaves the next boot selection uncertain. */
int ss_card_boot_confirm(void);
/* The Wi-Fi network of a bench run with --wifi (docs/wifi-credentials.md), for the installer to write to the card as it
 * stands: 1 with the network file in record, 0 when the run has none, or a negative errno; -EBUSY on a card boot. The
 * record holds a secret. The caller wipes it and every buffer it passes through, and reports nothing derived from it. */
#define SS_CARD_NETWORK_PATH "/sunstone/wifi/network"
#define SS_CARD_NETWORK_BYTES 260u
int ss_card_network(uint8_t record[SS_CARD_NETWORK_BYTES]);

/* CPU time of the SD owner task: wall time since the first call, time spent asleep (waiting for the interrupt, a timer or
 * a request), and the number of wakes. Busy time is the difference; preemption by other tasks counts as busy. */
/* irq_cores, owner_cores and caller_cores are bit masks of the cores that took the SD0 interrupt, ran the owner task, and
 * posted requests to it. */
/* irq_entries counts, per core, the entries of the SD0 interrupt handler (INTID 193); irq_stray those that found the owner not ready
 * (the handler then masks the source); irq_recheck counts the interrupt waits that ended on the recheck timer, not the interrupt. */
/* The wake_ fields are not filled by the SD0 owner and stay zero. */
#define SS_STORAGE_WAKE_BIN_TICKS 12u
#define SS_STORAGE_WAKE_BINS 16u
struct ss_storage_owner_stats { uint64_t elapsed_us, asleep_us, wakes; uint32_t irq_cores, owner_cores, caller_cores, irq_entries[8], irq_stray, irq_recheck;
    uint32_t wake_count, wake_max_ticks; uint64_t wake_sum_ticks; uint16_t wake_bins[SS_STORAGE_WAKE_BINS]; };
/* 0 until the card is open. Observing statistics performs no device access. */
int ss_storage_owner_stats(struct ss_storage_owner_stats *);
/* Where the last open or fence binding stopped: [0] stage, [1] detail (apps/os/large_sd.c lists the stages; 26: the card's
 * partition table gives no write fence). All zero when nothing failed. */
int ss_storage_diagnostic(uint64_t out[4]);
/* The bus speed mode and recovery observations, five words (apps/os/large_sd.c,
 * os_sd_mode). */
int ss_storage_mode(uint64_t out[5]);
/* The address space the storage owner's first instruction ran in: bits 1:0 are 0 before the owner has run, 1 when its TTBR0 was the kernel's
 * table, 2 when it was another table; bit 2 is set when the owner's task tag was not null at that instruction. */
int ss_storage_owner_space(uint64_t *out);
/* The PF pin bank (the card's signalling pins) as the open that reached READY found it, and the withstand field across that open and the close
 * (apps/os/large_sd.c, a733_mmc_platform.h pf_found): bits 4:0 the first open's baseline (1:0 power mode, 0x02000040 bits 11:10; 3:2 voltage
 * status, 0x02000048 bits 11:10; 4 selector, 0x02000070 bit 0), 9:5 the same at the reopen (zero without one), 12:10 the open's record (bit 12
 * set while the open had moved a fixed field to adaptive, 11:10 the field it found), 16:13 the close's record (bit 16 set once a close completed,
 * bit 15 set if the field was still adaptive by this open's write, 14:13 the field then). */
int ss_storage_pf_bank(uint64_t *out);
#ifdef __cplusplus
}
#endif
#endif
