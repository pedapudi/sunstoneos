/* Internal I2S0 serial loopback. The header outputs stay disabled. */
#include "sunstone_app.h"
#include "loopback.h"
#include "sunstone_dma.h"
#include <string.h>

int16_t i2s_received[LOOP_SAMPLES + LOOP_TAIL];
struct i2s_tx_observation i2s_queue_end, i2s_drain;
static int16_t pattern[LOOP_SAMPLES + LOOP_TAIL];
static struct {
    /* Both intervals fit in the two-second supervision window at 24 MHz. */
    uint32_t ticks, copy_ticks;
    int16_t queued, done;
    uint8_t leading, channels;
    uint16_t mismatches, first_mismatch;
    uint8_t silent, stream_periods;
    int16_t first, last;
    struct i2s_tx_observation queue_end, drain;
} result;

void i2s_loopback_init(void);
void i2s_loopback_main(void);

void i2s_loopback_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
    ss_progress_window(2000000);
}

static void await_copy(int (*step)(void), uint64_t deadline, unsigned site)
{
    int rc;
    while (!(rc = step()) && ss_counter_ticks() / 24u < deadline) ss_wait_until(deadline);
    if (rc != 1) ss_fail(site);
}

/* Post OPEN after play. The shared owner takes at most one copy command
 * before servicing audio, so SUBMIT cannot run before playback starts. */
static void copy_during_play(size_t bytes, uint64_t start, uint64_t deadline)
{
    struct ss_dma_buffers b;
    int rc;
    while (!(rc = ss_dma_open(&b)) && ss_counter_ticks() / 24u < deadline) ss_wait_until(deadline);
    if (rc != 1 || b.bytes < bytes) ss_fail(0xd20);
    memcpy(b.source, pattern, bytes);
    while (!(rc = ss_dma_submit(0, 0, bytes)) && ss_counter_ticks() / 24u < deadline) ss_wait_until(deadline);
    if (rc != 1) ss_fail(0xd21);
    await_copy(ss_dma_complete, deadline, 0xd22);
    result.copy_ticks = (uint32_t)(ss_counter_ticks() - start);
    if (ss_i2s_play_done() || memcmp(b.destination, pattern, bytes)) ss_fail(0xd23);
    await_copy(ss_dma_reap, deadline, 0xd24);
    await_copy(ss_dma_close, deadline, 0xd25);
    if (ss_dma_retire() != 1) ss_fail(0xd26);
}

static void report(unsigned words, unsigned tail)
{
    if (result.done == 1) {
        result.queue_end = i2s_queue_end;
        result.drain = i2s_drain;
        /* Only finite clips allow leading idle words. */
        while (!result.stream_periods && result.leading < tail && !i2s_received[result.leading]) ++result.leading;
        const int16_t *pcm = i2s_received + result.leading;
        result.first = pcm[0];
        result.last = pcm[words - 1u];
        for (unsigned i = 0; i < words; ++i)
            if (pcm[i] != pattern[i]) {
                if (!result.mismatches) result.first_mismatch = i;
                ++result.mismatches;
            }
        for (unsigned i = words + result.leading; i < words + tail; ++i)
            if (!i2s_received[i]) ++result.silent;
    }
    ss_finish(&result, sizeof(result));
}

