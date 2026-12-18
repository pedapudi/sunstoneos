# Native A733 thermal monitoring

The OS thermal service (`apps/os/thermal.c`, a core service in every image)
drives the A733's five physical THS sensors directly on a single owner task,
using `apps/os/device-owner.h` for shared CCU updates and private THS register
access. Pure calibration, temperature conversion and board policy functions
live in `drivers/thermal/a733_thermal.c` (`include/a733_thermal.h`).
Physical temperature accuracy and interrupt delivery remain unqualified.

| Channel | Location |
| --- | --- |
| 0 | Cortex-A76 CPU cluster, CPUB |
| 1 | DDR |
| 2 | NPU |
| 3 | Cortex-A55 CPU cluster, CPUL |
| 4 | GPU |

The manual and A733-specific thermal driver agree on these five sensors. Device
tree thermal zones referring to channels 5–7 do not establish additional hardware.
No sensor pins or external thermometer are needed for register implementation.
An independent temperature reference is needed for physical accuracy checks.

## Calibration uses the A733-specific layout

The driver reads only the SID shadow words at `0x03006244`, `0x03006248` and
`0x0300624c`. Their lowest 72 bits contain six consecutive 12-bit fields: factory
temperature in tenths of a degree Celsius, followed by sensor codes 0–4.
The last word's upper 24 bits are ignored. Device-tree DVFS data begins at bit 8
of that word, consistent with the calibration boundary.

For raw code `r`, temperature in millidegrees Celsius is:

- `-62 × (r - 2822)` when `r > 1769`.
- `-59 × (r - 2835)` otherwise.

For factory temperature `f` in tenths of a degree, the calibration register value
is `2048 - trunc((100 × f - temperature(factory_code)) / -62)`.
Signed division truncates toward zero, as in the A733 reference implementation.
The result must fit twelve bits. Missing or erased factory fields, or an
unrepresentable result for any channel, refuse initialization before any writes.
No default correction is presented as calibrated temperature.

The formula jumps from 62.894 °C at code 1769 to 65.224 °C at code 1770.
This source-defined discontinuity is preserved. Alarm configuration therefore
accepts raw calibrated codes rather than inventing a smooth temperature inverse.
Lower codes represent hotter temperatures within each branch. Hot codes must be
below hysteresis codes; enabled critical thresholds must be no higher than hot
codes when both are configured. Policy must account for the conversion boundary.

The manual's calibration table at section 7.1.6 describes a single sensor at
SID offset `0x14`; it conflicts with the active A733-specific implementation.
The implemented packed layout comes from `sun60iw2_ths_calibrate`. The SID helper
and A733 U-Boot header independently establish the shadow offset `0x200`.
The manual corroborates the calibration fields for all five sensors,
but does not independently establish the A733 conversion coefficients.

## Resource ownership and real clock setup

The thermal owner leases `A733_CLOCK_THS` exclusively (controller, bus
gate/reset and interrupt) alongside shared `A733_CLOCK_FABRIC`, `A733_CLOCK_REF`
and `A733_CLOCK_OSC` (plus `A733_CLOCK_PERI0` when APB1 selects PERI0). Shared
CCU writes (`CCU+0xfc0` and `CCU+0xfe4`) go through `os_owner_update` under the
common register lock; private THS registers (`0x02522000`) use `os_owner_rd`
and `os_owner_wr` without the global lock.

Both the thermal service and GPADC (`apps/os/adc.c`) validate `CCU+0xfc0`
(`GPADC0_24M`, A733 manual section 4.1.6.170) through one shared predicate,
`a733_clock_gpadc24m_valid` in `include/a733_clock_reference.h`. It accepts
divider 1 with either `SYS_CLK24M` (mux 0, normalized through `PLL_REF`) or
direct DCXO (mux 1) when `XO_CTRL0` (`0x07090160`) reports a 24 MHz crystal.
When boot leaves `GPADC0_24M` gated off, the thermal service takes
`A733_CLOCK_GPADC24M` exclusively, programs the matching 24 MHz source and
enables bit 31 during startup, then calls `a733_clock_publish_stable` to
downgrade `A733_CLOCK_GPADC24M` to shared ownership so `ss_adc_open()` can
share it. When boot leaves `GPADC0_24M` already enabled on a valid 24 MHz
source, thermal leases it shared from the start and never writes `CCU+0xfc0`.
Direct 26/19.2 MHz DCXO, unsupported sources and divisors other than 1 are
refused.

