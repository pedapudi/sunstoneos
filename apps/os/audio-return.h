#ifndef SUNSTONE_OS_AUDIO_RETURN_H
#define SUNSTONE_OS_AUDIO_RETURN_H
#include <stdint.h>

#define OS_AUDIO_RETURN_MAGIC UINT64_C(0x31524f4944554153)
#define OS_AUDIO_RETURN_OWNER UINT64_C(0x49325330444d4130)
#define OS_AUDIO_RETURN_FRAMES 8192u

/* Secure EL3 owns the DMA0 gates and route for an admitted I2S run. The run ends in a system reset (the OS stop), so
 * nothing is handed back. Zero is success. These calls make no MMIO when the sealed session grants no I2S. */
unsigned os_audio_return_check(void);
unsigned os_audio_return_prepare(uint64_t deadline);
#endif
