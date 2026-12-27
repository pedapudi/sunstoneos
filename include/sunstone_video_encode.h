#ifndef SUNSTONE_VIDEO_ENCODE_H
#define SUNSTONE_VIDEO_ENCODE_H
/* Open a stream to encode JPEG pictures or H.264 video. A single picture uses
 * the same queue. Submit it once, then reap its result before reusing the buffers.
 * Open and close block until the owner finishes and return 1 on success or -1
 * on failure. After a clean close, reap every outstanding result before opening
 * another stream. The new stream can use either codec. A device fault blocks
 * further opens until reboot.
 * See docs/designs/video-encode.md for the service and its limits. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The luma plane has height rows at the job's stride. Chroma starts at stride * height.
 * NV12 and NV21 interleave the chroma samples, with Cb and Cr first respectively.
 * I420 and YV12 store separate half-stride planes, with Cb and Cr first respectively.
 * The encoder reads complete 16 by 16 macroblocks and the file describes only the active dimensions. */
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
    /* Maximum H.264 access unit in bytes. Zero uses the output memory's
     * capacity, limited by the encoder's bitstream size register. */
    uint32_t h264_picture_bytes;
};
/* The deadline is in absolute counter microseconds. Zero asks for no deadline of the job's own: the job runs until it completes or a stop ends the OS run (the run has
 * no time bound). */
int ss_video_encode_open_stream_until(const struct ss_video_encode_stream_config *config, uint64_t deadline_us);
int ss_video_encode_open_stream(const struct ss_video_encode_stream_config *config);
/* Close retires the active picture and stops the encoder. A successful early close
 * marks pictures still in the queue as failed. Published answers remain available through reap. */
int ss_video_encode_close(void);
/* Input and output use distinct memories. The input offset must be page-aligned.
 * input_bytes describes the active layout and
 * must be at least stride * height * 3 / 2 rounded up. The backing input within its memory also covers the complete
 * macroblocks, including bottom padding up to the next 16-row boundary. Keep that backing immutable through reap.
 * The encoder reads the application input directly. For JPEG it writes entropy data into the application's output
 * between the header and end marker the owner writes. JPEG requires a page-aligned output_offset and
 * a whole number of output pages within max_output_bytes. The CPU copies H.264 output from a private ring,
 * so output_offset and output_bytes need no alignment for H.264. */
/* An H.264 picture (codec SS_VIDEO_CODEC_H264) uses the same job. quality must be 0: the encoder codes with a fixed quantiser (26) and the
 * 8x8 transform (High profile). width and height are even and within caps (h264_*); input_bytes is at least the planes' extent; the access unit
 * (Annex B: the sequence and picture parameter sets first on an IDR picture, then the slice) is written at output_offset, and the
 * job's output_bytes is the room for it. The first picture of a stream is an IDR picture, a picture with SS_VIDEO_ENCODE_KEY starts a new
 * sequence and the owner starts one after 29 predicted pictures; ss_video_encode_done.flags tells which. The stream keeps the first
 * picture's size for the open, and uses one codec: a picture of the other codec or another size is refused. Pictures are coded in order,
 * each predicted from the one before. */
enum { SS_VIDEO_CODEC_JPEG = 0, SS_VIDEO_CODEC_H264 = 1 };
struct ss_video_encode_job {
    uint64_t input_base, output_base; /* the addresses ss_memory_acquire returned for the two memories */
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
 * first picture of a stream always does, and the owner starts one itself after every 29 predicted pictures and after a picture
 * that was coded but answered -1 (too large for its output, or late), which the answer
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
    uint64_t submit_ticks;    /* System counter at queue publication, before the owner starts work. */
    uint32_t sequence, flags; /* Zero-based submission order and SS_VIDEO_ENCODE_DONE_KEY. */
};
#define SS_VIDEO_ENCODE_DONE_KEY 1u /* the picture is an IDR picture, written with the parameter sets */
/* A stream of pictures on one open. submit queues a picture when the number outstanding is below the declared capacity:
 * 1 queued, 0 queue full (reap before retrying), -1 refused. The owner encodes them in order and overlaps its work on one
 * with the device's encode of the next. reap copies the oldest finished picture's answer into out: 1 encoded, 0 none yet,
 * -1 that picture was refused or failed (ss_video_encode_fault names why). One task submits and reaps.
 * All pictures use the same two memories, one for input and one for output. Keep each submitted input immutable and
 * give each outstanding picture a disjoint output span until it is reaped. Keep both allocations alive from
 * submission until close. The OS holds the pair from first preparation through shutdown.
 * After a device fault, failed pictures become available to reap once the OS stops DMA and returns the output to
 * the CPU. If shutdown fails, reap returns SS_VIDEO_ENCODE_RETAINED for any remaining
 * pictures without consuming them or writing out. Stop waiting and leave both allocations
 * untouched until reboot. ss_video_encode_fault reports the fault. */
#define SS_VIDEO_ENCODE_RETAINED (-2)
int ss_video_encode_submit(const struct ss_video_encode_job *job);
/* Absolute counter microseconds for the queued picture, hardware completion and result.
 * When the interrupt arrives in time and the owner observes it late, the owner retires the picture and reap reports
 * a late result. Zero asks for no deadline of the job's own: the job runs until it completes or a stop ends the OS run (the run has
 * no time bound). */
int ss_video_encode_submit_until(const struct ss_video_encode_job *job, uint64_t deadline_us);
int ss_video_encode_reap(struct ss_video_encode_done *out);
/* 1 with the step and value of the check that refused or failed, 0 when none, -1 without the service.
 * While open, the submitting task sees its immediate refusal until its next submit, completed reap or lifecycle call.
 * A service fault takes precedence. */
int ss_video_encode_fault(uint32_t *step, uint32_t *value);
/* Block until an answer is ready, fault recovery finishes or wait_us elapses. */
void ss_video_encode_wait(uint32_t wait_us);
#ifdef __cplusplus
}
#endif
#endif