Startup validates the oscillator, `PLL_REF`, selected APB1 parent and APB1
divider once before enabling the sensor block. When PERI0 is selected, its
integer factors (`a733_clock_peri0_valid`), software gates, No-Auto controls
and effective output status must match. Parent and APB1 registers remain
read-only. Startup enables `GPADC0_24M` (if cold) before releasing THS reset
and enabling its bus gate at `CCU+0xfe4`.

THS base is `0x02522000`. Startup refuses inherited enabled sensors or
interrupt controls. It programs the factory corrections, fixed acquisition
control `0x01df002f`, filter value 5 and period field 28. It clears stale
pending flags, installs configured alarm and critical thresholds, leaves
`THS_DATA_INTC` clear pending board qualification, and enables all five sensors
last. The A733 reference driver uses period 28; the manual's generic example
uses 58. Both use the same documented period field.

The platform must authenticate readable SID shadows, AVCC/ADC and digital supply
stability, Device mappings, register security permissions, remote-writer exclusion
and reviewed operation-specific recovery; in the OS that is the armed WDT0's
board reset. A software deadline cannot recover a stalled MMIO access.
No thermal PCK domain is described by the source. The board schematic labels for
analog supplies require physical revision/rail confirmation; this driver changes
no voltage, PCK policy or eFuse contents.

## Polling and deferred interrupt service

`ths_read` in `apps/os/thermal.c` runs on a 25 ms phase (or when GIC SPI 39,
INTID 71, wakes the task on an alarm or critical event). It reads data-ready
and alarm status directly without the global register lock, collects the latest
valid values and writes one only to observed pending bits. Zero data codes are
not published as valid measurements. Samples include a channel-valid mask,
raw codes, converted temperatures, event masks, sequence and observation time.
A sample can contain only events; callers check its channel-valid mask.

Data-ready status establishes a conversion since the preceding acknowledgement.
Channels are not sampled simultaneously, and overwritten conversions are not
counted. A conversion concurrent with acknowledgement can be coalesced; the
next update restores data-ready status. This API reports latest values and event
presence, without claiming complete event counts or exact acquisition timestamps.

The manual identifies GIC interrupt 71, equivalent to SPI 39. It lists UART0 as
interrupt 34 while the device tree uses SPI 2, corroborating the numbering.
The native adapter does not configure GIC security, routing, masking or EOI.
The platform must reserve and mask that interrupt before setup, bind an actual
ISR/deferred service, and then use the existing GIC primitives to enable it.
The service runs in task context under the common register mutex.

An acknowledged status bit can reassert immediately. W1C success does not prove
that the interrupt line is inactive. Alarm and critical-temperature events are
reported in each sample. The fixed board policy described below acts on the
converted readings, not on these events.

## A fixed board policy throttles and stops work

`a733_thermal_policy_update` runs in the owner task after every THS read. It
keeps the latest valid reading of each channel and publishes one of three
levels:

- **Normal.** No trip is active and every channel has a recent reading.
- **Throttle.** A channel has reached its passive trip and has not yet cooled
  below the trip minus its hysteresis, or a channel has had no valid reading
  for more than 1 s. Consumers reduce load but keep making progress, so a
  watchdog that is fed on progress keeps being fed. A workload scheduler would,
  for example, run one worker instead of two.
- **Critical.** A channel has reached its critical trip, a channel has had no
  valid reading for more than 5 s, or supervision has failed. Supervision fails
  when the controller returns a result other than a sample, `AGAIN` or `BUSY`,
  when a sample repeats an earlier sequence number or carries an impossible
  time, or when the supplied time moves backward. The consumer stops admitting
  work and requests a stop of the OS or board power-off. The level is terminal
  until power removal.

| Channel | Passive trip | Hysteresis | Critical trip |
| --- | --- | --- | --- |
| 0, CPUB | 90 °C | 2 °C | 110 °C |
| 1, DDR | 85 °C | 2 °C | 110 °C |
| 2, NPU | none | none | 110 °C |
| 3, CPUL | 90 °C | 2 °C | 110 °C |
| 4, GPU | 90 °C | 3.304 °C | 110 °C |

The trips come from the `thermal-zones` node of the pinned `sun60iw2p1.dtsi`,
except the DDR passive trip. Each CPU and GPU zone there has two passive
trips. The second one is bound to a CPU or GPU cooling device and is the
policy's passive trip. The first, at 70 °C for the CPUs (55 °C for CPUB in the
board device tree) and 60 °C for the GPU, only starts fans and power
accounting, which this board does not use. The GPU stays throttled until its
reading falls below 86.696 °C. The 3.304 °C band spans 56 of the 59 m°C sensor
codes around the passive trip. It covers the largest observed single-sample
reversal, 3.286 °C, from 3,591 valid readings in 187 normally returned runs.
Those readings span 30.566 to 43.276 °C at roughly 125 ms intervals. Behavior
near 90 °C at the owner's 25 ms sampling interval remains unmeasured.
[Run with the largest reversal](evidence/storage.jsonl)

