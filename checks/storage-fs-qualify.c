/* Host card model for the qualification steps of the storage service's file calls (apps/storage-fs-test/qualify.c). The card is a
 * RAM copy of a mkfs.fat image behind the block-device interface of the FAT32 service, and the file calls are the OS volume
 * adapter's mapping onto the SDK file service (storage-file-calls.h). A model write persists its sectors in ascending order
 * and refuses any sector outside the FAT copies, FSInfo and the data area. Commands (see checks/storage-fs-qualify.py):
 *   functional IMAGE BASE SECTORS AU OUT   the functional pass and three scaled throughput steps; writes the final image to OUT
 *   sweep IMAGE BASE SECTORS AU CAP SYNC STEP DUMPS...
 *                                          the power-loss writer cut after every STEP-th sector write (CAP bytes, an fsync every SYNC bytes),
 *                                          then a fresh mount that recovers, and the check; DUMPS are the cut sector counts whose
 *                                          recovered image is written to <IMAGE>.<count> before the check removes its files */
#define _FILE_OFFSET_BITS 64
#include "qualify.h"
#include "sunstone_fs.h"
#include "storage-file-calls.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *card, *snapshot;
static uint64_t card_bytes, sector_writes, cut_at = UINT64_MAX, region_fat1, region_fsinfo, region_end, part_base;
static int cut_hit;

static size_t allocations_before_failure = SIZE_MAX;
static int allocation_fails(void)
{
    if (allocations_before_failure == SIZE_MAX) return 0;
    if (allocations_before_failure) { --allocations_before_failure; return 0; }
    allocations_before_failure = SIZE_MAX;
    return 1;
}
void *__real_calloc(size_t, size_t);
void *__real_malloc(size_t);
void *__real_realloc(void *, size_t);
void *__wrap_calloc(size_t n, size_t bytes) { return allocation_fails() ? NULL : __real_calloc(n, bytes); }
void *__wrap_malloc(size_t bytes) { return allocation_fails() ? NULL : __real_malloc(bytes); }
void *__wrap_realloc(void *ptr, size_t bytes) { return allocation_fails() ? NULL : __real_realloc(ptr, bytes); }

/* Write-behind: write_start only queues the run; the sectors reach the card, in ascending order, when write_status finishes it, from the
 * buffer as it is then, so a service that moved or reused the buffer early writes wrong bytes, and any other device call while the
 * run is queued is refused. A poll without wait reports it still running twice before it finishes. */
static struct { int active; uint64_t sector; uint32_t count; const uint8_t *buffer; unsigned polls; } run;
static unsigned runs_started, runs_polled_busy, device_reads;
static void refuse_busy(const char *call) { if (run.active) { fprintf(stderr, "%s while a write-behind run is under way\n", call); exit(5); } }
static int dev_write(void *c, uint64_t s, uint32_t n, const uint8_t *buf);
static int write_start(void *c, uint64_t sector, uint32_t count, const uint8_t *buffer, uint32_t token)
{
    (void)c; (void)token;
    if (run.active) { fprintf(stderr, "a second write-behind run\n"); exit(5); }
    run.active = 1; run.sector = sector; run.count = count; run.buffer = buffer; run.polls = 0; ++runs_started;
    return 1;
}
static int write_status(void *c, int wait)
{
    if (!run.active) return -1;
    if (!wait && run.polls++ < 2) { ++runs_polled_busy; return 0; }
    run.active = 0;
    uint32_t done = 0;
    while (done < run.count) {                       /* pieces of at most 256 sectors, as the owner writes them */
        uint32_t n = 256 - (uint32_t)((run.sector + done) % 256);
        if (n > run.count - done) n = run.count - done;
        if (!dev_write(c, run.sector + done, n, run.buffer + (size_t)done * 512)) return -1;
        done += n;
    }
    return 1;
}

