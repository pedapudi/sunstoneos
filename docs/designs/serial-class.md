# Serial class

The serial class gives applications interrupt-driven access to UART2 through UART6 and S_UART0 through S_UART1 through `include/sunstone_serial.h`. UART0 belongs to the console and UART1 to Bluetooth. The class is implemented and host-tested. Internal loopback and header-pin operation remain physically unqualified.

## Interface

An application opens a port with `ss_serial_open`, whose format names the mode, the baud rate, the receive ring size and the number of interrupt events to keep; it declares nothing beforehand. Every image starts the owner task and routes the seven ports' interrupts. The receive ring capacity must be a power of two from 1 to 16,777,216 bytes. This preserves the ring index when its 32-bit byte counters wrap. At open the owner takes the ring and the event trace from the memory ledger, mapped for the application to read, and gives them back at close; the interrupt's FIFO scratch is part of the port's state.

- **Normal mode** takes the pin lease for the header route that the board description gives the port, and the clock lease. The board description (`drivers/board/orangepi_zero3w.c`) routes only UART2 (PB0 and PB1, header pins 11 and 13). The OS takes those pins at boot unless a device the session grants already holds them. The other ports have no route and open in loopback mode only.
- **Loopback mode** sets MCR.LOOP. It takes no pin lease and writes no pin mux, so the TX pad keeps the state it had. It is also the diagnostic mode: `ss_serial_control` can hold the transmitter, disarm the receive interrupts, flush the FIFOs and sample the level and line registers.
- Calls return 1 (done), 0 (repeat the identical call after `ss_serial_wait`) or -1 (refused or failed).

## Structure

- `drivers/uart/a733_uart_bus.c` holds the per-port data for all nine controllers: base address, interrupt, FIFO depth, DMA request, gate and reset word, parent clock. `checks/a733-uart.c` compares it with the planner.
- `drivers/uart/a733_uart_stream.c` is the engine that the controller interrupt runs: it reads the receive FIFO into a ring, writes the pending transmit span, arms the TX-empty interrupt that ends a write, and records each interrupt (counter value, cause, FIFO levels, bytes moved).
- `apps/os/serial.c` is the OS service. One owner task on core 0 takes the leases, brings the controller out of reset, configures it through `drivers/uart/a733_uart.c`, unmasks the interrupt and tears it down. It calls the driver only inside a kernel critical section. The interrupt handler wakes the application task directly. Nothing polls; the only waits on hardware bits are the microsecond settles at open and close.
- The receive trigger follows the baud rate as in the vendor driver (`sunxi-uart-ng-core.c`): one character at 9600 baud or below, half full above. The transmit trigger stays 0 because it acts only in programmable-THRE mode, which the board configuration leaves off.

## Host validation

`checks/serial-ring-wrap.py` checks receive order, full and empty states across 32-bit counter wrap, and the capacities an open accepts. `checks/serial-service.py` executes the real OS service and UART driver with modeled RTOS, lease providers and MMIO. It checks loopback and header-mode open/close, partial-open rollback, failed-close resource retention, quiesce fault reporting, the ring memory taken at open and given back at close, and the refusal of an invalid ring size before any memory or register access. These checks establish software behavior; they do not establish physical UART or pin operation.

## Interrupt handler and floating-point state

Every OS image builds its C sources with `-mgeneral-regs-only`. `checks/serial-irq-regs.py` reads the linked image, follows direct calls from each `os_serial_irq_*` handler, and fails if any reached function names a floating-point or vector register. The image keeps the default FP save on interrupt entry; the check shows the handlers would not need it. The driver callbacks and the registered scheduler hook targets are explicit roots of the scan. An indirect call outside the documented driver and scheduler callers fails the check.

## Loopback qualification procedure

`apps/serial-loopback` opens UART2 and S_UART0 in loopback at 115200 and 1,500,000 baud (divisors 13 and 1 at 24 MHz; 2080 and 160 counter ticks per 10-bit frame). `apps/serial-loopback/host.py` decodes the record and holds the prediction below. `checks/serial-loopback.py` runs the application, the stream engine and the driver against a model of the controller and shows that each prediction can fail.

