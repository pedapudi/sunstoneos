/* Private to the serialized VE0 owner and its typed sequence executors. */
#ifndef SUNSTONE_OS_VIDEO_DECODE_PRIVATE_H
#define SUNSTONE_OS_VIDEO_DECODE_PRIVATE_H
#include "sunstone_accel_obs.h"
#include "os.h"
#include "os-task.h"
#include "a733_rt_partition.h"
#include "sunstone_task_capacity.h"
#include "board.h"
#include "a733_gpu_resources.h"
#include "aarch64_device_memory.h"
#include "a733_platform_locks.h"
#include "a733_power_domains.h"
#include "a733_video_platform.h"
#include "device-owner.h"
#include "video-unit.h"
#include "dma_address_width.h"
#include "iommu.h"
#include "media-deadline.h"
#include "owner-memory.h"
#include "app_large.h"
#include "a733_storage_digest.h"
#include "quiesce.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include "sunstone_video_decode.h"
#include <stdatomic.h>
#include <string.h>
#ifdef SUNSTONE_VIDEO_DECODE_MEASURE
/* The stage-1 board record (apps/vdec-check/record.h): only the vdec-check image fills and returns it. */
#include "../vdec-check/record.h"
#define RECORD(...) __VA_ARGS__
#else
#define RECORD(...)
#endif


#if defined(SUNSTONE_VDEC_H264) || defined(SUNSTONE_VDEC_HEVC)
#define VD_SEQUENCE
#else
#define SUNSTONE_VDEC_JPEG 1
#endif
#ifdef SUNSTONE_VDEC_JPEG
#define VD_DEFAULT SS_VIDEO_DECODE_JPEG
#elif defined(SUNSTONE_VDEC_H264)
#define VD_DEFAULT SS_VIDEO_DECODE_H264
#else
#define VD_DEFAULT SS_VIDEO_DECODE_HEVC
#endif

#define GICD UINT32_C(0x03400000)
#define VD_INTID 81u
#define VD_OWNER UINT64_C(0x5645440000000001) /* "VED", lease owner of the rail, clocks and domain row */
#define VE UINT32_C(0x01c0e000)
#define VD_POISON 0xa5u
#define VD_TOKEN VD_OWNER  /* the binding's token: this owner's */
#define VD_INTID_BIT (1u<<(VD_INTID%32u))

/* Fault steps (ss_video_decode_fault). Steps below VD_STEP_WRITES write nothing, so a refusal there leaves the decoder
 * as it was. */
enum {
    VD_STEP_NONE=VU_STEP_NONE, VD_STEP_RAIL=VU_STEP_RAIL, VD_STEP_CLOCK=VU_STEP_CLOCK, VD_STEP_PCK=VU_STEP_PCK,
    VD_STEP_SUPPLY=VU_STEP_SUPPLY, VD_STEP_CONFIG=VU_STEP_CONFIG, VD_STEP_ENTRY_WORDS=VU_STEP_ENTRY_WORDS,
    VD_STEP_ENTRY=VU_STEP_ENTRY, VD_STEP_ROW=VU_STEP_ROW, VD_STEP_ROW_TIMEOUT=VU_STEP_ROW_TIMEOUT,
    /* A decode refused before the executor starts: the decoder and the IOMMU are as the open left them. */
    VD_STEP_DECODE, VD_STEP_DECODE_INPUT, VD_STEP_DECODE_OUTPUT, VD_STEP_DECODE_MEMORY, VD_STEP_DECODE_IRQ,
    VD_STEP_WRITES=16, VD_STEP_COLD, VD_STEP_STARTED_WORDS,
    /* A decode that failed once the executor started (value: its state << 16 | index, or the word named). */
    VD_STEP_DECODE_RUN, VD_STEP_DECODE_GIC, VD_STEP_DECODE_TIMEOUT, VD_STEP_DECODE_STATUS, VD_STEP_DECODE_DRAIN,
    VD_STEP_DECODE_IOMMU_FAULT, VD_STEP_DECODE_GUARD, VD_STEP_DECODE_UNATTACHED,
    VD_STEP_CLOSE=32, VD_STEP_CLOSED_WORDS, VD_STEP_CLOSE_GIC, VD_STEP_CLOSE_DETACH
};
/* One decoder buffer: an allocation of a guard page, the mapped pages and a guard page, and its device addresses,
 * likewise reserved with an unmapped page on each side. */
struct vd_buffer {uint8_t *cpu;uint64_t iova;uint32_t mapped;struct os_iommu_iova range;};
struct vd_state {
    struct video_unit u; /* the fault, the leases and the open and close the decoder shares with the encoder */
    struct a733_video_platform_config config;
    /* Each binding starts with the same decoder, including all lease and
     * fault state. Only a successful close permits replacing the binding. */
    union {
        struct a733_video_platform jpeg;
#ifdef SUNSTONE_VDEC_H264
        struct a733_h264_platform h264;
#endif
#ifdef SUNSTONE_VDEC_HEVC
        struct a733_hevc_platform hevc;
#endif
    } platform;
    unsigned codec;
#ifdef SUNSTONE_VDEC_JPEG
    struct ss_video_decode_jpeg job;
    struct ss_video_decode_done done;
    struct a733_video_jpeg_run run;
    uint32_t width,height,stride,rows,writes,drain_step,drain_value;
    struct vd_buffer buffer[3]; /* input, luma, chroma */
#endif
#ifdef VD_SEQUENCE
    struct ss_video_decode_sequence seq_job;
    struct ss_video_decode_sequence_done seq_done;
    struct a733_iommu_span spans[HEVC_BUFFERS];
    struct os_iommu_iova ranges[HEVC_BUFFERS];
#endif
    struct gicv3_spi gic;
    unsigned attached;
    atomic_uint armed,irq_seen,irq_count,stray;
    uint64_t irq_ticks;
    unsigned initialized,closed; /* closed: a fault closed the decoder for this power lifetime (the binding refuses an open) */
    RECORD(struct vdec_check_record info;)
    uint64_t limit; /* the deadline of the call that runs */
};
extern struct vd_state vd;
static inline int timely(void){return video_unit_timely(vd.limit);}
static inline int refuse(unsigned step,uint32_t value){return video_unit_refuse(&vd.u,step,value);}
static inline int stopping(void){return video_unit_stopping(&vd.u);}

/* Pack the visible rows and return the start of the next plane. */
static inline uint8_t *vd_copy_plane(uint8_t *dst,const uint8_t *src,size_t stride,size_t width,size_t rows)
{
    if(width==stride)memcpy(dst,src,width*rows);
    else for(size_t row=0;row<rows;++row)memcpy(dst+row*width,src+row*stride,width);
    return dst+width*rows;
}

int vd_faults_clear(void);
int vd_fault(unsigned step,uint32_t value);
int vd_admit(const struct a733_video_platform_config *,uint64_t *);
int vd_ready(void *);
int vd_gic_words(uint32_t w[3]);

struct vd_sequence_ops {
    int (*init)(const struct a733_video_platform_config *);
    int (*decode)(const uint8_t *,uint8_t *);
};
extern const struct vd_sequence_ops vd_h264,vd_hevc;
#endif
