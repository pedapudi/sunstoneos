/* Host fixture for apps/sd-boot-write-probe/write_extent.c.
 *
 * Exercises every pre-write refusal (CID mismatch, non-sector card, backup hash
 * mismatch, backup read error, wrong length/header, bad bounds blob, extents
 * outside the admitted classes, noncanonical sector-0 writes) verifying ZERO write
 * commands and ZERO bounds bindings; verifies header-last write ordering for
 * multi-sector and single-sector boot-area writes; verifies read-back mismatch leaves the first sector zero (both in
 * VERIFY_REST and via re-zero in VERIFY_ALL); and writes sample binary reports
 * so checks/sd-boot-write-probe.py can validate apps/sd-boot-write-probe/input.py. */
#include "write_extent.h"
#include "a733_storage_digest.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CARD_SECTORS   300000u
#define FAT_START      139264u
#define FAT_COUNT      150000u
#define MOVED_START    147456u
#define MOVED_COUNT    (FAT_START + FAT_COUNT - MOVED_START)

static const uint32_t CARD_CID[4] = {0x01234567u, 0x89abcdefu, 0x01234567u, 0x89abcdefu};

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

/* Sparse virtual card: stores only sectors we touch (up to 1024 distinct sectors). */
#define MAX_STORED 1024u
struct vcard {
    uint64_t sector[MAX_STORED];
    uint8_t data[MAX_STORED][512];
    unsigned count;
};

static uint8_t *vcard_find(struct vcard *c, uint64_t s, int create)
{
    for (unsigned i = 0; i < c->count; ++i)
        if (c->sector[i] == s) return c->data[i];
    if (!create) return NULL;
    assert(c->count < MAX_STORED);
    c->sector[c->count] = s;
    memset(c->data[c->count], 0, 512);
    return c->data[c->count++];
}

static void vcard_write_sec(struct vcard *c, uint64_t s, const uint8_t src[512])
{
    memcpy(vcard_find(c, s, 1), src, 512);
}

static void vcard_read_sec(const struct vcard *c, uint64_t s, uint8_t out[512])
{
    for (unsigned i = 0; i < c->count; ++i) {
        if (c->sector[i] == s) { memcpy(out, c->data[i], 512); return; }
    }
    memset(out, 0, 512);
}

static void format_fat32(struct vcard *c, uint64_t base, uint32_t total)
{
    uint8_t boot[512] = {0};
    uint32_t reserved = 32, spc = 2, nfats = 2, fatsz = 600;
    /* clusters = (total - 32 - 1200) / 2 >= 65525 for total >= 132282 */
    boot[0] = 0xeb; boot[1] = 0x58; boot[2] = 0x90;
    put16(boot + 11, 512); boot[13] = (uint8_t)spc; put16(boot + 14, (uint16_t)reserved);
    boot[16] = (uint8_t)nfats; boot[21] = 0xf8;
    put32(boot + 28, (uint32_t)base); put32(boot + 32, total); put32(boot + 36, fatsz);
    put32(boot + 44, 2); put16(boot + 48, 1); put16(boot + 50, 6);
    boot[510] = 0x55; boot[511] = 0xaa;
    vcard_write_sec(c, base, boot);

    uint8_t fat0[512] = {0};
    put32(fat0 + 0, 0x0ffffff8u);
    put32(fat0 + 4, 0x0fffffffu);
    put32(fat0 + 8, 0x0fffffffu);
    vcard_write_sec(c, base + reserved, fat0);

    uint8_t fsi[512] = {0};
    put32(fsi + 0, 0x41615252u);
    put32(fsi + 484, 0x61417272u);
    put32(fsi + 488, 65000u);
    put32(fsi + 492, 3u);
    put32(fsi + 508, 0xaa550000u);
    vcard_write_sec(c, base + 1, fsi);
}

