/* Host model for the FAT32 write service: a file-backed card with a write log and an independent
 * write guard. Commands (see checks/fat32-rw.py):
 *   session IMAGE BASE SECTORS LOG AU SIZE                create, write SIZE bytes, sync, close and unmount one file, logging every sector write
 *   recover IMAGE BASE SECTORS AU [LOG [CUT]]             mount (recovering), unmount; optional log and cut
 *   serve IMAGE BASE SECTORS AU                           the same recovery, repeatedly, on one open image: reads
 *                                                         "recover [LOG [CUT]]" and "undo" lines from standard input
 *   accounting IMAGE BASE SECTORS AU                      small appends become allocation-unit writes
 *   guard IMAGE BASE SECTORS AU                           the write guard at every region boundary */
#define _FILE_OFFSET_BITS 64
#include "fat32_rw.h"
#include "sunstone_fs.h"
#include <errno.h>
#include <sys/stat.h>
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int image_fd = -1;
static FILE *wlog;
static uint64_t sector_writes;          /* sectors written so far */
static uint64_t cut_sector = UINT64_MAX;
static uint64_t cut_at = UINT64_MAX;    /* writes beyond this many sectors are lost and fail */
static int cut_hit;
static uint64_t dev_sectors, region_fat1, region_fat2, region_fsinfo, region_data, region_end, part_base;
static unsigned yields, writes_without_yield;
static uint32_t call_id;
static int expect_yield;
static uint64_t call_log[1 << 17][2]; static unsigned calls;
static int log_calls;
static uint32_t data_reads[16];
static size_t data_read_count;
static int log_data_reads;
/* serve mode: the sectors a recovery changed, with their earlier contents, so that "undo" restores the image. */
#define UNDO_MAX 8192
static uint64_t undo_sector[UNDO_MAX];
static uint8_t (*undo_data)[512];
static unsigned undo_count;
static int undo_on;

/* The model parses the boot sector itself and refuses any write outside the FAT copies, the
 * FSInfo sector and the data area, whatever the service decides. */
static void model_regions(void)
{
    uint8_t b[512];
    assert(pread(image_fd, b, 512, (off_t)part_base * 512) == 512);
    uint32_t reserved = b[14] | b[15] << 8, fats = b[16], fsz = b[36] | b[37] << 8 | b[38] << 16 | (uint32_t)b[39] << 24;
    uint32_t total = b[32] | b[33] << 8 | b[34] << 16 | (uint32_t)b[35] << 24, info = b[48] | b[49] << 8;
    region_fat1 = part_base + reserved; region_fat2 = region_fat1 + fsz;
    region_fsinfo = info ? part_base + info : UINT64_MAX;
    region_data = part_base + reserved + (uint64_t)fats * fsz; region_end = part_base + total;
}

static int dev_read(void *c, uint64_t s, uint32_t n, uint8_t *buf)
{
    (void)c;
    if (s + n > dev_sectors) { fprintf(stderr, "read outside device\n"); exit(3); }
    if (log_data_reads && s >= region_data) {
        assert(data_read_count < sizeof data_reads / sizeof data_reads[0]);
        data_reads[data_read_count++] = n;
    }
    return pread(image_fd, buf, (size_t)n * 512, (off_t)s * 512) == (ssize_t)n * 512;
}

static int allowed(uint64_t s)
{
    return (s >= region_fat1 && s < region_fat1 + (region_fat2 - region_fat1)) ||
           (s >= region_fat2 && s < region_fat2 + (region_fat2 - region_fat1)) ||
           s == region_fsinfo || (s >= region_data && s < region_end);
}

static int dev_write(void *c, uint64_t s, uint32_t n, const uint8_t *buf)
{
    (void)c;
    if (expect_yield && !yields) ++writes_without_yield;
    yields = 0; ++call_id;
    if (s + n > dev_sectors) { fprintf(stderr, "write outside device\n"); exit(3); }
    if (log_calls && calls < (1u << 17)) { call_log[calls][0] = s; call_log[calls][1] = n; ++calls; }
    for (uint32_t i = 0; i < n; ++i) {
        if (!allowed(s + i)) { fprintf(stderr, "model refused write to sector %llu\n", (unsigned long long)(s + i)); exit(4); }
        if (sector_writes >= cut_at || s + i == cut_sector) { cut_hit = 1; return 0; }
        if (wlog) {
            uint64_t sec = s + i, head = (uint64_t)call_id << 32;
            fwrite(&sec, 8, 1, wlog); fwrite(&head, 8, 1, wlog);
            fwrite(buf + (size_t)i * 512, 512, 1, wlog);
        }
        if (undo_on) {
            unsigned j = 0;
            while (j < undo_count && undo_sector[j] != s + i) ++j;
            if (j == undo_count) {
                assert(undo_count < UNDO_MAX);
                assert(pread(image_fd, undo_data[j], 512, (off_t)(s + i) * 512) == 512);
                undo_sector[undo_count++] = s + i;
            }
        }
        assert(pwrite(image_fd, buf + (size_t)i * 512, 512, (off_t)(s + i) * 512) == 512);
        ++sector_writes;
    }
    return 1;
}
static void dev_yield(void *c) { (void)c; ++yields; }

static uint8_t cluster_buf[65536] __attribute__((aligned(64)));
static uint8_t window[2 * FWR_FAT_WINDOW_SECTORS * 512] __attribute__((aligned(64)));
static uint8_t *bitmap;

static struct fwr_config make_config(uint64_t base, uint64_t sectors, uint32_t au, uint32_t maxw)
{
    struct fwr_config c = {0};
    c.device = (struct fwr_device){.read = dev_read, .write = dev_write, .yield = dev_yield, .sectors = dev_sectors,
                                   .au_sectors = au, .max_write_sectors = maxw};
    c.base = base; c.sectors = sectors;
    c.cluster_buffer = cluster_buf; c.cluster_buffer_bytes = sizeof cluster_buf; c.fat_window = window;
    bitmap = calloc(1, 1 << 20);
    c.recovery_bitmap = bitmap; c.recovery_bitmap_bytes = 1 << 20;
    return c;
}

static uint8_t stream_byte(uint64_t seed, uint64_t i)
{
    uint64_t x = (i >> 3) + seed * 0x9e3779b97f4a7c15ull;
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull; x ^= x >> 27; x *= 0x94d049bb133111ebull; x ^= x >> 31;
    return (uint8_t)(x >> (8 * (i & 7)));
}
static void stream_fill(uint8_t *p, uint64_t seed, uint64_t offset, size_t n)
{ for (size_t i = 0; i < n; ++i) p[i] = stream_byte(seed, offset + i); }

