#include "os.h"
#include "application.h"
#include "capture.h"
#include "audio-stream.h"

/* Bind the I2S stream once before scheduling: its state and default 16-bit period size. No pin, clock, DMA0 or I2S
 * register is touched until the first ss_capture_open opens the service (apps/os/audio.c). */
static unsigned capture_bound;
int os_capture_start(void)
{
    if(capture_bound)return 0;
    /* Each open supplies its format and buffer. */
    static const struct os_audio_stream_config binding={.format={16000,1,16,0,0},.period_bytes=OS_AUDIO_CAPTURE_PERIOD_BYTES};
    capture_bound=1;
    /* A stream that cannot be bound (no memory for its state) leaves the image without capture: the open then fails,
     * not the boot. */
    (void)os_audio_stream_open(&binding);
    return 1;
}
int ss_capture_open(const struct ss_audio_format *f)
{
    if (!f || os_application_live() != 1) return -1;
    const struct ss_audio_format format = *f;
    if (!os_i2s_frame_bytes(&format) || !format.min_frames || format.min_frames > format.max_frames) return -1;
    return os_audio_capture_open(&format);
}

int ss_capture_close(void)
{
    return os_application_live() == 1 ? os_audio_capture_close() : -1;
}

int ss_capture(uint32_t sequence, void **pcm, size_t *bytes)
{
    if (!sequence || !pcm || !bytes || os_application_live() != 1) return -1;
    return os_audio_capture_read(sequence, pcm, bytes);
}
