# GPU recognition with CPU operating-point control

This integration is implemented and host-tested across the OS
([apps/os/gpu.c](../../apps/os/gpu.c), [apps/os/cpu.c](../../apps/os/cpu.c))
and the external Mimus application. Standalone GPU recognition on port 3-1 and
Vulkan admission during CPU thermal throttling on port 3-3 have separate board
evidence ([GPU status](../status/gpu.md)), while physical board qualification
of interleaved CPU clock transitions during sustained GPU speech recognition
remains open.

## Independent CPU and GPU clocks

The CPU clock owner ([apps/os/cpu.c](../../apps/os/cpu.c)), thermal owner
([apps/os/thermal.c](../../apps/os/thermal.c)), and GPU owner
([apps/os/gpu.c](../../apps/os/gpu.c)) control disjoint clocks and voltage
rails while sharing the serialized Power Management Integrated Circuit (PMIC)
provider.

| Resource | CPU clock owner | GPU owner | Consequence |
| --- | --- | --- | --- |
| Phase-Locked Loop (PLL) and mux | `CPU-L`, `CPU-B`, and DynamIQ Shared Unit (DSU) clocks at `0x08871000`, `0x08872000`, and `0x08873000` | `PLL_GPU0` and GPU-local clock and reset controls | CPU frequency changes never disturb the GPU core clock |
| Voltage supply | `DCDC3` (`CPU-B`) and `DCDC5` (`CPU-L` and `DSU`) | `DCDC4` at 960 mV | Rail leases coexist under distinct owner IDs |
| Shared PMIC | Requests through `providers.shared.pmic` | Same provider via the GPU supply consumer | Eight-slot request queue serializes transfers with per-request deadlines |
| Shared clock sources | Leases hold a stable oscillator reservation | Resource manager holds oscillator, Power Control Kit (PCK), fabric, and local leases without leasing `PERI0` `PARENT` | CPU transitions preserve oscillator and GPU fabric clocks |
| Thermal policy | Thermal task steps CPU clusters down and back up | Application closes and reopens a healthy GPU session at layer boundaries | One thermal policy governs both owners while retaining uncertain faults |

The underlying drivers (`drivers/clock/a733_cpu_clock.c`,
`drivers/clock/a733_clock_leases.c`, `drivers/gpu/a733_gpu_platform.c`,
`drivers/gpu/a733_gpu_resources.c`, and `drivers/power/a733_pmic.c`) always
raise voltage before raising frequency and lower frequency before lowering
voltage. At startup, the CPU driver steps `CPU-B`, `CPU-L`, and `DSU` to the
top speed-bin operating points ([cpu-top-opp.md](cpu-top-opp.md)), while the
GPU powers on at 1008 MHz and 960 mV.

## Startup and admission

- Before the first GPU `OPEN`, the recognition path calls `os_cpu_clock_ready()`
  in a bounded loop (at most 1,000 one-tick delays), checking board liveness on
  each iteration so initial CPU operating-point requests finish before timed
  GPU inference starts. No extra check runs per GPU job.
- GPU owner tokens (`OS_GPU_FIRMWARE_OWNER` and `OS_GPU_QUEUE_OWNER` in
  `apps/os/os.h`) are statically asserted disjoint from board, thermal, CPU,
  and NPU owner tokens in `include/a733_board.h`.
- `os_cpu_clock_ready()` indicates that initial startup clock requests have
  resolved (including a safe thermal refusal recorded in the clock report). Any
  retained CPU transition fault halts the boot before GPU `OPEN`.

## Scheduling and thermal transitions

The PMIC task runs at priority 3 on Cortex-A55 core 0, and the thermal task
(which also runs CPU clock transitions in bursts of at most 200 µs) runs at
priority 4 on A55 cores. Temporarily switching `CPU-B` onto the reference
oscillator during a frequency change briefly slows CPU execution on A76 cores
without stopping the GPU or changing the 24 MHz architectural counter
frequency. Caller wait deadlines ([gpu-recognition-wait.md](gpu-recognition-wait.md))
remain fixed and are never extended to mask a slow CPU clock switch.

During thermal throttling, CPU frequency lowering can overlap an in-flight GPU
batch, and a healthy GPU `CLOSE` or reopen can overlap CPU stepping because
the rails are disjoint and the PMIC serializes bus traffic. `CRITICAL` thermal
events or provider faults fail the board, while GPU or CPU uncertainty retains
each owner's leases and backing memory without forcing reset or fallback.

## Cost

The startup wait performs one atomic read when the CPU clock owner is already
ready (or at most 1,000 one-tick delays at boot) and adds zero overhead to the
GPU job submission path, zero new tasks or pools, and zero buffer copies.

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Startup and owner-distinctness cases | 7 pass | [gpu-cpu-clock.jsonl](../evidence/gpu-cpu-clock.jsonl) `gpu-cpu-clock-software` |
| Modeled power interleaving | `CPU-B` 2002 MHz with GPU ON, `CPU-L` 1794 MHz during GPU OFF, `DSU` 1274 MHz with reopen | Same record |
| Host preparation and admission cases | 14 pass | Same record |
| Linked contract and executable size | Contract 904 B (plain GPU 808 B), executable 1,040,992 to 1,055,712 B | Same record |

## Limitations and open work

- Live GPU clock switching requires the acknowledged `FORCE_IDLE` protocol in
  [gpu-performance.md](gpu-performance.md), which is separate from CPU clock
  control.
- Concurrent GPU and NPU coexistence is tracked separately in
  [os-gpu-npu.md](os-gpu-npu.md).
- Qualify interleaved CPU and GPU clock transitions during sustained GPU
  recognition under physical thermal load on the board.
