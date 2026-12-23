# RTC calendar and alarm while running from the internal RC oscillator

The board demonstrated the RC calendar, alarm, read after the alarm and
retention across a supervised return to ROM. A separate board run selected
the crystal with calendar continuity. The OS attempts that selection at startup
when the crystal is healthy. Selection at cold startup still needs a board
test that starts on RC.
[RTC board records](../evidence/buses-rtc.jsonl)

For an inherited RC source, the driver admits the normal RC register state
and leaves the clock source intact while setting the calendar or arming an
alarm. With the external oscillator selected, the driver uses the crystal
mode. The source persists across watchdog resets, so the OS checks what
the RTC actually holds before attempting selection.

## Vendor sequence and the diff of our code

The pinned `rtc-sunxi.c` settime and alarm paths and the manual (section 9.1.7) give the sequence.

| Step | Vendor | Service |
| --- | --- | --- |
| Set time | Wait until the calendar-write busy bits (control bits 8 and 7) clear, write the time register, wait, write the day register, wait; each wait ends with a 2 ms settle. | `a733_rtc_set_time` does the same: HMS, then DAY, each with the busy wait and the settle, through a pause that holds no lock. It then reads the calendar coherently and requires it to be neither before the request nor later than the request plus the elapsed time. |
| Source | The vendor probe selects and gates the oscillator. | Calendar and alarm calls preserve the source. The RC mode accepts the inherited normal-RC state only if control, status, prescaler, calibration and the RC-enable bit are as observed and stay stable for the life of the open. Crystal selection uses the separate sequence below. |
| Alarm | Program the alarm day and time, enable the alarm and its interrupt; in the handler read the status, clear the enable, write the status to acknowledge. | The same in the driver. The handler of the OS only masks INTID 228 and wakes the owner task, which confirms the line masked, calls `a733_rtc_irq`, clears the distributor pending state, restores the saved alarm registers (`a733_rtc_finish`) and wakes all tasks in `ss_rtc_wait`. |

The service reads the calendar through the driver's coherent read (two matching reads of the day and time registers).

## Tasks share one alarm

A worker can wait for an alarm armed by another task. After each wake,
check `ss_rtc_alarm`. A completed result stays available until a successful
arm, close or service fault. Coordinate those operations with readers
that need the result. The [RTC host check](../../checks/os-rtc-fault-return.py)
exercises a worker waiting through a timeout and a service fault.

The [alarm application](../../apps/rtc-alarm/main.c) keeps the retained
calendar and arms successive alarms for one and three RTC seconds.
On the second alarm, a higher-priority worker and the main task wait on
the same core. Both must enter their last wait before the interrupt and
read the same interrupt timestamp after completion. The owner allows
eight seconds for a slow RC clock. The application waits up to nine
seconds so the [decoder](../../apps/rtc-alarm/host.py) can distinguish
delivery within eight seconds from a result collected at timeout.

## The board fits a 32.768 kHz crystal

The V1.2 schematic, sheet 8 ("08_CORE1"), connects crystal Y2 (32.768 kHz, 12 pF load, 20 ppm) between the SoC pins X32KIN (W37) and X32KOUT (V37), with 12 pF C0G capacitors C151 and C158. The pinned device tree feeds the RTC and the other blocks from `rtc_ccu` `CLK_OSC32K` as the low-speed clock (`losc`). The board therefore fits the crystal, and the RC source it runs from is the boot default, not a board limitation. A crystal source would give 20 ppm instead of the measured error of about 16%.

The driver follows the manual's section 9.1.7 sequence in
`a733_rtc_select_crystal`. The owner calls it at OS startup if the source
is RC, then closes the device. The card boot-loop gate counts RTC seconds,
so using the crystal keeps its window close to the intended ten minutes.
An unhealthy crystal leaves the RC selected.

## Crystal selection: vendor sequence and the diff of our code

The manual (section 9.1.7.1 and 9.1.7.2) and `ccu-sun60iw2-rtc.c` define the sequence. `a733_rtc_select_crystal` applies it to an instance that is already open on the RC.

| Step | Vendor and manual | Service |
| --- | --- | --- |
| 1 | Auto-switch field (control bits 15:14) = 01 and the crystal gate (bit 4) set. | Both written with the key `0x16aa`, each with a readback of mask `0xc01f`. The board already holds both (control 0x401c), so the values do not change. |
| 2 | The vendor polls the oscillator status; the manual defines health as status bit 2 clear. | Four consecutive samples with bit 2 clear, 3 us apart, within 1 s. |
| 3 | Select the external source (bits 1:0 = 01). | `control & 3 = 1`, written with the key. |
| 4 | Clear the source-switch pending bit (status bit 1). | Written only if set. |
| 5 | Settle: `control & 0x193 == 0x11` and `status & 7 == 1`. | Polled at 1 ms for at most 1 s. |
| Not healthy or not settled | Not specified. | The control word is written back to its value on entry, the RC stays selected, and the record carries the samples, the longest healthy run and both control and status words (result 2). |

The service writes only `+0x00` and `+0x04`, and only while the owner runs the selection.

### Prediction for the board run

`apps/rtc-crystal` opens on the RC, times five RTC seconds, selects the crystal, and times ten RTC seconds, then repeats the calendar set, three-second alarm and read.

- The open reports source 2 (control 0x401c); five RC seconds take 1.0 to 1.4 s each (about 1.19 s).
- The selection ends with result 1: control & 0x193 == 0x11, status & 7 == 1, a healthy run of 4 samples. It issues two key writes for the gate fields, one source write, and a status write only if the pending bit is set.
- The calendar read before and after the switch differs by 0 or 1 s.
- Ten RTC seconds on the crystal take 10.000000 s of system counter time within 50 ppm. Resolution: each edge is found by 20 us sleeps plus wake and read latency, under 50 us per edge, so the difference of the two edges is known to under 100 us, 10 ppm over ten seconds. The reference is the 24 MHz system counter, not a calibrated standard, so the 50 ppm allows for its own tolerance and for the crystal's 20 ppm.
- If the crystal fails to start, the record shows result 2 with the health bits, and the RTC stays on the RC.

Allow about 31 seconds, including nine seconds for startup and the
CPU clock, seven for the RC measurement, eleven for the crystal
measurement and four for the alarm. The main task registers a deadline
for each synchronous call. It reports progress every 0.5 s while
waiting for the alarm.

### Result

The measured rate differed from the system counter by more than the
fixture's target. An independent timebase is needed to attribute the
difference among the crystal, its load capacitance and the counter's
reference. [Crystal switch record `1794487178456460888-f92f1914`](../evidence/buses-rtc.jsonl)
