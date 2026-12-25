# A733 UART controller

The native Universal Asynchronous Receiver-Transmitter (UART) driver ([`include/a733_uart.h`](../include/a733_uart.h), [`drivers/uart/a733_uart.c`](../drivers/uart/a733_uart.c)) implements bounded configuration, interrupt-driven and polled FIFO transfers, automatic RTS/CTS hardware flow control, line-error reporting, finite DMA0 leases across all nine ports, and IrDA SIR, RS-485 9-bit, and internal loopback modes.

Two OS consumers run this driver on hardware. The [public serial class](designs/serial-class.md) (`apps/os/serial.c`) demonstrated UART2 and S_UART0 in internal loopback, and the Bluetooth H4 service (`apps/os/bluetooth.c`, [radio status](status/radio.md)) runs UART1 at 3.125 Mbaud against the onboard radio. External header serial traffic, external flow control, UART DMA, IrDA, and hardware RS-485 remain physically unqualified.

## Controller profiles

| Ports | Physical base | RX and TX FIFO depth | Automatic RTS/CTS | Working clock | GIC interrupt IDs |
| --- | --- | --- | --- | --- | --- |
| UART0 (port 0) | `0x02500000` | 64 bytes each | Unsupported | `APB_UART` | 34 |
| UART1–6 (ports 1–6) | `0x02501000`–`0x02506000` (stride `0x1000`) | 256 bytes each | Supported | `APB_UART` | 35–40 |
| S_UART0–1 (ports 7–8) | `0x07080000`, `0x07081000` | 64 bytes each | Unsupported | `APBS1` | 233–234 |

The format planner accepts 5–8 data bits, none/odd/even parity, and 1 stop bit (plus 1.5 with 5 data bits, or 2 with 6–8 data bits). Baud generation divides `clock_hz / 16` by an integer divisor in 1–65,535 within a caller-supplied error bound up to 30,000 ppm (at 24 MHz, 1.5 Mbaud uses divisor 1 with zero rounding error). Invalid requests leave the output plan unmodified.

Register layout and programming sequences follow A733 User Manual V1.00 §§4.1 and 18.10 and are corroborated by pinned Orange Pi Linux [`sunxi-uart-ng-core.c`][core] and [`sunxi-uart-ng.h`][header] (preserving their license notices).

## Configuration, FIFO service, and drain

`begin` requires a freshly reset controller and quiescent peer. It verifies line-control reset state, disables local interrupts, enables FIFOs, halts TX, sets the Divisor Latch Access Bit (`DLAB`) to map divisor registers at offsets `0x00`/`0x04`, writes the divisor with forced configuration enabled, and triggers `CHANGE_UPDATE`. Each `poll` reads `CHANGE_UPDATE` once without spinning. Once hardware clears it, `poll` restores data access, resets empty FIFOs, programs flow control, verifies line and modem registers, and enables RX, line-error, and applicable modem-status interrupts.

Matching Linux, RX trigger level is 1 byte at or below 9,600 baud (`FCR 0x01`/`0x07`) and half full above 9,600 baud (`FCR 0x81`/`0x87`), preventing 1-byte RTS throttling on high-rate Bluetooth links. Short bursts below the half-full trigger raise a receive-timeout interrupt (IIR cause 12). TX trigger remains 0 because programmable-THRE mode is disabled.

`exchange` and `interrupt` service FIFO transfers up to a caller-supplied byte budget (max 256 per direction), and `tx_irq` arms the Transmitter Holding Register Empty (THRE) interrupt without writing data. Callers own all buffers and advance pointers by returned byte counts. Each RX byte reads line status beforehand (capturing parity, framing, break, and overrun flags) because the register filter does not expose the RX level register. Deadlines are checked before and after each FIFO batch, whereas any failed register access faults immediately. A full caller RX buffer leaves bytes in hardware and keeps line-status interrupts asserted until space is freed or interrupts are masked.

