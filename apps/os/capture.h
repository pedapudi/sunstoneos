#ifndef SUNSTONE_OS_CAPTURE_H
#define SUNSTONE_OS_CAPTURE_H
#include <stddef.h>
#include <stdint.h>
struct ss_audio_format;
int os_audio_capture_memory(void);
int os_audio_capture_open(const struct ss_audio_format *);
int os_audio_capture_read(uint32_t sequence,void **pcm,size_t *bytes);
/* Application ABI declarations also proposed in sunstone_app.h. One application
 * task owns replay and ss_capture. The source is raw PCM in the format given to
 * ss_capture_open; offset skips any container header. */
int ss_capture_replay_open(uint32_t region,uint64_t offset,uint32_t frames,uint32_t paced);
#endif