static int dev_read(void *c, uint64_t s, uint32_t n, uint8_t *buf)
{
    (void)c;
    refuse_busy("read");
    ++device_reads;
    if ((s + n) * 512 > card_bytes) { fprintf(stderr, "read outside the card\n"); exit(3); }
    memcpy(buf, card + s * 512, (size_t)n * 512);
    return 1;
}
static int dev_write(void *c, uint64_t s, uint32_t n, const uint8_t *buf)
{
    (void)c;
    refuse_busy("write");
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t at = s + i;
        if (at * 512 >= card_bytes || !(at == region_fsinfo || (at >= region_fat1 && at < region_end))) { fprintf(stderr, "model refused write to sector %llu\n", (unsigned long long)at); exit(4); }
        if (sector_writes >= cut_at) { cut_hit = 1; return 0; }
        memcpy(card + at * 512, buf + (size_t)i * 512, 512);
        ++sector_writes;
    }
    return 1;
}

#define POOL_FILES 2u                /* the two concurrent writers in the interruption workload */
#define BUFFER (256u << 10)           /* smaller than the board's 8 MiB: two allocation units of the model card, and the flush unit follows the buffer */
static uint8_t cluster_buf[65536] __attribute__((aligned(64)));
static uint8_t window[2 * FWR_FAT_WINDOW_SECTORS * 512] __attribute__((aligned(64)));
static uint8_t bitmap[1 << 20];
static uint8_t pool[POOL_FILES * BUFFER] __attribute__((aligned(64)));
static uint8_t scratch[4u << 20] __attribute__((aligned(64)));
static struct fwr_volume volume;
static struct ss_fs fs;
static uint32_t au_sectors;
static uint64_t part_sectors;
static int limits_mode;

static int mount_volume(void)
{
    struct fwr_config c = {0};
    c.device = (struct fwr_device){.read = dev_read, .write = dev_write, .write_start = write_start, .write_status = write_status, .sectors = card_bytes / 512, .au_sectors = au_sectors};
    c.base = part_base; c.sectors = part_sectors;
    c.cluster_buffer = cluster_buf; c.cluster_buffer_bytes = sizeof cluster_buf; c.fat_window = window;
    c.recovery_bitmap = bitmap; c.recovery_bitmap_bytes = sizeof bitmap;
    if (getenv("SFQ_MAP")) c.grow_bytes = 64u << 20;     /* the board application's step, on a volume large enough for it */
    if (limits_mode) c.grow_bytes = SFQ_LIMIT_BYTES;
    int rc = fwr_mount(&volume, &c);
    storage_file_volume = &fs;
    return rc ? rc : ss_fs_init_files(&fs, &volume, pool, BUFFER, POOL_FILES);
}
static int remount(void *x) { (void)x; int rc = fwr_unmount(&volume); return rc ? rc : mount_volume(); }
#include <time.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
static uint64_t model_ticks(void)
{
    static uint64_t t; static int real = -1;
    if (real < 0) real = getenv("SFQ_REAL_TIME") != NULL;
    if (!real) return t += 24;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec) * 24 / 1000;
}
static void progress(void) {}

static void load(const char *path, uint64_t base, uint64_t sectors, uint32_t au)
{
    if (getenv("SFQ_MAP")) {                          /* a large sparse image, mapped privately: no snapshot, so no sweep */
        int fd = open(path, O_RDONLY);
        assert(fd >= 0);
        card_bytes = (uint64_t)lseek(fd, 0, SEEK_END);
        card = mmap(NULL, card_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE, fd, 0);
        assert(card != MAP_FAILED);
        snapshot = NULL;
    } else {
    FILE *f = fopen(path, "rb");
    assert(f);
    fseek(f, 0, SEEK_END); card_bytes = (uint64_t)ftell(f); fseek(f, 0, SEEK_SET);
    card = malloc(card_bytes); snapshot = malloc(card_bytes);
    assert(card && snapshot && fread(card, 1, card_bytes, f) == card_bytes);
    fclose(f);
    memcpy(snapshot, card, card_bytes);
    }
    part_base = base; part_sectors = sectors; au_sectors = au;
    const uint8_t *b = card + base * 512;
    uint32_t reserved = b[14] | b[15] << 8, total = b[32] | b[33] << 8 | b[34] << 16 | (uint32_t)b[35] << 24, info = b[48] | b[49] << 8;
    region_fat1 = base + reserved; region_fsinfo = info ? base + info : UINT64_MAX; region_end = base + total;
}
static void dump(const char *path)
{
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(card, 1, card_bytes, f) == card_bytes);
    fclose(f);
}
static struct sfq_env env(void)
{
    return (struct sfq_env){.ticks = model_ticks, .progress = progress, .remount = remount, .buffer = scratch, .buffer_bytes = sizeof scratch};
}

