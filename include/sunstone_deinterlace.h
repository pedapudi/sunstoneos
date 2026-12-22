#ifndef SUNSTONE_DEINTERLACE_H
#define SUNSTONE_DEINTERLACE_H
/* The DI301 deinterlacer (A733 manual 14.4): a memory-to-memory engine that reads the two fields of an interlaced NV12
 * picture from the application's memory and writes one progressive NV12 frame. The OS owns it (apps/os/deinterlace.c,
 * docs/os-device-services.md): an open powers and clocks the engine, each run submits one picture and returns when
 * the engine's finish interrupt has arrived, and a close stops it. Each call blocks its task until the OS has done the
 * work and returns 1 done or -1 refused or failed.
 *
 * Allocate each plane with ss_memory_acquire (sunstone_app.h). The output must be writable. While DI301
 * owns the planes, leave the inputs unchanged and do not access any 64-byte cache line containing output.
 * The OS cleans and invalidates those lines around the run. A successful run returns the planes to the caller.
 * A failed run can leave DMA active and the planes mapped. Keep the allocations and the same access restrictions
 * until ss_deinterlace_close succeeds. Discard the failed run's output. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* One interlaced NV12 picture of width by height pixels: its top and its bottom field. Each field has a luma plane of
 * height/2 rows and an interleaved chroma (U then V) plane of height/4 rows, each row width bytes. y and uv are the
 * addresses of a field's first luma and first chroma row; pitch is the bytes from one row of a field to the field's
 * next row in the luma plane, chroma_pitch in the chroma plane. Separate field buffers have the pitch of their own
 * rows; the fields of one interleaved frame are a row apart (ss_deinterlace_interleaved). */
struct ss_deinterlace_picture {
    uint64_t top_y, top_uv, bottom_y, bottom_uv;
    uint32_t pitch, chroma_pitch;
};
/* The two fields of an NV12 frame whose rows alternate between them, as a camera or a decoder writes one: luma at y,
 * chroma at uv, both stride bytes a row. */
static inline struct ss_deinterlace_picture ss_deinterlace_interleaved(uint64_t y, uint64_t uv, uint32_t stride)
{
    struct ss_deinterlace_picture p = {y, uv, y + stride, uv + stride, 2u * stride, 2u * stride};
    return p;
}

/* Methods. WEAVE puts the two fields' rows back together: the output's even rows are the top field's and its odd
 * rows the bottom field's. MOTION is the engine's motion-adaptive interpolation: where the picture is still it weaves,
 * where it moves it interpolates within a field; it reads the next picture as well and keeps a motion history from
 * one MOTION run to the next. The vendor's register description says the engine's one-frame output is "based on field
 * 2", the first field of `picture`; which instant a MOTION output shows is not yet measured on the board. */
enum { SS_DEINTERLACE_WEAVE = 1, SS_DEINTERLACE_MOTION = 2 };
/* Flags. BOTTOM_FIRST: the bottom field is the earlier one in time (MOTION; WEAVE places rows by field either way).
 * RESTART: start the motion history from zero, as at a cut between scenes; the history also restarts at an open and
 * when the size changes. */
enum { SS_DEINTERLACE_BOTTOM_FIRST = 1, SS_DEINTERLACE_RESTART = 2 };

/* One run. width and height are multiples of 4 from 32 by 32 to 2048 by 1280 (manual 14.4; the vendor driver's
 * crop windows need 4-pixel edges). Every pitch and stride is at least width and below 65536. next is read by MOTION
 * only. The output is width by height NV12: luma at out_y, out_stride bytes a row, and height/2 chroma rows at out_uv,
 * out_chroma_stride bytes a row. */
struct ss_deinterlace_job {
    uint32_t method, flags, width, height;
    struct ss_deinterlace_picture picture, next;
    uint64_t out_y, out_uv;
    uint32_t out_stride, out_chroma_stride;
};
/* The record of one run, in microseconds on the OS's precise timer: from the call to the engine's start (checks, the
 * IOMMU mapping and the cache maintenance), from the start to the finish interrupt, and from the interrupt to the
 * return (the IOMMU check and unmapping and the output's cache maintenance). status is the engine's status word that
 * the interrupt handler read: finish (bit 0) with busy (bit 8) clear. */
struct ss_deinterlace_done {
    uint32_t status, prepare_us, engine_us, finish_us;
};

/* Power the engine's domain, clock it at 300 MHz and bring it out of reset. 1 open (also when it was open). */
int ss_deinterlace_open(void);
/* Run one picture through the open engine and return when its output is in memory; done, when not null, receives
 * the record. -1 when the job breaks a rule above, a plane is outside the application's memory, or the engine did not
 * finish (the record's fields say how far it went). */
int ss_deinterlace_run(const struct ss_deinterlace_job *job, struct ss_deinterlace_done *done);
/* The engine's IP version word (DI 0x01c, read at the open), the module clock, and the first failure since the boot:
 * a step (0 none; enum in apps/os/deinterlace.c) and the word that failed it. 1 filled. */
struct ss_deinterlace_info {
    uint32_t ip_version, module_hz, fault, fault_detail;
};
int ss_deinterlace_info(struct ss_deinterlace_info *info);
/* Stop the engine, gate its clocks, hold it in reset and return its clock lease. 1 closed.
 * A failed close can be retried. Cleanup after a permanent device fault leaves the service unavailable. */
int ss_deinterlace_close(void);

#ifdef __cplusplus
}
#endif
#endif
