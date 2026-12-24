/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_USB_MIC_H
#define SUNSTONE_USB_MIC_H
#include "sunstone_app.h"
#ifdef __cplusplus
extern "C" {
#endif

/* One application task uses the first USB Audio microphone. Start queues
 * capture at the requested rate (1), or returns SS_USB_NO_DEVICE while
 * absent, SS_USB_HOST_FAILED on host failure or -1 on refusal. Keep the
 * same rate until detach. An unsupported format fails on read. */
int ss_usb_mic_start(uint32_t rate_hz);

/* Read up to capacity signed mono PCM frames. Return the frame count,
 * 0 while pending, SS_USB_MIC_LOST on truncated input or FIFO overflow,
 * SS_USB_HOST_FAILED on host failure or -1 on disconnect or error.
 * After a negative result stop before starting a new recording. */
#define SS_USB_MIC_LOST (-4)
int ss_usb_mic_read(int16_t *samples, unsigned capacity);

/* Stop discards unread samples. Return 1 once idle, 0 while draining or
 * a negative error. A failed transport may require unplugging the device.
 * For any pending operation take ss_usb_generation() before the call,
 * then use ss_usb_wait_since() with that generation and a deadline. */
int ss_usb_mic_stop(void);

#ifdef __cplusplus
}
#endif
#endif