static int cmd_limits(const char *out)
{
    union { struct sfq_result result; uint8_t payload[SFQ_RESULT_BYTES]; } report = {0};
    struct sfq_result *r = &report.result;
    r->tag = UINT64_C(0x5346515445535421);
    r->mode = 4;
    struct sfq_env e = env();
    limits_mode = 1;
    assert(mount_volume() == 0);
    int rc = sfq_limits(&e, &r->limits);
    if (rc) r->status = 0x22;
    uint64_t size = 0;
    int directory = 0;
    assert(ss_file_stat("/sdk-limit-check", &size, &directory) == 0 && directory);    /* the directories stay for the next run */
    assert(!fs.files && !fs.writers && !volume.files);
    assert(fwr_unmount(&volume) == 0);
    FILE *f = fopen(out, "wb");
    assert(f && fwrite(report.payload, 1, sizeof report.payload, f) == sizeof report.payload);
    fclose(f);
    free(snapshot);
    free(card);
    return 0;
}

static void check_file_limits(void)
{
    static const char component[] = "/logging-directory-abcdefghijklmnopqrstuvwxyz-0123456789";
    enum { DEPTH = 5, READERS = 12 };
    char path[DEPTH * (sizeof component - 1) + sizeof "/test.bin"];
    char *leaf = path;
    for (unsigned i = 0; i < DEPTH; ++i) {
        memcpy(leaf, component, sizeof component);
        assert(ss_mkdir(&fs, path) == 0);
        leaf += sizeof component - 1;
    }
    assert(leaf - path > 260);
    strcpy(leaf, "/test.bin");
    int fd = ss_open(&fs, path, SS_O_WRONLY | SS_O_CREAT);
    assert(fd == 3);
    assert(ss_write(&fs, fd, "test", 4) == 4);
    assert(ss_close(&fs, fd) == 0);

    for (size_t i = 0; i < 2; ++i) {
        allocations_before_failure = i;
        assert(ss_open(&fs, path, SS_O_RDONLY) == -ENOMEM);
        assert(!fs.files && !fs.open_files && !volume.files);
    }
    int readers[READERS];
    for (unsigned i = 0; i < READERS; ++i) {
        readers[i] = ss_open(&fs, path, SS_O_RDONLY);
        assert(readers[i] == (int)i + 3);
    }
    assert(ss_close(&fs, readers[4]) == 0);
    assert(ss_open(&fs, path, SS_O_RDONLY) == readers[4]);

    int writers[POOL_FILES + 1];
    for (unsigned i = 0; i < POOL_FILES + 1; ++i) {
        char name[] = "/data0.bin";
        name[5] += (char)i;
        if (i == POOL_FILES) {
            allocations_before_failure = 1;      /* descriptor allocation succeeds and the heap buffer fails */
            assert(ss_open(&fs, name, SS_O_WRONLY | SS_O_CREAT) == -ENOMEM);
        }
        writers[i] = ss_open(&fs, name, SS_O_WRONLY | SS_O_CREAT);
        assert(writers[i] == (int)i + READERS + 3);
        if (i < POOL_FILES) assert(volume.files->buffer == pool + i * BUFFER);
        assert(ss_posix_fallocate(&fs, writers[i], UINT32_MAX - 10, UINT64_MAX - 4) == -EFBIG);
        assert(ss_write(&fs, writers[i], name, sizeof name) == sizeof name);
    }
    for (unsigned i = 0; i < POOL_FILES + 1; ++i) assert(ss_close(&fs, writers[i]) == 0);
    for (unsigned i = 0; i < READERS; ++i) {
        char data[4];
        assert(ss_read(&fs, readers[i], data, sizeof data) == sizeof data);
        assert(memcmp(data, "test", sizeof data) == 0);
        assert(ss_close(&fs, readers[i]) == 0);
    }
    assert(!fs.files && !fs.writers && !volume.files);
}

