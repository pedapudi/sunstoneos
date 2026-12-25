# Host check shim

Status is **implemented** (host-only test infrastructure). The shim executes the unmodified FreeRTOS kernel and real SunstoneOS C files on the build host under deterministic virtual time. Because no board hardware runs, passing shim checks establishes software behavior only.

## Purpose

Checks that replace FreeRTOS with hand-written stubs or regex-extracted driver copies verify only their own assumptions and break on refactors. Two board failures escaped stubbed checks in practice. `checks/deadline-host.c` stubbed a nonzero deadline that hid zero-initialized run-descriptor fields on hardware, and the CPU/NPU concurrency fixture stubbed the thermal throttle flag to 0 even though the OS reports throttled until the first complete sensor sweep. Linking the real kernel and unmodified translation units eliminates that gap. A pattern survey lives in `docs/evidence/host-check-shim.jsonl` (record `host-check-shim-survey`).

## Real kernel and deterministic virtual time

`checks/host_rtos.py` compiles fixtures with unmodified FreeRTOS `tasks.c`, `queue.c`, `list.c`, and `event_groups.c` (`sources.lock.json`), a single-core host port (`checks/host/portmacro.h`, `checks/host/host_rtos.c`), and `checks/host/FreeRTOSConfig.h` matching the board scheduler (preemption, time slicing, 1 kHz tick, 8 priorities, 64-bit ticks/base types, static allocation, and two notification indexes). It caches objects under `~/.cache/sunstoneos/build/host-shim-ccache` and provides `host_rtos.mutated()` for exact single-defect negative controls.

Instead of the POSIX pthread port (whose interleavings depend on the host OS scheduler), the shim runs tasks on user-level contexts (`makecontext`) and switches only on kernel yields. SMP kernel patches and core affinity are excluded.

- **Virtual clock.** One microsecond clock drives the 1 ms tick and the 24 MHz A733 counter (`a733_smp_counter()`). Time advances only when a task calls `host_advance_us()` or when all tasks block and idle steps to the next tick.
- **Scripted interrupts and nesting.** `host_irq_at(us, fn, arg)` fires handlers at exact timestamps, and `host_run_at()` schedules highest-priority script callbacks. Coincident interrupts finish before woken tasks run. Critical sections and interrupt masks defer delivery and save per task across switches.
- **Deadline and multi-task helpers.** `checks/host/host_deadline.c` backs `runtime/deadline.c` with `host_timer_hold_until()` (delayed/lost alarms) and `host_deadline_defer_kicks()` (delayed cross-core rearms). `host_server_create()` and `host_call()` invoke calls from another task over queues without touching task notification indexes.
- **Sanitizers.** Fixtures compile with AddressSanitizer (including fiber annotations, which emit one `swapcontext` notice per run) and UndefinedBehaviorSanitizer. ThreadSanitizer is unsupported with `swapcontext`. Run one scheduler session per process (or fork per scenario).

## Converted checks

Each converted check links real source units and runs negative controls that must fail when a known bug is injected (per-check timings and line counts are recorded in `docs/evidence/host-check-shim.jsonl`, record `host-check-shim-conversions`, adding about 1–2 s per check).

| Check | Real units linked | Negative control |
| --- | --- | --- |
| `deadline.py` / `deadline-host.c` | `runtime/deadline.c`, `apps/os/services.c` | Missing wake time on notified return, or waking all due owners |
| `reset-latency.py` | `apps/os/services.c`, `runtime/deadline.c` | Removing pending-park word in `services.c` |
| `gpu-clients.py` | `drivers/gpu/gpu_queue.c`, `apps/os/gpu-share.c` | Reversible close, or foreign task joining as peer |
| `usb-host-deadline.py` | `runtime/deadline.c`, `apps/os/host_irq.c` | Burst bound raised by 1, or retry rounded to 5 ms |
| `usb-host-ready-work.py` / `usb-host-irq.c` | USB host ready-work and host IRQ sources | Original wait condition, or claiming pending IRQ unmasked |
| `queue-add.py` | `apps/queue-add/main.c` | Removing OS-stop check in wait loop |
| `gpu-job-timing.py` | `apps/os/gpu-timing.c` | Receive clearing blocked-IRQ pairing |
| `os-gpu-thermal.py` | `apps/os/gpu.c` | Close ignoring active clients |
| `os-thermal-cadence.py` | Thermal service source | Replacing 25 ms phase advance with a fixed timestamp |

`checks/os-npu-fault.py`, `checks/os-npu-graphs.py`, `checks/npu-pool-size.py`, and `checks/usb-keyboard-client.py` (linking `apps/os/client.c`) also use the shim. `apps/os/gpu-timing.c` substitutes the shim clock and compiler barriers on non-AArch64 builds while leaving AArch64 instructions unchanged.

## Limits and open work

- **AArch64 emulator fixtures.** Unicorn and QEMU tests (`camera-application*`, `os-npu-*` image fixtures, `bluetooth-module-owner`, `bluetooth-headset`, `usb-host-execution`, `isp0-irq`, `dsi-scanout-native`) run AArch64 binaries and cannot link the x86 shim. They stub the RTOS boundary or run the real SMP kernel under QEMU (`pvr-gpu-service`).
- **Remaining work.** Link NPU host fixtures (`npu-startup-host`, `npu-latency-client`, `npu-runtime-link`, `cpu-npu-*`) onto the shim once NPU streams stabilize. Policy lint scripts (`gpu-linked-lifecycle`, `media-minimum-holds`, `pmic-tree.py`) remain separate.
