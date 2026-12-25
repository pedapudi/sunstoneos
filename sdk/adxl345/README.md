# Capture ADXL345 acceleration on the 40-pin header

Add `sdk/adxl345/adxl345.c` to your application's `SOURCES` and `sdk/adxl345` to `INCLUDE_DIRECTORIES`. One task calls `adxl345_capture`, which exclusively claims `TWI0` and header pin 36 before configuring the sensor and fails if either resource is already open. Keep other tasks off both resources until the call returns.

## Wiring (3.3 V logic, power disconnected)

Use a 3.3 V ADXL345 module with common ground and external 3.3 V pull-ups on SDA and SCL, matching the [3.3 V header banks](../../docs/board-wiring.md#the-40-pin-header-uses-33-v-logic). Inspect the package marking physically because the device ID register alone cannot distinguish an ADXL345 from an ADXL375.

| ADXL345 pin | Orange Pi Zero 3W connection |
| --- | --- |
| SDA | Header pin 3 (PB3) |
| SCL | Header pin 5 (PB2) |
| INT1 (active high) | Header pin 36 (PD2) |
| CS | Tie high to VDD I/O to select I2C |
| SDO / ALT ADDRESS | Tie low for 7-bit address `0x53` (`0x1d` is not probed) |

## Usage and timing behavior

```c
#include "adxl345.h"

struct adxl345_sample samples[10];
int ok = adxl345_capture(samples, 10);
```

A return value of `1` confirms that all samples arrived and shutdown succeeded. The driver configures 100 Hz, $\pm 2\text{ g}$, full resolution (nominally 4 mg per signed raw count in `xyz[3]`). Each sample stores the 24 MHz system-counter timestamp taken in the GPIO interrupt handler (`ticks`), which lags actual ADC conversion by an unmeasured delay. The driver calls `ss_progress()` after each sample.

The sensor FIFO is bypassed. Each sample requires one serviced rising edge within 30 ms, and the driver rejects sensor overrun, a second edge during the I2C read, or a read lasting a full nominal sample period from the interrupt. On `-1`, discard the batch and verify the module has stopped after a bus failure before reusing it.

## Host verification

The [host model](check.c) verifies interrupt delivery, unrelated wakes, missing edges, overrun detection, identity checks, and cleanup. Physical operation, calibration, and sustained timing remain untested on hardware. See [`sources.json`](sources.json) for register and wiring references. Run from the repository root with `OUT` set to an existing scratch directory.

```sh
clang-21 -std=c11 -Iinclude -fsanitize=address,undefined -fno-sanitize-recover=all \
  sdk/adxl345/adxl345.c sdk/adxl345/check.c -o "$OUT/adxl345"
"$OUT/adxl345"
```
