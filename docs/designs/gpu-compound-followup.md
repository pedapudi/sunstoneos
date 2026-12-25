# Complete a retained GPU return claim and admit stopped thermal state

The compound continuation with a GPU return is implemented and host-tested. The
continuation helper lives in the external Mimus checkout
(`sunstoneos/apps/os/cpu-return-followup.py`, functions `authority` and
`gpu_returned`), while SunstoneOS provides the GPU retirement decoder
[apps/os/gpu-return.py](../../apps/os/gpu-return.py) and the thermal stop
routine `a733_thermal_stop` in
[drivers/thermal/a733_thermal.c](../../drivers/thermal/a733_thermal.c). The
frozen returning GPU Executable and Linkable Format (ELF) image keeps SHA-256
`6d28a8340c08ba4a3d07eb46a6cd578cb8b8a72f9102c43052e31690f8c89c66`. Physical
board execution of this compound continuation remains open.

## Binding the GPU return to the compound continuation

The compound host accepts only a completed retained CPU return, its exact
successor Boot ROM identity, and one preapproved claim. It decodes CPU
retirement and, for a reviewed GPU profile, GPU retirement independently. The
continuation provides transcript parity, cache and survey helpers, strict CPU
rail-helper capture, and the final proof under that claim. It explicitly
retires the helper's private 18 MiB RAM region without claiming those bytes
were restored.

A compound review adds one `gpu_return` member binding the linked GPU
configuration, the frozen normal-return review hash, and the fixed capture path
`gpu-retirement.bin`. The linked configuration holds the 64-byte retirement
report address together with the write-back and uncached pool bounds. The
GPU-aware CPU host validator must accept the frozen bundle and its GPU
retirement review before the continuation accepts the opt-in. CPU-only reviews
keep their existing admission and receipt checks and reject any `gpu_return`
field.

Before issuing any USB transport request, the continuation reads the copied GPU
retirement record, verifies its SHA-256 against the retained receipt, and calls
`decode` in `apps/os/gpu-return.py` with the exact boot epoch and generation.
The decoded GPU result must match the receipt's GPU summary alongside the
decoded CPU report. A valid record proves acknowledged firmware `OFF`, retired
queues, hardware reset and isolation, GPU resource-token release, completed
Power Management Integrated Circuit (PMIC) sample retirement, and a suspended
GPU worker task in the reviewed native producer. Common-context cleanup command
106 is absent from that producer. Backing memory stays owned through `OFF` and
the returning host's RAM restoration.

The local write-back and uncached pools must match the linked configuration and
lie inside the restored reservation `0x41000000` through `0x42200000`, covered
by the original return's backup extents. The CPU rail helper then overwrites
that private reservation under its unchanged strict return, supply, and
readback checks. A successful continuation records the GPU proof, grants no
unrelated device access, and makes no claim that regulator DCDC4 was restored
from 960 mV.

## Stopped thermal state at the next entry

`a733_thermal_stop` (`drivers/thermal/a733_thermal.c`) disables all five
thermal sensors and the local alarm and critical interrupt enables, reads the
registers back, and leaves the General-Purpose Analog-to-Digital Converter
(GPADC) clock and Thermal Sensor (THS) gate and reset bits enabled. The CPU
return path masks Interrupt ID (INTID) 71, observes the `STOPPED` result before
publishing completion, and restores saved Generic Interrupt Controller (GIC)
fields at exit. An in-progress analog conversion can finish after sensor
disable, while no Direct Memory Access (DMA) path exists and masked local
interrupts cannot write memory.

The next boot entry uses enabled-clock mode. At thermal startup, the OS reads
the GPADC clock register and sets `configure_adc_clock` to zero when that clock
is already enabled (`a733_thermal_clock_fields`,
`drivers/thermal/a733_thermal.c`). Cold-clock mode (`clocks(p, 0)`) requires
the GPADC enable bit to be clear when `configure_adc_clock=1`, so it does not
apply after a stopped predecessor. With `configure_adc_clock=0`, the driver
accepts an already-enabled 24 MHz GPADC source and divider, verifies that THS
sensor, shutdown, and interrupt enables are all zero, programs calibration and
filter settings, clears stale pending status, and enables the sensors last. Its
masked Clock Control Unit (CCU) updates avoid pulsing reset while the gate and
reset bits are already set. Because `construct` in `apps/os/thermal.c` already
acquires shared stable GPADC ownership and exclusive THS ownership for this
mode, the next GPU image needs no rebuild.

