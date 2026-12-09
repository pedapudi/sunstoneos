/* SPDX-License-Identifier: Apache-2.0 */
/* The package that apps/esp-flash/package.py writes: regions, the chip and device they are for, and an optional console
 * check. The parser reads it through an espflash_source, so a package in a session input and one in a file on the card
 * parse the same way. */
#ifndef ESPFLASH_PACKAGE_H
#define ESPFLASH_PACKAGE_H
#include "espflash.h"

/* A package's regions are at most this many: the size of the region table an application keeps. */
#define ESPFLASH_PACKAGE_REGIONS 16u

struct espflash_package {
    uint32_t total, region_count, console_offset, console_bytes, console_ms;
    uint32_t interrupt_after;   /* fault injection: stored bytes after which the writer stops (0: never), see main.c */
    char chip[17];
    uint8_t mac[6];
    int has_mac;
    int stay;                   /* flags bit 1: leave the chip in its loader after writing */
    struct espflash_target target;
    struct espflash_region region[ESPFLASH_PACKAGE_REGIONS];
    /* Each region reads its stored bytes at its own data offset in the package. */
    struct espflash_package_slice { struct espflash_source package; uint32_t base, bytes; } slice[ESPFLASH_PACKAGE_REGIONS];
};

/* Parse a package of `bytes` bytes from `source`. Returns ESPFLASH_OK, or ESPFLASH_BAD_REGION for a package whose header
 * or region table does not fit its length. Region layout rules are espflash_write's to check. */
int espflash_package_parse(struct espflash_package *package, struct espflash_source source, uint32_t bytes);
#endif
