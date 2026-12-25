# Serial class

The serial class ([`include/sunstone_serial.h`](../../include/sunstone_serial.h), [`apps/os/serial.c`](../../apps/os/serial.c)) provides interrupt-driven access to UART2–UART6 and S_UART0–S_UART1 (UART0 belongs to the console and UART1 to Bluetooth). The service passes host checks, and internal loopback on UART2 and S_UART0 is qualified on hardware ([Rate, throughput and wake latency](#rate-throughput-and-wake-latency)). External header pins, RS-485 transceivers, flow control, and UART DMA remain physically unqualified.

## Interface and modes

Every OS image starts the single core-0 serial owner task and routes all seven interrupts. An application calls `ss_serial_open` with mode, baud rate, power-of-two receive ring size (1 B to 16 MiB, preserving index arithmetic across 32-bit counter wrap), and interrupt-trace capacity. The owner allocates ring and trace buffers from the memory ledger mapped read-write for the application (required because core-0 interrupts can run while an application address space is active, and EL0 read-only pages also fault EL1 writes) and releases them on close.

- **Normal mode.** Leases clock and TX/RX header pins for UART2 (PB0/PB1, pins 11/13) or UART6 (PE0/PE1, pins 24/23, shared with SPI3). Conflicting pin opens fail until released. The remaining five ports support loopback only.
- **RS-485 half-duplex.** Pairs a normal port with an active-high driver-enable GPIO output (claimed low, single writer). `ss_serial_rs485_write` locks the UART from initial idle check through driver disable, refusing close and competing writes until the hardware transmitter-empty flag confirms the final stop bit. The GPIO owner schedules an automatic return to low at the deadline even if the caller stalls, and interrupts at or after the deadline stop TX refills (so a timeout can truncate a frame). Transceiver turnaround and peer replies await board tests.
- **Loopback mode.** Sets `MCR.LOOP` without leasing or modifying pads, allowing `ss_serial_control` to hold TX, disarm RX interrupts, flush FIFOs, and read levels.
- **Synchronous vs direct calls.** Open, close, control, and write start serialize through the owner (`1` done, `-1` failed, `0` when a prior write result is uncollected). `ss_serial_read`, `ss_serial_event`, `ss_serial_write_result`, and `ss_serial_info` read ISR-updated shared state directly without blocking.

## Structure and interrupt handling

`drivers/uart/a733_uart_bus.c` holds per-port hardware descriptors, [`drivers/uart/a733_uart.c`](../../drivers/uart/a733_uart.c) configures controllers ([UART driver](../uart.md)), and `drivers/uart/a733_uart_stream.c` runs inside the ISR to drain RX FIFOs into the ring, refill TX spans, arm TX-empty completion, and log optional interrupt traces.

The owner task waits on calls or the earliest active write deadline, retiring overdue writes and retaining any faulted port's resources while allowing other ports to close cleanly (reporting the first retained fault at site `0x951` on OS stop). The ISR wakes every task blocked in `ss_serial_wait`, letting independent reader and writer tasks check their own ports. Without tracing, the first wake follows the first ring update. With tracing, `early_wake` signals as soon as `IIR` names RX data or timeout and wakes again after FIFO drain. RX trigger thresholds match Linux (1 byte at or below 9,600 baud, half-full above), and TX trigger stays 0.

All OS C files compile with `-mgeneral-regs-only`. `checks/serial-irq-regs.py` verifies that no function reachable from `os_serial_irq_*` uses floating-point or vector registers (including documented driver/scheduler callbacks while failing on unexpected indirect calls), even though images retain default FP interrupt save.

## Host validation

`checks/serial-ring-wrap.py` verifies ring ordering, full/empty boundaries across 32-bit wrap, and capacity validation. `checks/serial-service.py` exercises `apps/os/serial.c` and `a733_uart.c` against modeled RTOS, leases, and MMIO, covering loopback and header open/close, partial-open rollback, failed-close retention, OS stop cleanup, write expiry, ledger accounting, and invalid ring rejection before touching hardware.

## Loopback qualification procedure

`apps/serial-loopback` exercises UART2 and S_UART0 in internal loopback at 115,200 and 1,500,000 baud (24 MHz divisors 13 and 1, yielding 2,080 and 177 counter ticks per 10-bit frame). On the initial UART2 trigger burst, a higher-priority reader blocks on CPU2 before a writer on the same core sends 128 bytes and checks arrival against the frame budget independently of its sleep deadline. `apps/serial-loopback/host.py` checks all predictions below, and `checks/serial-loopback.py` confirms each prediction can fail under fault injection.

| Measurement | Prediction |
| --- | --- |
| Idle readback | `LCR 0x03`, `MCR 0x10`, `IER 5`, `LSR` bits `0x60` set, TX/RX levels 0 |
| TX FIFO depth (TX held, depth + 16 bytes sent) | `TFL` equals 256 (UART2) and 64 (S_UART0) |
| Overrun (RX IRQs off) | `RFL` equals depth + 1, `LSR.OE` set, first depth bytes intact |
| Receive trigger (half-FIFO burst) | One data IRQ at level half to half + 2, zero timeouts |
| Receive timeout (half-FIFO minus 1) | Zero data IRQs, one timeout IRQ 4 frames after last byte (346.7 µs at 115,200, 29.5 µs at 1.5 Mbaud, window 3–5 frames + 2 µs) |
| TX-empty on empty FIFO | Within 20 µs of arming |
| TX-empty after 8 vs 40 bytes | Delta equals 32 frames (66,560 ± 300 ticks at 115,200, 5,664 ± 240 ticks at 1.5 Mbaud) |
| Other causes | Zero stray, busy, or modem IRQs, line errors limited to `OE` |

Board run `1797468052492113956-bbecec81` met every prediction (using the measured 177-tick frame time at divisor 1). Total loopback runtime is about 0.2 s plus 1.2 s startup (longest test is 272 bytes at 115,200 baud, about 24 ms, progress window 1 s, wait deadlines at 1.25× predicted plus at least 2 ms). DMA request 16, pad electrical signals, flow control, and 64-byte FIFOs at 9,600 baud or below remain unmeasured.

## Rate, throughput and wake latency

`apps/serial-rt` (main task on core 2, 16 KiB result decoded by `apps/serial-rt/host.py`) measured internal loopback on UART2 and S_UART0 across records `1796806127183691550-b6749b07`, `1796805378551468256-85f00d09`, and `1796805258901720360-eba5d582` in [buses-rtc.jsonl](../evidence/buses-rtc.jsonl).

- **Reachable rates.** With the fixed 24 MHz clock (`clock / (16 * divisor)`) and 5,000 ppm tolerance, open admits 9,600, 19,200, 38,400, 57,600, 115,200 (115,385 actual, +0.16%), 500,000, 750,000, and 1,500,000 baud. Rates 230,400, 460,800, and 921,600 exceed tolerance (7%–19% error). Faster manual rates require raising `APB_UART` above 24 MHz.
- **Divisor-1 frame time.** At divisor 1 (1.5 Mbaud), single non-refilled fills of 64 and 256 bytes took 473.7 µs and 1,889.6 µs (7.375 µs/frame instead of 6.667 µs, matching 256-frame spacing in long streams). Divisors 2 and above (750 kbaud and below) matched programmed timing within 0.2%. External scope capture is required to determine whether divisor 1 has a slower bit clock or a 0.7 µs inter-frame gap. Thus 750 kbaud is the highest rate with confirmed wire timing.
- **Byte-exactness and throughput.** Sweeps across all rates plus 1 MiB on UART2 (1.5 Mbaud) and 256 KiB on S_UART0 and loaded UART2 transferred with zero drops or line errors. Throughput reached 99.8%–100% of line rate through 750 kbaud and 90.1% of nominal 1.5 Mbaud (matching the 7.375 µs frame time).
- **Wake latency.** Measured from core-0 ISR entry to core-2 `ss_serial_wait` return (excluding unobservable GIC entry latency). Traced runs wake early on `IIR` before FIFO drain completes (a 127-byte UART2 burst finishes draining in 88 µs at ~0.65 µs/byte, and a 31-byte S_UART0 burst in 32 µs). Load tasks ran priority-1 128 KiB CPU loops per core without saturating DRAM. At 1.5 Mbaud, CPU FIFO service takes roughly 10% of core 0 per direction because DMA RX/TX is not wired into the serial class.

| Interrupt | Load | Samples | p50 | p99 | Maximum |
| --- | --- | --- | --- | --- | --- |
| UART2 RX trigger (128 B), 1.5 Mbaud | idle | 6,830 | 8.08 µs | 8.42 µs | 8.58 µs |
| S_UART0 RX trigger (32 B), 1.5 Mbaud | idle | 6,558 | 8.21 µs | 8.42 µs | 8.58 µs |
| UART2 RX trigger | cores 0, 1, 3–7 | 1,709 | 8.38 µs | 8.79 µs | 8.92 µs |
| UART2 RX trigger | all cores | 1,707 | 8.71 µs | 9.17 µs | 9.29 µs |
| UART2 RX timeout (127 B), 1.5 Mbaud | idle | 1,000 | 8.21 µs | 8.38 µs | 8.46 µs |
| UART2 RX timeout | cores 0, 1, 3–7 | 1,000 | 8.29 µs | 8.50 µs | 8.62 µs |
| UART2 RX timeout | all cores | 1,000 | 8.33 µs | 8.62 µs | 8.71 µs |
| UART2 RX timeout, 115,200 | idle | 100 | 8.29 µs | 8.50 µs | 8.58 µs |
| S_UART0 RX timeout (31 B) | idle | 500 | 8.38 µs | 8.50 µs | 8.54 µs |
