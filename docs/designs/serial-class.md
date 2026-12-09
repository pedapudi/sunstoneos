# Serial class

The serial class gives applications interrupt-driven access to UART2 through UART6 and S_UART0 through S_UART1 through `include/sunstone_serial.h`. UART0 belongs to the console and UART1 to Bluetooth. The class is implemented and host-tested, and internal loopback on UART2 and S_UART0 is qualified on the board ([rate, throughput and wake latency](#rate-throughput-and-wake-latency)). Header-pin operation remains physically unqualified.

## Interface

An application opens a port with `ss_serial_open`, whose format names the mode, the baud rate, the receive ring size and the number of interrupt events to keep; it declares nothing beforehand. Every image starts the owner task and routes the seven ports' interrupts. The receive ring capacity must be a power of two from 1 to 16,777,216 bytes. This preserves the ring index when its 32-bit byte counters wrap. At open the owner takes the ring and the event trace from the memory ledger, mapped read-write for the application, and gives them back at close. The mapping is read-write because the controller interrupt writes them on core 0, where it can interrupt an application task that has the application's space current, and an EL0 read-only mapping is also read-only to EL1 (a write there faulted on the board); the interrupt's FIFO scratch is part of the port's state.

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

`apps/serial-loopback` has not run on the board, and its 1.5 Mbaud predictions use the programmed frame time of 160 ticks; the measured frame at divisor 1 is 177 ticks ([rates](#rate-throughput-and-wake-latency)), which moves each of those 1.5 Mbaud figures by 10.6 percent.

The record keeps the measured receive-timeout time and the TX-empty times as values (`measured` in the decoded record), because later drivers size their deadlines from them.

Not measured: DMA request 16, pad electrical behavior, automatic flow control, and the 64-byte FIFO at 9600 baud or below.

## Rate, throughput and wake latency

`apps/serial-rt` runs the public calls in the controller's internal loop (no pin lease, no pin mux) on UART2 and S_UART0 and judges what any application using a serial peripheral (a sensor, a display, an audio codec, another microcontroller) depends on. `apps/serial-rt/host.py` decodes the record. Records: `1796805378551468256-85f00d09` (the full run) and `1796805258901720360-eba5d582` in [buses-rtc.jsonl](../evidence/buses-rtc.jsonl).

- **Rates.** The controller divides the 24 MHz reference by 16 times an integer, so the open accepts a rate within 5000 ppm: 9600, 19200, 38400, 57600, 115200 (115385 baud, +0.16 percent), 500000, 750000 and 1.5 Mbaud. 230400, 460800 and 921600 are not reachable (7, 8.5 and 19 percent off). The manual's faster rates (3.75 Mbaud at 60 MHz, 10 Mbaud at 160 MHz, UART2 to UART6) need an APB_UART parent faster than 24 MHz, which the OS does not set, so the setting 1.5 Mbaud is the highest.
- **The 1.5 Mbaud setting runs slow.** At divisor 1 the line takes 7.374 us a frame (single FIFO fills of 64 and 256 bytes), not the programmed 6.667 us: the line runs at about 1.356 Mbaud, 9.6 percent below the setting. Divisors 2 and above keep the programmed rate within 0.2 percent. The measurement uses the system counter; the pad has not been observed, so the deviation of the pad itself is unconfirmed. An external peer at 1.5 Mbaud would see the slower line; 750 kbaud is the highest setting that is exact.
- **Byte-exact transfer.** Each transfer sends a pseudo-random sequence and the application recomputes it while reading the ring. The sweep (about 0.27 s of line time at each rate), 1 MiB on UART2 and 256 KiB on S_UART0 at 1.5 Mbaud all arrived complete and unchanged, with no ring drop and no line error.
- **Throughput** is the payload over the time from arming the write to the interrupt that moved the last byte, against one byte per ten bit times. It is 99.8 to 100 percent of the line rate at 750 kbaud and below. The line does not idle between TX FIFO refills: at divisor 1 the transfers reach 90 percent of the programmed rate, which is the slower frame time above, and the TX-empty interrupts are 256 frames apart on UART2.
- **Wake latency** is the time from the system counter in the controller interrupt handler to the counter read in the application task as `ss_serial_wait` returns, for the first interrupt event the task had not seen. It covers the handler's work, the wake and the scheduler; the interrupt's entry (GIC to handler) has no observable timestamp. The application runs on core 2 and the interrupt on core 0, so the cross-core wake is included. On an idle system:

| Interrupt | Samples | p50 | p99 | Maximum |
| --- | --- | --- | --- | --- |
| UART2 receive trigger (128 bytes), 1.5 Mbaud | 7512 | 92.6 us | 99.3 us | 99.8 us |
| UART2 character timeout (127-byte bursts), 1.5 Mbaud | 3000 | 85.5 us | 85.6 us | 85.8 us |
| UART2 character timeout, 115200 | 300 | 85.5 us | 85.7 us | 85.7 us |
| S_UART0 receive trigger (32 bytes), 1.5 Mbaud | 7373 | 32.8 us | 36.4 us | 37.0 us |
| S_UART0 character timeout (31 bytes) | 1500 | 30.3 us | 30.4 us | 30.7 us |
| UART2 TX empty (256-byte refill) | 4100 | 168.2 us | 168.5 us | 169.2 us |
| TX empty with no byte to move (wake path alone) | | 8.7 us | | |

  The latency is the handler's drain of the FIFO, about 0.65 us a byte (two register reads for each received byte, two for each transmitted), plus a wake path of 8.7 us; it does not depend on the baud rate, and its spread is under 1 us at p99.9 apart from the receive-trigger case, where an event can follow a TX refill. A receive trigger of half a 256-byte FIFO therefore gives about 90 us, and a 64-byte FIFO about 30 us. Reading the receive level once and the line status once for a clean batch would cut the drain to about half; it is not implemented. Latency under load on the other cores is not measured.

## Time budget

Frames dominate: the longest case is the depth test, 272 bytes at 115200 baud, about 24 ms; a whole configuration is under 60 ms and the four configurations about 0.2 s, plus about 1.2 s of start-up and admission. Every wait carries its predicted time plus 25 percent and at least 2 ms, so a hang ends in a decoded record. The manifest uses a 10 s run bound, 5 s return reserve and 2 s progress window. The image has a 60 s session lifetime. Its launch, capture and return costs have not been measured on a board.