static void expect_file(const char *path, const uint8_t *expected, size_t bytes)
{
    uint8_t *actual = scratch + sizeof scratch / 2;
    size_t got = 0;
    assert(bytes < sizeof scratch / 2);
    assert(fwr_read(&volume, path, 0, actual, bytes + 1, &got) == FWR_OK);
    assert(got == bytes && memcmp(actual, expected, bytes) == 0);
}

/* A writer outside the pool takes a buffer in proportion to what the file buffers, and the bytes are the stream however the
 * buffer moved: from a file that starts inside a sector (so the ring wraps at an offset), across every doubling up to the
 * largest size, and when a growth cannot allocate. */
static void check_growth(void)
{
    uint8_t *data = scratch;
    const size_t total = 3 * BUFFER + 4321, first = 700;
    for (size_t i = 0; i < total + first; ++i) data[i] = (uint8_t)(i * 131 + i / 251);
    assert(!fs.writer_bytes);
    int pooled[POOL_FILES];
    for (unsigned i = 0; i < POOL_FILES; ++i) {
        char name[] = "/pool0.bin";
        name[5] += (char)i;
        pooled[i] = ss_open(&fs, name, SS_O_WRONLY | SS_O_CREAT);
        assert(pooled[i] >= 0);
    }
    assert(fs.writer_bytes == POOL_FILES * BUFFER);
    const size_t held = fs.writer_bytes;
    /* A small file takes a small buffer. */
    int fd = ss_open(&fs, "/grown.bin", SS_O_WRONLY | SS_O_CREAT);
    assert(fd >= 0 && volume.files->capacity == SS_FS_FIRST_BUFFER && fs.writer_bytes == held + SS_FS_FIRST_BUFFER);
    assert(ss_write(&fs, fd, data, first) == (ssize_t)first && volume.files->capacity == SS_FS_FIRST_BUFFER);
    assert(ss_close(&fs, fd) == 0 && fs.writer_bytes == held);
    expect_file("/grown.bin", data, first);
    /* It continues from inside a sector, in writes that make the buffer double at each size, up to the largest. */
    fd = ss_open(&fs, "/grown.bin", SS_O_WRONLY | SS_O_APPEND);
    assert(fd >= 0 && volume.files->capacity == SS_FS_FIRST_BUFFER);
    static const size_t step[] = {1000, 2500, 5000, 11000, 33000, 70000, 140000, 1};
    size_t done = first;
    size_t last = volume.files->capacity;
    for (unsigned i = 0; done < total; i = (i + 1) % (sizeof step / sizeof step[0])) {
        size_t n = step[i] < total - done ? step[i] : total - done;
        assert(ss_write(&fs, fd, data + done, n) == (ssize_t)n);
        done += n;
        const size_t cap = volume.files->capacity;
        assert(cap >= last && cap <= BUFFER && fs.writer_bytes == held + cap);
        last = cap;
    }
    assert(last == BUFFER);
    assert(ss_close(&fs, fd) == 0 && fs.writer_bytes == held);
    expect_file("/grown.bin", data, total);
    /* A growth that cannot allocate leaves the buffer as it is; the file is the same stream, flushed in smaller pieces. */
    fd = ss_open(&fs, "/starved.bin", SS_O_WRONLY | SS_O_CREAT);
    assert(fd >= 0);
    allocations_before_failure = 0;
    assert(ss_write(&fs, fd, data, total) == (ssize_t)total);
    assert(volume.files->capacity == SS_FS_FIRST_BUFFER && allocations_before_failure == SIZE_MAX);
    assert(ss_close(&fs, fd) == 0);
    expect_file("/starved.bin", data, total);
    for (unsigned i = 0; i < POOL_FILES; ++i) assert(ss_close(&fs, pooled[i]) == 0);
    assert(!fs.writer_bytes);
    assert(ss_unlink(&fs, "/grown.bin") == 0 && ss_unlink(&fs, "/starved.bin") == 0);
}

