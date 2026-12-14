/* SPDX-License-Identifier: Apache-2.0 */
/* esp-serial-flasher port on the SunstoneOS USB serial class.
 *
 * Writes: the loader hands the port SLIP fragments of a few bytes to a whole block. They are copied into one of two
 * transfer-sized buffers; a full buffer is submitted while the other fills, and a read submits whatever is buffered, so a
 * command goes out in as few USB transfers as its size allows. Reads: each received transfer is leased from the class,
 * consumed in place and released. Every wait sleeps on the class (ss_usb_wait) or the counter (ss_wait_until); nothing
 * polls.
 *
 * The host sets no deadline on a transfer: a device may NAK for as long as it is busy (the stub erasing flash), so each
 * operation's deadline is the loader's timer, which espflash.c derives from the operation (start_timer, floor_ms). When
 * it passes, the port cancels its own pending write or control request (ss_usb_serial_write_cancel,
 * ss_usb_serial_config_cancel) and collects the result. A cancelled or failed request on an unchanged attachment is a
 * lost packet: the operation fails with ESP_LOADER_ERROR_TIMEOUT, and the loader resends the command, a data block with
 * its own sequence number. Only a device that has left the bus (the identity reads no device, or a new attachment number)
 * is re-synchronized: the port waits for an attachment, counts the drop, and espflash.c rewrites the region. A device
 * that does not come back within ESPFLASH_REENUMERATE_MS marks the port gone: every operation then fails at once, until
 * espflash_port_attached finds a device again.
 *
 * The reset sequences are esp-serial-flasher's for USB-Serial-JTAG (port/esp32_usb_cdc_acm_port.c,
 * usb_serial_jtag_enter_bootloader and usb_serial_jtag_reset_target), with its default hold times. */
#include "espflash_port.h"
#include "espflash.h"
#include <string.h>

#define RESET_HOLD_MS 100u      /* SERIAL_FLASHER_RESET_HOLD_TIME_MS default */
#define BOOT_HOLD_MS 50u        /* SERIAL_FLASHER_BOOT_HOLD_TIME_MS default */
/* A control request completes within the 5 s the USB 2.0 specification allows a standard request (9.2.6.4). */
#define CONTROL_MS 5000u
/* After a cancel the host stops the transfer with an xHCI Stop Endpoint command, which Linux bounds by the same 5 s
 * (XHCI_CMD_DEFAULT_TIMEOUT); a result that does not come within that is treated as a failed request. */
#define CANCEL_MS 5000u

static struct espflash_port *self(esp_loader_port_t *p) { return (struct espflash_port *)(void *)p; }

uint64_t espflash_now_us(void) { return ss_counter_ticks() / 24u; }

/* The application's supervision window bounds every sleep: a wait longer than progress_us is cut into pieces, each
 * followed by ss_progress(), so a long erase does not look like a hung application. */
static uint64_t progress_us;
void espflash_port_progress(uint64_t window_us) { progress_us = window_us; }

static uint64_t piece(uint64_t left)
{
    if(progress_us && left > progress_us) left = progress_us;
    return left > UINT32_MAX ? UINT32_MAX : left;
}

static void sleep_until(uint64_t until_us)
{
    for(uint64_t now = espflash_now_us(); now < until_us; now = espflash_now_us()) {
        ss_wait_until(now + piece(until_us - now));
        ss_progress();
    }
}

/* Sleep until a class completion or the deadline; returns 0 once the deadline has passed. */
static int class_wait(uint64_t deadline_us)
{
    uint64_t now = espflash_now_us();
    if(now >= deadline_us) return 0;
    ss_usb_wait((uint32_t)piece(deadline_us - now));
    ss_progress();
    return 1;
}

static void release_rx(struct espflash_port *port)
{
    if(port->rx_held) (void)ss_usb_serial_release(port->rx.token);
    port->rx_held = 0;
    port->rx_pos = 0;
}

/* The class keeps a submitted buffer until it reports the write's result, also across a disconnect and a cancel, so the
 * buffer is reused only after the result. At the deadline the write is cancelled. Returns 1 written, 0 cancelled (the
 * device took only part of it, or none), -1 failed. */
static int finish_inflight(struct espflash_port *port, uint64_t deadline_us)
{
    int cancelled = 0;
    while(port->inflight) {
        size_t actual = 0;
        int r = ss_usb_serial_write_result(port->inflight, &actual);
        if(r == 1) { port->inflight = 0; return 1; }
        if(r == 2) { port->inflight = 0; port->cancels++; return 0; }
        if(r < 0) { port->inflight = 0; return -1; }
        if(class_wait(deadline_us)) continue;
        if(cancelled) { port->inflight = 0; return -1; }   /* no result within CANCEL_MS of the cancel */
        cancelled = 1;
        if(ss_usb_serial_write_cancel(port->inflight) == 1)
            deadline_us = espflash_now_us() + (uint64_t)CANCEL_MS * 1000u;
    }
    return 1;
}

