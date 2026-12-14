/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_DEINTERLACE_H
#define SUNSTONE_A733_DEINTERLACE_H
#include <stddef.h>
#include <stdint.h>
#define A733_DEINTERLACE_FRAME_BYTES 460800u
/* At most three repeated jobs follow the first: the driver's plan keeps the source's history for that many
 * (a733_deinterlace_next). */
#define A733_DEINTERLACE_MAX_REPEATS 3u
#define A733_DEINTERLACE_MAX_WIDTH 640u
#define A733_DEINTERLACE_MAX_HEIGHT 480u
#define A733_DEINTERLACE_FORMAT_NV12 UINT32_C(0x3231564e)
#define A733_DEINTERLACE_WEAVE 1u
#define A733_DEINTERLACE_MOTION 2u
#define A733_DEINTERLACE_TNR 3u
/* TNR strength. Zero keeps the source's fixed strength 0x3a. The others take
 * the pinned adaptive initial gain for LOW 38, MIDDLE 48 or HIGH 62. */
#define A733_DEINTERLACE_STRENGTH_FIXED 0u
#define A733_DEINTERLACE_STRENGTH_LOW 1u
#define A733_DEINTERLACE_STRENGTH_MIDDLE 2u
#define A733_DEINTERLACE_STRENGTH_HIGH 3u
#define A733_DEINTERLACE_MD_BYTES 76800u
#define A733_DEINTERLACE_TNR_MD_BYTES 307200u
/* One deinterlacing job sequence. Combined-field NV12 and top field first. Mode1 (WEAVE) reads one frame per job;
 * modes 2 and 3 read the previous and current full frames for the first job and start with zero motion-flag history.
 * Mode2 produces NV12; mode3 produces planar YUV420 with the selected strength, which is zero outside mode3. repeats
 * adds that many jobs; each consumes one more input frame and produces one more output. */
struct a733_deinterlace_job {
    uint32_t width,height,y_stride,uv_stride,format,mode,top_field_first;
    uint16_t strength,repeats;
};
static inline int a733_deinterlace_geometry_valid(const volatile struct a733_deinterlace_job *s)
{
    return s && s->width==640 && s->height==480 && s->y_stride==640 &&
        s->uv_stride==640 && s->format==A733_DEINTERLACE_FORMAT_NV12 &&
        (s->mode==A733_DEINTERLACE_WEAVE || s->mode==A733_DEINTERLACE_MOTION || s->mode==A733_DEINTERLACE_TNR) && s->top_field_first==1 &&
        s->strength<=A733_DEINTERLACE_STRENGTH_HIGH && (!s->strength || s->mode==A733_DEINTERLACE_TNR) &&
        s->repeats<=A733_DEINTERLACE_MAX_REPEATS;
}
static inline unsigned a733_deinterlace_jobs(const struct a733_deinterlace_job *s)
{return 1u+s->repeats;}
static inline size_t a733_deinterlace_input_bytes(const struct a733_deinterlace_job *s)
{return (size_t)A733_DEINTERLACE_FRAME_BYTES*(s->repeats+(s->mode==A733_DEINTERLACE_WEAVE?1u:2u));}
#define A733_DEINTERLACE_BASE UINT32_C(0x05400000)
#define A733_DEINTERLACE_SOURCE_IOVA UINT32_C(0x10000000)
#define A733_DEINTERLACE_OUTPUT_IOVA UINT32_C(0x10400000)
#define A733_DEINTERLACE_CURRENT_IOVA UINT32_C(0x10800000)
#define A733_DEINTERLACE_FLAG_IN_IOVA UINT32_C(0x10c00000)
#define A733_DEINTERLACE_FLAG_OUT_IOVA UINT32_C(0x10c20000)
#define A733_DEINTERLACE_TNR_FLAG_OUT_IOVA UINT32_C(0x10c50000)
#define A733_DEINTERLACE_WEAVE_WORDS 34u
#define A733_DEINTERLACE_MODULE UINT32_C(0x00000001)
#define A733_DEINTERLACE_PLAN_BYTES 0x5000u
#define A733_DEINTERLACE_CLIENT_BYTES 4096u
/* CPU-only register generation. This image is never mapped into master9.
 * job counts the jobs generated after the first. client holds the pinned
 * source's client and algorithm history between jobs; it refers to this
 * plan, so a copied plan is never valid. */
struct a733_deinterlace_plan {
    uint32_t words[A733_DEINTERLACE_PLAN_BYTES/4];uintptr_t self;unsigned ready,job;
    _Alignas(16) unsigned char client[A733_DEINTERLACE_CLIENT_BYTES];
};
struct a733_deinterlace_word {uint32_t offset,mask;};
int a733_deinterlace_commands(struct a733_deinterlace_plan *,const struct a733_deinterlace_job *);
/* Generates the next job of the sequence. The caller first stores
 * the finished job's hardware statistics at their offsets in words[]. */
int a733_deinterlace_next(struct a733_deinterlace_plan *,const struct a733_deinterlace_job *);
const struct a733_deinterlace_word *a733_deinterlace_words(size_t *);
const struct a733_deinterlace_word *a733_deinterlace_tnr_words(size_t *);
/* Read-only statistics the pinned source collects after each job. */
const struct a733_deinterlace_word *a733_deinterlace_statistics(size_t *);
int a733_deinterlace_plan_valid(const struct a733_deinterlace_plan *);
void a733_deinterlace_bitfields(uint32_t [6]);
#endif
