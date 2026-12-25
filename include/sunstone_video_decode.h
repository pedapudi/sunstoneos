#ifndef SUNSTONE_VIDEO_DECODE_H
#define SUNSTONE_VIDEO_DECODE_H
/* Video decoder class for VE0. The first ss_video_decode_open powers the decoder. One OS
 * device owner does every register access (apps/os/video_decode.c, apps/os/device-owner.h, docs/video-decode-os.md).
 * Open, decode and close block until the owner replies with 1 on success or -1 on refusal or failure.
 * The owner handles requests in arrival order. Calls after OS shutdown begins return -1.
 *
 * Open powers PCK600 domain 2 through the shared power-domain owner, cold-starts the decoder with PLL_VE0 at 624 MHz and
 * reads its identity. Each open selects one linked codec for all jobs until close. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Close successfully before switching codecs. Open without an explicit codec
 * selects the first linked decoder in the order JPEG, H.264, HEVC. */
enum { SS_VIDEO_DECODE_JPEG=1 };
int ss_video_decode_open_codec_until(unsigned codec,uint64_t deadline_us);
int ss_video_decode_open(void);
int ss_video_decode_open_until(uint64_t deadline_us);
/* Close: the quiesce (module gate, bus gate, reset, then PLL_VE0 disabled; domain 2 stays ON). That is the entry state of the
 * start, so a later open starts the decoder again and may follow at once. After an open that failed past its first write,
 * close runs the same steps once and returns -1 with the fault kept (ss_video_decode_fault); the decoder then stays closed
 * for the rest of the board's power lifetime, and the application can end normally. */
int ss_video_decode_close(void);
/* One baseline JPEG picture (8-bit YCbCr 4:2:0 or horizontal 4:2:2, one interleaved scan, up to 16384 per side and 16 MiB input), read from input_bytes
 * bytes at input_offset of the application's memory at input_base, decoded into packed active YU12 (the width by
 * height Y plane, then the Cb plane and the Cr plane, each (width+1)/2 by (height+1)/2) written at output_offset of
 * the writable memory at output_base, which must hold output_bytes >= the active bytes. Each base is the address
 * ss_memory_acquire returned for that memory (sunstone_app.h). The two extents must not overlap. The owner copies the input before the decoder reads it and writes the output after completion and drain.
 * Validation refusals leave the service open for subsequent requests. */
struct ss_video_decode_jpeg {
    uint64_t input_base, output_base;
    uint64_t input_offset, output_offset;
    uint32_t input_bytes, output_bytes;
};
/* Answer with the decoded size, active bytes written, status at completion and system-counter ticks (24 MHz).
 * Measurement images also fill sha256 with the output digest. Ordinary builds leave it zero. */
#define SS_VIDEO_DECODE_DONE_MAGIC UINT32_C(0x454e4456) /* "VDNE" */
struct ss_video_decode_done {
    uint32_t magic, bytes, width, height, output_bytes, status;
    uint8_t sha256[32];
    uint64_t trigger_ticks, irq_ticks, done_ticks;
};
/* Borrow the packed YU12 output of a successful JPEG call. Width is also
 * the luma pitch in bytes. Cr follows ceil(height / 2) rows of Cb.
 * Keep the allocation live and the pixels unchanged until the last reader
 * finishes. A DMA reader needs device-accessible memory and a confirmed
 * completion or drain before reuse. Return 1 for a valid layout and 0
 * without changing out if the result is inconsistent. */
