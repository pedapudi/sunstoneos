/* Host model of the OS mounting the bench volume (checks/fat32-image.py): the disk image the runner builds
 * (tools/fat32_image.py), served from a file as the OS serves it from RAM, mounted the way apps/os/storage.c mounts the
 * card: fwr_probe finds the one FAT32 partition, fwr_mount mounts it. The read-only reader (drivers/storage/fat32_ro.c)
 * mounts the same partition.
 *   fat32-image IMAGE OUT PATH...   print "PATH SIZE" for each file read whole into OUT/<index>.bin, then create
 *                                   /output/result.bin with WRITE_BYTES bytes of a known pattern and unmount
 *   fat32-image IMAGE OUT           (no paths) read /output/result.bin back into OUT/result.bin */
#define _FILE_OFFSET_BITS 64
#include "fat32_rw.h"
#include "fat32_ro.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WRITE_BYTES 70000u
static int image_fd = -1;
static uint64_t dev_sectors;

static int dev_read(void *c, uint64_t s, uint32_t n, uint8_t *buf)
{
    (void)c;
    if (s + n > dev_sectors) { fprintf(stderr, "read outside the disk\n"); exit(3); }
    return pread(image_fd, buf, (size_t)n * 512, (off_t)s * 512) == (ssize_t)n * 512;
}
static int dev_write(void *c, uint64_t s, uint32_t n, const uint8_t *buf)
{
    (void)c;
    if (s + n > dev_sectors) { fprintf(stderr, "write outside the disk\n"); exit(3); }
    return pwrite(image_fd, buf, (size_t)n * 512, (off_t)s * 512) == (ssize_t)n * 512;
}
static int ro_read(void *c, uint64_t s, uint32_t n, uint8_t *buf) { return dev_read(c, s, n, buf); }

static uint8_t pattern(size_t i) { return (uint8_t)(i * 131u + (i >> 9)); }

int main(int argc, char **argv)
{
    if (argc < 3) { fputs("usage: see the file header\n", stderr); return 64; }
    image_fd = open(argv[1], O_RDWR); assert(image_fd >= 0);
    dev_sectors = (uint64_t)lseek(image_fd, 0, SEEK_END) / 512;
    struct fwr_config c = {0};
    c.device = (struct fwr_device){.read = dev_read, .write = dev_write, .sectors = dev_sectors};
    uint8_t sector[FWR_SECTOR];
    int rc = fwr_probe(&c.device, sector, &c.base, &c.sectors, &c.cluster_buffer_bytes, &c.recovery_bitmap_bytes);
    if (rc) { printf("probe %d\n", rc); return 1; }
    c.cluster_buffer = calloc(1, c.cluster_buffer_bytes);
    c.fat_window = calloc(1, 2u * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR);
    c.recovery_bitmap = calloc(1, c.recovery_bitmap_bytes);
    static struct fwr_volume v;
    if ((rc = fwr_mount(&v, &c))) { printf("mount %d\n", rc); return 1; }
    printf("mounted base=%llu sectors=%llu cluster=%zu\n", (unsigned long long)c.base, (unsigned long long)c.sectors,
           c.cluster_buffer_bytes);
    struct fat32 ro;
    struct fat32_device rodev = {.read = ro_read, .sectors = dev_sectors};
    printf("read-only mount %d\n", fat32_mount(&ro, &rodev, c.base, c.sectors));
    char path[512];
    if (argc == 3) {
        uint8_t *data = malloc(WRITE_BYTES + 1);
        size_t got = 0;
        rc = fwr_read(&v, "/output/result.bin", 0, data, WRITE_BYTES + 1, &got);
        snprintf(path, sizeof path, "%s/result.bin", argv[2]);
        FILE *out = fopen(path, "wb"); assert(out);
        fwrite(data, 1, got, out); fclose(out);
        free(data);
        printf("read /output/result.bin %d %zu\n", rc, got);
        return rc || fwr_unmount(&v);
    }
    for (int i = 3; i < argc; ++i) {
        uint64_t size = 0;
        if ((rc = fwr_exists(&v, argv[i], &size, NULL))) { printf("%s missing %d\n", argv[i], rc); return 1; }
        uint8_t *data = malloc(size + 1);
        size_t got = 0;
        if ((rc = fwr_read(&v, argv[i], 0, data, size + 1, &got)) || got != size) { printf("%s read %d\n", argv[i], rc); return 1; }
        snprintf(path, sizeof path, "%s/%d.bin", argv[2], i - 3);
        FILE *out = fopen(path, "wb"); assert(out);
        fwrite(data, 1, got, out); fclose(out);
        printf("%s %llu\n", argv[i], (unsigned long long)size);
        free(data);
    }
    /* The last level can hold files. A 257th directory would strand recovery. */
    char deep[2 * 256 + sizeof "//child"] = "";
    for (unsigned i = 0; i < 256; ++i) memcpy(deep + i * 2, "/a", 2);
    strcat(deep, "//child");
    uint64_t writes = v.wear.writes;
    assert(fwr_mkdir(&v, deep) == FWR_UNSUPPORTED && v.wear.writes == writes);
    static uint8_t buffer[1 << 16], body[WRITE_BYTES];
    for (size_t i = 0; i < sizeof body; ++i) body[i] = pattern(i);
    struct fwr_file f;
    if ((rc = fwr_open(&v, &f, "/output/result.bin", FWR_O_CREATE, 0, buffer, sizeof buffer))) { printf("open %d\n", rc); return 1; }
    for (size_t done = 0; done < sizeof body;) {
        size_t n = fwr_write(&f, body + done, sizeof body - done);
        if (!n && (rc = fwr_sync(&f))) { printf("sync %d\n", rc); return 1; }
        done += n;
    }
    if ((rc = fwr_sync(&f)) || (rc = fwr_close(&f)) || (rc = fwr_unmount(&v))) { printf("close %d\n", rc); return 1; }
    printf("wrote /output/result.bin %u\n", WRITE_BYTES);
    return 0;
}
