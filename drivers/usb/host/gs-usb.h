/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_GS_USB_H
#define SUNSTONE_GS_USB_H

#include "sunstone_can.h"
#include "sunstone_usb_transport.h"

/* All calls, including the application queue callbacks, run in the USB owner. */
uint16_t gs_usb_open(struct sunstone_usb_transport *, uint8_t address, uint16_t vid,
                     uint16_t pid, const uint8_t *interface, uint16_t bytes);
uint8_t gs_usb_address(void);
void gs_usb_mount(uint8_t address);
void gs_usb_disconnect(uint8_t address);
void gs_usb_poll(void);

void os_can_attached(int attached);
int os_can_request(struct ss_can_config *out); /* 1 open, 0 closed, -1 closing */
void os_can_state(int state); /* 1 running, 0 stopped, -1 failed, -2 reset failed */
int os_can_take_tx(struct ss_can_frame *out);
void os_can_sent(int ok);
void os_can_received(const struct ss_can_frame *frame);
#endif
