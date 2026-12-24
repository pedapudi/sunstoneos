/* storage-write-test: creates /sunstone-test/sunstone-region-test.bin (512 MiB, the counter-mode SHA-256 stream of
 * tools/region_test_file.py) on the card through the FAT32 write service, and measures the write path.
 *
 * It runs on a bench boot, where the OS volume is in DRAM and the card is free: it opens the card as a block device with
 * ss_card_open (include/sunstone_storage.h), whose writes the card's write fence admits only inside the FAT32 partition. The
 * runner admits it on a listed scratch card (tools/storage_bounds.py admit_os). The input /input/mode selects a mode (a
 * little-endian u32; bytes 16..31 are mode 9's range):
 *   0  create the file, sync, close, unmount and report (no read-back); in the host guard check a time guard (guard_expired, GUARD_US) stops the
 *      write, syncs and closes, and reports E_TIMEOUT with the bytes written;
 *   5  continue the file to FILE_BYTES: the existing file must be a whole number of CHUNKs and at most FILE_BYTES, and its first CHUNK must be the
 *      stream's; the stream then appends from that offset under the same guard, with the per-phase timings (volume_size is the size found);
 *   3  read the whole file back against the stream and report (a separate run; the file must be FILE_BYTES long);
 *   2  read back the file at PATH against the stream and report;
 *   4  open the card and report (the QEMU boot check of the open; no mount, no write);
 *   9  format a FAT32 volume (scratch cards only): zero both FATs and the root cluster, set FAT entries 0 to 2, rewrite the FSInfo sector.
 *      written_bytes is the bytes zeroed; no file is created. With bytes 16..31 of the mode input zero
 *      the volume is the MBR partition and its boot sector and geometry are kept. With a nonzero (u64 first sector, u64 sector count) there instead, a new
 *      volume is created at exactly that range, which must lie wholly inside the MBR's FAT32 partition (status 14 and nothing written otherwise) and hold at
 *      least 65,525 clusters: the geometry of `mkfs.fat -F 32 -s 32 -R 32 -h first` (512-byte sectors, 32 sectors per cluster, two FATs sized by the
 *      Microsoft formula, root cluster 2, FSInfo at 1, backup boot sector at 6 and backup FSInfo at 7, label "NO NAME"), with 32 reserved sectors and
 *      as many more as start the data area on a boundary of the card's allocation unit (fresh_boot_sector). The FATs and the root
 *      cluster are written first, the FSInfo sectors and the backup boot sector next and the boot sector last, so an interrupted run leaves no valid-looking volume.
 *      The new volume is then mounted and unmounted at `first`. The MBR is not changed; nothing in the OS writes it.
 * Writes below the partition (boot slots, the monitor package) are apps/card-install's. The result (512 bytes) carries the
 * write rate, the flush latency percentiles, the wear counters, the owner task's busy time, and the measured CPU clock. Rates
 * are figures only for an image at the approved top operating points. */
#include "sunstone_app.h"
#include "fat32_rw.h"
#include <string.h>

void storage_write_main(void);
void storage_write_init(void);

#define MIB (UINT64_C(1) << 20)
#ifndef FILE_BYTES                                /* the host guard check shrinks the file and the guard */
#define FILE_BYTES (512 * MIB)
#endif
#define PATH "/sunstone-test/sunstone-region-test.bin"
#define CHUNK 65536u
#define MAX_FLUSHES 4096u
/* The longest gap between progress calls that supervision allows: the owner's wait is declared blocked up to its bound, and
 * the supervisor finds the application stale one window later. */
#define PROGRESS_WINDOW_US UINT64_C(2000000)
#define TAG UINT64_C(0x5357544553544f4b)          /* "SWTESTOK" */
#define COUNTER_HZ UINT64_C(24000000)
/* A run ends when its work ends; the runner's --run-seconds (default 180 s) covers the whole 512 MiB write. The host guard
 * check gives a duration from the main task's start (GUARD_US) so that the stop and clean close of a write or read-back on a
 * slow card can be checked. */
static uint64_t main_ticks;                       /* the main task's start */
#ifdef GUARD_US
static int guard_expired(void) { return (ss_counter_ticks() - main_ticks) * 1000000u / COUNTER_HZ >= GUARD_US; }
#else
static int guard_expired(void) { return 0; }
#endif

