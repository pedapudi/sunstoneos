# Native SPI master transfers

The low-level controller driver ([`drivers/spi/a733_spi.c`](../drivers/spi/a733_spi.c), [`include/a733_spi.h`](../include/a733_spi.h)) implements 8-bit Serial Peripheral Interface (SPI) master transfers on SPI0–SPI4 and always-on S_SPI. It supports clock modes 0–3, MSB- or LSB-first bit order, active-low or active-high chip select (CS0–CS3), full-duplex and command-response transfers, half-duplex dual/quad data phases, and DMA0 transfers.

The OS SPI service ([`apps/os/spi.c`](../apps/os/spi.c), [`include/sunstone_spi.h`](../include/sunstone_spi.h)) exposes board-routed controllers to applications using interrupt-driven FIFO transfers (half-full 32-byte triggers moving up to 64 bytes per interrupt). On the Orange Pi Zero 3W, the board description routes header SPI3, which passed unloaded FIFO completion and close on port 3-3 (`1797254642717007998-087979c9` in [buses and RTC status](status/buses-rtc.md#spi)).

The A733 SPI controllers have no internal hardware loopback. `SPI_GCR` and `SPI_TCR` provide no MOSI-to-MISO loop bit, and the `SPI_FCR` test bits (30 and 14) only expose FIFO RAM to the AHB bus without clocking the shift register or pads. Byte-exact full-duplex, dual/quad, and DMA qualification therefore require wiring MOSI to MISO on the header or attaching a physical SPI peer.

## Controller resources and board routes

| Controller | Register base | GIC interrupt ID | Module clock / bus-reset offset |
| --- | --- | --- | --- |
| SPI0 | `0x02540000` | 56 | Main CCU `0x0f00` / `0x0f04` |
| SPI1 | `0x02541000` | 57 | Main CCU `0x0f08` / `0x0f0c` |
| SPI2 | `0x02542000` | 58 | Main CCU `0x0f10` / `0x0f14` |
| SPI3 | `0x02543000` | 59 | Main CCU `0x0f20` / `0x0f24` |
| SPI4 | `0x02544000` | 60 | Main CCU `0x0f28` / `0x0f2c` |
| S_SPI | `0x07092000` | 242 | R_CCU `0x0150` / `0x015c` |

Main Clock Control Unit (CCU) base is `0x02002000`, and always-on `R_CCU` base is `0x07010000`. Each bus-reset word uses gate bit 0 and reset-deassertion bit 16. Each module-clock word uses gate bit 31, source bits 26:24, and linear divider fields at bits 4:0 and 12:8.

- **SPI3 (header).** Routed on PE0–PE4, mux 5 (PE0 CS0 pin 24, PE1 SCLK pin 23, PE2 MOSI pin 19, PE3 MISO pin 21, PE4 CS1 pin 26). Lease only the data pins and chosen CS line. UART6 shares PE0/PE1, TWI2/TWI3 share PE1–PE4, and PE4 also supports LEDC.
- **SPI0.** Board tables list PC12/PC2/PC4/PC3 (SCLK/MOSI/MISO/CS0). Boot and storage ownership must be resolved before any transaction ([storage applicability](spi-storage-applicability.md)).
- **SPI4 and S_SPI.** Published manual and schematic show no package pins for SPI4 (Linux assigns PI2–PI7 and PI9, mux 4). S_SPI has no OS service owner and routes on PL4–PL7 (mux 4) or PM0–PM3 (mux 3) as CS, SCLK, MOSI, MISO.

## Clock planning and ownership

The clock planner in `include/a733_spi.h` selects the highest realizable rate not exceeding `max_hz` from a 24 MHz oscillator (`SYS_CLK24M` for SPI0–4, `DCXO` for S_SPI) using two divisors in 1–32 (`actual_hz = floor(24000000 / divisor)`). Accepted maxima span 24,194 Hz to 24 MHz (lowest selected rate about 24,193.548 Hz, refusing 24,000 Hz because the next divisor yields 23,437.5 Hz below the documented range). Standard sampling is used across this range.

At open, `apps/os/spi.c` leases the 24 MHz reference and exclusive controller clock, holds reset with the bus gate closed for 10 µs, configures the module clock under the common register mutex, resets and configures the controller, and leases header pins only once the controller drives idle levels. Register accesses require Device-nGnRnE mappings, and hardware-watchdog recovery remains mandatory because software deadlines cannot abort a stalled bus transaction.

## Transfer and buffer ownership

A CPU-FIFO transfer borrows disjoint TX and RX buffers until completion reaping and holds CS across command-response phases with configured setup and hold delays. Each `a733_spi_poll` call moves up to 64 bytes per direction (or a smaller caller budget), checking deadlines before and after each FIFO batch rather than per byte. FIFO starvation can stretch the SPI clock.

The hardware RX counter counts both FIFO and internal buffer bytes (up to 192 bytes per manual, even though Linux sizes its software FIFO threshold to 128 bytes). Completion requires the transfer-complete interrupt, `XCH` cleared, all requested bytes transferred, empty FIFOs, and zero error flags. Timeout, uncertain register access, ownership loss, or hardware error moves the controller into a sticky fault state retaining leases and marking RX data invalid, with no automatic retry or reset. On timeout or partial open in `apps/os/spi.c`, the owner verifies interrupt masking and reset before releasing pins and clock, retaining both leases if cleanup fails.

## Dual, quad, and DMA transfers

`drivers/spi/a733_spi.c` supports half-duplex dual (2-lane, reusing MOSI/MISO) and quad (4-lane, requiring unrouted IO2/WP and IO3/HOLD pins) data phases when permitted at session open. Each transfer sets its lane count and single-lane prefix length in `BCC` bits 23:0 (with bit 28 for dual or bit 29 for quad, matching `spi-sunxi.c`), carrying command, address, and any dummy bytes without using the hardware dummy-burst counter. Full-duplex transfers remain single-lane.

For DMA transfers, the caller starts one DMA0 channel per direction (1-byte width, single-beat bursts) before submitting. Manual table 13-2 assigns DMA0 request lines 23–26 to SPI0–3 and 53 to S_SPI. The driver refuses DMA on SPI4 because manual table 13-2 lists no source at the device tree's request 54. Submission verifies handshake mode `0xe5` (offset `0x88`) and clean FIFO control, enables TX (trigger 32) and RX (trigger 1) DMA requests with readback, waits for transfer completion and empty FIFOs, disables both requests with readback during CS hold, rechecks error status and FIFO emptiness, and deasserts CS. Call `a733_spi_dma_stop` with a cleanup deadline to abandon a DMA transfer safely before canceling DMA channels. Faults during polling leave DMA requests armed and require external recovery.

`apps/os/spi.c` currently drives single-lane FIFO transfers only and does not wire dual, quad, or DMA transfers into the public OS service.

## Sources, evidence, and remaining work

Register definitions follow A733 User Manual V1.00 §§18.8–18.9 and pinned Orange Pi Linux (`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, `bsp/drivers/spi-ng/spi-sunxi.c`). Upstream Linux [`spi-sun6i.c`](https://kernel.googlesource.com/pub/scm/linux/kernel/git/torvalds/linux/+/70dd4ee72eb2d5793c62e71c14e3aba78e5a4e56/drivers/spi/spi-sun6i.c) uses an older divider register at `0x24` that is absent on A733.

Host evidence archived under `~/.cache/sunstoneos/evidence/spi-20261016/` (`batch1` and `ccu-base-correction`) covers register offsets, wire data, CS timing, 192-byte RX capacity, dual/quad `BCC` encoding, DMA request setup/teardown, delayed RX channels, abandonment, and retained fault ownership.

Remaining work includes wiring a physical SPI3 loopback jumper or peer (pins 19 and 21) for byte-exact and CS-timing qualification, integrating DMA and cache synchronization into `apps/os/spi.c`, adding quad routes, high-rate calibration, slave/3-wire/bit-aligned modes, SPI1 DBI, flash protocols, and separate support for the distinct `SPIF` controller (whose PC pins overlap unpopulated eMMC and boot storage).