#define CHECK(x) do { int r_ = (x); if (r_ < 0 && !cut_hit) { fprintf(stderr, "%s:%d: %s = %d\n", __FILE__, __LINE__, #x, r_); exit(2); } \
                      if (r_ < 0) return 1; } while (0)

static int write_all(struct fwr_file *f, uint64_t seed, uint64_t offset, uint64_t n, size_t chunk)
{
    uint8_t buf[70000];
    while (n) {
        size_t m = n < chunk ? (size_t)n : chunk;
        stream_fill(buf, seed, offset, m);
        size_t put = 0;
        while (put < m) {
            size_t k = fwr_write(f, buf + put, m - put);
            put += k;
            if (!k || put < m) { int64_t r = fwr_service(f, 0); if (r < 0) return (int)r; }
        }
        int64_t r = fwr_service(f, 0);
        if (r < 0) return (int)r;
        offset += m; n -= m;
    }
    return 0;
}

static uint8_t fbuf1[1 << 18] __attribute__((aligned(64))), fbuf2[8192];

static void open_image(const char *img, uint64_t base)
{
    image_fd = open(img, O_RDWR); assert(image_fd >= 0);
    dev_sectors = (uint64_t)lseek(image_fd, 0, SEEK_END) / 512; part_base = base;
    model_regions();
}

static int cmd_session(const char *img, uint64_t base, uint64_t sectors, const char *logp, uint32_t au, uint64_t size)
{
    open_image(img, base);
    struct fwr_config cfg = make_config(base, sectors, au, 0);
    static struct fwr_volume v;
    int r = fwr_mount(&v, &cfg); assert(!r);
    wlog = fopen(logp, "wb"); assert(wlog);
    sector_writes = 0;
    struct fwr_file f;
    CHECK(fwr_open(&v, &f, "SESSION.BIN", FWR_O_CREATE, 0, fbuf2, sizeof fbuf2));
    CHECK(write_all(&f, 7, 0, size, 1000));
    CHECK(fwr_sync(&f));
    CHECK(fwr_close(&f));
    CHECK(fwr_unmount(&v));
    fclose(wlog);
    printf("session bytes=%llu sector_writes=%llu\n", (unsigned long long)size, (unsigned long long)sector_writes);
    return 0;
}

static int recover_once(uint64_t base, uint64_t sectors, uint32_t au, const char *logp, uint64_t cut)
{
    sector_writes = 0; cut_hit = 0; yields = 0; writes_without_yield = 0; call_id = 0; expect_yield = 0;
    if (logp) wlog = fopen(logp, "wb");
    cut_at = cut;
    struct fwr_config cfg = make_config(base, sectors, au, 0);
    static struct fwr_volume v;
    memset(&v, 0, sizeof v);
    int r = fwr_mount(&v, &cfg);
    int status = 0;
    if (r) {
        printf("mount failed %d cut=%d\n", r, cut_hit);
        status = cut_hit ? 0 : 1;
    } else {
        r = fwr_unmount(&v);
        if (r && !cut_hit) { printf("unmount failed %d\n", r); status = 1; }
        else printf("recover sector_writes=%llu recoveries=%llu freed=%llu cut=%d\n", (unsigned long long)sector_writes,
                    (unsigned long long)v.wear.recoveries, (unsigned long long)v.wear.recovered_clusters, cut_hit);
    }
    if (wlog) { fclose(wlog); wlog = NULL; }
    free(bitmap); bitmap = NULL;
    return status;
}

static int cmd_recover(const char *img, uint64_t base, uint64_t sectors, uint32_t au, const char *logp, uint64_t cut)
{
    open_image(img, base);
    return recover_once(base, sectors, au, logp, cut);
}

static int cmd_serve(const char *img, uint64_t base, uint64_t sectors, uint32_t au)
{
    char line[4096];
    open_image(img, base);
    undo_data = malloc((size_t)UNDO_MAX * 512); assert(undo_data);
    undo_on = 1;
    while (fgets(line, sizeof line, stdin)) {
        char verb[16] = "", logp[3000] = "";
        unsigned long long cut = UINT64_MAX;
        int n = sscanf(line, "%15s %2999s %llu", verb, logp, &cut);
        if (n >= 1 && !strcmp(verb, "undo")) {
            while (undo_count) {
                --undo_count;
                assert(pwrite(image_fd, undo_data[undo_count], 512, (off_t)undo_sector[undo_count] * 512) == 512);
            }
            puts("undone");
        } else if (n >= 1 && !strcmp(verb, "recover")) {
            if (recover_once(base, sectors, au, n >= 2 ? logp : NULL, n >= 3 ? cut : UINT64_MAX)) puts("recover failed");
        } else {
            puts("unknown command");
        }
        fflush(stdout);
    }
    return 0;
}

static int cmd_accounting(const char *img, uint64_t base, uint64_t sectors, uint32_t au)
{
    image_fd = open(img, O_RDWR); assert(image_fd >= 0);
    dev_sectors = (uint64_t)lseek(image_fd, 0, SEEK_END) / 512; part_base = base;
    model_regions();
    struct fwr_config cfg = make_config(base, sectors, au, 256);
    static struct fwr_volume v;
    assert(!fwr_mount(&v, &cfg));
    expect_yield = 1; log_calls = 1;
    struct fwr_file f;
    assert(!fwr_open(&v, &f, "log.bin", FWR_O_CREATE, 4u << 20, fbuf1, sizeof fbuf1));
    /* 100-byte appends, 20000 of them, no sync. */
    uint8_t rec[100];
    uint64_t seed = 77, off = 0;
    for (unsigned i = 0; i < 20000; ++i) {
        stream_fill(rec, seed, off, sizeof rec); off += sizeof rec;
        size_t put = 0;
        while (put < sizeof rec) { size_t k = fwr_write(&f, rec + put, sizeof rec - put); put += k; if (!k) assert(fwr_service(&f, 0) >= 0); }
        assert(fwr_service(&f, 0) >= 0);
    }
    unsigned data_calls = calls;
    uint64_t data_bytes = v.wear.data_bytes;
    unsigned bad = 0;
    for (unsigned i = 0; i < data_calls; ++i) {
        uint64_t s = call_log[i][0], n = call_log[i][1];
        /* A data write ends on an allocation unit boundary; only the card's write limit splits a unit. */
        if (((s + n) % au) != 0) ++bad;
    }
    assert(!fwr_close(&f));
    assert(!fwr_unmount(&v));
    printf("accounting appends=20000 bytes=%llu data_writes_before_close=%u data_bytes_before_close=%llu "
           "unaligned_ends=%u writes_without_yield=%u au_sectors=%u total_writes=%llu\n",
           (unsigned long long)off, data_calls, (unsigned long long)data_bytes, bad, writes_without_yield, au,
           (unsigned long long)v.wear.writes);
    printf("histogram");
    for (unsigned i = 0; i < FWR_HIST; ++i) printf(" %llu", (unsigned long long)v.wear.size_histogram[i]);
    printf("\n");
    return bad || writes_without_yield ? 1 : 0;
}