/* One SHA-256 compression of a 64-byte block from the standard initial state (sha256_ce.S; ARMv8 Cryptographic Extension). */
void sha256_block_ce(const uint8_t block[64], uint8_t digest[32]);
static int use_ce;                                /* ID_AA64ISAR0_EL1.SHA2 != 0 on the core that generates the stream */

/* --- the stream: block i is SHA-256("sunstone-region-test-v1" || i as 8 bytes little endian), 32 bytes -------------- */
static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static const char PREFIX[] = "sunstone-region-test-v1";      /* 23 bytes */

static void stream_block(uint64_t index, uint8_t out[32])
{
    if (use_ce) {
        uint8_t blk[64] = {0};
        memcpy(blk, PREFIX, 23);
        for (unsigned i = 0; i < 8; ++i) blk[23 + i] = (uint8_t)(index >> (8 * i));
        blk[31] = 0x80; blk[63] = 248;
        sha256_block_ce(blk, out);
        return;
    }
    uint32_t w[64], a, b, c, d, e, f, g, h;
    uint8_t m[64] = {0};
    memcpy(m, PREFIX, 23);
    for (unsigned i = 0; i < 8; ++i) m[23 + i] = (uint8_t)(index >> (8 * i));
    m[31] = 0x80; m[62] = 0x00; m[63] = 248;                     /* 31 message bytes, 248 bits */
    for (unsigned i = 0; i < 16; ++i) w[i] = (uint32_t)m[4 * i] << 24 | (uint32_t)m[4 * i + 1] << 16 | (uint32_t)m[4 * i + 2] << 8 | m[4 * i + 3];
    for (unsigned i = 16; i < 64; ++i) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = 0x6a09e667; b = 0xbb67ae85; c = 0x3c6ef372; d = 0xa54ff53a; e = 0x510e527f; f = 0x9b05688c; g = 0x1f83d9ab; h = 0x5be0cd19;
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    uint32_t v[8] = {a + 0x6a09e667, b + 0xbb67ae85, c + 0x3c6ef372, d + 0xa54ff53a, e + 0x510e527f, f + 0x9b05688c, g + 0x1f83d9ab, h + 0x5be0cd19};
    for (unsigned i = 0; i < 8; ++i) { out[4 * i] = (uint8_t)(v[i] >> 24); out[4 * i + 1] = (uint8_t)(v[i] >> 16); out[4 * i + 2] = (uint8_t)(v[i] >> 8); out[4 * i + 3] = (uint8_t)v[i]; }
}
/* bytes [offset, offset + n) of the stream; offset and n are multiples of 32 except possibly the last piece */
static void stream_fill(uint8_t *dst, uint64_t offset, size_t n)
{
    uint8_t block[32];
    for (size_t done = 0; done < n;) {
        uint64_t at = offset + done, i = at / 32;
        size_t skip = (size_t)(at % 32), take = 32 - skip < n - done ? 32 - skip : n - done;
        stream_block(i, block);
        memcpy(dst + done, block + skip, take);
        done += take;
    }
}

/* --- the CPU clock: a chain of dependent adds timed against the 24 MHz counter ------------------------------------- */
static uint64_t cpu_cycles_per_second(uint64_t *ticks_out)
{
#ifndef __aarch64__                                      /* the host guard check */
    *ticks_out = 0;
    return 0;
#else
    /* 20 pieces of a million loops of 64 dependent adds, each timed on its own, with progress between them: the whole
     * chain takes about a second on the A733 and longer under emulation, past the progress window. */
    const uint64_t pieces = 20u, loops = 1000000u;
    uint64_t ticks = 0, x = 0;
    for (uint64_t p = 0; p < pieces; ++p) {
        uint64_t n = loops;
        const uint64_t t0 = ss_counter_ticks();
        __asm__ volatile(
            "1:\n" ".rept 64\n" "add %[x], %[x], #1\n" ".endr\n" "subs %[n], %[n], #1\n" "b.ne 1b\n"
            : [x] "+r"(x), [n] "+r"(n) : : "cc");
        ticks += ss_counter_ticks() - t0;
        ss_progress();
    }
    *ticks_out = ticks;
    return x == pieces * loops * 64 && ticks ? pieces * loops * 64 * 24000000u / ticks : 0;
#endif
}

