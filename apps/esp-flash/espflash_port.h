/* SPDX-License-Identifier: Apache-2.0 */
/* The esp-serial-flasher port on the SunstoneOS USB serial class: buffered writes, leased reads, DTR and RTS, the
 * USB-Serial-JTAG reset sequences, timers on the system counter, and a device that leaves the bus and comes back. */
#ifndef ESPFLASH_PORT_H
#define ESPFLASH_PORT_H
#include <stddef.h>
#include <stdint.h>
#include "esp_loader_io.h"
#include "sunstone_app.h"

/* The USB serial calls this port needs beyond those in sunstone_app.h: the CDC SET_CONTROL_LINE_STATE request (bit 0 DTR,
 * bit 1 RTS, completed through ss_usb_serial_config_result) and the identity of the attached device. They belong to the
 * OS USB serial class; usb_serial_lines.h declares them until the class publishes them. */
#include "usb_serial_lines.h"

/* One write submission at most: the class copies a caller buffer into one transfer page of this size
 * (docs/usb-serial.md, "Echo preserves the receive buffer"). */
#define ESPFLASH_PORT_TX_BYTES 4096u

struct espflash_port {
    esp_loader_port_t base;
    uint64_t timer_end_us;
    uint32_t floor_ms;          /* the derived timeout of the operation in progress (espflash.c); a floor for every timer */
    uint64_t write_sequence, control_sequence, inflight;
    unsigned current;
    size_t fill;
    uint8_t tx[2][ESPFLASH_PORT_TX_BYTES];
    struct ss_usb_serial_buffer rx;
    size_t rx_pos;
    int rx_held;
    uint32_t drops;             /* times the device left the bus */
    uint32_t cancels;           /* requests the port cancelled at their deadline */
    uint32_t control_failures;  /* DTR/RTS requests the class refused or reported failed (result -1) */
    uint32_t receive_failures;  /* receive calls that failed (ss_usb_serial_acquire -1) */
    int gone;                   /* it left and did not come back within ESPFLASH_REENUMERATE_MS */
    struct ss_usb_serial_identity device;
};

void espflash_port_init(struct espflash_port *port);
/* Longest single sleep, after which the port calls ss_progress(): half the application's progress window (ss_progress_window). 0: no limit. */
void espflash_port_progress(uint64_t window_us);
uint64_t espflash_now_us(void);
/* Wait until a device is attached and return its identity; 0 when none arrives within wait_ms. */
int espflash_port_attached(struct espflash_port *port, uint32_t wait_ms);
/* Wait for the device to leave the bus and return (a reset), within wait_ms; 1 when a device is attached afterwards. */
int espflash_port_reattached(struct espflash_port *port, uint32_t wait_ms);
/* Submit buffered bytes and wait until the class has taken them. */
esp_loader_error_t espflash_port_flush(struct espflash_port *port);
/* Release a receive lease still held, before the application finishes. */
void espflash_port_close(struct espflash_port *port);
/* Drop received bytes not yet read. */
void espflash_port_discard(struct espflash_port *port);
/* Read up to `bytes` that arrive before deadline_us; returns the count. Used for the firmware console after a reset. */
size_t espflash_port_read_until(struct espflash_port *port, uint8_t *data, size_t bytes, uint64_t deadline_us);
esp_loader_error_t espflash_port_write(struct espflash_port *port, const uint8_t *data, size_t bytes);

/* A USB device re-enumerates within this bound after it reappears: the 100 ms connect debounce and up to 50 ms of port
 * reset (USB 2.0 7.1.7.3 and 7.1.7.5) and at most 5 s for each standard request of the enumeration (9.2.6.4). The few
 * requests of a CDC device fit within one such window in practice; the bound is the spec's, not a measurement. */
#define ESPFLASH_REENUMERATE_MS 5150u
#endif
