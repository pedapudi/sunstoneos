/* Host check of the replay package reader and record builders
 * (drivers/gpu/pvr_replay.c) against the native render target
 * (checks/pvr-render-target-reference.h) and drm/imagination's free-list rules.
 * Usage: gpu-render-replay PACKAGE. Prints one JSON line. */
#include "pvr_replay.h"
#include "pvr-render-target-reference.h"
#include "pvr_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static unsigned char *load(const char *path, uint64_t *bytes)
{
    FILE *f = fopen(path, "rb");
    CHECK(f);
    CHECK(!fseek(f, 0, SEEK_END));
    long n = ftell(f);
    CHECK(n > 0);
    rewind(f);
    unsigned char *p = malloc((size_t)n);
    CHECK(p && fread(p, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    *bytes = (uint64_t)n;
    return p;
}
/* Each mutation of one header or record field must be refused. */
static unsigned refused(const unsigned char *p, uint64_t bytes, size_t at, unsigned width, uint64_t value)
{
    unsigned char *q = malloc(bytes);
    CHECK(q);
    memcpy(q, p, bytes);
    if (width == 4) pvr_put32(q + at, (uint32_t)value); else pvr_put64(q + at, value);
    struct pvr_replay_package r;
    const int ok = pvr_replay_parse(q, bytes, &r);
    free(q);
    CHECK(!ok);
    return 1;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2 || argc == 3);
    uint64_t bytes;
    unsigned char *p = load(argv[1], &bytes);
    struct pvr_replay_package r;
    CHECK(pvr_replay_parse(p, bytes, &r));
    if (argc == 3) {
        uint64_t other_bytes;
        unsigned char *other = load(argv[2], &other_bytes);
        struct pvr_replay_package s;
        CHECK(pvr_replay_parse(other, other_bytes, &s));
        CHECK(!memcmp(r.geometry, s.geometry, sizeof(r.geometry)));
        CHECK(!memcmp(r.partial_render, s.partial_render, sizeof(r.partial_render)));
        CHECK(!memcmp(r.fragment, s.fragment, sizeof(r.fragment)));
        free(other);
    }
    CHECK(r.end <= ((bytes + 4095) & ~UINT64_C(4095)));
    /* A package cut inside its last buffer is refused. */
    struct pvr_replay_package cut;
    CHECK(!pvr_replay_parse(p, r.end - 4096, &cut));

    /* The HWRT records against the native renderer's for the same size. Mesa
     * suballocates (both region-header arrays share a page), which the native
     * builder refuses, so the native records get distinct pages and each GPU
     * address word is compared with its source instead. The native profile
     * has no tail-pointer stride, ISP merge fields, macrotile array or rtc;
     * those come from the recording. */
    const unsigned char *a = r.hwrt;
    const struct pvr_render_profile profile = {r.width, r.height, 16384};
    struct pvr_render_requirements need;
    CHECK(pvr_render_target_require(&profile, &need));
    static unsigned char native_common[88], native_data[2][384] __attribute__((aligned(64)));
    const struct pvr_render_target t = {native_common, {native_data[0], native_data[1]},
        0xc0c00400u, {0xc0c00480u, 0xc0c00600u}, 0xc0c00780u, 0xc0c007c0u,
        {UINT64_C(0x10000000), UINT64_C(0x10010000), UINT64_C(0x10020000), UINT64_C(0x10030000),
         UINT64_C(0x10040000), UINT64_C(0x10050000)}};
    CHECK(pvr_render_target_build(&profile, &t));
    unsigned char common[88], data[2][384];
    pvr_replay_hwrt(&r, 0xc0c00400u, 0xc0c00780u, 0xc0c007c0u, common, data);
    static const unsigned recorded_common[] = {24, 52, 56, 60, 64, 68, 72};
    unsigned common_same = 0, data_same = 0, recorded_fields = 0;
    for (unsigned i = 0; i < 88; i += 4) {
        int recorded = 0;
        for (unsigned k = 0; k < sizeof(recorded_common) / sizeof(*recorded_common); ++k)
            recorded |= recorded_common[k] == i;
        if (recorded) { CHECK(!pvr_get32(native_common + i)); ++recorded_fields; continue; }
        if (pvr_get32(common + i) != pvr_get32(native_common + i))
            fprintf(stderr, "common +%u: replay %#x native %#x\n", i, pvr_get32(common + i), pvr_get32(native_common + i));
        CHECK(pvr_get32(common + i) == pvr_get32(native_common + i));
        ++common_same;
    }
    for (unsigned d = 0; d < 2; ++d)
        for (unsigned i = 0; i < 384; i += 8) {
            const uint64_t mine = pvr_get64(data[d] + i), theirs = pvr_get64(native_data[d] + i);
            if (i == 0) CHECK(mine == pvr_get64(a + 32 + 24 * d) && theirs == t.gpu[PVR_RENDER_MLIST0 + d]);
            else if (i == 200) CHECK(mine == pvr_get64(a + 16) && theirs == t.gpu[PVR_RENDER_VHEAP]);
            else if (i == 240) CHECK(mine == pvr_get64(a) && theirs == t.gpu[PVR_RENDER_TPC]);
            else if (i == 256) CHECK(mine == pvr_get64(a + 48 + 24 * d) && theirs == t.gpu[PVR_RENDER_REGION0 + d]);
            else if (i == 248) CHECK(mine == pvr_get64(a + 40 + 24 * d) && !theirs);
            else if (i == 264) CHECK(mine == pvr_get64(a + 24) && !theirs);
            else CHECK(mine == theirs);
            ++data_same;
        }
    /* The recorded region-header size is the one the native sizing derives. */
    CHECK(pvr_get32(common + 76) == need.region_headers);

    /* Free-list records: drm/imagination's ready-page rule and layout. */
    const struct pvr_replay_free_list *lists[] = {&r.global, &r.local};
    unsigned char record[64];
    uint32_t first, ready_pages[2], current_pages[2];
    for (unsigned l = 0; l < 2; ++l) {
        const struct pvr_replay_free_list *f = lists[l];
        pvr_replay_free_list(f, l + 1, record, &first);
        uint32_t ready = (uint32_t)((uint64_t)f->initial * f->threshold / 100);
        if (ready > f->grow) ready = f->grow;
        ready &= ~3u;
        CHECK(first == f->maximum - f->initial);
        CHECK(pvr_get64(record) == f->address);
        CHECK(pvr_get32(record + 28) == f->initial - ready && pvr_get32(record + 48) == ready);
        CHECK(pvr_get32(record + 16) == f->initial - ready - 1);
        CHECK(pvr_get64(record + 8) == ((f->address + 4 * (uint64_t)(f->maximum - (f->initial - ready))) & ~UINT64_C(15)));
        CHECK(pvr_get32(record + 20) == f->maximum && pvr_get32(record + 24) == f->grow && pvr_get32(record + 40) == l + 1);
        ready_pages[l] = ready; current_pages[l] = f->initial - ready;
    }

    /* Commands: only the kernel's fields change. */
    unsigned char g[PVR_REPLAY_GEOMETRY_BYTES], pr[PVR_REPLAY_FRAGMENT_BYTES], fr[PVR_REPLAY_FRAGMENT_BYTES];
    pvr_replay_commands(&r, 0xc0c00480u, 0xc0c00800u, 1, g, pr, fr);
    CHECK(pvr_get32(g + 4) == 0xc0c00480u && pvr_get32(pr + 4) == 0xc0c00480u && pvr_get32(fr + 4) == 0xc0c00480u);
    CHECK(pvr_get32(g + 84) == 0xc0c00800u && pvr_get32(g + 88) == 0);
    pvr_put32(g + 4, 0); pvr_put64(g + 84, 0); pvr_put32(pr + 4, 0); pvr_put32(fr + 4, 0);
    CHECK(!memcmp(g, r.geometry, sizeof(g)) && !memcmp(pr, r.partial_render, sizeof(pr)) &&
          !memcmp(fr, r.fragment, sizeof(fr)));

    /* Refusals: identity, layout, overlap, kernel fields, image and lists. */
    unsigned mutants = 0;
    const size_t rec = pvr_get32(p + 12);
    mutants += refused(p, bytes, 8, 4, 3);                                     /* version */
    mutants += refused(p, bytes, 16, 4, 0);                                    /* no buffers */
    mutants += refused(p, bytes, 20, 4, r.buffers);                            /* image buffer */
    mutants += refused(p, bytes, 28, 4, 4 * r.width - 4);                      /* row pitch */
    mutants += refused(p, bytes, 32, 4, r.width + 1);                          /* width != HWRT */
    mutants += refused(p, bytes, 40, 8, r.callstack + 8);                      /* callstack alignment */
    mutants += refused(p, bytes, 232 + 8, 4, r.global.maximum + 4);            /* initial > maximum */
    mutants += refused(p, bytes, 232 + 20, 4, 101);                            /* threshold */
    mutants += refused(p, bytes, 256, 8, r.global.address);                    /* lists overlap */
    mutants += refused(p, bytes, 280 + 96, 4, 4);                              /* samples */
    mutants += refused(p, bytes, 280 + 16, 8, 0x10);                           /* vheap outside */
    if (pvr_get32(p + 8) == 1) {
        mutants += refused(p, bytes, 416 + 4, 4, 0xc0000000u);                 /* kernel HWRT */
        mutants += refused(p, bytes, 416 + 84, 8, 1);                          /* kernel fence */
        mutants += refused(p, bytes, 1008 + 4, 4, 1);                          /* fragment HWRT */
    } else {
        mutants += refused(p, bytes, 416 + 4, 4, UINT32_MAX);                  /* stream overrun */
        mutants += refused(p, bytes, 416 + 8, 4, 1);                           /* stream padding */
        mutants += refused(p, bytes, 416 + 4 + 40, 4, 0);                      /* missing PR flag */
    }
    mutants += refused(p, bytes, rec + 16, 8, pvr_replay_buffer_at(p, 0).offset + 4096); /* offset gap */
    mutants += refused(p, bytes, rec + 24, 4, 8);                              /* unknown flag */
    mutants += refused(p, bytes, rec + 28, 4, 1);                              /* reserved */
    mutants += refused(p, bytes, rec, 8, pvr_replay_buffer_at(p, 0).address + 1); /* alignment */
    if (r.buffers > 1)
        mutants += refused(p, bytes, rec + PVR_REPLAY_RECORD_BYTES, 8, pvr_replay_buffer_at(p, 0).address); /* overlap */

    /* Growth as pvr_free_list_process_grow_req and pvr_free_list_grow do it:
     * the firmware consumed the ready pages; grow_pages more when they fit
     * under the maximum and in the available pages, entries just below the
     * pages in use, the ready share held back again; the response carries
     * delta, the list's pages and the ready pages. */
    unsigned grown = 0;
    {
        const struct pvr_replay_free_list *g = &r.global;
        uint32_t active = g->initial, ready = 0, start = 0, steps = 0;
        unsigned char response[PVR_CCB_COMMAND_BYTES];
        while (g->grow && active + g->grow <= g->maximum && steps < 4) {
            const uint32_t before = active;
            const uint32_t delta = pvr_replay_grow(g, 0xc0c007c0u, g->grow, &active, &ready, &start, response);
            uint32_t expect_ready = (uint32_t)((uint64_t)active * g->threshold / 100);
            if (expect_ready > g->grow) expect_ready = g->grow;
            expect_ready &= ~3u;
            CHECK(delta == g->grow && active == before + g->grow && ready == expect_ready);
            CHECK(start == g->maximum - before - g->grow);
            CHECK(pvr_get32(response) == (PVR_CCB_MAGIC | 110u) && pvr_get32(response + 4) == 0 &&
                  pvr_get32(response + 8) == 0xc0c007c0u && pvr_get32(response + 12) == delta &&
                  pvr_get32(response + 16) == active && pvr_get32(response + 20) == ready);
            ++steps; ++grown;
        }
        /* Too few pages left: no growth, every page current. */
        const uint32_t before = active;
        CHECK(pvr_replay_grow(g, 0xc0c007c0u, g->grow ? g->grow - 1 : 0, &active, &ready, &start, response) == 0 &&
              active == before && ready == 0 && pvr_get32(response + 12) == 0 && pvr_get32(response + 16) == before);
        /* At the maximum: none. */
        uint32_t full = g->maximum, full_ready = 4;
        CHECK(pvr_replay_grow(g, 1, UINT32_MAX, &full, &full_ready, &start, response) == 0 && full == g->maximum);
        /* A list without growth (the local list) never grows. */
        const struct pvr_replay_free_list *l = &r.local;
        uint32_t local = l->initial, local_ready = 0;
        CHECK(l->grow || pvr_replay_grow(l, 1, UINT32_MAX, &local, &local_ready, &start, response) == 0);
        CHECK(pvr_get32(response + 12) == 0);
    }
    printf("{\"buffers\": %u, \"bytes\": %llu, \"width\": %u, \"height\": %u, "
           "\"common_fields_matched\": %u, \"recorded_common_fields\": %u, \"data_words_matched\": %u, "
           "\"global_current\": %u, \"global_ready\": %u, \"local_current\": %u, \"local_ready\": %u, "
           "\"pm_pages\": %u, \"tpc_size\": %u, \"native_tpc_size\": %u, \"refused_mutants\": %u, "
           "\"growth_steps\": %u}\n",
           r.buffers, (unsigned long long)bytes, r.width, r.height, common_same, recorded_fields, data_same,
           current_pages[0], ready_pages[0], current_pages[1], ready_pages[1], r.global.initial + r.local.initial,
           pvr_get32(a + 8), need.bytes[PVR_RENDER_TPC], mutants, grown);
    free(p);
    return 0;
}