static int file_equals(struct fwr_volume *v, const char *path, uint64_t seed, uint64_t size)
{
    uint8_t got[4096], want[4096];
    uint64_t sz; int dir;
    if (fwr_exists(v, path, &sz, &dir) || sz != size) return 0;
    for (uint64_t o = 0; o < size; o += sizeof got) {
        size_t n = size - o < sizeof got ? (size_t)(size - o) : sizeof got, g;
        if (fwr_read(v, path, o, got, n, &g) || g != n) return 0;
        stream_fill(want, seed, o, n);
        if (memcmp(got, want, n)) return 0;
    }
    return 1;
}

static int cmd_fragmented(const char *img, uint64_t base, uint64_t sectors, uint32_t au)
{
    image_fd = open(img, O_RDWR); assert(image_fd >= 0);
    dev_sectors = (uint64_t)lseek(image_fd, 0, SEEK_END) / 512; part_base = base;
    model_regions();
    /* Leave twelve isolated clusters free on a volume with one sector per cluster. */
    const uint32_t free_count = 12;
    uint32_t fat_sectors = (uint32_t)(region_fat2 - region_fat1);
    for (uint32_t s = 0; s < fat_sectors; ++s) {
        uint8_t data[512];
        assert(dev_read(NULL, region_fat1 + s, 1, data));
        for (uint32_t n = 0; n < 128; ++n) {
            uint32_t cluster = s * 128 + n;
            if (cluster < 3 || cluster >= region_end - region_data + 2 ||
                (cluster % 2 && cluster <= 2 * free_count + 1)) continue;
            memcpy(data + n * 4, "\xf7\xff\xff\x0f", 4);
        }
        assert(dev_write(NULL, region_fat1 + s, 1, data));
        assert(dev_write(NULL, region_fat2 + s, 1, data));
    }
    uint8_t info[512];
    assert(dev_read(NULL, region_fsinfo, 1, info));
    info[488] = (uint8_t)free_count;
    memset(info + 489, 0, 3);
    assert(dev_write(NULL, region_fsinfo, 1, info));

    struct fwr_config cfg = make_config(base, sectors, au, 256);
    cfg.grow_bytes = 512;
    struct fwr_volume v;
    assert(!fwr_mount(&v, &cfg) && v.spc == 1);
    struct fwr_file a, b;
    CHECK(fwr_open(&v, &a, "A.BIN", FWR_O_CREATE, 4 * 512, fbuf1, sizeof fbuf1));
    assert(fwr_preallocate(&a, (uint64_t)UINT32_MAX + 1) == FWR_TOO_LARGE);
    assert(fwr_preallocate(&a, (free_count + 1) * 512) == FWR_FULL);
    CHECK(fwr_open(&v, &b, "B.BIN", FWR_O_CREATE, (free_count - 4) * 512, fbuf2, sizeof fbuf2));
    CHECK(fwr_close(&b));
    CHECK(fwr_preallocate(&a, free_count * 512));
    CHECK(write_all(&a, 3, 0, 5 * 512, 512));
    CHECK(fwr_sync(&a));
    CHECK(write_all(&a, 3, 5 * 512, (free_count - 5) * 512, 512));
    CHECK(fwr_close(&a));
    CHECK(fwr_unmount(&v));
    CHECK(fwr_mount(&v, &cfg));
    assert(file_equals(&v, "A.BIN", 3, free_count * 512));
    CHECK(fwr_unmount(&v));
    puts("fragmented reservation, rollback and partial sync passed");
    return 0;
}

static int cmd_long_cut(const char *img, uint64_t base, uint64_t sectors, uint32_t au)
{
    image_fd = open(img, O_RDWR); assert(image_fd >= 0);
    dev_sectors = (uint64_t)lseek(image_fd, 0, SEEK_END) / 512; part_base = base;
    model_regions();
    struct fwr_config cfg = make_config(base, sectors, au, 256);
    struct fwr_volume v;
    CHECK(fwr_mount(&v, &cfg));
    struct fwr_file file;
    /* The volume label and fourteen files leave the end marker in slot 15. */
    for (unsigned i = 0; i < 14; ++i) {
        char name[13];
        snprintf(name, sizeof name, "F%02u.BIN", i);
        CHECK(fwr_open(&v, &file, name, FWR_O_CREATE, 0, fbuf1, sizeof fbuf1));
        CHECK(fwr_close(&file));
    }
    CHECK(fwr_unmount(&v));
    CHECK(fwr_mount(&v, &cfg));

    char path[FWR_NAME_MAX + 1];
    memset(path, 'A', sizeof path - 1);
    path[sizeof path - 1] = 0;
    CHECK(fwr_open(&v, &file, path, FWR_O_CREATE, 0, fbuf1, sizeof fbuf1));
    CHECK(write_all(&file, 7, 0, 512, 512));
    cut_sector = v.data_start + (uint64_t)(v.root - 2) * v.spc;
    assert(fwr_close(&file) < 0 && cut_hit);
    cut_sector = UINT64_MAX;
    cut_hit = 0;

    CHECK(fwr_mount(&v, &cfg));
    assert(fwr_exists(&v, path, NULL, NULL) == FWR_NOT_FOUND);
    CHECK(fwr_open(&v, &file, "AFTER.BIN", FWR_O_CREATE, 0, fbuf1, sizeof fbuf1));
    CHECK(fwr_close(&file));
    assert(fwr_exists(&v, path, NULL, NULL) == FWR_NOT_FOUND);
    assert(fwr_exists(&v, "AAAAAA~1", NULL, NULL) == FWR_NOT_FOUND);
    CHECK(fwr_unmount(&v));
    puts("interrupted multi-sector directory append stayed hidden");
    return 0;
}

