/* Three opaque blits of the same rectangle, alternating two disjoint pairs of mapped regions: four 2 MiB blocks taken
 * with ss_memory_acquire. */
#include "sunstone_app.h"
#include "sunstone_g2d.h"
#include <stdint.h>

void g2d_check_init(void);
void g2d_check_main(void);

enum {
    REGIONS = 4, PAIRS = REGIONS / 2, OPS = 3, WORDS = (2u << 20) / sizeof(uint32_t),
    WIDTH = 395, HEIGHT = 257, STRIDE = WIDTH + 16, FIRST = 16,
    SX = 108, SY = 13, DX = 8, DY = 44, COPY_W = 282, COPY_H = 114
};
#define MAGIC UINT32_C(0x41564f49) /* "IOVA" */

struct operation {
    int32_t result;
    uint32_t source_iova, output_iova, irq_count, iommu_scan, iommu_attached;
    uint32_t mismatches[REGIONS];
    uint64_t output_base, prelaunch_ticks, engine_ticks, retire_ticks;
};
struct result {
    uint32_t magic, bytes;
    int32_t open_result, close_result;
    uint32_t completed, fault_step, fault_value, module_hz;
    struct operation ops[OPS];
};
_Static_assert(sizeof(struct result) == 248, "g2d-check/iova.py decodes this layout");
/* The result is larger than the OS's fixed 48-byte record. */
const uint32_t ss_result_bytes = sizeof(struct result);

static struct result report = {.magic = MAGIC, .bytes = sizeof(report)};
static struct ss_g2d_job job;
static int run_call(void *record) { return ss_g2d_run(&job, record); }
static int open_call(void *record) { return ss_g2d_open(record); }
static int close_call(void *record) { return ss_g2d_close(record); }

static int finish_call(int (*call)(void *), void *result)
{
    for (;;) {
        const int r = call(result);
        if(r) return r;
        if(ss_stop_requested()) ss_fail(1);
        ss_progress();
        ss_g2d_wait(100000);
    }
}

/* One 2 MiB block, which the CPU fills and checks and the engine reads or writes; null when none is free. */
static uint32_t *region(void)
{
    void *base = NULL;
    return ss_memory_acquire(WORDS * sizeof(uint32_t), SS_MEMORY_READ | SS_MEMORY_WRITE, &base) == SS_MEMORY_OK ?
        base : NULL;
}

/* A distinct seed for every region and every job. Opaque alpha makes a blit copy all four bytes. */
static uint32_t pixel(unsigned region_id, unsigned generation, unsigned i)
{
    const uint32_t seed = (generation * REGIONS + region_id + 1) * UINT32_C(0x00102f91);
    const uint32_t colour = (seed + i * UINT32_C(0x006df7af)) & UINT32_C(0x00ffffff);
    return UINT32_C(0xff000000) | colour;
}

static void fill(uint32_t *p, unsigned index, unsigned generation)
{
    for(unsigned i = 0; i < WORDS; ++i) p[i] = pixel(index, generation, i);
}

/* Check every word, including untouched regions, the surface margins and the remainder of the 2 MiB region. */
static unsigned mismatches(const uint32_t *p, unsigned index, unsigned generation)
{
    unsigned count = 0;
    for(unsigned i = 0; i < WORDS; ++i) {
        uint32_t expect = pixel(index, generation, i);
        if(!(index & 1) && generation && i >= FIRST) {
            const unsigned y = (i - FIRST) / STRIDE, x = (i - FIRST) % STRIDE;
            if(y >= DY && y < DY + COPY_H && x >= DX && x < DX + COPY_W)
                expect = pixel(index + 1, generation, FIRST + (y - DY + SY) * STRIDE + x - DX + SX);
        }
        count += p[i] != expect;
    }
    return count;
}

void g2d_check_init(void) { ss_main_task(2, 8192, SS_CORE(2)); }

void g2d_check_main(void)
{
    uint32_t *regions[REGIONS];
    unsigned generation[PAIRS] = {0};
    for(unsigned i = 0; i < REGIONS; ++i) {
        regions[i] = region();
        if(!regions[i]) {
            ss_finish(&report, sizeof(report));
            return;
        }
        fill(regions[i], i, 0);
    }

    struct ss_g2d_info info;
    report.open_result = finish_call(open_call, &info);
    if(report.open_result == 1) {
        report.module_hz = info.module_hz;
        for(unsigned i = 0; i < OPS; ++i) {
            const unsigned pair = i % PAIRS, dest = 2 * pair, src = dest + 1;
            generation[pair] = i + 1;
            fill(regions[dest], dest, generation[pair]);
            fill(regions[src], src, generation[pair]);
            const struct ss_g2d_surface in = {.base = (uintptr_t)regions[src], .offset = FIRST * sizeof(uint32_t),
                .width = WIDTH, .height = HEIGHT, .stride = STRIDE * sizeof(uint32_t)};
            job = (struct ss_g2d_job){.op = SS_G2D_BLIT, .source = in, .output = in,
                .sx = SX, .sy = SY, .dx = DX, .dy = DY, .w = COPY_W, .h = COPY_H};
            job.output.base = (uintptr_t)regions[dest];
            struct ss_g2d_done done = {0};
            struct operation *op = &report.ops[i];
            op->result = finish_call(run_call, &done);
            op->source_iova = done.source_iova;
            op->output_iova = done.output_iova;
            op->irq_count = done.irq_count;
            op->iommu_scan = done.iommu_scan;
            op->iommu_attached = done.iommu_attached;
            op->output_base = (uintptr_t)regions[dest];
            if(op->result != 1) break;
            op->prelaunch_ticks = done.launch_ticks - done.submit_ticks;
            op->engine_ticks = done.irq_ticks - done.launch_ticks;
            op->retire_ticks = done.done_ticks - done.irq_ticks;
            ++report.completed;
            unsigned errors = 0;
            for(unsigned n = 0; n < REGIONS; ++n) {
                op->mismatches[n] = mismatches(regions[n], n, generation[n / 2]);
                errors += op->mismatches[n];
            }
            if(errors) break;
        }
        struct ss_g2d_closed closed;
        report.close_result = finish_call(close_call, &closed);
    }
    (void)ss_g2d_fault(&report.fault_step, &report.fault_value);
    ss_finish(&report, sizeof(report));
}
