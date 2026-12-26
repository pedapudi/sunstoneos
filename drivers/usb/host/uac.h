/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_USB_HOST_AUDIO_H
#define SUNSTONE_USB_HOST_AUDIO_H
#include <stdint.h>

#define USB_AUDIO_LOST (-2)
/* TinyUSB reserves two FIFOs per function. Allow a choice of microphones
 * while keeping one isochronous stream. */
#define USB_AUDIO_FUNCTIONS 2
void os_usb_mic_mount(uint8_t index, uint16_t vid, uint16_t pid);
void os_usb_mic_unmount(uint8_t index);

/* USB owner only. Start one mounted TinyUSB audio function by index.
 * Return 1 for an asynchronous start and -1 on refusal. The owner bounds
 * waits for USB events. Keep the same format until detach to reuse the
 * endpoint. A failed control or transfer completion requires detach. */
int usb_audio_start(uint8_t index, uint32_t rate);
/* Drain the whole FIFO so the last capture callback dates the final frame.
 * Mono signed 16-bit PCM frames, 0 pending, USB_AUDIO_LOST on a gap,
 * -1 on detach or failure.
 * No caller buffer is retained. Stop the stream after a read failure. */
#define USB_AUDIO_FRAMES 512
int usb_audio_read(int16_t samples[USB_AUDIO_FRAMES], uint64_t *ticks);
/* 1 stopped, 0 pending, -1 failed. The transport must still drain DMA. */
int usb_audio_stop(void);
/* The controller reports missed intervals and drains IN before alt zero. */
void usb_audio_lost(void);
int usb_audio_drain(void);
/* 1 when the controller admitted the endpoint, 0 pending or -1 refused. */
int usb_audio_ready(void);
#endif
