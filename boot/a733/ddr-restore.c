/* SRAM-only admission and PHY restore for the pinned boot0 experiment.
 * Addresses and call order: docs/designs/dram-training-restore.md.
 * No runtime library, allocation, retraining or storage access. */
#include <stdint.h>
#include "restore-profile.h"

typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;
#ifdef CARD_RESTORE
#define RECORD ((const u8 *)0xa0000)
#else
#define RECORD ((const u8 *)0x87000)
#endif
#define MAIL ((volatile u32 *)0x86000)
#define PARAM ((volatile u32 *)0x831f8)
#define MUX ((volatile u16 *)0x0aaa0000)
#define UCCLK ((volatile u16 *)0x0aa80100) /* UcclkHclkEnables, CSR 0xc0080 */
#define LIMIT 0x6000u
/* Codes are shared with the host through the build manifest. The card
 * path's own stop codes are 12-14 (boot/a733/card-ddr-entry.S); 16 is a
 * pre-admission temperature refusal. */
enum { GEOMETRY=1, HEADER_CRC, PAYLOAD_CRC, CHIP, BOOT0, STRAP,
       READBACK, SIZE, MEMORY, HOOK, ENTRY, FINAL_READBACK=15, TEMP=16 };
#define TEMP_UNKNOWN_MC ((int32_t)0x80000000u)
#define TEMP_MIN_MC (-40000)
#define TEMP_MAX_MC 110000
#define MAX_TEMP_BAND_MC 50000u

static u32 word(const u8 *p) { return *(const u32 *)p; }
static u32 crc(const u8 *p, u32 n)
{
    u32 c = ~0u;
    while (n--) {
        c ^= *p++;
        for (u32 b = 0; b != 8; ++b)
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}
static void barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }

