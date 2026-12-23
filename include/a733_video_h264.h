/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_VIDEO_H264_H
#define SUNSTONE_A733_VIDEO_H264_H
#include <stddef.h>
#include <stdint.h>

#define A733_H264_PICTURES 16u
#define A733_H264_MAX_SLICE (4u * 1024 * 1024)
/* H.264 pipeline 8..15, intram 20, transform 21, bitstream DMA 22, writeback 23.
 * Pinned h264_hal.h FUNC_STATUS fields; VP8/AVS/startcode modes stay disabled. */
#define A733_H264_BUSY_MASK UINT32_C(0x00f0ff00)
enum a733_h264_buffer { A733_H264_INPUT, A733_H264_Y, A733_H264_C,
    A733_H264_PICTURE_INFO, A733_H264_MV, A733_H264_NEIGHBOR, A733_H264_BUFFERS };
struct a733_h264_span { uint64_t iova, bytes; };
/* One progressive 4:2:0 frame per slice, one short-term reference. */
struct a733_h264_config {
    uint32_t width,height,visible_width,visible_height,crop_left,crop_top;
    uint32_t profile,level,sid,pid,frame_bits,poc_bits,refs,deblock,sps,pps;
    int32_t init_qp,chroma;
};
struct a733_h264_picture {
    uint32_t slice_offset,slice_bytes,header_bits,shs,shs2,qp;
    uint32_t frame_num,poc,idr,slot;
};
struct a733_h264_job {
    const uint8_t *input;
    size_t input_bytes;
    struct a733_h264_span buffers[A733_H264_BUFFERS];
    struct a733_h264_config config;
    struct a733_h264_picture pictures[A733_H264_PICTURES];
    uint32_t count,continuation,previous_poc,stride,mv_field;
};
struct a733_h264_ops {
    int (*now_us)(void *, uint64_t *);
    int (*acquire)(void *, const struct a733_h264_job *, uint64_t, uint64_t *);
    /* Publish each encoded slice at offset zero, preserving NAL/EPB bytes.
     * Keep both output and MV slots and shared scratch through continuation. */
    int (*prepare)(void *, uint64_t, const struct a733_h264_job *, uint64_t);
    int (*read)(void *, uint64_t, uint32_t, uint32_t *, uint64_t);
    int (*write)(void *, uint64_t, uint32_t, uint32_t, uint64_t);
    /* Verify owned private copied bytes; an optional qualification oracle,
     * fault/status/guard checks and live lifetime govern publication. Retain DMA;
     * successful CPU copying does not establish producer or transaction drain.
     * acquire/prepare/copied return 1 complete, 0 pending, -1 failure.
     * read/write return exactly 1 after ordered access, otherwise failure.
     */
    int (*copied)(void *, uint64_t, uint64_t);
};
enum a733_h264_state { A733_H264_NEW, A733_H264_ACQUIRE,
    A733_H264_IDENTIFY, A733_H264_PREPARE, A733_H264_CHECK,
    A733_H264_PROGRAM, A733_H264_INIT, A733_H264_FLUSH, A733_H264_HEADER_WAIT,
    A733_H264_TRIGGER, A733_H264_WAIT, A733_H264_DISABLE, A733_H264_ACK,
    A733_H264_COPY, A733_H264_MB_COUNT, A733_H264_COPIED, A733_H264_FAULT };
struct a733_h264_run {
    struct a733_h264_ops ops;
    struct a733_h264_job job;
    void *context;
    uint64_t token, deadline, last_now, version;
    uint32_t identity_high, status, format;
    unsigned index, flushed, flush_bits, picture_index;
    enum a733_h264_state state;
};
/* No MMIO. Parse immutable Annex B bytes into a fresh job before allocating
 * or publishing DMA. Only a fully copied predecessor permits a P start. */
int a733_h264_parse(struct a733_h264_job *,const uint8_t *,size_t,
    const struct a733_h264_run *previous,uint32_t sizes[A733_H264_BUFFERS]);
/* Serialized owner, no reentry. Terminal failure retains all mappings. */
int a733_h264_begin(struct a733_h264_run *, const struct a733_h264_ops *, void *,
                   const struct a733_h264_job *, uint64_t deadline_us);
/* At most one external operation per poll, plus monotonic time checks.
 * Returns 0 pending, 1 immutable verified private copy, -1 retained failure. */
int a733_h264_poll(struct a733_h264_run *);
int a733_h264_next(struct a733_h264_run *);
#endif