static void init_card(struct vcard *c)
{
    memset(c, 0, sizeof *c);
    uint8_t mbr[512] = {0};
    mbr[0] = 0xfa; mbr[1] = 0x33; /* nominal boot code */
    mbr[446 + 4] = 0x0c;
    put32(mbr + 446 + 8, FAT_START);
    put32(mbr + 446 + 12, FAT_COUNT);
    mbr[510] = 0x55; mbr[511] = 0xaa;
    vcard_write_sec(c, 0, mbr);
    for (uint64_t s = 16; s < 512; ++s) {
        uint8_t sec[512];
        for (unsigned i = 0; i < 512; ++i) sec[i] = (uint8_t)((s * 13u + i) & 0xffu);
        vcard_write_sec(c, s, sec);
    }
    format_fat32(c, FAT_START, FAT_COUNT);
    format_fat32(c, MOVED_START, MOVED_COUNT);
}

static void compute_backup_sha(const struct vcard *c, uint8_t sha[32])
{
    struct storage_digest d;
    storage_digest_init(&d);
    uint8_t rec[520];
    put64(rec, 0);
    vcard_read_sec(c, 0, rec + 8);
    assert(storage_digest_add(&d, rec, sizeof rec) == 1);
    for (uint64_t s = 16; s < 512; ++s) {
        put64(rec, s);
        vcard_read_sec(c, s, rec + 8);
        assert(storage_digest_add(&d, rec, sizeof rec) == 1);
    }
    storage_digest_end(&d, sha);
}

static size_t build_bounds_blob(uint8_t *out, uint64_t wfirst, uint64_t wcount,
                                const uint8_t backup_sha[32], const uint32_t cid[4])
{
    memcpy(out, A733_BOUNDS_MAGIC, 8);
    put32(out + 8, 1);
    put32(out + 12, 2);
    memcpy(out + 16, backup_sha, 32);
    put64(out + 48, wfirst); put64(out + 56, wcount);
    put64(out + 64, 0);      put64(out + 72, 1);
    put64(out + 80, 16);     put64(out + 88, 496);
    for (unsigned i = 0; i < 4; ++i) put_be32(out + 96 + 4 * i, cid[i]);
    return 112u;
}

static void fill_input(struct sbw_input *in, const uint8_t *blob, size_t blob_len,
                       uint64_t ext_first, const uint8_t *cand, size_t cand_len)
{
    memset(in, 0, sizeof *in);
    in->magic = SBW_INPUT_MAGIC;
    in->version = SBW_INPUT_VERSION;
    in->reserved = 0;
    in->bounds_bytes = (uint32_t)blob_len;
    in->extent_bytes = (uint32_t)(SBW_EXTENT_HEADER + cand_len);
    memcpy(in->bounds, blob, blob_len);
    put32(in->extent + 0, SBW_EXTENT_MODE);
    put32(in->extent + 4, 0);
    put64(in->extent + 8, ext_first);
    if (cand && cand_len) memcpy(in->extent + SBW_EXTENT_HEADER, cand, cand_len);
}

struct write_rec {
    uint64_t first;
    uint32_t count;
    int all_zero;
    uint8_t first_byte;
};

struct fixture {
    struct vcard card;
    const struct a733_storage_bounds *bound;
    unsigned bind_calls, write_calls, read_calls;
    struct write_rec log[32];
    uint64_t fake_ticks;
    /* Fault injection knobs. */
    int fail_read_at_sector;       /* >= 0: fail read when sector matches */
    int corrupt_read_sector;       /* >= 0: flip byte 0 on read when sector matches and corrupt_after_writes reached */
    unsigned corrupt_after_writes; /* trigger corruption only once write_calls >= this */
    int corrupt_once;              /* 1: corrupt only once */
    int corrupted;
};

static int fx_bind(void *ctx, const struct a733_storage_bounds *b)
{
    struct fixture *fx = ctx;
    assert(b && b->state == A733_BOUNDS_VERIFIED);
    assert(a733_storage_bounds_card_ok(b, 1, 1, CARD_CID));
    assert(fx->bound == NULL);
    fx->bound = b;
    ++fx->bind_calls;
    return 1;
}

static int fx_read(void *ctx, uint64_t first, uint32_t count, uint8_t *out)
{
    struct fixture *fx = ctx;
    ++fx->read_calls;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t s = first + i;
        if (fx->fail_read_at_sector >= 0 && s == (uint64_t)fx->fail_read_at_sector) return 0;
        vcard_read_sec(&fx->card, s, out + (size_t)i * 512u);
        if (fx->corrupt_read_sector >= 0 && s == (uint64_t)fx->corrupt_read_sector &&
            fx->write_calls >= fx->corrupt_after_writes && (!fx->corrupt_once || !fx->corrupted)) {
            out[(size_t)i * 512u + 7] ^= 0xffu;
            fx->corrupted = 1;
        }
    }
    return 1;
}

