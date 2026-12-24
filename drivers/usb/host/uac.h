/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_USB_HOST_AUDIO_H
#define SUNSTONE_USB_HOST_AUDIO_H
#include <stdint.h>

/* USB owner only. Start one mounted TinyUSB audio function by index.
 * Return 1 for an asynchronous start and -1 on refusal. The owner bounds
 * waits for USB events. Keep the same format until detach to reuse the
 * endpoint. A failed control or transfer completion requires detach. */
int usb_audio_start(uint8_t index, uint32_t rate);
/* Mono signed 16-bit PCM frames, 0 pending, -1 on loss, detach or failure.
 * No caller buffer is retained. Stop the stream after a read failure. */
int usb_audio_read(int16_t *samples, unsigned capacity);
/* 1 stopped, 0 pending, -1 failed. The transport must still drain DMA. */
int usb_audio_stop(void);
#endif
