/* Copy a 1080p rectangle from a 1440p surface to a padded destination.
 * Alternate two physical pairs through the same device addresses. */
#include "sunstone_app.h"
#include "sunstone_g2d.h"
#include <stdint.h>

void g2d_check_init(void);
void g2d_check_main(void);

enum {
    REGIONS = 4, PAIRS = REGIONS / 2, OPS = 3, FIRST = 16,
    WIDTH = 1920, HEIGHT = 1080, STRIDE = WIDTH + 16,
    SOURCE_WIDTH = 2560, SOURCE_HEIGHT = 1440, SOURCE_STRIDE = SOURCE_WIDTH + 32,
    SX = (SOURCE_WIDTH - WIDTH) / 2, SY = (SOURCE_HEIGHT - HEIGHT) / 2
};
static unsigned words(unsigned index)
{
    return FIRST + ((index & 1) ? SOURCE_STRIDE * SOURCE_HEIGHT : STRIDE * HEIGHT);
}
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

static uint32_t *region(unsigned index)
{
    void *base = NULL;
    return ss_memory_acquire(words(index) * sizeof(uint32_t), SS_MEMORY_READ | SS_MEMORY_WRITE, &base) == SS_MEMORY_OK ?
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
    for(unsigned i = 0; i < words(index); ++i) p[i] = pixel(index, generation, i);
}

/* Check every word, including the other pair, leading guards and row padding. */
static unsigned mismatches(const uint32_t *p, unsigned index, unsigned generation)
{
    unsigned count = 0;
    for(unsigned i = 0; i < words(index); ++i) {
        uint32_t expect = pixel(index, generation, i);
        if(!(index & 1) && generation && i >= FIRST) {
            const unsigned y = (i - FIRST) / STRIDE, x = (i - FIRST) % STRIDE;
            if(x < WIDTH)
                expect = pixel(index + 1, generation, FIRST + (y + SY) * SOURCE_STRIDE + x + SX);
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
        regions[i] = region(i);
        if(!regions[i]) {
            ss_finish(&report, sizeof(report));
            return;
        }
        fill(regions[i], i, 0);
        ss_progress();
    }

    struct ss_g2d_info info;
    report.open_result = ss_g2d_open(&info);
    if(report.open_result == 1) {
        report.module_hz = info.module_hz;
        for(unsigned i = 0; i < OPS; ++i) {
            const unsigned pair = i % PAIRS, dest = 2 * pair, src = dest + 1;
            generation[pair] = i + 1;
            fill(regions[dest], dest, generation[pair]);
            fill(regions[src], src, generation[pair]);
            struct ss_g2d_job job = {
                .op = SS_G2D_BLIT, .sx = SX, .sy = SY, .w = WIDTH, .h = HEIGHT,
                .source = {.base = (uintptr_t)regions[src], .offset = FIRST * sizeof(uint32_t),
                    .width = SOURCE_WIDTH, .height = SOURCE_HEIGHT, .stride = SOURCE_STRIDE * sizeof(uint32_t)},
                .output = {.base = (uintptr_t)regions[dest], .offset = FIRST * sizeof(uint32_t),
                    .width = WIDTH, .height = HEIGHT, .stride = STRIDE * sizeof(uint32_t)}
            };
            struct ss_g2d_done done = {0};
            struct operation *op = &report.ops[i];
            op->result = ss_g2d_run(&job, &done);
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
                ss_progress();
            }
            if(errors) break;
        }
        struct ss_g2d_closed closed;
        report.close_result = ss_g2d_close(&closed);
    }
    (void)ss_g2d_fault(&report.fault_step, &report.fault_value);
    ss_finish(&report, sizeof(report));
}