The OS image uses the table above. A test image may lower the CPU critical
trip with the build definition `SUNSTONE_THERMAL_TEST_CRITICAL_MC`
(`apps/os/thermal.c`, `a733_thermal_policy_cpu_limit`) and can never raise it
above the vendor's 110 °C; the default, 0, keeps the vendor trip. A trip below
the 90 °C passive trip ends the run at CRITICAL before throttling could cool
the chip, so only test images set one.

With the vendor trips, six cores computing at the top points (CPU-L, CPU-B and
DSU at 1794, 2002 and 1274 MHz) for 608 s on the bare board on port 3-1 reached
65.2 °C and no trip acted. The warmer CPU channel rose from 38.7 °C to 50 °C
in 2.3 s and to 55 °C in 15 s, then crept up by about 1 °C a minute and
flattened: 60.8 °C at 120 s, 62.9 °C at 300 s and 65.0 °C at 600 s. DDR peaked
at 60.8 °C. The run never came within 25 °C of the passive trip, so the throttle
path at 90 °C remains measured only with the 44 °C fixture trip. Board queue
entry `1797210438139215892-8153d0fa`, image `apps/thermal-perf`, 2026-12-13.

The zones that refer to sensors 5–7 describe no hardware and are
omitted. The 1 s staleness bound equals the zones' 1000 ms polling delay. The
5 s bound limits how long throttled work continues without temperature data.

