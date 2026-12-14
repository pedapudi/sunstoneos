/* storage-fs-test: qualifies the SDK file API (include/sunstone_fs.h) on the microSD card of the board, through the same
 * code that a host card model runs (qualify.c). It runs only in a session that grants card writes (SS_DEVICE_CARD_WRITE), on the
 * runner's bounded-write admission: the first input is the admitted bounds blob (tools/storage_bounds.py), and the application writes
 * only below SFQ_DIR inside the scratch card's FAT32 partition. The second input selects a mode (a little-endian u32):
 *   1  the functional pass (create, append, fsync, close, reopen, SHA-256 read-back, rename, replace, unlink, across unmount and
 *      mount), then sequential writes at three request sizes with their latencies; every file is read back and deleted;
 *   2  the power-loss writer, lifetime 1 (the u32 at byte 8 of the mode input, when nonzero, is the bytes between fsyncs): wait until CUT_WINDOW_US before the session's own deadline, then stream into SFQ_CUT_LOG
 *      with an fsync every SYNC_EVERY bytes and a marker after each. The OS ends the session at its deadline, in the middle of a
 *      flush. No result is returned;
 *   3  the power-loss check, lifetime 2: mount (the volume is dirty, so recovery runs), read the markers and the data file back,
 *      write again, delete the test files and report.
 *   4  time card identification and file operations with nine open files and a 278-byte path, then verify the files after remount.
 *   5  measure paced writes, including 1,003-byte records, and read them back with 1,000,003-byte requests.
 * The result is struct sfq_result (qualify.h), decoded by host.py. Rates are figures only for an image at the approved top points.
 * Its session places the two inputs in that order (bounds, at most 64 KiB, then mode, 4 KiB), a 55 s run deadline (--run-us) and
 * a 2,048-byte result (--result-bytes). */
#include "sunstone_app.h"
#include "qualify.h"
#include "fat32_rw.h"
#include <sunstone_stack_callbacks.h>
#include <string.h>

#define MIB (UINT64_C(1) << 20)
#define COUNTER_HZ UINT64_C(24000000)
#define TAG UINT64_C(0x5346515445535421)                  /* "SFQTEST!" */
#define BUFFER_BYTES (16 * MIB)                           /* one file's flush buffer: a 4 MiB unit in flight and 12 MiB behind it, 1.5 s of an 8 MB/s producer */
#define WRITE_BUFFERS 2u                                  /* the cut workload writes its log and marker concurrently */
#define SCRATCH_BYTES (4 * MIB)                           /* the source and read-back halves of qualify.c */
#ifndef CLOSE_RESERVE_US
#define CLOSE_RESERVE_US UINT64_C(6000000)                /* the steps stop starting this long before the session's deadline */
#endif
#ifndef CUT_WINDOW_US
#define CUT_WINDOW_US UINT64_C(4000000)
#endif
#ifndef SYNC_EVERY
#define SYNC_EVERY MIB
#endif
#define PACED_BYTES_PER_SECOND UINT64_C(8000000)
enum { OK = 0, E_BOUNDS = 1, E_REGION = 2, E_DEVICE = 3, E_MBR = 4, E_MOUNT = 5, E_UNMOUNT = 7, E_FS = 8, E_MODE = 9, E_CUT = 10, E_FUNCTIONAL = 0x20, E_RATE = 0x21, E_LIMITS = 0x22, E_RETIRE = 0x23 };

static union { struct sfq_result r; uint8_t raw[SFQ_RESULT_BYTES]; } out;
#define r out.r
static int card_open, activity;
static void finish_report(void)
{
    if (activity) { ss_activity_end(r.status == 0); activity = 0; }
    if (card_open) {
        uint64_t start = ss_counter_ticks();
        int closed = ss_storage_close();
        if (r.mode == 4) r.limits.retire_ticks = ss_counter_ticks() - start;
        if ((r.mode == 4 || r.mode == 5) && !closed && !r.status) r.status = E_RETIRE;
        card_open = 0;
    }
    ss_finish(out.raw, sizeof out.raw);
}

static uint8_t cluster_buffer[65536] __attribute__((aligned(64)));
static uint8_t fat_window[2 * FWR_FAT_WINDOW_SECTORS * 512] __attribute__((aligned(64)));
static uint8_t recovery_bitmap[512 * 1024];
static struct fwr_volume volume;
static struct fwr_device device;
static struct ss_fs fs;
static uint8_t *pool;
static size_t file_buffer_bytes = BUFFER_BYTES;
static unsigned file_buffers = WRITE_BUFFERS;
static uint64_t part_base, part_sectors;

