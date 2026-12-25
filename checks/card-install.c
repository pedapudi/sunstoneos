/* Host model of apps/card-install: its main.c compiled unchanged against a card image file and a stub of the OS kit.
 * Every write passes the card's write fence as the SD0 owner binds it (apps/os/sd_owner.c): the fence is built from the
 * image's own sector 0 with drivers/storage/a733_storage_fence.c, bound in drivers/storage/a733_storage_bounds.c, renewed
 * with a boot target's window by ss_card_boot_begin and without it by ss_card_boot_end, and a write that the bounds object
 * does not allow fails as the controller refuses it (the model also stops with status 4, so a refused write cannot pass
 * unnoticed). The input is read from a host file as /input/install. ss_finish writes the result to RESULT and exits 0.
 * With CUT=N the N-th write command writes the first half of its sectors and the process exits with 77: a reset in the
 * middle of a write. With NETWORK=FILE the bench volume holds that file as the run's Wi-Fi network; once the installer has
 * finished, no buffer it had may hold the first or last half of the file's key, or the start of its password. Usage:
 *   card-install IMAGE INPUT RESULT */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "../apps/card-install/main.c"
#include "a733_storage_bounds.h"
#include "a733_storage_fence.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static int image_fd, input_fd = -1;
static uint64_t card_sectors, writes;
static long cut;
static const char *input_path, *result_path;
static struct { uint8_t *base; uint64_t bytes; } regions[8];
static unsigned region_count;
static const uint32_t cid[4] = {0x27504853u, 0x44333247u, 0x12000002u, 0x9d014c47u};
static struct a733_storage_bounds bounds;
/* Two blobs, as apps/os/large_sd.c hw_fence_renew keeps them: the bounds object refuses a bound blob that changes. */
static uint8_t blobs[2][A733_STORAGE_FENCE_BYTES];
static unsigned current;
static int opened, window_open;

int ss_main_task(unsigned priority, uint32_t stack_bytes, uint32_t affinity) { (void)priority; (void)stack_bytes; (void)affinity; return 0; }
void ss_progress(void) {}
static uint8_t given[SS_CARD_NETWORK_BYTES];
int ss_card_network(uint8_t record[SS_CARD_NETWORK_BYTES])
{
    const char *path = getenv("NETWORK");
    if (!path) return 0;
    if (pread(open(path, O_RDONLY), given, sizeof given, 0) != (ssize_t)sizeof given) exit(7);
    memcpy(record, given, sizeof given);
    return 1;
}
static void no_key_left(void)
{
    if (!getenv("NETWORK")) return;
    for (unsigned i = 0; i < region_count; ++i)
        for (unsigned k = 64; k <= 96; k += 16)
            if (memmem(regions[i].base, regions[i].bytes, given + k, 16)) { fprintf(stderr, "region %u holds the key\n", i); exit(8); }
    if (memmem(&r, sizeof r, given + 64, 16) || memmem(network, sizeof network, given + 64, 16)) exit(8);
}
void ss_finish(const void *res, size_t bytes)
{
    no_key_left();
    FILE *f = fopen(result_path, "wb");
    if (!f || fwrite(res, 1, bytes, f) != bytes) exit(5);
    fclose(f);
    fprintf(stderr, "writes %llu\n", (unsigned long long)writes);
    exit(0);
}
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{
    (void)access;
    const uint64_t rounded = (bytes + (2u << 20) - 1) & ~(uint64_t)((2u << 20) - 1);
    *base = aligned_alloc(2u << 20, rounded);
    if (!*base) return SS_MEMORY_NO_SPACE;
    memset(*base, 0, rounded);
    if (region_count == 8) exit(9);
    regions[region_count].base = *base;
    regions[region_count++].bytes = rounded;
    return SS_MEMORY_OK;
}
int ss_file_stat(const char *path, uint64_t *size, int *directory)
{
    struct stat st;
    if (strcmp(path, INPUT) || stat(input_path, &st)) return -2;
    *size = (uint64_t)st.st_size; *directory = 0;
    return 0;
}
int ss_file_open(const char *path, unsigned flags)
{
    if (strcmp(path, INPUT) || flags != SS_FILE_READ) return -2;
    return input_fd = open(input_path, O_RDONLY);
}
long ss_file_read(int fd, uint64_t offset, void *data, size_t bytes) { return pread(fd, data, bytes, (off_t)offset); }
int ss_file_close(int fd) { return close(fd); }

