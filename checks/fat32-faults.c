/* Failures and power cuts in the FAT32 writer (drivers/storage/fat32_rw.c) on a RAM disk: a write refused in the middle of
 * an operation, then either more calls on the same mount or a new mount with recovery. */
#include "fat32_rw.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* One sector per cluster and 70,000 clusters: 547 FAT sectors, more than one FAT window (128). */
#define PART_BASE 2048u
#define RESERVED 32u
#define FATS 2u
#define FAT_SECS 560u
#define PART_SECTORS (RESERVED + FATS * FAT_SECS + 70000u)
#define TOTAL_SECTORS (PART_BASE + PART_SECTORS)
#define SPC 1u

static uint8_t *disk;
static int fail_write_after = -1;   /* -1: every write succeeds */
static int write_calls = 0;

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }

static void format_disk(void)
{
    memset(disk, 0, (size_t)TOTAL_SECTORS * 512u);
    uint8_t *mbr = disk;
    mbr[446 + 4] = 0x0c;
    put32(mbr + 446 + 8, PART_BASE);
    put32(mbr + 446 + 12, PART_SECTORS);
    mbr[510] = 0x55; mbr[511] = 0xaa;
    uint8_t *b = disk + (size_t)PART_BASE * 512u;
    b[0] = 0xeb; b[1] = 0x58; b[2] = 0x90;
    put16(b + 11, 512);
    b[13] = SPC;
    put16(b + 14, RESERVED);
    b[16] = FATS; b[21] = 0xf8;
    put32(b + 32, PART_SECTORS);
    put32(b + 36, FAT_SECS);
    put32(b + 44, 2);
    put16(b + 48, 1);
    b[510] = 0x55; b[511] = 0xaa;
    uint8_t *fsi = disk + (size_t)(PART_BASE + 1) * 512u;
    put32(fsi, 0x41615252u);
    put32(fsi + 484, 0x61417272u);
    put32(fsi + 488, 0xffffffffu);
    put32(fsi + 492, 2);
    put32(fsi + 508, 0xaa550000u);
    for (unsigned f = 0; f < FATS; ++f) {
        uint8_t *fat = disk + (size_t)(PART_BASE + RESERVED + f * FAT_SECS) * 512u;
        put32(fat + 0, 0x0ffffff8u);
        put32(fat + 4, 0x0fffffffu);
        put32(fat + 8, 0x0fffffffu);
    }
}

static int dev_read(void *ctx, uint64_t sector, uint32_t count, uint8_t *out)
{
    (void)ctx;
    if (sector + count > TOTAL_SECTORS) return 0;
    memcpy(out, disk + (size_t)sector * 512u, (size_t)count * 512u);
    return 1;
}

static int dev_write(void *ctx, uint64_t sector, uint32_t count, const uint8_t *in)
{
    (void)ctx;
    if (sector + count > TOTAL_SECTORS) return 0;
    if (fail_write_after >= 0 && write_calls >= fail_write_after) return 0;
    ++write_calls;
    memcpy(disk + (size_t)sector * 512u, in, (size_t)count * 512u);
    return 1;
}

static uint8_t cbuf[65536], fwin[2 * FWR_FAT_WINDOW_SECTORS * 512u], rbm[65536], fbuf[4096], fbuf2[4096], data[512];
static struct fwr_volume v;

static void mount(void)
{
    struct fwr_device dev = {.read = dev_read, .write = dev_write, .sectors = TOTAL_SECTORS};
    struct fwr_config cfg = {.device = dev, .cluster_buffer = cbuf, .fat_window = fwin, .recovery_bitmap = rbm};
    uint8_t sector[512];
    fail_write_after = -1;
    assert(!fwr_probe(&dev, sector, &cfg.base, &cfg.sectors, &cfg.cluster_buffer_bytes, &cfg.recovery_bitmap_bytes));
    assert(!fwr_mount(&v, &cfg));
}
static void fresh(void) { format_disk(); mount(); }
/* The next n writes succeed and every later one fails, until the next mount or allow(-1). */
static void allow(int n) { write_calls = 0; fail_write_after = n; }
static void create(const char *path, unsigned sectors)
{
    struct fwr_file f;
    assert(!fwr_open(&v, &f, path, FWR_O_CREATE, 0, fbuf, sizeof fbuf));
    for (unsigned i = 0; i < sectors; ++i)
        if (fwr_write(&f, data, 512) != 512) { assert(fwr_service(&f, 0) > 0); assert(fwr_write(&f, data, 512) == 512); }
    assert(!fwr_close(&f));
}
static int present(const char *path) { return fwr_exists(&v, path, NULL, NULL) == FWR_OK; }

