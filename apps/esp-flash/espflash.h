/* SPDX-License-Identifier: Apache-2.0 */
/* espflash: write any set of flash regions to an Espressif microcontroller attached over USB serial, check each region's MD5
 * on the chip and start the new firmware. An application component: link it into an application with
 * apps/esp-flash/component.cmake. It drives Espressif's esp-serial-flasher (Apache-2.0) through a port layer on the
 * SunstoneOS USB serial class (espflash_port.c). README.md beside this file is the guide.
 *
 * Every call returns an espflash_status; ESPFLASH_OK is 0. Nothing prints. The report (struct espflash_report) records
 * what was found and done, including the esp-serial-flasher error behind a failure. */
#ifndef ESPFLASH_H
#define ESPFLASH_H
#include <stddef.h>
#include <stdint.h>
#include "esp_loader.h"

enum espflash_status {
    ESPFLASH_OK = 0,
    ESPFLASH_NO_DEVICE,          /* no attached USB serial device answered with an identity a part declares */
    ESPFLASH_WRONG_DEVICE,       /* the device's MAC is not the one the caller named */
    ESPFLASH_NO_SYNC,            /* the ROM loader did not answer SYNC after the download-mode reset */
    ESPFLASH_WRONG_CHIP,         /* the chip is not the one the caller named */
    ESPFLASH_UNSUPPORTED_CHIP,   /* no part entry (espflash_parts.c) describes the detected chip */
    ESPFLASH_SECURE_DOWNLOAD,    /* secure download mode: the ROM refuses the loader commands this needs */
    ESPFLASH_SECURE_BOOT,        /* secure boot is enabled: an unsigned image would not boot */
    ESPFLASH_FLASH_ENCRYPTED,    /* flash encryption is enabled: plaintext writes would not run */
    ESPFLASH_BAD_REGION,         /* a region is empty, not sector aligned, not word sized or of an unknown encoding */
    ESPFLASH_OVERLAP,            /* two regions' erase spans overlap */
    ESPFLASH_PAST_END,           /* a region ends beyond the flash size read from the chip */
    ESPFLASH_SOURCE,             /* a region's source could not supply its bytes */
    ESPFLASH_WRITE,              /* a write did not complete after the retries and re-syncs */
    ESPFLASH_MD5,                /* the chip's MD5 of a written region differs from the region's MD5 */
    ESPFLASH_RESET,              /* the device did not come back after the reset into the firmware */
    ESPFLASH_STATE,              /* a call out of order (for example a write before a connect) */
};

/* Where a region's stored bytes come from: read `bytes` at `pos` into `buffer`, returning 0 on success. Session inputs use
 * espflash_memory_source; a file on the card uses a read over the SDK file API (README.md shows one). */
struct espflash_source {
    int (*read)(void *context, uint32_t pos, void *buffer, uint32_t bytes);
    void *context;
};
struct espflash_memory { const uint8_t *base; size_t bytes; };
struct espflash_source espflash_memory_source(struct espflash_memory *memory);

enum { ESPFLASH_RAW = 0, ESPFLASH_ZLIB = 1 };
/* One region: `size` flash bytes at `offset`, whose MD5 is `md5`. A raw region stores those bytes; a zlib region stores one
 * zlib stream of them, `stored` bytes long, sent in `block`-byte pieces, none of which inflates to more than `inflate_max`
 * bytes (apps/esp-flash/package.py computes both). */
struct espflash_region {
    uint32_t offset, size, stored;
    uint32_t encoding, block, inflate_max;
    uint8_t md5[16];
    struct espflash_source source;
};

/* What the caller requires of the device. chip: a part name ("esp32s3"), or NULL for any supported part. mac: the one
 * device the regions are for, or NULL. */
struct espflash_target { const char *chip; const uint8_t *mac; };

enum { ESPFLASH_MAX_REPORTED_REGIONS = 16 };
struct espflash_region_report {
    uint32_t offset, size, status, attempts;
    uint64_t write_us, verify_us;
};
struct espflash_report {
    uint32_t status, loader_error, failed_region, resyncs;
    uint32_t chip_id, revision, flash_bytes, stub;
    uint16_t vid, pid; uint8_t mac[6];
    uint16_t cancels;            /* requests cancelled at their deadline (lost packets, not drops) */
    char part[16];
    uint64_t connect_us, reset_us;
    uint32_t regions, drops;     /* drops: times the device left the bus, resets included */
    struct espflash_region_report region[ESPFLASH_MAX_REPORTED_REGIONS];
};

/* Per-part facts (espflash_parts.c): what identifies the part, what the ROM needs after connecting over USB, and which eFuse
 * bits mean the chip must be refused. Adding a variant that esp-serial-flasher supports is one more entry. */
struct espflash_register_write { uint32_t address, value, mask; };
struct espflash_part {
    const char *name;
    target_chip_t chip;
    const esp_stub_t *stub;                 /* flasher stub, or NULL to stay on the ROM loader */
    uint16_t usb_vid, usb_pid;              /* the part's built-in USB serial (USB-Serial-JTAG), 0 if none */
    const struct espflash_register_write *after_connect;   /* loader-session register writes, in order */
    size_t after_connect_count;
    uint32_t secure_boot_reg, secure_boot_mask;            /* eFuse read registers; refusal when any masked bit is set */
    uint32_t crypt_cnt_reg, crypt_cnt_mask;                /* flash encryption when the count has an odd number of bits */
};
const struct espflash_part *espflash_part_for_chip(target_chip_t chip);
const struct espflash_part *espflash_part_for_usb(uint16_t vid, uint16_t pid);

struct espflash_port;
struct espflash {
    struct espflash_port *port;
    esp_loader_t loader;
    const struct espflash_part *part;
    struct espflash_target target;
    struct espflash_report *report;
    int connected;
};

/* Find the device, reset it into ROM download mode, synchronize, identify the chip, refuse a locked or wrong one, and load
 * the part's flasher stub. */
int espflash_connect(struct espflash *flash, struct espflash_port *port, const struct espflash_target *target,
                     struct espflash_report *report);
/* Check every region against the others and the detected flash size, then write and MD5-check each in order. A block is
 * retried with its sequence number; a region whose blocks keep failing starts again from its begin command; a device
 * that drops off the bus is re-synchronized and the region rewritten. */
int espflash_write(struct espflash *flash, const struct espflash_region *regions, size_t count);
/* Reset the chip into its flash firmware and wait for it to enumerate again. */
int espflash_run(struct espflash *flash);

/* Timeouts, derived from esptool 5.4 (esptool/loader.py), which sizes them from SPI NOR erase and program times: 40 s per
 * MB erased and written, 8 s per MB hashed, never less than 3 s. ESPFLASH_TIMEOUT_MS is that rule. */
enum { ESPFLASH_MIN_TIMEOUT_MS = 3000, ESPFLASH_ERASE_WRITE_MS_PER_MB = 40000, ESPFLASH_MD5_MS_PER_MB = 8000 };
uint32_t espflash_timeout_ms(uint32_t ms_per_mb, uint64_t bytes);
/* Parse a USB-Serial-JTAG serial number ("02:00:00:00:00:01"); 1 when it is a MAC. */
int espflash_serial_mac(const char *text, uint8_t mac[6]);
#endif
