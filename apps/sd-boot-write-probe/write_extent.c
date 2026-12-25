#include "write_extent.h"
#include "a733_storage_digest.h"
#include "a733_storage_fence.h"
#include "fat32_ro.h"
#include <string.h>

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (8 * i);
    return v;
}
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void tick_progress(const struct sbw_ops *ops)
{
    if (ops->progress) ops->progress(ops->context);
}
static uint64_t read_ticks(const struct sbw_ops *ops)
{
    return ops->ticks ? ops->ticks(ops->context) : 0;
}

static enum sbw_status fail_at(struct sbw_report *r, enum sbw_step step, enum sbw_status status, uint64_t detail)
{
    if (r->last_step < (uint64_t)step) r->last_step = step;
    r->failing_step = step;
    r->status = status;
    r->detail = detail;
    return status;
}

/* Parse the MBR's single FAT32 partition entry (type 0x0B or 0x0C), matching
 * tools/storage_bounds.py mbr_partition_start and a733_storage_fence_partition. */
static int parse_mbr_fat32(const uint8_t mbr[512], uint64_t card_sectors,
                           unsigned *index_out, uint64_t *start_out, uint64_t *count_out)
{
    if (mbr[510] != 0x55u || mbr[511] != 0xaau) return 0;
    unsigned found = 0, idx = 0;
    uint64_t start = 0, count = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t *e = mbr + 446u + 16u * i;
        if (e[4] == 0x0bu || e[4] == 0x0cu) {
            idx = i;
            start = le32(e + 8);
            count = le32(e + 12);
            ++found;
        }
    }
    if (found != 1 || !start || !count || start > card_sectors || count > card_sectors - start) return 0;
    *index_out = idx;
    *start_out = start;
    *count_out = count;
    return 1;
}

/* The only sector-zero candidate is a blank MBR with one FAT32 LBA entry.
 * The live capacity must agree with the independently identified size. */
static int scratch_mbr(const uint8_t *mbr, uint64_t sectors)
{
    uint32_t count = le32(mbr + 458);
    if (!count || le32(mbr + 454) != A733_STORAGE_FENCE_FLOOR ||
        A733_STORAGE_FENCE_FLOOR + count != sectors || sectors > (UINT64_C(1) << 32)) return 0;
    for (unsigned i = 0; i < 510; ++i) {
        if (i >= 454 && i < 462) continue;
        if (mbr[i] != (i == 450 ? 0x0c : 0)) return 0;
    }
    return mbr[510] == 0x55 && mbr[511] == 0xaa;
}

struct backup_ctx {
    const struct sbw_ops *ops;
    struct sbw_report *report;
    int io_error;
    uint64_t fail_sector;
};

static int backup_read_sector(void *context, uint64_t sector, uint8_t *out)
{
    struct backup_ctx *c = context;
    if ((c->report->backup_sectors_read & 15u) == 0) tick_progress(c->ops);
    if (c->ops->read(c->ops->context, sector, 1, out) != 1) {
        c->io_error = 1;
        c->fail_sector = sector;
        return 0;
    }
    ++c->report->backup_sectors_read;
    return 1;
}

/* Write candidate sectors [from, to) (or zeros when src is NULL) at first + from,
 * in chunks up to ops->piece_sectors. */
static int write_range(const struct sbw_ops *ops, uint8_t *scratch, struct sbw_report *r,
                       const uint8_t *src, uint64_t first, uint64_t from, uint64_t to, uint64_t *fail_sector)
{
    uint32_t piece = ops->piece_sectors;
    for (uint64_t done = from; done < to; ) {
        uint32_t n = to - done < piece ? (uint32_t)(to - done) : piece;
        if (src) memcpy(scratch, src + done * 512u, (size_t)n * 512u);
        else memset(scratch, 0, (size_t)n * 512u);
        tick_progress(ops);
        if (ops->write(ops->context, first + done, n, scratch) != 1) {
            *fail_sector = first + done;
            return 0;
        }
        done += n;
        r->written_bytes += (uint64_t)n * 512u;
        ++r->write_pieces;
    }
    return 1;
}

/* Read sectors [from, to) at first + from, compare with want (or zeros when want
 * is NULL), and optionally hash into digest. Returns 1 on I/O success (mismatches
 * recorded in *mismatches / *first_mismatch), 0 on card read error. */
