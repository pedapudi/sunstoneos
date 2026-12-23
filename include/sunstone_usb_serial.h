/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_USB_SERIAL_H
#define SUNSTONE_USB_SERIAL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "a733_xhci.h"
/* Each serial port is a function of one attached device, so the ports follow
 * the host's device records (A733_XHCI_DEVICES). A receive buffer is one
 * retained controller page, A733_XHCI_TRANSFER_BYTES. The receive slots
 * follow the client's declared backlog.
 * One additional page can belong to the controller's active transfer. */
#ifndef SS_USB_SERIAL_PORTS
#define SS_USB_SERIAL_PORTS A733_XHCI_DEVICES
#endif
#ifndef SS_USB_SERIAL_BUFFER
#define SS_USB_SERIAL_BUFFER A733_XHCI_TRANSFER_BYTES
#endif
_Static_assert(SS_USB_SERIAL_PORTS>=1&&SS_USB_SERIAL_PORTS<=A733_XHCI_DEVICES&&
    SS_USB_SERIAL_BUFFER>=1024&&SS_USB_SERIAL_BUFFER<=A733_XHCI_TRANSFER_BYTES,"serial geometry");
/* All calls execute in the USB owner task. A service marshals application calls.
 * A lease remains valid through disconnect until its explicit release. */
struct ss_usb_serial_view { const uint8_t *data; size_t size; uint64_t token; };
struct ss_usb_serial_stats {
 uint64_t received, released, backpressure, dropped, errors, stale;
};
/* The backend supplies SS_USB_SERIAL_BUFFER-byte DMA mappings retained until
 * every lease and controller transfer releases them. It validates NC/device
 * translation. The binding variant takes a caller-owned array of such pages. */
struct ss_usb_serial_buffer_ops {
 int (*acquire)(void *, unsigned, uint8_t **, size_t *, uint64_t *);
 void (*release)(void *, unsigned, uint64_t);
};
bool ss_usb_serial_backend(unsigned port,const struct ss_usb_serial_buffer_ops *,void *context);
bool ss_usb_serial_bind(unsigned port,uint8_t *const *buffers,unsigned count);
bool ss_usb_serial_set_retained(unsigned retained);
bool ss_usb_serial_attach(unsigned port, uint64_t generation, uint16_t packet, bool ftdi);
void ss_usb_serial_detach(unsigned port);
/* Call only after the controller proves all old endpoint DMA has stopped. */
void ss_usb_serial_quiesced(unsigned port);
/* An attached port has room for a receive but the shared DMA pool refused it.
 * Retry on owner wakes so pages returned by other classes can refill it. */
bool ss_usb_serial_waiting_page(unsigned port);
uint8_t *ss_usb_serial_rx_buffer(unsigned port, uint64_t *cookie, size_t *capacity);
bool ss_usb_serial_rx_complete(unsigned port, uint64_t cookie, size_t bytes, bool success);
bool ss_usb_serial_peek(unsigned port, struct ss_usb_serial_view *view);
bool ss_usb_serial_rx_release(unsigned port, uint64_t token);
bool ss_usb_serial_stats(unsigned port, struct ss_usb_serial_stats *stats);
/* Patched TinyUSB class calls these; service may install notification hooks. */
void ss_usb_serial_ready(unsigned port);
void ss_usb_serial_changed(unsigned port, bool attached);
struct sunstone_usb_transport;
struct ss_usb_serial_line;
int os_usb_serial_native_start(struct sunstone_usb_transport *);
int os_usb_serial_native_depth(unsigned retained);
void os_usb_serial_native_release(uint64_t token);
int os_usb_serial_native_write(unsigned port,uint64_t sequence,const void *data,size_t bytes);
/* Control admission returns 0 while TinyUSB is busy, 1 sent, -1 refused. */
int os_usb_serial_native_configure(unsigned port,const struct ss_usb_serial_line *);
int os_usb_serial_native_configured(unsigned port);
/* SET_CONTROL_LINE_STATE on the attached port. os_usb_serial_native_configured reports it. */
int os_usb_serial_native_control(unsigned port,unsigned lines);
/* Cancel the pending write (0) or configure/control request (1) for the application's timeout; its completion then
 * reports 2 (cancelled) or its own result if it finished first. */
void os_usb_serial_native_cancel(unsigned port,unsigned config);
/* Host task, each pass: identify newly attached ports, then connect them (ss_usb_serial_identity). */
void os_usb_serial_native_poll(void);
/* Port 0's state for a failure report: attached (bit 0) and the identity step (2:1). */
unsigned os_usb_serial_native_state(void);
/* Owner snapshot of USB addresses whose slots may still perform DMA. */
void os_usb_serial_native_quiesce(const bool live[128]);
/* Original owner after controller DMA stops; suppresses receive refill. */
void os_usb_serial_native_stopped(void);
/* Drain old controller events before clearing retired slots; outstanding
 * application leases continue to block attachment index reuse. */
#endif
