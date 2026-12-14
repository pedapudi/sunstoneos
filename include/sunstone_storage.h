#ifndef SUNSTONE_STORAGE_H
#define SUNSTONE_STORAGE_H
/* The card for an application (docs/sd-card.md). Callable at EL0 from the application's tasks; the card is owned by the OS's
 * SD owner task, which writes only under the session's card-write grant (SS_DEVICE_CARD_WRITE) and within the bounds that
 * are then the session's first input; ss_storage_enable refuses any other bounds.
 *
 * The storage service. An application that lists sunstone-a733-os-storage in LIBRARIES uses the card's FAT32 data
 * partition through the OS: the service mounts it when the OS starts, writable under the session's card-write grant (the
 * runner admits its bounds, tools/storage_bounds.py) and read-only without it, and unmounts it when the application
 * finishes. Paths are absolute, rooted at the volume, without "." or ".." components. The board's private settings
 * (/sunstone/wifi, /sunstone/bt and the SSH identity, network/ssh/ssh_files.c) are refused. A negative return is
 * a negated errno value; -ENODEV means there is no mounted volume. Each call waits for the startup mount first. */
#define SS_FILE_READ 1u
#define SS_FILE_WRITE 2u
#define SS_FILE_CREATE 4u
#define SS_FILE_TRUNCATE 8u
#define SS_FILE_EXCLUSIVE 16u
#define SS_FILE_APPEND 32u
/* 2 when the volume is mounted writable, 1 when read-only (the owner refused the bounds), otherwise negative: the
 * startup step that failed in bits 15:8 of its negation and its status in bits 7:0 (apps/os/storage.c mount_card). */
int ss_storage_mounted(void);
/* Declare the flush buffers: at most files descriptors open at once, each writer with a buffer of each bytes (a
 * multiple of 512). The first declaration in the session sizes them, and a later one within it returns 0; until one
 * is made no file opens. 0 or a negated errno value. */
int ss_storage_files(unsigned files, size_t each);
/* A descriptor, or a negated errno value. A file opened for writing accepts writes only at its end. */
int ss_file_open(const char *path, unsigned flags);
/* Bytes read (0 at the end) or written, or a negated errno value. */
long ss_file_read(int fd, uint64_t offset, void *data, size_t bytes);
long ss_file_write(int fd, uint64_t offset, const void *data, size_t bytes);
/* Flushes a writer's data and metadata to the card before it returns. */
int ss_file_close(int fd);
int ss_file_stat(const char *path, uint64_t *size, int *directory);
int ss_file_mkdir(const char *path);
/* Removes a file or an empty directory. */
int ss_file_remove(const char *path);
/* Replaces to when it exists. */
int ss_file_rename(const char *from, const char *to);

/* The block device, for an application that runs its own FAT32 service (fat32_rw.h, sunstone_fs.h) or writes raw
 * sectors, in an image without the storage service; in an image with it these calls are refused, so that the volume has
 * one writer. */
struct fwr_device;
/* Verify the runner-delivered bounds (the application's first input, its blob and length) against the card and open the
 * writes: 1 on success. Nothing can be written before this succeeds, and only inside the bounds. */
int ss_storage_enable(const void *bounds, size_t bytes);
/* Open the card for reading only: the owner opens it and reads the allocation unit, and no bounds are verified or bound, so the controller
 * refuses every write command. For the read-back modes, which must run on a card whose backup sectors have changed since the blob was made.
 * 1 on success; ss_storage_region and ss_storage_device follow as for ss_storage_enable. */
int ss_storage_open_read(void);
/* Register the flush buffer (64-byte aligned, in a WORK region, a multiple of 512 bytes); the FAT32 service then writes from
 * it with no copy. Once, before ss_storage_device. */
int ss_storage_region(void *base, size_t bytes);
/* Fill the block device for fwr_mount, including the owner transaction hooks.
 * Keep these hooks when copying the device. They certify FAT and directory
 * consistency independently of application RAM during failure return. Raw
 * device writes invalidate that certificate; a successful filesystem mount
 * must validate a consistent point before closing a raw-write session. */
int ss_storage_device(struct fwr_device *);
/* Restore the card's clock, pins and rail leases, as a returning image must before it finishes. Call after the volume is
 * unmounted; every later request fails. */
int ss_storage_close(void);
/* CPU time of the SD owner task: wall time since the first call, time spent asleep (waiting for the interrupt, a timer or
 * a request), and the number of wakes. Busy time is the difference; preemption by other tasks counts as busy. */
/* irq_cores, owner_cores and caller_cores are bit masks of the cores that took the SD0 interrupt, ran the owner task, and
 * posted requests to it. */
/* irq_entries counts, per core, the entries of the SD0 interrupt handler (INTID 193); irq_stray those that found the owner not ready
 * (the handler then masks the source); irq_recheck counts the interrupt waits that ended on the recheck timer, not the interrupt. */
/* The wake_ fields time, for the read-only large-region loader, each interrupt wait that the interrupt ended after the
 * loader slept: from the handler's notification to the loader running, in ticks of the 24 MHz counter. wake_bins holds
 * them in 12-tick (0.5 us) bins, the last open-ended. The write-capable owner leaves them zero. */
#define SS_STORAGE_WAKE_BIN_TICKS 12u
#define SS_STORAGE_WAKE_BINS 16u
struct ss_storage_owner_stats { uint64_t elapsed_us, asleep_us, wakes; uint32_t irq_cores, owner_cores, caller_cores, irq_entries[8], irq_stray, irq_recheck;
    uint32_t wake_count, wake_max_ticks; uint64_t wake_sum_ticks; uint16_t wake_bins[SS_STORAGE_WAKE_BINS]; };
/* A read-only large-region loader publishes these statistics after its native
 * close proof. It returns 0 while active. Time after retirement counts as asleep;
 * observing statistics performs no device access. */
int ss_storage_owner_stats(struct ss_storage_owner_stats *);
/* Where the last open or enable stopped: [0] stage, [1] detail, [2] first failed bounds read (sector + 1), [3] bounds reads made
 * (apps/os/large_sd.c lists the stages). All zero when nothing failed. */
int ss_storage_diagnostic(uint64_t out[4]);
/* The bus speed mode and recovery observations, five words (apps/os/large_sd.c,
 * os_sd_mode). A read-only loader reports them after the controller is closed. */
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
#endif
