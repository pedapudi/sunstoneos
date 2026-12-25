# RTC calendar and alarm while running from the internal RC oscillator

Board tests demonstrated the internal RC calendar, alarm delivery, post-alarm reads, and time retention across a supervised return to ROM, plus crystal-mode alarms and live RC-to-crystal switching with calendar continuity ([buses and RTC records](../evidence/buses-rtc.jsonl)). At startup, the OS selects the 32.768 kHz crystal when healthy and otherwise keeps RC. Cold-start selection beginning on RC still needs a dedicated board test.

When inherited on RC, the driver admits normal RC register state and preserves the clock source across calendar sets and alarms. When inherited on crystal (which persists across watchdog resets), it operates in crystal mode.

## Vendor sequence and the diff of our code

Calendar and alarm sequences follow A733 User Manual V1.00 §9.1.7 and pinned `rtc-sunxi.c`.

| Operation | Vendor reference | SunstoneOS service (`apps/os/rtc.c`) |
| --- | --- | --- |
| Set calendar | Wait for busy bits (control bits 8 and 7) clear, write HMS, wait plus 2 ms settle, write DAY, wait plus 2 ms settle. | Same sequence in `a733_rtc_set_time` without holding locks during pauses, then performs a coherent double-read and verifies the result lies between the requested time and request plus elapsed time. |
| Clock source | Probe selects and gates the crystal immediately. | Calendar and alarm calls preserve the active source. RC mode requires expected control, status, prescaler, calibration, and RC-enable bits to remain unchanged. Crystal selection runs separately. |
| Alarm | Program day/time, enable alarm and IRQ, acknowledge in ISR. | Same driver logic. The ISR masks GIC interrupt ID 228 and wakes the owner task, which confirms masking, calls `a733_rtc_irq`, clears GIC pending state, restores saved alarm registers via `a733_rtc_finish` ([ownership check](../rtc-alarm-ownership.md)), and wakes all tasks in `ss_rtc_wait`. |

## Tasks share one alarm

Multiple tasks can wait on one alarm via `ss_rtc_wait` and inspect `ss_rtc_alarm` upon waking. A completed result persists until the next successful arm, close, or service fault. [`checks/os-rtc-fault-return.py`](../../checks/os-rtc-fault-return.py) verifies waiting workers across timeouts and faults.

`apps/rtc-alarm` preserves the calendar and arms successive 1-second and 3-second alarms. On the second alarm, a higher-priority worker and main block on the same core before interrupt arrival and verify identical interrupt timestamps (board 3-1 record `1797996425710240710-3e04142a`). The owner allows 8 s for a slow RC clock, while the test waits up to 9 s so `apps/rtc-alarm/host.py` distinguishes timely delivery from timeout.

## The board fits a 32.768 kHz crystal

Schematic V1.2 (sheet 8, `08_CORE1`) populates crystal `Y2` (32.768 kHz, 12 pF load, 20 ppm) across `X32KIN` (`W37`) and `X32KOUT` (`V37`) with 12 pF C0G capacitors `C151` and `C158`, and the device tree selects `CLK_OSC32K` as `losc`. Running on RC is therefore only the boot default (with about 16% rate error), whereas the crystal keeps the card boot-loop gate close to its 10-minute window. At startup, the owner calls `a733_rtc_select_crystal` if on RC and leaves RC active if the crystal fails health checks.

## Crystal selection: vendor sequence and the diff of our code

`a733_rtc_select_crystal` follows manual §§9.1.7.1–2 and `ccu-sun60iw2-rtc.c`, touching only offsets `+0x00` and `+0x04` while open on RC.

| Step | Vendor and manual | SunstoneOS service |
| --- | --- | --- |
| 1 | Set auto-switch (control bits 15:14 = `01`) and crystal gate (bit 4). | Writes both with key `0x16aa` and readback mask `0xc01f` (unchanged when already `0x401c`). |
| 2 | Poll oscillator health (status bit 2 clear). | Requires four consecutive healthy samples 3 µs apart within 1 s. |
| 3 | Select external source (control bits 1:0 = `01`). | Writes `control & 3 = 1` with key `0x16aa`. |
| 4 | Clear source-switch pending flag (status bit 1). | Writes clear only if pending bit is set. |
| 5 | Confirm settled (`control & 0x193 == 0x11`, `status & 7 == 1`). | Polls every 1 ms for up to 1 s. |
| Failure | Unspecified. | Restores entry control word, retains RC, and returns result 2 with health counters and registers. |

### Prediction and result for the board run

`apps/rtc-crystal` (about 31 s total budget, reporting progress every 0.5 s) opens on RC (control `0x401c`), times 5 RC seconds (expected 1.0–1.4 s each, around 1.19 s), switches to crystal (result 1, calendar delta 0–1 s), times 10 crystal seconds against the 24 MHz system counter (50 ppm target covering 20 ppm crystal, uncalibrated 24 MHz counter, and sub-10 ppm edge polling), and verifies calendar set, 3-second alarm, and readback.

On board 3-3 ([record `1794487178456460888-f92f1914`](../evidence/buses-rtc.jsonl)), the switch preserved calendar continuity and alarm operation, while the measured crystal rate differed from the 24 MHz counter by more than 50 ppm. Attributing that offset among the crystal, load capacitance, and 24 MHz reference requires an independent external timebase.