/* --- the result -------------------------------------------------------------------------------------------------------- */
struct result {
    uint64_t tag, mode, status, detail;
    uint64_t file_bytes, written_bytes, au_sectors, cpu_hz, cpu_calibration_ticks, counter_hz;
    uint64_t create_ticks, generate_ticks, flush_ticks, close_ticks, total_ticks, read_ticks;
    uint64_t flushes, flush_p50, flush_p99, flush_max;
    uint64_t wear_bytes, wear_data_bytes, wear_metadata_bytes, wear_writes, wear_aligned, wear_unaligned, wear_syncs, wear_flushes;
    uint64_t owner_elapsed_us, owner_asleep_us, owner_wakes;
    uint64_t mismatches, first_mismatch, volume_size, recoveries, recovered_clusters;
    uint32_t histogram[FWR_HIST];
    uint64_t app_core, irq_cores, owner_cores, caller_cores, sha_ce;   /* irq_cores: mask | stray entries << 32 */
    uint64_t diag[4], isar0, observed;               /* where an open or enable stopped (ss_storage_diagnostic); the core's ISAR0 */
    uint32_t irq_entries[8];                         /* handler entries of INTID 193 per core */
    uint64_t sdmode[5];                              /* the bus speed mode and its steps (ss_storage_mode; apps/os/large_sd.c, os_sd_mode) */
};
_Static_assert(sizeof(struct result) == 512, "result size is the runner's --result-bytes");
const uint32_t ss_result_bytes = sizeof(struct result);
static struct result r;

static int activity;
static void finish_report(void)
{
    if (activity) { ss_activity_end(r.status == 0); activity = 0; }          /* closes the thermal window the image reports */
    uint64_t space;                                                         /* app_core bits 34:32: the owner's address space at its first instruction */
    if (ss_storage_owner_space(&space)) r.app_core = (r.app_core & 0xffffffffu) | (space & 7) << 32;
    uint64_t bank;                                                          /* app_core bits 51:35: the PF bank record (ss_storage_pf_bank) */
    if (ss_storage_pf_bank(&bank)) r.app_core |= (bank & 0x1ffff) << 35;
    ss_finish(&r, sizeof r);
}
#define E_MISMATCH 13
#define E_EXTENT 14        /* mode 9: the new volume's range is not inside the partition; nothing written */
enum { OK = 0, E_BOUNDS = 1, E_REGION = 2, E_DEVICE = 3, E_MBR = 4, E_MOUNT = 5, E_DIR = 6, E_OPEN = 7, E_WRITE = 8, E_CLOSE = 9, E_READ = 10, E_TIMEOUT = 11, E_SIZE = 12 };

static uint32_t flush_ticks[MAX_FLUSHES];
static void sort32(uint32_t *v, unsigned n)
{
    for (unsigned gap = n / 2; gap; gap /= 2)
        for (unsigned i = gap; i < n; ++i) { uint32_t t = v[i]; unsigned j = i; for (; j >= gap && v[j - gap] > t; j -= gap) v[j] = v[j - gap]; v[j] = t; }
}

static uint8_t cluster_buffer[65536] __attribute__((aligned(64)));
static uint8_t fat_window[2 * FWR_FAT_WINDOW_SECTORS * 512] __attribute__((aligned(64)));
static uint8_t recovery_bitmap[512 * 1024];
static struct fwr_volume volume;
static struct fwr_file file;
static struct fwr_device device;
static uint8_t chunk[CHUNK] __attribute__((aligned(64)));
static uint8_t check[CHUNK] __attribute__((aligned(64)));

