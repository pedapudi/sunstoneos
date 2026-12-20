#ifndef SUNSTONE_SD_BOOT_WRITE_PROBE_H
#define SUNSTONE_SD_BOOT_WRITE_PROBE_H
/* Wire formats of the bench-only microSD boot-area writer probe
 * (apps/sd-boot-write-probe/README.md).
 *
 * The runner packs the two admitted storage_boot_area inputs (the version 3
 * bounds blob from tools/storage_bounds.py and the raw-extent input from
 * write_extent_input) into struct sbw_input (tools/board_probe.py). The probe
 * verifies the card, bounds, extent class and backup hash before binding the
 * bounds object or issuing any write command, writes header-last with
 * read-back, closes the card and returns struct sbw_report through the native
 * probe ABI. */
#include <stdint.h>

#define SBW_INPUT_MAGIC  UINT64_C(0x3157425350445353)   /* "SSDPBSW1" LE */
#define SBW_REPORT_MAGIC UINT64_C(0x3152425350445353)   /* "SSDPBSR1" LE */
#define SBW_INPUT_VERSION  1u
#define SBW_REPORT_VERSION 1u

#define SBW_MAX_BOUNDS     1000u   /* 24-byte header + 1000 bytes = 1024 bytes before extent[] */
#define SBW_EXTENT_HEADER  512u    /* write_extent_input header: u32 mode(10), u32 0, u64 first, zeros */
#define SBW_EXTENT_MODE    10u
#define SBW_MAX_SECTORS    1024u   /* 512 KiB max candidate; fits first stage (482..496), TOC1 (96), records (128) */
#define SBW_MAX_EXTENT     (SBW_EXTENT_HEADER + SBW_MAX_SECTORS * 512u)

struct sbw_input {
    uint64_t magic;
    uint32_t version, reserved;
    uint32_t bounds_bytes, extent_bytes;
    uint8_t bounds[SBW_MAX_BOUNDS];
    uint8_t extent[SBW_MAX_EXTENT];
};
_Static_assert(sizeof(struct sbw_input) == 24u + SBW_MAX_BOUNDS + SBW_MAX_EXTENT, "input wire size");
_Static_assert(sizeof(struct sbw_input) <= 1024u * 1024u, "fits native probe 1 MiB input limit");

enum sbw_status {
    SBW_OK = 0,
    SBW_ERR_SETUP = 1,          /* probe setup, task creation or PMIC binding failed */
    SBW_ERR_PLATFORM = 2,       /* SD0 native adapter or platform initialization failed */
    SBW_ERR_IDENTIFY = 3,       /* card identification failed */
    SBW_ERR_CARD = 4,           /* card info query failed */
    SBW_ERR_SD_STATUS = 5,      /* ACMD13 SD Status read failed */
    SBW_ERR_INPUT = 6,          /* probe input envelope invalid (magic, version, lengths) */
    SBW_ERR_BOUNDS_PARSE = 7,   /* bounds blob invalid or not v3 boot-area shape (1 write, backup 0:1 16:496) */
    SBW_ERR_EXTENT = 8,         /* raw-extent header invalid, mode != 10, or first/length differs from bounds */
    SBW_ERR_EXTENT_CLASS = 9,   /* extent outside admit_boot_area classes, overlaps partition, or invalid MBR move */
    SBW_ERR_CID = 10,           /* card is not sector-addressed or card CID differs from blob's CID */
    SBW_ERR_MBR = 11,           /* sector 0 read failed or MBR does not hold exactly one FAT32 entry */
    SBW_ERR_BACKUP_READ = 12,   /* card read error while re-reading backup sectors */
    SBW_ERR_BACKUP_HASH = 13,   /* card backup sectors do not hash to blob's backup_sha256 */
    SBW_ERR_BIND = 14,          /* a733_mmc_platform_native_bind_bounds refused */
    SBW_ERR_WRITE = 15,         /* card write command failed (detail = failing sector) */
    SBW_ERR_READ = 16,          /* card read-back failed (detail = failing sector) */
    SBW_ERR_MISMATCH = 17,      /* read-back differed from expected bytes (first sector left zero when staged) */
    SBW_ERR_SECTOR0 = 18,       /* post-write sector 0 differed from expected */
    SBW_ERR_MOUNT = 19,         /* post-write read-only FAT32 mount failed (detail = fat32_mount status) */
    SBW_ERR_QUIET = 20,         /* PMIC or locks not quiet before card close */
    SBW_ERR_CLOSE = 21,         /* card close failed */
};

