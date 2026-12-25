# Experimental GPU traffic measurement through NSI

This optional diagnostic
([drivers/gpu/a733_gpu_nsi_pmu.c](../../drivers/gpu/a733_gpu_nsi_pmu.c),
[include/a733_gpu_nsi_pmu.h](../../include/a733_gpu_nsi_pmu.h),
[apps/os/gpu-timing.c](../../apps/os/gpu-timing.c)) is implemented and
host-tested behind `-DSUNSTONE_GPU_NSI_PMU=ON`. Physical board calibration is
still open, so hardware update semantics must be confirmed on the board before
using its readings to attribute per-job traffic.

The diagnostic reads Performance Monitoring Unit (PMU) counters for the GPU's
master port (Input Agent 6, `IA6`) in the A733 Network System Interconnect
(NSI). Those counters observe memory traffic leaving the GPU after its
on-chip caches. They include firmware, page-table walk, and command-stream
fetches alongside shader reads and writes, and they do not measure DRAM pin
transactions directly.

## Register identities and units

The pinned A733 device tree (`sun60iw2p1.dtsi:1470–1517`) assigns GPU master
ID 6 to NSI base `0x02020000`, specifies 16 bytes per data-counter increment,
and binds master 6 to the NSI clock (`master_clks`). Register offsets match
`sunxi-nsi.h:377–385` evaluated at master 6.

| GPU master register | Offset from `0x02020000` | Access |
| --- | ---: | --- |
| `A733_NSI_ENABLE` (counter enable) | `0x0cc0` | 32-bit read/write, bit 0 |
| `A733_NSI_CLEAR` (counter clear) | `0x0cc4` | 32-bit read/write, bit 0 |
| `A733_NSI_CYCLE` (measurement period) | `0x0cc8` | 32-bit read/write |
| `A733_NSI_READ` (read data count) | `0x0cd4` | 32-bit read |
| `A733_NSI_WRITE` (write data count) | `0x0cd8` | 32-bit read |

The vendor period helper sets the cycle register, disables, clears, and enables
the counters, and waits 10 µs (240 ticks of the 24 MHz counter). That 10 µs
wait matches the vendor sequence without establishing a documented hardware
clear latency. Pinned URLs, SHA-256 digests, and licenses are recorded in
[gpu-nsi-sources.json](../vendor-firmware/gpu-nsi-sources.json).

## Ownership and bounded access

Enabling `-DSUNSTONE_GPU_NSI_PMU=ON` requires `-DSUNSTONE_GPU_TIMING=ON`, and
both options default to `OFF`. CMake also forbids combining
`SUNSTONE_GPU_NSI_PMU=ON` with `SUNSTONE_ACCEL_NSI_COUNTERS=ON` because both
control the port-6 counter bank (`cmake/sunstone-os-core.cmake`). When off,
the diagnostic code is omitted completely.

- The diagnostic runs on the GPU worker while the GPU service is active. It
  uses 32-bit memory-mapped I/O (MMIO) with `DSB SY` barriers on checked Device
  mappings and touches only master 6's counter controls plus read-only clock
  registers. It never modifies clocks, resets, Quality of Service (QoS),
  bandwidth limits, or other interconnect masters.
- If bit 0 of `A733_NSI_ENABLE` is already set on entry, `a733_gpu_nsi_begin`
  returns `A733_NSI_BUSY` without writing any register. Otherwise it saves the
  inherited enable and cycle words, records the initial counts, and claims
  exclusive ownership until cleanup.
- The cycle period is programmed to `UINT32_MAX`. `a733_gpu_nsi_hz` decodes
  integer-mode `SYS24`, `PERI0`, and `DEPLL3X` parents (manual sections
  4.1.6.61 and 4.1.6.74), requiring a stable 24 MHz reference, an enabled
  non-reset NSI clock with no dynamic scaling or pending update, and a rate at
  most 700 MHz (keeping the maximum period above 6 s). `DDRPLL` and
  spread-spectrum `DE` configurations fail cleanly with `A733_NSI_CLOCK`
  without counter writes. Pinned `boot0` selects `PERI0_600M` with divider 0
  ([gpu-nsi-clock.json](../vendor-firmware/data/gpu-nsi-clock.json)).
- End-of-job checks verify that the period did not expire (`A733_NSI_PERIOD_EXPIRED`),
  that raw counts did not decrease (`A733_NSI_NONMONOTONIC`), and that all
  clock registers stayed identical at start and end (`A733_NSI_CLOCK`).
- Cleanup disables counting and restores the saved enable and cycle registers
  with readback. Any cleanup error latches `p->failed` to block later writes
  without failing the GPU job or GPU shutdown.

## Observations

Each job captures six `(read, write)` count pairs in
`struct a733_gpu_nsi_record` (`include/a733_gpu_nsi_pmu.h`, embedded inside
`include/gpu_queue_timing.h`): inherited (`0`), after initial 10 µs idle
settle (`1`), after kick (`2`), live at completion (`3`), immediately after
disable (`4`), and after a second 10 µs disabled settle (`5`). Status
`A733_NSI_SAMPLED` records only that the software sequence completed. If
`A733_NSI_CLEAR` bit 0 stays set after 10 µs, the record stores
`A733_NSI_CLEAR_PENDING` while still capturing all six phases.

Once physical calibration confirms live counting, traffic bytes equal `16`
times the counter delta in 64-bit arithmetic for eligible intervals. Host
models check the software sequence, busy refusal, clock decoding, restoration,
and invalid-sample status codes under modeled immediate-clear live counting.

## GPU firmware performance counters

The PowerVR open-firmware interface also exposes `HWPerf` commands (IDs 201,
203, 217, 218, and 220, distinct from proprietary DDK IDs 300–304), which
SunstoneOS leaves disabled at startup. Published headers list generic SLC read
and write stall counters without documenting a proven BXM-4-64 DRAM-byte or
cache-miss event selector.

## Open work

1. Run one physical board calibration pairing an idle control with known GPU
   traffic under a non-expiring period to test the five hypotheses in
   [gpu-nsi-traffic.jsonl](../evidence/gpu-nsi-traffic.jsonl)
   (`gpu-nsi-traffic-calibration`): useful mid-period readouts, reproducible
   clear/settle behavior, monotonic growth above idle control, consistent
   post-disable readouts, and clean register restoration with stable clocks.
2. Identify a documented BXM-4-64 `HWPerf` event selector for DRAM bytes or
   cache misses if per-shader attribution is needed.
