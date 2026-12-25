# Header I2C controllers

SunstoneOS separates internal Two-Wire Interface (TWI/I2C) bindings from the 40-pin header buses. Camera controllers (`TWI9`, `TWI11`), Type-C (`S_TWI1`), and PMIC (`S_TWI0`) use dedicated adapters, whereas the five header buses (`TWI0`–`TWI3` and `S_TWI2`) use the interrupt-driven engine in `a733_i2c_bus.c` and OS service in `apps/os/i2c.c` ([`include/sunstone_i2c.h`](../../include/sunstone_i2c.h)). See [header I2C design](../../docs/designs/header-i2c.md) for register bases, interrupts, programming sequences, and board scan results.

## Header wiring and schematic resolution

Board manual V1.0 (§3.16.4), schematic V1.2 (sheet 18), and the pinned Linux device tree (requesting 400 kHz) establish the header routes.

| Controller | Header SDA / SCL | SoC pins (SCL / SDA) | Pin conflicts |
| --- | --- | --- | --- |
| TWI0 | 3 / 5 | PB2 / PB3 | None on header |
| TWI1 | 38 / 40 | PB7 / PB8 | Shared with I2S0 |
| TWI2 | 19 / 23 | PE1 / PE2 | Shared with SPI3 and UART6 (PE1) |
| TWI3 | 26 / 21 | PE3 / PE4 | Shared with SPI3 |
| S_TWI2 | 27 / 28 | PL4 / PL5 | Shared with always-on header GPIO |

Note a discrepancy in the pinned device tree. It places `S_TWI2` on PL10/PL11 with a `HYM8563` external RTC child, which does not prove an external RTC is fitted. Schematic V1.2 routes PL10/PL11 to Type-C sideband signals and routes `S_TWI2` (mux 3) to header pins 27 (SDA, PL5) and 28 (SCL, PL4), which the board description follows.

The pin manager enforces mutual exclusion across shared pins. The I2C service rejects a controller with an already-open gate or reset, verifies idle registers, enables SoC pull-ups, and retains a controller after an uncertain close. Electrical pull-up resistance, rise times, and recovery under bus faults require physical measurement.

## Source provenance

The wiring inventory cites `board-manual`, `board-schematic`, and `board-gpu-power-sun60i-a733-orangepi-zero3w-dts` in [`sources.lock.json`](../../sources.lock.json). The manual and schematic are publisher documents, and the device tree is dual-licensed GPL/MIT Linux source. All three are host development references only and contribute no bytes to the runtime image.
