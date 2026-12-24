#ifndef SUNSTONE_AUDIO_STREAM_H
#define SUNSTONE_AUDIO_STREAM_H
#include "sunstone_app.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One task owns I2S0. Reserve one writable playback slot using the same
 * format, size and part rules as ss_i2s_submit. Returns 1 with exactly
 * bytes available, 0 while busy or -1 on error. Fill the entire span.
 * Commit queues it with any required silence. Cancel abandons the slot.
 * Both return 1 on success or -1 on error. A late refill can fail if
 * DMA finished the previous period. Use ss_i2s_play_stop to recover.
 * The pointer expires on commit (even on failure), cancel or play_stop.
 * ss_i2s_play_stop cancels the loan before stopping queued audio.
 * Commit or cancel before calling ss_i2s_wait_until. */
int ss_i2s_play_reserve(const struct ss_audio_format *format, size_t bytes, enum ss_i2s_part part, void **pcm);
/* Same loan and commit protocol for the active HDMI video output.
 * Supply interleaved stereo S16LE at 48 kHz. Reserve every part here.
 * A commit queues work. Check ss_i2s_play_done for sink refusal or loss
 * (-1) and call ss_i2s_play_stop before retrying. Success covers DMA and
 * I2S3 FIFO drain only. Stop playback before switching display modes. */
int ss_hdmi_audio_reserve(size_t bytes, enum ss_i2s_part part, void **pcm);
int ss_i2s_play_commit(void);
int ss_i2s_play_cancel(void);

/* One task owns I2S0 until stop succeeds.
 * The default period is SS_I2S_CAPTURE_PERIOD_BYTES. The sized form
 * accepts one or more eight-word DMA bursts up to that size. Each
 * sample word occupies two bytes at 16 bits or four bytes at 32 bits.
 * Start queues continuous input with a ring of periods (at least one).
 * The format follows ss_capture_open, ignoring min_frames and max_frames.
 * Returns 1 queued or -1 on error. */
#define SS_I2S_CAPTURE_PERIOD_BYTES 4096u
int ss_i2s_capture_start(const struct ss_audio_format *format, uint32_t periods);
int ss_i2s_capture_start_sized(const struct ss_audio_format *format, uint32_t periods, uint32_t period_bytes);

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
