#ifndef SUNSTONE_OS_AUDIO_STREAM_H
#define SUNSTONE_OS_AUDIO_STREAM_H
/* I2S0 capture and output stream of the integrated OS image (apps/os/audio.c).
 *
 * One client opens the stream once, before the scheduler starts, with a
 * format, a period size and, optionally, a ring of periods in a buffer that it
 * supplies. The binding fixes period capacity. An idle client without a
 * ring can select playback or bind a receive ring at run time
 * (os_audio_stream_configure). The client starts and stops runs and reads
 * and releases periods. Each run restarts the frame count at zero.
 *
 * The DMA0 interrupt (INTID 143) wakes the shared DMA0/I2S0 owner task on core 0.
 * The receive DMA writes each period into its own allocation. Both finite and
 * cyclic modes copy each completed period once into the client ring (cyclic mode
 * under a one-period guard and pre/post DMA position checks). When every slot is
 * read but not released, the stream drops the completed period instead, and the
 * next delivered period's first frame shows the gap. An I2S0, pin or audio PLL
 * fault stays with audio: channel 0 and I2S0 stop, clocks and pins release,
 * OS_SERVICE_AUDIO becomes unavailable, and DMA0 channel 1 and the board run on.
 *
 * Run-time calls belong to the EL1 stream owner. Applications use
 * sunstone_audio_stream.h or the scalar capture mailbox. */
#include "sunstone_audio_stream.h"
#include <stddef.h>
#include <stdint.h>

/* The PCM adapter's boot binding uses one page per period. A raw stream
 * declares its own period size when it binds its descriptors. */
#define OS_AUDIO_CAPTURE_PERIOD_BYTES SS_I2S_CAPTURE_PERIOD_BYTES

/* Little-endian samples of bits 16 or 32 in containers of the same size;
 * channels 1 or 2. The wire always carries two 32-bit slots; mono takes
 * slot 0. Both the 24.576 and 22.5792 MHz families require exact divisors. */
struct os_audio_format {
    uint32_t rate_hz;
    uint8_t channels, bits;
    uint8_t valid_bits, reserved;
};
struct os_audio_stream_config {
    struct os_audio_format format;
    /* Whole frames and 8-access bursts. DMA0's byte count and the admitted
     * allocation determine the maximum. Cyclic mode uses whole cache lines. */
    uint32_t period_bytes;
    /* Slot i starts at buffer + i * period_bytes. A null buffer and zero
     * periods and buffer_bytes defer ring setup until configure. */
    uint32_t periods;
    /* PCM slots followed by period records. Align to struct os_audio_period.
     * The client keeps the buffer reserved while the stream exists and writes none
     * of its bytes while a run is active. */
    uint8_t *buffer;
    /* 0 finite periods; 1 hardware-linked RX with one-period guard and position check.
     * Physical cyclic use requires measured DMA completion/reuse ordering (docs/i2s.md). */
    unsigned cyclic;
    size_t buffer_bytes; /* Complete span, including the period records. */
    /* Configure only. Playback reserves two pages for clips or streaming PCM. */
    unsigned playback;
};
/* One delivered period. data lies in the client's buffer and stays valid
 * until the client releases it. The two counter-clock times bracket the
 * stream's observation of the period's DMA completion; they are not wire
 * times. */
struct os_audio_period {
    const uint8_t *data;
    uint32_t bytes, frames;
    uint64_t first_frame;
    uint64_t observed_before_us, observed_after_us;
};

/* Buffer size for a PCM span and one record per declared period. Aligning the
 * PCM span allows the final records to follow the PCM without another allocation. */
static inline size_t os_audio_stream_buffer_bytes(size_t pcm, uint32_t periods)
{
    const size_t mask=_Alignof(struct os_audio_period)-1;
    if(pcm>SIZE_MAX-mask)return 0;
    const size_t padded=(pcm+mask)&~mask;
    if((size_t)periods>(SIZE_MAX-padded)/sizeof(struct os_audio_period))return 0;
    return padded+(size_t)periods*sizeof(struct os_audio_period);
}

/* Start entry, EL1 before the scheduler: validate the configuration and bind
 * the clock, pins, DMA service and interrupt for it. 1 opened, 0 refused. */
int os_audio_stream_open(const struct os_audio_stream_config *);
/* Set the format for playback or bind a receive ring. The
 * stream must be idle and unbound, as it is after ss_capture_close.
 * Each period must fit the page-rounded DMA slot fixed at boot.
 * The cyclic mode must match the binding. Returns 1 on success and 0 on refusal. */
int os_audio_stream_configure(const struct os_audio_stream_config *);
/* Start a run once the previous run has stopped. Unreleased periods of the
 * previous run are released. 1 started or already running, 0 the previous
 * run is still stopping, -1 failed or no ring. */
int os_audio_stream_start(void);
/* The next period of the current run, in order: 1 delivered, 0 none yet,
 * -1 failed. */
int os_audio_stream_read(struct os_audio_period *);
/* Release the oldest read period of the current run: 1 released, -1 none. */
int os_audio_stream_release(void);
/* Stop the current run: 1 the DMA has drained and the run has stopped,
 * 0 stopping, -1 failed. Periods already read stay valid until the next start
 * or their release. */
int os_audio_stream_stop(void);
#endif
