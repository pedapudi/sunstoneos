#ifndef SUNSTONE_AUDIO_STREAM_H
#define SUNSTONE_AUDIO_STREAM_H
#include "sunstone_app.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One task owns I2S0 until stop succeeds. For playback use ss_i2s_submit.
 * Start queues continuous input with a ring of periods (at least one).
 * The format follows ss_capture_open, ignoring min_frames and max_frames.
 * Returns 1 queued or -1 on error. */
#define SS_I2S_CAPTURE_PERIOD_BYTES 4096u
int ss_i2s_capture_start(const struct ss_audio_format *format, uint32_t periods);

struct ss_i2s_period {
    const uint8_t *data;
    uint32_t bytes, frames;
    /* Both indices start at zero and advance through ring overflow.
     * lost_frames counts frames dropped since the preceding read. */
    uint64_t sequence, first_frame, lost_frames;
    /* Monotonic microseconds around the DMA owner's channel retirement.
     * These observations follow sampling. They give no wire timestamp. */
    uint64_t observed_before_us, observed_after_us;
};

/* Read returns 1 with a borrowed period, 0 while empty or -1 on error.
 * ss_i2s_wait_until waits for a period or, after stop, for DMA to drain.
 * Release returns 1 and invalidates the oldest borrowed pointer, or -1
 * with no loan. A full ring drops new input and preserves all loans. */
int ss_i2s_capture_read(struct ss_i2s_period *out);
int ss_i2s_capture_release(void);
/* Stop ends reads and discards unread periods. Return outstanding loans
 * with release. Retry stop until it returns 1 (closed), 0 means DMA or
 * loans remain, -1 means failure. */
int ss_i2s_capture_stop(void);

#ifdef __cplusplus
}
#endif
#endif
