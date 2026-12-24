/* Host model for the storage-write test's time guard: apps/storage-write-test/main.c is compiled unchanged except for a
 * scaled-down file and guard (FILE_BYTES, GUARD_US), against a file-backed card image whose writes are slow (a fixed
 * time per write call on a virtual clock) and a stub of the OS kit; ss_card_open returns that card. The model refuses writes
 * outside the FAT copies and data area, and ss_finish stores the 512-byte result in the file named by RESULT and exits. In mode
 * 9 with a new volume in the input, it admits only that volume's boot, FSInfo, backup boot and backup FSInfo sectors, both FATs
 * and the root cluster, where the application's own fresh_boot_sector puts them (checks/storage-write-guard.py checks that geometry).
 * AU_SECTORS sets the card's allocation unit (default 256). Sector 0 reads as the image holds it when that is an MBR, else as a synthesized MBR of the arguments'
 * partition. MODE_INPUT names a file that replaces /input/mode. Usage:
 *   storage-write-guard IMAGE BASE SECTORS MODE RESULT DELAY_US */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "../apps/storage-write-test/main.c"
#include <fcntl.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static int image_fd;
static uint64_t dev_sectors, part_base, part_sectors, delay_us;
static const char *result_path;
static unsigned format_certified, format_serial, format_active;
static uint64_t region_fat1, region_fat2, region_data, region_end, region_fsinfo, region_boot = UINT64_MAX;   /* the boot sector is writable only in the format mode */
static uint64_t new_first, new_count, new_reserved, new_fatsz;   /* mode 9 with a new volume: its range, reserved sectors and FAT size */
static uint32_t model_au(void) { return getenv("AU_SECTORS") ? (uint32_t)strtoul(getenv("AU_SECTORS"), 0, 0) : 256; }

/* The model's clock is virtual: it advances only by the waits the application asks for (ss_usb_wait) and by the modeled card's
 * time per write call. Host load therefore never moves the guard relative to the writes. */
static uint64_t virtual_us;
uint64_t ss_counter_ticks(void) { return virtual_us * 24u; }                               /* 24 MHz */
int ss_main_task(unsigned priority, uint32_t stack_bytes, uint32_t affinity) { (void)priority; (void)stack_bytes; (void)affinity; return 0; }
int ss_progress_window(uint64_t window_us) { (void)window_us; return 0; }
int ss_clock_ready(void) { return 1; }
void ss_progress(void) {}
void ss_usb_wait(uint32_t us) { virtual_us += us; }
uint32_t ss_main_core(void) { return 0; }
void ss_fail(uint32_t detail) { fprintf(stderr, "ss_fail %#x\n", detail); exit(7); }
void ss_activity_begin(void) {}
void ss_activity_end(int success) { (void)success; }
void sha256_block_ce(const uint8_t b[64], uint8_t d[32]) { (void)b; (void)d; abort(); }          /* the CE path is verified in QEMU */
int ss_cpu_observations(unsigned core, struct ss_cpu_observation *o) { (void)core; memset(o, 0, sizeof *o); return 1; }
int ss_storage_diagnostic(uint64_t out[4]) { memset(out, 0, 32); return 1; }
int ss_storage_mode(uint64_t out[5]) { memset(out, 0, 40); return 1; }
int ss_storage_owner_space(uint64_t *out) { *out = 1; return 1; }
int ss_storage_pf_bank(uint64_t *out) { *out = 0; return 1; }
int ss_storage_owner_stats(struct ss_storage_owner_stats *s) { memset(s, 0, sizeof *s); s->irq_cores = s->owner_cores = s->caller_cores = 1; return 1; }
void ss_finish(const void *res, size_t bytes)
{
    if (r.mode == 9 && !r.status) assert(format_certified);           /* a format ends at a committed checkpoint */
    FILE *f = fopen(result_path, "wb");
    if (!f || fwrite(res, 1, bytes, f) != bytes) exit(5);
    fclose(f);
    exit(0);
}