static int fx_write(void *ctx, uint64_t first, uint32_t count, const uint8_t *src)
{
    struct fixture *fx = ctx;
    /* Hard enforcement mirror of a733_mmc_platform_native: no write without verified bounds covering [first, first+count). */
    assert(fx->bound != NULL);
    assert(a733_storage_bounds_allows(fx->bound, first, count));
    if (fx->write_calls < 32) {
        int z = 1;
        for (size_t i = 0; i < (size_t)count * 512u; ++i) if (src[i]) { z = 0; break; }
        fx->log[fx->write_calls] = (struct write_rec){first, count, z, src[0]};
    }
    ++fx->write_calls;
    for (uint32_t i = 0; i < count; ++i)
        vcard_write_sec(&fx->card, first + i, src + (size_t)i * 512u);
    return 1;
}

static uint64_t fx_ticks(void *ctx)
{
    struct fixture *fx = ctx;
    fx->fake_ticks += 24000u; /* 1 ms per tick query */
    return fx->fake_ticks;
}

static int sector_is_zero(const struct vcard *c, uint64_t s)
{
    uint8_t buf[512];
    vcard_read_sec(c, s, buf);
    for (unsigned i = 0; i < 512; ++i) if (buf[i]) return 0;
    return 1;
}

static struct sbw_input g_in;
static struct sbw_workspace g_ws;
static uint8_t g_scratch[256 * 512];
static struct fixture g_fx;

static enum sbw_status run_case(const struct sbw_card *card_info, struct sbw_report *rep)
{
    memset(rep, 0, sizeof *rep);
    rep->magic = SBW_REPORT_MAGIC;
    rep->version = SBW_REPORT_VERSION;
    for (unsigned i = 0; i < 4; ++i) rep->cid[i] = card_info->cid[i];
    rep->card_sectors = card_info->sectors;
    rep->clock_off = 1;
    rep->pmic_parked = 1;
    struct sbw_ops ops = {
        .context = &g_fx,
        .read = fx_read,
        .write = fx_write,
        .bind_bounds = fx_bind,
        .progress = NULL,
        .ticks = fx_ticks,
        .piece_sectors = 256u,
    };
    g_ws.scratch = g_scratch;
    return sbw_execute(&g_in, card_info, &ops, &g_ws, rep);
}

static void reset_fx(void)
{
    memset(&g_fx, 0, sizeof g_fx);
    init_card(&g_fx.card);
    g_fx.fail_read_at_sector = -1;
    g_fx.corrupt_read_sector = -1;
}

