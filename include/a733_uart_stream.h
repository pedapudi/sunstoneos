#ifndef SUNSTONE_A733_UART_STREAM_H
#define SUNSTONE_A733_UART_STREAM_H
/* Interrupt-driven byte stream over one A733 UART (drivers/uart/a733_uart.c), the engine of the serial class
 * (include/sunstone_serial.h, apps/os/serial.c). It owns what the controller interrupt does: read the receive FIFO into a
 * ring, write the pending transmit span into the TX FIFO, ask for the TX-empty interrupt that ends a write, stamp each
 * interrupt with the system counter and keep it in a trace. It does no ownership, clock, pin or interrupt-controller
 * operation: the service that owns the port does those, calls a733_uart_stream_irq from the interrupt with the port live,
 * and wraps every other call in the exclusion that keeps the interrupt out (a kernel critical section on the core the
 * interrupt is routed to). Nothing polls. */
#include "a733_uart.h"
#include "sunstone_serial.h"
#include <stdatomic.h>

enum a733_uart_stream_tx { A733_STREAM_TX_FREE, A733_STREAM_TX_SUBMITTED, A733_STREAM_TX_SENDING, A733_STREAM_TX_TAIL,
                           A733_STREAM_TX_DONE };
struct a733_uart_stream {
    struct a733_uart *uart;
    uint8_t *rx;
    uint32_t rx_bytes;
    atomic_uint rx_head, rx_tail;       /* wrapping byte counts: the interrupt produces, the application consumes */
    struct a733_uart_byte *scratch;     /* the driver's received bytes for one interrupt: one entry for each byte of the FIFO */
    struct ss_serial_event *trace;
    uint32_t trace_events;
    atomic_uint events, events_dropped; /* trace entries kept; interrupts beyond the declared size */
    const uint8_t *tx_data;
    uint32_t tx_length, tx_done;
    atomic_uint tx_state;
    struct ss_serial_tx_result tx_result;
    uint32_t interrupts, spurious, rx_dropped, cause[16];
    /* Set by the owner after init. early runs from the interrupt as soon as a receive-data or character-timeout cause is
     * known, before the FIFO drain: the owner wakes its reader there. The trace entry exists from then on with its ticks and
     * cause; the levels and byte counts are filled when the drain ends, and the owner is woken again. */
    void (*early)(void *context);
    void *early_context;
    uint64_t entry_ticks;
    uint32_t early_index;               /* trace index of the entry the early call made, or EARLY_NONE */
};
#define A733_UART_STREAM_EARLY_NONE UINT32_MAX
/* The handler bound in microseconds: a whole 256-byte FIFO drained or filled stays far inside it. */
#define A733_UART_STREAM_ISR_US 5000u
/* Power-of-two rings preserve the physical index when the byte counts wrap. */
static inline int a733_uart_stream_rx_valid(uint32_t bytes)
{return bytes && bytes <= (UINT32_C(1) << 24) && !(bytes & (bytes - 1));}
/* 1 initialized, 0 invalid ring capacity (the stream is unchanged). */
int a733_uart_stream_init(struct a733_uart_stream *, struct a733_uart *, uint8_t *rx, uint32_t rx_bytes,
                           struct a733_uart_byte *scratch, struct ss_serial_event *trace, uint32_t trace_events);
/* The controller interrupt, with the system counter in ticks (24 MHz) at entry; the driver's clock must be ticks / 24.
 * 1 an interrupt cause was served (the application is to be woken), 0 none was pending, -1 the driver faulted or refused
 * (the port is to be retained). */
int a733_uart_stream_irq(struct a733_uart_stream *, uint64_t ticks);
/* Start a write of length bytes: arms the TX-empty interrupt, which writes the bytes and then reports the FIFO empty.
 * Only with no write in flight. Returns the driver's state (READY on success). */
int a733_uart_stream_write(struct a733_uart_stream *, const void *data, uint32_t length, uint64_t ticks);
/* End a write in flight at timeout or close: completes it with status (the caller disarms the interrupt). 1 ended, 0 none. */
int a733_uart_stream_write_end(struct a733_uart_stream *, int32_t status);
/* Application side: move up to capacity bytes out of the ring. */
uint32_t a733_uart_stream_read(struct a733_uart_stream *, void *buffer, uint32_t capacity);
/* Empty the ring (the receive FIFO is the driver's, flushed by a733_uart_flush). */
void a733_uart_stream_discard(struct a733_uart_stream *);
void a733_uart_stream_trace_clear(struct a733_uart_stream *);
#endif