enum sbw_step {
    SBW_STEP_NONE = 0,
    SBW_STEP_SETUP = 1,
    SBW_STEP_CONSTRUCT = 2,
    SBW_STEP_IDENTIFY = 3,
    SBW_STEP_CARD = 4,
    SBW_STEP_SD_STATUS = 5,
    SBW_STEP_INPUT = 6,
    SBW_STEP_BOUNDS_PARSE = 7,
    SBW_STEP_EXTENT = 8,
    SBW_STEP_EXTENT_CLASS = 9,
    SBW_STEP_CID = 10,
    SBW_STEP_MBR = 11,
    SBW_STEP_BACKUP_VERIFY = 12,
    SBW_STEP_BIND = 13,
    SBW_STEP_ZERO_FIRST = 14,       /* write zeros to first sector and verify zeros */
    SBW_STEP_WRITE_REST = 15,       /* write sectors 1..count-1 */
    SBW_STEP_VERIFY_REST = 16,      /* read back sectors 1..count-1 and compare */
    SBW_STEP_WRITE_FIRST = 17,      /* write first sector (or MBR directly when first == 0) */
    SBW_STEP_VERIFY_ALL = 18,       /* read back sectors 0..count-1, compare and hash */
    SBW_STEP_REZERO = 19,           /* re-zero first sector after final read-back mismatch */
    SBW_STEP_VERIFY_SECTOR0 = 20,   /* re-read sector 0 and verify unchanged (or equal to candidate for MBR) */
    SBW_STEP_MOUNT = 21,            /* read-only FAT32 mount verification of the MBR partition */
    SBW_STEP_CLOSE = 22,
    SBW_STEP_DONE = 23,
};

struct sbw_report {
    uint64_t magic, version;
    uint64_t status;                  /* enum sbw_status (0 = OK) */
    uint64_t failing_step;            /* enum sbw_step (0 when status == 0) */
    uint64_t last_step;               /* highest enum sbw_step reached */
    uint64_t detail;                  /* sector number, fat32 status, or sub-reason */
    uint64_t extent_first;            /* first sector of admitted write extent */
    uint64_t extent_sectors;          /* sector count of admitted write extent */
    uint64_t backup_sectors_read;     /* backup sectors read during verify (497 on pass) */
    uint64_t written_bytes;           /* total bytes written (including zeroing of first sector) */
    uint64_t write_pieces;            /* number of write commands issued (0 on any pre-write refusal) */
    uint64_t mismatches;              /* differing bytes on read-back */
    uint64_t first_mismatch;          /* byte offset in extent of first mismatch */
    uint64_t first_sector_rezeroed;   /* 0: not needed; 1: re-zeroed and verified zero; 2: re-zero failed */
    uint64_t sector0_expected;        /* 1: post-write sector 0 matched expected */
    uint64_t fat_mount_status;        /* fat32_mount result (0 = FAT32_OK) */
    uint64_t identified_us, elapsed_us;
    uint64_t write_ticks, readback_ticks; /* 24 MHz counter ticks */
    uint64_t cid[4], csd[4], ocr, rca, card_sectors, mode, card_hz;
    uint64_t baseline_start[16], baseline_end[16];
    uint64_t clock_off, pmic_parked;
    uint64_t platform_fault;          /* fault_line | fault_why << 16 | stage << 24 | fault << 32 */
    uint64_t stop_word;               /* fault record stop word */
    uint8_t candidate_sha256[32];     /* SHA-256 of candidate sectors in input */
    uint8_t readback_sha256[32];      /* SHA-256 of whole extent read back from card */
};
_Static_assert(sizeof(struct sbw_report) == 616u, "report wire size");

#endif