static int cmd_posix(const char *img, uint64_t base, uint64_t sectors, uint32_t au)
{
    image_fd = open(img, O_RDWR); assert(image_fd >= 0);
    dev_sectors = (uint64_t)lseek(image_fd, 0, SEEK_END) / 512; part_base = base;
    model_regions();
    struct fwr_config cfg = make_config(base, sectors, au, 256);
    static struct fwr_volume v; static struct ss_fs fs;
    static uint8_t pool[8][1 << 16] __attribute__((aligned(64)));
    assert(!fwr_mount(&v, &cfg));
    assert(!ss_fs_init_files(&fs, &v, &pool[0][0], sizeof pool[0],
                             sizeof pool / sizeof pool[0]));
    unsigned fails = 0;
#define T(cond, what) do { if (!(cond)) { printf("posix FAIL %s\n", what); ++fails; } } while (0)
    uint8_t buf[3000];
    /* fopen("a")/fwrite/fflush/fsync/fclose equivalents. */
    T(ss_mkdir(&fs, "/logs") == 0, "mkdir");
    int fd = ss_open(&fs, "/logs/Run-0001.log", SS_O_WRONLY | SS_O_CREAT | SS_O_APPEND);
    T(fd >= 3, "open append create");
    uint64_t off = 0;
    for (int i = 0; i < 40; ++i) { stream_fill(buf, 5, off, sizeof buf); T(ss_write(&fs, fd, buf, sizeof buf) == (int)sizeof buf, "write"); off += sizeof buf; }
    T(ss_lseek(&fs, fd, 0, SS_SEEK_CUR) == (long)off, "ftell");
    T(ss_lseek(&fs, fd, 0, SS_SEEK_SET) == -ESPIPE, "seek back refused");
    uint64_t writes_before = v.wear.writes;
    T(ss_fsync(&fs, fd) == 0, "fsync");
    T(v.wear.writes > writes_before, "fsync wrote");
    T(file_equals(&v, "/logs/Run-0001.log", 5, off), "durable after fsync");
    /* A would-block write never touches the card. */
    uint64_t w0 = v.wear.writes; size_t pushed = 0; ssize_t k;
    while ((k = ss_write_nowait(&fs, fd, buf, sizeof buf)) > 0) pushed += (size_t)k;
    T(k == 0 && pushed > 0 && v.wear.writes == w0, "nowait does not touch the card");
    T(ss_close(&fs, fd) == 0, "close");
    uint64_t total = off + pushed; (void)total;
    /* Append resumes at the end. */
    fd = ss_open(&fs, "/logs/Run-0001.log", SS_O_WRONLY | SS_O_APPEND);
    T(fd >= 3, "reopen append");
    struct ss_stat st; T(ss_fstat(&fs, fd, &st) == 0 && st.size == off + pushed, "fstat size");
    T(ss_close(&fs, fd) == 0, "close again");
    /* Two partial edges around two complete sectors. */
    fd = ss_open(&fs, "/logs/Run-0001.log", SS_O_RDWR | SS_O_CREAT);
    T(fd >= 3 && ss_lseek(&fs, fd, 509, SS_SEEK_SET) == 509, "seek writer");
    T(ss_write_nowait(&fs, fd, buf, 1) == -ENOTSUP, "no implicit I/O for nowait");
    uint8_t expected[2048];
    stream_fill(expected, 5, 0, sizeof expected);
    memset(expected + 509, 0x91, 1030);
    uint64_t meta = v.wear.metadata_bytes;
    data_read_count = 0; log_data_reads = 1;
    w0 = v.wear.writes;
    T(ss_write(&fs, fd, expected + 509, 1030) == 1030, "in-place overwrite");
    log_data_reads = 0;
    T(v.wear.writes == w0 + 3 && data_read_count == 2, "coalesced data and two edge reads");
    T(ss_lseek(&fs, fd, 0, SS_SEEK_SET) == 0 && ss_read(&fs, fd, buf, sizeof expected) == sizeof expected &&
      !memcmp(buf, expected, sizeof expected), "unchanged neighboring bytes");
    T(!ss_close(&fs, fd) && meta == v.wear.metadata_bytes, "overwrite leaves metadata intact");

    fd = ss_open(&fs, "/logs/Run-0001.log", SS_O_WRONLY);
    cut_at = sector_writes + 1;
    T(ss_write(&fs, fd, buf, 1024) == -EIO && cut_hit, "second sector fails");
    cut_at = UINT64_MAX; cut_hit = 0;
    T(ss_fsync(&fs, fd) == -EIO && ss_close(&fs, fd) == -EIO && meta == v.wear.metadata_bytes, "error latched");

    /* O_TRUNC replaces atomically. */
    T(ss_open(&fs, "/logs/Run-0001.log", SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL) == -EEXIST, "excl");
    T(ss_open(&fs, "/logs/Run-0001.log", SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL | SS_O_TRUNC) == -EEXIST, "excl trunc");
    fd = ss_open(&fs, "/logs/Run-0001.log", SS_O_WRONLY | SS_O_CREAT | SS_O_TRUNC);
    T(fd >= 3, "open trunc");
    stream_fill(buf, 6, 0, 1500); T(ss_write(&fs, fd, buf, 1500) == 1500, "write new body");
    { uint64_t cur; T(!fwr_exists(&v, "/logs/Run-0001.log", &cur, NULL) && cur == off + pushed, "old body visible before fsync"); }
    T(ss_fsync(&fs, fd) == 0 && ss_close(&fs, fd) == 0, "fsync close");
    T(file_equals(&v, "/logs/Run-0001.log", 6, 1500), "new body after fsync");
    fd = ss_open(&fs, "/logs/Run-0001.log", SS_O_RDWR);
    w0 = v.wear.writes;
    T(ss_lseek(&fs, fd, -1, SS_SEEK_END) == 1499 && ss_write(&fs, fd, "a", 1) == 1 &&
      v.wear.writes == w0 && !ss_fsync(&fs, fd) && v.wear.writes == w0 + 1, "flush retained partial sector");
    T(ss_lseek(&fs, fd, 1, SS_SEEK_END) == -ESPIPE && ss_lseek(&fs, fd, -2, SS_SEEK_END) == 1498 &&
      ss_write(&fs, fd, "xyz", 3) == 3 && !ss_close(&fs, fd), "overwrite and extend without holes");
    size_t copied;
    T(!fwr_read(&v, "/logs/Run-0001.log", 1498, buf, 4, &copied) && copied == 3 && !memcmp(buf, "xyz", 3), "extension persisted");
    fd = ss_open(&fs, "/logs/Run-0001.log", SS_O_RDWR | SS_O_TRUNC);
    T(fd >= 3 && ss_read(&fs, fd, buf, 16) == 0 && ss_lseek(&fs, fd, 0, SS_SEEK_CUR) == 0, "nothing to read after O_TRUNC");
    T(ss_posix_fallocate(&fs, fd, 0, 700) == 0 && ss_lseek(&fs, fd, 0, SS_SEEK_CUR) == 700 && ss_read(&fs, fd, buf, 16) == 0, "position after posix_fallocate");
    T(ss_close(&fs, fd) == 0, "close read-write");
    /* tmp, fsync, rename over the target. */
    fd = ss_open(&fs, "/logs/cfg.tmp", SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL);
    stream_fill(buf, 7, 0, 900); T(ss_write(&fs, fd, buf, 900) == 900, "tmp write");
    T(ss_fsync(&fs, fd) == 0 && ss_close(&fs, fd) == 0, "tmp fsync");
    const char *path = "/logs/Run-0001.log";
    uint64_t resolves = v.wear.read_resolves;
    int a = ss_open(&fs, path, SS_O_RDONLY), b = ss_open(&fs, path, SS_O_RDONLY);
    uint8_t byte;
    T(a >= 3 && b >= 3 && ss_lseek(&fs, a, -1, SS_SEEK_END) == 699 &&
      ss_fstat(&fs, b, &st) == 0 && st.size == 700 && ss_read(&fs, b, &byte, 1) == 1 &&
      v.wear.read_resolves == resolves + 2, "one lookup per reader across open, seek, stat and read");
    T(ss_rename(&fs, "/logs/cfg.tmp", "/logs/Run-0001.log") == 0, "rename over");
    T(ss_fstat(&fs, a, &st) == 0 && st.size == 900 && ss_read(&fs, a, &byte, 1) == 1 && byte == buf[699] &&
      ss_read(&fs, b, &byte, 1) == 1 && byte == buf[1], "readers keep independent offsets across replacement");
    T(file_equals(&v, "/logs/Run-0001.log", 7, 900), "renamed content");
    T(ss_open(&fs, "/logs/cfg.tmp", SS_O_RDONLY) == -ENOENT, "source gone");
    T(ss_rename(&fs, "/logs/Run-0001.log", "/other/x") < 0, "missing directory");
    /* ftruncate and posix_fallocate. */
    fd = ss_open(&fs, "/logs/Run-0001.log", SS_O_WRONLY | SS_O_APPEND);
    T(ss_ftruncate(&fs, fd, 400) == 0, "ftruncate shrink");
    T(file_equals(&v, "/logs/Run-0001.log", 7, 400), "shrunk content");
    T(ss_posix_fallocate(&fs, fd, 0, 100000) == 0, "posix_fallocate extends");
    uint64_t sz; T(!fwr_exists(&v, "/logs/Run-0001.log", &sz, NULL) && sz == 100000, "fallocate size");
    uint8_t z[512], got[512]; size_t g; memset(z, 0, sizeof z);
    T(!fwr_read(&v, "/logs/Run-0001.log", 99488, got, 512, &g) && !memcmp(got, z, 512), "fallocate zero fill");
    T(ss_fallocate_keep(&fs, fd, 1u << 20) == 0, "fallocate keep");
    T(!fwr_exists(&v, "/logs/Run-0001.log", &sz, NULL) && sz == 100000, "keep size unchanged");
    T(ss_close(&fs, fd) == 0, "close fallocate");
    T(ss_unlink(&fs, "/logs/Run-0001.log") == 0, "unlink");
    T(ss_stat(&fs, "/logs/Run-0001.log", &(struct ss_stat){0}) == -ENOENT, "stat after unlink");
    T(ss_lseek(&fs, a, 0, SS_SEEK_END) == -ENOENT && ss_read(&fs, b, &byte, 1) == -ENOENT, "reader after unlink");
    T(ss_mkdir(&fs, path) == 0 && ss_read(&fs, a, &byte, 1) == -EISDIR &&
      ss_fstat(&fs, b, &st) == -EISDIR && ss_rmdir(&fs, path) == 0, "directory in place of file");
    T(!ss_close(&fs, a) && !ss_close(&fs, b), "close both readers");
    enum { OPEN_COUNT = 12 };
    int handles[OPEN_COUNT];
    for (int i = 0; i < OPEN_COUNT; ++i) {
        char name[32];
        snprintf(name, sizeof name, "/logs/f%d", i);
        handles[i] = ss_open(&fs, name, SS_O_WRONLY | SS_O_CREAT);
        T(handles[i] >= 3 && ss_write(&fs, handles[i], buf, 1) == 1, "open and write many");
    }
    for (int i = 0; i < OPEN_COUNT; ++i) T(ss_close(&fs, handles[i]) == 0, "close many");
    char long_path[sizeof "/logs/" + FWR_NAME_MAX + 1];
    memcpy(long_path, "/logs/", sizeof "/logs/" - 1);
    memset(long_path + sizeof "/logs/" - 1, 'A', FWR_NAME_MAX);
    long_path[sizeof "/logs/" - 1 + FWR_NAME_MAX] = 0;
    fd = ss_open(&fs, long_path, SS_O_WRONLY | SS_O_CREAT);
    T(fd >= 3 && ss_write(&fs, fd, buf, sizeof buf) == sizeof buf && ss_close(&fs, fd) == 0,
      "write through long path with maximal component");
    fd = ss_open(&fs, long_path, SS_O_RDONLY);
    T(fd >= 3 && ss_read(&fs, fd, got, sizeof got) == sizeof got && !memcmp(got, buf, sizeof got) &&
      ss_close(&fs, fd) == 0, "read through long path");
    long_path[sizeof long_path - 2] = 'A';
    long_path[sizeof long_path - 1] = 0;
    T(ss_open(&fs, long_path, SS_O_RDONLY) == -ENAMETOOLONG, "component exceeds FAT limit");
    /* A listing: long and short names, sizes and directories, across more entries than one directory sector holds, with
     * "." and ".." left out; rmdir only of an empty directory. */
    T(ss_mkdir(&fs, "/list") == 0 && ss_mkdir(&fs, "/list/sub") == 0, "mkdir for listing");
    static const char *const listed[] = {"A long name for the listing.txt", "SHORT.TXT", "lower.txt", "f0", "f1", "f2", "f3", "f4",
                                         "f5", "f6", "f7", "f8", "f9", "f10", "f11", "f12", "f13", "f14", "f15"};
    enum { LISTED = sizeof listed / sizeof listed[0] };
    for (unsigned i = 0; i < LISTED; ++i) {
        char path[300]; snprintf(path, sizeof path, "/list/%s", listed[i]);
        int d = ss_open(&fs, path, SS_O_WRONLY | SS_O_CREAT);
        T(d >= 3 && ss_write(&fs, d, buf, i + 1) == (ssize_t)(i + 1) && ss_close(&fs, d) == 0, "create for listing");
    }
    struct ss_dir dir; unsigned seen = 0, sub = 0, entries = 0; char name[300]; struct ss_stat es; int rd;
    T(ss_opendir(&fs, "/list", &dir) == 0, "opendir");
    while ((rd = ss_readdir(&fs, &dir, name, sizeof name, &es)) == 1) {
        ++entries;
        if (!strcmp(name, "sub")) { sub += es.is_directory; continue; }
        for (unsigned i = 0; i < LISTED; ++i)
            if (!strcmp(name, listed[i]) && !es.is_directory && es.size == i + 1) seen |= 1u << i;
    }
    T(rd == 0 && entries == LISTED + 1 && sub == 1 && seen == (1u << LISTED) - 1, "readdir lists every entry once");
    T(ss_stat(&fs, "/", &es) == 0 && es.is_directory && ss_rmdir(&fs, "/") == -EINVAL, "the root is a directory that stays");
    T(ss_opendir(&fs, "/", &dir) == 0, "opendir root");
    unsigned roots = 0;
    while ((rd = ss_readdir(&fs, &dir, name, sizeof name, &es)) == 1) roots += !strcmp(name, "list") && es.is_directory;
    T(rd == 0 && roots == 1, "root lists the directory");
    T(ss_opendir(&fs, "/list/SHORT.TXT", &dir) == -ENOTDIR && ss_opendir(&fs, "/none", &dir) == -ENOENT, "opendir refusals");
    T(ss_opendir(&fs, "/list", &dir) == 0 && ss_readdir(&fs, &dir, name, 3, &es) == -ENAMETOOLONG, "name longer than the buffer");
    T(ss_rmdir(&fs, "/list") == -ENOTEMPTY && ss_rmdir(&fs, "/list/f0") == -ENOTDIR, "rmdir refusals");
    for (unsigned i = 0; i < LISTED; ++i) { char path[300]; snprintf(path, sizeof path, "/list/%s", listed[i]); T(ss_unlink(&fs, path) == 0, "unlink listed"); }
    T(ss_rmdir(&fs, "/list/sub") == 0 && ss_rmdir(&fs, "/list") == 0, "rmdir empty");
    T(ss_opendir(&fs, "/list", &dir) == -ENOENT, "removed directory");
    /* The first sync publishes the name. The parent and name must survive until then. */
    const int replace = SS_O_WRONLY | SS_O_CREAT | SS_O_TRUNC;
    T(!ss_mkdir(&fs, "/d"), "mkdir for pending writer");
    fd = ss_open(&fs, "/d/a", SS_O_WRONLY | SS_O_CREAT);
    T(fd >= 3 && ss_write(&fs, fd, "A", 1) == 1, "buffer child");
    T(ss_rmdir(&fs, "/d") == -EBUSY && ss_mkdir(&fs, "/d/A") == -EBUSY, "reserve parent and leaf");
    T(!ss_close(&fs, fd) && !fwr_read(&v, "/d/a", 0, got, 1, &g) && g == 1 && got[0] == 'A', "publish child");

    /* A generated short alias must not take a pending name or a published long name. */
    a = ss_open(&fs, "/REPORT~1.TXT", replace);
    b = ss_open(&fs, "/report2027.txt", replace);
    T(a >= 3 && b >= 3 && ss_write(&fs, a, "A", 1) == 1 && ss_write(&fs, b, "B", 1) == 1, "buffer both names");
    T(!ss_close(&fs, b) && !ss_close(&fs, a), "publish long name first");
    T(!fwr_read(&v, "/report2027.txt", 0, got, 1, &g) && g == 1 && got[0] == 'B', "preserve long file");
    T(!fwr_read(&v, "/REPORT~1.TXT", 0, got, 1, &g) && g == 1 && got[0] == 'A', "preserve short file");
    a = ss_open(&fs, "/Foo~1.txt", replace);
    T(a >= 3 && !ss_close(&fs, a) && !ss_mkdir(&fs, "/Foo .txt") &&
      !ss_stat(&fs, "/FOO~2.TXT", &st) && st.is_directory, "skip alias matching a long name");

    fd = ss_open(&fs, "/REPORT~2.TXT", SS_O_WRONLY | SS_O_TRUNC);
    T(fd >= 3 && ss_rename(&fs, "/report2027.txt", "/moved") == -EBUSY &&
      ss_unlink(&fs, "/report2027.txt") == -EBUSY &&
      ss_open(&fs, "/report2027.txt", replace) == -EBUSY, "reserve both spellings during replacement");
    T(!ss_close(&fs, fd) && !ss_stat(&fs, "/report2027.txt", &st) && !st.size, "empty replacement by alias");
    assert(!fwr_unmount(&v));
    printf("posix checks done fails=%u\n", fails);
    return fails != 0;
}

