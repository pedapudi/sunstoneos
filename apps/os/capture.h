#ifndef SUNSTONE_OS_CAPTURE_H
#define SUNSTONE_OS_CAPTURE_H
#include "sunstone_app.h"
static inline size_t os_i2s_frame_bytes(const struct ss_audio_format *f)
{
    if (!f || (f->bits != 16 && f->bits != 32) || f->valid_bits > f->bits ||
        !f->channels || f->channels > 2) return 0;
    return f->channels * (f->bits / 8u);
}
/* The I2S owner validates the clock plan, allocates the finite window
 * and binds the calling task until the final copy and close. */
int os_audio_capture_open(const struct ss_audio_format *);
int os_audio_capture_close(void);
int os_audio_capture_read(uint32_t sequence, void **pcm, size_t *bytes);
#endif