struct ss_video_yu12 {
    uint64_t base, offset, chroma_offset;
    uint32_t width, height, chroma_stride;
};
static inline int ss_video_decode_jpeg_view(const struct ss_video_decode_jpeg *job,
                                             const struct ss_video_decode_done *done,
                                             struct ss_video_yu12 *out)
{
    if (!job || !job->output_base || !done || !out || done->magic != SS_VIDEO_DECODE_DONE_MAGIC ||
        done->bytes != sizeof(*done) || !done->width || !done->height ||
        done->width > 16384 || done->height > 16384) return 0;
    const uint32_t y = done->width * done->height, pitch = (done->width + 1) / 2;
    const uint32_t bytes = y + 2 * pitch * ((done->height + 1) / 2);
    if (bytes != done->output_bytes || bytes > job->output_bytes ||
        job->output_base > UINT64_MAX - job->output_offset ||
        job->output_base + job->output_offset > UINT64_MAX - bytes) return 0;
    const struct ss_video_yu12 view = {job->output_base, job->output_offset,
        job->output_offset + y, done->width, done->height, pitch};
    *out = view;
    return 1;
}

/* The deadline is absolute system-counter time in microseconds. Zero sets no job deadline.
 * Supply a separate writable result that stays live until return. Only success publishes the result.
 * A failure can still leave pixels in the destination. */
int ss_video_decode_jpeg_until(const struct ss_video_decode_jpeg *job, struct ss_video_decode_done *out,
                                      uint64_t deadline_us);
/* Submit complete Annex B pictures in decoding order. Start with an IDR
 * and parameter sets. A subsequent call on the same open may continue with
 * P pictures that reference their predecessors. Serialize calls for one
 * stream. Keep the input immutable until return. Use the JPEG memory and
 * deadline rules above. The input limit is 16 MiB per call. Close before
 * changing coded dimensions.
 *
 * H.264 accepts up to 16 progressive pictures per call through 1920 by 1088
 * coded, including 1920 by 1080 with cropping. Set first_picture_bytes to
 * zero. The parser accepts Baseline and High with CAVLC, one short-term
 * reference and no custom scaling or weighting. The slice NAL must fit the
 * next power of two covering one coded YU12 frame with luma stride rounded
 * to 32 bytes (minimum 4096, maximum 4 MiB). Output is packed visible YU12.
 *
 * HEVC Main 8-bit accepts progressive 4:2:0, CTB64, coded width below 8192
 * and coded height through 4352. Supply VPS, SPS, PPS and IDR.
 * Set first_picture_bytes to input_bytes or the optional P start code offset.
 * To continue on this open, pass one P referencing its predecessor and set
 * first_picture_bytes to zero. A fresh IDR request replaces the parameter
 * sets even on rejection. Input slots grow after drain for larger slices.
 * The SPS conformance window defines the visible width and height.
 * Each packed NV12 picture takes visible width * visible height * 3/2 bytes.
 * All require one slice per picture and the parser's supported syntax. */
enum { SS_VIDEO_DECODE_H264=264, SS_VIDEO_DECODE_HEVC=265 };
#define SS_VIDEO_DECODE_MAX_PICTURES 16
struct ss_video_decode_sequence {
    uint64_t input_base, output_base;
    uint64_t input_offset, output_offset;
    uint32_t input_bytes, output_bytes;
    uint32_t codec, first_picture_bytes;
};
struct ss_video_decode_frame {
    uint64_t trigger, irq, copied; /* system-counter ticks */
    uint32_t status, reserved;
};
struct ss_video_decode_sequence_done {
    uint32_t pictures, picture_bytes, stray; /* stray decoder interrupts since boot */
    uint32_t width, height; /* visible pixels */
    uint64_t requested;
    struct ss_video_decode_frame frame[SS_VIDEO_DECODE_MAX_PICTURES];
};
/* Pictures start at output_offset and follow each other without padding.
 * Supply a separate writable out until return. Only 1 publishes the answer.
 * Discard the destination on failure, even if it contains a partial sequence. */
int ss_video_decode_sequence_until(const struct ss_video_decode_sequence *job,
                                   struct ss_video_decode_sequence_done *out, uint64_t deadline_us);
/* 1 with the step and value of the check that refused or failed, 0 when none, -1 without the service. */
int ss_video_decode_fault(uint32_t *step, uint32_t *value);
#ifdef __cplusplus
}
#endif
#endif
