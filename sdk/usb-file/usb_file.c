#include "usb_file.h"

#define SECTOR 512u

static int read_blocks(void *context, uint64_t sector, uint32_t count, uint8_t *buffer)
{
    struct usb_file *f = context;
    if (sector >= f->volume.device.sectors || count > f->volume.device.sectors - sector ||
        count > f->max_blocks || ss_counter_ticks() / 24 >= f->until_us) return 0;
    for (;;) {
        uint64_t seen = ss_usb_generation();
        int r = ss_usb_storage_read(f->id, sector, count, buffer, (size_t)count * SECTOR);
        if (r) return r == 1;
        ss_usb_wait_since(seen, f->until_us);
        if (ss_counter_ticks() / 24 >= f->until_us) {
            f->pending_lba = sector;
            f->pending_count = count;
            return 0;
        }
    }
}

int usb_file_drain(struct usb_file *f, void *scratch, size_t capacity)
{
    if (!f->pending_count) return 1;
    size_t bytes = (size_t)f->pending_count * SECTOR;
    if (!scratch || capacity < bytes) return -1;
    if (!ss_usb_storage_read(f->id, f->pending_lba, f->pending_count, scratch, bytes)) return 0;
    f->pending_count = 0;
    return 1;
}

static uint32_t le32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Use the same primary partition types as fwr_probe. Only the read-only
 * FAT routines are available to applications. */
static int discover(struct usb_file *f, uint32_t *first, uint32_t *sectors)
{
    uint8_t *mbr = f->volume.dir_cache;
    if (!read_blocks(f, 0, 1, mbr)) return FAT32_IO;
    if (mbr[510] != 0x55 || mbr[511] != 0xaa) return FAT32_BAD_BOOT;
    const uint8_t *selected = NULL;
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t *e = mbr + 446 + 16 * i;
        if (e[4] != 0x0b && e[4] != 0x0c) continue;
        if (selected) return FAT32_UNSUPPORTED;
        selected = e;
        *first = le32(e + 8);
        *sectors = le32(e + 12);
        if ((e[0] & 0x7f) || !*first || *sectors < 2 ||
            (uint64_t)*first + *sectors > f->volume.device.sectors) return FAT32_BAD_BOOT;
    }
    /* With no FAT32 entry, let the boot sector checks identify a raw volume. */
    if (!selected) {
        *sectors = f->volume.device.sectors;
        return FAT32_OK;
    }
    /* Another partition must not claim any sector of the selected volume. */
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t *e = mbr + 446 + 16 * i;
        if (!e[4] || e == selected) continue;
        uint64_t start = le32(e + 8), length = le32(e + 12);
        if (length && start < (uint64_t)*first + *sectors && start + length > *first)
            return FAT32_BAD_BOOT;
    }
    return FAT32_OK;
}

int usb_file_open(struct usb_file *f, const struct ss_usb_storage_unit *unit,
                  uint32_t first, uint32_t sectors, const char *path, uint64_t until_us)
{
    if (!f) return FAT32_INVALID;
    f->max_blocks = f->pending_count = 0;
    if (!unit || !unit->id || !unit->blocks || !unit->max_blocks || !path) return FAT32_INVALID;
    if (unit->block_bytes != SECTOR) return FAT32_UNSUPPORTED;
    f->id = unit->id;
    f->max_blocks = unit->max_blocks;
    f->until_us = until_us;
    struct fat32_device dev = {f, read_blocks, unit->blocks};
    struct fat32_entry entry;
    struct fat32_file file;
    int r = FAT32_OK;
    if (!first && !sectors) {
        f->volume.device = dev;
        r = discover(f, &first, &sectors);
    }
    if (!r) r = fat32_mount(&f->volume, &dev, first, sectors);
    if (!r) r = fat32_lookup(&f->volume, path, &entry);
    if (!r) r = fat32_open(&f->volume, &entry, &file);
    if (!r) fat32_cursor_init(&f->cursor, &file);
    else f->max_blocks = 0;
    return r;
}

int usb_file_read(struct usb_file *f, void *buffer, size_t capacity, uint64_t until_us)
{
    if (!f || !f->max_blocks || !buffer || capacity < SECTOR) return FAT32_INVALID;
    uint32_t limit = f->max_blocks;
    if (capacity / SECTOR < limit) limit = capacity / SECTOR;
    f->until_us = until_us;
    /* A FAT cache miss must use this file's attachment and deadline even
     * if another file now occupies its original address. */
    f->volume.device.context = f;
    uint64_t sector, bytes;
    uint32_t count;
    int r = fat32_cursor_next(&f->volume, &f->cursor, limit, &sector, &count, &bytes);
    if (!r) return 0;
    if (r > 0 && read_blocks(f, sector, count, buffer)) return (int)bytes;
    f->max_blocks = 0;
    return r < 0 ? r : FAT32_IO;
}