/* Start the second flight before a producer write wraps, then consume the flight from the retained pointer.
 * A one-sector wrap offset also forces a short flight or a split synchronous flush. */
static void check_ring(int force)
{
    const char *path = "/ring.bin";
    const size_t unit = volume.au * FWR_SECTOR;
    const size_t capacity = 2 * unit + FWR_SECTOR;
    const size_t full = 3 * unit + FWR_SECTOR;
    const size_t final = capacity + FWR_SECTOR + 17;
    assert(capacity <= sizeof pool && full + 150 < sizeof scratch / 2);
    sfq_fill(scratch, 19, 0, full + 150);
    struct fwr_file f;
    assert(fwr_open(&volume, &f, path, FWR_O_CREATE, 4 * unit, pool, capacity) == FWR_OK);
    assert(fwr_write(&f, scratch, unit) == unit);
    assert(fwr_service(&f, 0) == 0 && run.active && run.count == volume.au);
    assert(fwr_wait(&f) == FWR_OK && f.written_to == unit);
    assert(fwr_write(&f, scratch + unit, unit) == unit);
    assert(fwr_service(&f, 0) == 0 && run.active && run.buffer == pool + unit);
    assert(fwr_write(&f, scratch + 2 * unit, unit + FWR_SECTOR) == unit + FWR_SECTOR);
    assert(fwr_write(&f, scratch + full, 1) == 0);
    assert(fwr_service(&f, 0) == 0 && run.active && f.written_to == unit);
    /* Patch across the running write and the wrapped, buffered tail. */
    memset(scratch + 2 * unit - 1, 0x87, FWR_SECTOR + 3);
    assert(!fwr_overwrite(&f, 2 * unit - 1, scratch + 2 * unit - 1, FWR_SECTOR + 3));
    assert(!run.active && f.written_to == 2 * unit && !f.has_entry);
    assert(!fwr_read_open(&f, 2 * unit - 1, scratch + full, 2));
    assert(scratch[full] == 0x87 && scratch[full + 1] == 0x87);
    if (force) {
        assert(fwr_service(&f, 1) == (int64_t)unit);
    } else {
        assert(fwr_service(&f, 0) == 0 && run.active && run.count == 1);
        assert(run.buffer == pool + 2 * unit);
        assert(fwr_wait(&f) == FWR_OK && f.written_to == capacity);
    }
    assert(fwr_write(&f, scratch + full, 137) == 137 && fwr_sync(&f) == FWR_OK);
    assert(fwr_write(&f, scratch + full + 137, 13) == 13 && fwr_close(&f) == FWR_OK);
    expect_file(path, scratch, full + 150);

    memset(pool, 0xff, capacity);
    assert(fwr_open(&volume, &f, path, FWR_O_APPEND, 0, pool, capacity) == FWR_OK);
    assert(fwr_truncate(&f, final) == FWR_OK);
    assert(fwr_write(&f, scratch + final, 5) == 5 && fwr_sync(&f) == FWR_OK);
    assert(fwr_close(&f) == FWR_OK);
    expect_file(path, scratch, final + 5);

    memset(pool, 0xff, capacity);
    assert(fwr_open(&volume, &f, path, FWR_O_APPEND, 0, pool, capacity) == FWR_OK);
    assert(fwr_write(&f, scratch, unit) == unit && fwr_sync(&f) == FWR_OK);
    memcpy(scratch + final + 5, scratch, unit);
    expect_file(path, scratch, final + 5 + unit);

    assert(fwr_write(&f, scratch, unit) == unit);
    assert(fwr_service(&f, 0) == 0 && run.active);
    cut_at = sector_writes;
    assert(fwr_wait(&f) == FWR_IO && !run.active && f.written_to == final + 5 + unit);
    cut_at = UINT64_MAX;
    assert(fwr_close(&f) == FWR_FAILED);
    expect_file(path, scratch, final + 5 + unit);
    assert(fwr_unlink(&volume, path) == FWR_OK);
}

