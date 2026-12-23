#ifndef SUNSTONE_OS_CAPTURE_H
#define SUNSTONE_OS_CAPTURE_H
#include "sunstone_app.h"
static inline size_t os_i2s_frame_bytes(const struct ss_audio_format *f)
{
    if (!f || (f->bits != 16 && f->bits != 32) || f->valid_bits > f->bits ||
        !f->channels || f->channels > 2) return 0;
    return f->channels * (f->bits / 8u);
}
/* The I2S owner's side of ss_capture_open and ss_capture (apps/os/audio.c). The open gives the owner the application's
 * format and its PCM buffer (capacity bytes, whole stream periods), opens the audio service and waits for the owner to
 * configure the stream: 1 opened, -1 refused or the stream failed to come up. */
int os_audio_capture_open(const struct ss_audio_format *,uint8_t *pcm,size_t capacity);
/* Release the held allocation including headroom once the owner has stopped writing. */
int os_audio_capture_close(uint8_t *base);
int os_audio_capture_read(uint32_t sequence,void **pcm,size_t *bytes);
#endif
