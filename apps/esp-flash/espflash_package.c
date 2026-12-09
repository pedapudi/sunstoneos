/* SPDX-License-Identifier: Apache-2.0 */
#include "espflash_package.h"
#include <string.h>

#define HEADER_BYTES 64u
#define REGION_BYTES 48u

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }

static int slice_read(void *context, uint32_t pos, void *buffer, uint32_t bytes)
{
    const struct espflash_package_slice *s = context;
    if(pos > s->bytes || bytes > s->bytes - pos) return -1;
    return s->package.read(s->package.context, s->base + pos, buffer, bytes);
}

int espflash_package_parse(struct espflash_package *p, struct espflash_source source, uint32_t bytes)
{
    uint8_t h[HEADER_BYTES];
    memset(p, 0, sizeof(*p));
    if(bytes < HEADER_BYTES || source.read(source.context, 0, h, HEADER_BYTES) || memcmp(h, "ESPF", 4) || le16(h + 4) != 1u)
        return ESPFLASH_BAD_REGION;
    p->region_count = le16(h + 6);
    p->total = le32(h + 8);
    memcpy(p->chip, h + 12, 16);
    memcpy(p->mac, h + 28, 6);
    p->has_mac = (le16(h + 34) & 1u) != 0;
    p->stay = (le16(h + 34) & 2u) != 0;
    p->console_offset = le32(h + 36);
    p->console_bytes = le32(h + 40);
    p->console_ms = le32(h + 44);
    p->interrupt_after = le32(h + 48);
    if(p->total != bytes || p->region_count > ESPFLASH_PACKAGE_REGIONS ||
       (uint64_t)HEADER_BYTES + (uint64_t)p->region_count * REGION_BYTES > bytes ||
       (uint64_t)p->console_offset + p->console_bytes > bytes)
        return ESPFLASH_BAD_REGION;
    p->target.chip = p->chip[0] ? p->chip : NULL;
    p->target.mac = p->has_mac ? p->mac : NULL;
    for(uint32_t i = 0; i < p->region_count; i++) {
        uint8_t e[REGION_BYTES];
        if(source.read(source.context, HEADER_BYTES + i * REGION_BYTES, e, REGION_BYTES)) return ESPFLASH_BAD_REGION;
        struct espflash_region *r = &p->region[i];
        uint32_t data = le32(e + 12);
        r->offset = le32(e);
        r->size = le32(e + 4);
        r->stored = le32(e + 8);
        r->encoding = le16(e + 16);
        r->block = le32(e + 20);
        r->inflate_max = le32(e + 24);
        memcpy(r->md5, e + 28, 16);
        if((uint64_t)data + r->stored > bytes) return ESPFLASH_BAD_REGION;
        p->slice[i] = (struct espflash_package_slice){source, data, r->stored};
        r->source = (struct espflash_source){slice_read, &p->slice[i]};
    }
    return ESPFLASH_OK;
}
