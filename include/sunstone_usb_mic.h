/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_USB_MIC_H
#define SUNSTONE_USB_MIC_H
#include "sunstone_app.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Enumerate up to two USB Audio functions with capture streams. Pass zero
 * first, then the last attachment returned. Reconnect assigns a new number.
 * Return 1 on success, SS_USB_NO_DEVICE at the end, SS_USB_HOST_FAILED on
 * host failure or -1 on invalid input. */
struct ss_usb_mic_identity {
    uint32_t attachment;
    uint16_t vid, pid;
};
int ss_usb_mic_next(uint32_t after, struct ss_usb_mic_identity *identity);

/* One task controls one recording. Start queues capture (1) or returns
 * SS_USB_HOST_FAILED on host failure or -1 on refusal. The endpoint stays
 * with that attachment and rate until unplug. Unsupported formats and
 * asynchronous start failures surface on read. */
int ss_usb_mic_start(uint32_t attachment, uint32_t rate_hz);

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
