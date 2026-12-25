# GPU operating-point changes in the OS

The OS can switch GPU operating points between compute batches inside a single
live firmware session without restarting the GPU firmware.
[Board evidence](../evidence/gpu.jsonl) covers one round trip from 1008 MHz at
960 mV down to 600 MHz at 800 mV and back on port 3-3 with the NPU stopped.
Switching under mixed GPU and NPU load, fault recovery during a switch, and
analog rail settling measurements remain open.

The GPU connects to the OS performance-mode owner and the thermal owner. The
default operating point is 1008 MHz at 960 mV (`A733_GPU_CORE_HZ`,
`A733_GPU_SUPPLY_UV`) and the optional low point is 600 MHz at 800 mV
(`A733_GPU_LOW_HZ`, `A733_GPU_LOW_UV`), both taken from the vendor `vfdefault`
table in [include/a733_gpu_opp.h](../../include/a733_gpu_opp.h). CPU, GPU, and
NPU each retain their own device state while sharing the platform clock and
Power Management Integrated Circuit (PMIC) providers. Firmware stays active
throughout a normal operating-point change, and a software timeout never proves
GPU idle or authorizes buffer reuse.

## Effective reference and required behavior

The Dynamic Voltage and Frequency Scaling (DVFS) reference is pinned board
kernel `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, whose BXM Driver Development
Kit (DDK) enables `SUPPORT_LINUX_DVFS` (`sysconfig.c:356–369` selecting
`SetFrequency`, `SetVoltage`, and `bIdleReq = IMG_TRUE`). The
[devfreq target](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/modules/gpu/img-bxm/linux/rogue_km/services/server/env/linux/pvr_dvfs_device.c#L97)
(SHA-256 `1f32114c38a92aa8c14de9f7e63a83e601911c9938a75f65b803b44bda4fb420`,
MIT OR GPL-2.0-only) is cached under
`~/.cache/sunstoneos/sources/gpu-performance-2ac08e8c/` and serves solely as a
host design reference. See [performance-modes.md](performance-modes.md) for the
OS-wide operating-point architecture.

| Reference location | Required native behavior |
| --- | --- |
| `pvr_dvfs_device.c:97–181`, `power.c:1313–1420` | Keep one power owner across acknowledged idle, voltage and clock changes, firmware clock notification, and idle cancellation |
| `rgxpower.c:1519–1670` | Clear power sync, send `FORCE_IDLE`, require fresh sync `1` and `FORCED_IDLE` state, then require fresh sync `1` for `CANCEL_FORCED_IDLE` |
| `sunxi_platform.c:405–485`, `ccu-sun60iw2.c:1020–1043` | Use `PLL_GPU0` above 800 MHz, and select `PERI0` 600 MHz (mux selector 2, divider 1) for 600 MHz while keeping `PLL_GPU0` enabled |
| `rgxpower.c:1160–1215`, `rgxtimecorr.c:275–338` | Publish runtime clock frequency and a new timer-correlation record before `CORECLKSPEEDCHANGE` and idle cancellation |
| `axp2101-regulator.c:383–408`, `sunxiSetVoltage` | Wait at least 1,200 µs after a 160 mV voltage step before dependent operations |

Command IDs and layouts follow the open-firmware ABI in `pvr_rogue_fwif.h`,
where `POW` is 107 and `CORECLKSPEEDCHANGE` is 204 (DDK IDs differ and inform
only transition order). `core_clock_speed` lies at byte 12 of the runtime
configuration page. The utilization allocation starts with a 256-entry ring of
40-byte timer-correlation records followed by a 32-bit sequence word at offset
10240. Each record holds host nanoseconds, monotonic nanoseconds, the 48-bit
GPU hardware timer (`RGX_CR_TIMER` at `+0x160`, reread once if bit 31 differs
from bit 63 as in `RGXReadHWTimerReg`), the conversion factor
`(256000000 << 20) / (rate_hz / 1000)`, the frequency in Hz, and a reserved
word. `a733_gpu_memory_clock` writes the complete record and executes `DSB SY`
before advancing the sequence word. Register readbacks verify programmed clock
and voltage selectors without measuring physical frequency or analog rail
settling directly.

## One owner from admission through completion

- Performance-enabled OS images acquire an exclusive DCDC4 PMIC lease under
  `OS_GPU_FIRMWARE_OWNER` before the first GPU power-on, after the power-domain
  owner's initial shared DCDC2/DCDC4 verification pass completes and releases
  its token.
- The GPU platform (`drivers/gpu/a733_gpu_platform.c`) is the sole DCDC4
  writer and retains its exclusive lease across healthy close, reopen, and
  faults. CPU-only performance readbacks query GPU voltage through this owner
  to avoid deadlocking on a second DCDC4 token. DCDC4 writes are restricted to
  the 1008 MHz speed-bin voltages (`860–960 mV`) and the 800 mV low point.
- Before switching to 600 MHz, the GPU holds a stable `PERI0` parent clock
  lease verifying `PLL_REF` ancestry, the 1200 MHz `PERI0 2X` output, and the
  600 MHz branch gates (`CCU + 0x1908` and `+0x1988`, bits 11 and 9) without
  reprogramming `PERI0`.
- The thermal task is pre-bound to GPU service client slot 1 before scheduling
  begins. Its nonblocking actions send immutable `(action, value, epoch,
  deadline)` requests over the GPU service queues, and only the GPU worker
  executes firmware, clock, and PMIC steps.

## Bounded live transition

1. **HOLD.** The GPU worker calls `pvr_compute_queue_hold` on every active raw
   compute context (and waits for any active render job) to close new kicks
   without aborting in-flight work. Once all contexts are idle, the worker
   clears power sync, sends `FORCE_IDLE` on the Kernel Command Control Buffer
   (KCCB), and requires fresh sync `1` and firmware `FORCED_IDLE` state. A
   timeout after `FORCE_IDLE` publication latches a retained failure.
2. **RATE and VOLTAGE.** Downshifting selects `PERI0` 600 MHz under the
   register mutex, waits for the clock-update bit to clear, decodes the live
   clock, and then lowers DCDC4 to 800 mV. Upshifting raises DCDC4 to 960 mV,
   waits 1,200 µs and snapshots the rail, and then selects `PLL_GPU0` at
   1008 MHz. Held ownership and clock registers are rechecked before lowering
   voltage.
3. **RELEASE.** The worker writes the new frequency into runtime configuration,
   publishes a fresh timer-correlation record, submits `CORECLKSPEEDCHANGE`,
   clears power sync, and submits `CANCEL_FORCED_IDLE`. After a fresh sync `1`
   acknowledgement, the worker releases the compute contexts so queued jobs
   resume. Any failure or expired deadline during `RELEASE` retains the
   service, leases, and backing memory permanently with no automatic rollback.

`HOLD` uses the 1.5 s accelerator timeout, and each subsequent action uses a
50 ms timeout capped by an outer bound captured at `HOLD` (`deadline + 3 ×
A733_PERF_ACCEL_US`). Any `FAILED` action halts the performance engine and
causes the [performance service](performance-modes.md#os-integration) to refuse
further commands.

## Startup, thermal parking and admission

At startup, the GPU inherits the OS performance boot mode (`HIGH` by default,
or `LOW` when configured) before firmware starts so CPU startup never waits on
GPU `OPEN`. When `LOW` is selected, cold power-on raises DCDC4 to 960 mV first
for resource admission, switches down to 600 MHz at 800 mV before firmware
starts, and writes 600 MHz into firmware configuration so hardware and firmware
always agree. Healthy thermal `CLOSE` and reopen preserve the selected low
mode cleanly.

## Bench comparison

The [GPU lifecycle diagnostic](../../apps/gpu-lifecycle/README.md#compare-gpu-clocks-within-one-firmware-session)
runs both a high-only control (mode 5) and a high-low-high switch run (mode 6)
using the same linked binary. The diagnostic waits for the CPU clock owner and
a fresh `NORMAL` thermal reading before starting its one-second idle window,
then executes eleven verified jobs (ten owner jobs plus one peer job) across
one open/close cycle. Because a failure during the low interval could leave
DCDC4 at 800 mV while version 4 of the GPU failure receipt reports a fixed
`960000` marker, hardware state must be verified after any low-mode fault.

On port 3-3, both cases passed in one firmware session per run with all eleven
outputs exact and nine fresh `NORMAL` thermal readings. Each median below
measures three solo jobs from kick to completion (excluding warmup and the
peer job).

| Case | First batch | Middle batch | Last batch | [GPU record](../evidence/gpu.jsonl) |
| --- | --- | --- | --- | --- |
| High throughout | 93 µs | 92 µs | 94 µs | `1797970182646067696-4935ea70` |
| High, Low, High | 92 µs | 114 µs | 91 µs | `1797970214310431635-851a29e0` |

The owner took 26.183 ms to switch down and 26.193 ms to switch up (including
readback), and caller wall times were 26.694 ms and 27.000 ms. Live readbacks
confirmed 1008 MHz at 960 mV initially, 600 MHz at 800 mV during the middle
batch, and 1008 MHz at 960 mV again for the final batch.

## Cost

A live transition adds three firmware commands, one 40-byte timer-correlation
update, one clock-mux update, one PMIC write and snapshot, and bounded drain.
Idle performance ownership adds no hardware accesses or buffer copies.

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Focused host cases (firmware clock controller, PMIC/platform, GPU service, OS bridge) | 9, 10, 5, 6 | [gpu-performance.jsonl](../evidence/gpu-performance.jsonl) `gpu-performance-software` |
| Engine, CPU-owner, and CPU/NPU-owner host cases | 33, 21, 22 | Same record |
| Host preparation and frozen-entry outcomes | 17 | Same record |
| Code growth over eight-worker CPU/GPU/NPU image without PERF | 28,480 B (GPU-specific 13,168 B), leaving 734,601 B free in 2 MiB CODE | Same record |
| GPU service size and stack headroom | 53,544 to 54,040 B, stack headroom 28,384 of 32,768 B | Same record |
| Modeled `HOLD` and `RELEASE` (software callbacks) | 3,506 µs, 4,733 µs | Same record |

## Limitations and open work

- Measure `FORCE_IDLE` acknowledgement latency separately and qualify live
  operating-point changes while both GPU and NPU are active.
- Qualify live operating-point changes after a cold microSD card boot.
- Measure physical analog rail settling time externally if hardware margin
  verification is needed.
