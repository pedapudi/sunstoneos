/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_USB_ECM_H
#define SUNSTONE_USB_ECM_H
#include "sunstone_usb_transport.h"
#include "../../../network/net.h"

/* TinyUSB binding. Enumeration alone never enables network traffic. */
uint16_t usb_ecm_open(uint8_t address, const uint8_t *interface, uint16_t bytes);
void usb_ecm_mount(uint8_t address);
void usb_ecm_disconnect(uint8_t address);
bool usb_ecm_deinit(void);

/* All calls including net_dev_ops run on the USB owner. Use the address
 * from a733_usb2_device_report to obtain a single-use attachment ID. Zero
 * means unavailable. Restart after stop requires a fresh attachment.
 * After each host step, poll returns -1 on failure or detach, 0
 * during setup or carrier loss, 1 on link up. The owner brings the stack
 * down on loss, and acquires it with this device before starting DHCP.
 * Pass a returned frame to net_rx and net_rx_end, then poll again immediately
 * to rearm RX. Carrier loss during TX fails the session. On failure or owner
 * timeout call stop and keep servicing USB until it returns true. Until then
 * all submitted buffers remain reserved. Retire socket users before teardown. */
uint64_t usb_ecm_attachment(uint8_t address);
int usb_ecm_start(struct sunstone_usb_transport *usb, uint64_t attachment);
int usb_ecm_poll(struct net_dev **device, const uint8_t **frame, size_t *bytes);
bool usb_ecm_stop(void);
#endif
