/* Compare CMD18 sizes in both orders against a read-only backup (host.py). */
#include "sd-read.h"
#include "fat32_ro.h"
#include "sunstone_app.h"
#include <string.h>

enum { SECTORS = 16384, BYTES = SECTORS * 512, SMALL = 2040, LARGE = 8192 };
enum { OK, INPUT, MEMORY, OPEN, CARD, LIMIT, STATS, READ, DATA, RECOVERY };
struct comparison {
    uint64_t tag, capacity, first, sectors;
    uint32_t cid[4], limit, step, completed, mismatch;
    uint64_t mode[5], diagnostic[4];
    struct ss_storage_owner_stats before, after;
    uint32_t ticks[22]; /* twice (nine small commands including the tail, two large) */
    uint64_t pass_ticks[4];
};
_Static_assert(sizeof(struct comparison) == 512, "host.py comparison");
static struct comparison report;

static _Noreturn void finish(unsigned step)
{
    report.step = step;
    ss_storage_mode(report.mode);
    ss_storage_diagnostic(report.diagnostic);
    if (!ss_storage_owner_stats(&report.after) && !step) report.step = STATS;
    ss_finish(&report, sizeof report);
}

_Noreturn void compare_sd_reads(uint64_t bytes)
{
    struct { uint64_t capacity, first; uint32_t cid[4]; } expected;
    report.tag = UINT64_C(0x5344524541443031);
    report.sectors = SECTORS;
    if (bytes != sizeof expected + BYTES) finish(INPUT);
    void *memory = NULL;
    if (ss_memory_acquire(2 * BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY, &memory) != SS_MEMORY_OK)
        finish(MEMORY);
    uint8_t *reference = memory, *output = reference + BYTES;
    int fd = ss_file_open(SD_READ_INPUT, SS_FILE_READ);
    if (fd < 0) finish(INPUT);
    if (ss_file_read(fd, 0, &expected, sizeof expected) != sizeof expected) {
        ss_file_close(fd);
        finish(INPUT);
    }
    report.first = expected.first;
    unsigned offset = 0;
    while (offset < BYTES) {
        long got = ss_file_read(fd, sizeof expected + offset, reference + offset, BYTES - offset);
        if (got <= 0 || got > BYTES - offset) break;
        offset += (unsigned)got;
    }
    if (ss_file_close(fd) || offset != BYTES) finish(INPUT);
    ss_progress();

    struct fat32_device card;
    /* writer_read splits only above this limit. Require one command per timed request. */
    if (!ss_card_open_read_only(&card, report.cid, LARGE, &report.limit)) finish(report.limit < LARGE ? LIMIT : OPEN);
    report.capacity = card.sectors;
    if (card.sectors != expected.capacity || memcmp(expected.cid, report.cid, sizeof report.cid)) finish(CARD);
    if (report.first > card.sectors || SECTORS > card.sectors - report.first) finish(INPUT);
    if (!ss_storage_owner_stats(&report.before)) finish(STATS);
    const unsigned limits[] = {SMALL, LARGE, LARGE, SMALL};
    for (unsigned pass = 0; pass < sizeof limits / sizeof *limits; ++pass) {
        /* Make any untouched byte fail, even after a successful pass. */
        for (unsigned i = 0; i < BYTES; ++i) output[i] = (uint8_t)~reference[i];
        ss_progress();
        uint64_t begin = ss_counter_ticks();
        for (unsigned at = 0; at < SECTORS;) {
            unsigned count = SECTORS - at;
            if (count > limits[pass]) count = limits[pass];
            uint64_t start = ss_counter_ticks();
            int ok = card.read(card.context, report.first + at, count, output + at * 512);
            uint64_t ticks = ss_counter_ticks() - start;
            if (!ok || ticks > UINT32_MAX) finish(READ);
            report.ticks[report.completed] = (uint32_t)ticks;
            if (!ss_storage_mode(report.mode) || ((report.mode[0] >> 40) & 255) || report.mode[4]) finish(RECOVERY);
            ++report.completed;
            at += count;
        }
        report.pass_ticks[pass] = ss_counter_ticks() - begin;
        for (unsigned i = 0; i < BYTES; ++i)
            if (output[i] != reference[i]) {
                report.mismatch = i;
                finish(DATA);
            }
    }
    finish(OK);
}
