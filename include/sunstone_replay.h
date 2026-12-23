#ifndef SUNSTONE_REPLAY_H
#define SUNSTONE_REPLAY_H

#include "sunstone_app.h"

/* Each reader borrows raw PCM after any container header. Keep the recording
 * unchanged while using the reader or any returned slice. */
struct ss_replay {
    const uint8_t *pcm;
    size_t frames, cursor;
    uint64_t start_ticks;
    uint32_t frame_bytes, window, minimum, paced_rate;
};

/* Initialize or restart a reader. Return 1 on success, 0 on invalid input. */
static inline int ss_replay_open(struct ss_replay *r, const struct ss_audio_format *f,
                                 const void *pcm, size_t bytes, uint32_t frames, unsigned paced)
{
    if (!r || !pcm || !f || paced > 1 || f->rate_hz < 8000 || f->rate_hz > 192000 ||
        f->valid_bits > f->bits || !f->channels || f->channels > 2 || (f->bits != 16 && f->bits != 24 && f->bits != 32) ||
        !f->min_frames || frames < f->min_frames || frames > f->max_frames) return 0;
    const uint32_t width = f->channels * (f->bits / 8);
    const size_t total = bytes / width;
    if (bytes % width || total < frames || (paced && total > UINT64_MAX / 24000000)) return 0;
    const struct ss_replay reader = {(const uint8_t *)pcm, total, 0, 0, width, frames,
                                     f->min_frames, paced ? f->rate_hz : 0u};
    *r = reader;
    return 1;
}

/* Return 1 with a read-only slice, 0 at EOF or -1 on error. Paced reads
 * sleep until the last frame in the window is due. */
static inline int ss_replay_next(struct ss_replay *r, const void **pcm, size_t *bytes)
{
    if (!r || !r->pcm || !pcm || !bytes) return -1;
    size_t count = r->frames - r->cursor;
    if (count < r->minimum) return 0;
    if (count > r->window) count = r->window;
    if (r->paced_rate) {
        /* Measure from the first request in 24 MHz ticks. Round the absolute
         * deadline up to microseconds so rounding never accumulates. */
        if (!r->cursor) r->start_ticks = ss_counter_ticks();
        const uint64_t ticks = (r->cursor + count) * UINT64_C(24000000);
        const uint64_t duration = ticks / r->paced_rate + (ticks % r->paced_rate != 0);
        if (duration > UINT64_MAX - r->start_ticks) return -1;
        const uint64_t due = r->start_ticks + duration;
        if (!ss_sleep_until(due / 24 + (due % 24 != 0))) return -1;
    }
    *pcm = r->pcm + r->cursor * r->frame_bytes;
    *bytes = count * r->frame_bytes;
    r->cursor += count;
    return 1;
}

#endif