static uint8_t big_buffer[16u << 20] __attribute__((aligned(64)));

/* Create /sunstone-test/<name> of `size` bytes on a volume and print the sector ranges written. */
static int cmd_plan(const char *img, uint64_t base, uint64_t sectors, uint32_t au, uint64_t size)
{
    image_fd = open(img, O_RDWR); assert(image_fd >= 0);
    dev_sectors = (uint64_t)lseek(image_fd, 0, SEEK_END) / 512; part_base = base;
    model_regions();
    struct fwr_config cfg = make_config(base, sectors, au, 256);
    static struct fwr_volume v;
    assert(!fwr_mount(&v, &cfg));
    log_calls = 1; expect_yield = 1;
    assert(!fwr_mkdir(&v, "/sunstone-test"));
    struct fwr_file f;
    assert(!fwr_open(&v, &f, "/sunstone-test/sunstone-region-test.bin", FWR_O_CREATE, size, big_buffer, sizeof big_buffer));
    static uint8_t chunk[1 << 20];
    for (uint64_t o = 0; o < size; o += sizeof chunk) {
        size_t n = size - o < sizeof chunk ? (size_t)(size - o) : sizeof chunk;
        stream_fill(chunk, 99, o, n);
        size_t put = 0;
        while (put < n) { size_t k = fwr_write(&f, chunk + put, n - put); put += k; if (put < n) assert(fwr_service(&f, 0) >= 0); }
        assert(fwr_service(&f, 0) >= 0);
    }
    assert(!fwr_close(&f));
    assert(!fwr_unmount(&v));
    /* Merge the logged calls into ranges. */
    unsigned n = calls;
    printf("calls=%u sector_writes=%llu writes_without_yield=%u\n", n, (unsigned long long)sector_writes, writes_without_yield);
    uint64_t lo = call_log[0][0], hi = lo + call_log[0][1];
    for (unsigned i = 1; i <= n; ++i) {
        if (i < n && call_log[i][0] == hi) { hi += call_log[i][1]; continue; }
        printf("range %llu %llu %llu\n", (unsigned long long)lo, (unsigned long long)(hi - 1), (unsigned long long)(hi - lo));
        if (i < n) { lo = call_log[i][0]; hi = lo + call_log[i][1]; }
    }
    const struct fwr_wear *w = &v.wear;
    printf("wear bytes=%llu data=%llu metadata=%llu writes=%llu aligned=%llu unaligned=%llu\n", (unsigned long long)w->bytes_written,
           (unsigned long long)w->data_bytes, (unsigned long long)w->metadata_bytes, (unsigned long long)w->writes,
           (unsigned long long)w->au_aligned_writes, (unsigned long long)w->unaligned_writes);
    return 0;
}