/* A sync while the file's own write-behind run is in flight: the owner's transaction settles the run before its own device
 * calls (fat32_rw.c transaction_enter). The application's file calls have no fsync and a close settles first, so the
 * qualification steps no longer meet this; on the board the storage service's own sync (SSH and the shell) still can. */
static void check_sync_in_flight(void)
{
    const size_t unit = volume.au * FWR_SECTOR;
    assert(2 * unit <= sizeof pool && unit + 100 < sizeof scratch / 2);
    sfq_fill(scratch, 23, 0, unit + 100);
    struct fwr_file f;
    assert(fwr_open(&volume, &f, "/flight.bin", FWR_O_CREATE, 2 * unit, pool, 2 * unit) == FWR_OK);
    assert(fwr_write(&f, scratch, unit) == unit);
    assert(fwr_service(&f, 0) == 0 && run.active);
    assert(fwr_write(&f, scratch + unit, 100) == 100);
    assert(fwr_sync(&f) == FWR_OK && !run.active);
    assert(fwr_close(&f) == FWR_OK);
    expect_file("/flight.bin", scratch, unit + 100);
    assert(fwr_unlink(&volume, "/flight.bin") == FWR_OK);
}

static int cmd_functional(const char *out)
{
    static struct sfq_result result;
    struct sfq_result *r = &result;
    struct sfq_env e = env();
    assert(mount_volume() == 0);
    sfq_functional(&e, r);
    printf("functional step=%llu errno=%llu bytes=%llu remounts=%llu\n", (unsigned long long)r->func_step, (unsigned long long)r->func_errno,
           (unsigned long long)r->func_bytes, (unsigned long long)r->func_remounts);
    printf("hash "); for (unsigned i = 0; i < 32; ++i) printf("%02x", r->func_hash[i]);
    printf("\nrepl "); for (unsigned i = 0; i < 32; ++i) printf("%02x", r->func_repl_hash[i]); puts("");
    static const struct { uint64_t request, total; } plan[SFQ_RATES] = {{4096, 1u << 20}, {65536, 2u << 20}, {1u << 20, 4u << 20}};
    for (unsigned i = 0; i < SFQ_RATES; ++i) {
        sfq_rate(&e, r, i, plan[i].request, plan[i].total);
        printf("rate %u status=%llu mismatches=%llu requests=%llu p50us=%.1f p99us=%.1f maxus=%.1f\n", i, (unsigned long long)r->rate[i].status,
               (unsigned long long)r->rate[i].mismatches, (unsigned long long)r->rate[i].requests, r->rate[i].p50 / 24.0, r->rate[i].p99 / 24.0, r->rate[i].max / 24.0);
    }
    for (unsigned i = 0; i < SFQ_RATES; ++i) {
        sfq_paced(&e, r, i, plan[i].request, plan[i].total, 4000);
        printf("paced %u status=%llu mismatches=%llu requests=%llu p50us=%.1f p99us=%.1f maxus=%.1f\n", i, (unsigned long long)r->paced[i].status,
               (unsigned long long)r->paced[i].mismatches, (unsigned long long)r->paced[i].requests, r->paced[i].p50 / 24.0, r->paced[i].p99 / 24.0, r->paced[i].max / 24.0);
    }
    check_file_limits();
    check_growth();
    if (volume.align_ok) {
        check_ring(0);
        check_ring(1);
        check_sync_in_flight();
    }
    assert(fwr_unmount(&volume) == 0);
    printf("runs started=%u busy_polls=%u reads=%u data_start_mod_spc=%llu align_ok=%u\n", runs_started, runs_polled_busy, device_reads, (unsigned long long)(volume.data_start % volume.spc), volume.align_ok);
    dump(out);
    return 0;
}

/* The fixture uses one process for repeated power cuts. Release descriptor memory
 * with the media frozen at the cut before remounting it. */
static void release_cut_files(void)
{
    cut_at = sector_writes;
    run.active = 0;
    for (size_t i = fs.file_slots; i > 0; --i) (void)ss_close(&fs, (int)(i - 1) + 3);
    assert(sector_writes == cut_at);
    cut_at = UINT64_MAX;
    cut_hit = 0;
}

