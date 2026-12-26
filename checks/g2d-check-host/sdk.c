/* A host SDK for apps/g2d-check/main.c (checks/g2d-check-host.py). The surfaces' memory is host buffers, and ss_g2d_run
 * performs the copy on the CPU: ARGB8888 to ARGB8888 or BGRA8888, a byte reverse of each 32-bit word, with a source
 * pixel whose alpha byte is 0 written as 0x00000000, as board run 1794723622887180087-445859c1 measured
 * (apps/g2d-check/host.py). Built with -DNO_CONVERT, the copy ignores the output format, as an engine that converts
 * nothing would. Built with -DEXACT_TRANSPARENT, it copies alpha-0 pixels like any other. ss_finish writes the result
 * to the file named by the first argument. */
#include "sunstone_app.h"
#include "sunstone_video_decode.h"
#include "a733_video_jpeg.h"
void g2d_check_main(void);
int ss_main_task(unsigned priority, uint32_t stack_bytes, uint32_t affinity) { (void)priority; (void)stack_bytes; (void)affinity; return 0; }
int ss_progress_window(uint64_t window_us) { (void)window_us; return 0; }
#include "sunstone_g2d.h"
#include "a733_g2d_csc_tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REGION_BYTES (8u << 20)
_Alignas(64) static uint8_t regions[2][REGION_BYTES];
static const char *path;
static unsigned interrupts;
static const char *mode;
static unsigned input_size, second_size, opens, closes;
static int nv12;
static uint64_t ticks;
uint64_t ss_counter_ticks(void) { return ++ticks; }
int ss_clock_ready(void) { return 1; }
int ss_throttled(void) { return 0; }
void ss_wait_until(uint64_t t) { (void)t; exit(7); }
int ss_file_open(const char *name, unsigned flags)
{
    if (flags != SS_FILE_READ) return -1;
    if (second_size && !strcmp(name, "/input/jpeg2")) return 2;
    return !strcmp(name, nv12 ? "/input/nv12" : "/input/jpeg") ? 1 : -1;
}
long ss_file_read(int fd, uint64_t offset, void *data, size_t bytes)
{
    if(offset || bytes != (fd == 2 ? second_size : input_size)) exit(7);
    return (long)fread(data, 1, bytes, stdin);
}
int ss_file_close(int fd) { return fd == 1 || fd == 2 ? 0 : -1; }

int ss_file_stat(const char *name, uint64_t *size, int *directory)
{
    if (second_size && !strcmp(name, "/input/jpeg2")) { *size = second_size; *directory = 0; return 0; }
    if (input_size && !strcmp(name, nv12 ? "/input/nv12" : "/input/jpeg")) { *size = input_size; *directory = 0; return 0; }
    if (!mode || strcmp(name, "/input/yu12")) return -1;
    if (size) *size = 4;
    *directory = 0;
    return 0;
}

