/* A host SDK for apps/g2d-check/main.c (checks/g2d-check-host.py). The surfaces' memory is host buffers, and ss_g2d_run
 * performs the copy on the CPU: ARGB8888 to ARGB8888 or BGRA8888, a byte reverse of each 32-bit word, with a source
 * pixel whose alpha byte is 0 written as 0x00000000, as board run 1794723622887180087-445859c1 measured
 * (apps/g2d-check/host.py). Built with -DNO_CONVERT, the copy ignores the output format, as an engine that converts
 * nothing would. Built with -DEXACT_TRANSPARENT, it copies alpha-0 pixels like any other. ss_finish writes the result
 * to the file named by the first argument. */
#include "sunstone_app.h"
void g2d_check_main(void);
int ss_main_task(unsigned priority, uint32_t stack_bytes, uint32_t affinity) { (void)priority; (void)stack_bytes; (void)affinity; return 0; }
int ss_progress_window(uint64_t window_us) { (void)window_us; return 0; }
#include "sunstone_g2d.h"
#include "a733_g2d_csc_tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REGION_BYTES 2097152u
static uint8_t regions[2][REGION_BYTES];
static const char *path;
static unsigned interrupts;
static const char *mode;
int ss_file_stat(const char *name, uint64_t *size, int *directory)
{
    if (!mode || strcmp(name, "/input/yu12")) return -1;
    if (size) *size = 4;
    *directory = 0;
    return 0;
}

/* ss_memory_acquire hands out the host buffers in the order the application asks (zeroed, as the OS gives them). */
static unsigned acquired;
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{
    if(acquired > 1 || bytes > REGION_BYTES || access != (SS_MEMORY_READ | SS_MEMORY_WRITE | (mode ? SS_MEMORY_UNCACHED : 0))) return SS_MEMORY_INVALID;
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
    FILE *f = fopen(path, "wb");
    if(!f || fwrite(result, 1, bytes, f) != bytes || fclose(f)) exit(2);
    exit(0);
}
void ss_fail(uint32_t detail) { fprintf(stderr, "ss_fail %u\n", detail); exit(3); }
int ss_g2d_open(struct ss_g2d_info *info)
{
    memset(info, 0, sizeof(*info));
    info->magic = SS_G2D_INFO_MAGIC; info->bytes = sizeof(*info);
    return 1;
}
int ss_g2d_close(struct ss_g2d_closed *closed) { memset(closed, 0, sizeof(*closed)); return 1; }
int ss_g2d_fault(uint32_t *step, uint32_t *value) { *step = 0; *value = 0; return 1; }
static uint32_t convert(uint32_t w, uint32_t from, uint32_t to)
{
#ifndef EXACT_TRANSPARENT
    if(!(w >> 24)) return 0;
#endif
#ifdef NO_CONVERT
    (void)from; (void)to;
    return w;
#else
    if(from != 0 || (to != 0 && to != 3)) exit(4);
    return to == 3 ? __builtin_bswap32(w) : w;
#endif
}
/* For these flat images every filter returns its input. Read the actual
 * planes and apply the fixed-point conversion table to each output pixel. */
static void planar(const struct ss_g2d_job *j)
{
    const struct ss_g2d_surface *s = &j->source;
    if (j->op != SS_G2D_CONVERT || s->format != SS_G2D_FORMAT_YU12 || j->output.format ||
        j->csc != SS_G2D_CSC_BT601_FULL || j->w != 128 || j->h != 128 || j->sx || j->sy ||
        j->ow != (128u >> interrupts) || j->oh != j->ow) exit(6);
    const uint8_t *src = buffer(s->base), *cb = src + s->chroma_offset;
    const uint8_t *cr = cb + s->chroma_stride * (s->height / 2);
    if (!strcmp(mode, "swap")) { const uint8_t *tmp = cb; cb = cr; cr = tmp; }
    uint8_t *out = buffer(j->output.base) + j->output.offset;
    for (unsigned row = 0; row < j->oh; ++row)
        for (unsigned x = 0; x < j->ow; ++x) {
            unsigned sx = x * j->w / j->ow, sy = row * j->h / j->oh;
            unsigned y = src[s->offset + sy * s->stride + sx], i = sy / 2 * s->chroma_stride + sx / 2;
            uint8_t *dst = out + (row + j->dy) * j->output.stride + (x + j->dx) * 4;
            for (unsigned c = 0; c < 3; ++c) {
                const int32_t *a = &a733_g2d_csc_tables[j->csc - 1][4 * c];
                dst[2 - c] = (a[0] * (int)y + a[1] * cb[i] + a[2] * cr[i] + a[3]) >> 10;
            }
            dst[3] = 255;
        }
    if (!strcmp(mode, "overrun")) out[j->output.height * j->output.stride - 1] = 0;
}
static void blit(const struct ss_g2d_job *j)
{
    if(j->op != SS_G2D_BLIT || !buffer(j->source.base) || !buffer(j->output.base) || j->source.stride != j->output.stride)
        exit(4);
    const uint8_t *src = buffer(j->source.base) + j->source.offset;
    uint8_t *out = buffer(j->output.base) + j->output.offset;
    for(uint32_t y = 0; y < j->h; ++y)
        for(uint32_t x = 0; x < j->w; ++x) {
            uint32_t w;
            memcpy(&w, src + (size_t)(j->sy + y) * j->source.stride + (size_t)(j->sx + x) * 4, 4);
            w = convert(w, j->source.format, j->output.format);
            memcpy(out + (size_t)(j->dy + y) * j->output.stride + (size_t)(j->dx + x) * 4, &w, 4);
        }
}
int ss_g2d_run(const struct ss_g2d_job *j, struct ss_g2d_done *done)
{
    if (mode && !strcmp(mode, "refuse") && interrupts == 1) return -1;
    if (mode) planar(j);
    else blit(j);
    memset(done, 0, sizeof(*done));
    if (mode) done->iommu_scan = 1;
    done->magic = SS_G2D_DONE_MAGIC; done->bytes = sizeof(*done);
    done->irq_count = ++interrupts; done->rcq_status = 0x105; done->status_after = 4;
    return 1;
}
int main(int argc, char **argv)
{
    if(argc != 2 && argc != 3) return 1;
    if(argc == 3) mode = argv[2];
    path = argv[1];
    g2d_check_main();
    return 5;
}