static int mbr_partition(uint64_t *base, uint64_t *sectors)
{
    static uint8_t mbr[512] __attribute__((aligned(64)));
    if (device.read(device.context, 0, 1, mbr) != 1 || mbr[510] != 0x55 || mbr[511] != 0xaa) return 0;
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

static int mount(uint64_t base, uint64_t sectors)
{
    struct fwr_config c = {0};
    c.device = device; c.base = base; c.sectors = sectors;
    c.cluster_buffer = cluster_buffer; c.cluster_buffer_bytes = sizeof cluster_buffer; c.fat_window = fat_window;
    c.recovery_bitmap = recovery_bitmap; c.recovery_bitmap_bytes = sizeof recovery_bitmap;
    c.grow_bytes = 64 * MIB;
    return fwr_mount(&volume, &c);
}

static uint8_t *scratch;                          /* the flush buffer, free in the read modes */
static size_t scratch_bytes;
/* Compare the file with the stream from the start for `bytes`; counts mismatching bytes. Each fwr_read resolves the path, scans the directory and
 * walks the cluster chain from the start, so the read is made in large steps (half the work region, at most 4 MiB): at 64 KiB the first full read
 * of 368 MiB did not finish in the application's run deadline then. */
static void verify(const char *path, uint64_t bytes)
{
    uint64_t t0 = ss_counter_ticks();
    /* The phases of a read-back, for the result: flush_ticks is the time inside fwr_read, generate_ticks the stream, close_ticks the compare;
     * flushes counts the reads and written_bytes the bytes compared. A guard (guard_expired, host check only) stops it with E_TIMEOUT
     * and the offset in detail, so a slow read still returns what it measured. */
    size_t step = CHUNK;
    uint8_t *rd = check, *gen = chunk;
    if (scratch && scratch_bytes >= 2 * CHUNK) {
        step = (scratch_bytes / 2) & ~(size_t)(CHUNK - 1);
        if (step > 4 * MIB) step = (size_t)(4 * MIB);
        rd = scratch; gen = scratch + step;
    }
    for (uint64_t off = 0; off < bytes; off += step) {
        size_t n = bytes - off < step ? (size_t)(bytes - off) : step, got = 0;
        uint64_t a0 = ss_counter_ticks();
        int rc = fwr_read(&volume, path, off, rd, n, &got);
        uint64_t a1 = ss_counter_ticks();
        r.flush_ticks += a1 - a0; ++r.flushes;
        if (rc || got != n) { r.status = E_READ; r.detail = off; break; }
        ss_progress();
        stream_fill(gen, off, n);
        uint64_t a2 = ss_counter_ticks();
        r.generate_ticks += a2 - a1;
        if (memcmp(rd, gen, n))
            for (size_t i = 0; i < n; ++i) if (rd[i] != gen[i]) { if (!r.mismatches++) r.first_mismatch = off + i; }
        r.close_ticks += ss_counter_ticks() - a2;
        r.written_bytes = off + n;
        ss_progress();
        if (guard_expired() && off + n < bytes) { r.status = E_TIMEOUT; r.detail = off + n; break; }
    }
    r.read_ticks = ss_counter_ticks() - t0;
}

static void collect(void)
{
    const struct fwr_wear *w = fwr_wear(&volume);
    r.wear_bytes = w->bytes_written; r.wear_data_bytes = w->data_bytes; r.wear_metadata_bytes = w->metadata_bytes; r.wear_writes = w->writes;
    r.wear_aligned = w->au_aligned_writes; r.wear_unaligned = w->unaligned_writes; r.wear_syncs = w->syncs; r.wear_flushes = w->flushes;
    r.recoveries = w->recoveries; r.recovered_clusters = w->recovered_clusters;
    for (unsigned i = 0; i < FWR_HIST; ++i) r.histogram[i] = (uint32_t)(w->size_histogram[i] > UINT32_MAX ? UINT32_MAX : w->size_histogram[i]);
    (void)ss_storage_mode(r.sdmode);
    struct ss_storage_owner_stats s;
    if (ss_storage_owner_stats(&s)) {
        r.owner_elapsed_us = s.elapsed_us; r.owner_asleep_us = s.asleep_us; r.owner_wakes = s.wakes | (uint64_t)s.irq_recheck << 32;   /* high half: interrupt waits that ended on the recheck timer */
        r.irq_cores = s.irq_cores | (uint64_t)s.irq_stray << 32; r.owner_cores = s.owner_cores; r.caller_cores = s.caller_cores;
        for (unsigned c = 0; c < 8; ++c) r.irq_entries[c] = s.irq_entries[c];
    }
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { uint64_t v = 0; for (unsigned i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (8 * i); return v; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* Until the new volume mounts, these writes have no filesystem transaction. */
static int format_write_sectors(uint64_t first, uint32_t count, const uint8_t *data)
{
    return device.write_classified && device.write_classified(device.context, first, count, data, FWR_PHASE_RAW, 0) == 1;
}

/* Zero `count` sectors from `first` with the flush buffer; returns 1 on success. */
static int zero_sectors(uint64_t first, uint64_t count)
{
    uint32_t piece = (uint32_t)(scratch_bytes / 512u); if (piece > 256u) piece = 256u;
    if (device.max_write_sectors && piece > device.max_write_sectors) piece = device.max_write_sectors;
    if (!piece) return 0;
    memset(scratch, 0, (size_t)piece * 512u);
    for (uint64_t done = 0; done < count; ) {
        uint32_t n = count - done < piece ? (uint32_t)(count - done) : piece;
        if (format_write_sectors(first + done, n, scratch) != 1) return 0;
        done += n; ss_progress();
    }
    return 1;
}

#define FRESH_RESERVED 32u
#define FRESH_SPC 32u
#define FRESH_BACKUP_BOOT 6u
#define FRESH_FSINFO 1u
#define FRESH_VOLUME_ID 0x57534f53u
/* The card's allocation unit when ACMD13 gives none: 4 MiB, the largest unit an SDHC card may have (SD Physical Layer 9.10, Table 4-48), and
 * the unit both boards' cards report. A boundary of a larger unit is also one of every smaller unit that divides it. */
#define FRESH_AU_SECTORS 8192u
/* The boot sector of a new FAT32 volume of `count` sectors that starts at sector `first`: the geometry of mkfs.fat -F 32 -s 32 -R 32 -h first,
 * with the reserved area grown so that the data area starts on a boundary of the card's allocation unit `au` (sectors, 0 for none). The card
 * manages its flash in whole units (SD Physical Layer 9.10, 4.13.1.1: "The host should manage data areas with the unit of AU"), and the writer
 * starts a large file's runs on unit boundaries only when some cluster starts on one (fat32_rw.c align_ok). With the data area on a boundary,
 * every unit in it starts with a cluster and no unit holds both FAT sectors and file data. A pad the reserved field cannot hold (a unit of 32 MiB or more,
 * which SDXC cards may have) goes into the FATs, two sectors a step. Returns 0, or 2 when the volume is too small to be FAT32 (fewer than
 * 65,525 clusters) or too large for 32-bit fields. */
static int fresh_boot_sector(uint8_t *boot, uint64_t first, uint64_t count, uint32_t au)
{
    if (first > 0xffffffffu || count > 0xffffffffu || count <= FRESH_RESERVED) return 2;
    uint64_t fatsz = (count - FRESH_RESERVED + (256u * FRESH_SPC + 2u) / 2u - 1u) / ((256u * FRESH_SPC + 2u) / 2u);   /* Microsoft's FAT32 formula for two FATs */
    if (!au) au = FRESH_AU_SECTORS;
    uint64_t pad = (au - (first + FRESH_RESERVED + 2 * fatsz) % au) % au;
    uint64_t grow = pad > 0xffffu - FRESH_RESERVED ? (pad - (0xffffu - FRESH_RESERVED) + 1) / 2 : 0;
    uint64_t reserved = FRESH_RESERVED + pad - 2 * grow;               /* a larger FAT or reserved area than the formula needs is valid FAT32 */
    fatsz += grow;
    uint64_t data = reserved + 2 * fatsz;
    if (count <= data || (count - data) / FRESH_SPC < 65525u) return 2;
    memset(boot, 0, 512);
    boot[0] = 0xeb; boot[1] = 0x58; boot[2] = 0x90; memcpy(boot + 3, "SUNSTONE", 8);
    boot[11] = 0; boot[12] = 2; boot[13] = FRESH_SPC; boot[14] = (uint8_t)reserved; boot[15] = (uint8_t)(reserved >> 8); boot[16] = 2; boot[21] = 0xf8;
    boot[24] = 63; boot[26] = 64;                                     /* the nominal geometry mkfs.fat writes; the card is addressed by LBA */
    put32(boot + 28, (uint32_t)first); put32(boot + 32, (uint32_t)count); put32(boot + 36, (uint32_t)fatsz);
    put32(boot + 44, 2); boot[48] = FRESH_FSINFO; boot[50] = FRESH_BACKUP_BOOT;
    boot[64] = 0x80; boot[66] = 0x29; put32(boot + 67, FRESH_VOLUME_ID);
    memcpy(boot + 71, "NO NAME    ", 11); memcpy(boot + 82, "FAT32   ", 8);
    boot[510] = 0x55; boot[511] = 0xaa;
    return 0;
}

/* Mode 9: reformat the FAT32 partition at base (scratch cards), or, when count is nonzero, create a new volume at [base, base + count) with a fresh boot
 * sector (the caller has checked that it lies inside the MBR partition). Returns 0, or an error status with r.detail set. */
static int format_partition(uint64_t base, uint64_t sectors, int fresh)
{
    static uint8_t boot[512] __attribute__((aligned(64)));
    if (fresh) { int bad = fresh_boot_sector(boot, base, sectors, device.au_sectors); if (bad) { r.detail = (uint64_t)bad; return E_EXTENT; } }
    else if (device.read(device.context, base, 1, boot) != 1 || boot[510] != 0x55 || boot[511] != 0xaa) return E_MOUNT;
    uint32_t bps = boot[11] | boot[12] << 8, spc = boot[13], reserved = boot[14] | boot[15] << 8, nfats = boot[16], fat16 = boot[22] | boot[23] << 8;
    uint32_t fatsz = le32(boot + 36), root = le32(boot + 44), fsinfo = boot[48] | boot[49] << 8;
    uint64_t data = (uint64_t)reserved + (uint64_t)nfats * fatsz;
    /* The formatter initializes the root entry in the first FAT sector. */
    if (bps != 512 || !spc || (spc & (spc - 1)) || !reserved || nfats < 1 || nfats > 2 || fat16 || !fatsz ||
        root < 2 || root >= 512 / 4 || data + (uint64_t)(root - 1) * spc > sectors) return E_MOUNT;
    if (fsinfo >= reserved || !fsinfo) fsinfo = 0;
    uint64_t zeroed = 0;
    for (uint32_t f = 0; f < nfats; ++f) {
        if (!zero_sectors(base + reserved + (uint64_t)f * fatsz, fatsz)) { r.detail = f + 1; return E_WRITE; }
        zeroed += (uint64_t)fatsz * 512u;
    }
    memset(scratch, 0, 512);
    put32(scratch, 0x0ffffff8u); put32(scratch + 4, 0x0fffffffu); put32(scratch + 4 * root, 0x0fffffffu);   /* the media entry, the clean flag, the root cluster's end */
    for (uint32_t f = 0; f < nfats; ++f)
        if (format_write_sectors(base + reserved + (uint64_t)f * fatsz, 1, scratch) != 1) { r.detail = 8 + f; return E_WRITE; }
    if (!zero_sectors(base + data + (uint64_t)(root - 2) * spc, spc)) { r.detail = 16; return E_WRITE; }
    zeroed += (uint64_t)spc * 512u;
    if (fsinfo) {
        memset(scratch, 0, 512);
        uint32_t total = le32(boot + 32), clusters = total > data ? (uint32_t)((total - data) / spc) : 0;
        put32(scratch, 0x41615252u); put32(scratch + 484, 0x61417272u); put32(scratch + 488, clusters - 1); put32(scratch + 492, 3); put32(scratch + 508, 0xaa550000u);   /* the root cluster is the only one in use */
        if (format_write_sectors(base + fsinfo, 1, scratch) != 1) { r.detail = 17; return E_WRITE; }
        if (fresh && format_write_sectors(base + FRESH_BACKUP_BOOT + 1, 1, scratch) != 1) { r.detail = 19; return E_WRITE; }
    }
    if (fresh && format_write_sectors(base + FRESH_BACKUP_BOOT, 1, boot) != 1) { r.detail = 20; return E_WRITE; }
    memcpy(boot + 71, "NO NAME    ", 11);                           /* the volume label entry went with the root cluster */
    if (format_write_sectors(base, 1, boot) != 1) { r.detail = 18; return E_WRITE; }
    r.written_bytes = zeroed;
    return OK;
}

void storage_write_init(void)
{
    ss_main_task(2, 65536, SS_CORE(6));
    ss_progress_window(PROGRESS_WINDOW_US);
}
#define MODE_INPUT "/input/mode"
void storage_write_main(void)
{
    main_ticks = ss_counter_ticks();
    /* The mode: the first 32 bytes of /input/mode (a missing tail reads as zero). */
    static uint8_t m[32];
    {
        int fd = ss_file_open(MODE_INPUT, SS_FILE_READ);
        long got = fd < 0 ? -1 : ss_file_read(fd, 0, m, sizeof m);
        if (fd >= 0) (void)ss_file_close(fd);
        if (got < 4) ss_fail(0x5f2);
    }
    /* The flush buffer: 16 MiB that the storage owner writes from, taken while the application runs. */
    struct ss_span flushed = {.bytes = 16u << 20};
    if (ss_memory_acquire(flushed.bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &flushed.base) != SS_MEMORY_OK) ss_fail(0x5f1);
    const struct ss_span *flush = &flushed;
    r.tag = TAG; r.counter_hz = 24000000u; r.file_bytes = FILE_BYTES;
    while (!ss_clock_ready()) { ss_progress(); }
    uint32_t mode_id = m[0] | m[1] << 8 | m[2] << 16 | (uint32_t)m[3] << 24;
    r.mode = mode_id;
    const uint32_t main_core = ss_main_core();
    r.app_core = main_core;
    {
        /* The boot snapshot of ID_AA64ISAR0_EL1 (EL0 cannot read it): the application's core if it was observed, else the first observed
         * Cortex-A76 core (part 0xd0b), which has the same implementation. `observed` holds a bit per observed core and, from bit 32,
         * each core's SHA2 field; `isar0` the register that decided. */
        struct ss_cpu_observation o = {0}, pick = {0};
        int have = 0;
        for (unsigned c = 0; c < 8; ++c) {
            if (!ss_cpu_observations(c, &o)) continue;
            r.observed |= UINT64_C(1) << c | ((o.isar0 >> 12) & 15) << (32 + 4 * c);
            if (c == main_core || (!have && ((o.midr >> 4) & 0xfff) == 0xd0b)) { pick = o; have = (c == main_core) ? 2 : 1; }
        }
        r.isar0 = pick.isar0;
        use_ce = have && ((pick.isar0 >> 12) & 15) != 0;
        r.sha_ce = use_ce;
        if (!have) {
            /* No core was observed (the boot snapshot is not published in this profile). The measured facts of the chip (docs/hardware/a733-facts.json,
             * cpu.id_aa64isar0_el1, status measured) hold 0x100010211120 on all eight cores: SHA2 = 1. The SHA-256 instructions are used on that record;
             * the result says so (sha_ce 2). */
            use_ce = 1; r.sha_ce = 2;
        }
    }
    r.cpu_hz = cpu_cycles_per_second(&r.cpu_calibration_ticks);
    ss_progress();
    ss_activity_begin(); activity = 1;                          /* the thermal report covers the card work */
    /* The card as a block device, writing from the flush buffer. A card whose partition table gives no fence opens
     * read-only (1); the read-back modes (2, 3) and the open (4) need no more. */
    const int card = ss_card_open(flush->base, flush->bytes, &device);
    if (card < 0 || (card < 2 && mode_id != 2 && mode_id != 3 && mode_id != 4)) { r.status = E_BOUNDS; r.detail = (uint64_t)card; (void)ss_storage_diagnostic(r.diag); finish_report(); }
    scratch = flush->base; scratch_bytes = flush->bytes;
    r.au_sectors = device.au_sectors;
    if (mode_id == 4) { collect(); finish_report(); }
    uint64_t base, sectors;
    if (!mbr_partition(&base, &sectors)) { r.status = E_MBR; finish_report(); }
    uint64_t t_start = ss_counter_ticks();
    if (mode_id == 9) {
        uint64_t first = le64(m + 16), count = le64(m + 24);
        const int fresh = first || count;
        if (!fresh) r.status = (uint64_t)format_partition(base, sectors, 0);
        else if (!count || first < base || first - base > sectors || count > sectors - (first - base)) { r.status = E_EXTENT; r.detail = 1; }   /* inside the partition only */
        else { base = first; sectors = count; r.status = (uint64_t)format_partition(base, sectors, 1); }
        /* Raw writes have no filesystem proof until mount and clean unmount validate them. */
        if (r.status == OK) {
            int verified = mount(base, sectors);
            if (verified) { r.status = E_MOUNT; r.detail = (uint64_t)-verified; }
            else if ((verified = fwr_unmount(&volume))) { r.status = E_CLOSE; r.detail = (uint64_t)-verified; }
        }
        collect(); r.total_ticks = ss_counter_ticks() - t_start; finish_report();
    }
    int rc = mount(base, sectors);
    if (rc) { r.status = E_MOUNT; r.detail = (uint64_t)-rc; finish_report(); }
    if (mode_id == 2 || mode_id == 3) {                              /* read back the finished file: any size (2) or exactly FILE_BYTES (3) */
        uint64_t size = 0; int dir = 0;
        if (fwr_exists(&volume, PATH, &size, &dir) == FWR_OK) {
            r.volume_size = size;
            if (mode_id == 3 && size != FILE_BYTES) r.status = E_SIZE; else verify(PATH, size);
        }
        else r.status = E_OPEN;
        collect(); r.total_ticks = ss_counter_ticks() - t_start;
        (void)fwr_unmount(&volume);
        finish_report();
    }
    uint64_t start_off = 0;
    unsigned open_mode = FWR_O_CREATE;
    if (mode_id == 5) {                                              /* continue the file */
        uint64_t size = 0; int dir = 0;
        if (fwr_exists(&volume, PATH, &size, &dir) != FWR_OK || dir) r.status = E_OPEN;
        else {
            r.volume_size = size;
            size_t got = 0;
            if (!size || size % CHUNK || size > FILE_BYTES) r.status = E_SIZE;
            else if (fwr_read(&volume, PATH, 0, check, CHUNK, &got) || got != CHUNK) r.status = E_READ;
            else {
                stream_fill(chunk, 0, CHUNK);
                for (size_t i = 0; i < CHUNK; ++i) if (check[i] != chunk[i]) { if (!r.mismatches++) r.first_mismatch = i; }
                if (r.mismatches) r.status = E_MISMATCH;
            }
        }
        if (r.status || r.volume_size == FILE_BYTES) {             /* nothing is written: refuse, or the file is already whole */
            collect(); r.total_ticks = ss_counter_ticks() - t_start;
            (void)fwr_unmount(&volume);
            finish_report();
        }
        start_off = r.volume_size; open_mode = FWR_O_APPEND;
    }
    int d = fwr_mkdir(&volume, "/sunstone-test");
    if (d && d != FWR_EXISTS) { r.status = E_DIR; r.detail = (uint64_t)-d; finish_report(); }
    if (mode_id == 0) {                                              /* the file of an earlier run is replaced */
        rc = fwr_unlink(&volume, PATH);
        if (rc && rc != FWR_NOT_FOUND) { r.status = E_OPEN; r.detail = (uint64_t)-rc; finish_report(); }
    }
    uint64_t t0 = ss_counter_ticks();
    rc = fwr_open(&volume, &file, PATH, open_mode, FILE_BYTES, flush->base, flush->bytes);
    if (rc) { r.status = E_OPEN; r.detail = (uint64_t)-rc; finish_report(); }
    r.create_ticks = ss_counter_ticks() - t0;
    unsigned flushes = 0;
    int timed_out = 0;
    for (uint64_t off = start_off; off < FILE_BYTES; off += CHUNK) {
        uint64_t g0 = ss_counter_ticks();
        stream_fill(chunk, off, CHUNK);
        r.generate_ticks += ss_counter_ticks() - g0;
        size_t put = 0;
        while (put < CHUNK) {
            size_t k = fwr_write(&file, chunk + put, CHUNK - put);
            put += k;
            if (k == CHUNK - put + k && put == CHUNK) break;
            uint64_t f0 = ss_counter_ticks();
            int64_t fl = fwr_service(&file, 0);
            uint64_t dt = ss_counter_ticks() - f0;
            if (fl < 0) { r.status = E_WRITE; r.detail = (uint64_t)-fl; r.written_bytes = off + put; collect(); finish_report(); }
            if (fl > 0) { r.flush_ticks += dt; if (flushes < MAX_FLUSHES) flush_ticks[flushes] = (uint32_t)dt; ++flushes; }
            ss_progress();
        }
        uint64_t f0 = ss_counter_ticks();
        int64_t fl = fwr_service(&file, 0);
        uint64_t dt = ss_counter_ticks() - f0;
        if (fl < 0) { r.status = E_WRITE; r.detail = (uint64_t)-fl; r.written_bytes = off + CHUNK; collect(); finish_report(); }
        if (fl > 0) { r.flush_ticks += dt; if (flushes < MAX_FLUSHES) flush_ticks[flushes] = (uint32_t)dt; ++flushes; }
        r.written_bytes = off + CHUNK;
        ss_progress();
        if ((mode_id == 0 || mode_id == 5) && guard_expired() && off + CHUNK < FILE_BYTES) { timed_out = 1; break; }
    }
    uint64_t c0 = ss_counter_ticks();
    rc = fwr_close(&file);
    if (!rc) rc = fwr_unmount(&volume);
    r.close_ticks = ss_counter_ticks() - c0;
    if (rc) { r.status = E_CLOSE; r.detail = (uint64_t)-rc; collect(); finish_report(); }
    r.total_ticks = ss_counter_ticks() - t_start;
    if (timed_out) { r.status = E_TIMEOUT; r.detail = r.written_bytes; }
    unsigned n = flushes < MAX_FLUSHES ? flushes : MAX_FLUSHES;
    r.flushes = flushes;
    if (n) { sort32(flush_ticks, n); r.flush_p50 = flush_ticks[n / 2]; r.flush_p99 = flush_ticks[(n * 99) / 100 < n ? (n * 99) / 100 : n - 1]; r.flush_max = flush_ticks[n - 1]; }
    collect();
    finish_report();                                                /* mode 3 reads the file back in a run of its own */
}
