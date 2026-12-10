#ifndef SUNSTONE_VIDEO_ENCODE_H
#define SUNSTONE_VIDEO_ENCODE_H
/* Video encoder class: compress raw pictures into JPEG pictures or an H.264 stream. Any application that holds raw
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
/* Raw picture layouts (4:2:0), luma first with the job's stride as its pitch and height rows, then the chroma at stride * height
 * bytes beyond it. NV12: one plane of interleaved Cb,Cr (the same stride, half the rows); NV21: the same with Cr first; I420: the
 * Cb plane (half the stride, half the rows) and then the Cr plane; YV12: Cr then Cb. The part reads whole 16 by 16 blocks, so a
 * picture whose size is not a multiple of 16 is read past its last columns and rows (from the stride's padding and from what
 * follows); the file's header crops them. */
enum { SS_VIDEO_FORMAT_NV12 = 1, SS_VIDEO_FORMAT_NV21 = 2, SS_VIDEO_FORMAT_I420 = 3, SS_VIDEO_FORMAT_YV12 = 4 };
/* What the open encoder part accepts for one JPEG picture: a side from the minimum to the maximum, at most max_pixels in all, the
 * formats of the mask, a quality in range, and a stride from the width to max_stride. */
struct ss_video_encode_caps {
    uint32_t formats;                 /* bit mask of SS_VIDEO_FORMAT_*, by value */
    uint32_t width_min, width_max, height_min, height_max;
    uint32_t quality_min, quality_max; /* the usual scale: 50 is the standard tables; the part takes 10 to 99 */
    uint32_t max_output_bytes;        /* largest output span the JPEG bit-count register can represent */
    uint32_t max_stride, max_pixels;
    /* H.264: codecs is a bit mask of SS_VIDEO_CODEC_*, by value; a stream's width and height are even, from the minimum, and its
     * macroblocks (16 by 16 blocks) at most h264_max_macroblocks. A size outside is refused, never approximated. */
    uint32_t codecs, h264_width_min, h264_height_min, h264_max_macroblocks;
};
int ss_video_encode_caps(struct ss_video_encode_caps *out);
/* Open: reserve the declared number of submitted and unreaped pictures, power the encoder and check its identity. */
struct ss_video_encode_stream_config {
    uint32_t outstanding;
    /* Maximum H.264 access unit in bytes. Zero uses the output region's
     * capacity, limited by the encoder's bitstream size register. */
    uint32_t h264_picture_bytes;
};
/* The deadline is in absolute counter microseconds. Zero uses the application's finish time.
 * A resident application without a finish time supplies an explicit deadline. */
int ss_video_encode_open_stream_until(const struct ss_video_encode_stream_config *config, uint64_t deadline_us);
int ss_video_encode_open_stream(const struct ss_video_encode_stream_config *config);
/* Default configuration used by ss_video_encode_open. */
#define SS_VIDEO_ENCODE_QUEUE 4u
int ss_video_encode_open(void);
/* Reap every submitted picture before close to collect all answers. An early close may abandon work that has yet to
 * start. Published answers remain available through reap. */
int ss_video_encode_close(void);
/* One baseline JPEG picture (4:2:0) from input_bytes bytes at input_offset of the large region input_region, written as a
 * complete JFIF file at output_offset of the writable large region output_region, which must hold output_bytes in whole pages.
 * The file must fit that span and the hardware limit in max_output_bytes. input_bytes is at least the planes' extent, stride * height * 3 / 2 rounded up; both
 * offsets are page aligned. The two
 * extents must not overlap. The owner stages the picture in memory the device reads, never lets the device see the
 * application's regions, and writes the output only after the completion interrupt, the drain and its fault scan. */
/* An H.264 picture (codec SS_VIDEO_CODEC_H264) uses the same job. quality must be 0: the encoder codes with a fixed quantiser (26) and the
 * 8x8 transform (High profile). width and height are even and within caps (h264_*); input_bytes is at least the planes' extent; the access unit
 * (Annex B: the sequence and picture parameter sets first on an IDR picture, then the slice) is written at output_offset, and the
 * job's output_bytes is the room for it. The first picture of a stream is an IDR picture, a picture with SS_VIDEO_ENCODE_KEY starts a new
 * sequence and the owner starts one after 29 predicted pictures; ss_video_encode_done.flags tells which. The stream keeps the first
 * picture's size for the open, and uses one codec: a picture of the other codec or another size is refused. Pictures are coded in order,
 * each predicted from the one before. */
enum { SS_VIDEO_CODEC_JPEG = 0, SS_VIDEO_CODEC_H264 = 1 };
struct ss_video_encode_job {
    uint32_t input_region, output_region;
    uint64_t input_offset, output_offset;
    uint32_t input_bytes, output_bytes;
    uint32_t format, width, height, quality;
    uint32_t stride; /* the pitch of the planes in bytes, at least width */
    uint32_t flags;  /* SS_VIDEO_ENCODE_HASH, SS_VIDEO_ENCODE_KEY */
    uint32_t codec;  /* SS_VIDEO_CODEC_JPEG (0), or SS_VIDEO_CODEC_H264: see below */
};
/* Ask for the SHA-256 of the written file in the answer. It costs the owner a pass over the file (about 8 us a kilobyte), which an
 * application that does not need the digest should not pay. */
#define SS_VIDEO_ENCODE_HASH 1u
/* H.264: the picture starts a new coded sequence (an IDR picture, with the sequence and picture parameter sets ahead of it). The
 * first picture of a stream always does, and the owner starts one itself after every 29 predicted pictures, which the answer
 * reports. Every other picture is predicted from the one before. */
#define SS_VIDEO_ENCODE_KEY 2u
/* The answer to an encode: the compressed size, the SHA-256 of the written file (zero unless the job asked for it), the encoder's status word at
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
    uint32_t sequence, flags; /* flags: SS_VIDEO_ENCODE_DONE_KEY */
};
#define SS_VIDEO_ENCODE_DONE_KEY 1u /* the picture is an IDR picture, written with the parameter sets */
int ss_video_encode_picture(const struct ss_video_encode_job *job);
int ss_video_encode_picture_until(const struct ss_video_encode_job *job, uint64_t deadline_us);
/* A stream of pictures on one open. submit queues a picture when the number outstanding is below the declared capacity:
 * 1 queued, 0 queue full (reap, or wait, and repeat), -1 refused. The owner encodes them in order and overlaps its work on one
 * with the device's encode of the next. reap copies the oldest finished picture's answer into out: 1 encoded, 0 none yet,
 * -1 that picture was refused or failed (ss_video_encode_fault names why). One task submits and reaps.
 * All pictures use the same two large regions, one for input and one for output. Keep each submitted input immutable and
 * give each outstanding picture a disjoint output span until it is reaped. */
int ss_video_encode_submit(const struct ss_video_encode_job *job);
/* Absolute counter microseconds for the queued picture, hardware completion
 * and result. Zero selects the application's finish time, which also bounds an
 * explicit deadline when present. A resident application without a finish
 * time supplies a deadline for each picture. */
int ss_video_encode_submit_until(const struct ss_video_encode_job *job, uint64_t deadline_us);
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