| Measurement | Prediction |
| --- | --- |
| Idle readback | LCR 0x03, MCR 0x10, IER 5, LSR bits 0x60 set, TX and RX levels 0 |
| TX FIFO depth (transmitter held, 16 bytes more than the FIFO sent) | TFL equals 256 on UART2 and 64 on S_UART0 |
| Overrun (transmitter released, receive interrupts off) | RFL equals the depth, LSR.OE set, the first depth bytes read back in order |
| Receive trigger (burst of half the FIFO) | one data interrupt at a level of half to half plus 2, no timeout |
| Receive timeout (burst of half the FIFO less one) | no data interrupt; one timeout interrupt 4 frames (346.7 us at 115200, 26.7 us at 1.5 M) after the last byte, accepted from 3 to 5 frames plus 2 us |
| TX-empty interrupt armed on an empty FIFO | within 20 us of arming |
| TX-empty interrupt after 8 and after 40 bytes | the two spans differ by 32 frames: 66560 ticks at 115200, 5120 at 1.5 M, within 300 and 240 ticks |
| Other causes | no spurious or stray interrupt, no busy or modem cause, line errors limited to the overrun bit |

The record keeps the measured receive-timeout time and the TX-empty times as values (`measured` in the decoded record), because later drivers size their deadlines from them.

Not measured: DMA request 16, pad electrical behavior, automatic flow control, and the 64-byte FIFO at 9600 baud or below.

## Rate, throughput and wake latency

`apps/serial-rt` runs the public calls in the controller's internal loop (no pin lease, no pin mux) and judges three things that any application using a serial peripheral (a sensor, a display, an audio codec, another microcontroller) depends on. `apps/serial-rt/host.py` decodes the record.

- **Rates.** The controller divides the 24 MHz reference by 16 times an integer, so the open accepts a rate within 5000 ppm of 1.5 Mbaud over a divisor: 9600, 19200, 38400, 57600, 115200, 500000, 750000 and 1.5 Mbaud (115200 gives 115385, +0.16 percent). 230400, 460800 and 921600 are not reachable from this reference (7 percent, 8.5 percent and 19 percent off), and the manual's faster rates need an APB_UART parent faster than 24 MHz (60 MHz gives 3.75 Mbaud, 160 MHz gives 10 Mbaud, UART2 to UART6 only). The OS does not change that clock, so 1.5 Mbaud is the maximum the service reaches.
- **Byte-exact transfer.** Each transfer sends a pseudo-random sequence (a 32-bit linear congruential generator) and the application recomputes the sequence while it reads the ring: every byte is compared, and the ring may drop nothing and the line status may show no error. The sweep sends about 0.27 s of line time at each rate on UART2, and at 115200 and 1.5 Mbaud on S_UART0 (64-byte FIFO). The soaks send 1 MiB on UART2 and 256 KiB on S_UART0 at 1.5 Mbaud.
- **Throughput** is the payload over the time from arming the write to the controller interrupt that moved the last received byte, against the line rate of one byte per ten bit times (8N1). The prediction is at least 93 percent for the short sweep transfers (they include arming and, below the trigger length, the character-timeout wait) and 98 percent for the soaks, because the TX FIFO is refilled from the TX-empty interrupt and the line should not idle.
- **Wake latency** is the time from the system counter read in the controller interrupt handler to the system counter read in the application task as `ss_serial_wait` returns, for the first interrupt event the task had not seen yet. It covers the handler's wake, the scheduler and the return from the wait; it does not cover the interrupt's entry (GIC to handler), which has no observable timestamp. The soaks give one sample for each receive-trigger interrupt (every 128 bytes on UART2, 32 on S_UART0, so 8192 and 8192 samples) and a sample for each TX-empty interrupt. The bursts send FIFO-half-less-one bytes, so only the character-timeout interrupt ends each one: 3000 bursts at 1.5 Mbaud and 300 at 115200 on UART2, and 1500 on S_UART0. The application runs on core 2 and the controller interrupt on core 0, the service core, so the figure includes the cross-core wake. Only p50, p90, p99, p99.9 and the maximum are reported; no pass bound is set before the first measurement, and the maximum is the figure to judge.

## Time budget

Frames dominate: the longest case is the depth test, 272 bytes at 115200 baud, about 24 ms; a whole configuration is under 60 ms and the four configurations about 0.2 s, plus about 1.2 s of start-up and admission. Every wait carries its predicted time plus 25 percent and at least 2 ms, so a hang ends in a decoded record. The manifest uses a 10 s run bound, 5 s return reserve and 2 s progress window. The image has a 60 s session lifetime. Its launch, capture and return costs have not been measured on a board.
