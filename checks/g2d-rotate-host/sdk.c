/* Model each destination pixel by looking up its source coordinates.
 * The second argument selects a fault for the host check. */
#include "sunstone_app.h"
void g2d_rotate_main(void);
int ss_main_task(unsigned priority, uint32_t stack_bytes, uint32_t affinity) { (void)priority; (void)stack_bytes; (void)affinity; return 0; }
int ss_progress_window(uint64_t window_us) { (void)window_us; return 0; }
#include "sunstone_g2d.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REGION_BYTES 2097152u
static uint8_t regions[2][REGION_BYTES];
static const char *path, *mode;
static unsigned released, closed;
static uint64_t ticks;
uint64_t ss_counter_ticks(void) { return ticks += 24; }
static int inject(const char *name) { return strcmp(name, mode) == 0; }
int ss_memory_release(void *base)
{
    unsigned bit = base == regions[0] ? 1 : base == regions[1] ? 2 : 0;
    if (!closed || !bit || (released & bit)) exit(6);
    released |= bit;
    return bit == 2 && inject("busy") ? SS_MEMORY_BUSY : SS_MEMORY_OK;
}
static unsigned interrupts;
static uint32_t fault_step, fault_value;

/* ss_memory_acquire hands out the host buffers in the order the application asks (zeroed, as the OS gives them). */
static unsigned acquired;
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{
    if(acquired > 1 || bytes > REGION_BYTES || access != (SS_MEMORY_READ | SS_MEMORY_WRITE)) return SS_MEMORY_INVALID;
    memset(regions[acquired], 0, REGION_BYTES);
    *base = regions[acquired++];
    return SS_MEMORY_OK;
}
/* The host buffer at a surface's base address, or null. */
static uint8_t *buffer(uint64_t base)
{
    for(unsigned i = 0; i < acquired; ++i) if(base == (uintptr_t)regions[i]) return regions[i];
    return NULL;
}
void ss_progress(void) {}
void ss_g2d_wait(uint32_t wait_us) { (void)wait_us; }
void ss_finish(const void *result, size_t bytes)
{
    if (released != (inject("close") ? 0u : 3u)) exit(7);
    FILE *f = fopen(path, "wb");
    if(!f || fwrite(result, 1, bytes, f) != bytes || fclose(f)) exit(2);
    exit(0);
}
void ss_fail(uint32_t detail) { fprintf(stderr, "ss_fail %u\n", detail); exit(3); }
int ss_g2d_open(struct ss_g2d_info *info)
{
    memset(info, 0, sizeof(*info));
    info->magic = SS_G2D_INFO_MAGIC; info->bytes = sizeof(*info);
    info->requested_ticks = ss_counter_ticks();
    info->opened_ticks = ss_counter_ticks();
    return 1;
}
int ss_g2d_close(struct ss_g2d_closed *record)
{
    memset(record, 0, sizeof(*record));
    if (inject("close")) return -1;
    record->closed_ticks = ss_counter_ticks();
    closed = 1;
    return 1;
}
int ss_g2d_fault(uint32_t *step, uint32_t *value) { *step = fault_step; *value = fault_value; return 1; }
int ss_g2d_run_until(const struct ss_g2d_job *j, struct ss_g2d_done *done, uint64_t deadline)
{
    if(deadline != ticks / 24 + 100000 || (j->op != SS_G2D_ROTATE && j->op != SS_G2D_BLIT) ||
       (j->op == SS_G2D_BLIT && (j->degrees || j->flip)) || !buffer(j->source.base) || !buffer(j->output.base) || j->source.format ||
       j->output.format || j->flip > 3 || (j->degrees != 0 && j->degrees != 90 && j->degrees != 180 && j->degrees != 270))
        return -1;
    memset(done, 0, sizeof(*done));
    done->magic = SS_G2D_DONE_MAGIC; done->bytes = sizeof(*done);
    done->submit_ticks = ss_counter_ticks();
    done->launch_ticks = ss_counter_ticks();
    if(inject("timeout") && j->degrees == 90) { fault_step = 62; fault_value = 0x10000; return -1; }
    unsigned degrees = j->degrees;
    if(inject("swap-turn")) degrees = degrees == 90 ? 270 : degrees == 270 ? 90 : degrees;
    const int swap = degrees == 90 || degrees == 270;
    const uint32_t w = j->w, h = j->h, ow = swap ? h : w, oh = swap ? w : h;
    const int input_axes = inject("input-axes") || (inject("inconsistent") && j->flip == SS_G2D_FLIP_H);
    const uint8_t *src = buffer(j->source.base) + j->source.offset;
    uint8_t *out = buffer(j->output.base) + j->output.offset;
    for(uint32_t r = 0; r < oh; ++r)
        for(uint32_t c = 0; c < ow; ++c) {
            uint32_t y, x;
            uint32_t row = r, col = c;
            if(!input_axes && (j->flip & SS_G2D_FLIP_H)) col = ow - 1 - col;
            if(!input_axes && (j->flip & SS_G2D_FLIP_V)) row = oh - 1 - row;
            switch(degrees) {
            case 0: y = row; x = col; break;
            case 180: y = h - 1 - row; x = w - 1 - col; break;
            case 90: y = h - 1 - col; x = row; break;
            default: y = col; x = w - 1 - row; break;
            }
            if(input_axes && (j->flip & SS_G2D_FLIP_H)) x = w - 1 - x;
            if(input_axes && (j->flip & SS_G2D_FLIP_V)) y = h - 1 - y;
            uint32_t v;
            memcpy(&v, src + (size_t)(j->sy + y) * j->source.stride + (size_t)(j->sx + x) * 4, 4);
            if(!(v >> 24) && (j->op == SS_G2D_BLIT || inject("zeroed"))) v = 0;
            if(r == 1 && c == 2 && inject("one-pixel")) v ^= 0x00010000;
            memcpy(out + (size_t)(j->dy + r) * j->output.stride + (size_t)(j->dx + c) * 4, &v, 4);
        }
    done->irq_ticks = ss_counter_ticks();
    done->done_ticks = ss_counter_ticks();
    done->iommu_attached = !interrupts;
    done->iommu_scan = 1;
    done->output_iova = 0x10000000;
    done->source_iova = done->output_iova + REGION_BYTES;
    done->irq_count = ++interrupts;
    if(j->op == SS_G2D_BLIT) {
        done->rcq_status = 1;
        done->reset_word = 3;
        if(inject("guard")) out[j->output.stride - 1] ^= 1;
    } else {
        done->rot_ctl = done->rot_ctl_after = 1 | (j->degrees / 90 << 4)
            | (j->flip & SS_G2D_FLIP_H ? 128 : 0) | (j->flip & SS_G2D_FLIP_V ? 64 : 0);
        done->rot_int = 0x10001;
        done->rot_int_after = 0x10000;
    }
    return 1;
}
int main(int argc, char **argv)
{
    if(argc != 3) return 1;
    path = argv[1]; mode = argv[2];
    g2d_rotate_main();
    return 5;
}
