# Serial class

The serial class gives applications interrupt-driven access to UART2 through UART6 and S_UART0 through S_UART1 through `include/sunstone_serial.h`. UART0 belongs to the console and UART1 to Bluetooth. The class is implemented and host-tested, and internal loopback on UART2 and S_UART0 is qualified on the board ([rate, throughput and wake latency](#rate-throughput-and-wake-latency)). Header-pin operation remains physically unqualified.

## Interface

An application opens a port with `ss_serial_open`, whose format names the mode, the baud rate, the receive ring size and the number of interrupt events to keep; it declares nothing beforehand. Every image starts the owner task and routes the seven ports' interrupts. The receive ring capacity must be a power of two from 1 to 16,777,216 bytes. This preserves the ring index when its 32-bit byte counters wrap. At open the owner takes the ring and the event trace from the memory ledger, mapped read-write for the application, and gives them back at close. The mapping is read-write because the controller interrupt writes them on core 0, where it can interrupt an application task that has the application's space current, and an EL0 read-only mapping is also read-only to EL1 (a write there faulted on the board); the interrupt's FIFO scratch is part of the port's state.

- **Normal mode** leases the clock and both header pins. UART2 uses PB0 and PB1
  (TX on pin 11, RX on pin 13). UART6 uses PE0 and PE1 (TX on pin 24, RX on
  pin 23). SPI3 also needs PE1 for its clock. The pin manager refuses any
  conflicting open until the current owner releases the pins. The other
  public ports support only loopback.
- **RS-485 half-duplex** uses a normal port and an active-high driver enable
  on a separate GPIO output. Claim the output low and reserve both resources
  for one writer. `ss_serial_rs485_write` reserves the UART from the initial
  idle check through the attempt to disable the driver. During this interval
  the service refuses close and competing writes. It waits for the final stop
  bit before disabling the driver on success. The first interrupt timestamp,
  frame format and divisor give the earliest useful time to check the
  transmitter. Only the hardware empty flag proves completion. The GPIO owner schedules a
  return to low at the deadline even if the caller stalls. Interrupts arriving
  at or after the deadline skip transmit refills. A timeout can truncate a frame. Transceiver timing
  and peer replies still need a physical test.
- **Loopback mode** sets MCR.LOOP. It takes no pin lease and writes no pin mux, so the TX pad keeps the state it had. It is also the diagnostic mode: `ss_serial_control` can hold the transmitter, disarm the receive interrupts, flush the FIFOs and sample the level and line registers.
- The calls that need a register (open, close, control and the start of a write) are calls to the shared device owner: each returns when the owner has done it, 1 done or -1 refused or failed. A write that has to wait for the previous write's uncollected result returns 0, and the caller repeats it after `ss_serial_wait`. The bytes are not calls: `ss_serial_read`, `ss_serial_event`, `ss_serial_write_result` and `ss_serial_info` read the ring, the trace and the stream's state, which the interrupt writes, and return at once (a result not yet there is 0).

## Structure

- `drivers/uart/a733_uart_bus.c` holds the per-port data for all nine controllers: base address, interrupt, FIFO depth, DMA request, gate and reset word, parent clock. `checks/a733-uart.c` compares it with the planner.
- `drivers/uart/a733_uart_stream.c` is the engine that the controller interrupt runs: it reads the receive FIFO into a ring, writes the pending transmit span, arms the TX-empty interrupt that ends a write, and records each interrupt (counter value, cause, FIFO levels, bytes moved).
- The serial service in `apps/os/serial.c` uses one owner task on core 0 for all ports.
  The owner takes the leases, brings the controller out of reset, configures it through
  `drivers/uart/a733_uart.c`, unmasks the interrupt and tears the port down at close.
  It waits for calls until the earliest write deadline and ends overdue writes.
  Only open and close need short waits for hardware to settle.
  A failed port retains its resources and refuses calls. A stop closes the other
  ports and reports the first retained port and its failure at site `0x951`.
- The interrupt handler wakes every task in `ss_serial_wait`, so the reader and
  writer can wait independently. Each task checks its own port after waking.
  Without tracing, the first signal follows the first ring update. A second
  signal covers additional bytes or errors. With tracing, the first signal
  publishes the interrupt cause and the second completes the trace.
- The receive trigger follows the baud rate as in the vendor driver (`sunxi-uart-ng-core.c`): one character at 9600 baud or below, half full above. The transmit trigger stays 0 because it acts only in programmable-THRE mode, which the board configuration leaves off.

## Host validation

`checks/serial-ring-wrap.py` checks receive order, full and empty states across 32-bit counter wrap, and the capacities an open accepts. `checks/serial-service.py` executes the real OS service and UART driver with modeled RTOS, lease providers and MMIO. It checks loopback and header-mode open/close, partial-open rollback, failed-close resource retention, a stop that closes the other ports before it reports a faulted one, a write that outlives its time, the ring memory taken at open and given back at close, and the refusal of an invalid ring size before any memory or register access. These checks establish software behavior; they do not establish physical UART or pin operation.

## Interrupt handler and floating-point state

Every OS image builds its C sources with `-mgeneral-regs-only`. `checks/serial-irq-regs.py` reads the linked image, follows direct calls from each `os_serial_irq_*` handler, and fails if any reached function names a floating-point or vector register. The image keeps the default FP save on interrupt entry; the check shows the handlers would not need it. The driver callbacks and the registered scheduler hook targets are explicit roots of the scan. An indirect call outside the documented driver and scheduler callers fails the check.

## Loopback qualification procedure

For the first UART2 trigger burst, a higher-priority reader blocks on
CPU2 before a writer on the same core can submit the 128 bytes. The
reader checks the frame budget independently of the longer sleep deadline.
Finding the data only when the sleep expires fails the check.

`apps/serial-loopback` opens UART2 and S_UART0 in loopback at 115200 and 1,500,000 baud (divisors 13 and 1 at 24 MHz; 2080 and 177 counter ticks per 10-bit frame). `apps/serial-loopback/host.py` decodes the record and holds the prediction below. `checks/serial-loopback.py` runs the application, the stream engine and the driver against a model of the controller and shows that each prediction can fail.

| Measurement | Prediction |
| --- | --- |
| Idle readback | LCR 0x03, MCR 0x10, IER 5, LSR bits 0x60 set, TX and RX levels 0 |
| TX FIFO depth (transmitter held, 16 bytes more than the FIFO sent) | TFL equals 256 on UART2 and 64 on S_UART0 |
| Overrun (transmitter released, receive interrupts off) | RFL is the depth plus one (both controllers count the byte that did not fit), LSR.OE set, the first depth bytes read back in order |
| Receive trigger (burst of half the FIFO) | one data interrupt at a level of half to half plus 2, no timeout |
| Receive timeout (burst of half the FIFO less one) | no data interrupt; one timeout interrupt 4 frames (346.7 us at 115200, 29.5 us at 1.5 M) after the last byte, accepted from 3 to 5 frames plus 2 us |
| TX-empty interrupt armed on an empty FIFO | within 20 us of arming |
| TX-empty interrupt after 8 and after 40 bytes | the two spans differ by 32 frames: 66560 ticks at 115200, 5664 at 1.5 M, within 300 and 240 ticks |
| Other causes | no spurious or stray interrupt, no busy or modem cause, line errors limited to the overrun bit |

The 1.5 Mbaud predictions use the measured frame time at divisor 1, 177 ticks in place of the programmed 160 ([rates](#rate-throughput-and-wake-latency)). The run `1797468052492113956-bbecec81` on a board meets every prediction.

The record keeps the measured receive-timeout time and the TX-empty times as values (`measured` in the decoded record), because later drivers size their deadlines from them.

Not measured: DMA request 16, pad electrical behavior, automatic flow control, and the 64-byte FIFO at 9600 baud or below.

## Rate, throughput and wake latency

`apps/serial-rt` runs the public calls in the controller's internal loop (no pin lease, no pin mux) on UART2 and S_UART0 and judges what any application using a serial peripheral (a sensor, a display, an audio codec, another microcontroller) depends on. It has no manifest: it pins its main task to core 2, and its result is 16 KiB. `apps/serial-rt/host.py` decodes the record. Records: `1796806127183691550-b6749b07` (the full run), `1796805378551468256-85f00d09` (frame time) and `1796805258901720360-eba5d582` in [buses-rtc.jsonl](../evidence/buses-rtc.jsonl).

- **Rates.** The controller divides the 24 MHz reference by 16 times an integer, so the open accepts a rate within 5000 ppm: 9600, 19200, 38400, 57600, 115200 (115385 baud, +0.16 percent), 500000, 750000 and 1.5 Mbaud. 230400, 460800 and 921600 are not reachable (7, 8.5 and 19 percent off). The manual's faster rates (3.75 Mbaud at 60 MHz, 10 Mbaud at 160 MHz, UART2 to UART6) need an APB_UART parent faster than 24 MHz, which the OS does not set, so the setting 1.5 Mbaud is the highest.
- **Divisor 1 takes 7.375 us a frame, not 6.667 us.** Single FIFO fills of 64 and 256 bytes (one write, no refill inside either) take 473.7 and 1889.6 us from arming to the TX-empty interrupt, a slope of 7.374 us a frame; the same slope shows in the 256-frame spacing of the TX-empty interrupts of a long transfer. Refill latency is therefore not the cause: a gap at each refill would leave the single fills at 6.667 us. Divisors 2 and above (750 kbaud and below) keep the programmed frame time within 0.2 percent. Measured with the system counter only: whether the divisor-1 line has a slower bit clock or an inter-frame gap of about 0.7 us, and what an external peer would see, needs the pad observed and has not been done. 750 kbaud is the highest setting whose frame time was confirmed.
- **Byte-exact transfer.** Each transfer sends a pseudo-random sequence and the application recomputes it while reading the ring. The sweep (about 0.27 s of line time at each rate), 1 MiB on UART2 at 1.5 Mbaud, and 256 KiB at 1.5 Mbaud on S_UART0, on UART2 under load and on UART2 with load on every core all arrived complete and unchanged, with no ring drop and no line error.
- **Throughput** is the payload over the time from arming the write to the interrupt that moved the last byte, against one byte per ten bit times. It is 99.8 to 100 percent of the line rate at 750 kbaud and below, and 90.1 percent of the programmed rate at 1.5 Mbaud, which is the frame time above: the line does not idle between TX FIFO refills.
- **Wake latency** is the time from the system counter at the controller interrupt handler's entry to the counter read in the application task as `ss_serial_wait` returns, for the first interrupt event the task had not seen. The interrupt's own entry (GIC to handler) has no observable timestamp and is not in it. With tracing, the handler wakes the reader as soon as the IIR read names a receive-data or timeout cause, before it drains the FIFO (`a733_uart_stream.c`, `early_wake` in `apps/os/serial.c`): the trace entry exists from then, with its ticks and cause, and the levels and byte counts fill in when the drain ends, when the reader is woken again. In these traced runs the first wake can precede the first byte. The whole 127-byte burst is in the ring 88 us after its timeout interrupt (the drain costs about 0.65 us a byte, two register reads each), and a 31-byte burst on S_UART0 32 us after. The application ran on core 2 and the interrupt on core 0, the service core. Interrupt to reader wake, idle and under load:

| Interrupt | Load | Samples | p50 | p99 | Maximum |
| --- | --- | --- | --- | --- | --- |
| UART2 receive trigger (128 bytes), 1.5 Mbaud | idle | 6830 | 8.08 us | 8.42 us | 8.58 us |
| S_UART0 receive trigger (32 bytes), 1.5 Mbaud | idle | 6558 | 8.21 us | 8.42 us | 8.58 us |
| UART2 receive trigger | tasks on cores 0, 1, 3 to 7 | 1709 | 8.38 us | 8.79 us | 8.92 us |
| UART2 receive trigger | tasks on every core | 1707 | 8.71 us | 9.17 us | 9.29 us |
| UART2 character timeout, 127-byte bursts, 1.5 Mbaud | idle | 1000 | 8.21 us | 8.38 us | 8.46 us |
| UART2 character timeout | tasks on cores 0, 1, 3 to 7 | 1000 | 8.29 us | 8.50 us | 8.62 us |
| UART2 character timeout | tasks on every core | 1000 | 8.33 us | 8.62 us | 8.71 us |
| UART2 character timeout, 115200 | idle | 100 | 8.29 us | 8.50 us | 8.58 us |
| S_UART0 character timeout, 31-byte bursts | idle | 500 | 8.38 us | 8.50 us | 8.54 us |

  The load is one read-modify-write task of priority 1 on each core (128 KiB each, 8 to 137 thousand passes a core over the run, counted), so every wake at load preempts a running task on core 2. The load is CPU work with a small working set: it does not saturate DRAM. The handler wakes the reader again after the drain and after each TX refill, which gives spurious wakes of 168 us (UART2, 256-byte refills) that no application waits for; the write-completion wake is 8.7 us. DMA reception, which Linux's 8250 uses at high rates, is not implemented: at 1.5 Mbaud the drain costs about 10 percent of core 0 for the receive and 10 percent for the transmit side.

## Time budget

Frames dominate: the longest case is the depth test, 272 bytes at 115200 baud, about 24 ms; a whole configuration is under 60 ms and the four configurations about 0.2 s, plus about 1.2 s of start-up and admission. Every wait carries its predicted time plus 25 percent and at least 2 ms, so a hang ends in a decoded record. The progress window is 1 s, and the bench runner reclaims the board after `--run-seconds`. Its launch, capture and return costs have not been measured on a board.