static int cmd_guard(const char *img, uint64_t base, uint64_t sectors, uint32_t au)
{
    image_fd = open(img, O_RDWR); assert(image_fd >= 0);
    dev_sectors = (uint64_t)lseek(image_fd, 0, SEEK_END) / 512; part_base = base;
    model_regions();
    struct fwr_config cfg = make_config(base, sectors, au, 0);
    static struct fwr_volume v;
    assert(!fwr_mount(&v, &cfg));
    uint64_t fat1 = v.fat1, fat2 = v.fat2, fsz = v.fat_sectors, data = v.data_start, end = data + (uint64_t)v.clusters * v.spc;
    unsigned fails = 0;
#define EXPECT(cond, what) do { if (!(cond)) { printf("guard FAIL %s\n", what); ++fails; } } while (0)
    EXPECT(!fwr_write_allowed(&v, base, 1), "boot sector");
    EXPECT(!fwr_write_allowed(&v, base + 1, 1) || v.fsinfo == base + 1, "sector 1");
    EXPECT(fwr_write_allowed(&v, v.fsinfo, 1), "fsinfo");
    EXPECT(!fwr_write_allowed(&v, v.fsinfo, 2), "fsinfo plus one");
    EXPECT(!fwr_write_allowed(&v, fat1 - 1, 1), "before fat1");
    EXPECT(fwr_write_allowed(&v, fat1, 1), "fat1 first");
    EXPECT(fwr_write_allowed(&v, fat1 + fsz - 1, 1), "fat1 last");
    EXPECT(!fwr_write_allowed(&v, fat1 + fsz - 1, 2), "fat1 into fat2");
    EXPECT(fwr_write_allowed(&v, fat2, 1), "fat2 first");
    EXPECT(fwr_write_allowed(&v, fat2 + fsz - 1, 1), "fat2 last");
    EXPECT(fwr_write_allowed(&v, data, 1), "data first");
    EXPECT(fwr_write_allowed(&v, end - 1, 1), "data last");
    EXPECT(!fwr_write_allowed(&v, end, 1), "after data");
    EXPECT(!fwr_write_allowed(&v, end - 1, 2), "data past the end");
    if (data > fat2 + fsz) EXPECT(!fwr_write_allowed(&v, fat2 + fsz, 1), "gap between the FAT copies and the data");
    EXPECT(!fwr_write_allowed(&v, 0, 1), "device sector zero");
    EXPECT(!fwr_write_allowed(&v, dev_sectors, 1), "past device");
    EXPECT(!fwr_write_allowed(&v, data, 0), "empty write");
    EXPECT(!fwr_write_allowed(&v, UINT64_MAX - 1, 4), "wraparound");
    /* A floor narrows the data area. */
    cfg.write_floor = data + 1000;
    static struct fwr_volume v2;
    assert(!fwr_mount(&v2, &cfg));
    EXPECT(!fwr_write_allowed(&v2, data, 1), "below the floor");
    EXPECT(fwr_write_allowed(&v2, data + 1000, 1), "at the floor");
    EXPECT(fwr_write_allowed(&v2, fat1, 1), "floor leaves the FAT");
    printf("guard checks done fails=%u\n", fails);
    return fails != 0;
}

