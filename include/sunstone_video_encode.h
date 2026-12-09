#ifndef SUNSTONE_VIDEO_ENCODE_H
#define SUNSTONE_VIDEO_ENCODE_H
/* Video encoder class: compress raw pictures into JPEG (and, in a later stage, H.264). Any application that holds raw
 * pictures can use it: a camera pipeline, a recorder, a thumbnailer or a network sender. An application declares the
 * video-encode device in its manifest.json ("devices": {"required": ["video-encode"]}); the session grants it with
 * SS_DEVICE_VIDEO_ENCODE. One OS owner task does every register access (apps/os/video_encode.c,
 * docs/designs/video-encode.md). The application owns every buffer: pictures and compressed output are large regions
 * of its own ledger (sunstone_large.h), named by region index and byte offset. Every call returns at once: 1 done, 0 not
 * yet (repeat the identical call after ss_video_encode_wait), -1 refused or failed. One request is in flight.
 *
 * The interface names no part. What the encoder part supports (formats, sizes, qualities) is reported by
 * ss_video_encode_caps; a request outside it is refused with its reason in ss_video_encode_fault, never approximated.
 *
 * Open powers the encoder's domain through the shared power-domain owner and cold-starts it (docs/designs/video-encode.md);
 * close quiesces it again. After a close the encoder stays closed for the rest of the board's power lifetime. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Raw picture layouts. NV12: the width-by-height Y plane (stride = width), then one interleaved Cb,Cr plane at half
 * the height with the same stride. */
enum { SS_VIDEO_FORMAT_NV12 = 1 };
/* What the open encoder part accepts for one JPEG picture. A part that takes any size reports width_min = 1 and
 * width_max = height_max up to its own limit; the first part takes one geometry. */
struct ss_video_encode_caps {
    uint32_t formats;                 /* bit mask of SS_VIDEO_FORMAT_*, by value */
    uint32_t width_min, width_max, height_min, height_max;
    uint32_t quality_min, quality_max; /* 1..100, the usual scale: 50 is the standard tables, 100 the finest */
    uint32_t max_output_bytes;        /* the largest compressed picture the part can write */
};
int ss_video_encode_caps(struct ss_video_encode_caps *out);
/* Open: power, cold start and identity. */
int ss_video_encode_open(void);
/* Close: module gate, bus gate, reset, then the encoder's PLL disabled; the domain stays ON. */
int ss_video_encode_close(void);
/* One baseline JPEG picture (4:2:0) from input_bytes bytes at input_offset of the large region input_region, written as a
 * complete JFIF file at output_offset of the writable large region output_region, which must hold output_bytes. The two
 * extents must not overlap. The owner stages the picture in memory the device reads, never lets the device see the
 * application's regions, and writes the output only after the completion interrupt, the drain and its fault scan. */
struct ss_video_encode_jpeg {
    uint32_t input_region, output_region;
    uint64_t input_offset, output_offset;
    uint32_t input_bytes, output_bytes;
    uint32_t format, width, height, quality;
};
/* The answer to an encode: the compressed size, the SHA-256 of the written file, the encoder's status word at
 * completion and the system counter (24 MHz) at the trigger, at the completion interrupt and when the output was
 * written; busy_ticks is the owner's CPU time for the picture (staging, programming, completion and copy-out), which
 * excludes the wait for the device. */
#define SS_VIDEO_ENCODE_DONE_MAGIC UINT32_C(0x454e4556) /* "VENE" */
struct ss_video_encode_done {
    uint32_t magic, bytes, width, height, output_bytes, status;
    uint8_t sha256[32];
    uint64_t trigger_ticks, irq_ticks, done_ticks, busy_ticks;
    /* The system counter when the picture was submitted, and its position in the stream (0 first). */
    uint64_t submit_ticks;
    uint32_t sequence, reserved;
};
int ss_video_encode_jpeg(const struct ss_video_encode_jpeg *job);
/* A stream of pictures on one open. submit queues a picture (up to SS_VIDEO_ENCODE_QUEUE ahead of the oldest not yet reaped):
 * 1 queued, 0 queue full (reap, or wait, and repeat), -1 refused. The owner encodes them in order and overlaps its work on one
 * with the device's encode of the next. reap copies the oldest finished picture's answer into out: 1 encoded, 0 none yet,
 * -1 that picture was refused or failed (ss_video_encode_fault names why). One task submits and reaps. ss_video_encode_jpeg is
 * one picture through the same queue. All of a stream's pictures use the same two large regions (picture and output), mapped
 * for the device whole on the first. */
#define SS_VIDEO_ENCODE_QUEUE 4u
int ss_video_encode_submit(const struct ss_video_encode_jpeg *job);
int ss_video_encode_reap(struct ss_video_encode_done *out);
/* Copy the answer of the latest encode into out: 1 copied, 0 none yet, -1 not granted. */
int ss_video_encode_done(struct ss_video_encode_done *out);
/* 1 with the step and value of the check that refused or failed, 0 when none, -1 when the device is not granted. */
int ss_video_encode_fault(uint32_t *step, uint32_t *value);
/* Block until the request in flight is answered or wait_us elapses. */
void ss_video_encode_wait(uint32_t wait_us);
#ifdef __cplusplus
}
#endif
#endif