Before `drain`, the caller stops submissions, quiesces the peer, and masks and synchronizes the GIC line. Completion requires empty TX FIFO, empty TX shift register, empty RX FIFO, and idle status. `DRAINED` allows external teardown, whereas `FAULT` retains every lease.

## DMA leases and line modes

`a733_uart_dma_prepare` configures any of the nine ports using DMA0 request lines 14–20 (UART0–6, though device tree omits UART0 so its ID rests on manual table 13-2 alone) and 50–51 (S_UART0–1). It disables requests with readback, disables interrupts, writes handshake `0xe5`, sets `FCR 0x09` (DMA mode, 1-byte RX trigger so automatic RTS pauses between bytes), and sets `HALT 0xc2`. Releasing a DMA lease is terminal for the controller object, allowing only drain and close afterward. Current OS serial and Bluetooth services use FIFO interrupts rather than DMA.

`a733_uart_mode` switches among four modes only when in `READY`, without a DMA lease, with TX IRQ disarmed, and with FIFOs and shift register idle. It verifies readback on `MCR` (and `RS485_CTRL` at `0xc0`).

- **UART.** Restores planned `MCR` (`0x22` with flow control, else `0`).
- **Loopback.** Sets `MCR` bit 4 so TX stays idle on the pad while data, RTS, and DTR loop back internally.
- **IrDA SIR.** Writes `MCR 0x40` (requires no flow control and rate at most 115,200 baud within 0.87% tolerance, yielding 115,384 baud from 24 MHz). External optical transceiver is outside the driver.
- **RS-485 9-bit.** Writes `MCR 0xa2` and `RS485_CTRL 0x18` (half-duplex bit 4 plus `RXBFA` bit 3) on UART1–6 with RTS/CTS routed, 8 data bits, and parity (even sets TX bit 8, odd clears it, RX bit 8 reports in `A733_UART_NINTH_BIT`). Note a source conflict. The manual documents hardware RS-485 and 9-bit mode while marking `RS485_CTRL` bit 3 reserved, whereas the board device tree declares `allwinner,uart-v100` whose Linux driver disables hardware RS-485 in favor of a GPIO direction pin. Hardware RS-485 therefore requires physical qualification before use. For the OS software GPIO-enable RS-485 path, see [serial class](designs/serial-class.md).

## Platform prerequisites and route ownership

The driver takes ordered 32-bit MMIO callbacks and a monotonic microsecond clock, entering a sticky fault on clock reversal, deadline expiry, unexpected busy interrupt, or uncertain access. Because software deadlines cannot interrupt a stalled bus transaction, hardware-watchdog recovery is mandatory. The platform must provide exclusive controller/pin/rail ownership, stable `clock_hz` (UART0–6 gates sit at CCU `0x0e00`–`0x0e18` stride 4 with gate bit 0 and reset bit 16, shared `APB_UART` at `0x0538`), Device mappings, non-blocking ISR serialization, and retained ownership on fault.

For route assignments and mutual exclusions (UART0 console, UART1 Bluetooth vs header PE12/PE13, UART2 PB0/PB1, UART6/SPI3 PE0/PE1, and unmapped PI/PJ UART muxes), see [pin exclusions](pins.md#board-routes-and-uart-controllers-have-explicit-exclusions) and [serial class](designs/serial-class.md).

## Validation

Run `checks/a733-uart.py` to check register offsets, line-mode values, and the configuration write trace against pinned Linux sources, compile freestanding AArch64 C, and run sanitized models covering format refusal, FIFO backpressure, byte budgets, line errors, RX timeout, shift-register drain, RS-485 9-bit, IrDA, loopback, DMA leases, and sticky faults. For OS serial service checks and board loopback measurements, see [serial class](designs/serial-class.md#rate-throughput-and-wake-latency).

[core]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/uart/sunxi-uart-ng-core.c
[header]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/uart/sunxi-uart-ng.h