static int dev_read(void *c, uint64_t s, uint32_t n, uint8_t *buf)
{
    (void)c;
    if (!n || s > card_sectors || n > card_sectors - s) return 0;
    return pread(image_fd, buf, (size_t)n * 512, (off_t)s * 512) == (ssize_t)n * 512;
}
static int dev_write(void *c, uint64_t s, uint32_t n, const uint8_t *buf)
{
    (void)c;
    if (!a733_storage_bounds_allows(&bounds, s, n)) {
        fprintf(stderr, "the fence refused a write of %u sectors at %llu\n", n, (unsigned long long)s);
        exit(4);
    }
    if (++writes == (uint64_t)cut) {
        (void)pwrite(image_fd, buf, (size_t)(n + 1) / 2 * 512, (off_t)s * 512);
        _exit(77);
    }
    return pwrite(image_fd, buf, (size_t)n * 512, (off_t)s * 512) == (ssize_t)n * 512;
}
int ss_card_open(void *region_base, size_t bytes, struct fwr_device *d)
{
    (void)region_base; (void)bytes;
    if (opened) return -EBUSY;
    uint8_t mbr[512];
    if (pread(image_fd, mbr, 512, 0) != 512) return -ENODEV;
    const size_t n = a733_storage_fence_build(mbr, card_sectors, cid, NULL, blobs[current]);
    opened = 1;
    *d = (struct fwr_device){.read = dev_read, .write = dev_write, .sectors = card_sectors, .au_sectors = 8192,
                             .max_write_sectors = 256};
    if (!n) return 1;
    if (!a733_storage_bounds_parse(&bounds, blobs[current], n) || !a733_storage_bounds_verify(&bounds, NULL, NULL)) exit(6);
    return 2;
}
static int renew(const struct a733_storage_fence_window *w)
{
    uint8_t mbr[512];
    if (pread(image_fd, mbr, 512, 0) != 512) return 0;
    const size_t n = a733_storage_fence_build(mbr, card_sectors, cid, w, blobs[current ^ 1u]);
    if (!n || !a733_storage_bounds_renew(&bounds, blobs[current ^ 1u], n)) return 0;
    current ^= 1u;
    return 1;
}
uint32_t ss_card_boot_unit(void) { return (uint32_t)strtoul(getenv("BOOT_UNIT"), NULL, 10); }
int ss_card_boot_begin(unsigned target, uint64_t first, uint64_t sectors)
{
    const struct a733_storage_fence_window w = {target, first, sectors, ss_card_boot_unit()};
    if (!opened || window_open || !a733_storage_fence_window_valid(&w) || !renew(&w)) return 0;
    return window_open = 1;
}
int ss_card_boot_write(uint64_t sector, uint32_t count, const void *data)
{
    return window_open && dev_write(NULL, sector, count, data);
}
int ss_card_boot_end(void)
{
    if (!window_open || !renew(NULL)) return 0;
    window_open = 0;
    return 1;
}

int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    image_fd = open(argv[1], O_RDWR);
    struct stat st;
    if (image_fd < 0 || fstat(image_fd, &st)) return 2;
    card_sectors = (uint64_t)st.st_size / 512;
    input_path = argv[2]; result_path = argv[3];
    cut = getenv("CUT") ? strtol(getenv("CUT"), 0, 0) : 0;
    card_install_main();
    return 3;
}