static int read_compare(const struct sbw_ops *ops, uint8_t *scratch,
                        const uint8_t *want, uint64_t first, uint64_t from, uint64_t to,
                        struct storage_digest *digest, uint64_t *mismatches, uint64_t *first_mismatch,
                        uint64_t *fail_sector)
{
    uint32_t piece = ops->piece_sectors;
    for (uint64_t done = from; done < to; ) {
        uint32_t n = to - done < piece ? (uint32_t)(to - done) : piece;
        tick_progress(ops);
        if (ops->read(ops->context, first + done, n, scratch) != 1) {
            *fail_sector = first + done;
            return 0;
        }
        size_t bytes = (size_t)n * 512u;
        if (digest) (void)storage_digest_add(digest, scratch, bytes);
        for (size_t i = 0; i < bytes; ++i) {
            uint8_t expect = want ? want[done * 512u + i] : 0u;
            if (scratch[i] != expect) {
                if (!(*mismatches)++) *first_mismatch = done * 512u + i;
            }
        }
        done += n;
    }
    return 1;
}

static int fat_ro_read(void *context, uint64_t sector, uint32_t count, uint8_t *out)
{
    const struct sbw_ops *ops = context;
    if (!count || count > ops->piece_sectors) return 0;
    tick_progress(ops);
    return ops->read(ops->context, sector, count, out) == 1;
}

enum sbw_status sbw_execute(const struct sbw_input *input, const struct sbw_card *card,
                            const struct sbw_ops *ops, struct sbw_workspace *ws,
                            struct sbw_report *report)
{
    if (!input || !card || !ops || !ops->read || !ops->write || !ops->bind_bounds ||
        !ws || !ws->scratch || !report || !ops->piece_sectors || ops->piece_sectors > 256u) {
        if (report) return fail_at(report, SBW_STEP_INPUT, SBW_ERR_INPUT, 1);
        return SBW_ERR_INPUT;
    }

    /* 1. Input envelope validation. */
    report->last_step = SBW_STEP_INPUT;
    if (input->magic != SBW_INPUT_MAGIC || input->version != SBW_INPUT_VERSION || input->reserved != 0 ||
        !input->bounds_bytes || input->bounds_bytes > SBW_MAX_BOUNDS ||
        input->extent_bytes <= SBW_EXTENT_HEADER || input->extent_bytes > SBW_MAX_EXTENT ||
        ((input->extent_bytes - SBW_EXTENT_HEADER) % 512u) != 0) {
        return fail_at(report, SBW_STEP_INPUT, SBW_ERR_INPUT, 2);
    }

    /* 2. Copy and parse version 3 bounds blob; enforce boot-area shape (1 write range, backup 0:1 16:496). */
    report->last_step = SBW_STEP_BOUNDS_PARSE;
    memset(&ws->bounds, 0, sizeof ws->bounds);
    memcpy(ws->bounds_copy, input->bounds, input->bounds_bytes);
    if (!a733_storage_bounds_parse(&ws->bounds, ws->bounds_copy, input->bounds_bytes))
        return fail_at(report, SBW_STEP_BOUNDS_PARSE, SBW_ERR_BOUNDS_PARSE, 1);
    if (ws->bounds.scratch || ws->bounds.writes != 1u || ws->bounds.backups != 2u)
        return fail_at(report, SBW_STEP_BOUNDS_PARSE, SBW_ERR_BOUNDS_PARSE, 2);
    uint64_t write_first = le64(ws->bounds_copy + 48u);
    uint64_t write_count = le64(ws->bounds_copy + 56u);
    uint64_t bk0_first = le64(ws->bounds_copy + 64u), bk0_count = le64(ws->bounds_copy + 72u);
    uint64_t bk1_first = le64(ws->bounds_copy + 80u), bk1_count = le64(ws->bounds_copy + 88u);
    if (bk0_first != 0u || bk0_count != 1u || bk1_first != 16u || bk1_count != 496u)
        return fail_at(report, SBW_STEP_BOUNDS_PARSE, SBW_ERR_BOUNDS_PARSE, 3);
    if (!write_count || write_count > SBW_MAX_SECTORS || write_first > card->sectors ||
        write_count > card->sectors - write_first)
        return fail_at(report, SBW_STEP_BOUNDS_PARSE, SBW_ERR_BOUNDS_PARSE, 4);
    report->extent_first = write_first;
    report->extent_sectors = write_count;

    /* 3. Validate raw-extent header (mode 10, u32 0, u64 first, rest zeros) and exact candidate length. */
    report->last_step = SBW_STEP_EXTENT;
    const uint8_t *hdr = input->extent;
    const uint8_t *candidate = input->extent + SBW_EXTENT_HEADER;
    uint64_t candidate_sectors = (uint64_t)(input->extent_bytes - SBW_EXTENT_HEADER) / 512u;
    if (le32(hdr + 0u) != SBW_EXTENT_MODE || le32(hdr + 4u) != 0u || le64(hdr + 8u) != write_first)
        return fail_at(report, SBW_STEP_EXTENT, SBW_ERR_EXTENT, 1);
    for (unsigned i = 16u; i < SBW_EXTENT_HEADER; ++i) {
        if (hdr[i] != 0u) return fail_at(report, SBW_STEP_EXTENT, SBW_ERR_EXTENT, 2);
    }
    if (candidate_sectors != write_count)
        return fail_at(report, SBW_STEP_EXTENT, SBW_ERR_EXTENT, 3);
    storage_digest_bytes(candidate, (size_t)write_count * 512u, report->candidate_sha256);

