#ifndef SUNSTONE_SERIAL_H
#define SUNSTONE_SERIAL_H
/* Serial class (docs/designs/serial-class.md). An application opens a UART by its number with its format; it declares
 * nothing beforehand. The ports are UART2 to UART6, S_UART0 and S_UART1 (enum a733_uart_bus port numbers 2 to 8 in
 * include/a733_uart_bus.h: the console UART0 and the Bluetooth UART1 are never offered). Normal mode uses the header pins:
 * the OS offers it where the board description routes the port to the header, takes the pin lease at open and returns it
 * at close; while another class holds one of those pins the open is refused. Loopback mode uses the controller's internal loop
 * (MCR LOOP): no pin lease and no pin mux, the TX pad stays idle; it is also the diagnostic mode, the only one that accepts
 * ss_serial_control. The receive ring and the trace come from the memory ledger at open, mapped read-write for the application to read (the handler can run while an application task is current, and a read-only EL0
 * mapping is read-only to EL1 too), and go back at close.
 *
 * Open, close, control and the start of a write are calls to the OS device owner: each returns when it is done, 1 done or
 * -1 refused or failed (a write returns 0 while the previous write's result is uncollected: repeat it after ss_serial_wait).
 * The RS-485 helper waits for the final stop bit. Other data calls return at once. The controller interrupt moves every byte: it reads the receive FIFO into the ring, writes the pending
 * transmit span into the TX FIFO, and wakes tasks in ss_serial_wait. The OS owner does the register work that is not a
 * byte transfer (open, close, control, starting a write), ends a write at its time, and sleeps on its notification and on the precise timer.
 * The receive FIFO trigger follows the baud rate (half full above 9600 baud, one character at or below), as the vendor
 * driver sets it; a shorter burst ends with the receive-timeout interrupt. A port whose state is uncertain is retained:
 * every later call returns -1. */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define SS_SERIAL_NORMAL 0u
#define SS_SERIAL_LOOPBACK 1u
struct ss_serial_format {
    uint32_t baud;
    uint32_t mode;            /* SS_SERIAL_NORMAL or SS_SERIAL_LOOPBACK */
    uint32_t data_bits;       /* 5 to 8 */
    uint32_t parity;          /* 0 none, 1 odd, 2 even */
    uint32_t stop_half_bits;  /* 2 one stop bit, 3 one and a half (five data bits), 4 two (six to eight data bits) */
    uint32_t rx_bytes;        /* the receive ring's capacity, a power of two from 1 to 16777216 bytes */
    uint32_t trace;           /* the interrupt events kept (ss_serial_event), 0 for none */
};
/* The ring and the trace, then the controller, brought out of reset with the interrupt unmasked. -1 if the port is not
 * offered, normal mode is asked where the header pins are not offered, the ring size is not a power of two up to 2^24, the
 * baud rate cannot be made within 5000 ppm from the 24 MHz reference, the memory ledger cannot serve the ring and the trace,
 * or the controller or its pins are not in the state the OS expects.
 * On an open port, only an identical format returns 1. One close releases the port. */
int ss_serial_open(unsigned port, const struct ss_serial_format *format);

enum ss_serial_tx_status { SS_SERIAL_TX_OK = 1, SS_SERIAL_TX_TIMEOUT = 2, SS_SERIAL_TX_FAULT = 3 };
struct ss_serial_tx_result {
    int32_t status;           /* enum ss_serial_tx_status */
    uint32_t accepted;        /* bytes the interrupt wrote into the TX FIFO */
    uint64_t armed_ticks;     /* system counter (24 MHz) when the owner armed the TX-empty interrupt */
    uint64_t first_ticks;     /* ... in the first interrupt that served the write */
    uint64_t accepted_ticks;  /* ... in the interrupt that wrote the last byte */
    uint64_t empty_ticks;     /* ... in the TX-empty interrupt that followed it (the last byte has left the FIFO); 0 if none */
};
/* Send length bytes. 1 started, 0 the port still has a write or an uncollected result, -1 refused (the port is not open). The
 * write completes when the TX FIFO has emptied after the last byte (the TX-empty interrupt), or fails at timeout_us after
 * the start. The caller keeps the buffer unchanged and valid until ss_serial_write_result returns 1
 * or a successful close cancels the write. */
int ss_serial_write(unsigned port, const void *data, uint32_t length, uint32_t timeout_us);
/* 1 finished (result is filled and the port is free for the next write), 0 still running, -1 no write in flight. */
int ss_serial_write_result(unsigned port, struct ss_serial_tx_result *result);
/* Send one half-duplex frame with an active-high RS-485 driver enable. The caller must exclusively
 * own a normal port and a GPIO output opened low with ss_gpio_claim. Keep the data valid until return.
 * While reserved, the port refuses close and result collection (-1). Other writes report busy (0)
 * unless the port has failed. The GPIO owner schedules a return to low at timeout_us from entry.
 * On success (1) the UART FIFO and shift register both emptied and the GPIO returned low before
 * that deadline. On failure (-1) the peer
 * may have received a partial or complete frame. Check the pin before reuse. A missed deadline can
 * truncate transmission. Scheduling and cleanup can delay return. No transceiver setup delay is added. */
