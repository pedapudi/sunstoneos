/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_GS_USB_H
#define SUNSTONE_GS_USB_H

#include "sunstone_can.h"
#include "sunstone_usb_transport.h"

/* USB owner operations. */
uint16_t gs_usb_open(struct sunstone_usb_transport *, uint8_t address, uint16_t vid,
                     uint16_t pid, const uint8_t *interface, uint16_t bytes);
void gs_usb_deinit(void);
void gs_usb_mount(uint8_t address);
void gs_usb_disconnect(uint8_t address);
void gs_usb_poll(struct sunstone_usb_transport *);

/* Embedded in the stream allocation. The USB owner holds the channel
 * until it reports stopped. Only adapter storage backs USB transfers. */
struct gs_channel {
    struct gs_channel *next;
    struct ss_usb_can_config config;
    unsigned phase, echo_base;
    bool failed, started;
    uint8_t clock[4], nominal[20], data[20];
};
void os_can_attached(uint8_t address, int interface_number); /* -1 on detach */
struct gs_channel *os_can_pending(uint8_t address);
bool os_can_closing(struct gs_channel *);
void os_can_channels(uint8_t address, unsigned channels);
/* 1 running, 0 stopped, -1 failed, -2 reset failed. Stopping returns the
 * next echo number so delayed echoes cannot match after reopen. */
unsigned os_can_state(struct gs_channel *, int state);
const struct ss_can_frame *os_can_take_tx(struct gs_channel *, uint32_t *echo);
bool os_can_tx_expired(struct gs_channel *);
void os_can_echo(struct gs_channel *, uint32_t echo, bool tx_busy);
void os_can_received(struct gs_channel *, const struct ss_can_frame *frame);
#endif