    /* 4. Check extent geometric class against tools/storage_bounds.py admit_boot_area. */
    report->last_step = SBW_STEP_EXTENT_CLASS;
    int repartition = write_first == 0 && write_count == 1 && scratch_mbr(candidate, card->sectors);
    int is_first_stage = (write_first >= 16u && write_first + write_count <= 512u);
    int is_above_512 = (write_first >= 512u);
    if (!repartition && !is_first_stage && !is_above_512)
        return fail_at(report, SBW_STEP_EXTENT_CLASS, SBW_ERR_EXTENT_CLASS, 1);

    /* 5. Check card addressing and CID before reading the 497 backup sectors or binding writes. */
    report->last_step = SBW_STEP_CID;
    if (!card->sector_addressed)
        return fail_at(report, SBW_STEP_CID, SBW_ERR_CID, 1);
    const uint8_t *blob_cid = ws->bounds_copy + input->bounds_bytes - 16u;
    for (unsigned i = 0; i < 4; ++i) {
        if (be32(blob_cid + 4u * i) != card->cid[i])
            return fail_at(report, SBW_STEP_CID, SBW_ERR_CID, 2u + i);
    }

    /* 6. Only boot extents depend on the old partition layout. */
    report->last_step = SBW_STEP_MBR;
    uint8_t sector0_before[512];
    if (ops->read(ops->context, 0, 1, sector0_before) != 1)
        return fail_at(report, SBW_STEP_MBR, SBW_ERR_MBR, 1);
    /* Reentry provisions an already partitioned scratch card. Its MBR
     * covers the exact live capacity and leaves no other partition. */
    if (card->reentered && (repartition || !is_first_stage || !scratch_mbr(sector0_before, card->sectors)))
        return fail_at(report, SBW_STEP_MBR, SBW_ERR_MBR, 3);
    unsigned fat_idx = 0;
    uint64_t fat_start = 0, fat_count = 0;
    if (!repartition && !parse_mbr_fat32(sector0_before, card->sectors, &fat_idx, &fat_start, &fat_count))
        return fail_at(report, SBW_STEP_MBR, SBW_ERR_MBR, 2);

    report->last_step = SBW_STEP_EXTENT_CLASS;
    if (!repartition && write_first + write_count > fat_start)
        return fail_at(report, SBW_STEP_EXTENT_CLASS, SBW_ERR_EXTENT_CLASS, 3);

    /* 7. Re-read backup ranges (0:1 16:496) from card and verify SHA-256 against blob. */
    report->last_step = SBW_STEP_BACKUP_VERIFY;
    struct backup_ctx bctx = {ops, report, 0, 0};
    if (!a733_storage_bounds_verify(&ws->bounds, backup_read_sector, &bctx)) {
        if (bctx.io_error) return fail_at(report, SBW_STEP_BACKUP_VERIFY, SBW_ERR_BACKUP_READ, bctx.fail_sector);
        return fail_at(report, SBW_STEP_BACKUP_VERIFY, SBW_ERR_BACKUP_HASH, report->backup_sectors_read);
    }
    if (!a733_storage_bounds_card_is(&ws->bounds, card->cid))
        return fail_at(report, SBW_STEP_CID, SBW_ERR_CID, 6);

    /* 8. Bind the verified bounds object into the SD native adapter (one enforcement for CMD25). */
    report->last_step = SBW_STEP_BIND;
    if (ops->bind_bounds(ops->context, &ws->bounds) != 1)
        return fail_at(report, SBW_STEP_BIND, SBW_ERR_BIND, 1);

    /* 9. Header-last write sequence.
     * Zero the first sector and verify it reads back zero, write and read back
     * sectors 1..count-1, then write the first sector last and read back the
     * whole extent. */
    uint64_t fail_sec = 0;
    uint64_t w0 = read_ticks(ops);

    /* The MBR is a single direct write. Never publish a zero partition table. */
    if (!repartition) {
        report->last_step = SBW_STEP_ZERO_FIRST;
        if (!write_range(ops, ws->scratch, report, NULL, write_first, 0, 1, &fail_sec))
            return fail_at(report, SBW_STEP_ZERO_FIRST, SBW_ERR_WRITE, fail_sec);
        if (!read_compare(ops, ws->scratch, NULL, write_first, 0, 1, NULL,
                          &report->mismatches, &report->first_mismatch, &fail_sec))
            return fail_at(report, SBW_STEP_ZERO_FIRST, SBW_ERR_READ, fail_sec);
        if (report->mismatches)
            return fail_at(report, SBW_STEP_ZERO_FIRST, SBW_ERR_MISMATCH, write_first);
    }