int ss_serial_rs485_write(unsigned port, unsigned enable, const void *data, uint32_t length, uint32_t timeout_us);
/* Move up to capacity bytes from the receive ring. Returns the count (0 when empty), -1 if the port is not open. */
int ss_serial_read(unsigned port, void *buffer, uint32_t capacity);

/* One interrupt, as the handler saw it on entry (levels) and what it moved. */
struct ss_serial_event {
    uint64_t ticks;           /* system counter in the handler */
    uint16_t rx_level, tx_level;   /* RFL and TFL before the handler served the cause */
    uint16_t rx_moved, tx_moved;
    uint8_t cause;            /* IIR cause: 2 TX empty, 4 receive data at the trigger, 6 line status, 12 character timeout */
    uint8_t errors;           /* LSR error bits the handler saw */
    uint8_t reserved[2];
};
/* Interrupt event number index (from 0) since open or the last SS_SERIAL_TRACE_CLEAR, kept up to the trace size of the open. 1 filled, 0 no such event yet, -1 not open. */
int ss_serial_event(unsigned port, uint32_t index, struct ss_serial_event *event);
/* Serial events on any port wake all tasks in ss_serial_wait. A reader and a separate writer can wait together.
 * The receive ring and write result each have one consumer at a time. Read ss_serial_events(), check the
 * relevant state, then call ss_serial_wait with that count and a timeout in microseconds if needed. Recheck
 * after each wake or timeout. Events can coalesce, and a receive interrupt can advance the count both before
 * and after the FIFO drain. */
uint32_t ss_serial_events(void);
void ss_serial_wait(uint32_t seen, uint32_t wait_us);

struct ss_serial_info {
    uint32_t port, mode, baud_request, baud_actual, divisor, fifo_bytes, gic_intid, plan_fcr, plan_lcr, plan_mcr;
    uint32_t interrupts;      /* handler entries that served a cause */
    uint32_t spurious;        /* entries with no cause pending (IIR 1) */
    uint32_t strays;          /* entries while the port was not live */
    uint32_t cause[16];       /* served IIR causes */
    uint32_t line_errors;     /* LSR error bits seen since open: bit 1 overrun, 2 parity, 3 framing, 4 break, 7 error in FIFO */
    uint32_t rx_dropped;      /* bytes that found the ring full */
    uint32_t events, events_dropped;   /* trace entries kept, and handler entries beyond the trace size */
    uint32_t fault, fault_detail;      /* the first failure of the port, 0 for none */
};
/* Counters and the plan: valid for an offered port at any time, and the way to read why an open failed. 1 filled, -1 not offered. */
int ss_serial_info(unsigned port, struct ss_serial_info *info);

/* Controller diagnostics, loopback mode only: they run in the owner and return when done. */
enum ss_serial_control_op {
    SS_SERIAL_RX_IRQ = 1,     /* arg 1 arms the receive-side interrupts, 0 disarms them (the FIFO then fills and overruns) */
    SS_SERIAL_HOLD_TX = 2,    /* arg 1 holds the transmitter (writes collect in the TX FIFO), 0 releases it */
    SS_SERIAL_FLUSH = 3,      /* empty both FIFOs and the receive ring */
    SS_SERIAL_SAMPLE = 4,     /* read the levels and line registers into *state */
    SS_SERIAL_TRACE_CLEAR = 5 /* forget the kept events: event indexes restart at 0 */
};
struct ss_serial_state {
    uint32_t tx_level, rx_level;   /* TFL, RFL */
    uint32_t lsr, usr, lcr, mcr, ier, halt;
    uint32_t line_errors;          /* LSR error bits retained since open */
    uint32_t reserved;
};
/* state may be NULL except for SS_SERIAL_SAMPLE. */
int ss_serial_control(unsigned port, unsigned op, uint32_t arg, struct ss_serial_state *state);

/* Release the controller: interrupt masked, FIFOs emptied, the line idle, gate and reset closed, pins and clock lease
 * returned. 1 closed, -1 failed (the port is retained). The OS closes every open port before it returns to
 * the host; closing first is how an application proves the release itself. The receive ring goes back with the port, so
 * close it when no other task of the application is in ss_serial_read or ss_serial_event on it. */
int ss_serial_close(unsigned port);

#ifdef __cplusplus
}
#endif
#endif