static int mbr_partition(uint64_t *base, uint64_t *sectors)
{
    static uint8_t mbr[512] __attribute__((aligned(64)));
    if (SS_STACK_LOAD(fwr_device.read, device.read)(device.context, 0, 1, mbr) != 1 || mbr[510] != 0x55 || mbr[511] != 0xaa) return 0;
    unsigned found = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t *e = mbr + 446 + 16 * i;
        if (e[4] == 0x0b || e[4] == 0x0c) {
            *base = (uint64_t)e[8] | (uint64_t)e[9] << 8 | (uint64_t)e[10] << 16 | (uint64_t)e[11] << 24;
            *sectors = (uint64_t)e[12] | (uint64_t)e[13] << 8 | (uint64_t)e[14] << 16 | (uint64_t)e[15] << 24;
            ++found;
        }
    }
    return found == 1;
}

static int mount_volume(void)
{
    struct fwr_config c = {0};
    c.device = device; c.base = part_base; c.sectors = part_sectors;
    c.cluster_buffer = cluster_buffer; c.cluster_buffer_bytes = sizeof cluster_buffer; c.fat_window = fat_window;
    c.recovery_bitmap = recovery_bitmap; c.recovery_bitmap_bytes = sizeof recovery_bitmap;
    c.grow_bytes = r.mode == 4 ? SFQ_LIMIT_BYTES : 64 * MIB;
    SS_STACK_TARGET(fwr_config.now, 0);
    int rc = fwr_mount(&volume, &c);
    return rc ? rc : ss_fs_init_files(&fs, &volume, pool, file_buffer_bytes, file_buffers);
}
static int remount(void *context)
{
    (void)context;
    int rc = fwr_unmount(&volume);
    return rc ? rc : mount_volume();
}

static uint64_t cpu_cycles_per_second(void)
{
    const uint64_t loops = 20000000u;                       /* 64 dependent adds each, timed against the 24 MHz counter */
    uint64_t t0 = ss_counter_ticks(), x = 0, n = loops;
    __asm__ volatile(
        "1:\n" ".rept 64\n" "add %[x], %[x], #1\n" ".endr\n" "subs %[n], %[n], #1\n" "b.ne 1b\n"
        : [x] "+r"(x), [n] "+r"(n) : : "cc");
    uint64_t t1 = ss_counter_ticks();
    return x == loops * 64 && t1 > t0 ? loops * 64 * COUNTER_HZ / (t1 - t0) : 0;
}

static void collect(void)
{
    const struct fwr_wear *w = fwr_wear(&volume);
    r.wear_bytes = w->bytes_written; r.wear_data_bytes = w->data_bytes; r.wear_metadata_bytes = w->metadata_bytes;
    r.wear_syncs = w->syncs; r.wear_flushes = w->flushes;
    (void)ss_storage_mode(r.sdmode);
}


/* The card with no file system, for the baseline of the write path: the last 2 x RAW_BYTES of the volume's data area, which the test files never
 * reach (the card holds a few hundred MiB at most), written from the registered region first in runs of 4 MiB through write_start, the
 * path of the write-behind flush, and then in 128 KiB pieces, one device call each. Both end at the volume's end rounded down to the card's
 * allocation unit. The volume is unmounted; mounting it again, as the caller does, certifies the raw writes. */
#define RAW_BYTES (32 * MIB)
static void raw_rates(uint64_t deadline)
{
    const uint64_t au = device.au_sectors ? device.au_sectors : 8192, sectors = RAW_BYTES / 512;
    uint64_t end = volume.data_start + (uint64_t)volume.clusters * volume.spc;
    end -= end % au;
    const uint64_t first = end - 2 * sectors;
    if (volume.free_clusters == UINT32_MAX || (uint64_t)volume.free_clusters * volume.csize < 8 * RAW_BYTES || first < volume.data_start) { r.raw_run_status = r.raw_piece_status = 1; return; }
    r.raw_start_sector = first;
    for (size_t i = 0; i < 4 * MIB; i += 8) *(uint64_t *)(pool + i) = i * 0x9e3779b97f4a7c15ull;     /* the data is irrelevant; the region is the application's */
    if (!device.write_start || (deadline && ss_counter_ticks() >= deadline)) { r.raw_run_status = 2; return; }
    const uint32_t run = (uint32_t)(4 * MIB / 512);
    uint64_t t_all = 0;
    for (uint64_t at = first; at < first + sectors; at += run) {
        uint64_t t0 = ss_counter_ticks();
        if (SS_STACK_LOAD(fwr_device.write_start, device.write_start)(device.context, at, run, pool, 0) != 1 || SS_STACK_LOAD(fwr_device.write_status, device.write_status)(device.context, 1) != 1) { r.raw_run_status = 3; break; }
        uint64_t dt = ss_counter_ticks() - t0;
        t_all += dt; r.raw_run_bytes += 4 * MIB;
        if (dt > r.raw_run_max_ticks) r.raw_run_max_ticks = dt;
        ss_progress();
    }
    r.raw_run_ticks = t_all;
    if (r.raw_run_status || (deadline && ss_counter_ticks() >= deadline)) { r.raw_piece_status = 2; return; }
    t_all = 0;
    for (uint64_t at = first + sectors; at < first + 2 * sectors; at += 256) {
        uint64_t t0 = ss_counter_ticks();
        if (SS_STACK_LOAD(fwr_device.write, device.write)(device.context, at, 256, pool) != 1) { r.raw_piece_status = 3; break; }
        t_all += ss_counter_ticks() - t0; r.raw_piece_bytes += 256 * 512;
        ss_progress();
    }
    r.raw_piece_ticks = t_all;
    int rc = mount_volume();                                   /* a validated filesystem point, before the card closes */
    if (!rc) rc = fwr_unmount(&volume);
    if (rc && !r.status) { r.status = E_UNMOUNT; r.detail = (uint64_t)-rc; }
}

