/* Internal I2S0 serial loopback. The header outputs stay disabled. */
#include "sunstone_app.h"
#include "loopback.h"

int16_t i2s_received[LOOP_SAMPLES + LOOP_TAIL];
struct i2s_tx_observation i2s_queue_end, i2s_drain;
static int16_t pattern[LOOP_SAMPLES];
static struct {
    uint64_t ticks;
    int16_t queued, done;
    uint8_t leading, channels;
    uint16_t mismatches, first_mismatch, silent;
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

void i2s_loopback_main(void)
{
    int directory;
    const int stereo = ss_file_stat("/input/stereo", NULL, &directory) == 0 && !directory;
    result.channels = stereo ? 2 : 1;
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
        while (!(result.done = ss_i2s_play_done()) && ss_counter_ticks() / 24u < deadline)
            ss_wait_until(deadline);
    }
    result.ticks = ss_counter_ticks() - start;
    if (result.done == 1) {
        result.queue_end = i2s_queue_end;
        result.drain = i2s_drain;
        /* Count initial idle words. Require the whole pattern followed
         * by at least one silent word inside the finite RX window. */
        while (result.leading < tail && !i2s_received[result.leading]) ++result.leading;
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