The CPU rail helper (`thermal_start` in `apps/board-bundles-power/cpu-opp-step.c`)
operates the thermal block between CPU return and the next entry. It checks the
GPADC enable bit, selects enabled-clock mode when set, acquires its own THS and
GPADC lease, runs the reviewed CPU rail plan, and calls `thermal_stop` before
printing `COMPLETE`. Its alarm and critical masks stay zero, and its
acquisition, period, filter, and Security ID (SID) calibration values match the
OS driver. The helper is therefore the last stopped thermal predecessor, and
the next owner reconstructs its own driver state and lease ledger while
inheriting only the register values.

A stopped-predecessor packet accompanies the thermal entry evidence and binds
five items.

- **Prior return receipts.** The original CPU-return receipt and the helper's
  strict kernel receipt carrying hashes, board and port identities, original
  and returned Boot ROM identities, and the retained claim. RAM-continuity
  checks validate these raw receipts directly.
- **Helper artifact and readbacks.** The exact helper image, binary, manifest,
  source closure, `COMPLETE` line, boot clock, DCDC3 and DCDC5 voltage
  readbacks, and final thermal `STOPPED` call, retiring the private reservation
  with no preserved-byte claim.
- **Intervening code closure.** The source closure of every executable running
  between the helper's `STOP` and the next entry, including ROM and SRAM
  helpers, proving no other writer touches THS, GPADC, clock, or interrupt
  registers.
- **Next GPU image binding.** The frozen GPU image, boot epoch and generation,
  thermal calibration and configuration, `configure_adc_clock=0`, and stable
  enabled GPADC ownership confirming no surviving active thermal owner.
- **Observed stop-to-enable interval.** The elapsed time between the helper's
  validated return and the next sensor enable if relied upon, because existing
  helper receipts record no monotonic stop timestamp.

At startup, the thermal driver rechecks the oscillator, reference, Advanced
Peripheral Bus (APB), and GPADC source and divider, requires all sensor, data,
critical, and alarm enables to read zero before programming, and verifies
enabled THS clocks after startup. Although its masked updates perform no CCU
writes on the reviewed retained state, startup can enable a missing THS gate or
reset bit, so the evidence packet must not claim pre-start refusal of every
altered THS clock word.

Disabling sensors does not guarantee analog drain. An in-flight conversion can
finish after disable and leave stale pending flags or filter history.
Therefore `startup` recalibrates from the same SID words, rewrites identical
acquisition, period, and filter settings, and clears all four pending registers
(write 1 to clear) before enabling sensors. The native entry guard requires
fresh, valid `NORMAL` thermal observations before enabling CPU performance
boosts or GPU workloads. Hardware conversions carry no generation tag, so
physical warm thermal adoption remains unqualified. The manual's thermal timing
parameters appear in evidence record `gpu-compound-followup-thermal-timing`.

The source packet is saved as `stopped-predecessor.json` beside the focused
host check results. Its source hashes and manual sections are concrete, while
its physical receipt, successor, and elapsed-time bindings remain empty until a
board run fills them, so it cannot serve as a runnable entry authority.

## Cost

This continuation adds no native code changes, scheduler tasks, hardware
resets, or bus transactions. On the host, GPU continuation adds one 64-byte
record read, SHA-256 check, and decode per readiness check plus bounded
comparisons against the loaded geometry and review. Backup coverage checks scan
the small extent list without allocating device memory.

## Qualified figures

Host check results are recorded in
[gpu-compound-followup.jsonl](../evidence/gpu-compound-followup.jsonl).

| Figure | Value | Record |
| --- | --- | --- |
| Focused host cases with the actual GPU-aware bundle validator and native producer records | 20 pass | `gpu-compound-followup-software` |
| Unsafe thermal predecessor variants refused before writes | 9 | `gpu-compound-followup-software` |

## Open work

1. Run the compound continuation on physical hardware with a retained GPU
   return, a real board receipt, and a real clock authority, replacing the
   nominal modeled clock authority used in host tests.
2. Measure the stop-to-start elapsed time and any residual analog drain or
   filter flush behavior after `a733_thermal_stop`, then populate the packet's
   receipt, successor, and elapsed-time bindings.
