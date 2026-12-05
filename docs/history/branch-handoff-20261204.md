# Historical branch assignments

This is the previous branch-assignment section of the subsystem index. Its states and launch instructions are historical. Use the [current handoff](../handoff.md), subsystem status and validation policy for new work.


Development paused on 2026-11-01 at the weekly usage limit. Each branch below is committed and clean. Its subsystem status file, on that branch, lists board evidence, unrun images with their README paths, pending approvals, files shared with other branches, and the next steps. A commit titled "Work in progress" is incomplete by design; its message states what is missing. Land a branch only after its listed next steps and a full integration gate pass.

| Work | Branch and tip | State | Next step |
|---|---|---|---|
| Partitioned per-core scheduler with capacity-aware placement, and the scheduler research document | `work/scheduler-rt-1101` `d6a50b42` | Topology wiring is disabled and marked work in progress; several commits await independent review. The baseline board run fails its timing budgets (loaded wake p99 159.958 µs, task-lock wait up to 139.333 µs). | Review the pending commits, finish the FreeRTOS adapter, then compare each stage on the board. |
| Driver real-time fixes: SD, serial, USB0, G2D, crypto, I2C, precise deadlines | `work/driver-rt-1101` `03c9209f` | Conflicts with `bringup`. The SD polling baseline measured p50 973 µs, p99 8.88 ms and 1.55 MB/s; the interrupt-driven candidate is not built. | Merge `bringup`, build the interrupt candidate, and run the matched read-only SD comparison. |
| NPU eight-core concurrency qualification and runner support | `work/npu-wdt-1031` `7915da3a` | Conflicts with `bringup`. The CPU control and the combined run are approved but not run. Do not land commits `38841b70` or `4a06665a`. | Reconcile the runner support with `bringup`, then run the CPU control and the CPU-plus-NPU run on port 3-3. |
| NPU idle clock gating, application-level queue access, joined streams | `work/npu-fastpath-1101` `9b2c5dbd` | The resident queue is in `bringup`. Gating is conditionally approved and not run. Three separate work-in-progress commits hold application access, the idle benchmark and fixture support. | Finish the gating build and its three reviews, then run the always-on control before the gating image. |
| GPU submission fast path on a retained ring | in `bringup` | Median submission falls from 13.458 to 3.833 µs; round trips stay near 104 µs. The fast path is enabled only when the service sets `job_irq_ack`. | Correct the queue-add expectation format, and run the recognition image against the pinned baseline. |
| Mimus CPU recognition speed and its OS pins | in `bringup`; mimus `port/sunstoneos-cpu-perf` `8da767113` (pins application `647aeb636`, engine `bcaf39ff5`) | All 32 corpus recordings are exact at 0.027888× real time aggregate and 0.032916× worst. Entry `1793570213701678324-a3d8ee82` reproduces one recording from the default pins. | Run the native race image and write the performance report. |
| Camera ISP replay and pixel comparison | `work/camera-isp-1031` `b9e9ad89` | The control passes on port 3-3. Commit `cf5b3951` (vendor CAP, READY and feedback ordering) is work in progress. | Reproduce the `0x8201` replay failure on the host, review the ordering commit, then run IRQ replay and the pixel comparison. |
| Audio on the shared probe owner, DMA ordering margin | `work/audio-1031` `8c681d9d` | The ordering run passes: worst visibility delay 170.67 µs within a 16 ms period. The CMake integration is work in progress; an unfinished fixture is on `work/os-audio-check-1101`. | Finish the fixture, rebuild, and qualify the interrupt-driven period path with idle clock gating. |
| CPU-plus-DMA latency with DMA0 started from reset | `work/latency-1101` `91a69a28` | The tip is work in progress. A Secure EL3 draft is on `work/latency-cold-security-1101` and needs review. | Finish the cold-start admission wiring, build both images, and run the CPU control and then the combined run on 3-3. |
| Display modes from EDID, DisplayPort EDID transport, sensor controls | `work/peripheral-classes-1101` `599994ff` | Generic HDMI timing is committed. DSI dividers and DisplayPort follow-ups are work in progress. New display PLL frequencies need coordinator approval before any board run. | Finish DSI validation and DisplayPort AUX EDID, then run the full gate. |
| USB host 5 V port bring-up | in `bringup` | Control, one-second pulse and ten-second hold pass on port 3-1 with TYPEC24 empty. | Rebuild the input, serial, camera and camera-JPEG images, attach the powered hub and devices, and run each class image. |
| GPU shader speed for mimus | in `bringup`; mimus `port/sunstoneos-gpu-on-cpu-perf` `3bddc3c51` | Integer shaders run recognition in 327.476 ms against 135.474 ms CPU-only. The exact FP32 variants preserve all sums but are slower (501.761 ms). | Calibrate the memory-traffic counters, then measure a CPU and GPU overlap schedule. |

The coordinator's working notes, including resume commands for each worker, are in `~/.cache/sunstoneos/coordinator-1031/scratchpad/` (`pending-followups.md`, `wrapup-workers.sh`).

Build commands belong in [the image guide](../os-image.md).
Use [the validation policy](../validation.md) and [reference index](../reference-index.md).
[The hardware worklog](../hardware-worklog-20261031.md) preserves frozen-input and
fault records. Historical claims do not authorize a new launch.