static void stream_check(void)
{
    unsigned rate = 16000;
    if (result.channels == 2) {
        /* Retire one mono RX period before stereo TX uses the same channel.
         * The pads stay disabled, so the input has no specified sample values. */
        const struct ss_audio_format format = {16000, 1, 16, 2048, 2048, 0};
        void *pcm;
        size_t bytes;
        if (ss_capture_open(&format) != 1) ss_fail(0xd32);
        int rc = ss_capture(1, &pcm, &bytes);
        if (!rc && ss_i2s_wait_until(ss_counter_ticks() / 24u + 1500000u) == 1)
            rc = ss_capture(1, &pcm, &bytes);
        if (rc != 1 || !pcm || bytes != 4096 || ss_capture_close() != 1) ss_fail(0xd33);
        int directory;
        if (ss_file_stat("/input/44100", NULL, &directory) == 0 && !directory) rate = 44100;
    }
    const unsigned words = SS_I2S_PERIOD_WORDS;
    const unsigned periods = sizeof(i2s_received) / sizeof(*i2s_received) / words;
    /* Leave one stereo frame in the last data burst. Six padding words
     * and the silent burst then fit in the receive window. */
    const unsigned tail = result.channels == 2 ? 14u : 0u;
    const unsigned samples = periods * words - tail;
    for (unsigned i = 0; i < samples; ++i) {
        int sample = (int)i + 1;
        pattern[i] = result.channels == 2 && (i & 1u) ? -sample : sample;
    }
    const uint64_t start = ss_counter_ticks();
    const uint64_t deadline = start / 24u + 1500000u;
    /* Cancel during period two, then restart and drain period four. */
    for (unsigned run = 0; run < 2; ++run) {
        pattern[0] = run ? 1 : 12345;
        for (unsigned p = 0; p < (run ? periods : 2); ++p) {
            const int16_t *pcm = pattern + p * words;
            result.queued = p + 1 == periods
                ? ss_i2s_write_last(rate, result.channels, pcm, (words - tail) * sizeof(*pcm))
                : ss_i2s_write(rate, result.channels, pcm);
            if (result.queued != 1 || (p && ss_i2s_wait_until(deadline) != 1)) ss_fail(0xd30);
        }
        if (run) break;
        if (ss_i2s_play_done() || ss_i2s_play_stop() != 0 || ss_i2s_wait_until(deadline) != 1 ||
            ss_i2s_play_stop() != 1 || ss_i2s_play_done() != -1) ss_fail(0xd31);
    }
    result.ticks = (uint32_t)(ss_counter_ticks() - start);
    result.done = ss_i2s_play_done();
    result.stream_periods = periods;
    report(samples, tail);
}

void i2s_loopback_main(void)
{
    int directory;
    const int stereo = ss_file_stat("/input/stereo", NULL, &directory) == 0 && !directory;
    result.channels = stereo ? 2 : 1;
    if (ss_file_stat("/input/stream", NULL, &directory) == 0 && !directory) stream_check();
    /* The stereo request ends one frame into a new cache line and DMA
     * burst. Its six padding words precede the final silent burst. */
    const unsigned words = stereo ? 2u * 257u : LOOP_SAMPLES;
    const unsigned tail = stereo ? 14u : LOOP_TAIL;
    if (stereo) {
        /* Disjoint signs identify swapped slots. Different strides identify
         * a repeated or dropped frame independently on either channel. */
        for (int i = 0; i < (int)words / 2; ++i) {
            pattern[2 * i] = (int16_t)(1 + 17 * i);
            pattern[2 * i + 1] = (int16_t)(-2048 - 29 * i);
        }
        pattern[0] = 12345; /* A stale first frame must fail the comparison after restart. */
    } else {
        for (unsigned i = 0; i < words; ++i)
            pattern[i] = (int16_t)(0x5a35u + 197u * i);
    }
    const uint64_t start = ss_counter_ticks();
    result.queued = ss_i2s_play(16000, result.channels, pattern, words * sizeof(*pattern));
    if (result.queued == 1) {
        /* The owner wakes this task on retirement or fault. Allow the
         * one-second DMA timeout and 500 ms for setup and teardown. */
        const uint64_t deadline = start / 24u + 1500000u;
        if (stereo) {
            copy_during_play(words * sizeof(*pattern), start, deadline);
            /* The copy establishes that both audio channels started. Stop
             * before the 528 words can fit through the FIFO, then reuse
             * both channels with a distinct first frame. */
            if (ss_i2s_play_stop() != 0 || ss_counter_ticks() - start >= 198u * 1500u) ss_fail(0xd27);
            if (ss_i2s_wait_until(deadline) != 1 || ss_i2s_play_stop() != 1 || ss_i2s_play_done() != -1)
                ss_fail(0xd28);
            pattern[0] = 1;
            if (ss_i2s_play(16000, 2, pattern, words * sizeof(*pattern)) != 1) ss_fail(0xd29);
        }
        result.done = ss_i2s_wait_until(deadline);
        if (result.done == 1) result.done = ss_i2s_play_done();
    }
    result.ticks = (uint32_t)(ss_counter_ticks() - start);
    report(words, tail);
}