static void write_file(const char *path, const void *buf, size_t len)
{
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(buf, 1, len, f) == len && fclose(f) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 3); /* argv[1] = pass report path, argv[2] = mismatch-rezero report path */
    struct sbw_card good_card = {
        .cid = {CARD_CID[0], CARD_CID[1], CARD_CID[2], CARD_CID[3]},
        .sectors = CARD_SECTORS,
        .sector_addressed = 1,
    };
    struct sunxi_mmc_card warm = {.reentered = 1, .signal_1v8 = 1, .bus_width = 4,
        .timing = 1, .card_hz = 50000000, .switch_status = {[13] = 0x1f}};
    assert(sbw_signalling_matches(&warm, 1) && !sbw_signalling_matches(&warm, 0));
    warm.ocr = 1u << 24;
    assert(!sbw_signalling_matches(&warm, 1));
    warm.ocr = 0;
    warm.switch_status[13] = 3;
    assert(!sbw_signalling_matches(&warm, 1));
    uint8_t cand8[8 * 512];
    for (size_t i = 0; i < sizeof cand8; ++i) cand8[i] = (uint8_t)(0x40u + (i * 31u + i / 512u) % 191u);
    uint8_t blob[128], bsha[32];
    struct sbw_report rep;

    /* 1. CID mismatch -> refused before bind_bounds and before any write. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    uint32_t wrong_cid[4] = {CARD_CID[0], CARD_CID[1], CARD_CID[2], CARD_CID[3] ^ 1u};
    size_t blen = build_bounds_blob(blob, 16, 8, bsha, wrong_cid);
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    assert(run_case(&good_card, &rep) == SBW_ERR_CID);
    assert(rep.failing_step == SBW_STEP_CID && g_fx.bind_calls == 0 && g_fx.write_calls == 0 && rep.write_pieces == 0);

    /* 2. Byte-addressed card -> refused before any write. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 16, 8, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    struct sbw_card byte_card = good_card; byte_card.sector_addressed = 0;
    assert(run_case(&byte_card, &rep) == SBW_ERR_CID);
    assert(g_fx.bind_calls == 0 && g_fx.write_calls == 0);

    /* 3. Backup hash mismatch -> refused before bind_bounds and before any write. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    bsha[0] ^= 0x80u;
    blen = build_bounds_blob(blob, 16, 8, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    assert(run_case(&good_card, &rep) == SBW_ERR_BACKUP_HASH);
    assert(rep.failing_step == SBW_STEP_BACKUP_VERIFY && rep.backup_sectors_read == 497u);
    assert(g_fx.bind_calls == 0 && g_fx.write_calls == 0 && rep.write_pieces == 0);

    /* 4. Backup read error -> refused before any write. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 16, 8, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    g_fx.fail_read_at_sector = 32;
    assert(run_case(&good_card, &rep) == SBW_ERR_BACKUP_READ);
    assert(rep.failing_step == SBW_STEP_BACKUP_VERIFY && rep.detail == 32u);
    assert(g_fx.bind_calls == 0 && g_fx.write_calls == 0);

    /* 5. Wrong candidate length -> refused before any write. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 16, 8, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 16, cand8, 7 * 512);
    assert(run_case(&good_card, &rep) == SBW_ERR_EXTENT);
    assert(rep.failing_step == SBW_STEP_EXTENT && g_fx.bind_calls == 0 && g_fx.write_calls == 0);

    /* 6. Wrong raw-extent mode / nonzero header padding / wrong first sector -> refused before any write. */
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    put32(g_in.extent + 0, 9);
    assert(run_case(&good_card, &rep) == SBW_ERR_EXTENT && g_fx.write_calls == 0);
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    g_in.extent[20] = 1;
    assert(run_case(&good_card, &rep) == SBW_ERR_EXTENT && g_fx.write_calls == 0);
    fill_input(&g_in, blob, blen, 17, cand8, sizeof cand8);
    assert(run_case(&good_card, &rep) == SBW_ERR_EXTENT && g_fx.write_calls == 0);

    /* 7. Wrong bounds blob shape (backup ranges != 0:1 16:496) -> refused before any write. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 16, 8, bsha, CARD_CID);
    put64(blob + 88, 495); /* 16:495 instead of 16:496 */
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    assert(run_case(&good_card, &rep) == SBW_ERR_BOUNDS_PARSE && g_fx.write_calls == 0);

    /* 8. Extents outside admit_boot_area classes -> refused before any write. */
    static const uint64_t bad_extents[][2] = {
        {0, 2},             /* sector 0 with more than 1 sector */
        {1, 1},             /* between MBR and first stage */
        {15, 2},            /* starts before 16 */
        {16, 497},          /* crosses 512 */
        {FAT_START - 1, 2}, /* crosses FAT32 partition start */
        {FAT_START, 1},     /* inside FAT32 partition */
    };
    for (unsigned i = 0; i < sizeof(bad_extents) / sizeof(bad_extents[0]); ++i) {
        reset_fx();
        compute_backup_sha(&g_fx.card, bsha);
        uint64_t bf = bad_extents[i][0], bc = bad_extents[i][1];
        blen = build_bounds_blob(blob, bf, bc, bsha, CARD_CID);
        static uint8_t dummy[512 * 512];
        fill_input(&g_in, blob, blen, bf, dummy, (size_t)bc * 512u);
        assert(run_case(&good_card, &rep) == SBW_ERR_EXTENT_CLASS);
        assert(rep.failing_step == SBW_STEP_EXTENT_CLASS && g_fx.bind_calls == 0 && g_fx.write_calls == 0);
    }

    /* 8b. Noncanonical MBR candidates must never bind the write path. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    uint8_t bad_mbr[512];
    vcard_read_sec(&g_fx.card, 0, bad_mbr);
    put32(bad_mbr + 446 + 8, FAT_START - 1024); put32(bad_mbr + 446 + 12, FAT_COUNT + 1024);
    blen = build_bounds_blob(blob, 0, 1, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 0, bad_mbr, 512);
    assert(run_case(&good_card, &rep) == SBW_ERR_EXTENT_CLASS && g_fx.bind_calls == 0 && g_fx.write_calls == 0);

    vcard_read_sec(&g_fx.card, 0, bad_mbr);
    put32(bad_mbr + 446 + 8, MOVED_START); put32(bad_mbr + 446 + 12, MOVED_COUNT);
    bad_mbr[0] ^= 1u; /* altered boot code */
    fill_input(&g_in, blob, blen, 0, bad_mbr, 512);
    assert(run_case(&good_card, &rep) == SBW_ERR_EXTENT_CLASS && g_fx.bind_calls == 0 && g_fx.write_calls == 0);

    /* 9. Nominal multi-sector first-stage write (16:8): verify header-last order & full report. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 16, 8, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    assert(run_case(&good_card, &rep) == SBW_OK);
    assert(rep.failing_step == SBW_STEP_NONE && rep.last_step == SBW_STEP_DONE);
    assert(rep.backup_sectors_read == 497u && rep.mismatches == 0 && rep.first_sector_rezeroed == 0);
    assert(rep.sector0_expected == 1u && rep.fat_mount_status == 0u);
    assert(memcmp(rep.candidate_sha256, rep.readback_sha256, 32) == 0);
    assert(g_fx.bind_calls == 1 && g_fx.write_calls == 3 && rep.write_pieces == 3);
    /* Header-last order: zero sector 16 -> write sectors 17..23 -> write sector 16 last. */
    assert(g_fx.log[0].first == 16 && g_fx.log[0].count == 1 && g_fx.log[0].all_zero == 1);
    assert(g_fx.log[1].first == 17 && g_fx.log[1].count == 7 && g_fx.log[1].first_byte == cand8[512]);
    assert(g_fx.log[2].first == 16 && g_fx.log[2].count == 1 && g_fx.log[2].first_byte == cand8[0]);
    for (unsigned s = 0; s < 8; ++s) {
        uint8_t got[512];
        vcard_read_sec(&g_fx.card, 16 + s, got);
        assert(memcmp(got, cand8 + s * 512u, 512) == 0);
    }
    write_file(argv[1], &rep, sizeof rep);

    /* 10. Nominal single-sector training-record header write (81920:1): zero first, then write. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 81920, 1, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 81920, cand8, 512);
    assert(run_case(&good_card, &rep) == SBW_OK);
    assert(g_fx.write_calls == 2);
    assert(g_fx.log[0].first == 81920 && g_fx.log[0].count == 1 && g_fx.log[0].all_zero == 1);
    assert(g_fx.log[1].first == 81920 && g_fx.log[1].count == 1 && g_fx.log[1].first_byte == cand8[0]);

    /* 11. Even a well-formed partition move (0:1, FAT_START -> MOVED_START) is refused before any write. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    uint8_t good_mbr[512];
    vcard_read_sec(&g_fx.card, 0, good_mbr);
    put32(good_mbr + 446 + 8, MOVED_START); put32(good_mbr + 446 + 12, MOVED_COUNT);
    blen = build_bounds_blob(blob, 0, 1, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 0, good_mbr, 512);
    assert(run_case(&good_card, &rep) == SBW_ERR_EXTENT_CLASS && rep.failing_step == SBW_STEP_EXTENT_CLASS);
    assert(g_fx.bind_calls == 0 && g_fx.write_calls == 0);

    /* The approved replacement writes just sector zero, without invalidation or a mount. */
    memset(good_mbr, 0, sizeof good_mbr);
    good_mbr[450] = 0x0c; good_mbr[510] = 0x55; good_mbr[511] = 0xaa;
    put32(good_mbr + 454, FAT_START);
    put32(good_mbr + 458, CARD_SECTORS - FAT_START);
    fill_input(&g_in, blob, blen, 0, good_mbr, 512);
    struct sbw_card other = good_card;
    ++other.sectors;
    assert(run_case(&other, &rep) == SBW_ERR_EXTENT_CLASS && g_fx.bind_calls == 0);
    g_in.extent[SBW_EXTENT_HEADER + 466] = 0x83;
    assert(run_case(&good_card, &rep) == SBW_ERR_EXTENT_CLASS && g_fx.bind_calls == 0);
    g_in.extent[SBW_EXTENT_HEADER + 466] = 0;
    assert(run_case(&good_card, &rep) == SBW_OK && rep.sector0_expected && rep.backup_sectors_read == 497);
    assert(g_fx.write_calls == 1 && g_fx.log[0].first == 0 && rep.written_bytes == 512);
    assert(!memcmp(rep.candidate_sha256, rep.readback_sha256, 32));
    reset_fx();
    g_fx.corrupt_read_sector = 0;
    g_fx.corrupt_after_writes = 1;
    assert(run_case(&good_card, &rep) == SBW_ERR_MISMATCH);
    assert(g_fx.write_calls == 1 && !rep.first_sector_rezeroed && !rep.sector0_expected);

    /* A warm first stage requires the single, capacity-matched partition. */
    reset_fx();
    struct sbw_card reentry = good_card;
    reentry.reentered = 1;
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 16, 8, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    assert(run_case(&reentry, &rep) == SBW_ERR_MBR && !g_fx.bind_calls && !g_fx.write_calls);
    vcard_write_sec(&g_fx.card, 0, good_mbr);
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 16, 8, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    assert(run_case(&reentry, &rep) == SBW_OK && g_fx.write_calls == 3 && !rep.mismatches);

    /* 12. Read-back mismatch during VERIFY_REST (sector 18): first sector 16 stays zero, never written with candidate. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 16, 8, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    g_fx.corrupt_read_sector = 18;
    g_fx.corrupt_after_writes = 2; /* after zero-first and write-rest */
    g_fx.corrupt_once = 1;
    assert(run_case(&good_card, &rep) == SBW_ERR_MISMATCH);
    assert(rep.failing_step == SBW_STEP_VERIFY_REST && rep.mismatches == 1 && rep.first_mismatch == 2u * 512u + 7u);
    assert(g_fx.write_calls == 2); /* only zero-first and write-rest; candidate sector 0 was never written */
    assert(sector_is_zero(&g_fx.card, 16));

    /* 13. Read-back mismatch during VERIFY_ALL (after first sector written): re-zeroes sector 16 and verifies zero. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 16, 8, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 16, cand8, sizeof cand8);
    g_fx.corrupt_read_sector = 16;
    g_fx.corrupt_after_writes = 3; /* after write-first */
    g_fx.corrupt_once = 1;
    assert(run_case(&good_card, &rep) == SBW_ERR_MISMATCH);
    assert(rep.failing_step == SBW_STEP_VERIFY_ALL && rep.last_step == SBW_STEP_REZERO);
    assert(rep.mismatches == 1 && rep.first_mismatch == 7u && rep.first_sector_rezeroed == 1u);
    assert(memcmp(rep.candidate_sha256, rep.readback_sha256, 32) != 0);
    assert(g_fx.write_calls == 4 && g_fx.log[3].first == 16 && g_fx.log[3].count == 1 && g_fx.log[3].all_zero == 1);
    assert(sector_is_zero(&g_fx.card, 16));
    write_file(argv[2], &rep, sizeof rep);

    /* 14. Read-back mismatch on single-sector header (81920:1): re-zeroes sector 81920 and leaves it zero. */
    reset_fx();
    compute_backup_sha(&g_fx.card, bsha);
    blen = build_bounds_blob(blob, 81920, 1, bsha, CARD_CID);
    fill_input(&g_in, blob, blen, 81920, cand8, 512);
    g_fx.corrupt_read_sector = 81920;
    g_fx.corrupt_after_writes = 2; /* after zero-first and write-first */
    g_fx.corrupt_once = 1;
    assert(run_case(&good_card, &rep) == SBW_ERR_MISMATCH);
    assert(rep.failing_step == SBW_STEP_VERIFY_ALL && rep.first_sector_rezeroed == 1u);
    assert(sector_is_zero(&g_fx.card, 81920));

    puts("PASS: sd-boot-write-probe: admission, direct MBR replacement, header-last boot writes and readback failures");
    return 0;
}