void storage_fs_main(const struct ss_grant *grant);
void storage_fs_init(void);
#define STORAGE_FS_REGION_BOUNDS 0u    /* the session's inputs, in order */
#define STORAGE_FS_REGION_MODE 1u

/* The main task on an A76 core (core 6) with a 64 KiB stack, and a 2 s progress window. */
void storage_fs_init(void)
{
    ss_main_task(2, 65536, SS_CORE(6));
    ss_progress_window(2000000);
}

void storage_fs_main(const struct ss_grant *grant)
{
    const struct ss_span *bounds = &grant->regions[STORAGE_FS_REGION_BOUNDS], *mode = &grant->regions[STORAGE_FS_REGION_MODE];
    const uint8_t *m = mode->base;
    if (mode->bytes < 4) ss_fail(0x5f3);
    const uint32_t mode_id = m[0] | m[1] << 8 | m[2] << 16 | (uint32_t)m[3] << 24;
    if (mode_id == 4) {
        file_buffer_bytes = SFQ_LIMIT_BYTES;
        file_buffers = SFQ_LIMIT_FILES;
    }
    const size_t pool_bytes = file_buffers * file_buffer_bytes;
    void *scratch;
    if (ss_memory_acquire(pool_bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, (void **)&pool) != SS_MEMORY_OK) ss_fail(0x5f1);
    if (ss_memory_acquire(SCRATCH_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE, &scratch) != SS_MEMORY_OK) ss_fail(0x5f2);
    r.tag = TAG; r.mode = mode_id; r.counter_hz = COUNTER_HZ; r.buffer_bytes = file_buffer_bytes; r.app_core = grant->main_core;
    while (!ss_clock_ready()) ss_progress();
    r.cpu_hz = cpu_cycles_per_second();
    ss_progress();
    if (mode_id < 1 || mode_id > 5 || (mode_id == 2 && mode->bytes < 12)) { r.status = E_MODE; finish_report(); }
    ss_activity_begin(); activity = 1;
    card_open = 1;                                          /* enabling opens the card in the owner task, even if it then refuses */
    uint64_t start = ss_counter_ticks();
    int enabled = ss_storage_enable(bounds->base, bounds->bytes);
    if (mode_id == 4) r.limits.enable_ticks = ss_counter_ticks() - start;
    if (!enabled) { r.status = E_BOUNDS; (void)ss_storage_diagnostic(r.diag); finish_report(); }
    if (!ss_storage_region(pool, pool_bytes)) { r.status = E_REGION; (void)ss_storage_diagnostic(r.diag); finish_report(); }
    if (!ss_storage_device(&device)) { r.status = E_DEVICE; (void)ss_storage_diagnostic(r.diag); finish_report(); }
    r.au_sectors = device.au_sectors;
    start = ss_counter_ticks();
    int partition_found = mbr_partition(&part_base, &part_sectors);
    if (mode_id == 4) r.limits.mbr_ticks = ss_counter_ticks() - start;
    if (!partition_found) { r.status = E_MBR; finish_report(); }
    r.partition_base = part_base;
    start = ss_counter_ticks();
    int rc = mount_volume();
    if (mode_id == 4) r.limits.mount_ticks = ss_counter_ticks() - start;
    if (rc) { r.status = E_MOUNT; r.detail = (uint64_t)-rc; finish_report(); }
    if (mode_id == 3) { const struct fwr_wear *w = fwr_wear(&volume); r.cut_recoveries = w->recoveries; r.cut_recovered_clusters = w->recovered_clusters; }

    struct sfq_env env = {
        .fs = &fs,
        .ticks = SS_STACK_BIND(sfq_env.ticks, ss_counter_ticks),
        .progress = SS_STACK_BIND(sfq_env.progress, ss_progress),
        .remount = SS_STACK_BIND(sfq_env.remount, remount),
        .buffer = scratch,
        .buffer_bytes = SCRATCH_BYTES,
    };
    const uint64_t finish_by = grant->finish_by_us;
    if (mode_id == 4) {
        r.limits.card_sectors = device.sectors;
        r.limits.partition_sectors = part_sectors;
        if (sfq_limits(&env, &r.limits)) {
            r.status = E_LIMITS;
            r.detail = r.limits.error_operation;
        }
        collect();
        (void)ss_storage_diagnostic(r.diag);
        start = ss_counter_ticks();
        rc = fwr_unmount(&volume);
        r.limits.unmount_ticks = ss_counter_ticks() - start;
        if (rc && !r.status) { r.status = E_UNMOUNT; r.detail = (uint64_t)-rc; }
        finish_report();
    }
    if (mode_id == 1 || mode_id == 5) {
        const uint64_t deadline = finish_by > CLOSE_RESERVE_US ? (finish_by - CLOSE_RESERVE_US) * (COUNTER_HZ / 1000000u) : 0;
        static const struct { uint64_t request, total; } plan[SFQ_RATES] = {{4096, 16 * MIB}, {65536, 32 * MIB}, {MIB, 64 * MIB}};
        if (mode_id == 1) {
            sfq_functional(&env, &r);
            if (r.func_step) { r.status = E_FUNCTIONAL; r.detail = r.func_step; }
        }
        if (!r.status) {
            /* Unpaced steps show the card as the slower side. Paced steps use a producer slower than the card's measured 12 MB/s. */
            if (mode_id == 1) {
                for (unsigned i = 0; i < SFQ_RATES; ++i) {
                    sfq_rate(&env, &r, i, plan[i].request, plan[i].total, deadline);
                    if ((r.rate[i].status || r.rate[i].mismatches) && !r.status) { r.status = E_RATE; r.detail = i; }
                    ss_progress();
                }
            }
            for (unsigned i = 0; i < SFQ_RATES; ++i) {
                sfq_paced(&env, &r, i, plan[i].request, 24 * MIB, plan[i].request * COUNTER_HZ / PACED_BYTES_PER_SECOND, deadline);
                if ((r.paced[i].status || r.paced[i].mismatches) && !r.status) { r.status = E_RATE; r.detail = 3 + i; }
                ss_progress();
            }
            if (mode_id == 5) {
                sfq_odd(&env, &r, SFQ_ODD_WRITE_REQUEST * COUNTER_HZ / PACED_BYTES_PER_SECOND, deadline);
                if ((r.rate[0].status || r.rate[0].mismatches) && !r.status) { r.status = E_RATE; r.detail = 6; }
            }
        }
        collect();
        rc = fwr_unmount(&volume);
        if (rc && !r.status) { r.status = E_UNMOUNT; r.detail = (uint64_t)-rc; }
        if (mode_id == 1 && !r.status && !rc) raw_rates(deadline);
        finish_report();
    }
    if (mode_id == 3) {
        sfq_cut_check(&env, &r);
        collect();
        rc = fwr_unmount(&volume);
        if (rc && !r.status) { r.status = E_UNMOUNT; r.detail = (uint64_t)-rc; }
        finish_report();
    }
    /* mode 2: the cut lifetime */
    const uint64_t cut_at = finish_by - CUT_WINDOW_US;
    if (!finish_by || finish_by < CUT_WINDOW_US || ss_counter_ticks() * 1000000u / COUNTER_HZ >= cut_at) { r.status = E_CUT; finish_report(); }
    while (ss_counter_ticks() * 1000000u / COUNTER_HZ < cut_at) { ss_progress(); ss_usb_wait(2000); }
    const uint64_t sync_every = m[8] | m[9] << 8 | m[10] << 16 | (uint64_t)m[11] << 24;      /* the mode input's second word: bytes between fsyncs (0: SYNC_EVERY) */
    rc = sfq_cut_writer(&env, 512 * MIB, sync_every ? sync_every : SYNC_EVERY);
    if (rc) { r.status = E_FS; r.detail = (uint64_t)-rc; finish_report(); }       /* an error before the cut: report it */
    for (;;) { ss_progress(); ss_usb_wait(2000); }                                 /* the cap came first: wait for the deadline */
}
