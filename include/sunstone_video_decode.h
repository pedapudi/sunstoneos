#ifndef SUNSTONE_VIDEO_DECODE_H
#define SUNSTONE_VIDEO_DECODE_H
/* Video decoder class for baseline JPEG on VE0. The first ss_video_decode_open powers the decoder. One OS
 * device owner does every register access (apps/os/video_decode.c, apps/os/device-owner.h, docs/video-decode-os.md).
 * Every call blocks until the owner has run it, and returns 1 done or -1 refused or failed; calls from several tasks
 * run one at a time in the order they arrived. A call made after a stop of the OS began returns -1.
 *
 * Open powers PCK600 domain 2 through the shared power-domain owner, cold-starts the decoder with PLL_VE0 at 624 MHz and
 * reads its identity. Each decode produces one picture. One open accepts multiple pictures in succession. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Open: power, cold start and identity. */
int ss_video_decode_open(void);
int ss_video_decode_open_until(uint64_t deadline_us);
/* Close: the quiesce (module gate, bus gate, reset, then PLL_VE0 disabled; domain 2 stays ON). That is the entry state of the
 * start, so a later open starts the decoder again and may follow at once. After an open that failed past its first write,
 * close runs the same steps once and returns -1 with the fault kept (ss_video_decode_fault); the decoder then stays closed
 * for the rest of the board's power lifetime, and the application can end normally. */
int ss_video_decode_close(void);
/* One baseline JPEG picture (8-bit YCbCr 4:2:0 or horizontal 4:2:2, one interleaved scan, at most 1920 by 1080), read from input_bytes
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
int ss_video_decode_jpeg(const struct ss_video_decode_jpeg *job);
/* Absolute system-counter microseconds. Zero asks for no deadline of the job's own: the job runs until it completes or a stop ends the OS run (the run has
 * no time bound). */
int ss_video_decode_jpeg_until(const struct ss_video_decode_jpeg *,uint64_t deadline_us);
/* Decode and return this picture's answer in one call. Supply a separate writable out that stays live
 * until return. Only 1 publishes the answer. A failure can still leave pixels in the destination. */
int ss_video_decode_jpeg_result_until(const struct ss_video_decode_jpeg *job, struct ss_video_decode_done *out,
                                      uint64_t deadline_us);
/* Copy the latest service answer, which may belong to another caller. 1 copied, 0 none yet, -1 without the service. */
int ss_video_decode_done(struct ss_video_decode_done *out);
/* 1 with the step and value of the check that refused or failed, 0 when none, -1 without the service. */
int ss_video_decode_fault(uint32_t *step, uint32_t *value);
/* Returns at once: every call blocks until it is answered, so no request is in flight to wait for. Kept for callers
 * that waited for a call that returned 0, which no call returns now. */
void ss_video_decode_wait(uint32_t wait_us);
#ifdef __cplusplus
}
#endif
#endif
