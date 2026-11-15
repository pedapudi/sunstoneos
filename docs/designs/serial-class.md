# Serial class

The serial class gives an application interrupt-driven access to the UART controllers UART2 to UART6 and S_UART0 to S_UART1 through `include/sunstone_serial.h`. The console UART0 and the Bluetooth UART1 are never granted. Status: implemented and host-tested; the loopback mode has not yet run on a board, and the normal mode (header pins) is compile-tested only.

## Interface

An application declares each port in the `serial` section of its manifest: the port name, whether it uses `normal` mode, `loopback` mode or both, the highest baud rate, the receive ring size and the number of interrupt events to keep. The generated tables carry the declaration together with the ring, event and handler storage, sized from the declaration.

- **Normal mode** takes the pin lease for the header route that the board description gives the port, and the clock lease. The board description (`drivers/board/orangepi_zero3w.c`) routes only UART2 (PB0 and PB1, header pins 11 and 13). The other ports have no route and are granted in loopback mode only.
- **Loopback mode** sets MCR.LOOP. It takes no pin lease and writes no pin mux, so the TX pad keeps the state it had. It is also the diagnostic mode: `ss_serial_control` can hold the transmitter, disarm the receive interrupts, flush the FIFOs and sample the level and line registers.
- Calls return 1 (done), 0 (repeat the identical call after `ss_serial_wait`) or -1 (refused or failed).

## Structure

- `drivers/uart/a733_uart_bus.c` holds the per-port data for all nine controllers: base address, interrupt, FIFO depth, DMA request, gate and reset word, parent clock. `checks/a733-uart.c` compares it with the planner.
- `drivers/uart/a733_uart_stream.c` is the engine that the controller interrupt runs: it reads the receive FIFO into a ring, writes the pending transmit span, arms the TX-empty interrupt that ends a write, and records each interrupt (counter value, cause, FIFO levels, bytes moved).
- `apps/os/serial.c` is the OS service. One owner task on core 0 takes the leases, brings the controller out of reset, configures it through `drivers/uart/a733_uart.c`, unmasks the interrupt and tears it down. It calls the driver only inside a kernel critical section. The interrupt handler wakes the application task directly. Nothing polls; the only waits on hardware bits are the microsecond settles at open and close.
- The receive trigger follows the baud rate as in the vendor driver (`sunxi-uart-ng-core.c`): one character at 9600 baud or below, half full above. The transmit trigger stays 0 because it acts only in programmable-THRE mode, which the board configuration leaves off.

## Interrupt handler and floating-point state

Every OS image builds its C sources with `-mgeneral-regs-only`. `checks/serial-irq-regs.py` reads the linked image, follows direct calls from each `os_serial_irq_*` handler, and fails if any reached function names a floating-point or vector register. The image keeps the default FP save on interrupt entry; the check shows the handlers would not need it. Indirect calls are followed only for the driver's register callbacks. The scheduler's hook pointers cannot be resolved from the disassembly and are listed in the check's record.

## Loopback qualification run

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

## Time budget

Frames dominate: the longest case is the depth test, 272 bytes at 115200 baud, about 24 ms; a whole configuration is under 60 ms and the four configurations about 0.2 s, plus about 1.2 s of start-up and admission. Every wait carries its predicted time plus 25 percent and at least 2 ms, so a hang ends in a decoded record. The manifest uses a 10 s run bound, 5 s return reserve and 2 s progress window. A normal returning run takes about 24 s on the board (the I2C scan took 22.8 to 23.2 s); a hang costs about 51 s (22.4 s launch, 15 s of session, 13.4 s terminal record), inside the 60 s session lifetime.
