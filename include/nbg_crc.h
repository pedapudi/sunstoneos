#ifndef SUNSTONE_NBG_CRC_H
#define SUNSTONE_NBG_CRC_H
#include <stddef.h>
#include <stdint.h>

/* Reflected CRC-32/ISO-HDLC without the initial or final complement.
 * The A733 implements CRC32 on every core (docs/hardware/a733-facts.json).
 * Hosted tools also run on machines without that optional extension. */
#if defined(__AARCH64EL__) && !__STDC_HOSTED__ && !defined(NBG_CRC_SOFTWARE)
#include <arm_acle.h>
__attribute__((target("crc")))
static inline uint32_t nbg_crc_update(uint32_t value, const void *src, size_t bytes)
{
    const unsigned char *data = src;
    while (bytes && ((uintptr_t)data & 7)) { value = __crc32b(value, *data++); --bytes; }
    for (; bytes >= 8; data += 8, bytes -= 8) {
        /* Keep the aligned load even in strict-alignment builds, without
         * assuming the caller's storage has uint64_t effective type. */
        uint64_t chunk;
        __builtin_memcpy(&chunk, __builtin_assume_aligned(data, 8), sizeof chunk);
        value = __crc32d(value, chunk);
    }
    while (bytes--) value = __crc32b(value, *data++);
    return value;
}
#else
static inline uint32_t nbg_crc_update(uint32_t value, const void *src, size_t bytes)
{
    const unsigned char *data = src;
    /* Two four-bit steps per byte keep the read-only table at 64 bytes. */
    static const uint32_t table[16] = {
        0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac,
        0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
        0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
        0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c
    };
    while (bytes--) {
        value ^= *data++;
        value = table[value & 15] ^ (value >> 4);
        value = table[value & 15] ^ (value >> 4);
    }
    return value;
}
#endif
#endif