/* Sequential small reads: the work (path resolutions and chain links followed) must be linear in the file size with a cursor,
 * and a cursor must never serve a stale size or chain after the file changes. Prints the figures; the Python side asserts. */
static int cmd_cursor(const char *img, uint64_t base, uint64_t sectors, uint32_t au, uint64_t size)
{
    image_fd = open(img, O_RDWR); assert(image_fd >= 0);
    dev_sectors = (uint64_t)lseek(image_fd, 0, SEEK_END) / 512; part_base = base;
    model_regions();
    struct fwr_config cfg = make_config(base, sectors, au, 256);
    static struct fwr_volume v;
    assert(!fwr_mount(&v, &cfg));
    struct fwr_file f;
    CHECK(fwr_open(&v, &f, "/c.bin", FWR_O_CREATE, size, fbuf1, sizeof fbuf1));
    CHECK(write_all(&f, 5, 0, size, 4096));
    CHECK(fwr_close(&f));
    uint8_t got[1000], want[1000];
    unsigned bad = 0;
    /* 1: the whole-call API, one resolution and one walk from the start per call. */
    uint64_t r0 = v.wear.read_resolves, s0 = v.wear.read_chain_steps;
    struct fwr_cursor none;
    for (uint64_t o = 0; o < size; o += sizeof got) {
        size_t n = size - o < sizeof got ? (size_t)(size - o) : sizeof got, g;
        memset(&none, 0, sizeof none);
        if (fwr_read_cursor(&v, &none, "/c.bin", o, got, n, &g) || g != n) { ++bad; break; }
        stream_fill(want, 5, o, n); if (memcmp(got, want, n)) ++bad;
    }
    uint64_t legacy_steps = v.wear.read_chain_steps - s0, legacy_resolves = v.wear.read_resolves - r0;
    /* 2: one cursor. */
    r0 = v.wear.read_resolves; s0 = v.wear.read_chain_steps;
    struct fwr_cursor cur = {0};
    for (uint64_t o = 0; o < size; o += sizeof got) {
        size_t n = size - o < sizeof got ? (size_t)(size - o) : sizeof got, g;
        if (fwr_read_cursor(&v, &cur, "/c.bin", o, got, n, &g) || g != n) { ++bad; break; }
        stream_fill(want, 5, o, n); if (memcmp(got, want, n)) ++bad;
    }
    uint64_t cursor_steps = v.wear.read_chain_steps - s0, cursor_resolves = v.wear.read_resolves - r0;
    /* 3: a read behind the cursor, and past the end. */
    size_t g;
    if (fwr_read_cursor(&v, &cur, "/c.bin", 3, got, 100, &g) || g != 100) ++bad;
    stream_fill(want, 5, 3, 100); if (memcmp(got, want, 100)) ++bad;
    if (fwr_read_cursor(&v, &cur, "/c.bin", size, got, 10, &g) || g != 0) ++bad;
    /* 4: the file changes under the cursor: append and sync (new size), then replace with other bytes. */
    CHECK(fwr_open(&v, &f, "/c.bin", FWR_O_APPEND, 0, fbuf1, sizeof fbuf1));
    CHECK(write_all(&f, 5, size, 3000, 1000));
    CHECK(fwr_close(&f));
    if (fwr_read_cursor(&v, &cur, "/c.bin", size, got, 1000, &g) || g != 1000) ++bad;
    stream_fill(want, 5, size, 1000); if (memcmp(got, want, 1000)) ++bad;
    CHECK(fwr_open(&v, &f, "/c.bin", FWR_O_REPLACE, 0, fbuf1, sizeof fbuf1));
    CHECK(write_all(&f, 9, 0, 5000, 1000));
    CHECK(fwr_close(&f));
    if (fwr_read_cursor(&v, &cur, "/c.bin", 4000, got, 1000, &g) || g != 1000) ++bad;
    stream_fill(want, 9, 4000, 1000); if (memcmp(got, want, 1000)) ++bad;
    if (fwr_read_cursor(&v, &cur, "/c.bin", 5000, got, 10, &g) || g != 0) ++bad;
    CHECK(fwr_unlink(&v, "/c.bin"));
    if (fwr_read_cursor(&v, &cur, "/c.bin", 0, got, 10, &g) != FWR_NOT_FOUND) ++bad;
    CHECK(fwr_unmount(&v));
    printf("cursor size=%llu pieces=%llu legacy_resolves=%llu legacy_steps=%llu cursor_resolves=%llu cursor_steps=%llu bad=%u\n",
           (unsigned long long)size, (unsigned long long)((size + sizeof got - 1) / sizeof got), (unsigned long long)legacy_resolves,
           (unsigned long long)legacy_steps, (unsigned long long)cursor_resolves, (unsigned long long)cursor_steps, bad);
    return bad != 0;
}

