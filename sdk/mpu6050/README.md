# Stream acceleration and angular velocity from an MPU-6050

Add `sdk/mpu6050/mpu6050.c` to the application's `SOURCES` and its directory
to `INCLUDE_DIRECTORIES`. Use a module with 3.3 V logic, a common ground and
I²C pull-ups to 3.3 V. With power off, connect SDA, SCL and INT to physical
[header pins](../../docs/board-wiring.md#the-40-pin-header-uses-33-v-logic)
3, 5 and 36 respectively. Tie AD0 low for address `0x68`. Check the part
marking because other devices share its identity byte.

One task calls `mpu6050_open(hz)` at 50, 100 or 200 Hz, then calls
`mpu6050_read(&sample)` for each [sample](mpu6050.h). Keep TWI0 and pin 36
exclusive until `mpu6050_close()` returns. Report application progress with
`ss_progress()` while streaming. Each call returns 1 on success.

The driver reads the latest sample without a FIFO. Divide acceleration by
16384 for g and angular velocity by 131 for degrees per second. The timestamp
records the GPIO interrupt. Filter delay and interrupt latency separate it
from the motion. Each sample reports skipped interrupts, including discarded
reads. Physical pulses can coalesce before interrupt service, so check the
timestamp interval as well. An interval longer than expected can indicate
additional loss.

A read waits up to three sample periods for a usable edge. On −1 discard
the output and close before reopening. After a bus fault the sensor may
still be active. Check the module if shutdown fails.

The [host model](check.c) checks sample decoding, delayed consumption,
an interrupt during a read, timeout and restart. Physical timing and
calibration remain unverified. See the [reference record](sources.json)
for the sensor specifications and startup timing. Run from the repository
root with `OUT` set to an existing scratch directory.

```sh
clang-21 -std=c11 -Iinclude -fsanitize=address,undefined -fno-sanitize-recover=all \
  sdk/mpu6050/*.c -o "$OUT/mpu6050"
"$OUT/mpu6050"
```