/* ss_memory_acquire hands out the host buffers in the order the application asks (zeroed, as the OS gives them). */
static unsigned acquired;
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{
    if(acquired > 1 || bytes > REGION_BYTES || access != (SS_MEMORY_READ | SS_MEMORY_WRITE | (mode && (!input_size || acquired) ? SS_MEMORY_UNCACHED : 0))) return SS_MEMORY_INVALID;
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
int ss_video_decode_open_until(uint64_t until)
{
    if (opens != closes || until <= ticks / 24) exit(8);
    ++opens;
    return opens == 2 && !strcmp(mode, "refuse-reopen") ? -1 : 1;
}
int ss_video_decode_close(void)
{
    if (++closes != opens) exit(8);
    return 1;
}
static int refused;
int ss_video_decode_fault(uint32_t *step, uint32_t *value)
{
    *step = refused ? 11 : 0;
    *value = refused;
    return refused;
}
int ss_video_decode_jpeg_until(const struct ss_video_decode_jpeg *j, struct ss_video_decode_done *p,
                                      uint64_t until)
{
    struct a733_video_jpeg jpeg;
    struct a733_video_jpeg_tables tables;
    const unsigned source = interrupts & 1;
    const unsigned bytes = source ? second_size : input_size;
    if (j->input_bytes > bytes || j->output_bytes != 3110400 ||
        opens != 1 + interrupts / 30 || closes != opens - 1 || until <= ticks / 24) exit(8);
    refused = !a733_video_jpeg_parse(buffer(j->input_base) + j->input_offset, j->input_bytes, &jpeg);
    if (refused) return -1;
    if (j->input_bytes != bytes || !a733_video_jpeg_prepare(&jpeg, &tables) || jpeg.mcu_height != 8) exit(8);
    uint8_t *dst = buffer(j->output_base) + j->output_offset;
    if (second_size) {
        /* Use the archived VE0 outputs to check C scaling and every
         * checksum against the two single-frame results. */
        static uint8_t planes[2][3110400];
        if (!interrupts && fread(planes, 1, sizeof(planes), stdin) != sizeof(planes)) exit(8);
        memcpy(dst, planes[source], j->output_bytes);
    } else {
        /* Model the 4:2:0 reduction of the host's raw 4:2:2 decode. */
        if (fread(dst, 1, 2073600, stdin) != 2073600) exit(8);
        for (unsigned i = 2073600; i < j->output_bytes; i += 960) {
            uint8_t rows[1920];
            if (fread(rows, 1, sizeof(rows), stdin) != sizeof(rows)) exit(8);
            for (unsigned x = 0; x < 960; ++x) dst[i+x] = (rows[x] + rows[960+x] + 1) / 2;
        }
    }
    *p = (struct ss_video_decode_done){.magic = SS_VIDEO_DECODE_DONE_MAGIC, .bytes = sizeof(*p),
        .width = jpeg.width, .height = jpeg.height, .output_bytes = j->output_bytes, .status = 1};
    p->trigger_ticks = ++ticks;
    p->irq_ticks = ++ticks;
    p->done_ticks = ++ticks;
    if (!strcmp(mode, "bad-size")) --p->width;
    return 1;
}

static int sample(const uint8_t *plane, int stride, int x, int y, int chroma)
{
    const int luma[4] = {17, 30, 17, 0}, uvx[4] = {1, 22, 34, 7}, uvy[4] = {0, 16, 48, 0};
    int h = 32;
    for (int i = 0; i < 4; ++i) {
        int col = (chroma ? 2*x-2 : 4*x-1) + i, v = 32;
        for (int k = 0; k < 4; ++k) {
            int row = (chroma ? 2*y-2 : 4*y-1) + k;
            v += (chroma ? uvy : luma)[k] * plane[(row < 0 ? 0 : row)*stride + (col < 0 ? 0 : col) * (chroma && nv12 ? 2 : 1)];
        }
        h += (chroma ? uvx : luma)[i] * (v >> 6);
    }
    return h >> 6;
}
int ss_g2d_open_until(struct ss_g2d_info *info, uint64_t until)
{
    if (!strcmp(mode, "bad-size") || until <= ticks / 24) exit(9);
    return ss_g2d_open(info);
}
int ss_g2d_run_until(const struct ss_g2d_job *j, struct ss_g2d_done *done, uint64_t until)
{
    const struct ss_g2d_surface *s = &j->source;
    if (j->op != SS_G2D_CONVERT || s->format != (nv12 ? SS_G2D_FORMAT_NV12 : SS_G2D_FORMAT_YU12) ||
        j->output.format || j->csc != SS_G2D_CSC_BT601_FULL || j->w != 1920 || j->h != 1080 || j->sx || j->sy ||
        j->ow != 480 || j->oh != 270 || until <= ticks / 24) exit(9);
    const uint8_t *base = buffer(s->base), *cb = base + s->chroma_offset;
    const uint8_t *cr = cb + (nv12 ? 1 : s->chroma_stride * (s->height / 2));
    for (unsigned y = 0; y < j->oh; ++y)
        for (unsigned x = 0; x < j->ow; ++x) {
            int l = sample(base + s->offset, s->stride, x, y, 0);
            int u = sample(cb, s->chroma_stride, x, y, 1);
            int v = sample(cr, s->chroma_stride, x, y, 1);
            uint8_t *dst = buffer(j->output.base) + j->output.offset + (y+j->dy)*j->output.stride + (x+j->dx)*4;
            for (unsigned c = 0; c < 3; ++c) {
                const int32_t *a = &a733_g2d_csc_tables[j->csc - 1][4*c];
                int value = (a[0]*l + a[1]*u + a[2]*v + a[3]) >> 10;
                dst[2-c] = value < 0 ? 0 : value > 255 ? 255 : value;
            }
            dst[3] = 255;
        }
    *done = (struct ss_g2d_done){.magic = SS_G2D_DONE_MAGIC, .bytes = sizeof(*done),
        .irq_count = interrupts + 1, .rcq_status = 0x105, .status_after = 4, .iommu_scan = 1,
        .source_iova = 0x400200, .output_iova = 0x200000, .iommu_attached = !interrupts};
    ++interrupts;
    done->submit_ticks = ++ticks;
    done->launch_ticks = ++ticks;
    done->irq_ticks = ++ticks;
    done->done_ticks = ++ticks;
    return 1;
}
int main(int argc, char **argv)
{
    if(argc < 2 || argc > 5) return 1;
    if(argc >= 3) mode = argv[2];
    if(argc == 5) second_size = (unsigned)strtoul(argv[4], NULL, 10);
    if(argc >= 4) input_size = (unsigned)strtoul(argv[3], NULL, 10);
    nv12 = mode && !strcmp(mode, "nv12");
    path = argv[1];
    g2d_check_main();
    return 5;
}