The vendor DDR zone has only the 110 °C critical trip. The board adds a
passive trip at 85 °C because JEDEC specifies LPDDR5 standard refresh up to
85 °C die temperature, and no decoded boot0 setting shows derated or
temperature-driven refresh. The input is the SoC's THS DDR channel, which
measures near the memory controller and has an unknown offset from the DRAM
die. A passive crossing on CPU or GPU selects the intermediate clock points
for a managed bin-4 chip. The active channel's temperature reaching halfway
from its passive to its effective critical trip selects the lower points. The
midpoint leaves half of the interval for further cooling. A DDR crossing or
stale reading selects the lower points immediately. The lower stage stays
latched until every passive trip and stale condition clears.
[Clock transitions](cpu-clock.md#the-thermal-policy-selects-operating-points)

Every trip lies in the code ≤ 1769 branch of the conversion formula, where
temperature decreases strictly as the code increases. For example, code 1309
converts to 90.034 °C, code 1394 to 85.019 °C and code 970 to 110.035 °C. The
discontinuity at code 1769 therefore cannot reorder a reading relative to a
trip. The hardware alarm and critical thresholds are separate raw codes in each
configuration. The thermal application requires all five alarm and critical
interrupts, while the returning client disables them, so the policy cannot
depend on either setting.

Other tasks and cores read the level with `a733_thermal_policy_level`, and
the channels that have had at least one valid reading with
`a733_thermal_policy_seen`. Each update publishes the channels after the
level, so a task that reads the channels and then the level sees at least the
level that those readings produced. The owner's `notify` callback runs once
for each level change, after both are published. Its result is
ignored for normal and throttle. For critical, the callback returns 1 after it
has refused new work and issued its stop request. A return of 0 repeats the
request at the next update. Any other value records an uncertain outcome, and
the policy does not repeat the request. The policy object keeps the channel
masks that caused the critical level for reporting. The policy changes no
clock, voltage, power or controller state itself. The
[CPU clock driver](cpu-clock.md#the-thermal-policy-selects-operating-points)
reads its level and channels: it raises a cluster only after that cluster's
sensor has a valid reading and the level is NORMAL, lowers raised clusters to
1014 MHz under THROTTLE, and refuses every transition at CRITICAL. No image
connects the two yet. Any physical CPU PLL or voltage increase still requires
this policy to run on a qualified controller first.

## A fault ends the sensor's service

After a failed startup, read or stop check, `ths_contain` in `apps/os/thermal.c`
gates the THS bus clock and asserts THS reset (`CCU+0xfe4`), and closes
`GPADC0_24M` (`CCU+0xfc0` bit 31) only if the thermal owner still holds
`A733_CLOCK_GPADC24M` exclusively (before `a733_clock_publish_stable`); once
shared, `GPADC0_24M` stays enabled for GPADC. Retaining the THS clock token
sets `no_temperature` in the clock registry without poisoning other devices.

The OS then runs on without temperature readings. The clock registry refuses
every clock rise (`a733_clock_rise`), the NPU is cancelled, and the CPU clocks
return to their boot points (`returning_to_boot` in `apps/os/cpu.c`), because
nothing could lower them when the die gets hot. The thermal task carries out
that return before it ends. The service starts again only with the OS.

The policy acts on readings whose physical accuracy is not yet qualified.

## References and focused validation

Primary code is the [A733-specific thermal driver](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/thermal/sunxi_thermal.c),
with its SID helper, board device tree and CCU definitions at the same revision.
The inspected [mainline thermal driver](https://github.com/torvalds/linux/blob/master/drivers/thermal/sun8i_thermal.c)
contains no A733-specific compatible or calibration routine.

The A733 User Manual V1.00, chapter 7 and CCU sections 4.1.6.170–172, specifies
controller registers and interrupt semantics. Its pinned PDF SHA-256 is
`cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`.
Downloaded thermal and SID sources remain outside Git under
`~/.cache/sunstoneos/sources/thermal/`, with URLs and SHA-256 hashes in `sources.json`.

The focused check compares every nonzero twelve-bit temperature code with the
pinned conversion constants, validates packed calibration and decodes the
modeled startup trace. The host model exercises cold/shared clock admission,
five-channel and event-only reads, zero samples, invalid trim, preserved adjacent
fields, inherited activity refusal, uncertain writes and retained deadline faults.
AArch64 compilation covers the new controller and native adapter. These checks
establish software behavior. Physical accuracy and interrupt delivery require
separate board qualification.

The recorded batch passed AddressSanitizer/UndefinedBehaviorSanitizer, the
pinned-source comparison and AArch64 compilation. Controller and adapter objects
contain 8,748 bytes of text/read-only data and no static writable data. The largest
direct stack frame is 240 bytes in initialization; nested calls and callbacks
have additional stack requirements. Exact inputs, commands, logs and artifacts
are under `~/.cache/sunstoneos/evidence/thermal-20261016/batch1/`.

Token failure and transient registry contention during mutex acquisition, for
both startup and sampling, passed in four host cases under sanitizers; the
changed core compiles for AArch64. No retained check repeats them (see
[the evidence file](evidence/thermal.jsonl)).

The policy check at `checks/thermal-policy.c` drives the policy from the
actual controller through modeled MMIO. It covers each passive trip and its
hysteresis, channels without a passive trip, alarm and critical events that do
not change the level. It also covers a stale channel and its recovery, a channel with no reading
for 5 s, a critical trip, repeated and uncertain stop requests, a controller
failure, replayed samples and backward time. A modeled consumer runs one worker
while throttled and records continuing progress. The check also requires the
published channels to match the policy's own before each notification,
including a first reading that throttles. The check passes with
AddressSanitizer and UndefinedBehaviorSanitizer. The existing controller,
lease-wait, clock-reference and configured-stop checks also pass with the
policy code present. For the DDR channel the policy check requires no
THROTTLE at code 1395 (84.96 °C) and THROTTLE at code 1394 (85.02 °C), holds
it at code 1428 (83.01 °C), releases it at code 1429 (82.95 °C) and reaches
CRITICAL at code 970 while throttled. The DDR trip adds 68 bytes of text to
`a733_thermal.c` (10,408 to 10,476 bytes), 68 bytes to the thermal image and
64 bytes to the OS image; the monitor image, which links no policy, is
unchanged.

## Detected reference-clock compatibility has focused evidence

The changed actual-driver paths ran with accepted callback fixtures and ASan/UBSan
in a host run that covered 24/26/19.2 MHz clock startup, normalized adoption,
preserved direct 24 MHz adoption, and PERI0 reserved bit 24. It also covered retained refusal of
wrong ratios, lock loss, unstable/disabled oscillator, mismatched APB1 and raw
non-24 MHz GPADC input. It has no retained check. Cold configuration preserves
unrelated fields; adoption performs no GPADC writes. PLL and APB1 registers
remain read-only.

The second board's preserved `OSC=0x983fb0f7` and `REF=0xf8675f00` decode 26 MHz
with N=96 and M=104, producing normalized 24 MHz. A frozen thermal image built
before the normalized adoption refuses this clock profile. The run and exact
inputs are recorded in [the evidence file](evidence/thermal.jsonl). These
register observations do not establish clock ownership or physical acquisition.