#ifdef CARD_RESTORE
u32 card_admit(const u8 *r, u32 apply, u32 temp_valid, int32_t temp_mc, u32 allow_unknown, u32 max_band_mc)
{
    const u8 *p = r + 128;
#else
u32 restore_admit(void)
{
    const u8 *r = RECORD, *p = r + 128;
#endif
    if (word(r) != 0x33375341 || word(r+4) != 0x4e525444 || word(r+8) != 1 || word(r+12) != 128)
        return GEOMETRY;
    if (crc(r, 124) != word(r+124)) return HEADER_CRC;
    u32 length = word(r+16);
    if (length > LIMIT-128) return GEOMETRY;
    if (crc(p, length) != word(r+20)) return PAYLOAD_CRC;
    for (u32 i = 100; i < 124; i += 4) if (word(r+i)) return GEOMETRY;
    for (u32 i = 0; i < 4; ++i)
        if (word(r+32+4*i) != ((volatile u32 *)0x03006200)[i]) return CHIP;
    if (word(r+48) != BOOT0_CHECKSUM) return BOOT0;
#ifndef CARD_RESTORE
    if (*(volatile u32 *)0x4700c != BOOT0_CHECKSUM) return BOOT0;
#endif
    if (word(r+52) != 5 || word(r+56) != STRAP_CRC || crc((const u8 *)PARAM,128) != STRAP_CRC)
        return STRAP;
    if (word(r+68) != 0x125f || word(r+72) != 12288)
        return GEOMETRY;
#ifdef CARD_RESTORE
    int32_t rec_temp = (int32_t)word(r+60);
    u32 rec_limit = word(r+64);
    if (rec_temp == TEMP_UNKNOWN_MC && !rec_limit) {
        if (!allow_unknown) return TEMP;
    } else {
        if (!temp_valid || !rec_limit || !max_band_mc || max_band_mc > MAX_TEMP_BAND_MC || rec_limit > max_band_mc)
            return TEMP;
        if (rec_temp < TEMP_MIN_MC || rec_temp > TEMP_MAX_MC || temp_mc < TEMP_MIN_MC || temp_mc > TEMP_MAX_MC)
            return TEMP;
        u32 diff = temp_mc >= rec_temp ? (u32)(temp_mc - rec_temp) : (u32)(rec_temp - temp_mc);
        if (diff > rec_limit) return TEMP;
    }
#else
    if (word(r+60) != 0x80000000 || word(r+64))
        return GEOMETRY;
#endif
    u32 runs = word(r+80), mo = word(r+84), mc = word(r+88), end = word(r+92);
    if (word(r+76) || word(r+96) || mc != PROFILE_COUNT || mo > length || end != length
            || mc*8 != length-mo || !runs || runs > mo/12) return GEOMETRY;
    for (u32 i = 0; i < PROFILE_COUNT; ++i) {
        const u8 *m = p+mo+8*i;
        if (word(m) != restore_profile[i].address || word(m+4) != restore_profile[i].mask)
            return GEOMETRY;
    }
    u32 offset = 0, index = 0;
    for (u32 run = 0; run < runs; ++run) {
        if (offset > mo || mo-offset < 8) return GEOMETRY;
        u32 address = word(p+offset), count = word(p+offset+4);
        offset += 8;
        if (!count || count > (mo-offset)/2 || count > PROFILE_COUNT+40-index) return GEOMETRY;
        for (u32 i = 0; i < count; ++i, ++index) {
            u32 wanted = index < 40 ? 0x83278+2*index : restore_profile[index-40].address;
            if (address != wanted) return GEOMETRY;
            address += 2;
        }
        offset += (count*2+3)&~3u;
    }
    if (offset != mo || index != PROFILE_COUNT+40 || word(p) != 0x83278 || word(p+4) != 40)
        return GEOMETRY;
#ifdef CARD_RESTORE
    if (!apply) return 0;
#endif
    /* No edit precedes complete admission. The first run contains 20 u32s. */
    for (u32 i = 0; i < 20; ++i) PARAM[32+i] = word(p+8+4*i);
    PARAM[30] &= ~4u;
    PARAM[27] = (PARAM[27] & ~0x3fff0000u) | 0x10000;
    PARAM[23] |= 0x80000000u;
    barrier();
    return 0;
}

#ifdef RESTORE_SURVEY
/* Diagnostic build only (tools/prepare-ddr.py --survey). The write pass
 * stores, for every profile entry, the value read before the write, the
 * value read straight after it, the value the readback pass reads after the
 * last write, and the mask, as four halfwords from SURVEY+64. The header
 * holds a magic word, the entries recorded, the hook-time PHY control words
 * (MicroContMuxSel before the helper clears it, then UcclkHclkEnables,
 * MicroReset, DctWriteProt and UctShadowRegs) and, in word 7, the number of
 * wide-memory halfwords rewritten with their stored values. Words 8-10 hold
 * 1 once the readback after init_DRAM starts, then the MicroContMuxSel and
 * UcclkHclkEnables values it found. The host decodes the survey with
 * tools/ddr-survey.py. */
#define SURVEY ((volatile u32 *)0x96000)
#define SURVEY_ENTRY ((volatile u16 *)0x96040)
#define SURVEY_MAGIC 0x59565253u /* "SRVY" */
#endif
#define PHY16(address) (*(volatile u16 *)(address))

/* Halfwords per stored word. The ACSM memory (CSR 0x41000-0x41fff) stores
 * 64-bit words and the PHY data memory (64 KiB from CSR 0x58000) 32-bit words.
 * APB writes 16 bits at a time; a halfword write is held until the word's
 * highest halfword is written, which stores the word, and reads return the
 * stored word until then (survey on port 3-1, 2026-10-31). boot0's PIE and
 * message-block loaders write every halfword in ascending order. */
static u32 word_bytes(u32 address)
{
    if (address - 0x0a982000u < 0x2000u) return 8;
    if (address - 0x0a9b0000u < 0x10000u) return 4;
    return 2;
}

/* Rewrites halfwords [from, to) with their stored values. */
static u32 refill(u32 from, u32 to)
{
    u32 n = 0;
    for (; from < to; from += 2, ++n) PHY16(from) = PHY16(from);
    return n;
}

/* One write pass, then one readback pass; restore_check runs the readback
 * pass again after init_DRAM. In a wide memory the pass writes
 * the whole word of each entry, in ascending halfword order: halfwords that
 * are not profile entries are rewritten with their stored values, so the
 * write of the highest halfword stores the restored word. The readback pass
 * follows the last write. A mismatch does not stop it: one board run names
 * every register that does not hold its value. Words 11-13 keep the first
 * mismatch, word 27 counts them and words 28-31 hold the next four as
 * (profile index << 16) | value read. A mismatch at the hook fails the
 * restore with READBACK, which then never resumes boot0; one after init_DRAM
 * fails it with FINAL_READBACK.
 *
 * After the hook boot0 stops the PHY microcontroller clock: its PIE stage
 * writes UcclkHclkEnables = 2 (0x5ae9a), and 0x57310 sets 3, reads the
 * message block, then writes 0 (0x5749a). With the clock off, the data memory
 * reads 0 over APB (port 3-1, 2026-10-31). Its contents are kept
 * (inferred: 0x57310 reads them after the PIE stage has stopped the clock). The readback after
 * init_DRAM therefore sets UcclkHclkEnables to 3 while it reads, as 0x57310
 * and the capture reader do, and then writes back the value it found. */
static u32 restore_phy(u32 write)
{
    const u8 *r = RECORD, *p = r+128;
    u32 offset, index, mismatches = 0;
#ifdef RESTORE_SURVEY
    if (write) {
        for (u32 i = 0; i < 16; ++i) SURVEY[i] = 0;
        SURVEY[2] = *MUX;
    } else {
        SURVEY[8] = 1;
        SURVEY[9] = *MUX;
    }
#endif
    *MUX = 0;
    barrier();
    u16 clocks = 0;
    if (!write) {
        clocks = *UCCLK;
#ifdef RESTORE_SURVEY
        SURVEY[10] = clocks;
#endif
        *UCCLK = 3;
        barrier();
    }
#ifdef RESTORE_SURVEY
    if (write) {
        SURVEY[3] = PHY16(0x0aa80100);
        SURVEY[4] = PHY16(0x0aaa0132);
        SURVEY[5] = PHY16(0x0aaa0062);
        SURVEY[6] = PHY16(0x0aaa0008);
        SURVEY[0] = SURVEY_MAGIC;
    }
#endif
    if (write) {
        u32 next = 0, refills = 0; /* First halfword of the open wide word not yet written. */
        offset = 88; index = 0;    /* Skip the admitted parameter run. */
        for (u32 run = 1; run < word(r+80); ++run) {
            u32 address = word(p+offset), count = word(p+offset+4);
            offset += 8;
            for (u32 i = 0; i < count; ++i, ++index, address += 2) {
                volatile u16 *reg = (volatile u16 *)address;
                u16 mask = restore_profile[index].mask;
                u16 expected = *(const u16 *)(p+offset+2*i);
                u32 width = word_bytes(address), base = address & ~(width-1);
                if (width > 2) refills += refill(next > base ? next : base, address);
                /* MMU/cache-off FEL accesses are ordered Device accesses. */
                u16 before = *reg;
                *reg = (before & ~mask) | (expected & mask);
                MAIL[8] = index+1;
#ifdef RESTORE_SURVEY
                SURVEY_ENTRY[4*index] = before;
                SURVEY_ENTRY[4*index+1] = *reg;
                SURVEY_ENTRY[4*index+3] = mask;
                SURVEY[1] = index+1;
#endif
                if (width > 2) {
                    u32 following = index+1 < PROFILE_COUNT ? restore_profile[index+1].address : 0;
                    next = address+2;
                    if (following - base >= width) {
                        refills += refill(next, base+width); /* Stores the word. */
                        next = base+width;
                    }
                }
            }
            offset += (count*2+3)&~3u;
        }
#ifdef RESTORE_SURVEY
        SURVEY[7] = refills;
#else
        (void)refills;
#endif
    }
    offset = 88; index = 0;
    for (u32 run = 1; run < word(r+80); ++run) {
        u32 address = word(p+offset), count = word(p+offset+4);
        offset += 8;
        for (u32 i = 0; i < count; ++i, ++index, address += 2) {
            u16 mask = restore_profile[index].mask;
            u16 expected = *(const u16 *)(p+offset+2*i);
            u16 actual = PHY16(address);
#ifdef RESTORE_SURVEY
            if (write) SURVEY_ENTRY[4*index+2] = actual;
#endif
            if ((actual ^ expected) & mask) {
                if (!mismatches) { MAIL[11] = address; MAIL[12] = expected; MAIL[13] = actual; }
                else if (mismatches < 5) MAIL[27+mismatches] = index << 16 | actual;
                MAIL[27] = ++mismatches;
            }
        }
        offset += (count*2+3)&~3u;
    }
    if (!write) *UCCLK = clocks;
    *MUX = 1;
    barrier();
    return !mismatches ? 0 : write ? READBACK : FINAL_READBACK;
}

u32 restore_write(void)
{
    if (MAIL[9]++) return HOOK;
    return restore_phy(1);
}

/* Low word of the 24 MHz system counter, which boot0's own timer reads. */
static u32 ticks(void)
{
    u32 low, high;
    __asm__ volatile("isb\n\tmrrc p15, 0, %0, %1, c14" : "=r"(low), "=r"(high));
    (void)high;
    return low;
}

/* Quick memory check after init_DRAM. With the MMU off, AArch32 reaches
 * DRAM only from 0x40000000 to 0xffffffff, the first 3 GiB of 12 GiB.
 * Address lines: a unique word at DRAM and at DRAM + 2^k for k = 2..31, then
 * the complements; a stuck or shorted line aliases two words. Data: sixteen
 * 4 KiB windows 192 MiB apart, each pass written to all windows before any
 * is read back: a rotating one, a rotating zero, address ^ 0xa55a5aa5 and its
 * complement, so every data bit is driven both ways next to unequal
 * neighbours. 65,616 distinct bytes; 262,392 bytes written and read. */
#define DRAM 0x40000000u
#define LINES 31u
#define WINDOWS 16u
#define STRIDE 0x0c000000u
#define WORDS 1024u
#define SEED 0xa55a5aa5u
static volatile u32 *line(u32 n) { return (volatile u32 *)(DRAM + (n ? 1u << (n+1) : 0)); }
static u32 fail(u32 read, volatile u32 *at, u32 expected, u32 actual)
{
    MAIL[10] = read; MAIL[11] = (u32)at; MAIL[12] = expected; MAIL[13] = actual;
    return MEMORY;
}
static u32 memory_check(void)
{
    u32 read = 0;
    for (u32 flip = 0; flip != 2; ++flip) {
        for (u32 n = 0; n < LINES; ++n) *line(n) = 0x01010101u*(n+1) ^ (0u-flip);
        barrier();
        for (u32 n = 0; n < LINES; ++n) {
            u32 expected = 0x01010101u*(n+1) ^ (0u-flip), actual = *line(n);
            read += 4;
            if (actual != expected) return fail(read, line(n), expected, actual);
        }
    }
    for (u32 pass = 0; pass < 4; ++pass) {
        u32 flip = 0u - (pass & 1), rotate = pass < 2;
        for (u32 w = 0; w < WINDOWS; ++w) {
            volatile u32 *at = (volatile u32 *)(DRAM + w*STRIDE), *end = at + WORDS;
            for (u32 one = 1; at != end; ++at, one = one << 1 | one >> 31)
                *at = (rotate ? one : (u32)at ^ SEED) ^ flip;
        }
        barrier();
        for (u32 w = 0; w < WINDOWS; ++w) {
            volatile u32 *at = (volatile u32 *)(DRAM + w*STRIDE), *end = at + WORDS;
            for (u32 one = 1; at != end; ++at, one = one << 1 | one >> 31) {
                u32 expected = (rotate ? one : (u32)at ^ SEED) ^ flip, actual = *at;
                read += 4;
                if (actual != expected) return fail(read, at, expected, actual);
            }
        }
    }
    MAIL[10] = read;
    return 0;
}

u32 restore_check(u32 size)
{
    MAIL[25] = ticks();
    if (MAIL[9] != 1 || MAIL[8] != PROFILE_COUNT) return HOOK;
    if (size != 12288) return SIZE;
    /* Cache-off entry is mandatory. Check again after opaque boot0 calls. */
    u32 control;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(control));
    if (control & 0x1005) return ENTRY;
    u32 failure = restore_phy(0);
    if (!failure) failure = memory_check();
    MAIL[26] = ticks();
    return failure;
}