/* Whether the device has left since the port last saw it: no device, or another attachment. */
static int device_left(struct espflash_port *port)
{
    struct ss_usb_serial_identity id;
    return ss_usb_serial_identity(&id) != 1 || id.attachment != port->device.attachment;
}

/* The device left the bus: drop what was buffered and received, and wait for an attachment other than the one that
 * left. */
static void recover(struct espflash_port *port)
{
    port->drops++;
    uint64_t deadline = espflash_now_us() + (uint64_t)ESPFLASH_REENUMERATE_MS * 1000u;
    (void)finish_inflight(port, deadline);
    port->inflight = 0;
    port->fill = 0;
    release_rx(port);
    uint64_t old = port->device.attachment;
    for(;;) {
        struct ss_usb_serial_identity id;
        int r = ss_usb_serial_identity(&id);
        if(r == 1 && id.attachment != old) { port->device = id; return; }
        if(r == -1 || !class_wait(deadline)) { port->gone = 1; return; }
    }
}

/* A class call failed: re-synchronize only when the device left; either way the operation's answer is lost. */
static esp_loader_error_t lost(struct espflash_port *port)
{
    if(device_left(port)) recover(port);
    return ESP_LOADER_ERROR_TIMEOUT;
}

static esp_loader_error_t submit(struct espflash_port *port)
{
    if(port->gone) { port->fill = 0; return ESP_LOADER_ERROR_FAIL; }
    if(!port->fill) return ESP_LOADER_SUCCESS;
    int r = finish_inflight(port, port->timer_end_us);
    if(r == 0) { port->fill = 0; return ESP_LOADER_ERROR_TIMEOUT; }   /* the frame in flight was cut: drop the rest */
    if(r < 0) { port->fill = 0; return lost(port); }
    uint64_t sequence = ++port->write_sequence;
    for(;;) {
        r = ss_usb_serial_write(sequence, port->tx[port->current], port->fill);
        if(r == 1) break;
        if(r < 0) { port->fill = 0; return lost(port); }
        if(!class_wait(port->timer_end_us)) { port->fill = 0; return ESP_LOADER_ERROR_TIMEOUT; }
    }
    port->inflight = sequence;
    port->current ^= 1u;
    port->fill = 0;
    return ESP_LOADER_SUCCESS;
}

esp_loader_error_t espflash_port_flush(struct espflash_port *port)
{
    RETURN_ON_ERROR(submit(port));
    int r = finish_inflight(port, port->timer_end_us);
    if(r < 0) return lost(port);
    return r ? ESP_LOADER_SUCCESS : ESP_LOADER_ERROR_TIMEOUT;
}

esp_loader_error_t espflash_port_write(struct espflash_port *port, const uint8_t *data, size_t bytes)
{
    while(bytes) {
        size_t n = ESPFLASH_PORT_TX_BYTES - port->fill;
        if(n > bytes) n = bytes;
        memcpy(port->tx[port->current] + port->fill, data, n);
        port->fill += n; data += n; bytes -= n;
        if(port->fill == ESPFLASH_PORT_TX_BYTES) RETURN_ON_ERROR(submit(port));
    }
    return ESP_LOADER_SUCCESS;
}

static esp_loader_error_t port_write(esp_loader_port_t *p, const uint8_t *data, uint16_t size, uint32_t timeout)
{
    (void)timeout;   /* the loader passes remaining_time(): the port's own timer */
    return espflash_port_write(self(p), data, size);
}

/* 1 a byte, 0 the deadline passed, -1 the class refused (the device left: recovered). */
static int read_byte(struct espflash_port *port, uint8_t *byte, uint64_t deadline_us)
{
    if(port->gone) return -1;
    while(!port->rx_held) {
        int r = ss_usb_serial_acquire(&port->rx);
        if(r == 1) {
            if(!port->rx.bytes) { (void)ss_usb_serial_release(port->rx.token); continue; }
            port->rx_held = 1; port->rx_pos = 0;
        } else if(r < 0) {
            port->receive_failures++;
            (void)lost(port); return -1;
        } else if(!class_wait(deadline_us)) {
            return 0;
        }
    }
    *byte = port->rx.data[port->rx_pos++];
    if(port->rx_pos == port->rx.bytes) release_rx(port);
    return 1;
}

static esp_loader_error_t port_read(esp_loader_port_t *p, uint8_t *data, uint16_t size, uint32_t timeout)
{
    (void)timeout;
    struct espflash_port *port = self(p);
    RETURN_ON_ERROR(submit(port));
    for(uint16_t i = 0; i < size; i++)
        if(read_byte(port, &data[i], port->timer_end_us) != 1) return ESP_LOADER_ERROR_TIMEOUT;
    return ESP_LOADER_SUCCESS;
}