static int cmd_sweep(const char *image, uint64_t cap, uint64_t sync, uint64_t step, int ndumps, char **dumps)
{
    static struct sfq_result result;
    struct sfq_result *r = &result;
    struct sfq_env e = env();
    /* without a cut: the number of sector writes the writer makes in all */
    assert(mount_volume() == 0);
    assert(sfq_cut_writer(&e, cap, sync) == 0);                    /* its two files stay open, as on the board */
    const uint64_t total = sector_writes;
    release_cut_files();
    unsigned trials = 0, evidenced = 0, early = 0, lost = 0, bad = 0, torn = 0, recovered = 0;
    for (uint64_t k = 1; k < total; k += step) {
        memcpy(card, snapshot, card_bytes);
        sector_writes = 0; cut_at = UINT64_MAX; cut_hit = 0; run.active = 0;     /* a power cycle forgets the run */
        assert(mount_volume() == 0);
        cut_at = k;
        int rc = sfq_cut_writer(&e, cap, sync);
        assert(rc != 0 && cut_hit);                                   /* the writer must have been in the cut */
        release_cut_files();
        /* the next power-on: a fresh mount recovers a dirty volume */
        int mrc = mount_volume();
        if (mrc) { printf("trial cut=%llu mount_failed=%d\n", (unsigned long long)k, mrc); ++bad; ++trials; continue; }
        recovered += volume.wear.recoveries ? 1 : 0;
        for (int i = 0; i < ndumps; ++i)
            if ((uint64_t)strtoull(dumps[i], NULL, 10) == k) {
                char path[512];
                struct fwr_volume saved = volume;
                (void)saved;
                snprintf(path, sizeof path, "%s.%llu", image, (unsigned long long)k);
                /* the recovered volume as the next mount leaves it: unmount, dump, mount again */
                assert(fwr_unmount(&volume) == 0); dump(path); assert(mount_volume() == 0);
            }
        memset(r, 0, sizeof *r);
        sfq_cut_check(&e, r);
        ++trials;
        if (r->status == 0 && r->cut_post_write) ++evidenced;
        else if (r->status == 0x10 || r->status == 0x11) ++early;                   /* cut before the first marker: nothing was promised */
        else if (r->status == 0x12) { ++lost; printf("trial cut=%llu LOST marker=%llu size=%llu\n", (unsigned long long)k, (unsigned long long)r->cut_marker, (unsigned long long)r->cut_size); }
        else if (r->status == 0x13 || r->status == 0x14) { ++torn; printf("trial cut=%llu status=%llu\n", (unsigned long long)k, (unsigned long long)r->status); }
        else { ++bad; printf("trial cut=%llu status=%llu\n", (unsigned long long)k, (unsigned long long)r->status); }
        assert(fwr_unmount(&volume) == 0);
    }
    printf("sweep total_writes=%llu trials=%u evidenced=%u early=%u recovered=%u lost=%u torn=%u bad=%u\n", (unsigned long long)total, trials, evidenced, early, recovered, lost, torn, bad);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 7 && !strcmp(argv[1], "limits")) {
        load(argv[2], strtoull(argv[3], 0, 10), strtoull(argv[4], 0, 10), (uint32_t)strtoul(argv[5], 0, 10));
        return cmd_limits(argv[6]);
    }
    if (argc >= 7 && !strcmp(argv[1], "functional")) {
        load(argv[2], strtoull(argv[3], 0, 10), strtoull(argv[4], 0, 10), (uint32_t)strtoul(argv[5], 0, 10));
        return cmd_functional(argv[6]);
    }
    if (argc >= 9 && !strcmp(argv[1], "sweep")) {
        load(argv[2], strtoull(argv[3], 0, 10), strtoull(argv[4], 0, 10), (uint32_t)strtoul(argv[5], 0, 10));
        return cmd_sweep(argv[2], strtoull(argv[6], 0, 10), strtoull(argv[7], 0, 10), strtoull(argv[8], 0, 10), argc - 9, argv + 9);
    }
    fprintf(stderr, "usage\n");
    return 2;
}
