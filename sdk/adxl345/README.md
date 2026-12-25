# Capture ADXL345 acceleration on the 40-pin header

Add `sdk/adxl345/adxl345.c` to the application's `SOURCES` and its directory
to `INCLUDE_DIRECTORIES`. The capture task claims TWI0 and pin 36 before
writing sensor registers. It fails if either is already open. Keep other
tasks off both resources until the call returns.

## Connect a 3.3 V ADXL345 module with power disconnected

Use a module with 3.3 V supplies and logic, a common ground and external
pull-ups to 3.3 V on SDA and SCL. The [header banks](../../docs/board-wiring.md#the-40-pin-header-uses-33-v-logic)
use 3.3 V. Check the module's pull-up supply before connecting it.

| ADXL345 | Orange Pi Zero 3W physical header position or connection |
| --- | --- |
| SDA | 3 (PB3) |
| SCL | 5 (PB2) |
| INT1 | 36 (PD2), active high |
| CS | Tie high to VDD I/O for I²C |
| SDO/ALT ADDRESS | Tie low for seven-bit address `0x53`. High selects `0x1d`, which this example does not probe. |

The [board description](../../drivers/board/orangepi_zero3w.c) defines the
pin routes. Confirm the part marking. The ID check alone cannot distinguish
an ADXL345 from an ADXL375.

## Read one batch

```c
#include "adxl345.h"

struct adxl345_sample samples[10];
int ok = adxl345_capture(samples, 10);
```

A return of 1 means all samples arrived and shutdown succeeded. The sensor
runs at 100 Hz, ±2 g, full resolution. Each sample contains three signed
counts and the GPIO handler's 24 MHz timestamp. The timestamp records the
interrupt, with unknown delay from conversion. The task reports progress
after each sample.

The example bypasses the sensor FIFO. Each sample requires one serviced
rising edge within 30 ms. The driver rejects an overrun, another interrupt
during the read or a read that takes a full nominal sample period from
the interrupt. On −1 discard the batch. After a bus failure, check that
the module has stopped before reusing it.

The [host model](check.c) covers interrupt delivery, unrelated wakes,
missing edges, sensor overrun, identity and cleanup. Physical operation,
calibration and sustained timing remain unverified. The
[reference record](sources.json) identifies the register and wiring sources.

To run the model from the repository root, set `OUT` to an existing
scratch directory and compile only the example and its model.

```sh
clang-21 -std=c11 -Iinclude -fsanitize=address,undefined -fno-sanitize-recover=all \
  sdk/adxl345/adxl345.c sdk/adxl345/check.c -o "$OUT/adxl345"
"$OUT/adxl345"
```