int main(void)
{
    struct fwr_file f, g;
    disk = calloc(TOTAL_SECTORS, 512);
    assert(disk);
    memset(data, 0xaa, sizeof data);

    /* An append that fails at its directory entry has already lengthened the chain. The volume stays marked dirty through
     * its unmount, and the next mount makes the chain match the size again. */
    fresh(); create("/log.bin", 1);
    assert(!fwr_open(&v, &f, "/log.bin", FWR_O_APPEND, 0, fbuf, sizeof fbuf) && fwr_write(&f, data, 512) == 512);
    allow(3);                                       /* the data and both FAT copies, not the entry */
    assert(fwr_close(&f));
    allow(-1);
    assert(!fwr_unmount(&v));
    mount();
    assert(fwr_wear(&v)->recoveries == 1 && !fwr_open(&v, &f, "/log.bin", FWR_O_APPEND, 0, fbuf, sizeof fbuf) && !fwr_close(&f));
    /* A refused call that wrote nothing leaves a clean volume clean. */
    assert(fwr_mkdir(&v, "/log.bin") == FWR_EXISTS && !fwr_unmount(&v));
    mount();
    assert(!fwr_wear(&v)->recoveries);

    /* A FAT write that fails takes its edits with it: a read in another part of the FAT works. */
    fresh(); create("/big.bin", 20000);
    assert(!fwr_mkdir(&v, "/a"));
    allow(1);                                       /* the directory's cluster, not its FAT entry */
    assert(fwr_mkdir(&v, "/b"));
    uint8_t out[512]; size_t got = 0;
    assert(!fwr_read(&v, "/big.bin", 18000u * 512u, out, 512, &got) && got == 512 && !memcmp(out, data, 512));

    /* One file opens for writing once, by either of its names. */
    fresh(); create("/long_file_name.txt", 1);
    assert(!fwr_open(&v, &f, "/long_file_name.txt", FWR_O_APPEND, 0, fbuf, sizeof fbuf));
    assert(fwr_open(&v, &g, "/LONG_F~1.TXT", FWR_O_APPEND, 0, fbuf2, sizeof fbuf2) == FWR_BUSY);
    assert(!fwr_close(&f));

    /* USB setup closes the staged hostname before renaming it over the current one.
     * Stop at each publication write and remount without another clean shutdown. */
    for (int n = 0, done = 0; !done; ++n) {
        static const char target[] = "/sunstone/name", stage[] = "/sunstone/.name.tmp";
        fresh();
        assert(!fwr_mkdir(&v, "/sunstone"));
        assert(!fwr_open(&v, &f, target, FWR_O_CREATE, 0, fbuf, sizeof fbuf));
        assert(fwr_write(&f, "lab\n", 4) == 4 && !fwr_close(&f));
        assert(!fwr_checkpoint(&v));
        assert(!fwr_open(&v, &f, stage, FWR_O_CREATE, 0, fbuf, sizeof fbuf));
        assert(fwr_write(&f, "kitchen\n", 8) == 8 && !fwr_close(&f));
        allow(n);
        done = !fwr_rename(&v, stage, target);
        assert(done || write_calls == n);
        mount();
        assert(!fwr_read(&v, target, 0, out, sizeof out, &got));
        assert((!done && got == 4 && !memcmp(out, "lab\n", 4)) ||
               (got == 8 && !memcmp(out, "kitchen\n", 8)));
    }

    /* A cut at each write of a delete leaves the file whole or gone, never under its short name alone. */
    for (int n = 0, done = 0; !done; ++n) {
        static const char name[] = "/very_long_filename_spanning_sectors.txt";
        fresh();
        for (int i = 0; i < 14; ++i) { char p[16]; snprintf(p, sizeof p, "/f%02d.txt", i); create(p, 0); }
        create(name, 1);                            /* its entries lie in two sectors */
        allow(n);
        done = !fwr_unlink(&v, name);
        mount();
        assert(present(name) == present("/VERY_L~1.TXT") && (!done || !present(name)));
        if (!present(name)) create(name, 1);        /* what a cut leaves behind does not hide a new file of that name */
        assert(present(name));
    }

    /* Recovery of a tree with more directories than it can be deep, and a file at the end of each. */
    fresh();
    for (int i = 0; i < 300; ++i) { char p[32]; snprintf(p, sizeof p, "/d%03d", i); assert(!fwr_mkdir(&v, p)); }
    char path[256] = "/d150";
    for (int i = 0; i < 60; ++i) { strcat(path, "/n"); assert(!fwr_mkdir(&v, path)); }
    strcat(path, "/deep.bin"); create(path, 3); create("/d151/next.bin", 2); create("/d299/last.bin", 1);
    mount();
    assert(fwr_wear(&v)->recoveries == 1 && !fwr_wear(&v)->recovered_clusters);
    assert(present(path) && present("/d151/next.bin") && present("/d299/last.bin"));
    assert(!fwr_unmount(&v));

    puts("PASS fat32-faults: failed writes, cuts in hostname replacement and delete, two names of one file and a tree of 360 directories");
    return 0;
}
