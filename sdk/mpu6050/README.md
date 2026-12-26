# Stream acceleration and angular velocity from an MPU-6050

Add `sdk/mpu6050/mpu6050.c` to your application's `SOURCES` and `sdk/mpu6050` to `INCLUDE_DIRECTORIES`. With power off, connect a 3.3 V MPU-6050 module (common ground, external 3.3 V pull-ups on SDA and SCL) to [3.3 V header pins](../../docs/board-wiring.md#the-40-pin-header-uses-33-v-logic) 3 (SDA), 5 (SCL), and 36 (INT). Tie `AD0` low for 7-bit address `0x68`, and check the physical package marking because other chips share the same `WHO_AM_I` identity byte.

## Usage and scaling

One task owns `TWI0` and pin 36 from `mpu6050_open(hz)` (50, 100, or 200 Hz) through `mpu6050_close()`, calling `mpu6050_read(&sample)` ([`mpu6050.h`](mpu6050.h)) for each sample and `ss_progress()` periodically while streaming. Each call returns `1` on success or `-1` on failure.

The driver bypasses the sensor FIFO and reads the latest registers directly. Divide `accel` counts by 16,384 for $g$ and `gyro` counts by 131 for degrees per second. `ticks` records GPIO interrupt entry on the 24 MHz system counter, separated from physical motion by sensor filter delay and interrupt latency. `skipped` counts serviced interrupts missed or discarded since the prior sample. Because physical pulses can coalesce before interrupt service, also inspect `ticks` deltas to detect extra loss.

Each read waits up to three sample periods for a usable edge. On `-1`, discard the sample and call `mpu6050_close()` before reopening. After a bus fault, verify the module stopped if shutdown failed.

## Time a turn indicator from the sample

The [GPIO host example](../../checks/hio-service.c) uses a simulated gyroscope
reading and a timestamp from the GPIO interrupt handler. At 100 Hz,
`indicate_turn` drives pin 33 high for a Z rotation of at least 10°/s in either
direction. It passes `sample->ticks / 24 + 10000` to `ss_gpio_write_until`
as an absolute deadline in microseconds.
After 2 ms of processing, 8 ms remain. The GPIO owner restores the opening
level of zero at expiry and rejects a late replay. Physical timing needs a
sensor and a return wire or instrument.

## Host verification

The [host model](check.c) checks sample decoding, delayed reads, mid-read interrupts, timeouts, and restarts. Physical timing and calibration remain untested on hardware. See [`sources.json`](sources.json) for sensor specifications. Run from the repository root with `OUT` set to an existing scratch directory.

```sh
clang-21 -std=c11 -Iinclude -fsanitize=address,undefined -fno-sanitize-recover=all \
  sdk/mpu6050/*.c -o "$OUT/mpu6050"
"$OUT/mpu6050"
~/.cache/sunstoneos/venv/bin/python checks/check-index.py --check hio-service.py --run --output "$OUT/indicator"
```