    if (write_count > 1u) {
        report->last_step = SBW_STEP_WRITE_REST;
        if (!write_range(ops, ws->scratch, report, candidate, write_first, 1, write_count, &fail_sec))
            return fail_at(report, SBW_STEP_WRITE_REST, SBW_ERR_WRITE, fail_sec);

        report->last_step = SBW_STEP_VERIFY_REST;
        if (!read_compare(ops, ws->scratch, candidate, write_first, 1, write_count, NULL,
                          &report->mismatches, &report->first_mismatch, &fail_sec))
            return fail_at(report, SBW_STEP_VERIFY_REST, SBW_ERR_READ, fail_sec);
        if (report->mismatches)
            return fail_at(report, SBW_STEP_VERIFY_REST, SBW_ERR_MISMATCH,
                           write_first + report->first_mismatch / 512u);
    }

    report->last_step = SBW_STEP_WRITE_FIRST;
    if (!write_range(ops, ws->scratch, report, candidate, write_first, 0, 1, &fail_sec))
        return fail_at(report, SBW_STEP_WRITE_FIRST, SBW_ERR_WRITE, fail_sec);
    uint64_t w1 = read_ticks(ops);
    report->write_ticks = w1 - w0;

    report->last_step = SBW_STEP_VERIFY_ALL;
    struct storage_digest got;
    storage_digest_init(&got);
    int read_ok = read_compare(ops, ws->scratch, candidate, write_first, 0, write_count, &got,
                               &report->mismatches, &report->first_mismatch, &fail_sec);
    if (read_ok) storage_digest_end(&got, report->readback_sha256);
    report->readback_ticks = read_ticks(ops) - w1;
    if (!read_ok)
        return fail_at(report, SBW_STEP_VERIFY_ALL, SBW_ERR_READ, fail_sec);

    if (repartition) {
        /* The formatter will create and mount the new volume in a separate run. */
        if (report->mismatches) return fail_at(report, SBW_STEP_VERIFY_ALL, SBW_ERR_MISMATCH, 0);
        report->sector0_expected = 1;
        report->last_step = SBW_STEP_DONE;
        report->status = SBW_OK;
        return SBW_OK;
    }
    if (report->mismatches) {
        report->last_step = SBW_STEP_REZERO;
        uint64_t rz_mis = 0, rz_at = 0, rz_fail = 0;
        int z = write_range(ops, ws->scratch, report, NULL, write_first, 0, 1, &rz_fail);
        if (z) z = read_compare(ops, ws->scratch, NULL, write_first, 0, 1, NULL, &rz_mis, &rz_at, &rz_fail);
        report->first_sector_rezeroed = (z && !rz_mis) ? 1u : 2u;
        return fail_at(report, SBW_STEP_VERIFY_ALL, SBW_ERR_MISMATCH,
                       write_first + report->first_mismatch / 512u);
    }

    /* 10. Re-read sector 0: it must be unchanged. */
    report->last_step = SBW_STEP_VERIFY_SECTOR0;
    uint8_t sector0_after[512];
    if (ops->read(ops->context, 0, 1, sector0_after) != 1)
        return fail_at(report, SBW_STEP_VERIFY_SECTOR0, SBW_ERR_READ, 0);
    report->sector0_expected = memcmp(sector0_before, sector0_after, 512u) == 0 ? 1u : 0u;
    if (!report->sector0_expected)
        return fail_at(report, SBW_STEP_VERIFY_SECTOR0, SBW_ERR_SECTOR0, 0);

    /* 11. Re-parse MBR and validate the FAT32 partition read-only (as mode 10 did). */
    report->last_step = SBW_STEP_MOUNT;
    if (!parse_mbr_fat32(sector0_after, card->sectors, &fat_idx, &fat_start, &fat_count))
        return fail_at(report, SBW_STEP_MOUNT, SBW_ERR_MBR, 3);
    struct fat32 vol;
    struct fat32_device fdev = {(void *)ops, fat_ro_read, card->sectors};
    int mrc = fat32_mount(&vol, &fdev, fat_start, fat_count);
    report->fat_mount_status = (uint64_t)(int64_t)mrc;
    if (mrc != FAT32_OK)
        return fail_at(report, SBW_STEP_MOUNT, SBW_ERR_MOUNT, (uint64_t)(int64_t)mrc);

    report->last_step = SBW_STEP_DONE;
    report->status = SBW_OK;
    return SBW_OK;
}
