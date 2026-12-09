/* SPDX-License-Identifier: Apache-2.0 */
/* USB serial calls that espflash needs and the OS USB serial class does not publish yet. Each is a generic USB serial
 * feature, not a flashing one; when sunstone_app.h declares them (SS_USB_SERIAL_LINES defined), this header adds nothing.
 *
 * ss_usb_serial_control: send CDC SET_CONTROL_LINE_STATE with wValue `lines` (bit 0 DTR, bit 1 RTS) to the attached
 *   device. Returns like ss_usb_serial_configure (1 queued, 0 repeat after ss_usb_wait, -1 refused or disconnected); the
 *   result comes from ss_usb_serial_config_result(sequence).
 * ss_usb_serial_identity: the attached device's vendor and product IDs, its serial-number string and an attachment
 *   number that changes on every attach. 1 when a device is attached, 0 while none is, -1 when not granted. */
#ifndef USB_SERIAL_LINES_H
#define USB_SERIAL_LINES_H
#include <stdint.h>
#include "sunstone_app.h"
#ifndef SS_USB_SERIAL_LINES
#define SS_USB_SERIAL_LINES 1
enum { SS_USB_SERIAL_DTR = 1u, SS_USB_SERIAL_RTS = 2u };
struct ss_usb_serial_identity {
    uint64_t attachment;
    uint16_t vid, pid;
    char serial[64];   /* UTF-8, NUL-terminated; empty when the device has none */
};
int ss_usb_serial_control(uint64_t sequence, unsigned lines);
int ss_usb_serial_identity(struct ss_usb_serial_identity *identity);
#endif
#endif
