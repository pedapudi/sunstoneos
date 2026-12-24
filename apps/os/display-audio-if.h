#ifndef SUNSTONE_OS_DISPLAY_AUDIO_IF_H
#define SUNSTONE_OS_DISPLAY_AUDIO_IF_H
/* DMA owner holds the active video mode from successful start through
 * stop. A refused start or lost connection returns 0, a fault -1. */
#ifndef SUNSTONE_OMIT_DISPLAY
int os_display_audio_start(void);
int os_display_audio_unmute(void);
int os_display_audio_healthy(void);
int os_display_audio_stop(void);
#else
static inline int os_display_audio_start(void){return 0;}
static inline int os_display_audio_unmute(void){return 0;}
static inline int os_display_audio_healthy(void){return 0;}
static inline int os_display_audio_stop(void){return 0;}
#endif
#endif