static int dev_read(void *c, uint64_t s, uint32_t n, uint8_t *buf)
{
    (void)c;
    if (s == 0 && n == 1) {                                  /* the image's MBR if it holds one, else a synthesized MBR: one FAT32 LBA partition */
        if (pread(image_fd, buf, 512, 0) == 512 && buf[510] == 0x55 && buf[511] == 0xaa) return 1;
        memset(buf, 0, 512);
        uint8_t *e = buf + 446;
        e[4] = 0x0c;
        for (unsigned i = 0; i < 4; ++i) { e[8 + i] = (uint8_t)(part_base >> (8 * i)); e[12 + i] = (uint8_t)(part_sectors >> (8 * i)); }
        buf[510] = 0x55; buf[511] = 0xaa;
        return 1;
    }
    if (s + n > dev_sectors) { fprintf(stderr, "read outside device\n"); exit(3); }
    if (getenv("READ_LOG")) {                                    /* every read call: first sector and count, for the command-count check */
        FILE *log = fopen(getenv("READ_LOG"), "a");
        if (log) { fprintf(log, "%llu %u\n", (unsigned long long)s, n); fclose(log); }
    }
    return pread(image_fd, buf, (size_t)n * 512, (off_t)s * 512) == (ssize_t)n * 512;
}
static int allowed(uint64_t s)
{
    uint64_t fsz = region_fat2 - region_fat1;
    if (r.mode == 9 && new_count) {
        uint64_t o = s - new_first;
        return s >= new_first && (o <= 1 || o == 6 || o == 7 || (o >= new_reserved && o < new_reserved + 2 * new_fatsz + 32));
    }
    return (s >= region_fat1 && s < region_fat2 + fsz) || s == region_fsinfo || s == region_boot || (s >= region_data && s < region_end);
}
static int dev_write(void *c, uint64_t s, uint32_t n, const uint8_t *buf)
{
    (void)c;
    format_certified = 0;
    if (s + n > dev_sectors) { fprintf(stderr, "write outside device\n"); exit(3); }
    for (uint32_t i = 0; i < n; ++i)
        if (!allowed(s + i)) { fprintf(stderr, "model refused write to sector %llu\n", (unsigned long long)(s + i)); exit(4); }
    if (getenv("WRITE_LOG")) {                                   /* every write call: first sector and count, for the geometry check */
        FILE *log = fopen(getenv("WRITE_LOG"), "a");
        if (log) { fprintf(log, "%llu %u\n", (unsigned long long)s, n); fclose(log); }
    }
    virtual_us += delay_us;                                  /* the slow card */
    return pwrite(image_fd, buf, (size_t)n * 512, (off_t)s * 512) == (ssize_t)n * 512;
}
static int format_transaction(void *c, unsigned event, unsigned operation, uint32_t *token)
{
    (void)c;
    if (event == FWR_TX_BEGIN) {
        assert(!format_active);
        *token = format_active = ++format_serial;
        format_certified = 0;
    } else {
        assert(format_active && *token == format_active);
        format_active = 0;
        format_certified = event == FWR_TX_COMMIT && operation == FWR_OP_CHECKPOINT;
    }
    return 1;
}
static int format_write(void *c, uint64_t sector, uint32_t count, const uint8_t *data, unsigned phase, uint32_t token)
{
    assert(token == format_active && (phase == FWR_PHASE_RAW) == !format_active);
    return dev_write(c, sector, count, data);
}
static int refuse_plain_write(void *c, uint64_t sector, uint32_t count, const uint8_t *data)
{ (void)c; (void)sector; (void)count; (void)data; return 0; }
static uint8_t mode_blob[32];
static size_t mode_bytes = 32;
int ss_card_open(void *region, size_t bytes, struct fwr_device *d)
{
    (void)region; (void)bytes;
    *d = (struct fwr_device){.context = NULL, .read = dev_read, .write = dev_write, .yield = NULL, .sectors = dev_sectors,
                             .au_sectors = model_au(), .max_write_sectors = 256};
    if (r.mode == 9) { d->write = refuse_plain_write; d->transaction = format_transaction; d->write_classified = format_write; }
    return 2;
}
int ss_file_open(const char *path, unsigned flags) { return strcmp(path, "/input/mode") || flags != SS_FILE_READ ? -1 : 3; }
long ss_file_read(int fd, uint64_t offset, void *data, size_t n)
{
    if (fd != 3 || offset > mode_bytes) return -1;
    size_t k = mode_bytes - offset < n ? mode_bytes - offset : n;
    memcpy(data, mode_blob + offset, k);
    return (long)k;
}
int ss_file_close(int fd) { return fd == 3 ? 0 : -1; }

/* MODE_INPUT names a file that replaces /input/mode. */
static size_t load(const char *name, uint8_t *to, size_t limit, size_t otherwise)
{
    const char *path = getenv(name);
    if (!path) return otherwise;
    FILE *f = fopen(path, "rb");
    if (!f) exit(2);
    size_t n = fread(to, 1, limit, f);
    if (!feof(f) && fgetc(f) != EOF) exit(2);
    fclose(f);
    return n;
}
static uint8_t flush_buffer[16 << 20] __attribute__((aligned(64)));
/* The OS's memory: the application takes its flush buffer, which this program backs with a static one. */
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{
    if (bytes != sizeof flush_buffer || access != (SS_MEMORY_READ | SS_MEMORY_WRITE)) return SS_MEMORY_INVALID;
    *base = flush_buffer;
    return SS_MEMORY_OK;
}

int main(int argc, char **argv)
{
    if (argc != 7) return 2;
    image_fd = open(argv[1], O_RDWR);
    if (image_fd < 0) return 2;
    part_base = strtoull(argv[2], 0, 0); part_sectors = strtoull(argv[3], 0, 0);
    dev_sectors = (uint64_t)lseek(image_fd, 0, SEEK_END) / 512;
    mode_blob[0] = (uint8_t)atoi(argv[4]);
    mode_bytes = load("MODE_INPUT", mode_blob, sizeof mode_blob, mode_bytes);
    if (mode_blob[0] == 9 && mode_bytes >= 32) {
        for (unsigned i = 0; i < 8; ++i) { new_first |= (uint64_t)mode_blob[16 + i] << (8 * i); new_count |= (uint64_t)mode_blob[24 + i] << (8 * i); }
        uint8_t boot[512];
        if (!fresh_boot_sector(boot, new_first, new_count, model_au())) { new_reserved = boot[14] | boot[15] << 8; new_fatsz = le32(boot + 36); }
    }
    result_path = argv[5]; delay_us = strtoull(argv[6], 0, 0);
    uint8_t b[512];
    if (pread(image_fd, b, 512, (off_t)part_base * 512) != 512) return 2;
    uint32_t reserved = b[14] | b[15] << 8, fats = b[16], fsz = b[36] | b[37] << 8 | b[38] << 16 | (uint32_t)b[39] << 24;
    uint32_t info = b[48] | b[49] << 8;
    region_fat1 = part_base + reserved; region_fat2 = region_fat1 + fsz;
    region_fsinfo = info ? part_base + info : UINT64_MAX;
    if (mode_blob[0] == 9) region_boot = part_base;
    region_data = part_base + reserved + (uint64_t)fats * fsz; region_end = part_base + part_sectors;
    storage_write_main();
    return 6;
}