static void expect_read(struct fwr_volume *v, struct fwr_cursor *cursor, const char *path,
                        size_t offset, size_t request, size_t expected, const uint32_t *sectors, size_t commands)
{
    uint8_t got[8194], want[8192];
    assert(expected <= sizeof want);
    memset(got, 0xa7, sizeof got);
    log_data_reads = 1;
    data_read_count = 0;
    size_t bytes = 0;
    assert(fwr_read_cursor(v, cursor, path, offset, got + 1, request, &bytes) == FWR_OK);
    log_data_reads = 0;
    assert(bytes == expected && got[0] == 0xa7 && got[expected + 1] == 0xa7);
    stream_fill(want, 5, offset, expected);
    assert(memcmp(got + 1, want, expected) == 0);
    assert(data_read_count == commands);
    assert(memcmp(data_reads, sectors, commands * sizeof *sectors) == 0);
}

static int cmd_coalesce(const char *img, uint64_t base, uint64_t sectors, uint32_t au)
{
    open_image(img, base);
    struct fwr_config cfg = make_config(base, sectors, au, 256);
    cfg.grow_bytes = 2 * FWR_SECTOR;
    static struct fwr_volume v;
    assert(fwr_mount(&v, &cfg) == FWR_OK && v.spc == 2);
    const size_t extent = 4 * v.csize, size = 2 * extent - 9;
    struct fwr_file f;
    CHECK(fwr_open(&v, &f, "/contig.bin", FWR_O_CREATE, size, fbuf2, sizeof fbuf2));
    CHECK(write_all(&f, 5, 0, size, 1000));
    CHECK(fwr_close(&f));

    struct fwr_cursor cur = {0};
    size_t got;
    CHECK(fwr_read_cursor(&v, &cur, "/contig.bin", 0, NULL, 0, &got));  /* resolve before counting data reads */
    expect_read(&v, &cur, "/contig.bin", 0, size + 50, size, (uint32_t[]){15, 1}, 2);
    expect_read(&v, &cur, "/contig.bin", 3, size - 3, size - 3, (uint32_t[]){2, 13, 1}, 3);
    expect_read(&v, &cur, "/contig.bin", 3, 1000, 1000, (uint32_t[]){2}, 1);

    CHECK(fwr_open(&v, &f, "/frag.bin", FWR_O_CREATE, extent, fbuf2, sizeof fbuf2));
    CHECK(write_all(&f, 5, 0, extent, 1000));
    CHECK(fwr_close(&f));
    CHECK(fwr_open(&v, &f, "/block.bin", FWR_O_CREATE, v.csize, fbuf2, sizeof fbuf2));
    CHECK(write_all(&f, 19, 0, v.csize, 1000));
    CHECK(fwr_close(&f));
    CHECK(fwr_open(&v, &f, "/frag.bin", FWR_O_APPEND, size, fbuf2, sizeof fbuf2));
    CHECK(write_all(&f, 5, extent, size - extent, 1000));
    CHECK(fwr_close(&f));

    cur = (struct fwr_cursor){0};
    CHECK(fwr_read_cursor(&v, &cur, "/frag.bin", 0, NULL, 0, &got));
    expect_read(&v, &cur, "/frag.bin", 3, size, size - 3, (uint32_t[]){2, 6, 7, 1}, 4);
    /* A self-link must not return the first cluster again at the second offset. */
    assert(v.window_first == 0 && cur.first < v.window_valid_sectors * (FWR_SECTOR / 4));
    for (unsigned i = 0; i < 4; ++i) window[4 * cur.first + i] = (uint8_t)(cur.first >> (8 * i));
    uint8_t byte = 0xa7;
    assert(fwr_read_cursor(&v, &cur, "/frag.bin", v.csize, &byte, 1, &got) == FWR_CORRUPT);
    assert(got == 0 && byte == 0xa7);
    CHECK(fwr_unmount(&v));
    puts("coalesced contiguous whole sectors and read partial edges across contiguous and fragmented files");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 8 && !strcmp(argv[1], "session"))
        return cmd_session(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), argv[5], (uint32_t)strtoul(argv[6], 0, 0),
                           strtoull(argv[7], 0, 0));
    if (argc >= 6 && !strcmp(argv[1], "recover"))
        return cmd_recover(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0),
                           argc > 6 ? argv[6] : NULL, argc > 7 ? strtoull(argv[7], 0, 0) : UINT64_MAX);
    if (argc >= 6 && !strcmp(argv[1], "serve"))
        return cmd_serve(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0));
    if (argc >= 6 && !strcmp(argv[1], "accounting"))
        return cmd_accounting(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0));
    if (argc >= 7 && !strcmp(argv[1], "cursor"))
        return cmd_cursor(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0), strtoull(argv[6], 0, 0));
    if (argc >= 6 && !strcmp(argv[1], "coalesce"))
        return cmd_coalesce(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0));
    if (argc >= 6 && !strcmp(argv[1], "posix"))
        return cmd_posix(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0));
    if (argc >= 6 && !strcmp(argv[1], "fragmented"))
        return cmd_fragmented(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0));
    if (argc >= 7 && !strcmp(argv[1], "plan"))
        return cmd_plan(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0), strtoull(argv[6], 0, 0));
    if (argc >= 6 && !strcmp(argv[1], "guard"))
        return cmd_guard(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0));
    if (argc >= 6 && !strcmp(argv[1], "long-cut"))
        return cmd_long_cut(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0));
    fputs("usage: see the file header\n", stderr);
    return 64;
}
