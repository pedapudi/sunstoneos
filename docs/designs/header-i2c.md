# Header I2C: the controllers, the class and the board scan

SunstoneOS exposes the five Two-Wire Interface (TWI/I2C) controllers routed to the 40-pin header (`TWI0`–`TWI3` and `S_TWI2`) through [`include/sunstone_i2c.h`](../../include/sunstone_i2c.h) and [`apps/os/i2c.c`](../../apps/os/i2c.c). The class passes host checks (`checks/i2c-bus.py`), and all five controllers passed unloaded empty-bus scans on board 3-3 ([record `1794482394892578429-4199afcd`](../evidence/buses-rtc.jsonl)). Addressed transfers, rise times, clock stretching, and 400 kHz margins still require a 3.3 V peripheral and scope capture.

## Controllers, pins and interrupts

All five controllers share the register map in A733 User Manual V1.00 §18.11.9 (`drivers/i2c/a733_i2c_bus.c`, `drivers/board/orangepi_zero3w.c`).

| Controller | Base | Gate and reset word | Parent | GIC SPI (INTID) | SCL / SDA (header pins, mux) |
| --- | --- | --- | --- | --- | --- |
| TWI0 | `0x02510000` | CCU `0xe80` (bit 0 / bit 16) | `APB1` | 11 (43) | PB2 (5) / PB3 (3), mux 8 |
| TWI1 | `0x02511000` | CCU `0xe84` (bit 0 / bit 16) | `APB1` | 12 (44) | PB7 (40) / PB8 (38), mux 8 |
| TWI2 | `0x02512000` | CCU `0xe88` (bit 0 / bit 16) | `APB1` | 13 (45) | PE1 (23) / PE2 (19), mux 2 |
| TWI3 | `0x02513000` | CCU `0xe8c` (bit 0 / bit 16) | `APB1` | 14 (46) | PE3 (21) / PE4 (26), mux 2 |
| S_TWI2 | `0x07085000` | R_CCU `0x19c` (bit 2 / bit 18) | `APBS1` | 205 (237) | PL4 (28) / PL5 (27), mux 3 |

Base addresses, gates, and interrupts come from `sun60iw2p1.dtsi`, `ccu-sun60iw2*.c`, and manual §§4.1.6.147–150. See [`drivers/i2c/README.md`](../../drivers/i2c/README.md) for the schematic V1.2 vs device-tree `S_TWI2` pin resolution and shared-pin conflicts with I2S0, SPI3, and UART6.

## The class interface

Every OS image starts the I2C owner task, routes all five interrupts, and declares the header pins at boot (`os_i2c_pins`) without leasing them until `ss_i2c_open` runs. Whichever service opens a shared pin first wins its lease. A controller and its interrupt remain untouched outside open-to-close.

Open, submit, and close serialize through the I2C owner task. `ss_i2c_open` selects up to 400 kHz, acquires an exclusive clock scope (`A733_CLOCK_TWI0`–`TWI3` or `A733_CLOCK_S_TWI2`) and pin lease (using the common register lock for `S_TWI2`'s shared gate word), and leaves one transfer in flight per bus at a time. Callers keep message arrays and buffers valid until result collection.

Transfers run interrupt-driven end to end. Submit writes `START` inside a kernel critical section, the controller ISR steps [`drivers/i2c/a733_i2c_bus.c`](../../drivers/i2c/a733_i2c_bus.c) byte by byte, and the final interrupt publishes the result and wakes the application task directly without tick polling. The owner uses a one-shot timer for transfer timeouts, sending `STOP` on timeout unless arbitration was lost.

## Vendor sequence and the diff of our code

Bring-up and transfers follow A733 User Manual V1.00 §§18.11.6.1–3 (the vendor Linux `twi` driver is not pinned).

| Step | Manual | SunstoneOS service |
| --- | --- | --- |
| Bring-up | Select pins, clear gate, pulse reset, set gate, program `TWI_CCR`, set `BUS_EN`/`A_ACK`/`INT_EN`. | Leases exclusive clock, closes gate and asserts reset, leases pins with SoC pull-up and drive 0 (10 mA, required because no external pull-ups are fitted), deasserts reset with 2 µs wait, opens gate with readback, runs soft reset (`TWI_SRST`), checks `TWI_LCR` bits 4–5 both high, computes `TWI_CCR` from live `APB1`/`APBS1` via $F_{scl} = F_{in} / (2^N (M + 1) \cdot 10)$ picking smallest $N$ and 30% duty above 100 kHz, and enables `BUS_EN`/`INT_EN` with per-byte `A_ACK`. |
| Write / Read | `START`, address, data interrupts, repeated `START` for reads, clear `A_ACK` before final byte, `STOP`. | Same sequence, one interrupt per step. Zero-length writes send address only. |
| NACK / Fault | Status `0x20`, `0x30`, `0x48` report NACK. | Sends `STOP` on NACK or bus error and omits `STOP` on arbitration loss (`0x38`). |

Two further invariants govern bus idle state and voltage levels.

- `STOP` generates no interrupt, so completion reports when `STOP` is requested. After timeout, arbitration loss, bus error, or unexpected status, `ss_i2c_submit` returns `-1` until the bus reads idle (`TWI_STAT == 0xf8`, `START`/`STOP`/IRQ clear, both lines high). Close enforces the same idle check before gating clocks.
- `TWI_LCR` checks digital pin levels only and does not measure rise time or pull-up resistance. Bank supplies (3.3 V) are inherited and untouched.

## Board scan with nothing attached

`apps/i2c-scan` opens each of the five controllers at 100 kHz and 400 kHz, sends zero-length writes to all 128 7-bit addresses (`0x00`–`0x7f`), and closes each bus (`apps/i2c-scan/host.py` decodes and checks predictions).

- **Prediction and result.** Every probe returns `0x20` (`NACK_ADDRESS`) across 256 controller interrupts per scan (START plus address per probe), with both lines high at open/close, idle bus before every START, and zero stray interrupts. Board 3-3 passed all ten scans in record `1794482394892578429-4199afcd`.
- **Timing and budget.** Nine address-plus-ACK clocks take 90 µs at 100 kHz (105–135 µs per probe, 17–30 ms per scan including task wakes) and 22.5 µs at 400 kHz (35–60 µs per probe, 8–20 ms per scan). All ten scans finish in about 0.25 s (or at most 6.4 s if every probe hit its 5 ms deadline, reporting progress every scan within the 3 s progress window).
- **Remaining limits.** The scan verifies clock, reset, pin mux, pull-up, interrupt routing, and engine state. Electrical rise/fall times, capacitance, clock stretching, and 400 kHz margin need an attached device and logic analyzer.