size_t espflash_port_read_until(struct espflash_port *port, uint8_t *data, size_t bytes, uint64_t deadline_us)
{
    size_t n = 0;
    while(n < bytes && read_byte(port, &data[n], deadline_us) == 1) n++;
    return n;
}

void espflash_port_close(struct espflash_port *port) { release_rx(port); }

void espflash_port_discard(struct espflash_port *port)
{
    release_rx(port);
    for(;;) {
        int r = ss_usb_serial_acquire(&port->rx);
        if(r != 1) return;
        (void)ss_usb_serial_release(port->rx.token);
    }
}

/* Set DTR and RTS; 0 when the request did not complete within CONTROL_MS (cancelled) or failed. */
static int lines(struct espflash_port *port, unsigned value)
{
    if(port->gone) return 0;
    uint64_t sequence = ++port->control_sequence;
    uint64_t deadline = espflash_now_us() + (uint64_t)CONTROL_MS * 1000u;
    for(;;) {
        int r = ss_usb_serial_control(sequence, value);
        if(r == 1) break;
        if(r < 0) { port->control_failures++; return 0; }
        if(!class_wait(deadline)) return 0;
    }
    int cancelled = 0;
    for(;;) {
        int r = ss_usb_serial_config_result(sequence);
        if(r == 2) { port->cancels++; return 0; }
        if(r == 1) return 1;
        if(r) { port->control_failures++; return 0; }
        if(class_wait(deadline)) continue;
        if(cancelled || ss_usb_serial_config_cancel(sequence) != 1) return 0;
        cancelled = 1;
        deadline = espflash_now_us() + (uint64_t)CANCEL_MS * 1000u;
    }
}

static void delay_ms(esp_loader_port_t *p, uint32_t ms)
{
    (void)p;
    sleep_until(espflash_now_us() + (uint64_t)ms * 1000u);
}

/* RTS resets the chip while DTR is low; DTR high while RTS rises selects ROM download mode. */
static void reset_target(esp_loader_port_t *p)
{
    struct espflash_port *port = self(p);
    espflash_port_discard(port);
    (void)lines(port, SS_USB_SERIAL_RTS);
    delay_ms(p, RESET_HOLD_MS);
    (void)lines(port, 0);
}

static void enter_bootloader(esp_loader_port_t *p)
{
    struct espflash_port *port = self(p);
    (void)espflash_port_flush(port);
    (void)lines(port, SS_USB_SERIAL_DTR);
    delay_ms(p, BOOT_HOLD_MS);
    (void)lines(port, SS_USB_SERIAL_DTR | SS_USB_SERIAL_RTS);
    reset_target(p);
}

static void start_timer(esp_loader_port_t *p, uint32_t ms)
{
    struct espflash_port *port = self(p);
    if(ms < port->floor_ms) ms = port->floor_ms;
    port->timer_end_us = espflash_now_us() + (uint64_t)ms * 1000u;
}

static uint32_t remaining_time(esp_loader_port_t *p)
{
    struct espflash_port *port = self(p);
    uint64_t now = espflash_now_us();
    if(now >= port->timer_end_us) return 0;
    uint64_t ms = (port->timer_end_us - now + 999u) / 1000u;
    return ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

static const esp_loader_port_ops_t ops = {
    .enter_bootloader = enter_bootloader,
    .reset_target = reset_target,
    .start_timer = start_timer,
    .remaining_time = remaining_time,
    .delay_ms = delay_ms,
    .write = port_write,
    .read = port_read,
};

void espflash_port_init(struct espflash_port *port)
{
    memset(port, 0, sizeof(*port));
    port->base.ops = &ops;
}

int espflash_port_attached(struct espflash_port *port, uint32_t wait_ms)
{
    uint64_t deadline = espflash_now_us() + (uint64_t)wait_ms * 1000u;
    for(;;) {
        int r = ss_usb_serial_identity(&port->device);
        if(r == 1) { port->gone = 0; return 1; }
        if(r == -1 || !class_wait(deadline)) return 0;
    }
}

int espflash_port_reattached(struct espflash_port *port, uint32_t wait_ms)
{
    uint64_t deadline = espflash_now_us() + (uint64_t)wait_ms * 1000u;
    uint64_t old = port->device.attachment;
    release_rx(port);
    for(;;) {
        struct ss_usb_serial_identity id;
        int r = ss_usb_serial_identity(&id);
        if(r == 1 && id.attachment != old) { port->device = id; port->gone = 0; return 1; }
        if(r == -1 || !class_wait(deadline)) return 0;
    }
}
